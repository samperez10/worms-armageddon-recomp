#define _GNU_SOURCE
#include "wa_runtime.h"
#include "wa_images.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint32_t monotonic_ms(void) {
    return (uint32_t)(monotonic_us() / 1000ull);
}

uint64_t wa_now_us(WAProcess* p) {
#ifdef WA_ANDROID_APP
    uint64_t now = monotonic_us();
    uint64_t sub = p->boot_us + p->paused_us;
    return (now >= sub) ? (now - sub) : 0ull;
#else
    return (uint64_t)((monotonic_ms() - p->boot_ms) + (uint32_t)p->time_offset_ms) * 1000ull;
#endif
}

uint32_t wa_now_ms(WAProcess* p) {
#ifdef WA_ANDROID_APP
    return (uint32_t)(wa_now_us(p) / 1000ull);
#else
    return (monotonic_ms() - p->boot_ms) + (uint32_t)p->time_offset_ms;
#endif
}

// ---------------- Heap Allocator (32-byte header with size + power-of-2 freelist) ----------------
static unsigned size_bucket(uint32_t total) {
    unsigned b = 0;
    uint32_t cap = 32u;
    while (cap < total && b < 26) { cap <<= 1; b++; }
    return b;
}

uint32_t wa_heap_alloc(WAProcess* p, uint32_t bytes, bool zero) {
    if (bytes == 0) bytes = 1;
    uint32_t total = (bytes + 16u + 15u) & ~15u;
    unsigned b = size_bucket(total);
    uint32_t cap = 32u << b;
    uint32_t blk = 0;
    if (p->free_blocks[b]) {
        blk = p->free_blocks[b];
        p->free_blocks[b] = mem_rd32(p->cpu.mem, blk + 8u);
    } else {
        if (p->heap_next + cap >= WA_HEAP_LIMIT) return 0;
        blk = p->heap_next;
        p->heap_next += cap;
    }
    mem_wr32(p->cpu.mem, blk + 0u, 0x57414850u); // 'WAHP'
    mem_wr32(p->cpu.mem, blk + 4u, bytes);
    mem_wr32(p->cpu.mem, blk + 8u, b);
    uint32_t ptr = blk + 16u;
    if (zero) memset(p->cpu.mem + ptr, 0, bytes);
    return ptr;
}

uint32_t wa_heap_size(WAProcess* p, uint32_t ptr) {
    if (ptr < WA_HEAP_START + 16u || ptr >= WA_HEAP_LIMIT) return 0;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(p->cpu.mem, blk) != 0x57414850u) return 0;
    return mem_rd32(p->cpu.mem, blk + 4u);
}

bool wa_heap_free(WAProcess* p, uint32_t ptr) {
    if (!ptr) return true;
    if (ptr < WA_HEAP_START + 16u || ptr >= WA_HEAP_LIMIT) return true;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(p->cpu.mem, blk) != 0x57414850u) return true;
    unsigned b = mem_rd32(p->cpu.mem, blk + 8u);
    if (b >= 27) return true;
    mem_wr32(p->cpu.mem, blk + 0u, 0x46524545u); // 'FREE'
    mem_wr32(p->cpu.mem, blk + 8u, p->free_blocks[b]);
    p->free_blocks[b] = blk;
    return true;
}

uint32_t wa_heap_realloc(WAProcess* p, uint32_t ptr, uint32_t bytes, bool zero) {
    if (!ptr) return wa_heap_alloc(p, bytes, zero);
    uint32_t old_sz = wa_heap_size(p, ptr);
    uint32_t np = wa_heap_alloc(p, bytes, zero);
    if (!np) return 0;
    uint32_t copy_sz = old_sz < bytes ? old_sz : bytes;
    if (copy_sz) memcpy(p->cpu.mem + np, p->cpu.mem + ptr, copy_sz);
    wa_heap_free(p, ptr);
    return np;
}

// ---------------- Dynamic GetProcAddress Thunk Table ----------------
uint32_t wa_register_thunk(WAProcess* p, const char* dll, const char* name) {
    for (uint32_t i = 0; i < p->thunk_count; i++) {
        if (!strcasecmp(p->thunks[i].dll, dll) && !strcmp(p->thunks[i].name, name)) {
            return WA_THUNK_BASE + i * 4u;
        }
    }
    if (p->thunk_count >= WA_MAX_THUNKS) return 0;
    uint32_t idx = p->thunk_count++;
    snprintf(p->thunks[idx].dll, sizeof(p->thunks[idx].dll), "%s", dll);
    snprintf(p->thunks[idx].name, sizeof(p->thunks[idx].name), "%s", name);
    return WA_THUNK_BASE + idx * 4u;
}

// ---------------- Case-Insensitive VFS & Writable Overlay ----------------
static void mkdir_p(const char* path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* s = tmp + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            mkdir(tmp, 0755);
            *s = '/';
        }
    }
    mkdir(tmp, 0755);
}

static bool resolve_ci_under(const char* root, const char* rel, char* out, size_t cap) {
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", root);
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", rel);
    char* saveptr = NULL;
    char* seg = strtok_r(copy, "/", &saveptr);
    while (seg) {
        if (strcmp(seg, ".") == 0 || seg[0] == '\0') {
            seg = strtok_r(NULL, "/", &saveptr);
            continue;
        }
        char direct[1024];
        snprintf(direct, sizeof(direct), "%s/%s", cur, seg);
        struct stat st;
        if (stat(direct, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", direct);
        } else {
            DIR* d = opendir(cur);
            if (!d) return false;
            bool found = false;
            struct dirent* de;
            while ((de = readdir(d)) != NULL) {
                if (strcasecmp(de->d_name, seg) == 0) {
                    snprintf(direct, sizeof(direct), "%s/%s", cur, de->d_name);
                    snprintf(cur, sizeof(cur), "%s", direct);
                    found = true;
                    break;
                }
            }
            closedir(d);
            if (!found) return false;
        }
        seg = strtok_r(NULL, "/", &saveptr);
    }
    snprintf(out, cap, "%s", cur);
    return true;
}

bool wa_resolve_path(WAProcess* p, const char* win_path, bool for_write, char* out, size_t cap) {
    if (!win_path || !win_path[0]) return false;
    char rel[1024];
    size_t n = 0;
    for (const char* s = win_path; *s && n + 1 < sizeof(rel); s++) {
        rel[n++] = (*s == '\\') ? '/' : *s;
    }
    rel[n] = '\0';

    // Strip leading C:/WA/ or C:/ and collapse //, /./, and ..
    const char* raw_r = rel;
    if (strncasecmp(raw_r, "c:/wa/", 6) == 0) raw_r += 6;
    else if (strncasecmp(raw_r, "c:/", 3) == 0) raw_r += 3;
    while (*raw_r == '/') raw_r++;

    char norm_copy[1024], norm_rel[1024];
    snprintf(norm_copy, sizeof(norm_copy), "%s", raw_r);
    char* segs[64];
    int depth = 0;
    char* saveptr = NULL;
    for (char* seg = strtok_r(norm_copy, "/", &saveptr); seg; seg = strtok_r(NULL, "/", &saveptr)) {
        if (seg[0] == '\0' || strcmp(seg, ".") == 0) continue;
        if (strcmp(seg, "..") == 0) { if (depth > 0) depth--; continue; }
        if (depth < 64) segs[depth++] = seg;
    }
    size_t np = 0;
    for (int i = 0; i < depth; i++) {
        if (i > 0 && np + 1 < sizeof(norm_rel)) norm_rel[np++] = '/';
        size_t sl = strlen(segs[i]);
        if (np + sl >= sizeof(norm_rel)) sl = sizeof(norm_rel) - np - 1;
        memcpy(norm_rel + np, segs[i], sl);
        np += sl;
    }
    norm_rel[np] = '\0';
    const char* r = norm_rel;

    if (p->save_dir && p->save_dir[0]) {
        char candidate[1024];
        if (!for_write && resolve_ci_under(p->save_dir, r, candidate, sizeof(candidate))) {
            snprintf(out, cap, "%s", candidate);
            return true;
        }
        if (for_write) {
            snprintf(out, cap, "%s/%s", p->save_dir, r);
            char dir[1024];
            snprintf(dir, sizeof(dir), "%s", out);
            char* slash = strrchr(dir, '/');
            if (slash) { *slash = '\0'; mkdir_p(dir); }
            return true;
        }
    }
    if (p->game_dir && p->game_dir[0]) {
        if (resolve_ci_under(p->game_dir, r, out, cap)) return true;
        snprintf(out, cap, "%s/%s", p->game_dir, r);
        if (for_write) {
            char dir[1024];
            snprintf(dir, sizeof(dir), "%s", out);
            char* slash = strrchr(dir, '/');
            if (slash) { *slash = '\0'; mkdir_p(dir); }
        }
        return false;
    }
    return false;
}

// ---------------- PE .rsrc Resource Tree Reader ----------------
static bool rsrc_name_matches(const uint8_t* mem, uint32_t rsrc_base, uint32_t name_field,
                              uint32_t want_id, const char* want_name) {
    if (want_name) {
        if (!(name_field & 0x80000000u)) return false;
        uint32_t va = rsrc_base + (name_field & 0x7fffffffu);
        uint16_t len = mem_rd16(mem, va);
        if (strlen(want_name) != len) return false;
        for (uint16_t i = 0; i < len; i++) {
            char ch = (char)(mem_rd16(mem, va + 2u + i * 2u) & 0xffu);
            if (tolower((unsigned char)ch) != tolower((unsigned char)want_name[i])) return false;
        }
        return true;
    }
    return !(name_field & 0x80000000u) && name_field == want_id;
}

static bool rsrc_find_entry(const uint8_t* mem, uint32_t rsrc_base, uint32_t dir_va,
                            uint32_t want_id, const char* want_name,
                            bool first_any, uint32_t* out_offset) {
    uint16_t n_named = mem_rd16(mem, dir_va + 12u);
    uint16_t n_id = mem_rd16(mem, dir_va + 14u);
    uint32_t total = (uint32_t)n_named + (uint32_t)n_id;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t e_va = dir_va + 16u + i * 8u;
        uint32_t name_field = mem_rd32(mem, e_va);
        uint32_t off_field = mem_rd32(mem, e_va + 4u);
        if (first_any || rsrc_name_matches(mem, rsrc_base, name_field, want_id, want_name)) {
            *out_offset = off_field;
            return true;
        }
    }
    return false;
}

bool wa_find_resource(WAProcess* p, uint32_t type_id, const char* type_name,
                      uint32_t res_id, const char* res_name,
                      uint32_t* out_data_va, uint32_t* out_size) {
    const uint8_t* mem = p->cpu.mem;
    uint32_t base = WA_EXE_IMAGE_BASE;
    uint32_t pe_off = mem_rd32(mem, base + 0x3cu);
    uint32_t rsrc_rva = mem_rd32(mem, base + pe_off + 0x88u); // DataDirectory[2] = RESOURCE
    if (!rsrc_rva) return false;
    uint32_t rsrc_base = base + rsrc_rva;

    uint32_t lvl1 = 0, lvl2 = 0, lvl3 = 0;
    if (!rsrc_find_entry(mem, rsrc_base, rsrc_base, type_id, type_name, false, &lvl1)) return false;
    if (!(lvl1 & 0x80000000u)) return false;
    if (!rsrc_find_entry(mem, rsrc_base, rsrc_base + (lvl1 & 0x7fffffffu), res_id, res_name, false, &lvl2)) return false;
    if (!(lvl2 & 0x80000000u)) return false;
    if (!rsrc_find_entry(mem, rsrc_base, rsrc_base + (lvl2 & 0x7fffffffu), 0, NULL, true, &lvl3)) return false;
    if (lvl3 & 0x80000000u) return false;
    uint32_t data_entry = rsrc_base + lvl3;
    uint32_t data_rva = mem_rd32(mem, data_entry + 0u);
    uint32_t data_sz = mem_rd32(mem, data_entry + 4u);
    if (out_data_va) *out_data_va = base + data_rva;
    if (out_size) *out_size = data_sz;
    return true;
}

// ---------------- Virtual Registry (Pre-seeded with WA 3.8.1 OpenGL 32-bit Software Palette) ----------------
static void reg_set_dword(WAProcess* p, const char* key, const char* name, uint32_t val) {
    for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
        if (p->reg_entries[i].used && !strcasecmp(p->reg_entries[i].key, key) && !strcasecmp(p->reg_entries[i].name, name)) {
            p->reg_entries[i].type = 4;
            p->reg_entries[i].dword_val = val;
            return;
        }
    }
    for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
        if (!p->reg_entries[i].used) {
            p->reg_entries[i].used = true;
            snprintf(p->reg_entries[i].key, sizeof(p->reg_entries[i].key), "%s", key);
            snprintf(p->reg_entries[i].name, sizeof(p->reg_entries[i].name), "%s", name);
            p->reg_entries[i].type = 4;
            p->reg_entries[i].dword_val = val;
            return;
        }
    }
}

static void reg_set_sz(WAProcess* p, const char* key, const char* name, const char* val) {
    for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
        if (p->reg_entries[i].used && !strcasecmp(p->reg_entries[i].key, key) && !strcasecmp(p->reg_entries[i].name, name)) {
            p->reg_entries[i].type = 1;
            snprintf((char*)p->reg_entries[i].data, sizeof(p->reg_entries[i].data), "%s", val);
            p->reg_entries[i].data_len = (uint32_t)strlen(val) + 1u;
            return;
        }
    }
    for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
        if (!p->reg_entries[i].used) {
            p->reg_entries[i].used = true;
            snprintf(p->reg_entries[i].key, sizeof(p->reg_entries[i].key), "%s", key);
            snprintf(p->reg_entries[i].name, sizeof(p->reg_entries[i].name), "%s", name);
            p->reg_entries[i].type = 1;
            snprintf((char*)p->reg_entries[i].data, sizeof(p->reg_entries[i].data), "%s", val);
            p->reg_entries[i].data_len = (uint32_t)strlen(val) + 1u;
            return;
        }
    }
}

static WARegEntry* reg_find(WAProcess* p, const char* key, const char* name) {
    for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
        if (p->reg_entries[i].used && !strcasecmp(p->reg_entries[i].key, key) && !strcasecmp(p->reg_entries[i].name, name)) {
            return &p->reg_entries[i];
        }
    }
    return NULL;
}

static void wa_registry_save(WAProcess* p) {
    if (!p->save_dir || !p->save_dir[0]) return;
    mkdir_p(p->save_dir);
    char path[1024];
    snprintf(path, sizeof(path), "%s/wa_registry.ini", p->save_dir);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
        WARegEntry* e = &p->reg_entries[i];
        if (!e->used) continue;
        if (e->type == 4u) {
            fprintf(f, "D|%s|%s|%u\n", e->key, e->name, e->dword_val);
        } else if (e->type == 1u) {
            fprintf(f, "S|%s|%s|%s\n", e->key, e->name, (const char*)e->data);
        } else {
            fprintf(f, "B|%s|%s|", e->key, e->name);
            for (uint32_t j = 0; j < e->data_len; j++) fprintf(f, "%02x", e->data[j]);
            fprintf(f, "\n");
        }
    }
    fclose(f);
}

static void wa_registry_load(WAProcess* p) {
    if (!p->save_dir || !p->save_dir[0]) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/wa_registry.ini", p->save_dir);
    FILE* f = fopen(path, "rb");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char* p1 = strchr(line, '|'); if (!p1) continue; *p1++ = '\0';
        char* p2 = strchr(p1, '|'); if (!p2) continue; *p2++ = '\0';
        char* p3 = strchr(p2, '|'); if (!p3) continue; *p3++ = '\0';
        if (line[0] == 'D') {
            reg_set_dword(p, p1, p2, (uint32_t)strtoul(p3, NULL, 10));
        } else if (line[0] == 'S') {
            reg_set_sz(p, p1, p2, p3);
        } else if (line[0] == 'B') {
            for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
                if (!p->reg_entries[i].used || (!strcasecmp(p->reg_entries[i].key, p1) && !strcasecmp(p->reg_entries[i].name, p2))) {
                    WARegEntry* e = &p->reg_entries[i];
                    e->used = true;
                    snprintf(e->key, sizeof(e->key), "%s", p1);
                    snprintf(e->name, sizeof(e->name), "%s", p2);
                    e->type = 3u;
                    uint32_t blen = (uint32_t)strlen(p3) / 2u;
                    if (blen > sizeof(e->data)) blen = sizeof(e->data);
                    for (uint32_t j = 0; j < blen; j++) {
                        unsigned v = 0; sscanf(p3 + j * 2u, "%2x", &v);
                        e->data[j] = (uint8_t)v;
                    }
                    e->data_len = blen;
                    break;
                }
            }
        }
    }
    fclose(f);
}

static void seed_default_registry(WAProcess* p) {
    const char* opt = "Software\\Team17SoftwareLTD\\WormsArmageddon\\Options";
    wa_registry_load(p);
    // Always enforce our OpenGL 32-bit Software Palette renderer so DirectDraw is never picked
    reg_set_dword(p, opt, "Renderer", 5u);
    reg_set_dword(p, opt, "HardwareRendering", 1u);
    reg_set_dword(p, opt, "WindowedMode", 0u);
    reg_set_dword(p, opt, "FrontendUseDesktopWindow", 0u);
    reg_set_dword(p, opt, "DisplayDepth", 32u);
    reg_set_dword(p, opt, "SkipIntro", 1u);
    // Set defaults only if not already persisted
    bool has_x = false;
    for (int i = 0; i < WA_MAX_REG_ENTRIES; i++) {
        if (p->reg_entries[i].used && !strcasecmp(p->reg_entries[i].key, opt) && !strcasecmp(p->reg_entries[i].name, "DisplayXSize")) {
            has_x = true; break;
        }
    }
    if (!has_x) {
        reg_set_dword(p, opt, "DisplayXSize", 800u);
        reg_set_dword(p, opt, "DisplayYSize", 600u);
    }
    reg_set_sz(p, "Software\\Team17SoftwareLTD\\WormsArmageddon", "PATH", "C:\\WA");
    reg_set_sz(p, "Software\\Team17SoftwareLTD\\WormsArmageddon", "CD", "C:\\WA");
}

static void patch_pe_iat_thunks(WAProcess* p) {
    uint8_t* mem = p->cpu.mem;
    uint32_t base = WA_EXE_IMAGE_BASE;
    uint32_t pe_off = mem_rd32(mem, base + 0x3cu);
    uint32_t imp_rva = mem_rd32(mem, base + pe_off + 0x80u); // DataDirectory[1] = IMPORT
    if (!imp_rva) return;
    for (uint32_t desc = base + imp_rva;; desc += 20u) {
        uint32_t oft = mem_rd32(mem, desc + 0u);
        uint32_t name_rva = mem_rd32(mem, desc + 12u);
        uint32_t ft = mem_rd32(mem, desc + 16u);
        if (!name_rva && !ft) break;
        const char* dll = (const char*)(mem + base + name_rva);
        uint32_t src_va = base + (oft ? oft : ft);
        uint32_t iat_va = base + ft;
        for (uint32_t i = 0;; i++) {
            uint32_t ent = mem_rd32(mem, src_va + i * 4u);
            if (!ent) break;
            char pname[96];
            if (ent & 0x80000000u) {
                snprintf(pname, sizeof(pname), "ord_%u", ent & 0xffffu);
            } else {
                snprintf(pname, sizeof(pname), "%s", (const char*)(mem + base + ent + 2u));
            }
            uint32_t thunk = wa_register_thunk(p, dll, pname);
            if (thunk) mem_wr32(mem, iat_va + i * 4u, thunk);
        }
    }
}

// ---------------- Process Init & Teardown ----------------
void wa_process_init(WAProcess* p, uint8_t* arena, const char* game_dir, const char* save_dir) {
    memset(p, 0, sizeof(*p));
    p->cpu.mem = arena;
    p->cpu.esp = WA_STACK_TOP;
    p->cpu.mxcsr = 0x1f80u;
    p->cpu.fpu_cw = 0x037fu;
    p->cpu.fpu_tags = 0xffffu;
    p->cpu.fs0 = UINT32_MAX;
    p->cpu.teb_self = WA_TEB_VA;
    p->cpu.eflags = 2u;
    p->game_dir = game_dir;
    p->save_dir = save_dir;
    p->heap_next = WA_HEAP_START;
    p->boot_us = monotonic_us();
    p->boot_ms = (uint32_t)(p->boot_us / 1000ull);
    p->next_hwnd = 0x00010000u;
    p->fb_width = 640u;
    p->fb_height = 480u;
    p->fb_rgba = (uint32_t*)calloc(640u * 480u, sizeof(uint32_t));

    // Seed synthetic TEB, command line, and environment block
    mem_wr32(arena, WA_TEB_VA + 0x00u, UINT32_MAX);
    mem_wr32(arena, WA_TEB_VA + 0x04u, WA_STACK_TOP);
    mem_wr32(arena, WA_TEB_VA + 0x08u, 0x00080000u);
    mem_wr32(arena, WA_TEB_VA + 0x18u, WA_TEB_VA);
    mem_wr32(arena, WA_TEB_VA + 0x20u, 0x1000u); // PID
    mem_wr32(arena, WA_TEB_VA + 0x24u, 0x1004u); // TID
    strcpy((char*)(arena + WA_CMDLINE_VA), "\"C:\\WA\\WA.exe\"");
    const char* env = "PATH=C:\\WA\0TEMP=C:\\WA\\User\0TMP=C:\\WA\\User\0WINDIR=C:\\WINDOWS\0";
    memcpy(arena + WA_ENV_VA, env, 62);
    arena[WA_ENV_VA + 62] = 0;

    patch_pe_iat_thunks(p);
    seed_default_registry(p);
    wa_gdi_init(p);
    wa_ui_init(p);
}

void wa_set_resolution(WAProcess* p, uint32_t w, uint32_t h) {
    if (!p || w < 640 || h < 480 || w > 2560 || h > 1600) return;
    const char* opt = "Software\\Team17SoftwareLTD\\WormsArmageddon\\Options";
    reg_set_dword(p, opt, "DisplayXSize", w);
    reg_set_dword(p, opt, "DisplayYSize", h);
    // Also sync WA.exe's cached display-size globals (0x0088c7ec / 0x0088c7f0) so
    // resolution changes take effect on the very next match without restarting!
    if (p->cpu.mem) {
        mem_wr32(p->cpu.mem, 0x0088c7ecu, w);
        mem_wr32(p->cpu.mem, 0x0088c7f0u, h);
    }
    wa_registry_save(p);
}

void wa_process_destroy(WAProcess* p) {
    wa_coroutine_destroy_all(p);
    wa_net_destroy(p);
    wa_audio_destroy(p);
    wa_leadtools_destroy();
    wa_registry_save(p);
    wa_vfs_destroy(p);
    for (int i = 0; i < WA_MAX_FILES; i++) {
        if (p->files[i].fp) { fclose(p->files[i].fp); p->files[i].fp = NULL; }
    }
    for (int i = 0; i < WA_MAX_FINDS; i++) {
        if (p->finds[i].active) {
            for (uint32_t j = 0; j < p->finds[i].count; j++) free(p->finds[i].entries[j]);
            free(p->finds[i].entries);
            free(p->finds[i].is_dirs);
            free(p->finds[i].sizes);
            p->finds[i].active = false;
        }
    }
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        free(p->windows[i].lb_items);
        p->windows[i].lb_items = NULL;
    }
    for (int i = 0; i < WA_MAX_GDI_OBJS; i++) {
        free(p->gdi_objs[i].host_pixels);
        p->gdi_objs[i].host_pixels = NULL;
    }
    free(p->fb_rgba); p->fb_rgba = NULL;
    free(p->gl_tex_rgba); p->gl_tex_rgba = NULL;
}

// ---------------- ADVAPI32.dll ----------------
static const char* reg_root_prefix(uint32_t hkey) {
    if (hkey == 0x80000001u || hkey == 0x80000002u || hkey == 0x80000000u) return "";
    return NULL;
}

static void reg_join(WAProcess* p, uint32_t hkey, const char* sub, char* out, size_t cap) {
    const char* base = reg_root_prefix(hkey);
    if (!base && hkey >= 0x5000u && hkey < 0x5000u + WA_MAX_REG_HANDLES && p->reg_handles[hkey - 0x5000u].used) {
        base = p->reg_handles[hkey - 0x5000u].path;
    }
    if (!base) base = "";
    if (base[0] && sub && sub[0]) snprintf(out, cap, "%s\\%s", base, sub);
    else if (sub && sub[0]) snprintf(out, cap, "%s", sub);
    else snprintf(out, cap, "%s", base);
}

static uint32_t reg_alloc_handle(WAProcess* p, const char* full_path) {
    for (int i = 0; i < WA_MAX_REG_HANDLES; i++) {
        if (!p->reg_handles[i].used) {
            p->reg_handles[i].used = true;
            snprintf(p->reg_handles[i].path, sizeof(p->reg_handles[i].path), "%s", full_path);
            return 0x5000u + (uint32_t)i;
        }
    }
    return 0;
}

bool wa_advapi32_call(WAProcess* p, const char* name) {
    CpuContext* c = &p->cpu;
    if (!strcmp(name, "RegOpenKeyExA") || !strcmp(name, "RegOpenKeyA")) {
        bool ex = !strcmp(name, "RegOpenKeyExA");
        uint32_t hkey = wa_arg(c, 0), sub_va = wa_arg(c, 1);
        uint32_t phk = wa_arg(c, ex ? 4 : 2);
        const char* sub = sub_va ? (const char*)(c->mem + sub_va) : "";
        char full[256];
        reg_join(p, hkey, sub, full, sizeof(full));
        uint32_t h = reg_alloc_handle(p, full);
        if (phk) mem_wr32(c->mem, phk, h);
        wa_ret(c, ex ? 5 : 3, h ? 0u : 2u);
        return true;
    }
    if (!strcmp(name, "RegCreateKeyExA") || !strcmp(name, "RegCreateKeyA")) {
        bool ex = !strcmp(name, "RegCreateKeyExA");
        uint32_t hkey = wa_arg(c, 0), sub_va = wa_arg(c, 1);
        uint32_t phk = wa_arg(c, ex ? 7 : 2);
        uint32_t disp = ex ? wa_arg(c, 8) : 0;
        const char* sub = sub_va ? (const char*)(c->mem + sub_va) : "";
        char full[256];
        reg_join(p, hkey, sub, full, sizeof(full));
        uint32_t h = reg_alloc_handle(p, full);
        if (phk) mem_wr32(c->mem, phk, h);
        if (disp) mem_wr32(c->mem, disp, 2u); // REG_OPENED_EXISTING_KEY
        wa_ret(c, ex ? 9 : 3, h ? 0u : 5u);
        return true;
    }
    if (!strcmp(name, "RegCloseKey")) {
        uint32_t h = wa_arg(c, 0);
        if (h >= 0x5000u && h < 0x5000u + WA_MAX_REG_HANDLES) p->reg_handles[h - 0x5000u].used = false;
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "RegQueryValueExA")) {
        uint32_t h = wa_arg(c, 0), vn_va = wa_arg(c, 1), type_va = wa_arg(c, 3), data_va = wa_arg(c, 4), len_va = wa_arg(c, 5);
        char key[256]; reg_join(p, h, "", key, sizeof(key));
        const char* vn = vn_va ? (const char*)(c->mem + vn_va) : "";
        WARegEntry* e = reg_find(p, key, vn);
        if (!e) { wa_ret(c, 6, 2u); return true; } // ERROR_FILE_NOT_FOUND
        if (type_va) mem_wr32(c->mem, type_va, e->type);
        uint32_t need = (e->type == 4u) ? 4u : e->data_len;
        uint32_t avail = len_va ? mem_rd32(c->mem, len_va) : need;
        if (len_va) mem_wr32(c->mem, len_va, need);
        if (data_va) {
            if (avail < need) { wa_ret(c, 6, 234u); return true; }
            if (e->type == 4u) mem_wr32(c->mem, data_va, e->dword_val);
            else memcpy(c->mem + data_va, e->data, need);
        }
        wa_ret(c, 6, 0);
        return true;
    }
    if (!strcmp(name, "RegSetValueExA")) {
        uint32_t h = wa_arg(c, 0), vn_va = wa_arg(c, 1), type = wa_arg(c, 3), data_va = wa_arg(c, 4), len = wa_arg(c, 5);
        char key[256]; reg_join(p, h, "", key, sizeof(key));
        const char* vn = vn_va ? (const char*)(c->mem + vn_va) : "";
        if (type == 4u && data_va) {
            reg_set_dword(p, key, vn, mem_rd32(c->mem, data_va));
        } else if (type == 1u && data_va) {
            reg_set_sz(p, key, vn, (const char*)(c->mem + data_va));
        } else if (data_va) {
            reg_set_sz(p, key, vn, "");
            WARegEntry* e = reg_find(p, key, vn);
            if (e) {
                e->type = type;
                uint32_t cl = len < sizeof(e->data) ? len : (uint32_t)sizeof(e->data);
                memcpy(e->data, c->mem + data_va, cl);
                e->data_len = cl;
            }
        }
        wa_registry_save(p);
        wa_ret(c, 6, 0);
        return true;
    }
    if (!strcmp(name, "RegQueryValueA")) { wa_ret(c, 4, 2u); return true; }
    if (!strcmp(name, "RegSetValueA")) { wa_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "RegDeleteValueA") || !strcmp(name, "RegDeleteKeyA")) { wa_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "RegEnumKeyA")) { wa_ret(c, 4, 259u); return true; } // ERROR_NO_MORE_ITEMS
    if (!strcmp(name, "RegEnumKeyExA")) { wa_ret(c, 8, 259u); return true; }
    if (!strcmp(name, "GetUserNameA")) {
        extern uint32_t wa_net_get_local_ipv4(void);
        uint32_t buf = wa_arg(c, 0), len_va = wa_arg(c, 1);
        if (buf && len_va) {
            const char* env_name = getenv("WA_PLAYER_NAME");
            char uname[20];
            if (env_name && env_name[0]) {
                snprintf(uname, sizeof(uname), "%.15s", env_name);
            } else {
                uint32_t ip_net = wa_net_get_local_ipv4();
                uint8_t b0 = (uint8_t)(ip_net & 0xffu);
                uint8_t b3 = (uint8_t)((ip_net >> 24) & 0xffu);
                if (b0 != 127u && b3 != 0u) {
                    snprintf(uname, sizeof(uname), "Worm%u", (unsigned)b3);
                } else {
                    snprintf(uname, sizeof(uname), "Worm%u", (unsigned)(100u + ((unsigned)getpid() % 900u)));
                }
            }
            uint32_t cap = mem_rd32(c->mem, len_va);
            uint32_t n = (uint32_t)strlen(uname);
            if (cap > 0u) {
                if (n >= cap) n = cap - 1u;
                memcpy(c->mem + buf, uname, n);
                mem_wr8(c->mem, buf + n, 0u);
            }
            mem_wr32(c->mem, len_va, n + 1u);
        }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "CryptAcquireContextA")) {
        uint32_t ph = wa_arg(c, 0);
        if (ph) mem_wr32(c->mem, ph, 0x66000001u);
        wa_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "CryptReleaseContext")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "CryptGenRandom")) {
        uint32_t len = wa_arg(c, 1), buf = wa_arg(c, 2);
        static uint32_t rng = 0x12345678u;
        for (uint32_t i = 0; i < len; i++) {
            rng = rng * 1664525u + 1013904223u;
            c->mem[buf + i] = (uint8_t)(rng >> 24);
        }
        wa_ret(c, 3, 1u);
        return true;
    }
    return false;
}

// ---------------- KERNEL32.dll ----------------
static int alloc_file_slot(WAProcess* p) {
    for (int i = 1; i < WA_MAX_FILES; i++) {
        if (!p->files[i].fp) return i;
    }
    return -1;
}

FILE* wa_get_file_fp(WAProcess* p, uint32_t handle) {
    if (handle >= 0x1001u && handle < 0x1000u + WA_MAX_FILES) {
        return p->files[handle - 0x1000u].fp;
    }
    return NULL;
}

static void unix_to_filetime(time_t t, uint32_t* lo, uint32_t* hi) {
    uint64_t ft = ((uint64_t)t + 11644473600ull) * 10000000ull;
    if (lo) *lo = (uint32_t)(ft & 0xffffffffu);
    if (hi) *hi = (uint32_t)(ft >> 32);
}

static bool fill_find_data(WAProcess* p, WAFindSlot* fs, uint32_t data_va) {
    while (fs->index < fs->count) {
        uint32_t idx = fs->index++;
        const char* nm = fs->entries[idx];
        if (fnmatch(fs->pattern, nm, FNM_CASEFOLD) != 0) continue;
        memset(p->cpu.mem + data_va, 0, 320);
        uint32_t attrs = (fs->is_dirs && fs->is_dirs[idx]) ? 0x10u : 0x80u;
        mem_wr32(p->cpu.mem, data_va + 0u, attrs);
        uint32_t lo, hi; unix_to_filetime(time(NULL), &lo, &hi);
        mem_wr32(p->cpu.mem, data_va + 4u, lo); mem_wr32(p->cpu.mem, data_va + 8u, hi);
        mem_wr32(p->cpu.mem, data_va + 20u, lo); mem_wr32(p->cpu.mem, data_va + 24u, hi);
        mem_wr32(p->cpu.mem, data_va + 32u, fs->sizes ? fs->sizes[idx] : 0u);
        snprintf((char*)(p->cpu.mem + data_va + 44u), 260, "%s", nm);
        return true;
    }
    return false;
}

bool wa_kernel32_call(WAProcess* p, const char* name) {
    CpuContext* c = &p->cpu;

    // Version / System / Process / Module
    if (!strcmp(name, "GetVersion")) { wa_ret(c, 0, 0x0a280105u); return true; } // WinXP SP2
    if (!strcmp(name, "GetVersionExA")) {
        uint32_t lp = wa_arg(c, 0);
        if (lp) {
            mem_wr32(c->mem, lp + 4u, 5u);
            mem_wr32(c->mem, lp + 8u, 1u);
            mem_wr32(c->mem, lp + 12u, 2600u);
            mem_wr32(c->mem, lp + 16u, 2u); // VER_PLATFORM_WIN32_NT
            c->mem[lp + 20u] = 0;
        }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetSystemInfo")) {
        uint32_t lp = wa_arg(c, 0);
        if (lp) {
            memset(c->mem + lp, 0, 36);
            mem_wr32(c->mem, lp + 4u, 4096u);
            mem_wr32(c->mem, lp + 8u, 0x10000u);
            mem_wr32(c->mem, lp + 12u, 0x7ffeffffu);
            mem_wr32(c->mem, lp + 16u, 1u);
            mem_wr32(c->mem, lp + 20u, 1u);
            mem_wr32(c->mem, lp + 24u, 586u);
            mem_wr32(c->mem, lp + 28u, 65536u);
        }
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GlobalMemoryStatus")) {
        uint32_t lp = wa_arg(c, 0);
        if (lp) {
            mem_wr32(c->mem, lp + 0u, 32u);
            mem_wr32(c->mem, lp + 4u, 25u);
            mem_wr32(c->mem, lp + 8u, 512u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 12u, 384u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 16u, 512u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 20u, 384u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 24u, 512u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 28u, 384u * 1024u * 1024u);
        }
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetCommandLineA")) { wa_ret(c, 0, WA_CMDLINE_VA); return true; }
    if (!strcmp(name, "GetEnvironmentStrings")) { wa_ret(c, 0, WA_ENV_VA); return true; }
    if (!strcmp(name, "GetEnvironmentStringsW")) {
        uint32_t va = wa_heap_alloc(p, 16, true);
        wa_ret(c, 0, va);
        return true;
    }
    if (!strcmp(name, "FreeEnvironmentStringsA") || !strcmp(name, "FreeEnvironmentStringsW")) {
        wa_ret(c, 1, 1u); return true;
    }
    if (!strcmp(name, "GetStartupInfoA")) {
        uint32_t lp = wa_arg(c, 0);
        if (lp) { memset(c->mem + lp, 0, 68); mem_wr32(c->mem, lp, 68u); }
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetModuleHandleA")) {
        uint32_t mod_va = wa_arg(c, 0);
        if (!mod_va) { wa_ret(c, 1, WA_EXE_IMAGE_BASE); return true; }
        const char* s = (const char*)(c->mem + mod_va);
        if (!strcasecmp(s, "WA.exe") || !strcasecmp(s, "WA")) { wa_ret(c, 1, WA_EXE_IMAGE_BASE); return true; }
        // Return a deterministic synthetic handle for known DLLs
        uint32_t h = 0x70000000u + (wa_register_thunk(p, s, "__mod__") & 0xffffu);
        wa_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "LoadLibraryA")) {
        uint32_t mod_va = wa_arg(c, 0);
        const char* s = mod_va ? (const char*)(c->mem + mod_va) : "";
        if (!strcasecmp(s, "dbghelp.dll") || !strcasecmp(s, "steam_api.dll") ||
            !strcasecmp(s, "wtsapi32.dll") || !strcasecmp(s, "dwmapi.dll") ||
            !strcasecmp(s, "uxtheme.dll") || !strcasecmp(s, "version.dll")) {
            if (!strcasecmp(s, "version.dll")) {
                uint32_t h = 0x70000000u + (wa_register_thunk(p, s, "__mod__") & 0xffffu);
                wa_ret(c, 1, h);
                return true;
            }
            wa_ret(c, 1, 0u);
            return true;
        }
        uint32_t h = 0x70000000u + (wa_register_thunk(p, s, "__mod__") & 0xffffu);
        wa_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "FreeLibrary")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "EncodePointer") || !strcmp(name, "DecodePointer")) {
        wa_ret(c, 1, wa_arg(c, 0) ^ 0x5a5a5a5au);
        return true;
    }
    if (!strcmp(name, "InitializeCriticalSectionAndSpinCount")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "InitializeCriticalSectionEx")) { wa_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "IsProcessorFeaturePresent")) {
        uint32_t f = wa_arg(c, 0);
        wa_ret(c, 1, (f == 6u || f == 10u) ? 1u : 0u); // SSE/SSE2
        return true;
    }
    if (!strcmp(name, "HeapSetInformation")) { wa_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "GetModuleHandleExA")) {
        uint32_t out = wa_arg(c, 2);
        if (out) mem_wr32(c->mem, out, WA_EXE_IMAGE_BASE);
        wa_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "FlsAlloc")) {
        for (uint32_t i = 0; i < 64; i++) {
            if (!(p->tls_used & (1ull << i))) {
                p->tls_used |= (1ull << i);
                p->tls[i] = 0;
                wa_ret(c, 1, i);
                return true;
            }
        }
        wa_ret(c, 1, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "FlsFree")) {
        uint32_t idx = wa_arg(c, 0);
        if (idx < 64) p->tls_used &= ~(1ull << idx);
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "FlsGetValue")) {
        uint32_t idx = wa_arg(c, 0);
        wa_ret(c, 1, idx < 64 ? p->tls[idx] : 0u);
        return true;
    }
    if (!strcmp(name, "FlsSetValue")) {
        uint32_t idx = wa_arg(c, 0), v = wa_arg(c, 1);
        if (idx < 64) p->tls[idx] = v;
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "IsDebuggerPresent")) { wa_ret(c, 0, 0u); return true; }
    if (!strcmp(name, "GetProcessAffinityMask")) {
        uint32_t pm = wa_arg(c, 1), sm = wa_arg(c, 2);
        if (pm) mem_wr32(c->mem, pm, 1u);
        if (sm) mem_wr32(c->mem, sm, 1u);
        wa_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "SetProcessAffinityMask") || !strcmp(name, "SetThreadAffinityMask")) {
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetPriorityClass") || !strcmp(name, "SetThreadPriority")) {
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "CreateActCtxW") || !strcmp(name, "CreateActCtxA")) { wa_ret(c, 1, 0x63000001u); return true; }
    if (!strcmp(name, "ActivateActCtx")) {
        uint32_t ck = wa_arg(c, 1);
        if (ck) mem_wr32(c->mem, ck, 1u);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "DeactivateActCtx")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "ReleaseActCtx")) { wa_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "IsWow64Process")) {
        uint32_t out = wa_arg(c, 1);
        if (out) mem_wr32(c->mem, out, 0u);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetDllDirectoryA") || !strcmp(name, "SetDllDirectoryW")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "GetProcAddress")) {
        uint32_t hmod = wa_arg(c, 0), proc_va = wa_arg(c, 1);
        const char* dll = "KERNEL32.dll";
        if (hmod >= 0x70000000u && hmod < 0x70010000u) {
            uint32_t idx = (hmod - 0x70000000u) / 4u;
            if (idx < p->thunk_count) dll = p->thunks[idx].dll;
        }
        char pname[96];
        if (proc_va < 0x10000u) snprintf(pname, sizeof(pname), "ord_%u", proc_va);
        else snprintf(pname, sizeof(pname), "%s", (const char*)(c->mem + proc_va));
        // Do not pretend to be Wine or expose optional debug/D3D9/help/session probes
        if (!strncasecmp(pname, "wine_", 5) ||
            !strcmp(pname, "Direct3DCreate9") ||
            !strcmp(pname, "HtmlHelpA") ||
            !strcmp(pname, "CorExitProcess") ||
            !strcmp(pname, "MiniDumpWriteDump") ||
            !strcmp(pname, "WTSRegisterSessionNotification")) {
            wa_ret(c, 2, 0u);
            return true;
        }
        uint32_t thunk = wa_register_thunk(p, dll, pname);
        wa_ret(c, 2, thunk);
        return true;
    }
    if (!strcmp(name, "GetModuleFileNameA")) {
        uint32_t buf = wa_arg(c, 1), sz = wa_arg(c, 2);
        const char* path = "C:\\WA\\WA.exe";
        if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "%s", path);
        wa_ret(c, 3, (uint32_t)strlen(path));
        return true;
    }
    if (!strcmp(name, "GetModuleFileNameW")) {
        uint32_t buf = wa_arg(c, 1), sz = wa_arg(c, 2);
        const char* path = "C:\\WA\\WA.exe";
        uint32_t len = (uint32_t)strlen(path);
        for (uint32_t i = 0; i <= len && i < sz; i++) mem_wr16(c->mem, buf + i * 2u, (uint16_t)(unsigned char)path[i]);
        wa_ret(c, 3, len);
        return true;
    }
    if (!strcmp(name, "GetCurrentDirectoryA")) {
        uint32_t sz = wa_arg(c, 0), buf = wa_arg(c, 1);
        const char* d = "C:\\WA";
        if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "%s", d);
        wa_ret(c, 2, (uint32_t)strlen(d));
        return true;
    }
    if (!strcmp(name, "SetCurrentDirectoryA")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "GetWindowsDirectoryA")) {
        uint32_t buf = wa_arg(c, 0), sz = wa_arg(c, 1);
        if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "C:\\WINDOWS");
        wa_ret(c, 2, 10u);
        return true;
    }
    if (!strcmp(name, "GetComputerNameA")) {
        uint32_t buf = wa_arg(c, 0), sz_va = wa_arg(c, 1);
        if (buf) strcpy((char*)(c->mem + buf), "ANDROID");
        if (sz_va) mem_wr32(c->mem, sz_va, 7u);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetCurrentProcess")) { wa_ret(c, 0, 0xffffffffu); return true; }
    if (!strcmp(name, "GetCurrentProcessId")) { wa_ret(c, 0, 0x1000u); return true; }
    if (!strcmp(name, "GetCurrentThread")) { wa_ret(c, 0, 0xfffffffeu); return true; }
    if (!strcmp(name, "GetCurrentThreadId")) { wa_ret(c, 0, 0x1004u); return true; }
    if (!strcmp(name, "GetLastError")) { wa_ret(c, 0, p->last_error); return true; }
    if (!strcmp(name, "SetLastError")) { p->last_error = wa_arg(c, 0); wa_ret(c, 1, 0); return true; }
    if (!strcmp(name, "SetErrorMode")) { wa_ret(c, 1, 0); return true; }
    if (!strcmp(name, "SetHandleCount")) { wa_ret(c, 1, wa_arg(c, 0)); return true; }
    if (!strcmp(name, "SetUnhandledExceptionFilter")) { wa_ret(c, 1, 0); return true; }
    if (!strcmp(name, "UnhandledExceptionFilter")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "ExitProcess") || !strcmp(name, "TerminateProcess")) {
        p->exit_code = wa_arg(c, !strcmp(name, "ExitProcess") ? 0 : 1);
        p->quit_posted = true;
        if (p->exit_jump) longjmp(*p->exit_jump, 1);
        exit((int)p->exit_code);
    }

    // Memory & Heap
    if (!strcmp(name, "GetProcessHeap")) { wa_ret(c, 0, 0x40000001u); return true; }
    if (!strcmp(name, "HeapCreate")) { wa_ret(c, 3, 0x40000002u); return true; }
    if (!strcmp(name, "HeapDestroy")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "HeapAlloc")) {
        uint32_t flags = wa_arg(c, 1), sz = wa_arg(c, 2);
        wa_ret(c, 3, wa_heap_alloc(p, sz, (flags & 8u) != 0));
        return true;
    }
    if (!strcmp(name, "HeapReAlloc")) {
        uint32_t flags = wa_arg(c, 1), ptr = wa_arg(c, 2), sz = wa_arg(c, 3);
        wa_ret(c, 4, wa_heap_realloc(p, ptr, sz, (flags & 8u) != 0));
        return true;
    }
    if (!strcmp(name, "HeapFree")) {
        wa_ret(c, 3, wa_heap_free(p, wa_arg(c, 2)) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "HeapSize")) { wa_ret(c, 3, wa_heap_size(p, wa_arg(c, 2))); return true; }
    if (!strcmp(name, "VirtualAlloc")) {
        uint32_t addr = wa_arg(c, 0), sz = wa_arg(c, 1);
        if (addr >= WA_HEAP_START && addr < WA_HEAP_LIMIT) {
            wa_ret(c, 4, addr);
            return true;
        }
        uint32_t aligned = (sz + 4095u) & ~4095u;
        wa_ret(c, 4, wa_heap_alloc(p, aligned, true));
        return true;
    }
    if (!strcmp(name, "VirtualFree")) {
        uint32_t addr = wa_arg(c, 0), ftype = wa_arg(c, 2);
        if (ftype & 0x8000u) wa_heap_free(p, addr);
        wa_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "VirtualQuery")) {
        uint32_t addr = wa_arg(c, 0), buf = wa_arg(c, 1);
        if (buf) {
            memset(c->mem + buf, 0, 28);
            mem_wr32(c->mem, buf + 0u, addr & ~4095u);
            mem_wr32(c->mem, buf + 4u, addr & ~4095u);
            mem_wr32(c->mem, buf + 8u, 0x04u);
            mem_wr32(c->mem, buf + 12u, 0x100000u);
            mem_wr32(c->mem, buf + 16u, 0x1000u); // MEM_COMMIT
            mem_wr32(c->mem, buf + 20u, 0x04u);   // PAGE_READWRITE
            mem_wr32(c->mem, buf + 24u, 0x20000u);
        }
        wa_ret(c, 3, 28u);
        return true;
    }
    if (!strcmp(name, "GlobalAlloc") || !strcmp(name, "LocalAlloc")) {
        uint32_t flags = wa_arg(c, 0), sz = wa_arg(c, 1);
        wa_ret(c, 2, wa_heap_alloc(p, sz, (flags & 0x40u) != 0));
        return true;
    }
    if (!strcmp(name, "GlobalReAlloc") || !strcmp(name, "LocalReAlloc")) {
        uint32_t h = wa_arg(c, 0), sz = wa_arg(c, 1), flags = wa_arg(c, 2);
        wa_ret(c, 3, wa_heap_realloc(p, h, sz, (flags & 0x40u) != 0));
        return true;
    }
    if (!strcmp(name, "GlobalFree") || !strcmp(name, "LocalFree")) {
        wa_heap_free(p, wa_arg(c, 0));
        wa_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "GlobalLock") || !strcmp(name, "GlobalHandle")) { wa_ret(c, 1, wa_arg(c, 0)); return true; }
    if (!strcmp(name, "GlobalUnlock")) { wa_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "GlobalFlags")) { wa_ret(c, 1, 0u); return true; }

    // Sync, TLS, Interlocked, Atoms
    if (!strcmp(name, "InitializeCriticalSection") || !strcmp(name, "DeleteCriticalSection") ||
        !strcmp(name, "EnterCriticalSection") || !strcmp(name, "LeaveCriticalSection")) {
        wa_ret(c, 1, 0); return true;
    }
    if (!strcmp(name, "TlsAlloc")) {
        for (uint32_t i = 0; i < 64; i++) {
            if (!(p->tls_used & (1ull << i))) {
                p->tls_used |= (1ull << i);
                p->tls[i] = 0;
                wa_ret(c, 0, i);
                return true;
            }
        }
        wa_ret(c, 0, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "TlsFree")) {
        uint32_t idx = wa_arg(c, 0);
        if (idx < 64) p->tls_used &= ~(1ull << idx);
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "TlsGetValue")) {
        uint32_t idx = wa_arg(c, 0);
        wa_ret(c, 1, idx < 64 ? p->tls[idx] : 0u);
        return true;
    }
    if (!strcmp(name, "TlsSetValue")) {
        uint32_t idx = wa_arg(c, 0), v = wa_arg(c, 1);
        if (idx < 64) p->tls[idx] = v;
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "InterlockedIncrement")) {
        uint32_t va = wa_arg(c, 0);
        uint32_t v = mem_rd32(c->mem, va) + 1u;
        mem_wr32(c->mem, va, v);
        wa_ret(c, 1, v);
        return true;
    }
    if (!strcmp(name, "InterlockedDecrement")) {
        uint32_t va = wa_arg(c, 0);
        uint32_t v = mem_rd32(c->mem, va) - 1u;
        mem_wr32(c->mem, va, v);
        wa_ret(c, 1, v);
        return true;
    }
    if (!strcmp(name, "InterlockedExchange")) {
        uint32_t va = wa_arg(c, 0), nv = wa_arg(c, 1);
        uint32_t old = mem_rd32(c->mem, va);
        mem_wr32(c->mem, va, nv);
        wa_ret(c, 2, old);
        return true;
    }
    if (!strcmp(name, "GlobalAddAtomA") || !strcmp(name, "GlobalFindAtomA")) {
        bool add = !strcmp(name, "GlobalAddAtomA");
        uint32_t s_va = wa_arg(c, 0);
        const char* s = s_va ? (const char*)(c->mem + s_va) : "";
        for (int i = 0; i < WA_MAX_ATOMS; i++) {
            if (p->atoms[i].used && !strcasecmp(p->atoms[i].name, s)) {
                wa_ret(c, 1, p->atoms[i].id);
                return true;
            }
        }
        if (add) {
            for (int i = 0; i < WA_MAX_ATOMS; i++) {
                if (!p->atoms[i].used) {
                    p->atoms[i].used = true;
                    p->atoms[i].id = 0xc000u + (uint32_t)i;
                    snprintf(p->atoms[i].name, sizeof(p->atoms[i].name), "%s", s);
                    wa_ret(c, 1, p->atoms[i].id);
                    return true;
                }
            }
        }
        wa_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "GlobalGetAtomNameA")) {
        uint32_t id = wa_arg(c, 0), buf = wa_arg(c, 1), sz = wa_arg(c, 2);
        for (int i = 0; i < WA_MAX_ATOMS; i++) {
            if (p->atoms[i].used && p->atoms[i].id == id) {
                if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "%s", p->atoms[i].name);
                wa_ret(c, 3, (uint32_t)strlen(p->atoms[i].name));
                return true;
            }
        }
        wa_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "GlobalDeleteAtom")) { wa_ret(c, 1, 0u); return true; }

    // Time & Sleep
    if (!strcmp(name, "GetTickCount")) { wa_ret(c, 0, wa_now_ms(p)); return true; }
    if (!strcmp(name, "Sleep")) {
        uint32_t ms = wa_arg(c, 0);
#ifdef WA_ANDROID_APP
        // Keep exact 1:1 real wall-clock cadence on Android (zero lockstep drift between devices!)
        p->sleep_hint_ms = ms;
#else
        p->time_offset_ms += (ms > 16u ? 16u : ms);
#endif
        if (p->on_idle) p->on_idle(p);
        p->sleep_hint_ms = 0u;
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "QueryPerformanceFrequency")) {
        uint32_t lp = wa_arg(c, 0);
        if (lp) { mem_wr32(c->mem, lp, 1000000u); mem_wr32(c->mem, lp + 4u, 0u); }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "QueryPerformanceCounter")) {
        uint32_t lp = wa_arg(c, 0);
        uint64_t us = wa_now_us(p);
        if (lp) { mem_wr32(c->mem, lp, (uint32_t)us); mem_wr32(c->mem, lp + 4u, (uint32_t)(us >> 32)); }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetSystemTimeAsFileTime")) {
        uint32_t lp = wa_arg(c, 0);
        uint32_t lo, hi; unix_to_filetime(time(NULL), &lo, &hi);
        if (lp) { mem_wr32(c->mem, lp, lo); mem_wr32(c->mem, lp + 4u, hi); }
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetLocalTime")) {
        uint32_t lp = wa_arg(c, 0);
        time_t now = time(NULL);
        struct tm tm_val; localtime_r(&now, &tm_val);
        if (lp) {
            mem_wr16(c->mem, lp + 0u, (uint16_t)(tm_val.tm_year + 1900));
            mem_wr16(c->mem, lp + 2u, (uint16_t)(tm_val.tm_mon + 1));
            mem_wr16(c->mem, lp + 4u, (uint16_t)tm_val.tm_wday);
            mem_wr16(c->mem, lp + 6u, (uint16_t)tm_val.tm_mday);
            mem_wr16(c->mem, lp + 8u, (uint16_t)tm_val.tm_hour);
            mem_wr16(c->mem, lp + 10u, (uint16_t)tm_val.tm_min);
            mem_wr16(c->mem, lp + 12u, (uint16_t)tm_val.tm_sec);
            mem_wr16(c->mem, lp + 14u, 0u);
        }
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetTimeZoneInformation")) {
        uint32_t lp = wa_arg(c, 0);
        if (lp) memset(c->mem + lp, 0, 172);
        wa_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "FileTimeToLocalFileTime")) {
        uint32_t src = wa_arg(c, 0), dst = wa_arg(c, 1);
        if (src && dst) memcpy(c->mem + dst, c->mem + src, 8);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "FileTimeToSystemTime")) {
        uint32_t dst = wa_arg(c, 1);
        if (dst) { memset(c->mem + dst, 0, 16); mem_wr16(c->mem, dst, 2020u); mem_wr16(c->mem, dst + 2u, 12u); mem_wr16(c->mem, dst + 6u, 24u); }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "FileTimeToDosDateTime")) {
        uint32_t d = wa_arg(c, 1), t = wa_arg(c, 2);
        if (d) mem_wr16(c->mem, d, 0x5198u);
        if (t) mem_wr16(c->mem, t, 0x0000u);
        wa_ret(c, 3, 1u);
        return true;
    }

    // PE Resources
    if (!strcmp(name, "FindResourceA")) {
        uint32_t name_arg = wa_arg(c, 1), type_arg = wa_arg(c, 2);
        const char* rn = (name_arg >= 0x10000u) ? (const char*)(c->mem + name_arg) : NULL;
        const char* tn = (type_arg >= 0x10000u) ? (const char*)(c->mem + type_arg) : NULL;
        uint32_t data_va = 0, sz = 0;
        if (wa_find_resource(p, tn ? 0u : type_arg, tn, rn ? 0u : name_arg, rn, &data_va, &sz)) {
            uint32_t h = wa_heap_alloc(p, 8, false);
            mem_wr32(c->mem, h + 0u, data_va);
            mem_wr32(c->mem, h + 4u, sz);
            wa_ret(c, 3, h);
        } else {
            p->last_error = 1813u;
            wa_ret(c, 3, 0u);
        }
        return true;
    }
    if (!strcmp(name, "LoadResource")) {
        uint32_t h = wa_arg(c, 1);
        wa_ret(c, 2, h ? mem_rd32(c->mem, h) : 0u);
        return true;
    }
    if (!strcmp(name, "LockResource")) {
        wa_ret(c, 1, wa_arg(c, 0));
        return true;
    }
    if (!strcmp(name, "SizeofResource")) {
        uint32_t h = wa_arg(c, 1);
        wa_ret(c, 2, h ? mem_rd32(c->mem, h + 4u) : 0u);
        return true;
    }
    if (!strcmp(name, "FreeResource")) { wa_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "EnumResourceLanguagesA")) { wa_ret(c, 5, 1u); return true; }

    // Files & I/O
    if (!strcmp(name, "GetStdHandle")) { wa_ret(c, 1, 0x00000003u); return true; }
    if (!strcmp(name, "SetStdHandle")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetFileType")) { wa_ret(c, 1, 1u); return true; } // FILE_TYPE_DISK
    if (!strcmp(name, "GetConsoleMode") || !strcmp(name, "AllocConsole") || !strcmp(name, "FreeConsole")) {
        wa_ret(c, !strcmp(name, "GetConsoleMode") ? 2 : 0, 0u); return true;
    }
    if (!strcmp(name, "GetConsoleCP") || !strcmp(name, "GetConsoleOutputCP") || !strcmp(name, "GetACP") || !strcmp(name, "GetOEMCP")) {
        wa_ret(c, 0, 1252u); return true;
    }
    if (!strcmp(name, "SetConsoleCP") || !strcmp(name, "SetConsoleOutputCP")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "CreateFileA") || !strcmp(name, "CreateFileW")) {
        bool wide = !strcmp(name, "CreateFileW");
        uint32_t path_va = wa_arg(c, 0), desired_access = wa_arg(c, 1), disp = wa_arg(c, 4);
        char wpath[512];
        if (wide) {
            size_t i = 0;
            while (i + 1 < sizeof(wpath)) {
                uint16_t ch = mem_rd16(c->mem, path_va + (uint32_t)i * 2u);
                if (!ch) break;
                wpath[i++] = (char)(ch & 0xffu);
            }
            wpath[i] = '\0';
        } else {
            snprintf(wpath, sizeof(wpath), "%s", path_va ? (const char*)(c->mem + path_va) : "");
        }
        bool want_write = (desired_access & 0x40000000u) != 0 || disp == 2u || disp == 4u || disp == 5u;
        char host_path[1024] = "";
        FILE* fp = NULL;
        if (!want_write) {
            fp = wa_vfs_open_read(p, wpath);
            snprintf(host_path, sizeof(host_path), "%s", wpath);
        } else {
            wa_resolve_path(p, wpath, true, host_path, sizeof(host_path));
            const char* mode = (disp == 2u || disp == 5u) ? "w+b"
                             : ((access(host_path, F_OK) == 0) ? "r+b" : "w+b");
            // Copy-on-write: if opening existing read-only asset for r+b modification, copy it to save_dir first!
            if (disp != 2u && disp != 5u && access(host_path, F_OK) != 0) {
                uint8_t* orig = NULL; size_t orig_sz = 0;
                if (wa_vfs_read_all(p, wpath, &orig, &orig_sz)) {
                    FILE* cf = fopen(host_path, "wb");
                    if (cf) { if (orig_sz) fwrite(orig, 1, orig_sz, cf); fclose(cf); }
                    free(orig);
                    mode = "r+b";
                }
            }
            fp = fopen(host_path, mode);
        }
        if (!fp) {
            p->last_error = 2u;
            wa_ret(c, 7, UINT32_MAX);
            return true;
        }
        int slot = alloc_file_slot(p);
        if (slot < 0) { fclose(fp); wa_ret(c, 7, UINT32_MAX); return true; }
        p->files[slot].fp = fp;
        p->files[slot].is_write = want_write;
        snprintf(p->files[slot].path, sizeof(p->files[slot].path), "%s", host_path);
        wa_ret(c, 7, 0x1000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(name, "ReadFile")) {
        uint32_t h = wa_arg(c, 0), buf = wa_arg(c, 1), want = wa_arg(c, 2), got_va = wa_arg(c, 3);
        uint32_t got = 0;
        if (h >= 0x1001u && h < 0x1000u + WA_MAX_FILES && p->files[h - 0x1000u].fp) {
            got = (uint32_t)fread(c->mem + buf, 1, want, p->files[h - 0x1000u].fp);
            if (got_va) mem_wr32(c->mem, got_va, got);
            wa_ret(c, 5, 1u);
            return true;
        }
        if (got_va) mem_wr32(c->mem, got_va, 0u);
        wa_ret(c, 5, 0u);
        return true;
    }
    if (!strcmp(name, "WriteFile")) {
        uint32_t h = wa_arg(c, 0), buf = wa_arg(c, 1), want = wa_arg(c, 2), got_va = wa_arg(c, 3);
        if (h <= 0x10u) {
            if (got_va) mem_wr32(c->mem, got_va, want);
            wa_ret(c, 5, 1u);
            return true;
        }
        if (h >= 0x1001u && h < 0x1000u + WA_MAX_FILES && p->files[h - 0x1000u].fp) {
            uint32_t got = (uint32_t)fwrite(c->mem + buf, 1, want, p->files[h - 0x1000u].fp);
            if (got_va) mem_wr32(c->mem, got_va, got);
            wa_ret(c, 5, 1u);
            return true;
        }
        wa_ret(c, 5, 0u);
        return true;
    }
    if (!strcmp(name, "SetFilePointer")) {
        uint32_t h = wa_arg(c, 0), hi_va = wa_arg(c, 2), method = wa_arg(c, 3);
        int32_t dist = (int32_t)wa_arg(c, 1);
        if (h >= 0x1001u && h < 0x1000u + WA_MAX_FILES && p->files[h - 0x1000u].fp) {
            FILE* fp = p->files[h - 0x1000u].fp;
            int whence = (method == 1u) ? SEEK_CUR : (method == 2u ? SEEK_END : SEEK_SET);
            fseek(fp, dist, whence);
            long pos = ftell(fp);
            if (hi_va) mem_wr32(c->mem, hi_va, 0u);
            wa_ret(c, 4, (uint32_t)pos);
            return true;
        }
        wa_ret(c, 4, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "GetFileSize")) {
        uint32_t h = wa_arg(c, 0), hi_va = wa_arg(c, 1);
        if (h >= 0x1001u && h < 0x1000u + WA_MAX_FILES && p->files[h - 0x1000u].fp) {
            FILE* fp = p->files[h - 0x1000u].fp;
            long cur = ftell(fp);
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            fseek(fp, cur, SEEK_SET);
            if (hi_va) mem_wr32(c->mem, hi_va, 0u);
            wa_ret(c, 2, (uint32_t)sz);
            return true;
        }
        wa_ret(c, 2, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "FlushFileBuffers")) {
        uint32_t h = wa_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + WA_MAX_FILES && p->files[h - 0x1000u].fp) fflush(p->files[h - 0x1000u].fp);
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "SetEndOfFile")) {
        uint32_t h = wa_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + WA_MAX_FILES && p->files[h - 0x1000u].fp) {
            FILE* fp = p->files[h - 0x1000u].fp;
            fflush(fp);
            long pos = ftell(fp);
            (void)ftruncate(fileno(fp), pos);
        }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetFileTime")) {
        uint32_t c_va = wa_arg(c, 1), a_va = wa_arg(c, 2), w_va = wa_arg(c, 3);
        uint32_t lo, hi; unix_to_filetime(time(NULL), &lo, &hi);
        if (c_va) { mem_wr32(c->mem, c_va, lo); mem_wr32(c->mem, c_va + 4u, hi); }
        if (a_va) { mem_wr32(c->mem, a_va, lo); mem_wr32(c->mem, a_va + 4u, hi); }
        if (w_va) { mem_wr32(c->mem, w_va, lo); mem_wr32(c->mem, w_va + 4u, hi); }
        wa_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "SetFileTime")) { wa_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "LockFile") || !strcmp(name, "UnlockFile")) { wa_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "CloseHandle")) {
        uint32_t h = wa_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + WA_MAX_FILES && p->files[h - 0x1000u].fp) {
            fclose(p->files[h - 0x1000u].fp);
            p->files[h - 0x1000u].fp = NULL;
        } else if (h >= 0x3000u && h < 0x3000u + WA_MAX_MAPPINGS) {
            p->mappings[h - 0x3000u].active = false;
        }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CreateFileMappingA")) {
        uint32_t fh = wa_arg(c, 0), sz_lo = wa_arg(c, 4);
        for (int i = 0; i < WA_MAX_MAPPINGS; i++) {
            if (!p->mappings[i].active) {
                p->mappings[i].active = true;
                p->mappings[i].file_handle = fh;
                p->mappings[i].size = sz_lo;
                p->mappings[i].view_va = 0;
                wa_ret(c, 6, 0x3000u + (uint32_t)i);
                return true;
            }
        }
        wa_ret(c, 6, 0u);
        return true;
    }
    if (!strcmp(name, "MapViewOfFile")) {
        uint32_t mh = wa_arg(c, 0), off_lo = wa_arg(c, 3), bytes = wa_arg(c, 4);
        if (mh >= 0x3000u && mh < 0x3000u + WA_MAX_MAPPINGS && p->mappings[mh - 0x3000u].active) {
            WAMapping* m = &p->mappings[mh - 0x3000u];
            uint32_t fh = m->file_handle;
            if (fh >= 0x1001u && fh < 0x1000u + WA_MAX_FILES && p->files[fh - 0x1000u].fp) {
                FILE* fp = p->files[fh - 0x1000u].fp;
                fseek(fp, 0, SEEK_END);
                long sz = ftell(fp);
                uint32_t map_sz = bytes ? bytes : (uint32_t)(sz > (long)off_lo ? sz - (long)off_lo : 0);
                uint32_t va = wa_heap_alloc(p, map_sz ? map_sz : 4096u, true);
                fseek(fp, (long)off_lo, SEEK_SET);
                if (map_sz) (void)fread(c->mem + va, 1, map_sz, fp);
                m->view_va = va;
                wa_ret(c, 5, va);
                return true;
            }
            uint32_t va = wa_heap_alloc(p, bytes ? bytes : (m->size ? m->size : 4096u), true);
            m->view_va = va;
            wa_ret(c, 5, va);
            return true;
        }
        wa_ret(c, 5, 0u);
        return true;
    }
    if (!strcmp(name, "UnmapViewOfFile")) {
        wa_heap_free(p, wa_arg(c, 0));
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetFileAttributesA")) {
        uint32_t p_va = wa_arg(c, 0);
        bool is_dir = false;
        if (!wa_vfs_stat(p, p_va ? (const char*)(c->mem + p_va) : "", &is_dir, NULL)) {
            p->last_error = 2u;
            wa_ret(c, 1, UINT32_MAX);
            return true;
        }
        wa_ret(c, 1, is_dir ? 0x10u : 0x80u);
        return true;
    }
    if (!strcmp(name, "SetFileAttributesA")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "CreateDirectoryA")) {
        uint32_t p_va = wa_arg(c, 0);
        char hp[1024];
        if (wa_resolve_path(p, p_va ? (const char*)(c->mem + p_va) : "", true, hp, sizeof(hp))) mkdir_p(hp);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "DeleteFileA")) {
        uint32_t p_va = wa_arg(c, 0);
        char hp[1024];
        if (wa_resolve_path(p, p_va ? (const char*)(c->mem + p_va) : "", true, hp, sizeof(hp))) unlink(hp);
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CopyFileA") || !strcmp(name, "MoveFileA") || !strcmp(name, "MoveFileExA")) {
        wa_ret(c, !strcmp(name, "MoveFileA") ? 2 : 3, 1u);
        return true;
    }
    if (!strcmp(name, "FindFirstFileA")) {
        uint32_t pat_va = wa_arg(c, 0), data_va = wa_arg(c, 1);
        const char* raw = pat_va ? (const char*)(c->mem + pat_va) : "*";
        char copy[512]; snprintf(copy, sizeof(copy), "%s", raw);
        for (char* s = copy; *s; s++) if (*s == '\\') *s = '/';
        char* slash = strrchr(copy, '/');
        char dir_part[512] = ".";
        char pat_part[128] = "*";
        if (slash) {
            *slash = '\0';
            snprintf(dir_part, sizeof(dir_part), "%s", copy[0] ? copy : ".");
            snprintf(pat_part, sizeof(pat_part), "%s", slash + 1);
        } else {
            snprintf(pat_part, sizeof(pat_part), "%s", copy);
        }
        char** names = NULL;
        bool* is_dirs = NULL;
        uint32_t* sizes = NULL;
        uint32_t count = 0;
        if (!wa_vfs_list_dir(p, dir_part, &names, &is_dirs, &sizes, &count)) {
            p->last_error = 2u;
            wa_ret(c, 2, UINT32_MAX);
            return true;
        }
        int slot = -1;
        for (int i = 0; i < WA_MAX_FINDS; i++) if (!p->finds[i].active) { slot = i; break; }
        if (slot < 0) {
            for (uint32_t i = 0; i < count; i++) free(names[i]);
            free(names); free(is_dirs); free(sizes);
            wa_ret(c, 2, UINT32_MAX);
            return true;
        }
        WAFindSlot* fs = &p->finds[slot];
        memset(fs, 0, sizeof(*fs));
        fs->active = true;
        snprintf(fs->dir, sizeof(fs->dir), "%s", dir_part);
        snprintf(fs->pattern, sizeof(fs->pattern), "%s", pat_part);
        fs->entries = names;
        fs->is_dirs = is_dirs;
        fs->sizes = sizes;
        fs->count = count;
        if (!fill_find_data(p, fs, data_va)) {
            for (uint32_t i = 0; i < fs->count; i++) free(fs->entries[i]);
            free(fs->entries); free(fs->is_dirs); free(fs->sizes);
            fs->entries = NULL; fs->is_dirs = NULL; fs->sizes = NULL; fs->active = false;
            p->last_error = 2u;
            wa_ret(c, 2, UINT32_MAX);
            return true;
        }
        wa_ret(c, 2, 0x2000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(name, "FindNextFileA")) {
        uint32_t h = wa_arg(c, 0), data_va = wa_arg(c, 1);
        if (h >= 0x2000u && h < 0x2000u + WA_MAX_FINDS && p->finds[h - 0x2000u].active) {
            if (fill_find_data(p, &p->finds[h - 0x2000u], data_va)) { wa_ret(c, 2, 1u); return true; }
        }
        p->last_error = 18u;
        wa_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "FindClose")) {
        uint32_t h = wa_arg(c, 0);
        if (h >= 0x2000u && h < 0x2000u + WA_MAX_FINDS && p->finds[h - 0x2000u].active) {
            WAFindSlot* fs = &p->finds[h - 0x2000u];
            for (uint32_t i = 0; i < fs->count; i++) free(fs->entries[i]);
            free(fs->entries); free(fs->is_dirs); free(fs->sizes);
            fs->entries = NULL; fs->is_dirs = NULL; fs->sizes = NULL; fs->active = false;
        }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetFullPathNameA")) {
        uint32_t src = wa_arg(c, 0), sz = wa_arg(c, 1), dst = wa_arg(c, 2), fp_va = wa_arg(c, 3);
        const char* s = src ? (const char*)(c->mem + src) : "";
        char full[512];
        if (s[0] && s[1] == ':') snprintf(full, sizeof(full), "%s", s);
        else snprintf(full, sizeof(full), "C:\\WA\\%s", s);
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", full);
        if (fp_va && dst) {
            char* sl = strrchr((char*)(c->mem + dst), '\\');
            mem_wr32(c->mem, fp_va, sl ? (uint32_t)((sl + 1) - (char*)(c->mem + dst)) + dst : dst);
        }
        wa_ret(c, 4, (uint32_t)strlen(full));
        return true;
    }
    if (!strcmp(name, "GetLogicalDrives")) { wa_ret(c, 0, 0x04u); return true; } // C:
    if (!strcmp(name, "GetDriveTypeA")) { wa_ret(c, 1, 3u); return true; } // DRIVE_FIXED
    if (!strcmp(name, "GetDiskFreeSpaceExA")) {
        uint32_t avail = wa_arg(c, 1), total = wa_arg(c, 2), freeb = wa_arg(c, 3);
        uint64_t bytes = 1024ull * 1024ull * 1024ull * 4ull; // 4 GB free
        if (avail) { mem_wr32(c->mem, avail, (uint32_t)bytes); mem_wr32(c->mem, avail + 4, (uint32_t)(bytes >> 32)); }
        if (total) { mem_wr32(c->mem, total, (uint32_t)bytes); mem_wr32(c->mem, total + 4, (uint32_t)(bytes >> 32)); }
        if (freeb) { mem_wr32(c->mem, freeb, (uint32_t)bytes); mem_wr32(c->mem, freeb + 4, (uint32_t)(bytes >> 32)); }
        wa_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "GetDiskFreeSpaceA")) {
        uint32_t a = wa_arg(c, 1), b = wa_arg(c, 2), fc = wa_arg(c, 3), tc = wa_arg(c, 4);
        if (a) mem_wr32(c->mem, a, 8u);
        if (b) mem_wr32(c->mem, b, 512u);
        if (fc) mem_wr32(c->mem, fc, 262144u);
        if (tc) mem_wr32(c->mem, tc, 524288u);
        wa_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "GetVolumeInformationA")) { wa_ret(c, 8, 1u); return true; }

    // Strings, Locale & Codepage
    if (!strcmp(name, "lstrlenA")) {
        uint32_t s = wa_arg(c, 0);
        wa_ret(c, 1, s ? (uint32_t)strlen((const char*)(c->mem + s)) : 0u);
        return true;
    }
    if (!strcmp(name, "lstrcpyA")) {
        uint32_t d = wa_arg(c, 0), s = wa_arg(c, 1);
        if (d && s) strcpy((char*)(c->mem + d), (const char*)(c->mem + s));
        wa_ret(c, 2, d);
        return true;
    }
    if (!strcmp(name, "lstrcpynA")) {
        uint32_t d = wa_arg(c, 0), s = wa_arg(c, 1), n = wa_arg(c, 2);
        if (d && s && n > 0) snprintf((char*)(c->mem + d), n, "%s", (const char*)(c->mem + s));
        wa_ret(c, 3, d);
        return true;
    }
    if (!strcmp(name, "lstrcatA")) {
        uint32_t d = wa_arg(c, 0), s = wa_arg(c, 1);
        if (d && s) strcat((char*)(c->mem + d), (const char*)(c->mem + s));
        wa_ret(c, 2, d);
        return true;
    }
    if (!strcmp(name, "lstrcmpA")) {
        uint32_t a = wa_arg(c, 0), b = wa_arg(c, 1);
        wa_ret(c, 2, (uint32_t)strcmp((const char*)(c->mem + a), (const char*)(c->mem + b)));
        return true;
    }
    if (!strcmp(name, "lstrcmpW")) {
        uint32_t a = wa_arg(c, 0), b = wa_arg(c, 1);
        int res = 0;
        for (uint32_t i = 0;; i++) {
            uint16_t ca = mem_rd16(c->mem, a + i * 2u), cb = mem_rd16(c->mem, b + i * 2u);
            if (ca != cb) { res = ca < cb ? -1 : 1; break; }
            if (!ca) break;
        }
        wa_ret(c, 2, (uint32_t)res);
        return true;
    }
    if (!strcmp(name, "MultiByteToWideChar")) {
        uint32_t src = wa_arg(c, 2), dst = wa_arg(c, 4);
        int32_t slen = (int32_t)wa_arg(c, 3), dlen = (int32_t)wa_arg(c, 5);
        if (slen < 0) slen = (int32_t)strlen((const char*)(c->mem + src)) + 1;
        if (dlen == 0) { wa_ret(c, 6, (uint32_t)slen); return true; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) mem_wr16(c->mem, dst + (uint32_t)i * 2u, c->mem[src + (uint32_t)i]);
        wa_ret(c, 6, (uint32_t)n);
        return true;
    }
    if (!strcmp(name, "WideCharToMultiByte")) {
        uint32_t src = wa_arg(c, 2), dst = wa_arg(c, 4);
        int32_t slen = (int32_t)wa_arg(c, 3), dlen = (int32_t)wa_arg(c, 5);
        if (slen < 0) {
            slen = 0;
            while (mem_rd16(c->mem, src + (uint32_t)slen * 2u)) slen++;
            slen++;
        }
        if (dlen == 0) { wa_ret(c, 8, (uint32_t)slen); return true; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) c->mem[dst + (uint32_t)i] = (uint8_t)(mem_rd16(c->mem, src + (uint32_t)i * 2u) & 0xffu);
        wa_ret(c, 8, (uint32_t)n);
        return true;
    }
    if (!strcmp(name, "GetCPInfo")) {
        uint32_t lp = wa_arg(c, 1);
        if (lp) { memset(c->mem + lp, 0, 20); mem_wr32(c->mem, lp, 1u); c->mem[lp + 4u] = '?'; }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetStringTypeA") || !strcmp(name, "GetStringTypeW")) {
        bool w = !strcmp(name, "GetStringTypeW");
        uint32_t src = wa_arg(c, w ? 1 : 2), dst = wa_arg(c, w ? 3 : 4);
        int32_t len = (int32_t)wa_arg(c, w ? 2 : 3);
        if (len < 0) len = w ? 1 : (int32_t)strlen((const char*)(c->mem + src)) + 1;
        for (int32_t i = 0; i < len; i++) {
            unsigned ch = w ? mem_rd16(c->mem, src + (uint32_t)i * 2u) : c->mem[src + (uint32_t)i];
            uint16_t t = 0;
            if (isupper(ch)) t |= 0x0001u | 0x0100u;
            if (islower(ch)) t |= 0x0002u | 0x0100u;
            if (isdigit(ch)) t |= 0x0004u;
            if (isspace(ch)) t |= 0x0008u;
            if (ispunct(ch)) t |= 0x0010u;
            if (iscntrl(ch)) t |= 0x0020u;
            if (ch == ' ' || ch == '\t') t |= 0x0040u;
            if (isxdigit(ch)) t |= 0x0080u;
            mem_wr16(c->mem, dst + (uint32_t)i * 2u, t);
        }
        wa_ret(c, w ? 4 : 5, 1u);
        return true;
    }
    if (!strcmp(name, "LCMapStringA") || !strcmp(name, "LCMapStringW")) {
        bool w = !strcmp(name, "LCMapStringW");
        uint32_t flags = wa_arg(c, 1), src = wa_arg(c, 2), dst = wa_arg(c, 4);
        int32_t slen = (int32_t)wa_arg(c, 3), dlen = (int32_t)wa_arg(c, 5);
        if (slen < 0) slen = w ? 1 : (int32_t)strlen((const char*)(c->mem + src)) + 1;
        if (dlen == 0) { wa_ret(c, 6, (uint32_t)slen); return true; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) {
            unsigned ch = w ? mem_rd16(c->mem, src + (uint32_t)i * 2u) : c->mem[src + (uint32_t)i];
            if (flags & 0x100u) ch = (unsigned)tolower((int)ch);
            else if (flags & 0x200u) ch = (unsigned)toupper((int)ch);
            if (w) mem_wr16(c->mem, dst + (uint32_t)i * 2u, (uint16_t)ch);
            else c->mem[dst + (uint32_t)i] = (uint8_t)ch;
        }
        wa_ret(c, 6, (uint32_t)n);
        return true;
    }
    if (!strcmp(name, "CompareStringA") || !strcmp(name, "CompareStringW")) {
        wa_ret(c, 6, 2u); return true; // CSTR_EQUAL
    }
    if (!strcmp(name, "GetUserDefaultLCID") || !strcmp(name, "GetSystemDefaultLCID") || !strcmp(name, "GetThreadLocale")) {
        wa_ret(c, 0, 0x0409u); return true;
    }
    if (!strcmp(name, "ConvertDefaultLocale")) { wa_ret(c, 1, 0x0409u); return true; }
    if (!strcmp(name, "IsValidCodePage") || !strcmp(name, "IsValidLocale")) {
        wa_ret(c, !strcmp(name, "IsValidCodePage") ? 1 : 2, 1u); return true;
    }
    if (!strcmp(name, "GetLocaleInfoA") || !strcmp(name, "GetLocaleInfoW")) {
        bool w = !strcmp(name, "GetLocaleInfoW");
        uint32_t dst = wa_arg(c, 2), sz = wa_arg(c, 3);
        const char* val = "1252";
        uint32_t len = (uint32_t)strlen(val) + 1u;
        if (dst && sz > 0) {
            for (uint32_t i = 0; i < len && i < sz; i++) {
                if (w) mem_wr16(c->mem, dst + i * 2u, (uint16_t)(unsigned char)val[i]);
                else c->mem[dst + i] = (uint8_t)val[i];
            }
        }
        wa_ret(c, 4, len);
        return true;
    }
    if (!strcmp(name, "EnumSystemLocalesA")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetDateFormatA") || !strcmp(name, "GetTimeFormatA")) {
        uint32_t dst = wa_arg(c, 4), sz = wa_arg(c, 5);
        const char* val = !strcmp(name, "GetDateFormatA") ? "2026-12-25" : "12:00:00";
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", val);
        wa_ret(c, 6, (uint32_t)strlen(val) + 1u);
        return true;
    }
    if (!strcmp(name, "MulDiv")) {
        int64_t a = (int32_t)wa_arg(c, 0), b = (int32_t)wa_arg(c, 1), d = (int32_t)wa_arg(c, 2);
        int32_t r = d ? (int32_t)((a * b + (d > 0 ? d / 2 : -d / 2)) / d) : -1;
        wa_ret(c, 3, (uint32_t)r);
        return true;
    }
    if (!strcmp(name, "OutputDebugStringA")) {
        uint32_t s = wa_arg(c, 0);
        if (s) fprintf(stderr, "[WA Debug] %s\n", (const char*)(c->mem + s));
        wa_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "FormatMessageA")) { wa_ret(c, 7, 0u); return true; }
    if (!strcmp(name, "GetProfileIntA")) { wa_ret(c, 3, wa_arg(c, 2)); return true; }
    if (!strcmp(name, "GetPrivateProfileIntA")) { wa_ret(c, 4, wa_arg(c, 2)); return true; }
    if (!strcmp(name, "GetProfileStringA") || !strcmp(name, "GetPrivateProfileStringA")) {
        bool priv = !strcmp(name, "GetPrivateProfileStringA");
        uint32_t def_va = wa_arg(c, 2), dst = wa_arg(c, 3), sz = wa_arg(c, 4);
        const char* def = def_va ? (const char*)(c->mem + def_va) : "";
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", def);
        wa_ret(c, priv ? 6 : 5, (uint32_t)strlen(def));
        return true;
    }
    if (!strcmp(name, "WriteProfileStringA") || !strcmp(name, "WriteProfileSectionA")) {
        wa_ret(c, !strcmp(name, "WriteProfileStringA") ? 3 : 2, 1u); return true;
    }
    if (!strcmp(name, "WritePrivateProfileStringA")) { wa_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "SetEnvironmentVariableA")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "WriteConsoleA") || !strcmp(name, "WriteConsoleW")) {
        uint32_t n = wa_arg(c, 2), w = wa_arg(c, 3);
        if (w) mem_wr32(c->mem, w, n);
        wa_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "CreateSemaphoreA")) { wa_ret(c, 4, 0x61000001u); return true; }
    if (!strcmp(name, "WaitForSingleObject")) { wa_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "DuplicateHandle")) {
        uint32_t dst = wa_arg(c, 3);
        if (dst) mem_wr32(c->mem, dst, wa_arg(c, 1));
        wa_ret(c, 7, 1u);
        return true;
    }
    if (!strcmp(name, "CreateThread")) {
        uint32_t start_va = wa_arg(c, 2), param = wa_arg(c, 3), tid_va = wa_arg(c, 5);
        if (tid_va) mem_wr32(c->mem, tid_va, 0x1010u);
        // Synchronous replay (.WAgame) loader worker: sub_4e3b40 waits for byte[0x7a083c] != 0
        // then calls sub_462df0(0x87d3f8, param). Run it inline so replay loading works single-threaded!
        if (start_va == 0x004e3b40u) {
            mem_wr8(c->mem, 0x007a083cu, 1u);
            uint32_t saved_esp = c->esp;
            push32(c, param);
            push32(c, 0xdeadf010u);
            recomp_dispatch(c, start_va);
            c->esp = saved_esp;
        }
        wa_ret(c, 6, 0x62000001u);
        return true;
    }
    if (!strcmp(name, "GetExitCodeThread")) {
        uint32_t lp = wa_arg(c, 1);
        if (lp) mem_wr32(c->mem, lp, 0u);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "CreateToolhelp32Snapshot")) { wa_ret(c, 2, UINT32_MAX); return true; }
    if (!strcmp(name, "Process32First") || !strcmp(name, "Process32Next") ||
        !strcmp(name, "Module32First") || !strcmp(name, "Module32Next")) {
        wa_ret(c, 2, 0u); return true;
    }
    if (!strcmp(name, "CreateProcessA")) { wa_ret(c, 10, 0u); return true; }
    if (!strcmp(name, "OpenFile")) { wa_ret(c, 3, UINT32_MAX); return true; }
    if (!strcmp(name, "RaiseException")) {
        uint32_t code = wa_arg(c, 0), ret = mem_rd32(c->mem, c->esp);
        fprintf(stderr, "[WA] RaiseException(code=%08x, ret=%08x, ebp=%08x)\n", code, ret, c->ebp);
        for (int i = 0; i < 48; i++) {
            uint32_t v = mem_rd32(c->mem, c->esp + (uint32_t)i * 4u);
            if (v >= 0x00401000u && v < 0x00619000u) {
                fprintf(stderr, "  code_ref[esp+0x%02x]=%08x\n", i * 4, v);
            }
        }
        wa_ret(c, 4, 0u);
        return true;
    }
    if (!strcmp(name, "RtlUnwind")) { wa_ret(c, 4, 0u); return true; }
    return false;
}

// ---------------- Misc Delay-Loaded DLLs (SHLWAPI, SHELL32, VERSION, OLE32, etc.) ----------------
bool wa_shell_misc_call(WAProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;
    if (!strcasecmp(dll, "VERSION.dll")) {
        if (!strcmp(name, "GetFileVersionInfoSizeA")) {
            uint32_t h = wa_arg(c, 1); if (h) mem_wr32(c->mem, h, 0u);
            wa_ret(c, 2, 64u); return true;
        }
        if (!strcmp(name, "GetFileVersionInfoA")) { wa_ret(c, 4, 1u); return true; }
        if (!strcmp(name, "VerQueryValueA")) {
            uint32_t lp = wa_arg(c, 2), lplen = wa_arg(c, 3);
            uint32_t fi = wa_heap_alloc(p, 52, true);
            mem_wr32(c->mem, fi + 0u, 0xfeef04bdu);
            mem_wr32(c->mem, fi + 8u, 0x00030008u);  // 3.8
            mem_wr32(c->mem, fi + 12u, 0x00010000u); // .1.0
            if (lp) mem_wr32(c->mem, lp, fi);
            if (lplen) mem_wr32(c->mem, lplen, 52u);
            wa_ret(c, 4, 1u);
            return true;
        }
    }
    if (!strcasecmp(dll, "SHLWAPI.dll")) {
        if (!strcmp(name, "PathFileExistsA")) {
            uint32_t s = wa_arg(c, 0);
            wa_ret(c, 1, wa_vfs_stat(p, s ? (const char*)(c->mem + s) : "", NULL, NULL) ? 1u : 0u);
            return true;
        }
        if (!strcmp(name, "PathFindFileNameA")) {
            uint32_t s = wa_arg(c, 0);
            const char* str = (const char*)(c->mem + s);
            const char* last = str;
            for (const char* q = str; *q; q++) if (*q == '\\' || *q == '/') last = q + 1;
            wa_ret(c, 1, s + (uint32_t)(last - str));
            return true;
        }
        if (!strcmp(name, "PathFindExtensionA")) {
            uint32_t s = wa_arg(c, 0);
            const char* str = (const char*)(c->mem + s);
            const char* dot = strrchr(str, '.');
            wa_ret(c, 1, s + (uint32_t)((dot ? dot : str + strlen(str)) - str));
            return true;
        }
        if (!strcmp(name, "PathStripToRootA")) { wa_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "PathIsUNCA")) { wa_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "PathMatchSpecA")) {
            const char* f = (const char*)(c->mem + wa_arg(c, 0));
            const char* spec = (const char*)(c->mem + wa_arg(c, 1));
            wa_ret(c, 2, fnmatch(spec, f, FNM_CASEFOLD) == 0 ? 1u : 0u);
            return true;
        }
        if (!strcmp(name, "ColorHLSToRGB")) { wa_ret(c, 3, 0x00808080u); return true; }
        if (!strcmp(name, "ColorRGBToHLS")) { wa_ret(c, 4, 0u); return true; }
    }
    if (!strcasecmp(dll, "SHELL32.dll")) {
        if (!strcmp(name, "ShellExecuteA")) { wa_ret(c, 6, 33u); return true; }
    }
    if (!strcasecmp(dll, "ole32.dll")) {
        if (!strcmp(name, "OleInitialize") || !strcmp(name, "CoInitialize")) { wa_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "OleUninitialize") || !strcmp(name, "CoUninitialize") || !strcmp(name, "CoFreeUnusedLibraries") || !strcmp(name, "OleFlushClipboard")) {
            wa_ret(c, 0, 0u); return true;
        }
        if (!strcmp(name, "OleIsCurrentClipboard") || !strcmp(name, "CoRevokeClassObject")) { wa_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "CoRegisterMessageFilter")) { wa_ret(c, 2, 0u); return true; }
        if (!strcmp(name, "CoCreateInstance")) { wa_ret(c, 5, 0x80040154u); return true; }
    }
    if (!strcasecmp(dll, "OLEAUT32.dll")) {
        if (!strcmp(name, "VariantInit") || !strcmp(name, "VariantClear")) { wa_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "VariantChangeType")) { wa_ret(c, 4, 0x80020005u); return true; }
    }
    if (!strcasecmp(dll, "OLEACC.dll")) {
        if (!strcmp(name, "CreateStdAccessibleObject")) { wa_ret(c, 4, 0x80004005u); return true; }
        if (!strcmp(name, "LresultFromObject")) { wa_ret(c, 3, 0u); return true; }
    }
    if (!strcasecmp(dll, "comdlg32.dll")) {
        if (!strcmp(name, "GetFileTitleA")) { wa_ret(c, 3, 0u); return true; }
    }
    if (!strcasecmp(dll, "WINSPOOL.DRV")) {
        if (!strcmp(name, "OpenPrinterA")) { wa_ret(c, 3, 0u); return true; }
        if (!strcmp(name, "ClosePrinter")) { wa_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "DocumentPropertiesA")) { wa_ret(c, 6, 0u); return true; }
    }
    if (!strcasecmp(dll, "comctl32.dll") || !strcasecmp(dll, "comctl32")) {
        if (!strcmp(name, "InitCommonControlsEx")) { wa_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "InitCommonControls")) { wa_ret(c, 0, 0u); return true; }
    }
    if (!strcasecmp(dll, "oledlg.dll")) { wa_ret(c, 1, 0u); return true; }
    return false;
}

static bool dll_is(const char* dll, const char* base) {
    size_t blen = strlen(base);
    if (strncasecmp(dll, base, blen) != 0) return false;
    return dll[blen] == '\0' || strcasecmp(dll + blen, ".dll") == 0 || strcasecmp(dll + blen, ".drv") == 0;
}

// ---------------- Top-Level Import & External Thunk Dispatch ----------------
void recomp_import_call(CpuContext* ctx, uint32_t slot, const char* dll, const char* name) {
    WAProcess* p = (WAProcess*)ctx;
    bool ok = false;
    if (dll_is(dll, "KERNEL32")) ok = wa_kernel32_call(p, name);
    else if (dll_is(dll, "ADVAPI32")) ok = wa_advapi32_call(p, name);
    else if (dll_is(dll, "USER32")) ok = wa_user32_call(p, name);
    else if (dll_is(dll, "GDI32")) ok = wa_gdi32_call(p, name);
    else if (dll_is(dll, "OPENGL32")) ok = wa_opengl_call(p, name);
    else if (dll_is(dll, "DDRAW")) ok = wa_ddraw_call(p, name);
    else if (dll_is(dll, "WINMM") || dll_is(dll, "DSOUND")) ok = wa_audio_call(p, dll, name);
    else if (dll_is(dll, "LTKRN10N") || dll_is(dll, "LTFIL10N")) ok = wa_leadtools_call(p, dll, name);
    else if (dll_is(dll, "WSOCK32") || dll_is(dll, "WS2_32") ||
             dll_is(dll, "WININET") || dll_is(dll, "steam_api")) ok = wa_net_call(p, dll, name);
    else ok = wa_shell_misc_call(p, dll, name);

    if (!ok) {
        char msg[256];
        snprintf(msg, sizeof(msg), "unhandled import %s!%s (slot 0x%08x)", dll, name, slot);
        recomp_unimplemented(ctx, slot, msg);
    }
}

bool wa_dispatch_external(WAProcess* p, uint32_t va) {
    if (va >= WA_THUNK_BASE && va < WA_THUNK_LIMIT) {
        uint32_t idx = (va - WA_THUNK_BASE) / 4u;
        if (idx < p->thunk_count) {
            recomp_import_call(&p->cpu, va, p->thunks[idx].dll, p->thunks[idx].name);
            return true;
        }
    }
    if (va >= WA_COM_BASE && va < WA_COM_LIMIT) {
        return wa_dsound_com_call(p, va);
    }
    if (va >= WA_WNDPROC_BASE && va < WA_WNDPROC_LIMIT) {
        return wa_ui_dispatch_builtin_wndproc(p, va);
    }
    return false;
}
