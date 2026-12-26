#define _GNU_SOURCE
#include "wa_runtime.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef WA_ANDROID_APP
#include <android/log.h>
#define WA_NET_LOG(fmt, ...) __android_log_print(ANDROID_LOG_INFO, "WA_NET", fmt, ##__VA_ARGS__)
#else
#define WA_NET_LOG(fmt, ...) do { fprintf(stderr, "[WA_NET] " fmt "\n", ##__VA_ARGS__); fflush(stderr); } while (0)
#endif

// Real POSIX BSD socket Winsock2 bridge for Worms Armageddon Wi-Fi / LAN multiplayer!
// Supports TCP/UDP, LAN UDP discovery broadcasts, Direct TCP/IP (port 17011),
// non-blocking WSAAsyncSelect polled inside tick_timers_and_paint(), and WSAAccept.

#define WA_MAX_SOCKETS     64
#define WA_SOCK_BASE       0x4000u
#define WA_INVALID_SOCKET  0xffffffffu

#define WA_FD_READ         0x01u
#define WA_FD_WRITE        0x02u
#define WA_FD_OOB          0x04u
#define WA_FD_ACCEPT       0x08u
#define WA_FD_CONNECT      0x10u
#define WA_FD_CLOSE        0x20u

typedef struct {
    bool used;
    int fd;
    int type;
    bool nonblock;
    bool listening;
    bool connecting;
    bool connected;
    bool eof_sent;
    bool write_ready_pending;
    bool accept_notified;
    bool read_notified;
    uint32_t async_hwnd;
    uint32_t async_msg;
    uint32_t async_mask;
} WASocket;

typedef struct {
    WASocket socks[WA_MAX_SOCKETS];
    uint32_t wsa_last_error;
    uint32_t ntoa_va;
    uint32_t hostent_va;
} WANetState;

static WANetState* ensure_net(WAProcess* p) {
    if (!p->net_state) {
        p->net_state = calloc(1, sizeof(WANetState));
    }
    return (WANetState*)p->net_state;
}

void wa_net_destroy(WAProcess* p) {
    WANetState* st = (WANetState*)p->net_state;
    if (!st) return;
    for (int i = 0; i < WA_MAX_SOCKETS; i++) {
        if (st->socks[i].used && st->socks[i].fd >= 0) {
            close(st->socks[i].fd);
        }
    }
    free(st);
    p->net_state = NULL;
}

static uint32_t errno_to_wsa(int e) {
    switch (e) {
        case 0: return 0u;
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case EINPROGRESS: return 10035u; // WSAEWOULDBLOCK
        case EALREADY:    return 10037u; // WSAEALREADY
        case EBADF:
        case ENOTSOCK:    return 10038u; // WSAENOTSOCK
        case EMSGSIZE:    return 10040u; // WSAEMSGSIZE
        case EPROTONOSUPPORT: return 10043u;
        case EOPNOTSUPP:  return 10045u;
        case EAFNOSUPPORT: return 10047u;
        case EADDRINUSE:  return 10048u; // WSAEADDRINUSE
        case EADDRNOTAVAIL: return 10049u;
        case ENETDOWN:    return 10050u;
        case ENETUNREACH: return 10051u; // WSAENETUNREACH
        case ECONNABORTED: return 10053u;
        case ECONNRESET:  return 10054u; // WSAECONNRESET
        case ENOBUFS:     return 10055u;
        case EISCONN:     return 10056u; // WSAEISCONN
        case ENOTCONN:    return 10057u; // WSAENOTCONN
        case ETIMEDOUT:   return 10060u; // WSAETIMEDOUT
        case ECONNREFUSED: return 10061u; // WSAECONNREFUSED
        case EHOSTUNREACH: return 10065u; // WSAEHOSTUNREACH
        case EINVAL:      return 10022u; // WSAEINVAL
        default:          return 10051u;
    }
}

static WASocket* get_sock(WANetState* st, uint32_t handle) {
    if (handle < WA_SOCK_BASE || handle >= WA_SOCK_BASE + WA_MAX_SOCKETS) return NULL;
    WASocket* s = &st->socks[handle - WA_SOCK_BASE];
    return (s->used && s->fd >= 0) ? s : NULL;
}

static uint32_t alloc_sock_slot(WANetState* st, int fd, int type) {
    for (int i = 0; i < WA_MAX_SOCKETS; i++) {
        if (!st->socks[i].used) {
            memset(&st->socks[i], 0, sizeof(WASocket));
            st->socks[i].used = true;
            st->socks[i].fd = fd;
            st->socks[i].type = type;
            return WA_SOCK_BASE + (uint32_t)i;
        }
    }
    return WA_INVALID_SOCKET;
}

static void set_fd_nonblock(int fd, bool nb) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return;
    if (nb) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    (void)fcntl(fd, F_SETFL, flags);
}

static void apply_low_latency_tcp_opts(int fd) {
    if (fd < 0) return;
    int one = 1;
    // Disable Nagle's algorithm so small WA lockstep packets leave immediately (<1ms)
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef TCP_QUICKACK
    // Disable 40ms delayed ACK on Linux/Android Wi-Fi
    (void)setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
#ifdef IPTOS_LOWDELAY
    // Hint Wi-Fi WMM/QoS routers to prioritize WA packets in the interactive/low-delay queue
    int tos = IPTOS_LOWDELAY;
    (void)setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#endif
    // Cap socket buffers at 64 KB to prevent Wi-Fi bufferbloat while keeping lobby map transfers fast
    int buf_sz = 65536;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    // Keepalive probes prevent Wi-Fi routers/APs from dropping idle lobby or background sessions
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    int idle = 10, intvl = 3, cnt = 4;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
}

static uint64_t net_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void read_guest_sockaddr_in(const uint8_t* mem, uint32_t va, struct sockaddr_in* out) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    if (!va) return;
    memcpy(&out->sin_port, mem + va + 2u, 2);
    memcpy(&out->sin_addr.s_addr, mem + va + 4u, 4);
}

static void write_guest_sockaddr_in(uint8_t* mem, uint32_t va, uint32_t len_va, const struct sockaddr_in* in) {
    if (va) {
        memset(mem + va, 0, 16);
        mem_wr16(mem, va + 0u, 2u); // AF_INET
        memcpy(mem + va + 2u, &in->sin_port, 2);
        memcpy(mem + va + 4u, &in->sin_addr.s_addr, 4);
    }
    if (len_va) {
        mem_wr32(mem, len_va, 16u);
    }
}

static uint32_t find_local_wifi_ipv4(void) {
    static uint64_t cached_at_ms = 0;
    static uint32_t cached_ip = 0;
    uint64_t now = net_monotonic_ms();
    if (cached_ip && (now - cached_at_ms) < 5000ull) {
        return cached_ip;
    }
    struct ifaddrs* ifa = NULL;
    uint32_t fallback = 0u;
    uint32_t best = 0u;
    if (getifaddrs(&ifa) == 0 && ifa) {
        for (struct ifaddrs* it = ifa; it; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
            if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
            uint32_t ip = ((const struct sockaddr_in*)it->ifa_addr)->sin_addr.s_addr;
            if (!ip) continue;
            if (it->ifa_name && (!strncasecmp(it->ifa_name, "wlan", 4) ||
                                 !strncasecmp(it->ifa_name, "ap", 2) ||
                                 !strncasecmp(it->ifa_name, "swlan", 5))) {
                best = ip;
                break;
            }
            if (!fallback) fallback = ip;
        }
        freeifaddrs(ifa);
    }
    cached_ip = best ? best : (fallback ? fallback : htonl(INADDR_LOOPBACK));
    cached_at_ms = now;
    return cached_ip;
}

uint32_t wa_net_get_local_ipv4(void) {
    return find_local_wifi_ipv4();
}

static uint32_t find_wifi_broadcast_ipv4(void) {
    static uint64_t cached_at_ms = 0;
    static uint32_t cached_bcast = 0;
    static bool cached_valid = false;
    uint64_t now = net_monotonic_ms();
    if (cached_valid && (now - cached_at_ms) < 5000ull) {
        return cached_bcast;
    }
    struct ifaddrs* ifa = NULL;
    uint32_t fallback = 0u;
    uint32_t best = 0u;
    if (getifaddrs(&ifa) == 0 && ifa) {
        for (struct ifaddrs* it = ifa; it; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
            if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
            if (!(it->ifa_flags & IFF_BROADCAST) || !it->ifa_broadaddr) continue;
            if (it->ifa_broadaddr->sa_family != AF_INET) continue;
            uint32_t bcast = ((const struct sockaddr_in*)it->ifa_broadaddr)->sin_addr.s_addr;
            if (!bcast || bcast == htonl(INADDR_BROADCAST)) continue;
            if (it->ifa_name && (!strncasecmp(it->ifa_name, "wlan", 4) ||
                                 !strncasecmp(it->ifa_name, "ap", 2) ||
                                 !strncasecmp(it->ifa_name, "swlan", 5))) {
                best = bcast;
                break;
            }
            if (!fallback) fallback = bcast;
        }
        freeifaddrs(ifa);
    }
    cached_bcast = best ? best : fallback;
    cached_at_ms = now;
    cached_valid = true;
    return cached_bcast;
}

static uint32_t fill_guest_hostent(WAProcess* p, WANetState* st, const char* name, uint32_t ipv4_net) {
    // Persistent guest hostent block (256 bytes):
    // +0: hostent (16B: h_name, h_aliases, h_addrtype, h_length, h_addr_list)
    // +16: h_aliases[1] = {0}
    // +24: h_addr_list[2] = { &addr, 0 }
    // +36: addr (4B IPv4)
    // +48: h_name string
    if (!st->hostent_va) {
        st->hostent_va = wa_heap_alloc(p, 256, true);
    }
    if (!st->hostent_va) return 0u;
    uint8_t* mem = p->cpu.mem;
    uint32_t base = st->hostent_va;
    memset(mem + base, 0, 256);
    snprintf((char*)(mem + base + 48u), 200, "%s", (name && name[0]) ? name : "android");
    memcpy(mem + base + 36u, &ipv4_net, 4);
    mem_wr32(mem, base + 24u, base + 36u);
    mem_wr32(mem, base + 28u, 0u);
    mem_wr32(mem, base + 16u, 0u);
    mem_wr32(mem, base + 0u, base + 48u); // h_name
    mem_wr32(mem, base + 4u, base + 16u); // h_aliases
    mem_wr16(mem, base + 8u, 2u);         // AF_INET
    mem_wr16(mem, base + 10u, 4u);        // 4 bytes
    mem_wr32(mem, base + 12u, base + 24u);// h_addr_list
    return base;
}

void wa_net_poll(WAProcess* p) {
    WANetState* st = (WANetState*)p->net_state;
    if (!st) return;

    struct pollfd pfds[WA_MAX_SOCKETS];
    int slots[WA_MAX_SOCKETS];
    nfds_t nfds = 0;

    for (int i = 0; i < WA_MAX_SOCKETS; i++) {
        WASocket* s = &st->socks[i];
        if (!s->used || s->fd < 0 || !s->async_hwnd || !s->async_mask) continue;
        short ev = 0;
        if (s->connecting) {
            ev |= POLLOUT;
        } else if (s->listening) {
            if ((s->async_mask & WA_FD_ACCEPT) && !s->accept_notified) ev |= POLLIN;
        } else if (s->type == SOCK_DGRAM || s->connected) {
            if (((s->async_mask & WA_FD_READ) && !s->read_notified) ||
                ((s->async_mask & WA_FD_CLOSE) && !s->eof_sent)) {
                ev |= POLLIN;
            }
            if ((s->async_mask & WA_FD_WRITE) && s->write_ready_pending) ev |= POLLOUT;
        }
        if (ev) {
            pfds[nfds].fd = s->fd;
            pfds[nfds].events = ev;
            pfds[nfds].revents = 0;
            slots[nfds] = i;
            nfds++;
        }
    }
    if (nfds == 0) return;
    if (poll(pfds, nfds, 0) <= 0) return;

    for (nfds_t k = 0; k < nfds; k++) {
        short rev = pfds[k].revents;
        if (!rev) continue;
        int idx = slots[k];
        WASocket* s = &st->socks[idx];
        uint32_t h = WA_SOCK_BASE + (uint32_t)idx;

        if (s->connecting && (rev & (POLLOUT | POLLERR | POLLHUP))) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
            s->connecting = false;
            s->connected = (so_err == 0);
            WA_NET_LOG("FD_CONNECT h=%#x so_err=%d (wsa=%u)", h, so_err, errno_to_wsa(so_err));
            if (s->async_mask & WA_FD_CONNECT) {
                uint32_t werr = errno_to_wsa(so_err);
                wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, (werr << 16) | WA_FD_CONNECT);
            }
            if (s->connected && (s->async_mask & WA_FD_WRITE)) {
                s->write_ready_pending = false;
                wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WA_FD_WRITE);
            }
            continue;
        }

        if (s->listening) {
            if ((rev & POLLIN) && (s->async_mask & WA_FD_ACCEPT) && !s->accept_notified) {
                s->accept_notified = true;
                WA_NET_LOG("FD_ACCEPT h=%#x", h);
                wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WA_FD_ACCEPT);
            }
            continue;
        }

        if ((rev & POLLOUT) && s->write_ready_pending && (s->async_mask & WA_FD_WRITE)) {
            s->write_ready_pending = false;
            wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WA_FD_WRITE);
        }

        if (rev & (POLLIN | POLLHUP | POLLERR)) {
            if (s->type == SOCK_STREAM) {
                char peek_b = 0;
                ssize_t pr = recv(s->fd, &peek_b, 1, MSG_PEEK | MSG_DONTWAIT);
                if (pr > 0) {
                    if ((s->async_mask & WA_FD_READ) && !s->read_notified) {
                        s->read_notified = true;
                        wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WA_FD_READ);
                    }
                } else if (pr == 0 || (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    if (!s->eof_sent && (s->async_mask & WA_FD_CLOSE)) {
                        s->eof_sent = true;
                        uint32_t werr = (pr < 0) ? errno_to_wsa(errno) : 0u;
                        WA_NET_LOG("FD_CLOSE h=%#x pr=%zd werr=%u", h, pr, werr);
                        wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, (werr << 16) | WA_FD_CLOSE);
                    }
                }
            } else {
                if ((rev & POLLIN) && (s->async_mask & WA_FD_READ) && !s->read_notified) {
                    s->read_notified = true;
                    wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WA_FD_READ);
                }
            }
        }
    }
}

bool wa_net_has_active_session(WAProcess* p) {
    WANetState* st = (WANetState*)p->net_state;
    if (!st) return false;
    for (int i = 0; i < WA_MAX_SOCKETS; i++) {
        const WASocket* s = &st->socks[i];
        if (!s->used || s->fd < 0 || s->type != SOCK_STREAM) continue;
        if (s->listening || s->connecting || (s->connected && !s->eof_sent)) {
            return true;
        }
    }
    return false;
}

int32_t wa_net_get_rtt_ms(WAProcess* p) {
    WANetState* st = (WANetState*)p->net_state;
    if (!st) return -1;
    int32_t best_ms = -1;
#ifdef TCP_INFO
    for (int i = 0; i < WA_MAX_SOCKETS; i++) {
        const WASocket* s = &st->socks[i];
        if (!s->used || s->fd < 0 || s->type != SOCK_STREAM) continue;
        if (!s->connected || s->eof_sent) continue;
        struct tcp_info ti;
        socklen_t len = sizeof(ti);
        memset(&ti, 0, sizeof(ti));
        if (getsockopt(s->fd, IPPROTO_TCP, TCP_INFO, &ti, &len) == 0 && ti.tcpi_rtt > 0u) {
            int32_t ms = (int32_t)((ti.tcpi_rtt + 500u) / 1000u);
            if (ms < 1) ms = 1;
            if (best_ms < 0 || ms < best_ms) best_ms = ms;
        }
    }
#endif
    return best_ms;
}

bool wa_net_wait_us(WAProcess* p, int wake_fd, uint32_t timeout_us) {
    struct pollfd pfds[WA_MAX_SOCKETS + 1];
    nfds_t nfds = 0;
    int wake_idx = -1;

    if (wake_fd >= 0) {
        wake_idx = (int)nfds;
        pfds[nfds].fd = wake_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }

    WANetState* st = (WANetState*)p->net_state;
    if (st) {
        for (int i = 0; i < WA_MAX_SOCKETS; i++) {
            const WASocket* s = &st->socks[i];
            if (!s->used || s->fd < 0) continue;
            short ev = 0;
            if (s->type == SOCK_STREAM && s->connected && !s->eof_sent) {
                // Always wake on incoming TCP data even when read_notified is set or
                // async_hwnd is 0, because WA.exe polls recv() directly in sub_58c7b0!
                ev |= POLLIN;
            }
            if (s->async_hwnd && s->async_mask) {
                if (s->connecting) {
                    ev |= POLLOUT;
                } else if (s->listening) {
                    if ((s->async_mask & WA_FD_ACCEPT) && !s->accept_notified) ev |= POLLIN;
                } else if (s->type == SOCK_DGRAM || s->connected) {
                    if (((s->async_mask & WA_FD_READ) && !s->read_notified) ||
                        ((s->async_mask & WA_FD_CLOSE) && !s->eof_sent)) {
                        ev |= POLLIN;
                    }
                    if ((s->async_mask & WA_FD_WRITE) && s->write_ready_pending) ev |= POLLOUT;
                }
            }
            if (ev) {
                pfds[nfds].fd = s->fd;
                pfds[nfds].events = ev;
                pfds[nfds].revents = 0;
                nfds++;
            }
        }
    }

    if (nfds == 0) {
        if (timeout_us > 0u) usleep(timeout_us);
        return false;
    }

    struct timespec ts;
    ts.tv_sec = (time_t)(timeout_us / 1000000u);
    ts.tv_nsec = (long)((timeout_us % 1000000u) * 1000u);
    int rc = ppoll(pfds, nfds, &ts, NULL);
    if (rc <= 0) return false;

    bool net_ready = false;
    for (nfds_t k = 0; k < nfds; k++) {
        if (!pfds[k].revents) continue;
        if ((int)k == wake_idx) {
            uint64_t v = 0;
            (void)read(wake_fd, &v, sizeof(v));
        } else {
            net_ready = true;
        }
    }
    if (net_ready) {
        wa_net_poll(p);
    }
    return true;
}

static const char* wsock_resolve_ordinal(const char* name) {
    if (!name || strncmp(name, "ord_", 4) != 0) return name;
    int ord = atoi(name + 4);
    switch (ord) {
    case 1:   return "accept";
    case 2:   return "bind";
    case 3:   return "closesocket";
    case 4:   return "connect";
    case 5:   return "getpeername";
    case 6:   return "getsockname";
    case 7:   return "getsockopt";
    case 8:   return "htonl";
    case 9:   return "htons";
    case 10:  return "inet_addr";
    case 11:  return "inet_ntoa";
    case 12:  return "ioctlsocket";
    case 13:  return "listen";
    case 14:  return "ntohl";
    case 15:  return "ntohs";
    case 16:  return "recv";
    case 17:  return "recvfrom";
    case 18:  return "select";
    case 19:  return "send";
    case 20:  return "sendto";
    case 21:  return "setsockopt";
    case 22:  return "shutdown";
    case 23:  return "socket";
    case 51:  return "gethostbyaddr";
    case 52:  return "gethostbyname";
    case 57:  return "gethostname";
    case 101: return "WSAAsyncSelect";
    case 111: return "WSAGetLastError";
    case 112: return "WSASetLastError";
    case 115: return "WSAStartup";
    case 116: return "WSACleanup";
    default:  return name;
    }
}

bool wa_net_call(WAProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcasecmp(dll, "steam_api.dll")) {
        if (!strcmp(name, "SteamAPI_RestartAppIfNecessary")) { wa_ret(c, 1, 0); return true; }
        c->eax = 0;
        (void)pop32(c);
        return true;
    }

    if (!strcasecmp(dll, "WSOCK32.dll") || !strcasecmp(dll, "WS2_32.dll")) {
        name = wsock_resolve_ordinal(name);
        WANetState* st = ensure_net(p);

        if (!strcmp(name, "WSAStartup")) {
            uint32_t lp = wa_arg(c, 1);
            if (lp) {
                memset(c->mem + lp, 0, 400);
                mem_wr16(c->mem, lp + 0u, 0x0202u);
                mem_wr16(c->mem, lp + 2u, 0x0202u);
                strcpy((char*)(c->mem + lp + 4u), "WinSock 2.0");
                strcpy((char*)(c->mem + lp + 261u), "Running");
            }
            st->wsa_last_error = 0u;
            wa_ret(c, 2, 0u);
            return true;
        }
        if (!strcmp(name, "WSACleanup")) { wa_ret(c, 0, 0u); return true; }
        if (!strcmp(name, "WSAGetLastError")) { wa_ret(c, 0, st->wsa_last_error); return true; }
        if (!strcmp(name, "WSASetLastError")) { st->wsa_last_error = wa_arg(c, 0); wa_ret(c, 1, 0u); return true; }

        if (!strcmp(name, "htons") || !strcmp(name, "ntohs")) {
            uint32_t v = wa_arg(c, 0) & 0xffffu;
            wa_ret(c, 1, ((v & 0xffu) << 8) | ((v >> 8) & 0xffu));
            return true;
        }
        if (!strcmp(name, "htonl") || !strcmp(name, "ntohl")) {
            uint32_t v = wa_arg(c, 0);
            wa_ret(c, 1, ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) | ((v >> 24) & 0xffu));
            return true;
        }
        if (!strcmp(name, "inet_addr")) {
            uint32_t s_va = wa_arg(c, 0);
            const char* str = s_va ? (const char*)(c->mem + s_va) : "";
            struct in_addr ia;
            if (inet_pton(AF_INET, str, &ia) == 1) {
                wa_ret(c, 1, (uint32_t)ia.s_addr);
            } else {
                wa_ret(c, 1, 0xffffffffu);
            }
            return true;
        }
        if (!strcmp(name, "inet_ntoa")) {
            struct in_addr ia;
            ia.s_addr = wa_arg(c, 0);
            if (!st->ntoa_va) st->ntoa_va = wa_heap_alloc(p, 32, true);
            if (st->ntoa_va) {
                if (!inet_ntop(AF_INET, &ia, (char*)(c->mem + st->ntoa_va), 32)) {
                    strcpy((char*)(c->mem + st->ntoa_va), "0.0.0.0");
                }
            }
            wa_ret(c, 1, st->ntoa_va);
            return true;
        }
        if (!strcmp(name, "gethostname")) {
            uint32_t buf = wa_arg(c, 0), len = wa_arg(c, 1);
            if (buf && len > 0) snprintf((char*)(c->mem + buf), len, "android");
            wa_ret(c, 2, 0u);
            return true;
        }
        if (!strcmp(name, "gethostbyname")) {
            uint32_t nm_va = wa_arg(c, 0);
            const char* nm = nm_va ? (const char*)(c->mem + nm_va) : "";
            char hname[128] = {0};
            gethostname(hname, sizeof(hname) - 1);
            if (!nm[0] || !strcasecmp(nm, "android") || !strcasecmp(nm, "localhost") ||
                (hname[0] && !strcasecmp(nm, hname))) {
                uint32_t ip = find_local_wifi_ipv4();
                st->wsa_last_error = 0u;
                wa_ret(c, 1, fill_guest_hostent(p, st, nm[0] ? nm : "android", ip));
                return true;
            }
            struct in_addr ia;
            if (inet_pton(AF_INET, nm, &ia) == 1) {
                st->wsa_last_error = 0u;
                wa_ret(c, 1, fill_guest_hostent(p, st, nm, ia.s_addr));
                return true;
            }
            struct addrinfo hints, *res = NULL;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            if (getaddrinfo(nm, NULL, &hints, &res) == 0 && res) {
                uint32_t ip = ((const struct sockaddr_in*)res->ai_addr)->sin_addr.s_addr;
                freeaddrinfo(res);
                st->wsa_last_error = 0u;
                wa_ret(c, 1, fill_guest_hostent(p, st, nm, ip));
                return true;
            }
            st->wsa_last_error = 11001u; // WSAHOST_NOT_FOUND
            wa_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "socket")) {
            int af = (int)wa_arg(c, 0);
            int type = (int)wa_arg(c, 1);
            int proto = (int)wa_arg(c, 2);
            int p_af = (af == 2) ? AF_INET : af;
            int p_type = (type == 1) ? SOCK_STREAM : (type == 2 ? SOCK_DGRAM : type);
            int fd = socket(p_af, p_type, proto);
            if (fd < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 3, WA_INVALID_SOCKET);
                return true;
            }
            int one = 1;
            (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            if (p_type == SOCK_DGRAM) {
                (void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
            } else if (p_type == SOCK_STREAM) {
                apply_low_latency_tcp_opts(fd);
            }
            uint32_t h = alloc_sock_slot(st, fd, p_type);
            if (h == WA_INVALID_SOCKET) {
                close(fd);
                st->wsa_last_error = 10024u; // WSAEMFILE
            } else {
                st->wsa_last_error = 0u;
            }
            wa_ret(c, 3, h);
            return true;
        }
        if (!strcmp(name, "closesocket")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            if (s) {
                close(s->fd);
                memset(s, 0, sizeof(*s));
                s->fd = -1;
            }
            st->wsa_last_error = 0u;
            wa_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "bind")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t addr_va = wa_arg(c, 1);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 3, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            read_guest_sockaddr_in(c->mem, addr_va, &sa);
            char ipbuf[32] = {0};
            inet_ntop(AF_INET, &sa.sin_addr, ipbuf, sizeof(ipbuf));
            if (bind(s->fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                WA_NET_LOG("bind h=%#x %s:%u FAILED errno=%d (wsa=%u)", wa_arg(c, 0), ipbuf, ntohs(sa.sin_port), errno, st->wsa_last_error);
                wa_ret(c, 3, 0xffffffffu);
            } else {
                WA_NET_LOG("bind h=%#x %s:%u OK (type=%d)", wa_arg(c, 0), ipbuf, ntohs(sa.sin_port), s->type);
                st->wsa_last_error = 0u;
                wa_ret(c, 3, 0u);
            }
            return true;
        }
        if (!strcmp(name, "listen")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            int backlog = (int)wa_arg(c, 1);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 2, 0xffffffffu); return true; }
            if (listen(s->fd, backlog > 0 ? backlog : 8) < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                WA_NET_LOG("listen h=%#x FAILED errno=%d", wa_arg(c, 0), errno);
                wa_ret(c, 2, 0xffffffffu);
            } else {
                s->listening = true;
                s->accept_notified = false;
                WA_NET_LOG("listen h=%#x OK", wa_arg(c, 0));
                st->wsa_last_error = 0u;
                wa_ret(c, 2, 0u);
            }
            return true;
        }
        if (!strcmp(name, "accept")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t addr_va = wa_arg(c, 1), addrlen_va = wa_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 3, WA_INVALID_SOCKET); return true; }
            s->accept_notified = false;
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            int cfd = accept(s->fd, (struct sockaddr*)&sa, &slen);
            if (cfd < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 3, WA_INVALID_SOCKET);
                return true;
            }
            uint32_t nh = alloc_sock_slot(st, cfd, SOCK_STREAM);
            if (nh == WA_INVALID_SOCKET) {
                close(cfd);
                st->wsa_last_error = 10024u;
                wa_ret(c, 3, WA_INVALID_SOCKET);
                return true;
            }
            WASocket* ns = get_sock(st, nh);
            if (ns) {
                apply_low_latency_tcp_opts(cfd);
                ns->connected = true;
                ns->nonblock = s->nonblock;
                set_fd_nonblock(cfd, ns->nonblock);
                ns->async_hwnd = s->async_hwnd;
                ns->async_msg = s->async_msg;
                ns->async_mask = s->async_mask;
                ns->write_ready_pending = ((ns->async_mask & WA_FD_WRITE) != 0u);
            }
            char ipbuf[32] = {0};
            inet_ntop(AF_INET, &sa.sin_addr, ipbuf, sizeof(ipbuf));
            WA_NET_LOG("accept h=%#x -> nh=%#x from %s:%u", wa_arg(c, 0), nh, ipbuf, ntohs(sa.sin_port));
            write_guest_sockaddr_in(c->mem, addr_va, addrlen_va, &sa);
            st->wsa_last_error = 0u;
            wa_ret(c, 3, nh);
            return true;
        }
        if (!strcmp(name, "WSAAccept")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t addr_va = wa_arg(c, 1), addrlen_va = wa_arg(c, 2);
            uint32_t cond_va = wa_arg(c, 3), cb_data = wa_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 5, WA_INVALID_SOCKET); return true; }
            s->accept_notified = false;
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            int cfd = accept(s->fd, (struct sockaddr*)&sa, &slen);
            if (cfd < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 5, WA_INVALID_SOCKET);
                return true;
            }
            if (cond_va) {
                // LPCONDITIONPROC(lpCallerId, lpCallerData, lpSQOS, lpGQOS, lpCalleeId, lpCalleeData, g, dwCallbackData)
                uint32_t saved_esp = c->esp;
                push32(c, cb_data);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0xdeadf021u);
                recomp_dispatch(c, cond_va);
                uint32_t verdict = c->eax;
                c->esp = saved_esp;
                if (verdict == 1u) { // CF_REJECT
                    close(cfd);
                    st->wsa_last_error = 10061u;
                    wa_ret(c, 5, WA_INVALID_SOCKET);
                    return true;
                }
            }
            uint32_t nh = alloc_sock_slot(st, cfd, SOCK_STREAM);
            if (nh == WA_INVALID_SOCKET) {
                close(cfd);
                st->wsa_last_error = 10024u;
                wa_ret(c, 5, WA_INVALID_SOCKET);
                return true;
            }
            WASocket* ns = get_sock(st, nh);
            if (ns) {
                apply_low_latency_tcp_opts(cfd);
                ns->connected = true;
                ns->nonblock = s->nonblock;
                set_fd_nonblock(cfd, ns->nonblock);
                ns->async_hwnd = s->async_hwnd;
                ns->async_msg = s->async_msg;
                ns->async_mask = s->async_mask;
                ns->write_ready_pending = ((ns->async_mask & WA_FD_WRITE) != 0u);
            }
            char ipbuf[32] = {0};
            inet_ntop(AF_INET, &sa.sin_addr, ipbuf, sizeof(ipbuf));
            WA_NET_LOG("WSAAccept h=%#x -> nh=%#x from %s:%u", wa_arg(c, 0), nh, ipbuf, ntohs(sa.sin_port));
            write_guest_sockaddr_in(c->mem, addr_va, addrlen_va, &sa);
            st->wsa_last_error = 0u;
            wa_ret(c, 5, nh);
            return true;
        }
        if (!strcmp(name, "connect")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t addr_va = wa_arg(c, 1);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 3, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            read_guest_sockaddr_in(c->mem, addr_va, &sa);
            char ipbuf[32] = {0};
            inet_ntop(AF_INET, &sa.sin_addr, ipbuf, sizeof(ipbuf));
            int rc = connect(s->fd, (struct sockaddr*)&sa, sizeof(sa));
            if (rc == 0) {
                if (s->nonblock) {
                    // Authentic Winsock2 semantics: WA's sub_58d3d0 requires non-blocking
                    // connect() to return SOCKET_ERROR with WSAEWOULDBLOCK (10035) so it
                    // sets [sock+0xb8]=2 and completes on FD_CONNECT. On Linux/Android,
                    // loopback or fast Wi-Fi can complete immediately (rc==0); defer to
                    // wa_net_poll() so FD_CONNECT + FD_WRITE fire on the next tick.
                    s->connecting = true;
                    s->connected = false;
                    WA_NET_LOG("connect h=%#x -> %s:%u immediate (deferring as WSAEWOULDBLOCK)", wa_arg(c, 0), ipbuf, ntohs(sa.sin_port));
                    st->wsa_last_error = 10035u;
                    wa_ret(c, 3, 0xffffffffu);
                } else {
                    s->connecting = false;
                    s->connected = true;
                    WA_NET_LOG("connect h=%#x -> %s:%u OK (blocking)", wa_arg(c, 0), ipbuf, ntohs(sa.sin_port));
                    st->wsa_last_error = 0u;
                    wa_ret(c, 3, 0u);
                }
            } else if (errno == EINPROGRESS || errno == EAGAIN) {
                s->connecting = true;
                WA_NET_LOG("connect h=%#x -> %s:%u INPROGRESS", wa_arg(c, 0), ipbuf, ntohs(sa.sin_port));
                st->wsa_last_error = 10035u; // WSAEWOULDBLOCK
                wa_ret(c, 3, 0xffffffffu);
            } else {
                st->wsa_last_error = errno_to_wsa(errno);
                WA_NET_LOG("connect h=%#x -> %s:%u FAILED errno=%d (wsa=%u)", wa_arg(c, 0), ipbuf, ntohs(sa.sin_port), errno, st->wsa_last_error);
                wa_ret(c, 3, 0xffffffffu);
            }
            return true;
        }
        if (!strcmp(name, "getsockname") || !strcmp(name, "getpeername")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t addr_va = wa_arg(c, 1), len_va = wa_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 3, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            int rc = !strcmp(name, "getsockname")
                ? getsockname(s->fd, (struct sockaddr*)&sa, &slen)
                : getpeername(s->fd, (struct sockaddr*)&sa, &slen);
            if (rc < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 3, 0xffffffffu);
            } else {
                write_guest_sockaddr_in(c->mem, addr_va, len_va, &sa);
                st->wsa_last_error = 0u;
                wa_ret(c, 3, 0u);
            }
            return true;
        }
        if (!strcmp(name, "ioctlsocket")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t cmd = wa_arg(c, 1), argp_va = wa_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 3, 0xffffffffu); return true; }
            if (cmd == 0x8004667eu) { // FIONBIO
                bool nb = argp_va ? (mem_rd32(c->mem, argp_va) != 0u) : false;
                s->nonblock = nb;
                set_fd_nonblock(s->fd, nb);
                st->wsa_last_error = 0u;
                wa_ret(c, 3, 0u);
            } else if (cmd == 0x4004667fu) { // FIONREAD
                int avail = 0;
                (void)ioctl(s->fd, FIONREAD, &avail);
                if (argp_va) mem_wr32(c->mem, argp_va, (uint32_t)(avail > 0 ? avail : 0));
                st->wsa_last_error = 0u;
                wa_ret(c, 3, 0u);
            } else {
                st->wsa_last_error = 0u;
                wa_ret(c, 3, 0u);
            }
            return true;
        }
        if (!strcmp(name, "getsockopt")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t level = wa_arg(c, 1), optname = wa_arg(c, 2), optval_va = wa_arg(c, 3), optlen_va = wa_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 5, 0xffffffffu); return true; }
            int val = 0;
            socklen_t slen = sizeof(val);
            int rc = 0;
            if (level == 0xffffu) { // SOL_SOCKET
                if (optname == 0x1007u) { // SO_ERROR
                    rc = getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &val, &slen);
                    if (rc == 0) val = (int)errno_to_wsa(val);
                } else if (optname == 0x1008u) { // SO_TYPE
                    val = (s->type == SOCK_DGRAM) ? 2 : 1;
                } else if (optname == 0x0020u) { // SO_BROADCAST
                    rc = getsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &val, &slen);
                } else if (optname == 0x0004u) { // SO_REUSEADDR
                    rc = getsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &val, &slen);
                }
            } else if (level == 6u && optname == 1u) { // IPPROTO_TCP + TCP_NODELAY
                rc = getsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &val, &slen);
            }
            if (rc < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 5, 0xffffffffu);
            } else {
                if (optval_va) mem_wr32(c->mem, optval_va, (uint32_t)val);
                if (optlen_va) mem_wr32(c->mem, optlen_va, 4u);
                st->wsa_last_error = 0u;
                wa_ret(c, 5, 0u);
            }
            return true;
        }
        if (!strcmp(name, "setsockopt")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t level = wa_arg(c, 1), optname = wa_arg(c, 2), optval_va = wa_arg(c, 3), optlen = wa_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 5, 0xffffffffu); return true; }
            int val = (optval_va && optlen >= 4u) ? (int)mem_rd32(c->mem, optval_va)
                    : ((optval_va && optlen >= 1u) ? (int)mem_rd8(c->mem, optval_va) : 1);
            if (level == 0xffffu) { // SOL_SOCKET
                if (optname == 0x0004u) setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));
                else if (optname == 0x0020u) setsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &val, sizeof(val));
                else if (optname == 0x1001u) setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &val, sizeof(val));
                else if (optname == 0x1002u) setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &val, sizeof(val));
                else if (optname == 0x0008u) setsockopt(s->fd, SOL_SOCKET, SO_KEEPALIVE, &val, sizeof(val));
            } else if (level == 6u && optname == 1u) { // IPPROTO_TCP + TCP_NODELAY
                setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val));
            }
            st->wsa_last_error = 0u;
            wa_ret(c, 5, 0u);
            return true;
        }
        if (!strcmp(name, "WSAAsyncSelect")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t hwnd = wa_arg(c, 1), wmsg = wa_arg(c, 2), lev = wa_arg(c, 3);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 4, 0xffffffffu); return true; }
            s->async_hwnd = hwnd;
            s->async_msg = wmsg;
            s->async_mask = lev;
            s->accept_notified = false;
            s->read_notified = false;
            if (lev != 0u) {
                s->nonblock = true;
                set_fd_nonblock(s->fd, true);
                if ((lev & WA_FD_WRITE) && s->connected) s->write_ready_pending = true;
            }
            st->wsa_last_error = 0u;
            wa_ret(c, 4, 0u);
            return true;
        }
        if (!strcmp(name, "send")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t buf_va = wa_arg(c, 1), len = wa_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 4, 0xffffffffu); return true; }
            ssize_t r = send(s->fd, c->mem + buf_va, len, MSG_NOSIGNAL);
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                if (st->wsa_last_error == 10035u) s->write_ready_pending = true;
                wa_ret(c, 4, 0xffffffffu);
            } else {
                st->wsa_last_error = 0u;
                wa_ret(c, 4, (uint32_t)r);
            }
            return true;
        }
        if (!strcmp(name, "recv")) {
            uint32_t h = wa_arg(c, 0);
            WASocket* s = get_sock(st, h);
            uint32_t buf_va = wa_arg(c, 1), len = wa_arg(c, 2), flags = wa_arg(c, 3);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 4, 0xffffffffu); return true; }
            int pflags = (flags & 2u) ? MSG_PEEK : 0;
            if (!(flags & 2u)) s->read_notified = false;
            ssize_t r = recv(s->fd, c->mem + buf_va, len, pflags);
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 4, 0xffffffffu);
            } else {
                if (r > 0 && !(flags & 2u) && s->type == SOCK_STREAM) {
#ifdef TCP_QUICKACK
                    int one = 1;
                    (void)setsockopt(s->fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
                    // Immediately re-arm FD_READ if additional lockstep packets are already buffered
                    int avail = 0;
                    if (s->async_hwnd && (s->async_mask & WA_FD_READ) &&
                        ioctl(s->fd, FIONREAD, &avail) == 0 && avail > 0) {
                        s->read_notified = true;
                        wa_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WA_FD_READ);
                    }
                }
                st->wsa_last_error = 0u;
                wa_ret(c, 4, (uint32_t)r);
            }
            return true;
        }
        if (!strcmp(name, "sendto")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t buf_va = wa_arg(c, 1), len = wa_arg(c, 2), to_va = wa_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 6, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            read_guest_sockaddr_in(c->mem, to_va, &sa);
            ssize_t r = sendto(s->fd, c->mem + buf_va, len, MSG_NOSIGNAL, (struct sockaddr*)&sa, sizeof(sa));
            // On Android phones with mobile data + Wi-Fi or hotspot active, 255.255.255.255
            // broadcasts can miss the Wi-Fi LAN interface; mirror onto the Wi-Fi subnet broadcast!
            if (s->type == SOCK_DGRAM && sa.sin_addr.s_addr == htonl(INADDR_BROADCAST)) {
                uint32_t wb = find_wifi_broadcast_ipv4();
                if (wb) {
                    struct sockaddr_in bsa = sa;
                    bsa.sin_addr.s_addr = wb;
                    ssize_t r2 = sendto(s->fd, c->mem + buf_va, len, MSG_NOSIGNAL, (struct sockaddr*)&bsa, sizeof(bsa));
                    if (r < 0 && r2 >= 0) r = r2;
                }
            }
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 6, 0xffffffffu);
            } else {
                st->wsa_last_error = 0u;
                wa_ret(c, 6, (uint32_t)r);
            }
            return true;
        }
        if (!strcmp(name, "recvfrom")) {
            WASocket* s = get_sock(st, wa_arg(c, 0));
            uint32_t buf_va = wa_arg(c, 1), len = wa_arg(c, 2), from_va = wa_arg(c, 4), fromlen_va = wa_arg(c, 5);
            if (!s) { st->wsa_last_error = 10038u; wa_ret(c, 6, 0xffffffffu); return true; }
            s->read_notified = false;
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            ssize_t r = recvfrom(s->fd, c->mem + buf_va, len, 0, (struct sockaddr*)&sa, &slen);
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wa_ret(c, 6, 0xffffffffu);
            } else {
                write_guest_sockaddr_in(c->mem, from_va, fromlen_va, &sa);
                st->wsa_last_error = 0u;
                wa_ret(c, 6, (uint32_t)r);
            }
            return true;
        }
        return false;
    }

    if (!strcasecmp(dll, "WININET.dll")) {
        if (!strcmp(name, "InternetOpenA")) { wa_ret(c, 5, 0); return true; }
        if (!strcmp(name, "InternetConnectA")) { wa_ret(c, 8, 0); return true; }
        if (!strcmp(name, "HttpOpenRequestA")) { wa_ret(c, 8, 0); return true; }
        if (!strcmp(name, "HttpSendRequestA")) { wa_ret(c, 5, 0); return true; }
        if (!strcmp(name, "HttpQueryInfoA")) { wa_ret(c, 5, 0); return true; }
        if (!strcmp(name, "InternetReadFile")) { wa_ret(c, 4, 0); return true; }
        if (!strcmp(name, "InternetCloseHandle")) { wa_ret(c, 1, 1); return true; }
        return false;
    }
    return false;
}
