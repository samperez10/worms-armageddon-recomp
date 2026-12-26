#include "wa_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// OpenGL 1.1 software framebuffer renderer for WA Renderer=5 (OpenGL 32-bit Software Palette)
// plus minimal DDRAW.dll stubs.
static void ensure_gl_tex(WAProcess* p, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > 4096 || h > 4096) return;
    if (p->gl_tex_w == w && p->gl_tex_h == h && p->gl_tex_rgba) return;
    free(p->gl_tex_rgba);
    p->gl_tex_rgba = (uint32_t*)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    p->gl_tex_w = w;
    p->gl_tex_h = h;
}

static void upload_gl_rect(WAProcess* p, uint32_t xoff, uint32_t yoff, uint32_t w, uint32_t h,
                           uint32_t fmt, uint32_t type, uint32_t pixels) {
    if (!pixels || !p->gl_tex_rgba) return;
    static int logged = 0;
    if (logged < 4) {
        logged++;
        printf("[WA GL] upload x=%u y=%u %ux%u fmt=0x%x type=0x%x tex=%ux%u\n",
               xoff, yoff, w, h, fmt, type, p->gl_tex_w, p->gl_tex_h);
        fflush(stdout);
    }
    const uint8_t* src = p->cpu.mem + pixels;
    uint32_t copy_w = (xoff < p->gl_tex_w) ? ((xoff + w <= p->gl_tex_w) ? w : (p->gl_tex_w - xoff)) : 0;
    uint32_t copy_h = (yoff < p->gl_tex_h) ? ((yoff + h <= p->gl_tex_h) ? h : (p->gl_tex_h - yoff)) : 0;

    // Fast path (~10x faster): GL_BGRA u8 on little-endian is already native 0xAARRGGBB uint32_t!
    if (fmt == 0x80e1u && type == 0x1401u) {
        size_t row_bytes = (size_t)copy_w * 4u;
        for (uint32_t y = 0; y < copy_h; y++) {
            uint32_t* dst_row = p->gl_tex_rgba + (size_t)(yoff + y) * p->gl_tex_w + xoff;
            const uint8_t* src_row = src + (size_t)y * (size_t)w * 4u;
            memcpy(dst_row, src_row, row_bytes);
        }
        p->fb_dirty = true;
        return;
    }

    for (uint32_t y = 0; y < copy_h; y++) {
        uint32_t* dst_row = p->gl_tex_rgba + (size_t)(yoff + y) * p->gl_tex_w + xoff;
        for (uint32_t x = 0; x < copy_w; x++) {
            uint32_t argb = 0xff000000u;
            if (fmt == 0x1908u) { // GL_RGBA
                const uint8_t* px = src + ((size_t)y * w + x) * 4u;
                argb = 0xff000000u | ((uint32_t)px[0] << 16) | ((uint32_t)px[1] << 8) | px[2];
            } else if (fmt == 0x1907u && type == 0x1401u) { // GL_RGB u8
                const uint8_t* px = src + ((size_t)y * w + x) * 3u;
                argb = 0xff000000u | ((uint32_t)px[0] << 16) | ((uint32_t)px[1] << 8) | px[2];
            } else if (fmt == 0x80e0u && type == 0x1401u) { // GL_BGR u8
                const uint8_t* px = src + ((size_t)y * w + x) * 3u;
                argb = 0xff000000u | ((uint32_t)px[2] << 16) | ((uint32_t)px[1] << 8) | px[0];
            } else if (type == 0x8363u) { // GL_UNSIGNED_SHORT_5_6_5
                uint16_t v = (uint16_t)(src[((size_t)y * w + x) * 2u] | (src[((size_t)y * w + x) * 2u + 1u] << 8));
                uint32_t r = ((v >> 11) & 31u) * 255u / 31u;
                uint32_t g = ((v >> 5) & 63u) * 255u / 63u;
                uint32_t b = (v & 31u) * 255u / 31u;
                argb = 0xff000000u | (r << 16) | (g << 8) | b;
            }
            dst_row[x] = argb;
        }
    }
    p->fb_dirty = true;
}

bool wa_opengl_call(WAProcess* p, const char* name) {
    CpuContext* c = &p->cpu;
    if (!strcmp(name, "wglCreateContext")) {
        p->in_game_opengl = true;
        wa_ret(c, 1, 0x77000001u);
        return true;
    }
    if (!strcmp(name, "wglMakeCurrent")) {
        p->in_game_opengl = (wa_arg(c, 1) != 0);
        wa_ret(c, 2, 1);
        return true;
    }
    if (!strcmp(name, "wglDeleteContext")) {
        p->in_game_opengl = false;
        wa_ret(c, 1, 1);
        return true;
    }
    if (!strcmp(name, "wglGetCurrentDC")) { wa_ret(c, 0, 1); return true; }
    if (!strcmp(name, "wglGetProcAddress")) {
        wa_ret(c, 1, 0); // Force clean OpenGL 1.1 software palette path
        return true;
    }
    if (!strcmp(name, "glGetString")) {
        uint32_t pname = wa_arg(c, 0);
        int idx = 0;
        const char* s = "1.1.0";
        if (pname == 0x1f00u) { idx = 1; s = "WA-Recomp"; }
        else if (pname == 0x1f01u) { idx = 2; s = "OpenGL 1.1 Software"; }
        else if (pname == 0x1f03u) { idx = 3; s = ""; }
        if (!p->gl_str_va[idx]) {
            uint32_t va = wa_heap_alloc(p, (uint32_t)strlen(s) + 1u, false);
            strcpy((char*)(c->mem + va), s);
            p->gl_str_va[idx] = va;
        }
        wa_ret(c, 1, p->gl_str_va[idx]);
        return true;
    }
    if (!strcmp(name, "glGetError")) { wa_ret(c, 0, 0); return true; }
    if (!strcmp(name, "glGenTextures")) {
        uint32_t n = wa_arg(c, 0), dst = wa_arg(c, 1);
        for (uint32_t i = 0; i < n; i++) {
            mem_wr32(c->mem, dst + i * 4u, ++p->gl_next_tex);
        }
        wa_ret(c, 2, 0);
        return true;
    }
    if (!strcmp(name, "glBindTexture")) {
        p->gl_bound_tex = wa_arg(c, 1);
        wa_ret(c, 2, 0);
        return true;
    }
    if (!strcmp(name, "glViewport")) {
        p->gl_vp_x = (int32_t)wa_arg(c, 0);
        p->gl_vp_y = (int32_t)wa_arg(c, 1);
        p->gl_vp_w = (int32_t)wa_arg(c, 2);
        p->gl_vp_h = (int32_t)wa_arg(c, 3);
        wa_ret(c, 4, 0);
        return true;
    }
    if (!strcmp(name, "glTexImage2D")) {
        uint32_t w = wa_arg(c, 3), h = wa_arg(c, 4), fmt = wa_arg(c, 6), type = wa_arg(c, 7), pixels = wa_arg(c, 8);
        ensure_gl_tex(p, w, h);
        upload_gl_rect(p, 0, 0, w, h, fmt, type, pixels);
        wa_ret(c, 9, 0);
        return true;
    }
    if (!strcmp(name, "glTexSubImage2D")) {
        uint32_t xoff = wa_arg(c, 2), yoff = wa_arg(c, 3), w = wa_arg(c, 4), h = wa_arg(c, 5);
        uint32_t fmt = wa_arg(c, 6), type = wa_arg(c, 7), pixels = wa_arg(c, 8);
        upload_gl_rect(p, xoff, yoff, w, h, fmt, type, pixels);
        wa_ret(c, 9, 0);
        return true;
    }
    if (!strcmp(name, "glTexImage1D")) { wa_ret(c, 8, 0); return true; }
    if (!strcmp(name, "glTexSubImage1D")) { wa_ret(c, 7, 0); return true; }
    if (!strcmp(name, "glTexParameteri")) { wa_ret(c, 3, 0); return true; }
    if (!strcmp(name, "glPixelStorei")) { wa_ret(c, 2, 0); return true; }
    if (!strcmp(name, "glHint")) { wa_ret(c, 2, 0); return true; }
    if (!strcmp(name, "glMatrixMode")) { wa_ret(c, 1, 0); return true; }
    if (!strcmp(name, "glLoadIdentity")) { wa_ret(c, 0, 0); return true; }
    if (!strcmp(name, "glOrtho")) { wa_ret(c, 12, 0); return true; } // 6 doubles = 12 dwords!
    if (!strcmp(name, "glEnable") || !strcmp(name, "glDisable") || !strcmp(name, "glEnableClientState")) {
        wa_ret(c, 1, 0); return true;
    }
    if (!strcmp(name, "glBegin")) { wa_ret(c, 1, 0); return true; }
    if (!strcmp(name, "glEnd") || !strcmp(name, "glFlush")) { wa_ret(c, 0, 0); return true; }
    if (!strcmp(name, "glTexCoord2f") || !strcmp(name, "glVertex2i")) { wa_ret(c, 2, 0); return true; }
    fprintf(stderr, "[WA OpenGL] unhandled %s\n", name);
    return false;
}

bool wa_ddraw_call(WAProcess* p, const char* name) {
    CpuContext* c = &p->cpu;
    if (!strcmp(name, "SetAppCompatData")) { wa_ret(c, 2, 0); return true; }
    if (!strcmp(name, "DirectDrawEnumerateExA")) { wa_ret(c, 3, 0); return true; }
    if (!strcmp(name, "DirectDrawCreate")) { wa_ret(c, 3, 0x80004005u); return true; }
    if (!strcmp(name, "DirectDrawCreateEx")) { wa_ret(c, 4, 0x80004005u); return true; }
    return false;
}
