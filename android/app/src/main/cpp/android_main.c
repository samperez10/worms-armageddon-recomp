#define _GNU_SOURCE
#include "wa_runtime.h"
#include "wa_images.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WARecomp", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "WARecomp", __VA_ARGS__)

typedef enum {
    EV_MOUSE_MOVE = 1,
    EV_MOUSE_BTN  = 2,
    EV_MOUSE_DBL  = 3,
    EV_MOUSE_WHEEL = 4,
    EV_KEY        = 5,
    EV_CHAR       = 6,
    EV_SET_RES    = 7,
    EV_QUIT       = 8,
} WAEventKind;

typedef struct {
    WAEventKind kind;
    int32_t a, b, c;
    bool down;
} WAInputEvent;

#define WA_EV_QUEUE_CAP 256

typedef struct {
    bool running;
    bool paused;
    bool quit_requested;
    bool aspect_fill;
    bool linear_filter;
    bool muted;
    int32_t pending_res_w;
    int32_t pending_res_h;

    char save_dir[512];
    char last_error[256];
    jobject asset_mgr_global;
    AAssetManager* asset_mgr;

    uint8_t* arena;
    WAProcess proc;
    jmp_buf exit_jb;

    // Input event queue (UI thread -> game thread)
    pthread_mutex_t ev_lock;
    WAInputEvent ev_q[WA_EV_QUEUE_CAP];
    uint32_t ev_head, ev_tail, ev_count;
    bool presented_since_idle;

    // Zero-copy ping-pong framebuffer + event-driven condvar (game thread -> render thread)
    pthread_mutex_t fb_lock;
    pthread_cond_t render_cond;
    uint32_t* fb_back;     // owned by game thread during copy, swapped with fb_front
    uint32_t* fb_front;    // owned by render thread during glTexSubImage2D
    size_t fb_back_cap;
    size_t fb_front_cap;
    uint32_t fb_w, fb_h;
    uint64_t fb_seq;
    uint64_t gl_uploaded_seq;
    bool render_dirty;     // set on display options / surface resize / new frame
    bool in_match;
    bool ime_visible;
    bool on_main_menu;
    int32_t logo_x, logo_y, logo_w, logo_h;

    // EGL / GLES2 surface (owned solely by render thread)
    pthread_mutex_t surf_lock;
    ANativeWindow* pending_win;
    bool win_changed;
    bool win_destroyed;
    int32_t surf_w, surf_h;
    int32_t vp_x, vp_y, vp_w, vp_h;

    pthread_t game_thread;
    pthread_t render_thread;
    bool game_thread_started;
    bool render_thread_started;
} WAAndroidSession;

static WAAndroidSession* g_sess = NULL;
static pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;

static void signal_render(WAAndroidSession* s, bool mark_dirty) {
    pthread_mutex_lock(&s->fb_lock);
    if (mark_dirty) s->render_dirty = true;
    pthread_cond_signal(&s->render_cond);
    pthread_mutex_unlock(&s->fb_lock);
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* message) {
    uint32_t ret = mem_rd32(ctx->mem, ctx->esp);
    LOGE("UNIMPLEMENTED va=0x%08x esp=0x%08x ret=0x%08x: %s",
         va, ctx->esp, ret, message ? message : "(null)");
    WAProcess* p = (WAProcess*)ctx;
    WAAndroidSession* s = (WAAndroidSession*)p->host_userdata;
    if (s) {
        snprintf(s->last_error, sizeof(s->last_error),
                 "Unimplemented at 0x%08x: %s", va, message ? message : "unknown");
        s->quit_requested = true;
        signal_render(s, true);
        longjmp(s->exit_jb, 1);
    }
    _exit(2);
}

void recomp_cpuid(CpuContext* ctx) {
    uint32_t leaf = ctx->eax;
    ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0;
    if (leaf == 0) {
        ctx->eax = 1;
        ctx->ebx = 0x756e6547;
        ctx->edx = 0x49656e69;
        ctx->ecx = 0x6c65746e;
    } else if (leaf == 1) {
        ctx->eax = 0x000006f6;
        ctx->edx = (1u << 0) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26);
    }
}

static void push_event(WAAndroidSession* s, WAInputEvent ev) {
    pthread_mutex_lock(&s->ev_lock);
    if (s->ev_count < WA_EV_QUEUE_CAP) {
        s->ev_q[s->ev_tail] = ev;
        s->ev_tail = (s->ev_tail + 1u) % WA_EV_QUEUE_CAP;
        s->ev_count++;
    }
    pthread_mutex_unlock(&s->ev_lock);
}

static uint32_t drain_events(WAAndroidSession* s) {
    WAInputEvent local[64];
    uint32_t n = 0;
    pthread_mutex_lock(&s->ev_lock);
    while (s->ev_count > 0 && n < 64) {
        local[n++] = s->ev_q[s->ev_head];
        s->ev_head = (s->ev_head + 1u) % WA_EV_QUEUE_CAP;
        s->ev_count--;
    }
    pthread_mutex_unlock(&s->ev_lock);

    for (uint32_t i = 0; i < n; i++) {
        WAInputEvent* e = &local[i];
        switch (e->kind) {
            case EV_MOUSE_MOVE:
                wa_inject_mouse_move(&s->proc, e->a, e->b);
                break;
            case EV_MOUSE_BTN:
                wa_inject_mouse_button(&s->proc, e->c, e->down, e->a, e->b);
                break;
            case EV_MOUSE_DBL:
                wa_inject_mouse_dblclk(&s->proc, e->c, e->a, e->b);
                break;
            case EV_MOUSE_WHEEL:
                wa_inject_mouse_wheel(&s->proc, e->c, e->a, e->b);
                break;
            case EV_KEY:
                wa_inject_key(&s->proc, (uint32_t)e->a, e->down);
                break;
            case EV_CHAR:
                wa_inject_char(&s->proc, (uint32_t)e->a);
                break;
            case EV_SET_RES:
                wa_set_resolution(&s->proc, (uint32_t)e->a, (uint32_t)e->b);
                break;
            case EV_QUIT:
                s->proc.quit_posted = true;
                longjmp(s->exit_jb, 1);
                break;
        }
    }
    return n;
}

static bool detect_in_match(WAProcess* p, const uint32_t* rgba, uint32_t w, uint32_t h) {
    bool is_match_res = (w > 640u || h > 480u);
    if (!is_match_res) {
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].is_dialog && p->windows[i].visible) {
                return false;
            }
        }
        if (!(p->in_game_opengl && p->present_count > 10)) return false;
    }
    // Keep touch controls hidden during the black pie-chart loading screen (<20% non-black pixels)
    if (rgba && w > 0 && h > 0) {
        uint32_t total = w * h;
        uint32_t step = total > 2048u ? (total / 2048u) : 1u;
        uint32_t sampled = 0, lit = 0;
        for (uint32_t i = 0; i < total; i += step) {
            sampled++;
            uint32_t px = rgba[i];
            if ((px & 0x00fcfcfcu) != 0u) lit++;
        }
        if (sampled > 0 && (lit * 100u) < (sampled * 20u)) return false;
    }
    return true;
}

static bool detect_main_menu_logo(WAProcess* p, bool in_match,
                                  int32_t* lx, int32_t* ly, int32_t* lw, int32_t* lh) {
    if (in_match) return false;
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        WAWindow* w = &p->windows[i];
        if (w->used && w->visible && w->ctrl_id == 1753u && w->w >= 240 && w->h >= 70) {
            *lx = w->x; *ly = w->y; *lw = w->w; *lh = w->h;
            return true;
        }
    }
    return false;
}

static void on_game_present(WAProcess* p, const uint32_t* rgba, uint32_t w, uint32_t h) {
    WAAndroidSession* s = (WAAndroidSession*)p->host_userdata;
    if (!s || !rgba || w == 0 || h == 0) return;

    size_t bytes = (size_t)w * (size_t)h * sizeof(uint32_t);
    if (bytes > s->fb_back_cap) {
        free(s->fb_back);
        s->fb_back = (uint32_t*)malloc(bytes);
        s->fb_back_cap = s->fb_back ? bytes : 0;
    }
    if (!s->fb_back) return;
    memcpy(s->fb_back, rgba, bytes);

    bool in_match_now = detect_in_match(p, rgba, w, h);
    int32_t lx = 0, ly = 0, lw = 0, lh = 0;
    bool on_mm = detect_main_menu_logo(p, in_match_now, &lx, &ly, &lw, &lh);

    // Zero-copy pointer swap with render thread + condvar wake
    pthread_mutex_lock(&s->fb_lock);
    uint32_t* tmp = s->fb_front;
    size_t tmp_cap = s->fb_front_cap;
    s->fb_front = s->fb_back;
    s->fb_front_cap = s->fb_back_cap;
    s->fb_back = tmp;
    s->fb_back_cap = tmp_cap;
    s->fb_w = w;
    s->fb_h = h;
    s->fb_seq++;
    s->render_dirty = true;
    s->in_match = in_match_now;
    s->ime_visible = p->ime_visible;
    s->on_main_menu = on_mm;
    if (on_mm) {
        s->logo_x = lx; s->logo_y = ly; s->logo_w = lw; s->logo_h = lh;
    }
    pthread_cond_signal(&s->render_cond);
    pthread_mutex_unlock(&s->fb_lock);

    s->presented_since_idle = true;
}

static void on_game_ime(WAProcess* p, bool show, const char* text) {
    (void)text;
    WAAndroidSession* s = (WAAndroidSession*)p->host_userdata;
    if (!s) return;
    pthread_mutex_lock(&s->fb_lock);
    s->ime_visible = show;
    pthread_mutex_unlock(&s->fb_lock);
}

static void on_game_idle(WAProcess* p) {
    WAAndroidSession* s = (WAAndroidSession*)p->host_userdata;
    if (!s) return;
    p->audio_muted = s->muted;
    p->audio_paused = s->paused;
    uint32_t handled = drain_events(s);
    if (s->quit_requested) {
        p->quit_posted = true;
        longjmp(s->exit_jb, 1);
    }
    while (s->paused && !s->quit_requested) {
        p->audio_paused = true;
        usleep(20000);
        drain_events(s);
    }
    p->audio_paused = false;

    // Adaptive sleep: zero latency after input or active frame; cool low-CPU sleep when idle on menus
    if (handled == 0) {
        if (s->presented_since_idle) {
            s->presented_since_idle = false;
            usleep(s->in_match ? 1000 : 2500);
        } else {
            usleep(s->in_match ? 1500 : 5000);
        }
    }
}

static void* game_thread_fn(void* arg) {
    WAAndroidSession* s = (WAAndroidSession*)arg;
    LOGI("Game thread starting (save_dir=%s)", s->save_dir);

    s->arena = (uint8_t*)mmap(NULL, WA_ARENA_SIZE, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (s->arena == MAP_FAILED) {
        s->arena = NULL;
        snprintf(s->last_error, sizeof(s->last_error), "Failed to allocate guest memory arena");
        s->quit_requested = true;
        signal_render(s, true);
        return NULL;
    }

    AAsset* img = AAssetManager_open(s->asset_mgr, "wa/exe/image.bin", AASSET_MODE_STREAMING);
    if (!img) {
        snprintf(s->last_error, sizeof(s->last_error), "Missing APK asset wa/exe/image.bin");
        s->quit_requested = true;
        signal_render(s, true);
        return NULL;
    }
    size_t got = 0;
    while (got < WA_EXE_IMAGE_SIZE) {
        int r = AAsset_read(img, s->arena + WA_EXE_IMAGE_BASE + got, WA_EXE_IMAGE_SIZE - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    AAsset_close(img);
    if (got != WA_EXE_IMAGE_SIZE) {
        snprintf(s->last_error, sizeof(s->last_error), "Truncated wa/exe/image.bin (%zu/%u)", got, (unsigned)WA_EXE_IMAGE_SIZE);
        s->quit_requested = true;
        signal_render(s, true);
        return NULL;
    }

    wa_process_init(&s->proc, s->arena, NULL, s->save_dir);
    wa_vfs_set_android_assets(&s->proc, s->asset_mgr, "wa");
    if (s->pending_res_w >= 640 && s->pending_res_h >= 480) {
        wa_set_resolution(&s->proc, (uint32_t)s->pending_res_w, (uint32_t)s->pending_res_h);
    }
    s->proc.audio_muted = s->muted;
    s->proc.host_userdata = s;
    s->proc.on_present = on_game_present;
    s->proc.on_idle = on_game_idle;
    s->proc.on_ime_request = on_game_ime;
    s->proc.exit_jump = &s->exit_jb;

    if (setjmp(s->exit_jb) == 0) {
        push32(&s->proc.cpu, 0u);
        recomp_dispatch(&s->proc.cpu, WA_EXE_ENTRY);
    }

    LOGI("Game thread exiting cleanly (presents=%llu)", (unsigned long long)s->proc.present_count);
    wa_process_destroy(&s->proc);
    munmap(s->arena, WA_ARENA_SIZE);
    s->arena = NULL;
    s->quit_requested = true;
    signal_render(s, true);
    return NULL;
}

// ---------------- Event-Driven Zero-Copy GLES2 Presenter Thread ----------------
static const char* kVertSrc =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char* kFragSrc =
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec4 c = texture2D(u_tex, v_uv);\n"
    "  gl_FragColor = vec4(c.b, c.g, c.r, 1.0);\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    return sh;
}

static void* render_thread_fn(void* arg) {
    WAAndroidSession* s = (WAAndroidSession*)arg;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLConfig cfg = NULL;
    GLuint prog = 0, tex = 0;
    uint32_t tex_w = 0, tex_h = 0;

    while (!s->quit_requested) {
        ANativeWindow* new_win = NULL;
        bool need_rebind = false;
        bool need_destroy = false;

        pthread_mutex_lock(&s->surf_lock);
        if (s->win_destroyed) {
            need_destroy = true;
            s->win_destroyed = false;
        }
        if (s->win_changed) {
            new_win = s->pending_win;
            s->pending_win = NULL;
            s->win_changed = false;
            need_rebind = true;
        }
        int32_t sw = s->surf_w, sh = s->surf_h;
        pthread_mutex_unlock(&s->surf_lock);

        if (need_destroy || need_rebind) {
            if (dpy != EGL_NO_DISPLAY) {
                eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                if (surf != EGL_NO_SURFACE) { eglDestroySurface(dpy, surf); surf = EGL_NO_SURFACE; }
            }
        }
        if (need_rebind && new_win) {
            if (dpy == EGL_NO_DISPLAY) {
                dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
                eglInitialize(dpy, NULL, NULL);
                const EGLint attribs[] = {
                    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                    EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                    EGL_NONE
                };
                EGLint ncfg = 0;
                eglChooseConfig(dpy, attribs, &cfg, 1, &ncfg);
                const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
                ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
            }
            surf = eglCreateWindowSurface(dpy, cfg, new_win, NULL);
            ANativeWindow_release(new_win);
            if (surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, surf, surf, ctx)) {
                if (!prog) {
                    GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
                    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
                    prog = glCreateProgram();
                    glAttachShader(prog, vs);
                    glAttachShader(prog, fs);
                    glBindAttribLocation(prog, 0, "a_pos");
                    glBindAttribLocation(prog, 1, "a_uv");
                    glLinkProgram(prog);
                    glDeleteShader(vs);
                    glDeleteShader(fs);
                }
                if (!tex) {
                    glGenTextures(1, &tex);
                    glBindTexture(GL_TEXTURE_2D, tex);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                }
                tex_w = tex_h = 0;
                pthread_mutex_lock(&s->fb_lock);
                s->gl_uploaded_seq = 0;
                s->render_dirty = true;
                pthread_mutex_unlock(&s->fb_lock);
            }
        } else if (new_win) {
            ANativeWindow_release(new_win);
        }

        // Wait on condvar until a new frame, display option, surface change, or quit arrives
        pthread_mutex_lock(&s->fb_lock);
        while (!s->quit_requested && !s->render_dirty && !s->win_changed && !s->win_destroyed) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 80000000L; // 80ms safety wakeup
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&s->render_cond, &s->fb_lock, &ts);
            break;
        }
        if (s->quit_requested) {
            pthread_mutex_unlock(&s->fb_lock);
            break;
        }
        if (surf == EGL_NO_SURFACE || s->paused || !s->render_dirty || !s->fb_front || s->fb_w == 0 || s->fb_h == 0) {
            pthread_mutex_unlock(&s->fb_lock);
            continue;
        }

        uint32_t fw = s->fb_w, fh = s->fb_h;
        bool need_upload = (s->fb_seq != s->gl_uploaded_seq);
        if (need_upload) {
            glBindTexture(GL_TEXTURE_2D, tex);
            if (tex_w != fw || tex_h != fh) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)fw, (GLsizei)fh, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, s->fb_front);
                tex_w = fw;
                tex_h = fh;
            } else {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)fw, (GLsizei)fh,
                                GL_RGBA, GL_UNSIGNED_BYTE, s->fb_front);
            }
            s->gl_uploaded_seq = s->fb_seq;
        }
        s->render_dirty = false;
        pthread_mutex_unlock(&s->fb_lock);

        EGLint actual_w = sw, actual_h = sh;
        eglQuerySurface(dpy, surf, EGL_WIDTH, &actual_w);
        eglQuerySurface(dpy, surf, EGL_HEIGHT, &actual_h);
        if (actual_w > 0 && actual_h > 0) { sw = actual_w; sh = actual_h; }
        if (sw <= 0 || sh <= 0) continue;

        glBindTexture(GL_TEXTURE_2D, tex);
        GLint filt = s->linear_filter ? GL_LINEAR : GL_NEAREST;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);

        int32_t vx = 0, vy = 0, vw = sw, vh = sh;
        if (!s->aspect_fill) {
            float src_ar = (float)fw / (float)fh;
            float dst_ar = (float)sw / (float)sh;
            if (dst_ar > src_ar) {
                vh = sh;
                vw = (int32_t)((float)sh * src_ar + 0.5f);
                vx = (sw - vw) / 2;
                vy = 0;
            } else {
                vw = sw;
                vh = (int32_t)((float)sw / src_ar + 0.5f);
                vx = 0;
                vy = (sh - vh) / 2;
            }
        }
        pthread_mutex_lock(&s->surf_lock);
        s->vp_x = vx; s->vp_y = vy; s->vp_w = vw; s->vp_h = vh;
        s->surf_w = sw; s->surf_h = sh;
        pthread_mutex_unlock(&s->surf_lock);

        glViewport(0, 0, sw, sh);
        glClearColor(0.04f, 0.05f, 0.08f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glViewport(vx, vy, vw, vh);

        static const GLfloat kPos[] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
        static const GLfloat kUv[]  = {  0.f,  1.f,  1.f,  1.f,   0.f, 0.f,  1.f, 0.f };
        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kPos);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, kUv);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        eglSwapBuffers(dpy, surf);
    }

    if (dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (tex) glDeleteTextures(1, &tex);
        if (prog) glDeleteProgram(prog);
        if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
    }
    return NULL;
}

// Cleanly join threads and free a terminated session (fixes Android relaunch bug!)
static void destroy_session_locked(JNIEnv* env) {
    WAAndroidSession* s = g_sess;
    if (!s) return;
    g_sess = NULL;

    s->quit_requested = true;
    s->paused = false;
    WAInputEvent ev = { .kind = EV_QUIT };
    push_event(s, ev);
    signal_render(s, true);

    if (s->game_thread_started) {
        pthread_join(s->game_thread, NULL);
        s->game_thread_started = false;
    }
    if (s->render_thread_started) {
        pthread_join(s->render_thread, NULL);
        s->render_thread_started = false;
    }
    if (s->pending_win) {
        ANativeWindow_release(s->pending_win);
        s->pending_win = NULL;
    }
    if (s->asset_mgr_global && env) {
        (*env)->DeleteGlobalRef(env, s->asset_mgr_global);
        s->asset_mgr_global = NULL;
    }
    free(s->fb_back);
    free(s->fb_front);
    pthread_cond_destroy(&s->render_cond);
    pthread_mutex_destroy(&s->ev_lock);
    pthread_mutex_destroy(&s->fb_lock);
    pthread_mutex_destroy(&s->surf_lock);
    free(s);
}

// ---------------- JNI Exports ----------------
JNIEXPORT jlong JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeStartGame(
    JNIEnv* env, jobject thiz, jobject jAssetMgr, jstring jSaveDir,
    jobject jSurface, jint surfW, jint surfH,
    jint resW, jint resH, jboolean aspectFill, jboolean linearFilter, jboolean muted) {
    (void)thiz;
    pthread_mutex_lock(&g_sess_lock);
    if (g_sess && g_sess->quit_requested) {
        destroy_session_locked(env);
    }
    if (g_sess) {
        // Live session resumed (e.g. Activity recreated): re-bind the new Surface cleanly
        WAAndroidSession* s = g_sess;
        s->aspect_fill = aspectFill != JNI_FALSE;
        s->linear_filter = linearFilter != JNI_FALSE;
        s->muted = muted != JNI_FALSE;
        s->paused = false;
        pthread_mutex_lock(&s->surf_lock);
        if (s->pending_win) ANativeWindow_release(s->pending_win);
        s->pending_win = jSurface ? ANativeWindow_fromSurface(env, jSurface) : NULL;
        s->win_changed = true;
        s->surf_w = surfW; s->surf_h = surfH;
        pthread_mutex_unlock(&s->surf_lock);
        signal_render(s, true);
        pthread_mutex_unlock(&g_sess_lock);
        return (jlong)(intptr_t)s;
    }

    WAAndroidSession* s = (WAAndroidSession*)calloc(1, sizeof(WAAndroidSession));
    pthread_mutex_init(&s->ev_lock, NULL);
    pthread_mutex_init(&s->fb_lock, NULL);
    pthread_mutex_init(&s->surf_lock, NULL);
    pthread_cond_init(&s->render_cond, NULL);

    const char* sd = (*env)->GetStringUTFChars(env, jSaveDir, NULL);
    snprintf(s->save_dir, sizeof(s->save_dir), "%s", sd ? sd : "");
    if (sd) (*env)->ReleaseStringUTFChars(env, jSaveDir, sd);

    s->asset_mgr_global = (*env)->NewGlobalRef(env, jAssetMgr);
    s->asset_mgr = AAssetManager_fromJava(env, s->asset_mgr_global);
    s->pending_res_w = resW;
    s->pending_res_h = resH;
    s->aspect_fill = aspectFill != JNI_FALSE;
    s->linear_filter = linearFilter != JNI_FALSE;
    s->muted = muted != JNI_FALSE;
    s->surf_w = surfW;
    s->surf_h = surfH;
    s->vp_w = surfW;
    s->vp_h = surfH;
    if (jSurface) {
        s->pending_win = ANativeWindow_fromSurface(env, jSurface);
        s->win_changed = true;
    }
    s->running = true;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
    if (pthread_create(&s->game_thread, &attr, game_thread_fn, s) == 0) {
        s->game_thread_started = true;
    }
    pthread_attr_destroy(&attr);

    if (pthread_create(&s->render_thread, NULL, render_thread_fn, s) == 0) {
        s->render_thread_started = true;
    }
    g_sess = s;
    pthread_mutex_unlock(&g_sess_lock);
    return (jlong)(intptr_t)s;
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSurfaceCreated(
    JNIEnv* env, jobject thiz, jlong sid, jobject jSurface, jint w, jint h) {
    (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    if (s->pending_win) ANativeWindow_release(s->pending_win);
    s->pending_win = jSurface ? ANativeWindow_fromSurface(env, jSurface) : NULL;
    s->win_changed = true;
    s->surf_w = w; s->surf_h = h;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSurfaceChanged(
    JNIEnv* env, jobject thiz, jlong sid, jint w, jint h) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    s->surf_w = w; s->surf_h = h;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSurfaceDestroyed(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    if (s->pending_win) { ANativeWindow_release(s->pending_win); s->pending_win = NULL; }
    s->win_destroyed = true;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, false);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSetPaused(
    JNIEnv* env, jobject thiz, jlong sid, jboolean paused) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    s->paused = (paused != JNI_FALSE);
    if (!s->paused) signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSetDisplayOptions(
    JNIEnv* env, jobject thiz, jlong sid, jboolean aspectFill, jboolean linearFilter, jboolean muted) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    s->aspect_fill = (aspectFill != JNI_FALSE);
    s->linear_filter = (linearFilter != JNI_FALSE);
    s->muted = (muted != JNI_FALSE);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSetResolution(
    JNIEnv* env, jobject thiz, jlong sid, jint w, jint h) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WAInputEvent ev = { .kind = EV_SET_RES, .a = w, .b = h };
    push_event(s, ev);
}

JNIEXPORT jint JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeGetFramebufferSize(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return (640 << 16) | 480;
    pthread_mutex_lock(&s->fb_lock);
    uint32_t fw = s->fb_w ? s->fb_w : 640u;
    uint32_t fh = s->fb_h ? s->fb_h : 480u;
    pthread_mutex_unlock(&s->fb_lock);
    return (jint)(((fw & 0xffffu) << 16) | (fh & 0xffffu));
}

JNIEXPORT jint JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeMapTouch(
    JNIEnv* env, jobject thiz, jlong sid, jfloat sx, jfloat sy) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return 0;
    pthread_mutex_lock(&s->surf_lock);
    int32_t vx = s->vp_x, vy = s->vp_y, vw = s->vp_w, vh = s->vp_h;
    int32_t sh = s->surf_h;
    pthread_mutex_unlock(&s->surf_lock);

    pthread_mutex_lock(&s->fb_lock);
    uint32_t fw = s->fb_w ? s->fb_w : 640u;
    uint32_t fh = s->fb_h ? s->fb_h : 480u;
    pthread_mutex_unlock(&s->fb_lock);

    if (vw <= 0 || vh <= 0) return 0;
    float top_y = (float)(sh - (vy + vh));
    float nx = (sx - (float)vx) / (float)vw;
    float ny = (sy - top_y) / (float)vh;
    if (nx < 0.f) nx = 0.f; if (nx > 1.f) nx = 1.f;
    if (ny < 0.f) ny = 0.f; if (ny > 1.f) ny = 1.f;
    int32_t gx = (int32_t)(nx * (float)(fw - 1u) + 0.5f);
    int32_t gy = (int32_t)(ny * (float)(fh - 1u) + 0.5f);
    return ((gx & 0xffff) << 16) | (gy & 0xffff);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSendMouseMove(
    JNIEnv* env, jobject thiz, jlong sid, jint gx, jint gy) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WAInputEvent ev = { .kind = EV_MOUSE_MOVE, .a = gx, .b = gy };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSendMouseButton(
    JNIEnv* env, jobject thiz, jlong sid, jint btn, jboolean down, jint gx, jint gy) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WAInputEvent ev = { .kind = EV_MOUSE_BTN, .a = gx, .b = gy, .c = btn, .down = (down != JNI_FALSE) };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSendMouseDblClk(
    JNIEnv* env, jobject thiz, jlong sid, jint btn, jint gx, jint gy) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WAInputEvent ev = { .kind = EV_MOUSE_DBL, .a = gx, .b = gy, .c = btn };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSendKey(
    JNIEnv* env, jobject thiz, jlong sid, jint vk, jboolean down) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WAInputEvent ev = { .kind = EV_KEY, .a = vk, .down = (down != JNI_FALSE) };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeSendChar(
    JNIEnv* env, jobject thiz, jlong sid, jint ch) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WAInputEvent ev = { .kind = EV_CHAR, .a = ch };
    push_event(s, ev);
}

JNIEXPORT jint JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeGetUiState(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return 0;
    pthread_mutex_lock(&s->fb_lock);
    jint mask = 0;
    if (s->in_match) mask |= 1;
    if (s->ime_visible) mask |= 2;
    if (s->quit_requested) mask |= 4;
    if (s->on_main_menu) mask |= 8;
    pthread_mutex_unlock(&s->fb_lock);
    return mask;
}

JNIEXPORT jboolean JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeGetLogoRect(
    JNIEnv* env, jobject thiz, jlong sid, jfloatArray outRect) {
    (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s || !outRect) return JNI_FALSE;

    pthread_mutex_lock(&s->surf_lock);
    int32_t vx = s->vp_x, vy = s->vp_y, vw = s->vp_w, vh = s->vp_h;
    int32_t sh = s->surf_h;
    pthread_mutex_unlock(&s->surf_lock);

    pthread_mutex_lock(&s->fb_lock);
    bool on_mm = s->on_main_menu;
    uint32_t fw = s->fb_w ? s->fb_w : 640u;
    uint32_t fh = s->fb_h ? s->fb_h : 480u;
    int32_t lx = s->logo_x, ly = s->logo_y, lw = s->logo_w, lh = s->logo_h;
    pthread_mutex_unlock(&s->fb_lock);

    if (!on_mm || vw <= 0 || vh <= 0 || lw <= 0 || lh <= 0) return JNI_FALSE;
    float top_y = (float)(sh - (vy + vh));
    float sx = (float)vw / (float)fw;
    float sy = (float)vh / (float)fh;
    jfloat rect[4] = {
        (float)vx + (float)lx * sx,
        top_y + (float)ly * sy,
        (float)vx + (float)(lx + lw) * sx,
        top_y + (float)(ly + lh) * sy
    };
    (*env)->SetFloatArrayRegion(env, outRect, 0, 4, rect);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeGetViewportRect(
    JNIEnv* env, jobject thiz, jlong sid, jfloatArray outRect) {
    (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s || !outRect) return JNI_FALSE;

    pthread_mutex_lock(&s->surf_lock);
    int32_t vx = s->vp_x, vy = s->vp_y, vw = s->vp_w, vh = s->vp_h;
    int32_t sh = s->surf_h;
    pthread_mutex_unlock(&s->surf_lock);

    if (vw <= 0 || vh <= 0 || sh <= 0) return JNI_FALSE;
    float top_y = (float)(sh - (vy + vh));
    jfloat rect[4] = {
        (float)vx,
        top_y,
        (float)(vx + vw),
        top_y + (float)vh
    };
    (*env)->SetFloatArrayRegion(env, outRect, 0, 4, rect);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeIsPointInEditField(
    JNIEnv* env, jobject thiz, jlong sid, jint gx, jint gy) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s || !s->running || s->quit_requested) return JNI_FALSE;
    return wa_ui_is_point_in_edit(&s->proc, (int32_t)gx, (int32_t)gy) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeGetLastError(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s || !s->last_error[0]) return NULL;
    return (*env)->NewStringUTF(env, s->last_error);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeRequestQuit(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WAAndroidSession* s = (WAAndroidSession*)(intptr_t)sid;
    if (!s) return;
    s->quit_requested = true;
    WAInputEvent ev = { .kind = EV_QUIT };
    push_event(s, ev);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsarmageddon_recomp_MainActivity_nativeShutdown(
    JNIEnv* env, jobject thiz) {
    (void)thiz;
    pthread_mutex_lock(&g_sess_lock);
    destroy_session_locked(env);
    pthread_mutex_unlock(&g_sess_lock);
}
