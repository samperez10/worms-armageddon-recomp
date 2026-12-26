#define _GNU_SOURCE
#include "wa_runtime.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#ifdef WA_ANDROID_APP
#include <android/asset_manager.h>
#endif

// ---------------- Portable In-Memory FILE* Wrapper ----------------
typedef struct {
    uint8_t* buf;
    size_t size;
    size_t pos;
} WAMemCookie;

#if defined(__ANDROID__) || defined(__BIONIC__)
static int mem_read_fn(void* cookie, char* dst, int n) {
    WAMemCookie* mc = (WAMemCookie*)cookie;
    if (n <= 0 || mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    size_t take = (size_t)n < avail ? (size_t)n : avail;
    memcpy(dst, mc->buf + mc->pos, take);
    mc->pos += take;
    return (int)take;
}
static fpos_t mem_seek_fn(void* cookie, fpos_t off, int whence) {
    WAMemCookie* mc = (WAMemCookie*)cookie;
    long base = (whence == SEEK_CUR) ? (long)mc->pos : (whence == SEEK_END ? (long)mc->size : 0);
    long target = base + (long)off;
    if (target < 0) target = 0;
    if ((size_t)target > mc->size) target = (long)mc->size;
    mc->pos = (size_t)target;
    return (fpos_t)mc->pos;
}
static int mem_close_fn(void* cookie) {
    WAMemCookie* mc = (WAMemCookie*)cookie;
    free(mc->buf);
    free(mc);
    return 0;
}
static FILE* wa_mem_fopen_owned(uint8_t* buf, size_t size) {
    WAMemCookie* mc = (WAMemCookie*)malloc(sizeof(WAMemCookie));
    if (!mc) { free(buf); return NULL; }
    mc->buf = buf; mc->size = size; mc->pos = 0;
    FILE* f = funopen(mc, mem_read_fn, NULL, mem_seek_fn, mem_close_fn);
    if (!f) { free(mc->buf); free(mc); }
    return f;
}
#else
static ssize_t mem_cookie_read(void* cookie, char* dst, size_t n) {
    WAMemCookie* mc = (WAMemCookie*)cookie;
    if (mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    size_t take = n < avail ? n : avail;
    memcpy(dst, mc->buf + mc->pos, take);
    mc->pos += take;
    return (ssize_t)take;
}
static int mem_cookie_seek(void* cookie, off64_t* off, int whence) {
    WAMemCookie* mc = (WAMemCookie*)cookie;
    int64_t base = (whence == SEEK_CUR) ? (int64_t)mc->pos : (whence == SEEK_END ? (int64_t)mc->size : 0);
    int64_t target = base + (int64_t)(*off);
    if (target < 0) return -1;
    if ((size_t)target > mc->size) target = (int64_t)mc->size;
    mc->pos = (size_t)target;
    *off = (off64_t)mc->pos;
    return 0;
}
static int mem_cookie_close(void* cookie) {
    WAMemCookie* mc = (WAMemCookie*)cookie;
    free(mc->buf);
    free(mc);
    return 0;
}
static FILE* wa_mem_fopen_owned(uint8_t* buf, size_t size) {
    WAMemCookie* mc = (WAMemCookie*)malloc(sizeof(WAMemCookie));
    if (!mc) { free(buf); return NULL; }
    mc->buf = buf; mc->size = size; mc->pos = 0;
    cookie_io_functions_t funcs = { mem_cookie_read, NULL, mem_cookie_seek, mem_cookie_close };
    FILE* f = fopencookie(mc, "rb", funcs);
    if (!f) { free(mc->buf); free(mc); }
    return f;
}
#endif

// ---------------- Path Normalization (collapses //, /./, and ..) ----------------
static void wa_norm_rel(const char* win_path, char* out, size_t cap) {
    char tmp[1024];
    size_t n = 0;
    if (win_path) {
        for (const char* s = win_path; *s && n + 1 < sizeof(tmp); s++) {
            tmp[n++] = (*s == '\\') ? '/' : *s;
        }
    }
    tmp[n] = '\0';
    const char* r = tmp;
    if (strncasecmp(r, "c:/wa/", 6) == 0) r += 6;
    else if (strncasecmp(r, "c:/", 3) == 0) r += 3;
    while (*r == '/') r++;

    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", r);
    char* segs[64];
    int depth = 0;
    char* saveptr = NULL;
    for (char* seg = strtok_r(copy, "/", &saveptr); seg; seg = strtok_r(NULL, "/", &saveptr)) {
        if (seg[0] == '\0' || strcmp(seg, ".") == 0) continue;
        if (strcmp(seg, "..") == 0) {
            if (depth > 0) depth--;
            continue;
        }
        if (depth < 64) segs[depth++] = seg;
    }
    size_t pos = 0;
    for (int i = 0; i < depth; i++) {
        if (i > 0 && pos + 1 < cap) out[pos++] = '/';
        size_t sl = strlen(segs[i]);
        if (pos + sl >= cap) sl = cap > pos + 1 ? cap - pos - 1 : 0;
        if (sl) { memcpy(out + pos, segs[i], sl); pos += sl; }
    }
    if (cap > 0) out[pos < cap ? pos : cap - 1] = '\0';
}

static void str_to_lower(const char* src, char* dst, size_t cap) {
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

// ---------------- Android AAssetManager + dir_index.txt O(1) VFS ----------------
typedef struct {
    char* key_lower;   // lowercase relative path, e.g. "data/streams/stats.flac"
    char* actual_path; // exact relative path inside assets/<prefix>/assets/
    char* parent_lower;// lowercase parent dir, e.g. "data/streams" or ""
    char* name;        // filename or dirname
    uint32_t size;
    bool is_dir;
} WAAssetEntry;

typedef struct {
    WAAssetEntry* items;
    uint32_t count;
    uint32_t cap;
} WAAssetIndex;

static int cmp_asset_entry(const void* a, const void* b) {
    const WAAssetEntry* ea = (const WAAssetEntry*)a;
    const WAAssetEntry* eb = (const WAAssetEntry*)b;
    return strcmp(ea->key_lower, eb->key_lower);
}

static const WAAssetEntry* index_find(const WAAssetIndex* idx, const char* rel) {
    if (!idx || idx->count == 0) return NULL;
    char low[1024];
    str_to_lower(rel, low, sizeof(low));
    WAAssetEntry key;
    key.key_lower = low;
    return (const WAAssetEntry*)bsearch(&key, idx->items, idx->count, sizeof(WAAssetEntry), cmp_asset_entry);
}

#ifdef WA_ANDROID_APP
// Zero-reinflation O(1)-seek FILE* wrapper over AASSET_MODE_BUFFER (mmap for uncompressed
// assets like resource.dat, single-inflate buffer for compressed assets) + 4-slot .dir cache
// so repeated sprite opens from Gfx0.dir/Gfx1.dir/Gfx.dir/Water.dir never re-inflate zlib!
#define WA_DIR_CACHE_SLOTS 4

typedef struct {
    char key[256];
    uint8_t* data;
    size_t size;
    uint64_t last_use;
} WADirCacheSlot;

static WADirCacheSlot g_dir_cache[WA_DIR_CACHE_SLOTS];
static uint64_t g_dir_cache_tick = 0;

static void wa_dir_cache_clear(void) {
    for (int i = 0; i < WA_DIR_CACHE_SLOTS; i++) {
        free(g_dir_cache[i].data);
        memset(&g_dir_cache[i], 0, sizeof(g_dir_cache[i]));
    }
    g_dir_cache_tick = 0;
}

typedef struct {
    const uint8_t* buf;
    size_t size;
    size_t pos;
    AAsset* asset; // non-NULL if backed directly by AAsset_getBuffer(); NULL if backed by g_dir_cache
} WAAssetBufCookie;

static int aasset_buf_read_fn(void* cookie, char* dst, int n) {
    WAAssetBufCookie* c = (WAAssetBufCookie*)cookie;
    if (n <= 0 || c->pos >= c->size) return 0;
    size_t avail = c->size - c->pos;
    size_t take = (size_t)n < avail ? (size_t)n : avail;
    memcpy(dst, c->buf + c->pos, take);
    c->pos += take;
    return (int)take;
}
static fpos_t aasset_buf_seek_fn(void* cookie, fpos_t off, int whence) {
    WAAssetBufCookie* c = (WAAssetBufCookie*)cookie;
    int64_t base = (whence == SEEK_CUR) ? (int64_t)c->pos : (whence == SEEK_END ? (int64_t)c->size : 0);
    int64_t target = base + (int64_t)off;
    if (target < 0) target = 0;
    if ((size_t)target > c->size) target = (int64_t)c->size;
    c->pos = (size_t)target;
    return (fpos_t)c->pos;
}
static int aasset_buf_close_fn(void* cookie) {
    WAAssetBufCookie* c = (WAAssetBufCookie*)cookie;
    if (c->asset) AAsset_close(c->asset);
    free(c);
    return 0;
}

static bool is_cached_dir_asset(const WAAssetEntry* e) {
    size_t l = e && e->key_lower ? strlen(e->key_lower) : 0;
    return l > 4 && strcmp(e->key_lower + l - 4, ".dir") == 0;
}

static const WADirCacheSlot* android_get_cached_dir(WAProcess* p, const WAAssetEntry* e) {
    for (int i = 0; i < WA_DIR_CACHE_SLOTS; i++) {
        if (g_dir_cache[i].data && strcmp(g_dir_cache[i].key, e->key_lower) == 0) {
            g_dir_cache[i].last_use = ++g_dir_cache_tick;
            return &g_dir_cache[i];
        }
    }
    char full[1024];
    snprintf(full, sizeof(full), "%s/assets/%s", p->asset_prefix, e->actual_path);
    AAsset* a = AAssetManager_open((AAssetManager*)p->android_asset_mgr, full, AASSET_MODE_BUFFER);
    if (!a) return NULL;
    off64_t len = AAsset_getLength64(a);
    if (len <= 0) { AAsset_close(a); return NULL; }
    uint8_t* copy = (uint8_t*)malloc((size_t)len);
    if (!copy) { AAsset_close(a); return NULL; }
    const void* raw = AAsset_getBuffer(a);
    if (raw) {
        memcpy(copy, raw, (size_t)len);
    } else {
        size_t got = 0;
        while (got < (size_t)len) {
            int r = AAsset_read(a, copy + got, (size_t)len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        len = (off64_t)got;
    }
    AAsset_close(a);

    int victim = 0;
    for (int i = 0; i < WA_DIR_CACHE_SLOTS; i++) {
        if (!g_dir_cache[i].data) { victim = i; break; }
        if (g_dir_cache[i].last_use < g_dir_cache[victim].last_use) victim = i;
    }
    free(g_dir_cache[victim].data);
    snprintf(g_dir_cache[victim].key, sizeof(g_dir_cache[victim].key), "%s", e->key_lower);
    g_dir_cache[victim].data = copy;
    g_dir_cache[victim].size = (size_t)len;
    g_dir_cache[victim].last_use = ++g_dir_cache_tick;
    return &g_dir_cache[victim];
}

static FILE* android_open_asset_fp(WAProcess* p, const WAAssetEntry* e) {
    if (!p->android_asset_mgr || !e || e->is_dir) return NULL;
    if (is_cached_dir_asset(e)) {
        const WADirCacheSlot* slot = android_get_cached_dir(p, e);
        if (slot) {
            WAAssetBufCookie* c = (WAAssetBufCookie*)calloc(1, sizeof(WAAssetBufCookie));
            if (!c) return NULL;
            c->buf = slot->data;
            c->size = slot->size;
            FILE* f = funopen(c, aasset_buf_read_fn, NULL, aasset_buf_seek_fn, aasset_buf_close_fn);
            if (!f) free(c);
            return f;
        }
    }
    char full[1024];
    snprintf(full, sizeof(full), "%s/assets/%s", p->asset_prefix, e->actual_path);
    AAsset* a = AAssetManager_open((AAssetManager*)p->android_asset_mgr, full, AASSET_MODE_BUFFER);
    if (!a) return NULL;
    const void* ptr = AAsset_getBuffer(a);
    off64_t len = AAsset_getLength64(a);
    if (!ptr || len < 0) { AAsset_close(a); return NULL; }
    WAAssetBufCookie* c = (WAAssetBufCookie*)calloc(1, sizeof(WAAssetBufCookie));
    if (!c) { AAsset_close(a); return NULL; }
    c->buf = (const uint8_t*)ptr;
    c->size = (size_t)len;
    c->asset = a;
    FILE* f = funopen(c, aasset_buf_read_fn, NULL, aasset_buf_seek_fn, aasset_buf_close_fn);
    if (!f) { AAsset_close(a); free(c); }
    return f;
}

static bool android_read_asset_all(WAProcess* p, const WAAssetEntry* e, uint8_t** out_buf, size_t* out_size) {
    if (!p->android_asset_mgr || !e || e->is_dir) return false;
    char full[1024];
    snprintf(full, sizeof(full), "%s/assets/%s", p->asset_prefix, e->actual_path);
    AAsset* a = AAssetManager_open((AAssetManager*)p->android_asset_mgr, full, AASSET_MODE_BUFFER);
    if (!a) return false;
    off64_t len = AAsset_getLength64(a);
    if (len < 0) { AAsset_close(a); return false; }
    uint8_t* buf = (uint8_t*)malloc((size_t)len + 1u);
    if (!buf) { AAsset_close(a); return false; }
    const void* raw = AAsset_getBuffer(a);
    size_t got = 0;
    if (raw) {
        if (len > 0) memcpy(buf, raw, (size_t)len);
        got = (size_t)len;
    } else {
        while (got < (size_t)len) {
            int r = AAsset_read(a, buf + got, (size_t)len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
    }
    AAsset_close(a);
    buf[got] = 0;
    *out_buf = buf;
    *out_size = got;
    return true;
}
#endif

static void index_add(WAAssetIndex* idx, bool is_dir, const char* parent, const char* name, uint32_t size) {
    if (idx->count == idx->cap) {
        idx->cap = idx->cap ? idx->cap * 2u : 512u;
        idx->items = (WAAssetEntry*)realloc(idx->items, idx->cap * sizeof(WAAssetEntry));
    }
    char full[1024], low[1024], plow[1024];
    if (parent && parent[0]) snprintf(full, sizeof(full), "%s/%s", parent, name);
    else snprintf(full, sizeof(full), "%s", name);
    str_to_lower(full, low, sizeof(low));
    str_to_lower(parent ? parent : "", plow, sizeof(plow));

    WAAssetEntry* e = &idx->items[idx->count++];
    e->key_lower = strdup(low);
    e->actual_path = strdup(full);
    e->parent_lower = strdup(plow);
    e->name = strdup(name);
    e->size = size;
    e->is_dir = is_dir;
}

void wa_vfs_set_android_assets(WAProcess* p, void* aasset_mgr, const char* prefix) {
    wa_vfs_destroy(p);
    p->android_asset_mgr = aasset_mgr;
    snprintf(p->asset_prefix, sizeof(p->asset_prefix), "%s", prefix && prefix[0] ? prefix : "wa");
#ifdef WA_ANDROID_APP
    if (!aasset_mgr) return;
    char idx_path[256];
    snprintf(idx_path, sizeof(idx_path), "%s/dir_index.txt", p->asset_prefix);
    AAsset* a = AAssetManager_open((AAssetManager*)aasset_mgr, idx_path, AASSET_MODE_BUFFER);
    if (!a) return;
    off64_t len = AAsset_getLength64(a);
    char* text = (char*)malloc((size_t)len + 1u);
    if (!text) { AAsset_close(a); return; }
    int got = AAsset_read(a, text, (size_t)len);
    AAsset_close(a);
    if (got < 0) { free(text); return; }
    text[got] = '\0';

    WAAssetIndex* idx = (WAAssetIndex*)calloc(1, sizeof(WAAssetIndex));
    char* saveptr = NULL;
    for (char* line = strtok_r(text, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\r' || line[l - 1] == '\n')) line[--l] = '\0';
        if (l < 3 || line[1] != '\t') continue;
        bool is_dir = (line[0] == 'D');
        if (!is_dir && line[0] != 'F') continue;
        char* parent = line + 2;
        char* tab2 = strchr(parent, '\t');
        if (!tab2) continue;
        *tab2++ = '\0';
        char* name = tab2;
        uint32_t sz = 0;
        char* tab3 = strchr(name, '\t');
        if (tab3) {
            *tab3++ = '\0';
            sz = (uint32_t)strtoul(tab3, NULL, 10);
        }
        index_add(idx, is_dir, parent, name, sz);
    }
    free(text);
    if (idx->count > 1) qsort(idx->items, idx->count, sizeof(WAAssetEntry), cmp_asset_entry);
    p->vfs_index = idx;
#endif
}

void wa_vfs_destroy(WAProcess* p) {
#ifdef WA_ANDROID_APP
    wa_dir_cache_clear();
#endif
    WAAssetIndex* idx = (WAAssetIndex*)p->vfs_index;
    if (!idx) return;
    for (uint32_t i = 0; i < idx->count; i++) {
        free(idx->items[i].key_lower);
        free(idx->items[i].actual_path);
        free(idx->items[i].parent_lower);
        free(idx->items[i].name);
    }
    free(idx->items);
    free(idx);
    p->vfs_index = NULL;
}

// ---------------- Unified Read / Stat / Dir Listing ----------------
static bool read_file_all_host(const char* path, uint8_t** out_buf, size_t* out_size) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return false; }
    uint8_t* buf = (uint8_t*)malloc((size_t)sz + 1u);
    if (!buf) { fclose(f); return false; }
    size_t got = sz ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    buf[got] = 0;
    *out_buf = buf;
    *out_size = got;
    return true;
}

static bool vfs_read_raw_exact(WAProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size) {
    char hp[1024];
    if (wa_resolve_path(p, win_path, false, hp, sizeof(hp))) {
        struct stat st;
        if (stat(hp, &st) == 0 && !S_ISDIR(st.st_mode)) {
            if (read_file_all_host(hp, out_buf, out_size)) return true;
        }
    }
#ifdef WA_ANDROID_APP
    if (p->vfs_index) {
        char rel[1024];
        wa_norm_rel(win_path, rel, sizeof(rel));
        const WAAssetEntry* e = index_find((const WAAssetIndex*)p->vfs_index, rel);
        if (e && !e->is_dir) return android_read_asset_all(p, e, out_buf, out_size);
    }
#endif
    return false;
}

bool wa_vfs_read_all(WAProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size) {
    if (vfs_read_raw_exact(p, win_path, out_buf, out_size)) return true;
    // Fallback: some stream lookups omit leading "DATA\"
    char rel[1024];
    wa_norm_rel(win_path, rel, sizeof(rel));
    if (strncasecmp(rel, "streams/", 8) == 0) {
        char prefixed[1024];
        snprintf(prefixed, sizeof(prefixed), "DATA/%s", rel);
        if (wa_vfs_read_all(p, prefixed, out_buf, out_size)) return true;
    }
    // Transparent lossless .flac / .mp3 fallback for .wav requests
    size_t len = win_path ? strlen(win_path) : 0;
    if (len > 4 && !strcasecmp(win_path + len - 4, ".wav")) {
        static const char* exts[] = { ".flac", ".mp3" };
        for (int i = 0; i < 2; i++) {
            char alt[1024];
            snprintf(alt, sizeof(alt), "%.*s%s", (int)(len - 4), win_path, exts[i]);
            uint8_t* comp = NULL;
            size_t comp_sz = 0;
            if (vfs_read_raw_exact(p, alt, &comp, &comp_sz)) {
                bool ok = wa_audio_decode_to_wav(comp, comp_sz, out_buf, out_size);
                free(comp);
                if (ok) return true;
            }
        }
    }
    return false;
}

FILE* wa_vfs_open_read(WAProcess* p, const char* win_path) {
    // 1. Check save_dir / host game_dir exact match
    char hp[1024];
    if (wa_resolve_path(p, win_path, false, hp, sizeof(hp))) {
        struct stat st;
        if (stat(hp, &st) == 0 && !S_ISDIR(st.st_mode)) {
            FILE* fp = fopen(hp, "rb");
            if (fp) return fp;
        }
    }
#ifdef WA_ANDROID_APP
    // 2. Check Android AAssetManager exact match (zero extraction via funopen)
    if (p->vfs_index) {
        char rel[1024];
        wa_norm_rel(win_path, rel, sizeof(rel));
        const WAAssetEntry* e = index_find((const WAAssetIndex*)p->vfs_index, rel);
        if (e && !e->is_dir) {
            FILE* fp = android_open_asset_fp(p, e);
            if (fp) return fp;
        }
    }
#endif
    // 3. Transparent .wav -> lossless .flac / .mp3 fallback
    size_t len = win_path ? strlen(win_path) : 0;
    if (len > 4 && !strcasecmp(win_path + len - 4, ".wav")) {
        uint8_t* wav = NULL;
        size_t wav_sz = 0;
        if (wa_vfs_read_all(p, win_path, &wav, &wav_sz)) {
            return wa_mem_fopen_owned(wav, wav_sz);
        }
    }
    return NULL;
}

static bool vfs_stat_exact(WAProcess* p, const char* win_path, bool* out_is_dir, uint32_t* out_size) {
    char hp[1024];
    if (wa_resolve_path(p, win_path, false, hp, sizeof(hp))) {
        struct stat st;
        if (stat(hp, &st) == 0) {
            if (out_is_dir) *out_is_dir = S_ISDIR(st.st_mode);
            if (out_size) *out_size = (uint32_t)st.st_size;
            return true;
        }
    }
    if (p->vfs_index) {
        char rel[1024];
        wa_norm_rel(win_path, rel, sizeof(rel));
        if (rel[0] == '\0') {
            if (out_is_dir) *out_is_dir = true;
            if (out_size) *out_size = 0;
            return true;
        }
        const WAAssetEntry* e = index_find((const WAAssetIndex*)p->vfs_index, rel);
        if (e) {
            if (out_is_dir) *out_is_dir = e->is_dir;
            if (out_size) *out_size = e->size;
            return true;
        }
    }
    return false;
}

bool wa_vfs_stat(WAProcess* p, const char* win_path, bool* out_is_dir, uint32_t* out_size) {
    if (vfs_stat_exact(p, win_path, out_is_dir, out_size)) return true;
    size_t len = win_path ? strlen(win_path) : 0;
    if (len > 4 && !strcasecmp(win_path + len - 4, ".wav")) {
        char alt[1024];
        snprintf(alt, sizeof(alt), "%.*s.flac", (int)(len - 4), win_path);
        if (vfs_stat_exact(p, alt, out_is_dir, out_size)) return true;
    }
    return false;
}

typedef struct {
    char** names;
    bool* is_dirs;
    uint32_t* sizes;
    uint32_t count;
    uint32_t cap;
} WADirList;

static void dirlist_add_unique(WADirList* dl, const char* name, bool is_dir, uint32_t size) {
    // Expose lossless .flac audio files as their original .wav names to WA.exe!
    char mapped[260];
    size_t nlen = strlen(name);
    if (!is_dir && nlen > 5 && !strcasecmp(name + nlen - 5, ".flac")) {
        snprintf(mapped, sizeof(mapped), "%.*s.wav", (int)(nlen - 5), name);
        name = mapped;
    }
    for (uint32_t i = 0; i < dl->count; i++) {
        if (!strcasecmp(dl->names[i], name)) return;
    }
    if (dl->count == dl->cap) {
        dl->cap = dl->cap ? dl->cap * 2u : 64u;
        dl->names = (char**)realloc(dl->names, dl->cap * sizeof(char*));
        dl->is_dirs = (bool*)realloc(dl->is_dirs, dl->cap * sizeof(bool));
        dl->sizes = (uint32_t*)realloc(dl->sizes, dl->cap * sizeof(uint32_t));
    }
    dl->names[dl->count] = strdup(name);
    dl->is_dirs[dl->count] = is_dir;
    dl->sizes[dl->count] = size;
    dl->count++;
}

static bool dirlist_scan_host_dir(WADirList* dl, const char* host_dir) {
    DIR* d = opendir(host_dir);
    if (!d) return false;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", host_dir, de->d_name);
        struct stat st;
        if (stat(full, &st) == 0) {
            dirlist_add_unique(dl, de->d_name, S_ISDIR(st.st_mode), (uint32_t)st.st_size);
        }
    }
    closedir(d);
    return true;
}

bool wa_vfs_list_dir(WAProcess* p, const char* win_dir,
                     char*** out_names, bool** out_is_dirs, uint32_t** out_sizes, uint32_t* out_count) {
    WADirList dl = {0};
    bool found_any_dir = false;
    char rel[1024];
    wa_norm_rel(win_dir, rel, sizeof(rel));

    // 1. Scan save_dir overlay first
    if (p->save_dir && p->save_dir[0]) {
        char candidate[1024];
        if (rel[0]) snprintf(candidate, sizeof(candidate), "%s/%s", p->save_dir, rel);
        else snprintf(candidate, sizeof(candidate), "%s", p->save_dir);
        if (dirlist_scan_host_dir(&dl, candidate)) found_any_dir = true;
    }
    // 2. Scan host game_dir if available
    if (p->game_dir && p->game_dir[0]) {
        char hp[1024];
        if (wa_resolve_path(p, win_dir, false, hp, sizeof(hp))) {
            if (dirlist_scan_host_dir(&dl, hp)) found_any_dir = true;
        }
    }
    // 3. Scan Android dir_index.txt
    if (p->vfs_index) {
        const WAAssetIndex* idx = (const WAAssetIndex*)p->vfs_index;
        char low_parent[1024];
        str_to_lower(rel, low_parent, sizeof(low_parent));
        if (low_parent[0] == '\0' || index_find(idx, rel) != NULL) found_any_dir = true;
        for (uint32_t i = 0; i < idx->count; i++) {
            if (strcmp(idx->items[i].parent_lower, low_parent) == 0) {
                dirlist_add_unique(&dl, idx->items[i].name, idx->items[i].is_dir, idx->items[i].size);
            }
        }
    }
    if (!found_any_dir && dl.count == 0) return false;
    *out_names = dl.names;
    *out_is_dirs = dl.is_dirs;
    *out_sizes = dl.sizes;
    *out_count = dl.count;
    return true;
}
