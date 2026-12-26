#include "wa_runtime.h"
#include <string.h>

// Offline stubs for WSOCK32.dll, WS2_32.dll, WININET.dll, and steam_api.dll.
// Keeps Single Player, Missions, Training, Deathmatch, Editors, and Pass-and-Play
// Hotseat working cleanly offline; real POSIX socket bridge can replace this in M7.
bool wa_net_call(WAProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcasecmp(dll, "steam_api.dll")) {
        if (!strcmp(name, "SteamAPI_RestartAppIfNecessary")) { wa_ret(c, 1, 0); return true; }
        if (!strcmp(name, "SteamAPI_Init")) { wa_ret(c, 0, 0); return true; } // cdecl? steam_api is cdecl!
        // Note: steam_api.dll uses cdecl (0 stack pop on return)
        c->eax = 0;
        (void)pop32(c);
        return true;
    }

    if (!strcasecmp(dll, "WSOCK32.dll") || !strcasecmp(dll, "WS2_32.dll")) {
        if (!strcmp(name, "WSAStartup")) {
            uint32_t lp = wa_arg(c, 1);
            if (lp) memset(c->mem + lp, 0, 400);
            wa_ret(c, 2, 0);
            return true;
        }
        if (!strcmp(name, "WSACleanup")) { wa_ret(c, 0, 0); return true; }
        if (!strcmp(name, "WSAGetLastError")) { wa_ret(c, 0, 10051u); return true; } // WSAENETUNREACH
        if (!strcmp(name, "WSASetLastError")) { wa_ret(c, 1, 0); return true; }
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
        if (!strcmp(name, "inet_addr")) { wa_ret(c, 1, 0xffffffffu); return true; }
        if (!strcmp(name, "inet_ntoa")) {
            uint32_t va = wa_heap_alloc(p, 16, true);
            strcpy((char*)(c->mem + va), "127.0.0.1");
            wa_ret(c, 1, va);
            return true;
        }
        if (!strcmp(name, "gethostname")) {
            uint32_t buf = wa_arg(c, 0), len = wa_arg(c, 1);
            if (buf && len > 0) snprintf((char*)(c->mem + buf), len, "android");
            wa_ret(c, 2, 0);
            return true;
        }
        if (!strcmp(name, "gethostbyname")) { wa_ret(c, 1, 0); return true; }
        if (!strcmp(name, "socket")) { wa_ret(c, 3, 0xffffffffu); return true; }
        if (!strcmp(name, "closesocket")) { wa_ret(c, 1, 0); return true; }
        if (!strcmp(name, "bind") || !strcmp(name, "connect") || !strcmp(name, "getsockname") || !strcmp(name, "getpeername")) {
            wa_ret(c, 3, 0xffffffffu); return true;
        }
        if (!strcmp(name, "listen")) { wa_ret(c, 2, 0xffffffffu); return true; }
        if (!strcmp(name, "ioctlsocket")) { wa_ret(c, 3, 0xffffffffu); return true; }
        if (!strcmp(name, "setsockopt")) { wa_ret(c, 5, 0xffffffffu); return true; }
        if (!strcmp(name, "send") || !strcmp(name, "recv") || !strcmp(name, "WSAAsyncSelect")) {
            wa_ret(c, 4, 0xffffffffu); return true;
        }
        if (!strcmp(name, "sendto") || !strcmp(name, "recvfrom")) {
            wa_ret(c, 6, 0xffffffffu); return true;
        }
        if (!strcmp(name, "WSAAccept")) { wa_ret(c, 5, 0xffffffffu); return true; }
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
