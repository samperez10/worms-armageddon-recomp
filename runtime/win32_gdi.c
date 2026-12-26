#include "wa_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// GDI32 2D blitter, DIB sections, 8-bit palettes, pens/brushes/fonts, and SwapBuffers.
static uint32_t alloc_gdi_obj(WAProcess* p, WAGdiKind kind) {
    for (int i = 16; i < WA_MAX_GDI_OBJS; i++) {
        if (!p->gdi_objs[i].used) {
            memset(&p->gdi_objs[i], 0, sizeof(WAGdiObj));
            p->gdi_objs[i].used = true;
            p->gdi_objs[i].kind = kind;
            return 0x80000000u + (uint32_t)i;
        }
    }
    return 0;
}

static WAGdiObj* get_gdi_obj(WAProcess* p, uint32_t h) {
    if (h < 0x80000000u) return NULL;
    uint32_t idx = h - 0x80000000u;
    if (idx >= WA_MAX_GDI_OBJS || !p->gdi_objs[idx].used) return NULL;
    return &p->gdi_objs[idx];
}

static uint32_t alloc_dc(WAProcess* p, uint32_t hwnd, bool is_screen) {
    for (int i = 1; i < WA_MAX_DCS; i++) {
        if (!p->dcs[i].used) {
            memset(&p->dcs[i], 0, sizeof(WADc));
            p->dcs[i].used = true;
            p->dcs[i].hwnd = hwnd;
            p->dcs[i].is_screen = is_screen;
            p->dcs[i].bk_mode = 2; // OPAQUE
            p->dcs[i].bk_color = 0x00ffffffu;
            p->dcs[i].text_color = 0x00000000u;
            p->dcs[i].sel_brush = 0x80000001u;
            p->dcs[i].sel_pen = 0x80000006u;
            p->dcs[i].sel_font = 0x8000000au;
            p->dcs[i].sel_palette = 0x8000000fu;
            return 0x81000000u + (uint32_t)i;
        }
    }
    return 0;
}

static WADc* get_dc(WAProcess* p, uint32_t hdc) {
    if (hdc < 0x81000000u) return NULL;
    uint32_t idx = hdc - 0x81000000u;
    if (idx >= WA_MAX_DCS || !p->dcs[idx].used) return NULL;
    return &p->dcs[idx];
}

void wa_gdi_init(WAProcess* p) {
    // Stock objects 0..15 mapped to handles 0x80000000..0x8000000f
    const uint32_t brush_colors[6] = {0xffffffu, 0xc0c0c0u, 0x808080u, 0x404040u, 0x000000u, 0u};
    for (int i = 0; i < 6; i++) {
        p->gdi_objs[i].used = true;
        p->gdi_objs[i].kind = WA_GDI_BRUSH;
        p->gdi_objs[i].color = brush_colors[i];
        p->gdi_objs[i].style = (i == 5) ? 1u : 0u; // NULL_BRUSH
    }
    for (int i = 6; i <= 8; i++) {
        p->gdi_objs[i].used = true;
        p->gdi_objs[i].kind = WA_GDI_PEN;
        p->gdi_objs[i].color = (i == 6) ? 0xffffffu : 0x000000u;
        p->gdi_objs[i].pen_width = 1;
    }
    for (int i = 9; i <= 14; i++) {
        p->gdi_objs[i].used = true;
        p->gdi_objs[i].kind = WA_GDI_FONT;
        p->gdi_objs[i].font_height = 14;
        strcpy(p->gdi_objs[i].font_name, "System");
    }
    p->gdi_objs[15].used = true;
    p->gdi_objs[15].kind = WA_GDI_PALETTE;
    p->gdi_objs[15].palette_count = 256;
    for (int i = 0; i < 256; i++) {
        p->gdi_objs[15].palette_rgba[i] = 0xff000000u | ((uint32_t)i << 16) | ((uint32_t)i << 8) | (uint32_t)i;
    }
}

uint32_t wa_gdi_get_window_dc(WAProcess* p, uint32_t hwnd) {
    return alloc_dc(p, hwnd, true);
}

void wa_gdi_release_dc(WAProcess* p, uint32_t hdc) {
    WADc* dc = get_dc(p, hdc);
    if (dc) dc->used = false;
}

uint32_t wa_load_bmp_file(WAProcess* p, const char* win_path) {
    uint8_t* raw = NULL;
    size_t fsz = 0;
    if (!wa_vfs_read_all(p, win_path, &raw, &fsz) || fsz < 54 || fsz > 64 * 1024 * 1024) {
        free(raw);
        return 0;
    }
    if (raw[0] != 'B' || raw[1] != 'M') { free(raw); return 0; }

    uint32_t bf_off = (uint32_t)raw[10] | ((uint32_t)raw[11] << 8) | ((uint32_t)raw[12] << 16) | ((uint32_t)raw[13] << 24);
    uint32_t hdr_sz = (uint32_t)raw[14] | ((uint32_t)raw[15] << 8) | ((uint32_t)raw[16] << 16) | ((uint32_t)raw[17] << 24);
    int32_t w = (int32_t)((uint32_t)raw[18] | ((uint32_t)raw[19] << 8) | ((uint32_t)raw[20] << 16) | ((uint32_t)raw[21] << 24));
    int32_t h_raw = (int32_t)((uint32_t)raw[22] | ((uint32_t)raw[23] << 8) | ((uint32_t)raw[24] << 16) | ((uint32_t)raw[25] << 24));
    uint16_t bpp = (uint16_t)(raw[28] | (raw[29] << 8));
    uint32_t comp = (uint32_t)raw[30] | ((uint32_t)raw[31] << 8) | ((uint32_t)raw[32] << 16) | ((uint32_t)raw[33] << 24);
    uint32_t clr_used = (uint32_t)raw[46] | ((uint32_t)raw[47] << 8) | ((uint32_t)raw[48] << 16) | ((uint32_t)raw[49] << 24);
    int32_t h = h_raw < 0 ? -h_raw : h_raw;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || bpp == 0) { free(raw); return 0; }

    uint32_t stride = (((uint32_t)w * bpp + 31u) / 32u) * 4u;
    uint32_t bits_sz = stride * (uint32_t)h;
    uint32_t bits_va = wa_heap_alloc(p, bits_sz, true);
    if (!bits_va) { free(raw); return 0; }

    if (comp == 1u && bpp == 8) {
        // BI_RLE8 decode into bottom-up DIB buffer
        uint32_t pos = bf_off;
        int32_t rx = 0, ry = 0;
        while (pos + 2 <= (uint32_t)fsz && ry < h) {
            uint8_t cnt = raw[pos++], val = raw[pos++];
            if (cnt > 0) {
                for (uint8_t k = 0; k < cnt && rx < w; k++, rx++) {
                    p->cpu.mem[bits_va + (uint32_t)ry * stride + (uint32_t)rx] = val;
                }
            } else if (val == 0) { rx = 0; ry++; }
            else if (val == 1) { break; }
            else if (val == 2 && pos + 2 <= (uint32_t)fsz) { rx += raw[pos++]; ry += raw[pos++]; }
            else {
                for (uint8_t k = 0; k < val && pos < (uint32_t)fsz && rx < w; k++, rx++) {
                    p->cpu.mem[bits_va + (uint32_t)ry * stride + (uint32_t)rx] = raw[pos++];
                }
                if (val & 1) pos++;
            }
        }
    } else if (bf_off < (uint32_t)fsz) {
        uint32_t avail = (uint32_t)fsz - bf_off;
        uint32_t copy_n = avail < bits_sz ? avail : bits_sz;
        memcpy(p->cpu.mem + bits_va, raw + bf_off, copy_n);
    }

    uint32_t hbm = alloc_gdi_obj(p, WA_GDI_BITMAP);
    WAGdiObj* o = get_gdi_obj(p, hbm);
    if (!o) { wa_heap_free(p, bits_va); free(raw); return 0; }
    o->width = w;
    o->height = h;
    o->bpp = bpp;
    o->pitch = (h_raw > 0) ? -(int32_t)stride : (int32_t)stride;
    o->bits_va = bits_va;
    if (bpp <= 8) {
        uint32_t pal_n = clr_used ? clr_used : (1u << bpp);
        if (pal_n > 256u) pal_n = 256u;
        o->palette_count = pal_n;
        uint32_t pal_off = 14u + hdr_sz;
        for (uint32_t i = 0; i < pal_n && pal_off + i * 4u + 3u < (uint32_t)fsz; i++) {
            uint8_t b = raw[pal_off + i * 4u + 0u];
            uint8_t g = raw[pal_off + i * 4u + 1u];
            uint8_t r = raw[pal_off + i * 4u + 2u];
            o->palette_rgba[i] = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        }
    }
    free(raw);
    return hbm;
}

uint32_t wa_load_bitmap_resource(WAProcess* p, uint32_t res_id, const char* res_name) {
    uint32_t data_va = 0, sz = 0;
    if (!wa_find_resource(p, 2u, NULL, res_id, res_name, &data_va, &sz)) return 0; // RT_BITMAP = 2
    if (sz < 40u) return 0;
    const uint8_t* mem = p->cpu.mem;
    int32_t w = (int32_t)mem_rd32(mem, data_va + 4u);
    int32_t h_raw = (int32_t)mem_rd32(mem, data_va + 8u);
    int32_t h = h_raw < 0 ? -h_raw : h_raw;
    uint16_t bpp = mem_rd16(mem, data_va + 14u);
    uint32_t clr_used = mem_rd32(mem, data_va + 32u);
    uint32_t pal_n = (bpp <= 8) ? (clr_used ? clr_used : (1u << bpp)) : 0u;
    uint32_t hdr_sz = mem_rd32(mem, data_va + 0u);
    uint32_t pal_va = data_va + hdr_sz;
    uint32_t pix_va = pal_va + pal_n * 4u;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return 0;

    uint32_t hbm = alloc_gdi_obj(p, WA_GDI_BITMAP);
    WAGdiObj* o = get_gdi_obj(p, hbm);
    if (!o) return 0;
    o->width = w;
    o->height = h;
    o->bpp = 32;
    o->pitch = w * 4;
    o->host_pixels = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
    uint32_t* dst = (uint32_t*)o->host_pixels;
    uint32_t row_bytes = (((uint32_t)w * bpp + 31u) / 32u) * 4u;
    for (int32_t y = 0; y < h; y++) {
        int32_t src_y = (h_raw > 0) ? (h - 1 - y) : y;
        uint32_t row_va = pix_va + (uint32_t)src_y * row_bytes;
        for (int32_t x = 0; x < w; x++) {
            uint32_t rgba = 0xff000000u;
            if (bpp == 8) {
                uint8_t idx = mem_rd8(mem, row_va + (uint32_t)x);
                uint32_t rgb = mem_rd32(mem, pal_va + (uint32_t)idx * 4u);
                uint8_t b = rgb & 0xffu, g = (rgb >> 8) & 0xffu, r = (rgb >> 16) & 0xffu;
                rgba = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            } else if (bpp == 24) {
                uint8_t b = mem_rd8(mem, row_va + (uint32_t)x * 3u + 0u);
                uint8_t g = mem_rd8(mem, row_va + (uint32_t)x * 3u + 1u);
                uint8_t r = mem_rd8(mem, row_va + (uint32_t)x * 3u + 2u);
                rgba = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            } else if (bpp == 32) {
                rgba = 0xff000000u | (mem_rd32(mem, row_va + (uint32_t)x * 4u) & 0x00ffffffu);
            } else if (bpp == 4) {
                uint8_t byte = mem_rd8(mem, row_va + (uint32_t)(x >> 1));
                uint8_t idx = (x & 1) ? (byte & 0xfu) : (byte >> 4);
                uint32_t rgb = mem_rd32(mem, pal_va + (uint32_t)idx * 4u);
                rgba = 0xff000000u | (rgb & 0x00ffffffu);
            } else if (bpp == 1) {
                uint8_t byte = mem_rd8(mem, row_va + (uint32_t)(x >> 3));
                uint8_t idx = (byte >> (7 - (x & 7))) & 1u;
                uint32_t rgb = mem_rd32(mem, pal_va + (uint32_t)idx * 4u);
                rgba = 0xff000000u | (rgb & 0x00ffffffu);
            }
            dst[(size_t)y * (size_t)w + (size_t)x] = rgba;
        }
    }
    return hbm;
}

// Helper from win32_ui.c to get screen-space origin of an HWND
extern void wa_ui_get_window_origin(WAProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y);

static uint32_t colorref_to_argb(uint32_t cr) {
    uint32_t r = cr & 0xffu, g = (cr >> 8) & 0xffu, b = (cr >> 16) & 0xffu;
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static uint8_t nearest_palette_index(const WAGdiObj* bm, uint32_t argb) {
    int32_t tr = (int32_t)((argb >> 16) & 0xffu);
    int32_t tg = (int32_t)((argb >> 8) & 0xffu);
    int32_t tb = (int32_t)(argb & 0xffu);
    uint32_t n = bm->palette_count ? bm->palette_count : 256u;
    uint32_t best = 0;
    int32_t best_d = 0x7fffffff;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = bm->palette_rgba[i];
        int32_t dr = tr - (int32_t)((c >> 16) & 0xffu);
        int32_t dg = tg - (int32_t)((c >> 8) & 0xffu);
        int32_t db = tb - (int32_t)(c & 0xffu);
        int32_t d = dr * dr + dg * dg + db * db;
        if (d == 0) return (uint8_t)i;
        if (d < best_d) { best_d = d; best = i; }
    }
    return (uint8_t)best;
}

static uint32_t read_dc_pixel(WAProcess* p, WADc* dc, int32_t x, int32_t y) {
    if (dc->is_screen) {
        int32_t ox = 0, oy = 0;
        if (dc->hwnd) wa_ui_get_window_origin(p, dc->hwnd, &ox, &oy);
        x += ox + dc->vport_ox;
        y += oy + dc->vport_oy;
        if (x < 0 || y < 0 || (uint32_t)x >= p->fb_width || (uint32_t)y >= p->fb_height) return 0xff000000u;
        return p->fb_rgba[(size_t)y * p->fb_width + (size_t)x];
    }
    x += dc->vport_ox;
    y += dc->vport_oy;
    WAGdiObj* bm = get_gdi_obj(p, dc->sel_bitmap);
    if (!bm || bm->kind != WA_GDI_BITMAP || x < 0 || y < 0 || x >= bm->width || y >= bm->height) return 0xff000000u;
    if (bm->host_pixels) return ((const uint32_t*)bm->host_pixels)[(size_t)y * (size_t)bm->width + (size_t)x];
    if (bm->bits_va) {
        int32_t sy = (bm->pitch < 0) ? (bm->height - 1 - y) : y;
        uint32_t stride = (uint32_t)(bm->pitch < 0 ? -bm->pitch : bm->pitch);
        uint32_t row = bm->bits_va + (uint32_t)sy * stride;
        if (bm->bpp == 8) {
            uint8_t idx = mem_rd8(p->cpu.mem, row + (uint32_t)x);
            return bm->palette_rgba[idx];
        } else if (bm->bpp == 1) {
            uint8_t b = mem_rd8(p->cpu.mem, row + (uint32_t)(x >> 3));
            uint8_t idx = (b >> (7 - (x & 7))) & 1u;
            return bm->palette_rgba[idx];
        } else if (bm->bpp == 4) {
            uint8_t b = mem_rd8(p->cpu.mem, row + (uint32_t)(x >> 1));
            uint8_t idx = (x & 1) ? (b & 0xfu) : (b >> 4);
            return bm->palette_rgba[idx];
        } else if (bm->bpp == 16) {
            uint16_t v = mem_rd16(p->cpu.mem, row + (uint32_t)x * 2u);
            uint32_t r = ((v >> 10) & 31u) * 255u / 31u;
            uint32_t g = ((v >> 5) & 31u) * 255u / 31u;
            uint32_t b = (v & 31u) * 255u / 31u;
            return 0xff000000u | (r << 16) | (g << 8) | b;
        } else if (bm->bpp == 24) {
            uint8_t b = mem_rd8(p->cpu.mem, row + (uint32_t)x * 3u + 0u);
            uint8_t g = mem_rd8(p->cpu.mem, row + (uint32_t)x * 3u + 1u);
            uint8_t r = mem_rd8(p->cpu.mem, row + (uint32_t)x * 3u + 2u);
            return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        } else if (bm->bpp == 32) {
            return 0xff000000u | (mem_rd32(p->cpu.mem, row + (uint32_t)x * 4u) & 0x00ffffffu);
        }
    }
    return 0xff000000u;
}

static void write_dc_pixel(WAProcess* p, WADc* dc, int32_t x, int32_t y, uint32_t argb) {
    if (dc->is_screen) {
        int32_t ox = 0, oy = 0;
        if (dc->hwnd) wa_ui_get_window_origin(p, dc->hwnd, &ox, &oy);
        x += ox + dc->vport_ox;
        y += oy + dc->vport_oy;
        if (x < 0 || y < 0 || (uint32_t)x >= p->fb_width || (uint32_t)y >= p->fb_height) return;
        p->fb_rgba[(size_t)y * p->fb_width + (size_t)x] = 0xff000000u | (argb & 0x00ffffffu);
        p->fb_dirty = true;
        return;
    }
    x += dc->vport_ox;
    y += dc->vport_oy;
    WAGdiObj* bm = get_gdi_obj(p, dc->sel_bitmap);
    if (!bm || bm->kind != WA_GDI_BITMAP || x < 0 || y < 0 || x >= bm->width || y >= bm->height) return;
    if (bm->host_pixels) {
        ((uint32_t*)bm->host_pixels)[(size_t)y * (size_t)bm->width + (size_t)x] = 0xff000000u | (argb & 0x00ffffffu);
    } else if (bm->bits_va) {
        int32_t sy = (bm->pitch < 0) ? (bm->height - 1 - y) : y;
        uint32_t stride = (uint32_t)(bm->pitch < 0 ? -bm->pitch : bm->pitch);
        uint32_t row = bm->bits_va + (uint32_t)sy * stride;
        if (bm->bpp == 32) {
            mem_wr32(p->cpu.mem, row + (uint32_t)x * 4u, argb & 0x00ffffffu);
        } else if (bm->bpp == 24) {
            mem_wr8(p->cpu.mem, row + (uint32_t)x * 3u + 0u, (uint8_t)(argb & 0xffu));
            mem_wr8(p->cpu.mem, row + (uint32_t)x * 3u + 1u, (uint8_t)((argb >> 8) & 0xffu));
            mem_wr8(p->cpu.mem, row + (uint32_t)x * 3u + 2u, (uint8_t)((argb >> 16) & 0xffu));
        } else if (bm->bpp == 8) {
            mem_wr8(p->cpu.mem, row + (uint32_t)x, nearest_palette_index(bm, argb));
        }
    }
}

static uint32_t apply_rop(uint32_t rop, uint32_t dst_c, uint32_t src_c, uint32_t pat_c) {
    switch (rop) {
    case 0x00cc0020u: return src_c; // SRCCOPY
    case 0x00000042u: return 0xff000000u; // BLACKNESS
    case 0x00ff0062u: return 0xffffffffu; // WHITENESS
    case 0x00f00021u: return pat_c; // PATCOPY
    case 0x008800c6u: return 0xff000000u | ((dst_c & src_c) & 0x00ffffffu); // SRCAND
    case 0x00ee0086u: return 0xff000000u | ((dst_c | src_c) & 0x00ffffffu); // SRCPAINT
    case 0x00660046u: return 0xff000000u | ((dst_c ^ src_c) & 0x00ffffffu); // SRCINVERT
    case 0x00550009u: return 0xff000000u | ((~dst_c) & 0x00ffffffu); // DSTINVERT
    case 0x00330008u: return 0xff000000u | ((~src_c) & 0x00ffffffu); // NOTSRCCOPY
    default: return src_c;
    }
}

void wa_present_framebuffer(WAProcess* p) {
    p->present_count++;
    p->fb_dirty = false;
    if (p->on_present) {
        if (p->in_game_opengl && p->gl_tex_rgba && p->gl_tex_w && p->gl_tex_h) {
            uint32_t pw = (p->gl_vp_w > 0 && (uint32_t)p->gl_vp_w <= p->gl_tex_w) ? (uint32_t)p->gl_vp_w : p->gl_tex_w;
            uint32_t ph = (p->gl_vp_h > 0 && (uint32_t)p->gl_vp_h <= p->gl_tex_h) ? (uint32_t)p->gl_vp_h : p->gl_tex_h;
            if (pw == p->gl_tex_w && ph == p->gl_tex_h) {
                p->on_present(p, p->gl_tex_rgba, pw, ph);
            } else {
                if (p->fb_width != pw || p->fb_height != ph || !p->fb_rgba) {
                    free(p->fb_rgba);
                    p->fb_rgba = (uint32_t*)malloc((size_t)pw * (size_t)ph * sizeof(uint32_t));
                    p->fb_width = pw;
                    p->fb_height = ph;
                }
                for (uint32_t y = 0; y < ph; y++) {
                    memcpy(p->fb_rgba + (size_t)y * pw, p->gl_tex_rgba + (size_t)y * p->gl_tex_w, (size_t)pw * 4u);
                }
                p->on_present(p, p->fb_rgba, pw, ph);
            }
        } else if (p->fb_rgba) {
            p->on_present(p, p->fb_rgba, p->fb_width, p->fb_height);
        }
    }
}

bool wa_gdi32_call(WAProcess* p, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcmp(name, "CreateCompatibleDC")) { wa_ret(c, 1, alloc_dc(p, 0, false)); return true; }
    if (!strcmp(name, "DeleteDC")) { wa_gdi_release_dc(p, wa_arg(c, 0)); wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "GetStockObject")) {
        uint32_t idx = wa_arg(c, 0);
        if (idx > 15u) idx = 0u;
        wa_ret(c, 1, 0x80000000u + idx);
        return true;
    }
    if (!strcmp(name, "SelectObject")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t hobj = wa_arg(c, 1);
        WAGdiObj* o = get_gdi_obj(p, hobj);
        uint32_t prev = 0;
        if (dc && o) {
            switch (o->kind) {
            case WA_GDI_BITMAP: prev = dc->sel_bitmap; dc->sel_bitmap = hobj; break;
            case WA_GDI_BRUSH:  prev = dc->sel_brush;  dc->sel_brush = hobj; break;
            case WA_GDI_PEN:    prev = dc->sel_pen;    dc->sel_pen = hobj; break;
            case WA_GDI_FONT:   prev = dc->sel_font;   dc->sel_font = hobj; break;
            default: break;
            }
        }
        wa_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "DeleteObject")) {
        uint32_t h = wa_arg(c, 0);
        if (h >= 0x80000010u) {
            WAGdiObj* o = get_gdi_obj(p, h);
            if (o) {
                free(o->host_pixels); o->host_pixels = NULL;
                if (o->bits_va) wa_heap_free(p, o->bits_va);
                o->used = false;
            }
        }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CreateSolidBrush")) {
        uint32_t h = alloc_gdi_obj(p, WA_GDI_BRUSH);
        WAGdiObj* o = get_gdi_obj(p, h);
        if (o) o->color = wa_arg(c, 0);
        wa_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "CreatePen")) {
        uint32_t h = alloc_gdi_obj(p, WA_GDI_PEN);
        WAGdiObj* o = get_gdi_obj(p, h);
        if (o) { o->style = wa_arg(c, 0); o->pen_width = (int32_t)wa_arg(c, 1); o->color = wa_arg(c, 2); }
        wa_ret(c, 3, h);
        return true;
    }
    if (!strcmp(name, "CreateBitmap")) {
        int32_t w = (int32_t)wa_arg(c, 0), h = (int32_t)wa_arg(c, 1);
        if (w <= 0) w = 1;
        if (h <= 0) h = 1;
        uint32_t hb = alloc_gdi_obj(p, WA_GDI_BITMAP);
        WAGdiObj* o = get_gdi_obj(p, hb);
        if (o) {
            o->width = w; o->height = h; o->bpp = 32; o->pitch = w * 4;
            o->host_pixels = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
        }
        wa_ret(c, 5, hb);
        return true;
    }
    if (!strcmp(name, "CreateDIBSection")) {
        uint32_t bmi_va = wa_arg(c, 1), ppv_va = wa_arg(c, 3);
        int32_t w = (int32_t)mem_rd32(c->mem, bmi_va + 4u);
        int32_t h_raw = (int32_t)mem_rd32(c->mem, bmi_va + 8u);
        int32_t h = h_raw < 0 ? -h_raw : h_raw;
        uint16_t bpp = mem_rd16(c->mem, bmi_va + 14u);
        if (w <= 0) w = 1;
        if (h <= 0) h = 1;
        if (bpp == 0) bpp = 32;
        uint32_t stride = (((uint32_t)w * bpp + 31u) / 32u) * 4u;
        uint32_t bits_va = wa_heap_alloc(p, stride * (uint32_t)h, true);
        uint32_t hb = alloc_gdi_obj(p, WA_GDI_BITMAP);
        WAGdiObj* o = get_gdi_obj(p, hb);
        if (o) {
            o->width = w; o->height = h; o->bpp = bpp;
            o->pitch = (h_raw > 0) ? -(int32_t)stride : (int32_t)stride;
            o->bits_va = bits_va;
            if (bpp <= 8) {
                uint32_t hdr_sz = mem_rd32(c->mem, bmi_va);
                uint32_t n = 1u << bpp;
                o->palette_count = n;
                for (uint32_t i = 0; i < n && i < 256u; i++) {
                    uint32_t rgb = mem_rd32(c->mem, bmi_va + hdr_sz + i * 4u);
                    o->palette_rgba[i] = 0xff000000u | (rgb & 0x00ffffffu);
                }
            }
        }
        if (ppv_va) mem_wr32(c->mem, ppv_va, bits_va);
        wa_ret(c, 6, hb);
        return true;
    }
    if (!strcmp(name, "SetDIBColorTable")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t start = wa_arg(c, 1), cnt = wa_arg(c, 2), src = wa_arg(c, 3);
        WAGdiObj* bm = dc ? get_gdi_obj(p, dc->sel_bitmap) : NULL;
        if (bm && bm->kind == WA_GDI_BITMAP && src) {
            for (uint32_t i = 0; i < cnt && start + i < 256u; i++) {
                bm->palette_rgba[start + i] = 0xff000000u | (mem_rd32(c->mem, src + i * 4u) & 0x00ffffffu);
            }
        }
        wa_ret(c, 4, cnt);
        return true;
    }
    if (!strcmp(name, "GetDIBColorTable")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t start = wa_arg(c, 1), cnt = wa_arg(c, 2), dst = wa_arg(c, 3);
        WAGdiObj* bm = dc ? get_gdi_obj(p, dc->sel_bitmap) : NULL;
        if (bm && bm->kind == WA_GDI_BITMAP && dst) {
            for (uint32_t i = 0; i < cnt && start + i < 256u; i++) {
                mem_wr32(c->mem, dst + i * 4u, bm->palette_rgba[start + i] & 0x00ffffffu);
            }
        }
        wa_ret(c, 4, cnt);
        return true;
    }
    if (!strcmp(name, "CreatePalette")) {
        uint32_t lp = wa_arg(c, 0);
        uint32_t hp = alloc_gdi_obj(p, WA_GDI_PALETTE);
        WAGdiObj* o = get_gdi_obj(p, hp);
        if (o && lp) {
            uint16_t cnt = mem_rd16(c->mem, lp + 2u);
            o->palette_count = cnt > 256 ? 256 : cnt;
            for (uint32_t i = 0; i < o->palette_count; i++) {
                uint8_t r = mem_rd8(c->mem, lp + 4u + i * 4u + 0u);
                uint8_t g = mem_rd8(c->mem, lp + 4u + i * 4u + 1u);
                uint8_t b = mem_rd8(c->mem, lp + 4u + i * 4u + 2u);
                o->palette_rgba[i] = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
        }
        wa_ret(c, 1, hp);
        return true;
    }
    if (!strcmp(name, "SelectPalette")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t hp = wa_arg(c, 1), prev = dc ? dc->sel_palette : 0u;
        if (dc) dc->sel_palette = hp;
        wa_ret(c, 3, prev);
        return true;
    }
    if (!strcmp(name, "RealizePalette")) { wa_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "SetSystemPaletteUse")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SetPaletteEntries") || !strcmp(name, "GetPaletteEntries")) {
        wa_ret(c, 4, wa_arg(c, 2)); return true;
    }
    if (!strcmp(name, "GetObjectA")) {
        WAGdiObj* o = get_gdi_obj(p, wa_arg(c, 0));
        uint32_t cb = wa_arg(c, 1), dst = wa_arg(c, 2);
        if (o && o->kind == WA_GDI_BITMAP) {
            uint32_t abs_pitch = (uint32_t)(o->pitch < 0 ? -o->pitch : o->pitch);
            if (dst && cb >= 24u) {
                memset(c->mem + dst, 0, cb);
                mem_wr32(c->mem, dst + 4u, (uint32_t)o->width);
                mem_wr32(c->mem, dst + 8u, (uint32_t)o->height);
                mem_wr32(c->mem, dst + 12u, abs_pitch);
                mem_wr16(c->mem, dst + 16u, 1u);
                mem_wr16(c->mem, dst + 18u, (uint16_t)o->bpp);
                mem_wr32(c->mem, dst + 20u, o->bits_va);
                if (cb >= 64u) {
                    // BITMAPINFOHEADER inside DIBSECTION at offset 24
                    mem_wr32(c->mem, dst + 24u, 40u);
                    mem_wr32(c->mem, dst + 28u, (uint32_t)o->width);
                    mem_wr32(c->mem, dst + 32u, (uint32_t)(o->pitch < 0 ? o->height : -o->height));
                    mem_wr16(c->mem, dst + 36u, 1u);
                    mem_wr16(c->mem, dst + 38u, (uint16_t)o->bpp);
                    mem_wr32(c->mem, dst + 40u, 0u); // BI_RGB
                    mem_wr32(c->mem, dst + 44u, abs_pitch * (uint32_t)o->height);
                    mem_wr32(c->mem, dst + 56u, o->palette_count);
                    mem_wr32(c->mem, dst + 60u, o->palette_count);
                }
            }
            wa_ret(c, 3, cb >= 84u ? 84u : 24u);
            return true;
        }
        wa_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "BitBlt") || !strcmp(name, "StretchBlt")) {
        bool stretch = !strcmp(name, "StretchBlt");
        WADc* dst = get_dc(p, wa_arg(c, 0));
        int32_t dx = (int32_t)wa_arg(c, 1), dy = (int32_t)wa_arg(c, 2);
        int32_t dw = (int32_t)wa_arg(c, 3), dh = (int32_t)wa_arg(c, 4);
        WADc* src = get_dc(p, wa_arg(c, 5));
        int32_t sx = (int32_t)wa_arg(c, 6), sy = (int32_t)wa_arg(c, 7);
        int32_t sw = stretch ? (int32_t)wa_arg(c, 8) : dw;
        int32_t sh = stretch ? (int32_t)wa_arg(c, 9) : dh;
        uint32_t rop = wa_arg(c, stretch ? 10 : 8);
        WAGdiObj* br = dst ? get_gdi_obj(p, dst->sel_brush) : NULL;
        uint32_t pat_c = br ? colorref_to_argb(br->color) : 0xff000000u;
        bool need_src = (rop != 0x00000042u && rop != 0x00ff0062u && rop != 0x00f00021u && rop != 0x00550009u);
        bool need_dst = (rop != 0x00cc0020u && rop != 0x00000042u && rop != 0x00ff0062u && rop != 0x00f00021u && rop != 0x00330008u);
        if (dst && (!need_src || src) && dw > 0 && dh > 0 && (!need_src || (sw > 0 && sh > 0))) {
            // Fast path: 8-bit DIB -> 8-bit DIB SRCCOPY preserves exact palette indices
            WAGdiObj* dbm = (!dst->is_screen) ? get_gdi_obj(p, dst->sel_bitmap) : NULL;
            WAGdiObj* sbm = (src && !src->is_screen) ? get_gdi_obj(p, src->sel_bitmap) : NULL;
            if (!stretch && rop == 0x00cc0020u && dbm && sbm && dbm->bpp == 8 && sbm->bpp == 8 && dbm->bits_va && sbm->bits_va) {
                uint32_t dstride = (uint32_t)(dbm->pitch < 0 ? -dbm->pitch : dbm->pitch);
                uint32_t sstride = (uint32_t)(sbm->pitch < 0 ? -sbm->pitch : sbm->pitch);
                for (int32_t y = 0; y < dh; y++) {
                    int32_t ty = dy + y + dst->vport_oy, fy = sy + y + src->vport_oy;
                    if (ty < 0 || ty >= dbm->height || fy < 0 || fy >= sbm->height) continue;
                    int32_t drow_y = (dbm->pitch < 0) ? (dbm->height - 1 - ty) : ty;
                    int32_t srow_y = (sbm->pitch < 0) ? (sbm->height - 1 - fy) : fy;
                    for (int32_t x = 0; x < dw; x++) {
                        int32_t tx = dx + x + dst->vport_ox, fx = sx + x + src->vport_ox;
                        if (tx < 0 || tx >= dbm->width || fx < 0 || fx >= sbm->width) continue;
                        uint8_t idx = mem_rd8(p->cpu.mem, sbm->bits_va + (uint32_t)srow_y * sstride + (uint32_t)fx);
                        mem_wr8(p->cpu.mem, dbm->bits_va + (uint32_t)drow_y * dstride + (uint32_t)tx, idx);
                    }
                }
            } else {
                for (int32_t y = 0; y < dh; y++) {
                    int32_t py = need_src ? (sy + (y * sh) / dh) : 0;
                    for (int32_t x = 0; x < dw; x++) {
                        int32_t px = need_src ? (sx + (x * sw) / dw) : 0;
                        uint32_t sc = need_src ? read_dc_pixel(p, src, px, py) : 0xff000000u;
                        uint32_t dc_px = need_dst ? read_dc_pixel(p, dst, dx + x, dy + y) : 0xff000000u;
                        write_dc_pixel(p, dst, dx + x, dy + y, apply_rop(rop, dc_px, sc, pat_c));
                    }
                }
            }
        }
        wa_ret(c, stretch ? 11 : 9, 1u);
        return true;
    }
    if (!strcmp(name, "GetDeviceCaps")) {
        uint32_t idx = wa_arg(c, 1);
        uint32_t v = 0;
        if (idx == 8u) v = p->fb_width;
        else if (idx == 10u) v = p->fb_height;
        else if (idx == 12u) v = 32u; // BITSPIXEL
        else if (idx == 14u) v = 1u;  // PLANES
        else if (idx == 88u || idx == 90u) v = 96u; // LOGPIXELSX/Y
        else if (idx == 116u) v = 60u; // VREFRESH
        wa_ret(c, 2, v);
        return true;
    }
    if (!strcmp(name, "SetBkMode")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t prev = dc ? (uint32_t)dc->bk_mode : 2u;
        if (dc) dc->bk_mode = (int32_t)wa_arg(c, 1);
        wa_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "SetBkColor")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t prev = dc ? dc->bk_color : 0u;
        if (dc) dc->bk_color = wa_arg(c, 1);
        wa_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "SetTextColor")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t prev = dc ? dc->text_color : 0u;
        if (dc) dc->text_color = wa_arg(c, 1);
        wa_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "GetTextMetricsA")) {
        uint32_t lp = wa_arg(c, 1);
        if (lp) {
            memset(c->mem + lp, 0, 56);
            mem_wr32(c->mem, lp + 0u, 14u); // tmHeight
            mem_wr32(c->mem, lp + 4u, 11u); // tmAscent
            mem_wr32(c->mem, lp + 8u, 3u);  // tmDescent
            mem_wr32(c->mem, lp + 20u, 7u); // tmAveCharWidth
            mem_wr32(c->mem, lp + 24u, 12u); // tmMaxCharWidth
        }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetClipBox")) {
        uint32_t r = wa_arg(c, 1);
        if (r) { mem_wr32(c->mem, r, 0); mem_wr32(c->mem, r + 4, 0); mem_wr32(c->mem, r + 8, p->fb_width); mem_wr32(c->mem, r + 12, p->fb_height); }
        wa_ret(c, 2, 2u); // SIMPLEREGION
        return true;
    }
    if (!strcmp(name, "SaveDC")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "RestoreDC") || !strcmp(name, "SetStretchBltMode") || !strcmp(name, "SetMapMode")) {
        wa_ret(c, 2, 1u); return true;
    }
    if (!strcmp(name, "MoveToEx")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        if (dc) { dc->cur_x = (int32_t)wa_arg(c, 1); dc->cur_y = (int32_t)wa_arg(c, 2); }
        wa_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "LineTo")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        if (dc) { dc->cur_x = (int32_t)wa_arg(c, 1); dc->cur_y = (int32_t)wa_arg(c, 2); }
        wa_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "GetPixel")) {
        WADc* dc = get_dc(p, wa_arg(c, 0));
        uint32_t argb = dc ? read_dc_pixel(p, dc, (int32_t)wa_arg(c, 1), (int32_t)wa_arg(c, 2)) : 0u;
        uint32_t r = (argb >> 16) & 0xffu, g = (argb >> 8) & 0xffu, b = argb & 0xffu;
        wa_ret(c, 3, (b << 16) | (g << 8) | r);
        return true;
    }
    if (!strcmp(name, "Ellipse") || !strcmp(name, "ExtFloodFill")) { wa_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "TextOutA")) { wa_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "ExtTextOutA")) { wa_ret(c, 8, 1u); return true; }
    if (!strcmp(name, "PtVisible")) { wa_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "RectVisible")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "OffsetViewportOrgEx") || !strcmp(name, "SetViewportOrgEx") ||
        !strcmp(name, "SetViewportExtEx") || !strcmp(name, "SetWindowExtEx")) {
        wa_ret(c, 4, 1u); return true;
    }
    if (!strcmp(name, "ScaleViewportExtEx") || !strcmp(name, "ScaleWindowExtEx")) { wa_ret(c, 6, 1u); return true; }
    if (!strcmp(name, "Escape")) { wa_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "ChoosePixelFormat")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SetPixelFormat")) { wa_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "SwapBuffers")) {
        wa_present_framebuffer(p);
        wa_ret(c, 1, 1u);
        return true;
    }
    return false;
}
