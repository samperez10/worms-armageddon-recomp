#define _GNU_SOURCE
#include "wa_runtime.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern uint32_t wa_gdi_get_window_dc(WAProcess* p, uint32_t hwnd);
extern void wa_gdi_release_dc(WAProcess* p, uint32_t hdc);
extern uint32_t wa_load_bmp_file(WAProcess* p, const char* win_path);
void wa_ui_get_window_origin(WAProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y);

// Synthetic WndProc VAs for built-in Win32 controls (supports MFC SubclassWindow / CallWindowProcA!)
#define WA_PROC_GENERIC   (WA_WNDPROC_BASE + 0u)
#define WA_PROC_DIALOG    (WA_WNDPROC_BASE + 4u)
#define WA_PROC_BUTTON    (WA_WNDPROC_BASE + 8u)
#define WA_PROC_STATIC    (WA_WNDPROC_BASE + 12u)
#define WA_PROC_EDIT      (WA_WNDPROC_BASE + 16u)
#define WA_PROC_LISTBOX   (WA_WNDPROC_BASE + 20u)
#define WA_PROC_SCROLLBAR (WA_WNDPROC_BASE + 24u)

static WAWindow* find_win(WAProcess* p, uint32_t hwnd) {
    if (!hwnd) return NULL;
    int limit = p->max_win_slot;
    if (limit >= WA_MAX_WINDOWS) limit = WA_MAX_WINDOWS - 1;
    for (int i = 0; i <= limit; i++) {
        if (p->windows[i].used && p->windows[i].hwnd == hwnd) return &p->windows[i];
    }
    return NULL;
}

static WAWndClass* find_class(WAProcess* p, const char* name) {
    if (!name) return NULL;
    for (int i = 0; i < WA_MAX_CLASSES; i++) {
        if (p->classes[i].used && !strcasecmp(p->classes[i].name, name)) return &p->classes[i];
    }
    return NULL;
}

static void register_builtin_class(WAProcess* p, const char* name, WACtrlKind kind, uint32_t proc) {
    for (int i = 0; i < WA_MAX_CLASSES; i++) {
        if (!p->classes[i].used) {
            p->classes[i].used = true;
            snprintf(p->classes[i].name, sizeof(p->classes[i].name), "%s", name);
            p->classes[i].ctrl_kind = kind;
            p->classes[i].wndproc = proc;
            return;
        }
    }
}

void wa_ui_init(WAProcess* p) {
    register_builtin_class(p, "#32770", WA_CTRL_DIALOG, WA_PROC_DIALOG);
    register_builtin_class(p, "BUTTON", WA_CTRL_BUTTON, WA_PROC_BUTTON);
    register_builtin_class(p, "STATIC", WA_CTRL_STATIC, WA_PROC_STATIC);
    register_builtin_class(p, "EDIT", WA_CTRL_EDIT, WA_PROC_EDIT);
    register_builtin_class(p, "LISTBOX", WA_CTRL_LISTBOX, WA_PROC_LISTBOX);
    register_builtin_class(p, "SCROLLBAR", WA_CTRL_SCROLLBAR, WA_PROC_SCROLLBAR);
    register_builtin_class(p, "RICHEDIT", WA_CTRL_EDIT, WA_PROC_EDIT);
}

uint32_t wa_call_wndproc(WAProcess* p, uint32_t proc_va, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!proc_va) return 0;
    CpuContext* c = &p->cpu;
    uint32_t saved_esp = c->esp;
    push32(c, lp);
    push32(c, wp);
    push32(c, msg);
    push32(c, hwnd);
    push32(c, 0xdeadf00du);
    recomp_dispatch(c, proc_va);
    c->esp = saved_esp;
    return c->eax;
}

static void destroy_window_recursive(WAProcess* p, uint32_t hwnd);

static const char* maybe_relabel_wifi_text(const char* s) {
    if (!s) return "";
    if (!strcasecmp(s, "TCP/IP") || !strcasecmp(s, "IPX/SPX")) return "Open Wi-Fi / LAN";
    if (!strcasecmp(s, "Local network")) return "Wi-Fi / LAN";
    if (!strcasecmp(s, "Direct TCP/IP")) return "Host / Join Wi-Fi IP";
    if (!strcasecmp(s, "Local area network game") || !strcasecmp(s, "LOCAL NETWORK")) return "Wi-Fi / LAN Game";
    if (strcasestr(s, "IPX/SPX and TCP/IP")) return "Tap to open the Wi-Fi / LAN lobby (TCP/IP).";
    if (strcasestr(s, "local area network")) return "Tap to host or join a Wi-Fi / LAN game.";
    if (strcasestr(s, "for TCP/IP play") || strcasestr(s, "for IPX/SPX play")) return "Unable to initialise Wi-Fi / LAN network!";
    if (strcasestr(s, "TCP Protocol Detected")) return "Wi-Fi / LAN Ready";
    return s;
}

static void mark_window_and_parent_dirty(WAProcess* p, WAWindow* w, bool also_main) {
    if (w) {
        w->needs_paint = true;
        if (w->parent) {
            WAWindow* par = find_win(p, w->parent);
            if (par) par->needs_paint = true;
        }
    }
    if (also_main && p->main_hwnd) {
        WAWindow* mw = find_win(p, p->main_hwnd);
        if (mw) mw->needs_paint = true;
    }
}

static void send_set_window_text(WAProcess* p, WAWindow* w, uint32_t str_va) {
    if (!w) return;
    const char* raw = str_va ? (const char*)(p->cpu.mem + str_va) : "";
    // Android does not support IPX/SPX; always keep WA's LAN protocol global locked to TCP/IP (1).
    if (!strcasecmp(raw, "IPX/SPX")) {
        mem_wr32(p->cpu.mem, 0x007c0d58u, 1u);
    }
    const char* mapped = maybe_relabel_wifi_text(raw);
    snprintf(w->text, sizeof(w->text), "%s", mapped);
    if (mapped != raw) {
        size_t len = strlen(mapped) + 1u;
        uint32_t tmp_va = wa_heap_alloc(p, (uint32_t)len, false);
        if (tmp_va) {
            memcpy(p->cpu.mem + tmp_va, mapped, len);
            wa_call_wndproc(p, w->wndproc, w->hwnd, 0x000cu, 0u, tmp_va);
            wa_heap_free(p, tmp_va);
        }
    } else if (str_va) {
        wa_call_wndproc(p, w->wndproc, w->hwnd, 0x000cu, 0u, str_va);
    }
    mark_window_and_parent_dirty(p, w, false);
}

static uint32_t def_window_proc(WAProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    WAWindow* w = find_win(p, hwnd);
    switch (msg) {
    case 0x0001u: return 0u; // WM_CREATE
    case 0x0081u: return 1u; // WM_NCCREATE
    case 0x0010u: // WM_CLOSE
        destroy_window_recursive(p, hwnd);
        return 0u;
    case 0x0014u: return 1u; // WM_ERASEBKGND
    case 0x000cu: // WM_SETTEXT
        if (w && lp) {
            const char* raw = (const char*)(p->cpu.mem + lp);
            if (!strcasecmp(raw, "IPX/SPX")) {
                mem_wr32(p->cpu.mem, 0x007c0d58u, 1u);
            }
            const char* mapped = maybe_relabel_wifi_text(raw);
            snprintf(w->text, sizeof(w->text), "%s", mapped);
            w->needs_paint = true;
        }
        return 1u;
    case 0x000du: // WM_GETTEXT
        if (w && lp && wp > 0) {
            snprintf((char*)(p->cpu.mem + lp), wp, "%s", w->text);
            return (uint32_t)strlen((const char*)(p->cpu.mem + lp));
        }
        return 0u;
    case 0x000eu: // WM_GETTEXTLENGTH
        return w ? (uint32_t)strlen(w->text) : 0u;
    case 0x0030u: // WM_SETFONT
        if (w) w->hfont = wp;
        return 0u;
    case 0x0031u: // WM_GETFONT
        return w ? w->hfont : 0u;
    default:
        return 0u;
    }
}

static void notify_parent_cmd(WAProcess* p, WAWindow* w, uint16_t code) {
    if (!w || !w->parent) return;
    WAWindow* par = find_win(p, w->parent);
    if (!par) return;
    uint32_t wp = ((uint32_t)code << 16) | (w->ctrl_id & 0xffffu);
    wa_call_wndproc(p, par->wndproc, par->hwnd, 0x0111u, wp, w->hwnd); // WM_COMMAND
}

static void update_focus_and_ime(WAProcess* p, uint32_t new_focus, bool user_initiated) {
    if (p->focus_hwnd == new_focus) {
        WAWindow* nw = find_win(p, new_focus);
        if (user_initiated && nw && nw->ctrl_kind == WA_CTRL_EDIT &&
            nw->visible && nw->enabled && !(nw->style & 0x0800u) && !p->ime_visible) {
            p->ime_visible = true;
            if (p->on_ime_request) p->on_ime_request(p, true, nw->text);
        }
        return;
    }
    uint32_t old = p->focus_hwnd;
    p->focus_hwnd = new_focus;
    if (old) {
        WAWindow* ow = find_win(p, old);
        if (ow) wa_call_wndproc(p, ow->wndproc, old, 0x0008u, new_focus, 0); // WM_KILLFOCUS
    }
    WAWindow* nw = find_win(p, new_focus);
    if (nw) wa_call_wndproc(p, nw->wndproc, new_focus, 0x0007u, old, 0); // WM_SETFOCUS
    bool can_ime = (nw && nw->ctrl_kind == WA_CTRL_EDIT && nw->visible && nw->enabled && !(nw->style & 0x0800u));
    // Never auto-open the soft keyboard from programmatic SetFocus() (e.g. MFC
    // WM_INITDIALOG focusing the first EDIT box when opening the Wi-Fi/LAN lobby).
    // Only open IME on an explicit user tap, while still dismissing IME if focus
    // leaves an editable EDIT control.
    bool want_ime = can_ime ? (user_initiated || p->ime_visible) : false;
    if (want_ime != p->ime_visible) {
        p->ime_visible = want_ime;
        if (p->on_ime_request) p->on_ime_request(p, want_ime, want_ime ? nw->text : NULL);
    } else if (want_ime && user_initiated && p->on_ime_request) {
        p->on_ime_request(p, true, nw->text);
    }
}

bool wa_ui_dispatch_builtin_wndproc(WAProcess* p, uint32_t va) {
    CpuContext* c = &p->cpu;
    uint32_t hwnd = wa_arg(c, 0), msg = wa_arg(c, 1), wp = wa_arg(c, 2), lp = wa_arg(c, 3);
    WAWindow* w = find_win(p, hwnd);
    uint32_t res = 0;

    if (va == WA_PROC_BUTTON) {
        if (msg == 0x00f0u) res = w ? w->btn_check_state : 0u; // BM_GETCHECK
        else if (msg == 0x00f1u) { if (w) { w->btn_check_state = wp; w->needs_paint = true; } res = 0u; } // BM_SETCHECK
        else if (msg == 0x00f2u) res = w ? ((w->btn_check_state & 3u) | (w->btn_pressed ? 4u : 0u)) : 0u; // BM_GETSTATE
        else if (msg == 0x00f3u) { if (w) { w->btn_pressed = (wp != 0); w->needs_paint = true; } res = 0u; } // BM_SETSTATE
        else if (msg == 0x00f4u) { if (w) w->style = (w->style & ~0xffffu) | (wp & 0xffffu); res = 0u; } // BM_SETSTYLE
        else if (msg == 0x00f5u) { if (w && w->enabled) notify_parent_cmd(p, w, 0u); res = 0u; } // BM_CLICK
        else if (msg == 0x00f7u) { if (w) w->hbitmap = lp; res = 0u; } // BM_SETIMAGE
        else if (msg == 0x0201u || msg == 0x0203u) { // WM_LBUTTONDOWN / WM_LBUTTONDBLCLK
            if (w && w->enabled) {
                w->btn_pressed = true;
                p->capture_hwnd = hwnd;
                update_focus_and_ime(p, hwnd, false);
                w->needs_paint = true;
            }
            res = 0u;
        } else if (msg == 0x0202u) { // WM_LBUTTONUP
            bool was_pressed = (w && w->btn_pressed);
            if (w) w->btn_pressed = false;
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            // Authentic Win32 BUTTON behavior: ONLY fire BN_CLICKED if BUTTON itself
            // received WM_LBUTTONDOWN. Subclassed CButtonBase handles WM_LBUTTONDOWN
            // without calling Default() and posts WM_COMMAND(BN_CLICKED) itself in
            // sub_41cf90; firing here too caused double-clicks & stray bounce-backs!
            if (w && w->enabled && was_pressed) {
                int16_t cx = (int16_t)(lp & 0xffffu), cy = (int16_t)((lp >> 16) & 0xffffu);
                if (cx >= 0 && cy >= 0 && cx < w->w && cy < w->h) {
                    uint32_t bs = w->style & 0x0fu;
                    if (bs == 3u) w->btn_check_state = w->btn_check_state ? 0u : 1u; // BS_AUTOCHECKBOX
                    else if (bs == 9u) w->btn_check_state = 1u; // BS_AUTORADIOBUTTON
                    notify_parent_cmd(p, w, 0u); // BN_CLICKED
                }
                w->needs_paint = true;
            }
            res = 0u;
        } else if (msg == 0x001fu || msg == 0x0215u) { // WM_CANCELMODE / WM_CAPTURECHANGED
            if (w) w->btn_pressed = false;
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WA_PROC_STATIC) {
        if (msg == 0x0172u) { uint32_t prev = w ? w->hbitmap : 0u; if (w) w->hbitmap = lp; res = prev; } // STM_SETIMAGE
        else if (msg == 0x0173u) res = w ? w->hbitmap : 0u; // STM_GETIMAGE
        else if (msg == 0x0201u && w && (w->style & 0x0100u)) { // SS_NOTIFY
            notify_parent_cmd(p, w, 0u); // STN_CLICKED
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WA_PROC_EDIT) {
        if (msg == 0x0201u && w && w->enabled) {
            update_focus_and_ime(p, hwnd, true);
            w->edit_sel_start = w->edit_sel_end = (uint32_t)strlen(w->text);
            res = 0u;
        } else if (msg == 0x00b0u && w) { // EM_GETSEL
            if (wp) mem_wr32(c->mem, wp, w->edit_sel_start);
            if (lp) mem_wr32(c->mem, lp, w->edit_sel_end);
            res = ((w->edit_sel_end & 0xffffu) << 16) | (w->edit_sel_start & 0xffffu);
        } else if (msg == 0x00b1u && w) { // EM_SETSEL
            uint32_t len = (uint32_t)strlen(w->text);
            int32_t s = (int32_t)wp, e = (int32_t)lp;
            if (s < 0) s = (int32_t)len;
            if (e < 0 || (uint32_t)e > len) e = (int32_t)len;
            if (s > e) s = e;
            w->edit_sel_start = (uint32_t)s; w->edit_sel_end = (uint32_t)e;
            res = 0u;
        } else if (msg == 0x00c5u && w) { // EM_LIMITTEXT
            w->edit_limit = wp; res = 0u;
        } else if (msg == 0x00c2u && w && lp) { // EM_REPLACESEL
            const char* ins = (const char*)(c->mem + lp);
            size_t len = strlen(w->text), ins_len = strlen(ins);
            uint32_t s = w->edit_sel_start <= len ? w->edit_sel_start : (uint32_t)len;
            uint32_t e = w->edit_sel_end <= len ? w->edit_sel_end : (uint32_t)len;
            if (s > e) { uint32_t t = s; s = e; e = t; }
            char tmp[512];
            size_t max_len = (w->edit_limit && w->edit_limit < sizeof(tmp) - 1) ? w->edit_limit : (sizeof(tmp) - 1);
            size_t n = 0;
            for (size_t i = 0; i < s && n < max_len; i++) tmp[n++] = w->text[i];
            for (size_t i = 0; i < ins_len && n < max_len; i++) tmp[n++] = ins[i];
            uint32_t new_pos = (uint32_t)n;
            for (size_t i = e; i < len && n < max_len; i++) tmp[n++] = w->text[i];
            tmp[n] = '\0';
            strcpy(w->text, tmp);
            w->edit_sel_start = w->edit_sel_end = new_pos;
            w->needs_paint = true;
            notify_parent_cmd(p, w, 0x0400u); // EN_UPDATE
            notify_parent_cmd(p, w, 0x0300u); // EN_CHANGE
            res = 0u;
        } else if (msg == 0x0100u && w && !(w->style & 0x0800u)) { // WM_KEYDOWN (VK_DELETE)
            if (wp == 0x2eu) {
                size_t len = strlen(w->text);
                if (len > 0) { w->text[len - 1] = '\0'; w->edit_sel_start = w->edit_sel_end = (uint32_t)(len - 1); }
                w->needs_paint = true;
                notify_parent_cmd(p, w, 0x0400u);
                notify_parent_cmd(p, w, 0x0300u);
            }
            res = 0u;
        } else if (msg == 0x0102u && w && !(w->style & 0x0800u)) { // WM_CHAR
            uint32_t ch = wp;
            size_t len = strlen(w->text);
            size_t max_len = (w->edit_limit && w->edit_limit < sizeof(w->text) - 1) ? w->edit_limit : (sizeof(w->text) - 1);
            if (ch == 8u) { // Backspace
                if (len > 0) { w->text[len - 1] = '\0'; w->edit_sel_start = w->edit_sel_end = (uint32_t)(len - 1); }
                w->needs_paint = true;
                notify_parent_cmd(p, w, 0x0400u);
                notify_parent_cmd(p, w, 0x0300u);
            } else if (ch >= 32u && ch < 127u && len < max_len) {
                w->text[len] = (char)ch; w->text[len + 1] = '\0';
                w->edit_sel_start = w->edit_sel_end = (uint32_t)(len + 1);
                w->needs_paint = true;
                notify_parent_cmd(p, w, 0x0400u);
                notify_parent_cmd(p, w, 0x0300u);
            }
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WA_PROC_LISTBOX) {
        if (w && (msg == 0x0180u || msg == 0x0181u)) { // LB_ADDSTRING / LB_INSERTSTRING
            if (w->lb_count == w->lb_cap) {
                w->lb_cap = w->lb_cap ? w->lb_cap * 2 : 32;
                w->lb_items = (WAListItem*)realloc(w->lb_items, w->lb_cap * sizeof(WAListItem));
            }
            uint32_t idx = (msg == 0x0181u && (int32_t)wp >= 0 && wp < w->lb_count) ? wp : w->lb_count;
            if (idx < w->lb_count) {
                memmove(&w->lb_items[idx + 1], &w->lb_items[idx], (w->lb_count - idx) * sizeof(WAListItem));
            }
            w->lb_count++;
            memset(&w->lb_items[idx], 0, sizeof(WAListItem));
            bool owner_no_str = ((w->style & 0x0030u) != 0) && !(w->style & 0x0040u); // LBS_OWNERDRAW without LBS_HASSTRINGS
            if (lp && !owner_no_str) snprintf(w->lb_items[idx].text, sizeof(w->lb_items[idx].text), "%s", (const char*)(c->mem + lp));
            else w->lb_items[idx].item_data = lp;
            w->needs_paint = true;
            res = idx;
        } else if (w && msg == 0x0182u) { // LB_DELETESTRING
            if (wp < w->lb_count) {
                memmove(&w->lb_items[wp], &w->lb_items[wp + 1], (w->lb_count - wp - 1) * sizeof(WAListItem));
                w->lb_count--;
                if (w->lb_cursel >= (int32_t)w->lb_count) w->lb_cursel = (int32_t)w->lb_count - 1;
                res = w->lb_count;
            } else res = 0xffffffffu;
        } else if (w && msg == 0x0184u) { w->lb_count = 0; w->lb_cursel = -1; w->lb_topindex = 0; res = 0u; } // LB_RESETCONTENT
        else if (w && msg == 0x0185u) { // LB_SETSEL
            if ((int32_t)lp == -1) { for (uint32_t i = 0; i < w->lb_count; i++) w->lb_items[i].selected = (wp != 0); }
            else if (lp < w->lb_count) w->lb_items[lp].selected = (wp != 0);
            res = 0u;
        } else if (w && msg == 0x0186u) { w->lb_cursel = (int32_t)wp; res = 0u; } // LB_SETCURSEL
        else if (w && msg == 0x0187u) { res = (wp < w->lb_count) ? (uint32_t)w->lb_items[wp].selected : 0xffffffffu; } // LB_GETSEL
        else if (w && msg == 0x0188u) res = (uint32_t)w->lb_cursel; // LB_GETCURSEL
        else if (w && msg == 0x0189u) { // LB_GETTEXT
            if (wp < w->lb_count && lp) { strcpy((char*)(c->mem + lp), w->lb_items[wp].text); res = (uint32_t)strlen(w->lb_items[wp].text); }
            else res = 0xffffffffu;
        } else if (w && msg == 0x018au) res = (wp < w->lb_count) ? (uint32_t)strlen(w->lb_items[wp].text) : 0xffffffffu; // LB_GETTEXTLEN
        else if (w && msg == 0x018bu) res = w->lb_count; // LB_GETCOUNT
        else if (w && msg == 0x018eu) res = (uint32_t)w->lb_topindex; // LB_GETTOPINDEX
        else if (w && msg == 0x0190u) { // LB_GETSELCOUNT
            uint32_t cnt = 0;
            for (uint32_t i = 0; i < w->lb_count; i++) if (w->lb_items[i].selected) cnt++;
            res = cnt;
        } else if (w && msg == 0x0191u) { // LB_GETSELITEMS
            uint32_t max_n = wp, written = 0;
            if (lp) {
                for (uint32_t i = 0; i < w->lb_count && written < max_n; i++) {
                    if (w->lb_items[i].selected) {
                        mem_wr32(c->mem, lp + written * 4u, i);
                        written++;
                    }
                }
            }
            res = written;
        } else if (w && msg == 0x0197u) { w->lb_topindex = (int32_t)wp; w->needs_paint = true; res = 0u; } // LB_SETTOPINDEX
        else if (w && msg == 0x0198u) { // LB_GETITEMRECT
            if (wp < w->lb_count && lp) {
                int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
                int32_t y0 = ((int32_t)wp - w->lb_topindex) * ih;
                mem_wr32(c->mem, lp + 0u, 0u);
                mem_wr32(c->mem, lp + 4u, (uint32_t)y0);
                mem_wr32(c->mem, lp + 8u, (uint32_t)w->w);
                mem_wr32(c->mem, lp + 12u, (uint32_t)(y0 + ih));
                res = 1u;
            } else res = 0xffffffffu;
        } else if (w && msg == 0x0199u) res = (wp < w->lb_count) ? w->lb_items[wp].item_data : 0xffffffffu; // LB_GETITEMDATA
        else if (w && msg == 0x019au) { if (wp < w->lb_count) w->lb_items[wp].item_data = lp; res = 0u; } // LB_SETITEMDATA
        else if (w && msg == 0x01a0u) { w->lb_item_height = (int32_t)(lp & 0xffffu); res = 0u; } // LB_SETITEMHEIGHT
        else if (w && msg == 0x01a1u) res = (uint32_t)(w->lb_item_height > 0 ? w->lb_item_height : 16); // LB_GETITEMHEIGHT
        else if (w && (msg == 0x018fu || msg == 0x01a2u) && lp) { // LB_FINDSTRING / LB_FINDSTRINGEXACT
            const char* needle = (const char*)(c->mem + lp);
            size_t nlen = strlen(needle);
            bool exact = (msg == 0x01a2u);
            res = 0xffffffffu;
            int32_t start = (int32_t)wp + 1;
            if (start < 0 || (uint32_t)start >= w->lb_count) start = 0;
            for (uint32_t i = 0; i < w->lb_count; i++) {
                uint32_t idx = ((uint32_t)start + i) % w->lb_count;
                if (exact ? (!strcasecmp(w->lb_items[idx].text, needle)) : (!strncasecmp(w->lb_items[idx].text, needle, nlen))) {
                    res = idx; break;
                }
            }
        } else if (w && (msg == 0x0201u || msg == 0x0203u)) { // WM_LBUTTONDOWN / WM_LBUTTONDBLCLK
            int16_t cy = (int16_t)((lp >> 16) & 0xffffu);
            int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
            int32_t idx = w->lb_topindex + (cy / ih);
            if (idx >= 0 && (uint32_t)idx < w->lb_count) {
                w->lb_cursel = idx;
                w->needs_paint = true;
                notify_parent_cmd(p, w, (msg == 0x0203u) ? 2u : 1u); // LBN_DBLCLK=2, LBN_SELCHANGE=1
            }
            if (msg == 0x0201u) {
                p->capture_hwnd = hwnd;
                w->extra[14] = (uint32_t)(int32_t)cy;
                w->extra[15] = (uint32_t)w->lb_topindex;
            }
            update_focus_and_ime(p, hwnd, false);
            res = 0u;
        } else if (w && msg == 0x0200u && p->capture_hwnd == hwnd && (wp & 1u)) { // WM_MOUSEMOVE touch-drag scroll
            int16_t cy = (int16_t)((lp >> 16) & 0xffffu);
            int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
            int32_t dy = (int32_t)cy - (int32_t)w->extra[14];
            int32_t vis_rows = w->h > ih ? (w->h / ih) : 1;
            int32_t max_top = (int32_t)w->lb_count > vis_rows ? (int32_t)w->lb_count - vis_rows : 0;
            int32_t nt = (int32_t)w->extra[15] - (dy / ih);
            if (nt < 0) nt = 0;
            if (nt > max_top) nt = max_top;
            if (nt != w->lb_topindex) { w->lb_topindex = nt; w->needs_paint = true; }
            res = 0u;
        } else if (w && msg == 0x0202u) {
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            res = 0u;
        } else if (w && msg == 0x020au) { // WM_MOUSEWHEEL
            int16_t delta = (int16_t)((wp >> 16) & 0xffffu);
            int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
            int32_t vis_rows = w->h > ih ? (w->h / ih) : 1;
            int32_t max_top = (int32_t)w->lb_count > vis_rows ? (int32_t)w->lb_count - vis_rows : 0;
            int32_t nt = w->lb_topindex + (delta > 0 ? -3 : 3);
            if (nt < 0) nt = 0;
            if (nt > max_top) nt = max_top;
            w->lb_topindex = nt;
            w->needs_paint = true;
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WA_PROC_SCROLLBAR) {
        if (w && msg == 0x00e0u) { // SBM_SETPOS
            int32_t old = w->sb_pos;
            int32_t nv = (int32_t)wp;
            if (nv < w->sb_min) nv = w->sb_min;
            if (w->sb_max > w->sb_min && nv > w->sb_max) nv = w->sb_max;
            w->sb_pos = nv;
            if (lp) w->needs_paint = true;
            res = (uint32_t)old;
        } else if (w && msg == 0x00e1u) { // SBM_GETPOS
            res = (uint32_t)w->sb_pos;
        } else if (w && (msg == 0x00e2u || msg == 0x00e6u)) { // SBM_SETRANGE / SBM_SETRANGEREDRAW
            int32_t old = w->sb_pos;
            w->sb_min = (int32_t)wp;
            w->sb_max = (int32_t)lp;
            if (w->sb_pos < w->sb_min) w->sb_pos = w->sb_min;
            if (w->sb_pos > w->sb_max) w->sb_pos = w->sb_max;
            if (msg == 0x00e6u) w->needs_paint = true;
            res = (uint32_t)old;
        } else if (w && msg == 0x00e3u) { // SBM_GETRANGE
            if (wp) mem_wr32(c->mem, wp, (uint32_t)w->sb_min);
            if (lp) mem_wr32(c->mem, lp, (uint32_t)w->sb_max);
            res = 0u;
        } else if (w && msg == 0x00e9u) { // SBM_SETSCROLLINFO
            if (lp) {
                uint32_t mask = mem_rd32(c->mem, lp + 4u);
                if (mask & 1u) { w->sb_min = (int32_t)mem_rd32(c->mem, lp + 8u); w->sb_max = (int32_t)mem_rd32(c->mem, lp + 12u); }
                if (mask & 2u) w->sb_page = (int32_t)mem_rd32(c->mem, lp + 16u);
                if (mask & 4u) w->sb_pos = (int32_t)mem_rd32(c->mem, lp + 20u);
                if (wp) w->needs_paint = true;
            }
            res = (uint32_t)w->sb_pos;
        } else if (w && msg == 0x00eau) { // SBM_GETSCROLLINFO
            if (lp) {
                mem_wr32(c->mem, lp + 8u, (uint32_t)w->sb_min);
                mem_wr32(c->mem, lp + 12u, (uint32_t)w->sb_max);
                mem_wr32(c->mem, lp + 16u, (uint32_t)w->sb_page);
                mem_wr32(c->mem, lp + 20u, (uint32_t)w->sb_pos);
                mem_wr32(c->mem, lp + 24u, (uint32_t)w->sb_pos);
            }
            res = 1u;
        } else if (w && (msg == 0x0201u || (msg == 0x0200u && p->capture_hwnd == hwnd && (wp & 1u)))) {
            if (msg == 0x0201u) p->capture_hwnd = hwnd;
            bool vert = (w->style & 1u) != 0 || (w->h > w->w);
            int32_t coord = vert ? (int16_t)((lp >> 16) & 0xffffu) : (int16_t)(lp & 0xffffu);
            int32_t span = vert ? (w->h > 1 ? w->h : 1) : (w->w > 1 ? w->w : 1);
            if (coord < 0) coord = 0;
            if (coord > span) coord = span;
            int32_t range = w->sb_max - w->sb_min;
            int32_t npos = w->sb_min + (range > 0 ? (int32_t)((int64_t)coord * range / span) : 0);
            w->sb_pos = npos;
            w->needs_paint = true;
            if (w->parent) {
                WAWindow* par = find_win(p, w->parent);
                if (par) {
                    uint32_t smsg = vert ? 0x0115u : 0x0114u; // WM_VSCROLL / WM_HSCROLL
                    uint32_t swp = ((uint32_t)(npos & 0xffff) << 16) | 5u; // SB_THUMBTRACK
                    wa_call_wndproc(p, par->wndproc, par->hwnd, smsg, swp, w->hwnd);
                }
            }
            res = 0u;
        } else if (w && msg == 0x0202u) {
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            if (w->parent) {
                WAWindow* par = find_win(p, w->parent);
                if (par) {
                    bool vert = (w->style & 1u) != 0 || (w->h > w->w);
                    uint32_t smsg = vert ? 0x0115u : 0x0114u;
                    uint32_t swp = ((uint32_t)(w->sb_pos & 0xffff) << 16) | 4u; // SB_THUMBPOSITION
                    wa_call_wndproc(p, par->wndproc, par->hwnd, smsg, swp, w->hwnd);
                }
            }
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WA_PROC_DIALOG) {
        if (w && w->dlgproc) res = wa_call_wndproc(p, w->dlgproc, hwnd, msg, wp, lp);
        if (!res) res = def_window_proc(p, hwnd, msg, wp, lp);
    } else {
        res = def_window_proc(p, hwnd, msg, wp, lp);
    }
    wa_ret(c, 4, res);
    return true;
}

void wa_dump_window_tree(WAProcess* p) {
    printf("[WA WindowTree]\n");
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        WAWindow* w = &p->windows[i];
        if (!w->used) continue;
        printf("  hwnd=%08x parent=%08x cls='%s' id=%u vis=%d en=%d style=%08x proc=%08x rect=(%d,%d %dx%d) txt='%s'\n",
               w->hwnd, w->parent, w->class_name, w->ctrl_id, (int)w->visible, (int)w->enabled,
               w->style, w->wndproc, w->x, w->y, w->w, w->h, w->text);
    }
    fflush(stdout);
}

static bool is_window_enabled_tree(WAProcess* p, uint32_t hwnd) {
    uint32_t cur = hwnd;
    for (int depth = 0; depth < 16 && cur; depth++) {
        WAWindow* w = find_win(p, cur);
        if (!w) return false;
        if (!w->enabled || (w->style & 0x08000000u) != 0u) return false;
        cur = w->parent;
    }
    return true;
}

static void release_capture_if_window_or_child(WAProcess* p, uint32_t hwnd) {
    if (!p->capture_hwnd || !hwnd) return;
    uint32_t cur = p->capture_hwnd;
    for (int depth = 0; depth < 16 && cur; depth++) {
        if (cur == hwnd) { p->capture_hwnd = 0; return; }
        WAWindow* w = find_win(p, cur);
        if (!w) break;
        cur = w->parent;
    }
}

static uint32_t hit_test_window_at(WAProcess* p, int32_t x, int32_t y, bool use_capture) {
    if (use_capture && p->capture_hwnd && find_win(p, p->capture_hwnd)) return p->capture_hwnd;
    uint32_t best = p->main_hwnd;
    int best_depth = -1;
    int limit = p->max_win_slot;
    if (limit >= WA_MAX_WINDOWS) limit = WA_MAX_WINDOWS - 1;
    for (int i = limit; i >= 0; i--) {
        WAWindow* w = &p->windows[i];
        if (!w->used || !w->visible) continue;
        // Check ancestor visibility and depth
        int depth = 0;
        bool vis = true;
        uint32_t cur = w->parent;
        while (cur && depth < 16) {
            WAWindow* par = find_win(p, cur);
            if (!par || !par->visible) { vis = false; break; }
            depth++;
            cur = par->parent;
        }
        if (!vis) continue;
        // Authentic Win32: BS_GROUPBOX (BUTTON style & 0x0F == 7) returns HTTRANSPARENT!
        if (w->ctrl_kind == WA_CTRL_BUTTON && (w->style & 0x0fu) == 7u) continue;
        // Authentic Win32: unsubclassed STATIC without SS_NOTIFY (0x0100) returns HTTRANSPARENT!
        if (w->ctrl_kind == WA_CTRL_STATIC && w->wndproc == WA_PROC_STATIC && !(w->style & 0x0100u)) continue;
        int32_t ox = 0, oy = 0;
        wa_ui_get_window_origin(p, w->hwnd, &ox, &oy);
        if (x >= ox && x < ox + w->w && y >= oy && y < oy + w->h) {
            if (depth > best_depth) { best_depth = depth; best = w->hwnd; }
        }
    }
    return best;
}

static uint32_t hit_test_window(WAProcess* p, int32_t x, int32_t y) {
    return hit_test_window_at(p, x, y, true);
}

static void purge_stale_mouse_msgs(WAProcess* p) {
    if (!p) return;
    p->capture_hwnd = 0;
    p->mouse_buttons = 0;
    p->key_state[0x01] = 0;
    p->key_state[0x02] = 0;
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        if (p->windows[i].used) p->windows[i].btn_pressed = false;
    }
    if (p->msg_count == 0) return;
    WAMsg kept[WA_MAX_MSGS];
    uint32_t k = 0;
    for (uint32_t i = 0; i < p->msg_count; i++) {
        WAMsg m = p->msgs[(p->msg_head + i) % WA_MAX_MSGS];
        bool is_mouse = (m.msg >= 0x0200u && m.msg <= 0x020au);
        if (!is_mouse) kept[k++] = m;
    }
    for (uint32_t i = 0; i < k; i++) p->msgs[i] = kept[i];
    p->msg_head = 0;
    p->msg_tail = k % WA_MAX_MSGS;
    p->msg_count = k;
}

static inline bool wa_guest_ptr_ok(uint32_t va, uint32_t size) {
    return va >= 0x00400000u && (va + size) > va && (va + size) <= WA_ARENA_SIZE;
}

static uint32_t wa_get_in_match_session(WAProcess* p, uint32_t* out_input_mgr, uint32_t* out_game_env) {
    if (out_input_mgr) *out_input_mgr = 0;
    if (out_game_env) *out_game_env = 0;
    if (!p || !p->cpu.mem || !p->in_game_opengl) return 0;
    // Frontend menus have an active visible #32770 dialog; live matches never do
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].is_dialog && p->windows[i].visible) {
            return 0;
        }
    }
    uint8_t* mem = p->cpu.mem;
    uint32_t input_mgr = mem_rd32(mem, 0x007a0884u);
    if (!wa_guest_ptr_ok(input_mgr, 0xb0u)) return 0;
    uint32_t session = mem_rd32(mem, input_mgr + 0xa0u);
    if (!wa_guest_ptr_ok(session, 0x4a0u)) return 0;
    uint32_t game_env = mem_rd32(mem, session + 0x488u);
    if (!wa_guest_ptr_ok(game_env, 0x7800u)) return 0;
    if (out_input_mgr) *out_input_mgr = input_mgr;
    if (out_game_env) *out_game_env = game_env;
    return session;
}

bool wa_ui_get_weapon_panel_info(WAProcess* p, WAWeaponPanelInfo* out) {
    if (out) memset(out, 0, sizeof(*out));
    uint32_t game_env = 0;
    uint32_t session = wa_get_in_match_session(p, NULL, &game_env);
    if (!session || !game_env) return false;
    uint8_t* mem = p->cpu.mem;
    uint32_t wp = mem_rd32(mem, game_env + 0x548u);
    if (!wa_guest_ptr_ok(wp, 0x200u)) return false;

    int32_t open_flag = (int32_t)mem_rd32(mem, wp + 0x1dcu);
    int32_t slide_t = (int32_t)mem_rd32(mem, wp + 0x1d4u);
    int32_t wp_w = (int32_t)mem_rd32(mem, wp + 0x4cu);
    int32_t wp_h = (int32_t)mem_rd32(mem, wp + 0x50u);
    int32_t fw = (int32_t)mem_rd32(mem, game_env + 0x77acu);
    int32_t fh = (int32_t)mem_rd32(mem, game_env + 0x77b4u);
    if (fw < 320 || fw > 4096) fw = (int32_t)(p->fb_width ? p->fb_width : 640u);
    if (fh < 240 || fh > 4096) fh = (int32_t)(p->fb_height ? p->fb_height : 480u);

    if (slide_t < 0) slide_t = 0;
    if (slide_t > 0x10000) slide_t = 0x10000;
    bool valid_dims = (wp_w >= 64 && wp_w <= fw && wp_h >= 64 && wp_h <= fh);
    bool is_open = (open_flag != 0) && valid_dims;
    if (out) {
        int32_t slide_x = (int32_t)(((int64_t)(wp_w + 30) * (0x10000 - slide_t)) >> 16);
        out->open = is_open;
        out->slide_t = slide_t;
        out->panel_x = fw - wp_w - 12 + slide_x;
        out->panel_y = fh - wp_h - 24;
        out->panel_w = wp_w;
        out->panel_h = wp_h;
    }
    return is_open;
}

bool wa_ui_is_esc_menu_open(WAProcess* p) {
    uint32_t session = wa_get_in_match_session(p, NULL, NULL);
    if (!session) return false;
    uint32_t esc_state = mem_rd32(p->cpu.mem, session + 0x434u);
    return esc_state == 1u || esc_state == 2u;
}

bool wa_ui_get_esc_menu_union_rect(WAProcess* p,
                                   int32_t* out_x, int32_t* out_y, int32_t* out_w, int32_t* out_h,
                                   int32_t* out_ux, int32_t* out_uy, int32_t* out_uw, int32_t* out_uh,
                                   uint32_t* out_state) {
    uint32_t game_env = 0;
    uint32_t session = wa_get_in_match_session(p, NULL, &game_env);
    if (!session || !game_env) return false;
    uint8_t* mem = p->cpu.mem;
    uint32_t esc_state = mem_rd32(mem, session + 0x434u);
    if (esc_state != 1u && esc_state != 2u) return false;

    int32_t fw = (int32_t)mem_rd32(mem, game_env + 0x77acu);
    int32_t fh = (int32_t)mem_rd32(mem, game_env + 0x77b4u);
    if (fw < 320 || fw > 4096) fw = (int32_t)(p->fb_width ? p->fb_width : 640u);
    if (fh < 240 || fh > 4096) fh = (int32_t)(p->fb_height ? p->fb_height : 480u);

    int32_t w30 = (int32_t)mem_rd32(mem, session + 0x440u);
    int32_t h30 = (int32_t)mem_rd32(mem, session + 0x444u);
    int32_t w38 = (int32_t)mem_rd32(mem, session + 0x448u);
    int32_t h38 = (int32_t)mem_rd32(mem, session + 0x44cu);
    int32_t slide1 = (int32_t)mem_rd32(mem, session + 0x424u);
    int32_t slide2 = (int32_t)mem_rd32(mem, session + 0x42cu);
    if (slide1 < 0) slide1 = 0;
    if (slide1 > 0x10000) slide1 = 0x10000;
    if (slide2 < 0) slide2 = 0;
    if (slide2 > 0x10000) slide2 = 0x10000;

    // Exact screen-space coordinates matching sub_535000 / sub_535046:
    // dlg 0x30 slides in from the LEFT edge at x = 8px, y_center = -64px;
    // dlg 0x38 ("Are You Sure?") centers horizontally under dlg 0x30.
    int32_t slide_dx = (int32_t)(((int64_t)(w30 + 8) * (0x10000 - slide1)) >> 16);
    int32_t ox1 = 8 - slide_dx;
    int32_t oy1 = (fh - h30) / 2 - 64;
    if (esc_state == 1u) {
        if (w30 <= 0 || h30 <= 0) return false;
        if (out_x) *out_x = ox1;
        if (out_y) *out_y = oy1;
        if (out_w) *out_w = w30;
        if (out_h) *out_h = h30;
        if (out_ux) *out_ux = ox1;
        if (out_uy) *out_uy = oy1;
        if (out_uw) *out_uw = w30;
        if (out_uh) *out_uh = h30;
    } else {
        if (w38 <= 0 || h38 <= 0) return false;
        int32_t ox2 = ox1 + (w30 - w38) / 2;
        int32_t slide_dy = (int32_t)(((int64_t)(h38 + 8) * slide2) >> 16);
        int32_t oy2 = (fh + h30) / 2 - h38 - 64 + slide_dy;
        if (out_x) *out_x = ox2;
        if (out_y) *out_y = oy2;
        if (out_w) *out_w = w38;
        if (out_h) *out_h = h38;
        int32_t ux0 = (w30 > 0 && ox1 < ox2) ? ox1 : ox2;
        int32_t uy0 = (h30 > 0 && oy1 < oy2) ? oy1 : oy2;
        int32_t ux1 = (w30 > 0 && (ox1 + w30) > (ox2 + w38)) ? (ox1 + w30) : (ox2 + w38);
        int32_t uy1 = (h30 > 0 && (oy1 + h30) > (oy2 + h38)) ? (oy1 + h30) : (oy2 + h38);
        if (out_ux) *out_ux = ux0;
        if (out_uy) *out_uy = uy0;
        if (out_uw) *out_uw = ux1 - ux0;
        if (out_uh) *out_uh = uy1 - uy0;
    }
    if (out_state) *out_state = esc_state;
    return true;
}

bool wa_ui_get_esc_menu_rect(WAProcess* p, int32_t* out_x, int32_t* out_y,
                             int32_t* out_w, int32_t* out_h, uint32_t* out_state) {
    return wa_ui_get_esc_menu_union_rect(p, out_x, out_y, out_w, out_h,
                                         NULL, NULL, NULL, NULL, out_state);
}

bool wa_ui_can_switch_worm(WAProcess* p) {
    uint32_t game_env = 0;
    uint32_t session = wa_get_in_match_session(p, NULL, &game_env);
    if (!session || !game_env) return false;
    // WA.exe 0x55a7ae: Tab (action 1) is only processed when *(uint32_t*)(game_env + 0x5ec) != 0
    return mem_rd32(p->cpu.mem, game_env + 0x5ecu) != 0u;
}

static uint32_t wa_get_active_cam_mgr(WAProcess* p, uint32_t game_env) {
    if (!p || !p->cpu.mem || !game_env) return 0;
    uint32_t cm = p->active_cam_mgr;
    if (!wa_guest_ptr_ok(cm, 0xc0u)) return 0;
    if (mem_rd32(p->cpu.mem, cm + 0x2cu) != game_env) return 0;
    return cm;
}

static uint32_t wa_get_active_turn_mgr(WAProcess* p, uint32_t game_env) {
    if (!p || !p->cpu.mem || !game_env) return 0;
    uint32_t tm = p->active_turn_mgr;
    if (!wa_guest_ptr_ok(tm, 0x420u)) return 0;
    if (mem_rd32(p->cpu.mem, tm + 0x2cu) != game_env) return 0;
    if (mem_rd32(p->cpu.mem, tm + 0x3cu) == 0u) return 0;
    // Match sub_55a0c0 (0x55a0d1..0x55a0db): only active local-human turn manager
    uint32_t cfg = mem_rd32(p->cpu.mem, game_env + 0x24u);
    if (wa_guest_ptr_ok(cfg, 0xda00u)) {
        int32_t local_id = (int32_t)(int8_t)mem_rd8(p->cpu.mem, cfg + 0xd9dcu);
        int32_t tm_id = (int32_t)mem_rd32(p->cpu.mem, tm + 0x40u);
        if (tm_id != local_id) return 0;
    }
    return tm;
}

bool wa_ui_is_targeting_mode(WAProcess* p) {
    uint32_t game_env = 0;
    uint32_t session = wa_get_in_match_session(p, NULL, &game_env);
    if (!session || !game_env) return false;
    if (wa_ui_is_esc_menu_open(p)) return false;
    WAWeaponPanelInfo wpi;
    if (wa_ui_get_weapon_panel_info(p, &wpi)) return false;
    uint32_t tm = wa_get_active_turn_mgr(p, game_env);
    if (!tm) return false;
    return mem_rd32(p->cpu.mem, tm + 0x3d0u) != 0u;
}

void wa_ui_pan_camera(WAProcess* p, int32_t dx_px, int32_t dy_px) {
    uint32_t input_mgr = 0, game_env = 0;
    uint32_t session = wa_get_in_match_session(p, &input_mgr, &game_env);
    if (!session || !input_mgr || !game_env) return;
    uint8_t* mem = p->cpu.mem;

    // Natural 1:1 touch drag: dragging finger right (dx > 0) pans camera left (cam_x decreases)
    int64_t cam_x = (int64_t)(int32_t)mem_rd32(mem, game_env + 0x8cbcu) - ((int64_t)dx_px << 16);
    int64_t cam_y = (int64_t)(int32_t)mem_rd32(mem, game_env + 0x8cc0u) - ((int64_t)dy_px << 16);

    int32_t min_x = (int32_t)mem_rd32(mem, game_env + 0x779cu);
    int32_t max_x = (int32_t)mem_rd32(mem, game_env + 0x77a0u);
    if (max_x > min_x) {
        int64_t lo_x = (int64_t)min_x - (128LL << 16);
        int64_t hi_x = (int64_t)max_x + (128LL << 16);
        if (cam_x < lo_x) cam_x = lo_x;
        if (cam_x > hi_x) cam_x = hi_x;
    }
    int32_t water_y = (int32_t)mem_rd32(mem, game_env + 0x5e0u);
    uint32_t cavern = mem_rd32(mem, game_env + 0x777cu);
    int64_t lo_y = cavern ? 0LL : (-320LL * 65536LL);
    int64_t hi_y = ((int64_t)(water_y > 100 ? water_y : 700) + 64LL) << 16;
    if (cam_y < lo_y) cam_y = lo_y;
    if (cam_y > hi_y) cam_y = hi_y;

    uint32_t cx32 = (uint32_t)(int32_t)cam_x;
    uint32_t cy32 = (uint32_t)(int32_t)cam_y;
    mem_wr32(mem, game_env + 0x8cbcu, cx32);
    mem_wr32(mem, game_env + 0x8cc0u, cy32);
    mem_wr32(mem, game_env + 0x8cccu, cx32);
    mem_wr32(mem, game_env + 0x8cd0u, cy32);
    mem_wr32(mem, game_env + 0x8cdcu, cx32);
    mem_wr32(mem, game_env + 0x8ce0u, cy32);

    uint32_t cm = wa_get_active_cam_mgr(p, game_env);
    uint32_t tm = wa_get_active_turn_mgr(p, game_env);
    if (cm) {
        bool targeting = tm && (mem_rd32(mem, tm + 0x3d0u) != 0u);
        mem_wr32(mem, cm + 0x98u, targeting ? 600u : 300u);
    }
    // Keep relative mouse deltas zeroed so WA's targeting/edge-scroll never fights the drag
    mem_wr32(mem, input_mgr + 0x78u, 0u);
    mem_wr32(mem, input_mgr + 0x7cu, 0u);
}

void wa_ui_refocus_camera(WAProcess* p) {
    uint32_t input_mgr = 0, game_env = 0;
    uint32_t session = wa_get_in_match_session(p, &input_mgr, &game_env);
    if (!session || !input_mgr || !game_env) return;
    uint8_t* mem = p->cpu.mem;
    uint32_t cm = wa_get_active_cam_mgr(p, game_env);
    if (cm) {
        mem_wr32(mem, cm + 0x98u, 0u);
        mem_wr32(mem, cm + 0x9cu, 0u);
    }
    mem_wr32(mem, input_mgr + 0x78u, 0u);
    mem_wr32(mem, input_mgr + 0x7cu, 0u);
}

bool wa_ui_quit_match_to_menu(WAProcess* p) {
    uint32_t game_env = 0;
    uint32_t session = wa_get_in_match_session(p, NULL, &game_env);
    if (!session || !game_env) return false;
    uint8_t* mem = p->cpu.mem;

    // Close Weapon Panel & Esc overlay if open so WA transitions straight back to frontend menu
    uint32_t wp = mem_rd32(mem, game_env + 0x548u);
    if (wa_guest_ptr_ok(wp, 0x200u)) {
        mem_wr32(mem, wp + 0x1dcu, 0u);
    }
    mem_wr32(mem, session + 0x434u, 0u);
    mem_wr32(mem, session + 0x474u, 1u);

    uint32_t is_net = mem_rd32(mem, game_env + 0x1cu);
    CpuContext* c = &p->cpu;
    CpuContext saved = *c;
    // Call WA.exe's exact native Quit-Match handler (same as clicking Esc -> Quit -> Yes at 0x53616e/0x536180)
    c->eax = session;
    if (is_net == 0u) {
        push32(c, 1u);
        push32(c, 0x00536173u);
        recomp_dispatch(c, 0x00536550u); // sub_536550(session, 1) — offline/hotseat/mission quit
    } else {
        push32(c, 0x00536185u);
        recomp_dispatch(c, 0x00536270u); // sub_536270(session) — Wi-Fi/LAN graceful disconnect
    }
    *c = saved;
    return true;
}

void wa_ui_sync_in_match_cursor(WAProcess* p, int32_t gx, int32_t gy) {
    uint32_t input_mgr = 0, game_env = 0;
    uint32_t session = wa_get_in_match_session(p, &input_mgr, &game_env);
    if (!session || !input_mgr || !game_env) return;
    uint8_t* mem = p->cpu.mem;

    WAWeaponPanelInfo wpi;
    if (wa_ui_get_weapon_panel_info(p, &wpi)) {
        uint32_t wp = mem_rd32(mem, game_env + 0x548u);
        if (wa_guest_ptr_ok(wp, 0x200u)) {
            int32_t lx = gx - wpi.panel_x;
            int32_t ly = gy - wpi.panel_y;
            if (lx < 0) lx = 0;
            if (lx >= wpi.panel_w) lx = wpi.panel_w - 1;
            if (ly < 0) ly = 0;
            if (ly >= wpi.panel_h) ly = wpi.panel_h - 1;
            // Snap Weapon Panel red pointer directly in 16.16 fixed-point panel-local coords
            mem_wr32(mem, wp + 0x5cu, (uint32_t)(lx << 16));
            mem_wr32(mem, wp + 0x60u, (uint32_t)(ly << 16));
            mem_wr32(mem, wp + 0x3cu, 0u);
            mem_wr32(mem, wp + 0x40u, 0u);
            mem_wr32(mem, wp + 0x44u, 0u);
            mem_wr32(mem, wp + 0x48u, 0u);
            // Also sync hovered weapon slot [wp+0x1bc] immediately (matching sub_5690b0/sub_569190)
            // so even a 1-frame fast tap selects the tapped weapon instead of using last frame's slot!
            int32_t cols = (int32_t)mem_rd32(mem, wp + 0x1b0u);
            int32_t rows = (int32_t)mem_rd32(mem, wp + 0x1b4u);
            if (cols > 0 && cols <= 8 && rows > 0 && rows <= 16) {
                bool in_team_bar = (mem_rd8(mem, wp + 0x1c4u) != 0u &&
                                    ly >= (int32_t)mem_rd32(mem, wp + 0x50u) - 0x17);
                if (!in_team_bar) {
                    int32_t gx0 = (int32_t)mem_rd32(mem, wp + 0x68u);
                    int32_t gy0 = (int32_t)mem_rd32(mem, wp + 0x6cu);
                    int32_t col = (lx - gx0 + 2) / 29;
                    int32_t row = (ly - gy0 - 3) / 29;
                    if (col < 0) col = 0;
                    if (col >= cols) col = cols - 1;
                    if (row < 0) row = 0;
                    if (row >= rows) row = rows - 1;
                    uint32_t slot_off = (uint32_t)(col + (row + 6) * 5) * 4u;
                    if (slot_off <= 0x178u) {
                        mem_wr32(mem, wp + 0x1bcu, mem_rd32(mem, wp + slot_off));
                    }
                }
            }
            // Zero relative mouse delta & anchor baseline so WM_MOUSEMOVE doesn't drift away
            mem_wr32(mem, input_mgr + 0x78u, 0u);
            mem_wr32(mem, input_mgr + 0x7cu, 0u);
            mem_wr32(mem, input_mgr + 0x80u, (uint32_t)gx);
            mem_wr32(mem, input_mgr + 0x84u, (uint32_t)gy);
            return;
        }
    }

    // Exact 1-tap & drag cursor mapping for WA's native in-match Esc Pause/Surrender menu ([session+0x434])
    int32_t ox = 0, oy = 0, ew = 0, eh = 0;
    uint32_t esc_state = 0;
    if (wa_ui_get_esc_menu_rect(p, &ox, &oy, &ew, &eh, &esc_state)) {
        uint32_t dlg = mem_rd32(mem, session + (esc_state == 1u ? 0x30u : 0x38u));
        if (wa_guest_ptr_ok(dlg, 0x30u)) {
            int32_t min_x = (int32_t)mem_rd32(mem, dlg + 0x1cu);
            int32_t min_y = (int32_t)mem_rd32(mem, dlg + 0x20u);
            int32_t max_x = (int32_t)mem_rd32(mem, dlg + 0x24u);
            int32_t max_y = (int32_t)mem_rd32(mem, dlg + 0x28u);
            int32_t lx = gx - ox;
            int32_t ly = gy - oy;
            if (max_x > min_x) {
                if (lx < min_x) lx = min_x;
                if (lx > max_x) lx = max_x;
            }
            if (max_y > min_y) {
                if (ly < min_y) ly = min_y;
                if (ly > max_y) ly = max_y;
            }
            mem_wr32(mem, dlg + 0x10u, (uint32_t)lx);
            mem_wr32(mem, dlg + 0x14u, (uint32_t)ly);
            mem_wr32(mem, dlg + 0x18u, 1u);
            mem_wr32(mem, input_mgr + 0x78u, 0u);
            mem_wr32(mem, input_mgr + 0x7cu, 0u);
            mem_wr32(mem, input_mgr + 0x80u, (uint32_t)gx);
            mem_wr32(mem, input_mgr + 0x84u, (uint32_t)gy);
        }
        return;
    }

    // Direct 1-tap world-space targeting for Homing Missile, Air Strike, Teleport, Girder, etc.
    // Converts screen pixel (gx, gy) directly into WA's 16.16 world target [game_env+0x7380/0x7384]
    // and zeroes mouse deltas so sub_55a0c0 never yanks the camera away on tap!
    uint32_t tm = wa_get_active_turn_mgr(p, game_env);
    if (tm && mem_rd32(mem, tm + 0x3d0u) != 0u) {
        int32_t fw = (int32_t)mem_rd32(mem, game_env + 0x77acu);
        int32_t fh = (int32_t)mem_rd32(mem, game_env + 0x77b4u);
        if (fw < 320 || fw > 4096) fw = (int32_t)(p->fb_width ? p->fb_width : 640u);
        if (fh < 240 || fh > 4096) fh = (int32_t)(p->fb_height ? p->fb_height : 480u);

        int64_t cam_x = (int64_t)(int32_t)mem_rd32(mem, game_env + 0x8cbcu);
        int64_t cam_y = (int64_t)(int32_t)mem_rd32(mem, game_env + 0x8cc0u);
        int64_t wx = cam_x + ((int64_t)(gx - fw / 2) << 16);
        int64_t wy = cam_y + ((int64_t)(gy - fh / 2) << 16);

        // Clamp to WA's exact targeting bounds (sub_55a0c0 at 0x55a376..0x55a400)
        int32_t min_x = (int32_t)mem_rd32(mem, game_env + 0x779cu);
        int32_t max_x = (int32_t)mem_rd32(mem, game_env + 0x77a0u);
        if (max_x > min_x) {
            int64_t lo_x = (int64_t)min_x - (4LL << 16);
            int64_t hi_x = (int64_t)max_x + (4LL << 16) - 1LL;
            if (wx < lo_x) wx = lo_x;
            if (wx > hi_x) wx = hi_x;
        }
        int32_t water_y = (int32_t)mem_rd32(mem, game_env + 0x5e0u);
        uint32_t cavern = mem_rd32(mem, game_env + 0x777cu);
        int64_t lo_y = cavern ? 0LL : (-256LL * 65536LL);
        int64_t hi_y = ((int64_t)(water_y > 16 ? (water_y - 2) : 600)) << 16;
        if (wy < lo_y) wy = lo_y;
        if (wy > hi_y) wy = hi_y;

        mem_wr32(mem, game_env + 0x7380u, (uint32_t)(int32_t)wx);
        mem_wr32(mem, game_env + 0x7384u, (uint32_t)(int32_t)wy);
    }

    // Always zero relative mouse delta on direct battlefield taps so WA's PC edge-scroll never triggers
    mem_wr32(mem, input_mgr + 0x78u, 0u);
    mem_wr32(mem, input_mgr + 0x7cu, 0u);
    mem_wr32(mem, input_mgr + 0x80u, (uint32_t)gx);
    mem_wr32(mem, input_mgr + 0x84u, (uint32_t)gy);
}

void wa_inject_mouse_move(WAProcess* p, int32_t x, int32_t y) {
    p->mouse_x = x; p->mouse_y = y;
    wa_ui_sync_in_match_cursor(p, x, y);
    uint32_t target = hit_test_window(p, x, y);
    if (!target || !is_window_enabled_tree(p, target)) return;
    int32_t ox = 0, oy = 0;
    wa_ui_get_window_origin(p, target, &ox, &oy);
    uint32_t lp = ((uint32_t)((y - oy) & 0xffff) << 16) | (uint32_t)((x - ox) & 0xffff);
    // Coalesce back-to-back WM_MOUSEMOVE events for the same target window so 120Hz touch
    // dragging never floods the message queue ahead of LAN socket events.
    if (p->msg_count > 0u) {
        uint32_t last_idx = (p->msg_tail + WA_MAX_MSGS - 1u) % WA_MAX_MSGS;
        WAMsg* last = &p->msgs[last_idx];
        if (last->msg == 0x0200u && last->hwnd == target) {
            last->wparam = p->mouse_buttons;
            last->lparam = lp;
            last->time = wa_now_ms(p);
            last->x = x;
            last->y = y;
            return;
        }
    }
    wa_post_msg(p, target, 0x0200u, p->mouse_buttons, lp);
}

bool wa_ui_is_point_in_edit(WAProcess* p, int32_t x, int32_t y) {
    uint32_t target = hit_test_window(p, x, y);
    WAWindow* w = find_win(p, target);
    return w && w->ctrl_kind == WA_CTRL_EDIT && w->visible && is_window_enabled_tree(p, target) && !(w->style & 0x0800u);
}

void wa_inject_mouse_button(WAProcess* p, int button, bool down, int32_t x, int32_t y) {
    p->mouse_x = x; p->mouse_y = y;
    // Never overwrite Esc confirm dialog (dlg 0x38) cursor on button-UP release
    // after a dlg 0x30 tap switched esc_state 1 -> 2!
    if (down || !wa_ui_is_esc_menu_open(p)) {
        wa_ui_sync_in_match_cursor(p, x, y);
    }
    uint32_t mk = (button == 0) ? 1u : 2u; // MK_LBUTTON=1, MK_RBUTTON=2
    if (down) p->mouse_buttons |= mk; else p->mouse_buttons &= ~mk;
    p->key_state[(button == 0) ? 0x01 : 0x02] = down ? 0x80 : 0x00;
    uint32_t target = hit_test_window(p, x, y);
    if (!target) return;
    // Authentic Win32: disabled controls (and children of disabled windows) NEVER receive
    // mouse clicks! Blocking here prevents disabled LAN 'Start the game', Multiplay 'START',
    // Deathmatch 'START'/worm bars, etc. from firing subclassed CWormButton clicks.
    if (!is_window_enabled_tree(p, target)) {
        if (!down && p->capture_hwnd == target) p->capture_hwnd = 0;
        return;
    }
    // The Network screen button below the two-PC icon originally toggled TCP/IP <-> IPX/SPX.
    // On Android (TCP/IP only), keep [0x007c0d58]=1 and route clicks on "Open Wi-Fi / LAN"
    // straight to the two-PC LAN Lobby button directly above it so users never break Wi-Fi!
    {
        WAWindow* tw = find_win(p, target);
        if (tw && tw->ctrl_kind == WA_CTRL_BUTTON && !strcasecmp(tw->text, "Open Wi-Fi / LAN")) {
            mem_wr32(p->cpu.mem, 0x007c0d58u, 1u);
            WAWindow* lan_icon = NULL;
            for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                WAWindow* ch = &p->windows[i];
                if (!ch->used || ch->parent != tw->parent || !ch->visible || !ch->enabled) continue;
                if (ch->hwnd == tw->hwnd || ch->ctrl_kind != WA_CTRL_BUTTON) continue;
                if (ch->w >= 160 && ch->h >= 80 && ch->y < tw->y &&
                    ch->x < tw->x + tw->w && ch->x + ch->w > tw->x) {
                    lan_icon = ch;
                    break;
                }
            }
            if (lan_icon) {
                target = lan_icon->hwnd;
                int32_t lox = 0, loy = 0;
                wa_ui_get_window_origin(p, lan_icon->hwnd, &lox, &loy);
                x = lox + lan_icon->w / 2;
                y = loy + lan_icon->h / 2;
            } else {
                return;
            }
        }
    }
    // Open IME when user taps an editable EDIT control (including subclassed
    // CEdit boxes), and blur/dismiss IME when tapping outside a focused EDIT.
    if (down && button == 0) {
        WAWindow* tw = find_win(p, target);
        if (tw && tw->ctrl_kind == WA_CTRL_EDIT && tw->visible && tw->enabled && !(tw->style & 0x0800u)) {
            update_focus_and_ime(p, target, true);
        } else if (p->focus_hwnd && p->focus_hwnd != target) {
            WAWindow* fw = find_win(p, p->focus_hwnd);
            if (fw && fw->ctrl_kind == WA_CTRL_EDIT) {
                update_focus_and_ime(p, target, false);
            }
        }
    }
    int32_t ox = 0, oy = 0;
    wa_ui_get_window_origin(p, target, &ox, &oy);
    uint32_t lp = ((uint32_t)((y - oy) & 0xffff) << 16) | (uint32_t)((x - ox) & 0xffff);
    uint32_t msg = (button == 0) ? (down ? 0x0201u : 0x0202u) : (down ? 0x0204u : 0x0205u);
    wa_post_msg(p, target, msg, p->mouse_buttons, lp);
}

void wa_inject_mouse_dblclk(WAProcess* p, int button, int32_t x, int32_t y) {
    p->mouse_x = x; p->mouse_y = y;
    uint32_t mk = (button == 0) ? 1u : 2u;
    p->mouse_buttons |= mk;
    p->key_state[(button == 0) ? 0x01 : 0x02] = 0x80;
    uint32_t target = hit_test_window(p, x, y);
    if (!target || !is_window_enabled_tree(p, target)) return;
    int32_t ox = 0, oy = 0;
    wa_ui_get_window_origin(p, target, &ox, &oy);
    uint32_t lp = ((uint32_t)((y - oy) & 0xffff) << 16) | (uint32_t)((x - ox) & 0xffff);
    // Unsubclassed standard BUTTON controls lack CS_DBLCLKS in Win32 -> deliver normal DOWN
    // so rapid taps on OK/Cancel/stepper buttons are never dropped.
    WAWindow* tw = find_win(p, target);
    bool is_std_btn = (tw && tw->ctrl_kind == WA_CTRL_BUTTON && tw->wndproc == WA_PROC_BUTTON);
    uint32_t msg = is_std_btn
        ? ((button == 0) ? 0x0201u : 0x0204u)
        : ((button == 0) ? 0x0203u : 0x0206u);
    wa_post_msg(p, target, msg, p->mouse_buttons, lp);
}

void wa_inject_mouse_wheel(WAProcess* p, int32_t delta, int32_t x, int32_t y) {
    uint32_t target = hit_test_window(p, x, y);
    if (!target || !is_window_enabled_tree(p, target)) return;
    uint32_t wp = ((uint32_t)(delta & 0xffff) << 16) | (p->mouse_buttons & 0xffffu);
    uint32_t lp = ((uint32_t)(y & 0xffff) << 16) | (uint32_t)(x & 0xffff);
    wa_post_msg(p, target, 0x020au, wp, lp);
}

static bool try_dialog_escape_back(WAProcess* p, uint32_t hwnd, bool down) {
    // Find the active visible frontend dialog (either enclosing hwnd or child of main_hwnd;
    // never fires during a live match where no frontend dialog is visible).
    uint32_t cur = hwnd;
    WAWindow* dw = NULL;
    for (int depth = 0; depth < 8 && cur; depth++) {
        WAWindow* w = find_win(p, cur);
        if (!w) break;
        if (w->is_dialog && w->visible) { dw = w; break; }
        cur = w->parent;
    }
    if (!dw) {
        for (int i = WA_MAX_WINDOWS - 1; i >= 0; i--) {
            if (p->windows[i].used && p->windows[i].is_dialog && p->windows[i].visible) {
                dw = &p->windows[i];
                break;
            }
        }
    }
    if (!dw) return false;
    // Never auto-click Main Menu's QUIT button (ctrl_id 1753 present = Main Menu)
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        WAWindow* ch = &p->windows[i];
        if (ch->used && ch->parent == dw->hwnd && ch->visible && ch->ctrl_id == 1753u) return false;
    }
    WAWindow* back_btn = NULL;
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        WAWindow* ch = &p->windows[i];
        if (!ch->used || ch->parent != dw->hwnd || !ch->visible || !ch->enabled) continue;
        if (ch->ctrl_kind != WA_CTRL_BUTTON) continue;
        if (ch->ctrl_id == 2u) { back_btn = ch; break; }
        if (strcasestr(ch->text, "BACK") || strcasestr(ch->text, "CANCEL") ||
            strcasestr(ch->text, "EXIT") || strcasestr(ch->text, "QUIT")) {
            back_btn = ch;
        }
    }
    if (back_btn) {
        int32_t ox = 0, oy = 0;
        wa_ui_get_window_origin(p, back_btn->hwnd, &ox, &oy);
        int32_t cx = ox + back_btn->w / 2;
        int32_t cy = oy + back_btn->h / 2;
        if (down) wa_inject_mouse_move(p, cx, cy);
        wa_inject_mouse_button(p, 0, down, cx, cy);
        return true;
    }
    return false;
}

void wa_inject_key(WAProcess* p, uint32_t vk, bool down) {
    if (vk < 256u) p->key_state[vk] = down ? 0x80 : 0x00;
    uint32_t target = 0;
    if (p->focus_hwnd) {
        WAWindow* fw = find_win(p, p->focus_hwnd);
        if (fw && fw->visible) target = p->focus_hwnd;
    }
    if (!target) {
        for (int i = WA_MAX_WINDOWS - 1; i >= 0; i--) {
            if (p->windows[i].used && p->windows[i].visible && p->windows[i].is_dialog) {
                target = p->windows[i].hwnd;
                break;
            }
        }
    }
    if (!target) target = p->main_hwnd;
    if (!target) return;
    if (vk == 0x1bu && try_dialog_escape_back(p, target, down)) {
        return;
    }
    wa_post_msg(p, target, down ? 0x0100u : 0x0101u, vk, down ? 1u : 0xc0000001u);
}

void wa_inject_char(WAProcess* p, uint32_t ch) {
    uint32_t target = p->focus_hwnd ? p->focus_hwnd : p->main_hwnd;
    if (!target) return;
    wa_post_msg(p, target, 0x0102u, ch, 1u);
}

void wa_ui_get_window_origin(WAProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y) {
    int32_t ox = 0, oy = 0;
    uint32_t cur = hwnd;
    for (int depth = 0; depth < 8 && cur; depth++) {
        WAWindow* w = find_win(p, cur);
        if (!w) break;
        if (w->hwnd != p->main_hwnd) { ox += w->x; oy += w->y; }
        cur = w->parent;
    }
    if (out_x) *out_x = ox;
    if (out_y) *out_y = oy;
}

static void paint_window_tree(WAProcess* p, uint32_t hwnd) {
    WAWindow* w = find_win(p, hwnd);
    if (!w || !w->visible) return;
    uint32_t hdc = wa_gdi_get_window_dc(p, hwnd);
    wa_call_wndproc(p, w->wndproc, hwnd, 0x0014u, hdc, 0); // WM_ERASEBKGND
    wa_gdi_release_dc(p, hdc);
    w->needs_paint = false;
    wa_call_wndproc(p, w->wndproc, hwnd, 0x000fu, 0, 0);    // WM_PAINT

    // Paint visible child windows/dialogs and controls
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        WAWindow* ch = &p->windows[i];
        if (!ch->used || ch->parent != hwnd || !ch->visible) continue;
        bool is_owner_btn = (ch->ctrl_kind == WA_CTRL_BUTTON && ((ch->style & 0x0fu) == 0x0bu));
        bool is_owner_stc = (ch->ctrl_kind == WA_CTRL_STATIC && ((ch->style & 0x1fu) == 0x0du));
        if (is_owner_btn || is_owner_stc) {
            uint32_t chdc = wa_gdi_get_window_dc(p, ch->hwnd);
            uint32_t dis = wa_heap_alloc(p, 48, true);
            mem_wr32(p->cpu.mem, dis + 0u, is_owner_btn ? 4u : 5u); // ODT_BUTTON=4, ODT_STATIC=5
            mem_wr32(p->cpu.mem, dis + 4u, ch->ctrl_id);
            mem_wr32(p->cpu.mem, dis + 8u, 0u);
            mem_wr32(p->cpu.mem, dis + 12u, 1u); // ODA_DRAWENTIRE
            mem_wr32(p->cpu.mem, dis + 16u, ch->enabled ? 0u : 4u); // ODS_DISABLED=4
            mem_wr32(p->cpu.mem, dis + 20u, ch->hwnd);
            mem_wr32(p->cpu.mem, dis + 24u, chdc);
            mem_wr32(p->cpu.mem, dis + 28u, 0u);
            mem_wr32(p->cpu.mem, dis + 32u, 0u);
            mem_wr32(p->cpu.mem, dis + 36u, (uint32_t)ch->w);
            mem_wr32(p->cpu.mem, dis + 40u, (uint32_t)ch->h);
            wa_call_wndproc(p, w->wndproc, hwnd, 0x002bu, ch->ctrl_id, dis); // WM_DRAWITEM
            wa_heap_free(p, dis);
            wa_gdi_release_dc(p, chdc);
        } else {
            paint_window_tree(p, ch->hwnd);
        }
    }
}

static bool tree_needs_paint(WAProcess* p, uint32_t hwnd) {
    WAWindow* w = find_win(p, hwnd);
    if (!w || !w->visible) return false;
    if (w->needs_paint) return true;
    int limit = p->max_win_slot;
    if (limit >= WA_MAX_WINDOWS) limit = WA_MAX_WINDOWS - 1;
    for (int i = 0; i <= limit; i++) {
        if (p->windows[i].used && p->windows[i].parent == hwnd && tree_needs_paint(p, p->windows[i].hwnd)) return true;
    }
    return false;
}

static void tick_timers_and_paint(WAProcess* p) {
    wa_net_poll(p);
    static bool dumped_tree = false;
    if (!dumped_tree && p->main_hwnd) {
        dumped_tree = true;
        printf("[WA WindowTree]\n");
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            WAWindow* w = &p->windows[i];
            if (!w->used) continue;
            printf("  hwnd=%08x parent=%08x cls='%s' id=%u vis=%d style=%08x proc=%08x rect=(%d,%d %dx%d) dlg=%d\n",
                   w->hwnd, w->parent, w->class_name, w->ctrl_id, (int)w->visible, w->style, w->wndproc, w->x, w->y, w->w, w->h, (int)w->is_dialog);
        }
        fflush(stdout);
    }
    uint32_t now = wa_now_ms(p);
    for (int i = 0; i < WA_MAX_TIMERS; i++) {
        WATimer* t = &p->timers[i];
        if (!t->active) continue;
        if ((int32_t)(now - t->next_fire_ms) >= 0) {
            uint32_t cb = t->callback, tid = t->id, user = t->user_data, thwnd = t->hwnd;
            bool is_mm = t->is_mm_timer;
            if (t->oneshot) t->active = false;
            else t->next_fire_ms = now + (t->period_ms ? t->period_ms : 16u);
            if (is_mm && cb) {
                // LPTIMECALLBACK(uTimerID, uMsg, dwUser, dw1, dw2) stdcall
                CpuContext* c = &p->cpu;
                uint32_t saved_esp = c->esp;
                push32(c, 0u);
                push32(c, 0u);
                push32(c, user);
                push32(c, 0u);
                push32(c, tid);
                push32(c, 0xdeadf00fu);
                recomp_dispatch(c, cb);
                c->esp = saved_esp;
            } else if (cb) {
                wa_call_wndproc(p, cb, thwnd, 0x0113u, tid, now);
            } else {
                wa_post_msg(p, thwnd ? thwnd : p->main_hwnd, 0x0113u, tid, 0);
            }
        }
    }
    bool painted = false;
    if (!p->in_game_opengl) {
        int limit = p->max_win_slot;
        if (limit >= WA_MAX_WINDOWS) limit = WA_MAX_WINDOWS - 1;
        for (int i = 0; i <= limit; i++) {
            WAWindow* w = &p->windows[i];
            if (w->used && w->visible && !w->parent && tree_needs_paint(p, w->hwnd)) {
                paint_window_tree(p, w->hwnd);
                painted = true;
            }
        }
    }
    if (painted || p->fb_dirty) {
        wa_present_framebuffer(p);
    }
}

bool wa_post_msg(WAProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (p->msg_count >= WA_MAX_MSGS) return false;
    WAMsg* m = &p->msgs[p->msg_tail];
    m->hwnd = hwnd; m->msg = msg; m->wparam = wp; m->lparam = lp;
    m->time = wa_now_ms(p); m->x = p->mouse_x; m->y = p->mouse_y;
    p->msg_tail = (p->msg_tail + 1u) % WA_MAX_MSGS;
    p->msg_count++;
    return true;
}

bool wa_post_msg_priority(WAProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    // Preserve strict FIFO ordering among socket/user messages (>= 0x0400) while ensuring
    // LAN packets never sit behind queued WM_MOUSEMOVE or get dropped if the queue is full.
    if (p->msg_count >= WA_MAX_MSGS) {
        // Evict the newest WM_MOUSEMOVE if queue is completely full
        for (uint32_t k = 0; k < p->msg_count; k++) {
            uint32_t idx = (p->msg_head + k) % WA_MAX_MSGS;
            if (p->msgs[idx].msg == 0x0200u) {
                for (uint32_t j = k; j + 1u < p->msg_count; j++) {
                    p->msgs[(p->msg_head + j) % WA_MAX_MSGS] = p->msgs[(p->msg_head + j + 1u) % WA_MAX_MSGS];
                }
                p->msg_tail = (p->msg_tail + WA_MAX_MSGS - 1u) % WA_MAX_MSGS;
                p->msg_count--;
                break;
            }
        }
        if (p->msg_count >= WA_MAX_MSGS) return false;
    }
    // Find first trailing WM_MOUSEMOVE / WM_TIMER after all non-noise messages so network
    // messages stay FIFO relative to each other and jump ahead of mouse-move bursts.
    uint32_t insert_pos = p->msg_count;
    while (insert_pos > 0u) {
        uint32_t prev_idx = (p->msg_head + insert_pos - 1u) % WA_MAX_MSGS;
        uint32_t pm = p->msgs[prev_idx].msg;
        if (pm == 0x0200u || pm == 0x0113u) {
            insert_pos--;
        } else {
            break;
        }
    }
    if (insert_pos == p->msg_count) {
        return wa_post_msg(p, hwnd, msg, wp, lp);
    }
    for (uint32_t j = p->msg_count; j > insert_pos; j--) {
        p->msgs[(p->msg_head + j) % WA_MAX_MSGS] = p->msgs[(p->msg_head + j - 1u) % WA_MAX_MSGS];
    }
    WAMsg* m = &p->msgs[(p->msg_head + insert_pos) % WA_MAX_MSGS];
    m->hwnd = hwnd; m->msg = msg; m->wparam = wp; m->lparam = lp;
    m->time = wa_now_ms(p); m->x = p->mouse_x; m->y = p->mouse_y;
    p->msg_tail = (p->msg_tail + 1u) % WA_MAX_MSGS;
    p->msg_count++;
    return true;
}

static uint32_t create_window_internal(WAProcess* p, const char* cls_name, const char* title,
                                       uint32_t style, uint32_t ex_style, int32_t x, int32_t y,
                                       int32_t w, int32_t h, uint32_t parent, uint32_t ctrl_id,
                                       uint32_t lparam, bool is_dlg, uint32_t dlgproc) {
    WAWndClass* wc = find_class(p, cls_name);
    int slot = -1;
    for (int i = 0; i < WA_MAX_WINDOWS; i++) if (!p->windows[i].used) { slot = i; break; }
    if (slot < 0) return 0;
    if (slot > p->max_win_slot) p->max_win_slot = slot;
    WAWindow* win = &p->windows[slot];
    memset(win, 0, sizeof(*win));
    win->used = true;
    win->hwnd = ++p->next_hwnd;
    win->parent = parent;
    win->style = style;
    win->ex_style = ex_style;
    win->ctrl_id = ctrl_id;
    if (x == (int32_t)0x80000000u) x = 0;
    if (y == (int32_t)0x80000000u) y = 0;
    win->x = x; win->y = y; win->w = w > 0 ? w : 640; win->h = h > 0 ? h : 480;
    win->visible = (style & 0x10000000u) != 0;
    win->needs_paint = true;
    win->enabled = (style & 0x08000000u) == 0;
    win->is_dialog = is_dlg;
    win->dlgproc = dlgproc;
    win->lb_cursel = -1;
    win->lb_item_height = 16;
    win->wndproc = wc ? wc->wndproc : WA_PROC_GENERIC;
    win->ctrl_kind = wc ? wc->ctrl_kind : WA_CTRL_GENERIC;
    snprintf(win->class_name, sizeof(win->class_name), "%s", cls_name ? cls_name : "");
    snprintf(win->text, sizeof(win->text), "%s", maybe_relabel_wifi_text(title ? title : ""));
    if (!parent && !p->main_hwnd) p->main_hwnd = win->hwnd;

    // Send WH_CBT (HCBT_CREATEWND = 3) so MFC's _AfxCbtFilterHook attaches CWnd/CDialog!
    uint32_t cs_va = wa_heap_alloc(p, 64, true);
    mem_wr32(p->cpu.mem, cs_va + 0u, lparam);
    mem_wr32(p->cpu.mem, cs_va + 12u, parent);
    mem_wr32(p->cpu.mem, cs_va + 16u, (uint32_t)win->h);
    mem_wr32(p->cpu.mem, cs_va + 20u, (uint32_t)win->w);
    mem_wr32(p->cpu.mem, cs_va + 24u, (uint32_t)win->y);
    mem_wr32(p->cpu.mem, cs_va + 28u, (uint32_t)win->x);
    mem_wr32(p->cpu.mem, cs_va + 32u, style);
    if (p->cbt_hook_proc) {
        uint32_t cbt_va = cs_va + 48u;
        mem_wr32(p->cpu.mem, cbt_va + 0u, cs_va);
        mem_wr32(p->cpu.mem, cbt_va + 4u, 0u);
        uint32_t hook = p->cbt_hook_proc;
        CpuContext* c = &p->cpu;
        uint32_t saved_esp = c->esp;
        push32(c, cbt_va);
        push32(c, win->hwnd);
        push32(c, 3u); // HCBT_CREATEWND
        push32(c, 0xdeadf00eu);
        recomp_dispatch(c, hook);
        c->esp = saved_esp;
    }
    // Re-fetch wndproc because _AfxCbtFilterHook usually subclasses via SetWindowLongA!
    wa_call_wndproc(p, win->wndproc, win->hwnd, 0x0081u, 0, cs_va);
    wa_call_wndproc(p, win->wndproc, win->hwnd, 0x0001u, 0, cs_va);
    wa_heap_free(p, cs_va);
    return win->hwnd;
}

// Format wsprintfA / wvsprintfA safely from guest stack/va_list
static uint32_t format_guest_sprintf(uint8_t* mem, char* out, size_t cap, const char* fmt, uint32_t args_va) {
    size_t pos = 0;
    uint32_t arg_off = 0;
    for (const char* f = fmt; *f && pos + 1 < cap; f++) {
        if (*f != '%') { out[pos++] = *f; continue; }
        f++;
        if (*f == '%') { out[pos++] = '%'; continue; }
        char spec[32]; size_t sp = 0; spec[sp++] = '%';
        while (*f && strchr("-+ #0123456789.*lh", *f) && sp + 2 < sizeof(spec)) spec[sp++] = *f++;
        if (!*f) break;
        char conv = *f;
        spec[sp++] = conv; spec[sp] = '\0';
        uint32_t v = mem_rd32(mem, args_va + arg_off);
        arg_off += 4u;
        int n = 0;
        if (conv == 's') n = snprintf(out + pos, cap - pos, "%s", v ? (const char*)(mem + v) : "(null)");
        else if (conv == 'c') n = snprintf(out + pos, cap - pos, "%c", (int)(v & 0xffu));
        else n = snprintf(out + pos, cap - pos, spec, v);
        if (n > 0) pos += ((size_t)n < cap - pos) ? (size_t)n : (cap - pos - 1);
    }
    out[pos] = '\0';
    return (uint32_t)pos;
}

static void destroy_send_destroy_pass(WAProcess* p, uint32_t hwnd) {
    WAWindow* w = find_win(p, hwnd);
    if (!w) return;
    // Authentic Win32 teardown: parent receives WM_DESTROY BEFORE children!
    w->visible = false;
    wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0002u, 0, 0); // WM_DESTROY
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].parent == hwnd) {
            destroy_send_destroy_pass(p, p->windows[i].hwnd);
        }
    }
}

static void destroy_send_ncdestroy_and_free(WAProcess* p, uint32_t hwnd) {
    // Authentic Win32 teardown: children receive WM_NCDESTROY before parent!
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].parent == hwnd) {
            destroy_send_ncdestroy_and_free(p, p->windows[i].hwnd);
        }
    }
    WAWindow* w = find_win(p, hwnd);
    if (!w) return;
    for (int i = 0; i < WA_MAX_TIMERS; i++) {
        if (p->timers[i].active && !p->timers[i].is_mm_timer && p->timers[i].hwnd == hwnd) {
            p->timers[i].active = false;
        }
    }
    if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
    if (p->focus_hwnd == hwnd) {
        p->focus_hwnd = 0;
        if (p->ime_visible) {
            p->ime_visible = false;
            if (p->on_ime_request) p->on_ime_request(p, false, NULL);
        }
    }
    if (p->active_hwnd == hwnd) p->active_hwnd = 0;
    wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0082u, 0, 0); // WM_NCDESTROY
    w = find_win(p, hwnd);
    if (!w) return;
    free(w->lb_items);
    w->lb_items = NULL;
    w->lb_count = w->lb_cap = 0;
    w->visible = false;
    w->used = false;
    while (p->max_win_slot > 0 && !p->windows[p->max_win_slot].used) {
        p->max_win_slot--;
    }
}

static void destroy_window_recursive(WAProcess* p, uint32_t hwnd) {
    WAWindow* root = hwnd ? find_win(p, hwnd) : NULL;
    if (!root) return;
    bool was_dialog = root->is_dialog;
    destroy_send_destroy_pass(p, hwnd);
    destroy_send_ncdestroy_and_free(p, hwnd);
    if (was_dialog) purge_stale_mouse_msgs(p);
    // Repaint backdrop and remaining visible windows so closed popups leave zero leftover artifacts
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].visible) {
            p->windows[i].needs_paint = true;
        }
    }
}

bool wa_user32_call(WAProcess* p, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcmp(name, "wsprintfA")) { // cdecl!
        uint32_t dst = wa_arg(c, 0), fmt_va = wa_arg(c, 1);
        uint32_t n = format_guest_sprintf(c->mem, (char*)(c->mem + dst), 1024, (const char*)(c->mem + fmt_va), c->esp + 12u);
        c->eax = n;
        (void)pop32(c);
        return true;
    }
    if (!strcmp(name, "wvsprintfA")) {
        uint32_t dst = wa_arg(c, 0), fmt_va = wa_arg(c, 1), va_list = wa_arg(c, 2);
        uint32_t n = format_guest_sprintf(c->mem, (char*)(c->mem + dst), 1024, (const char*)(c->mem + fmt_va), va_list);
        wa_ret(c, 3, n);
        return true;
    }
    if (!strcmp(name, "RegisterClassA") || !strcmp(name, "RegisterClassExA")) {
        bool ex = !strcmp(name, "RegisterClassExA");
        uint32_t lp = wa_arg(c, 0);
        uint32_t style = mem_rd32(c->mem, lp + (ex ? 4u : 0u));
        uint32_t proc = mem_rd32(c->mem, lp + (ex ? 8u : 4u));
        uint32_t nm_va = mem_rd32(c->mem, lp + (ex ? 40u : 36u));
        const char* nm = (nm_va >= 0x10000u) ? (const char*)(c->mem + nm_va) : "#cls";
        WAWndClass* wc = find_class(p, nm);
        if (!wc) {
            for (int i = 0; i < WA_MAX_CLASSES; i++) if (!p->classes[i].used) { wc = &p->classes[i]; break; }
        }
        if (wc) {
            wc->used = true;
            snprintf(wc->name, sizeof(wc->name), "%s", nm);
            wc->style = style;
            wc->wndproc = proc;
        }
        wa_ret(c, 1, 0xc100u);
        return true;
    }
    if (!strcmp(name, "UnregisterClassA")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetClassInfoA") || !strcmp(name, "GetClassInfoExA")) {
        uint32_t nm_va = wa_arg(c, 1), out_va = wa_arg(c, 2);
        const char* nm = (nm_va >= 0x10000u) ? (const char*)(c->mem + nm_va) : "#32770";
        WAWndClass* wc = find_class(p, nm);
        if (wc && out_va) {
            bool ex = !strcmp(name, "GetClassInfoExA");
            mem_wr32(c->mem, out_va + (ex ? 4u : 0u), wc->style);
            mem_wr32(c->mem, out_va + (ex ? 8u : 4u), wc->wndproc);
            wa_ret(c, 3, 1u);
            return true;
        }
        wa_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "CreateWindowExA")) {
        uint32_t ex = wa_arg(c, 0), cls_va = wa_arg(c, 1), title_va = wa_arg(c, 2), style = wa_arg(c, 3);
        int32_t x = (int32_t)wa_arg(c, 4), y = (int32_t)wa_arg(c, 5), w = (int32_t)wa_arg(c, 6), h = (int32_t)wa_arg(c, 7);
        uint32_t parent = wa_arg(c, 8), menu = wa_arg(c, 9), lp = wa_arg(c, 11);
        const char* cls = (cls_va >= 0x10000u) ? (const char*)(c->mem + cls_va) : "#32770";
        const char* title = title_va ? (const char*)(c->mem + title_va) : "";
        uint32_t hwnd = create_window_internal(p, cls, title, style, ex, x, y, w, h, parent, menu, lp, false, 0);
        wa_ret(c, 12, hwnd);
        return true;
    }
    if (!strcmp(name, "DestroyWindow")) {
        destroy_window_recursive(p, wa_arg(c, 0));
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "DefWindowProcA")) {
        uint32_t res = def_window_proc(p, wa_arg(c, 0), wa_arg(c, 1), wa_arg(c, 2), wa_arg(c, 3));
        wa_ret(c, 4, res);
        return true;
    }
    if (!strcmp(name, "CallWindowProcA")) {
        uint32_t res = wa_call_wndproc(p, wa_arg(c, 0), wa_arg(c, 1), wa_arg(c, 2), wa_arg(c, 3), wa_arg(c, 4));
        wa_ret(c, 5, res);
        return true;
    }
    if (!strcmp(name, "SendMessageA")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t res = w ? wa_call_wndproc(p, w->wndproc, w->hwnd, wa_arg(c, 1), wa_arg(c, 2), wa_arg(c, 3)) : 0u;
        wa_ret(c, 4, res);
        return true;
    }
    if (!strcmp(name, "PostMessageA")) {
        wa_ret(c, 4, wa_post_msg(p, wa_arg(c, 0), wa_arg(c, 1), wa_arg(c, 2), wa_arg(c, 3)) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "PostThreadMessageA")) {
        wa_ret(c, 4, wa_post_msg(p, 0, wa_arg(c, 1), wa_arg(c, 2), wa_arg(c, 3)) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "PostQuitMessage")) {
        p->quit_posted = true;
        wa_post_msg(p, 0, 0x0012u, wa_arg(c, 0), 0);
        wa_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "PeekMessageA") || !strcmp(name, "GetMessageA")) {
        bool is_peek = !strcmp(name, "PeekMessageA");
        uint32_t lp = wa_arg(c, 0);
        uint32_t remove_flag = is_peek ? wa_arg(c, 4) : 1u;
        tick_timers_and_paint(p);
        if (p->msg_count == 0 && p->on_idle) {
            if (is_peek) {
                // Drain host input without sleeping or re-ticking timers, so MFC's
                // RunModalLoop sees PeekMessageA()==0 and runs ShowWindow/OnIdle!
                p->in_peek_message = true;
                p->on_idle(p);
                p->in_peek_message = false;
            } else {
                p->on_idle(p);
                if (p->msg_count == 0) tick_timers_and_paint(p);
            }
        }
        if (p->msg_count == 0) {
            if (is_peek) { wa_ret(c, 5, 0u); return true; }
            wa_post_msg(p, p->main_hwnd, 0x0012u, 0, 0); // safety quit if no idle producer
        }
        WAMsg m = p->msgs[p->msg_head];
        if (remove_flag & 1u) {
            p->msg_head = (p->msg_head + 1u) % WA_MAX_MSGS;
            p->msg_count--;
        }
        if (lp) {
            mem_wr32(c->mem, lp + 0u, m.hwnd);
            mem_wr32(c->mem, lp + 4u, m.msg);
            mem_wr32(c->mem, lp + 8u, m.wparam);
            mem_wr32(c->mem, lp + 12u, m.lparam);
            mem_wr32(c->mem, lp + 16u, m.time);
            mem_wr32(c->mem, lp + 20u, (uint32_t)m.x);
            mem_wr32(c->mem, lp + 24u, (uint32_t)m.y);
        }
        wa_ret(c, is_peek ? 5 : 4, (!is_peek && m.msg == 0x0012u) ? 0u : 1u);
        return true;
    }
    if (!strcmp(name, "TranslateMessage")) { wa_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "DispatchMessageA")) {
        uint32_t lp = wa_arg(c, 0);
        uint32_t hwnd = mem_rd32(c->mem, lp), msg = mem_rd32(c->mem, lp + 4u);
        uint32_t wp = mem_rd32(c->mem, lp + 8u), lpm = mem_rd32(c->mem, lp + 12u);
        WAWindow* w = find_win(p, hwnd);
        uint32_t res = w ? wa_call_wndproc(p, w->wndproc, hwnd, msg, wp, lpm) : 0u;
        wa_ret(c, 1, res);
        return true;
    }
    if (!strcmp(name, "GetWindowLongA") || !strcmp(name, "SetWindowLongA")) {
        bool set = !strcmp(name, "SetWindowLongA");
        WAWindow* w = find_win(p, wa_arg(c, 0));
        int32_t idx = (int32_t)wa_arg(c, 1);
        uint32_t nv = set ? wa_arg(c, 2) : 0u;
        uint32_t old = 0u;
        if (w) {
            if (idx == -4) { old = w->wndproc; if (set) w->wndproc = nv; }
            else if (idx == -16) {
                old = w->style;
                if (set) {
                    w->style = nv;
                    w->enabled = (nv & 0x08000000u) == 0u;
                    if (!w->enabled) {
                        w->btn_pressed = false;
                        release_capture_if_window_or_child(p, w->hwnd);
                    }
                }
            }
            else if (idx == -20) { old = w->ex_style; if (set) w->ex_style = nv; }
            else if (idx == -21) { old = w->user_data; if (set) w->user_data = nv; }
            else if (idx == -12) { old = w->ctrl_id; if (set) w->ctrl_id = nv; }
            else if (idx >= 0 && idx < 64) { old = w->extra[idx / 4]; if (set) w->extra[idx / 4] = nv; }
        }
        wa_ret(c, set ? 3 : 2, old);
        return true;
    }
    if (!strcmp(name, "GetPropA") || !strcmp(name, "SetPropA") || !strcmp(name, "RemovePropA")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t key = wa_arg(c, 1);
        const char* kstr = (key >= 0x10000u) ? (const char*)(c->mem + key) : NULL;
        if (!strcmp(name, "SetPropA")) {
            uint32_t val = wa_arg(c, 2);
            if (w) {
                for (uint32_t i = 0; i < w->prop_count; i++) {
                    bool match = kstr ? (!strcasecmp(w->props[i].key_name, kstr)) : (w->props[i].key_atom == key);
                    if (match) { w->props[i].value = val; wa_ret(c, 3, 1u); return true; }
                }
                if (w->prop_count < WA_MAX_PROPS) {
                    WAWndProp* pr = &w->props[w->prop_count++];
                    pr->key_atom = kstr ? 0u : key;
                    snprintf(pr->key_name, sizeof(pr->key_name), "%s", kstr ? kstr : "");
                    pr->value = val;
                }
            }
            wa_ret(c, 3, 1u);
            return true;
        }
        uint32_t found = 0u;
        if (w) {
            for (uint32_t i = 0; i < w->prop_count; i++) {
                bool match = kstr ? (!strcasecmp(w->props[i].key_name, kstr)) : (w->props[i].key_atom == key);
                if (match) {
                    found = w->props[i].value;
                    if (!strcmp(name, "RemovePropA")) { w->props[i] = w->props[--w->prop_count]; }
                    break;
                }
            }
        }
        wa_ret(c, 2, found);
        return true;
    }
    if (!strcmp(name, "GetSystemMetrics")) {
        uint32_t idx = wa_arg(c, 0);
        uint32_t v = 0;
        if (idx == 0u) v = 1280u; // SM_CXSCREEN
        else if (idx == 1u) v = 720u; // SM_CYSCREEN
        else if (idx == 2u || idx == 3u) v = 16u; // scrollbars
        else if (idx == 4u) v = 20u; // caption
        else if (idx == 11u || idx == 12u) v = 32u; // icon
        else if (idx == 13u || idx == 14u) v = 32u; // cursor
        else if (idx == 43u) v = 2u; // mouse buttons
        wa_ret(c, 1, v);
        return true;
    }
    if (!strcmp(name, "GetSysColor")) { wa_ret(c, 1, 0x00c0c0c0u); return true; }
    if (!strcmp(name, "GetSysColorBrush")) { wa_ret(c, 1, 0x80000001u); return true; }
    if (!strcmp(name, "GetDC")) { wa_ret(c, 1, wa_gdi_get_window_dc(p, wa_arg(c, 0))); return true; }
    if (!strcmp(name, "ReleaseDC")) { wa_gdi_release_dc(p, wa_arg(c, 1)); wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "BeginPaint")) {
        uint32_t hwnd = wa_arg(c, 0), ps = wa_arg(c, 1);
        uint32_t hdc = wa_gdi_get_window_dc(p, hwnd);
        if (ps) {
            memset(c->mem + ps, 0, 64);
            mem_wr32(c->mem, ps + 0u, hdc);
            mem_wr32(c->mem, ps + 4u, 1u);
            mem_wr32(c->mem, ps + 16u, p->fb_width);
            mem_wr32(c->mem, ps + 20u, p->fb_height);
        }
        wa_ret(c, 2, hdc);
        return true;
    }
    if (!strcmp(name, "EndPaint")) {
        uint32_t ps = wa_arg(c, 1);
        if (ps) wa_gdi_release_dc(p, mem_rd32(c->mem, ps));
        if (p->fb_dirty) wa_present_framebuffer(p);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetClientRect") || !strcmp(name, "GetWindowRect")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t r = wa_arg(c, 1);
        if (r) {
            bool wr = !strcmp(name, "GetWindowRect");
            int32_t x = 0, y = 0;
            if (w && wr) wa_ui_get_window_origin(p, w->hwnd, &x, &y);
            int32_t ww = w ? w->w : (int32_t)p->fb_width, hh = w ? w->h : (int32_t)p->fb_height;
            mem_wr32(c->mem, r + 0u, (uint32_t)x);
            mem_wr32(c->mem, r + 4u, (uint32_t)y);
            mem_wr32(c->mem, r + 8u, (uint32_t)(x + ww));
            mem_wr32(c->mem, r + 12u, (uint32_t)(y + hh));
        }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "ShowWindow")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t cmd = wa_arg(c, 1);
        uint32_t prev = (w && w->visible) ? 1u : 0u;
        if (w) {
            bool was_vis = w->visible;
            bool new_vis = (cmd != 0u);
            w->visible = new_vis;
            if (new_vis) w->style |= 0x10000000u;
            else w->style &= ~0x10000000u;
            if (new_vis != was_vis) {
                wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0018u, new_vis ? 1u : 0u, 0u); // WM_SHOWWINDOW
            }
            if (w->visible) {
                mark_window_and_parent_dirty(p, w, false);
            } else if (was_vis) {
                w->btn_pressed = false;
                if (w->is_dialog) purge_stale_mouse_msgs(p);
                mark_window_and_parent_dirty(p, w, true);
            }
        }
        wa_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "UpdateWindow")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        if (w && w->visible) {
            paint_window_tree(p, w->hwnd);
            if (p->fb_dirty) wa_present_framebuffer(p);
        }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "InvalidateRect")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        if (w) {
            w->needs_paint = true;
            WAWindow* par = w->parent ? find_win(p, w->parent) : NULL;
            if (par) par->needs_paint = true;
        }
        wa_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "ValidateRect")) {
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "MoveWindow")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        if (w) {
            int32_t nx = (int32_t)wa_arg(c, 1), ny = (int32_t)wa_arg(c, 2);
            int32_t nw = (int32_t)wa_arg(c, 3), nh = (int32_t)wa_arg(c, 4);
            bool moved = (nx != w->x || ny != w->y);
            bool sized = (nw != w->w || nh != w->h);
            w->x = nx; w->y = ny; w->w = nw; w->h = nh;
            if (moved) {
                uint32_t lp = ((uint32_t)(ny & 0xffff) << 16) | (uint32_t)(nx & 0xffff);
                wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0003u, 0u, lp); // WM_MOVE
            }
            if (sized) {
                uint32_t lp = ((uint32_t)(nh & 0xffff) << 16) | (uint32_t)(nw & 0xffff);
                wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0005u, 0u, lp); // WM_SIZE
            }
            mark_window_and_parent_dirty(p, w, moved || sized);
        }
        wa_ret(c, 6, 1u);
        return true;
    }
    if (!strcmp(name, "SetWindowPos")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t flags = wa_arg(c, 6);
        if (w) {
            bool moved = false, sized = false, vis_changed = false;
            if (!(flags & 2u)) {
                int32_t nx = (int32_t)wa_arg(c, 2), ny = (int32_t)wa_arg(c, 3);
                if (nx != w->x || ny != w->y) { w->x = nx; w->y = ny; moved = true; }
            }
            if (!(flags & 1u)) {
                int32_t nw = (int32_t)wa_arg(c, 4), nh = (int32_t)wa_arg(c, 5);
                if (nw != w->w || nh != w->h) { w->w = nw; w->h = nh; sized = true; }
            }
            if (flags & 0x40u) { if (!w->visible) vis_changed = true; w->visible = true; w->style |= 0x10000000u; }
            if (flags & 0x80u) { if (w->visible) vis_changed = true; w->visible = false; w->style &= ~0x10000000u; }
            if (vis_changed) {
                wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0018u, w->visible ? 1u : 0u, 0u); // WM_SHOWWINDOW
            }
            if (moved) {
                uint32_t lp = ((uint32_t)(w->y & 0xffff) << 16) | (uint32_t)(w->x & 0xffff);
                wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0003u, 0u, lp); // WM_MOVE
            }
            if (sized) {
                uint32_t lp = ((uint32_t)(w->h & 0xffff) << 16) | (uint32_t)(w->w & 0xffff);
                wa_call_wndproc(p, w->wndproc, w->hwnd, 0x0005u, 0u, lp); // WM_SIZE
            }
            if (moved || sized || vis_changed) {
                mark_window_and_parent_dirty(p, w, true);
            }
        }
        wa_ret(c, 7, 1u);
        return true;
    }
    if (!strcmp(name, "LoadBitmapA")) {
        uint32_t id = wa_arg(c, 1);
        const char* nm = (id >= 0x10000u) ? (const char*)(c->mem + id) : NULL;
        wa_ret(c, 2, wa_load_bitmap_resource(p, nm ? 0u : id, nm));
        return true;
    }
    if (!strcmp(name, "LoadCursorA") || !strcmp(name, "LoadIconA")) { wa_ret(c, 2, 0x91000001u); return true; }
    if (!strcmp(name, "LoadImageA")) {
        uint32_t nm_va = wa_arg(c, 1), type = wa_arg(c, 2), flags = wa_arg(c, 5);
        if (type == 0u) { // IMAGE_BITMAP
            if ((flags & 0x10u) && nm_va >= 0x10000u) { // LR_LOADFROMFILE
                const char* fn = (const char*)(c->mem + nm_va);
                uint32_t hbm = wa_load_bmp_file(p, fn);
                wa_ret(c, 6, hbm);
                return true;
            }
            const char* rn = (nm_va >= 0x10000u) ? (const char*)(c->mem + nm_va) : NULL;
            wa_ret(c, 6, wa_load_bitmap_resource(p, rn ? 0u : nm_va, rn));
            return true;
        }
        wa_ret(c, 6, 0x91000002u);
        return true;
    }
    if (!strcmp(name, "SetCursor")) { wa_ret(c, 1, 0x91000001u); return true; }
    if (!strcmp(name, "ShowCursor")) { wa_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "FlashWindowEx")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "FlashWindow")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SetWindowsHookExA")) {
        uint32_t id_hook = wa_arg(c, 0), lpfn = wa_arg(c, 1);
        if (id_hook == 5u) { // WH_CBT
            p->cbt_hook_proc = lpfn;
            wa_ret(c, 4, 0x92000005u);
            return true;
        }
        wa_ret(c, 4, 0x92000001u);
        return true;
    }
    if (!strcmp(name, "UnhookWindowsHookEx")) {
        if (wa_arg(c, 0) == 0x92000005u) p->cbt_hook_proc = 0u;
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CallNextHookEx")) { wa_ret(c, 4, 0u); return true; }
    if (!strcmp(name, "RegisterWindowMessageA")) {
        static uint32_t next_rm = 0xc000u;
        wa_ret(c, 1, next_rm++);
        return true;
    }
    if (!strcmp(name, "MessageBoxA")) {
        uint32_t txt = wa_arg(c, 1), cap = wa_arg(c, 2);
        fprintf(stderr, "[WA MessageBox] %s: %s\n", cap ? (const char*)(c->mem + cap) : "", txt ? (const char*)(c->mem + txt) : "");
        wa_ret(c, 4, 1u); // IDOK
        return true;
    }
    if (!strcmp(name, "GetDesktopWindow")) { wa_ret(c, 0, 0x00000001u); return true; }
    if (!strcmp(name, "GetActiveWindow") || !strcmp(name, "GetForegroundWindow")) { wa_ret(c, 0, p->main_hwnd); return true; }
    if (!strcmp(name, "SetFocus")) {
        uint32_t prev = p->focus_hwnd;
        update_focus_and_ime(p, wa_arg(c, 0), false);
        wa_ret(c, 1, prev); return true;
    }
    if (!strcmp(name, "SetActiveWindow") || !strcmp(name, "SetForegroundWindow") || !strcmp(name, "BringWindowToTop")) {
        wa_ret(c, 1, p->main_hwnd); return true;
    }
    if (!strcmp(name, "GetFocus")) { wa_ret(c, 0, p->focus_hwnd ? p->focus_hwnd : p->main_hwnd); return true; }
    if (!strcmp(name, "GetCapture")) { wa_ret(c, 0, p->capture_hwnd); return true; }
    if (!strcmp(name, "SetCapture")) { uint32_t prev = p->capture_hwnd; p->capture_hwnd = wa_arg(c, 0); wa_ret(c, 1, prev); return true; }
    if (!strcmp(name, "ReleaseCapture")) { p->capture_hwnd = 0; wa_ret(c, 0, 1u); return true; }
    if (!strcmp(name, "GetParent")) { WAWindow* w = find_win(p, wa_arg(c, 0)); wa_ret(c, 1, w ? w->parent : 0u); return true; }
    if (!strcmp(name, "SetParent")) { WAWindow* w = find_win(p, wa_arg(c, 0)); uint32_t pr = w ? w->parent : 0u; if (w) w->parent = wa_arg(c, 1); wa_ret(c, 2, pr); return true; }
    if (!strcmp(name, "IsWindow")) { wa_ret(c, 1, find_win(p, wa_arg(c, 0)) ? 1u : 0u); return true; }
    if (!strcmp(name, "IsWindowVisible")) { WAWindow* w = find_win(p, wa_arg(c, 0)); wa_ret(c, 1, (w && w->visible) ? 1u : 0u); return true; }
    if (!strcmp(name, "IsWindowEnabled")) { WAWindow* w = find_win(p, wa_arg(c, 0)); wa_ret(c, 1, (w && w->enabled) ? 1u : 0u); return true; }
    if (!strcmp(name, "EnableWindow")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t en = wa_arg(c, 1);
        uint32_t prev_disabled = 0u;
        if (w) {
            prev_disabled = w->enabled ? 0u : 1u;
            bool changed = (w->enabled != (en != 0));
            w->enabled = (en != 0);
            if (en) {
                w->style &= ~0x08000000u;
            } else {
                w->style |= 0x08000000u;
                w->btn_pressed = false;
                release_capture_if_window_or_child(p, w->hwnd);
            }
            if (changed) {
                wa_call_wndproc(p, w->wndproc, w->hwnd, 0x000au, en ? 1u : 0u, 0u); // WM_ENABLE
                mark_window_and_parent_dirty(p, w, false);
            }
        }
        wa_ret(c, 2, prev_disabled);
        return true;
    }
    if (!strcmp(name, "IsIconic")) { wa_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "IsChild")) {
        uint32_t par = wa_arg(c, 0), cur = wa_arg(c, 1);
        uint32_t ok = 0u;
        for (int depth = 0; depth < 16 && cur; depth++) {
            WAWindow* w = find_win(p, cur);
            if (!w) break;
            if (w->parent == par) { ok = 1u; break; }
            cur = w->parent;
        }
        wa_ret(c, 2, ok);
        return true;
    }
    if (!strcmp(name, "GetDlgCtrlID")) { WAWindow* w = find_win(p, wa_arg(c, 0)); wa_ret(c, 1, w ? w->ctrl_id : 0u); return true; }
    if (!strcmp(name, "GetDlgItem")) {
        uint32_t par = wa_arg(c, 0), id = wa_arg(c, 1), res = 0u;
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) { res = p->windows[i].hwnd; break; }
        }
        wa_ret(c, 2, res);
        return true;
    }
    if (!strcmp(name, "GetWindowTextA")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t buf = wa_arg(c, 1), mx = wa_arg(c, 2);
        uint32_t len = 0u;
        if (w && buf && mx > 0) {
            ((char*)(c->mem + buf))[0] = '\0';
            len = wa_call_wndproc(p, w->wndproc, w->hwnd, 0x000du, mx, buf); // WM_GETTEXT
            if (len == 0u && w->text[0] != '\0') {
                snprintf((char*)(c->mem + buf), mx, "%s", w->text);
                len = (uint32_t)strlen((const char*)(c->mem + buf));
            }
        }
        wa_ret(c, 3, len);
        return true;
    }
    if (!strcmp(name, "GetWindowTextLengthA")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t len = 0u;
        if (w) {
            len = wa_call_wndproc(p, w->wndproc, w->hwnd, 0x000eu, 0u, 0u); // WM_GETTEXTLENGTH
            if (len == 0u && w->text[0] != '\0') len = (uint32_t)strlen(w->text);
        }
        wa_ret(c, 1, len);
        return true;
    }
    if (!strcmp(name, "SetWindowTextA")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        send_set_window_text(p, w, wa_arg(c, 1));
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetClassNameA")) {
        WAWindow* w = find_win(p, wa_arg(c, 0)); uint32_t buf = wa_arg(c, 1), mx = wa_arg(c, 2);
        if (w && buf && mx > 0) { snprintf((char*)(c->mem + buf), mx, "%s", w->class_name); wa_ret(c, 3, (uint32_t)strlen((const char*)(c->mem + buf))); return true; }
        wa_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "GetWindowThreadProcessId")) {
        uint32_t pid_va = wa_arg(c, 1);
        if (pid_va) mem_wr32(c->mem, pid_va, 0x1000u);
        wa_ret(c, 2, 0x1004u);
        return true;
    }
    if (!strcmp(name, "GetCursorPos")) {
        uint32_t pt = wa_arg(c, 0);
        if (pt) { mem_wr32(c->mem, pt, (uint32_t)p->mouse_x); mem_wr32(c->mem, pt + 4u, (uint32_t)p->mouse_y); }
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "SetCursorPos")) { p->mouse_x = (int32_t)wa_arg(c, 0); p->mouse_y = (int32_t)wa_arg(c, 1); wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetKeyState") || !strcmp(name, "GetAsyncKeyState")) {
        uint32_t vk = wa_arg(c, 0) & 0xffu;
        wa_ret(c, 1, (p->key_state[vk] & 0x80u) ? 0x8000u : 0u);
        return true;
    }
    if (!strcmp(name, "GetKeyboardState")) {
        uint32_t dst = wa_arg(c, 0);
        if (dst) memcpy(c->mem + dst, p->key_state, 256);
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "SetKeyboardState")) {
        uint32_t src = wa_arg(c, 0);
        if (src) memcpy(p->key_state, c->mem + src, 256);
        wa_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetKeyboardLayout")) { wa_ret(c, 1, 0x04090409u); return true; }
    if (!strcmp(name, "MapVirtualKeyA")) { wa_ret(c, 2, wa_arg(c, 0)); return true; }
    if (!strcmp(name, "VkKeyScanA")) { wa_ret(c, 1, wa_arg(c, 0) & 0xffu); return true; }
    if (!strcmp(name, "ClientToScreen") || !strcmp(name, "ScreenToClient")) {
        uint32_t hwnd = wa_arg(c, 0), pt = wa_arg(c, 1);
        if (pt) {
            int32_t ox = 0, oy = 0;
            wa_ui_get_window_origin(p, hwnd, &ox, &oy);
            int32_t px = (int32_t)mem_rd32(c->mem, pt);
            int32_t py = (int32_t)mem_rd32(c->mem, pt + 4u);
            if (!strcmp(name, "ClientToScreen")) { px += ox; py += oy; }
            else { px -= ox; py -= oy; }
            mem_wr32(c->mem, pt, (uint32_t)px);
            mem_wr32(c->mem, pt + 4u, (uint32_t)py);
        }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetTimer")) {
        uint32_t hwnd = wa_arg(c, 0), id = wa_arg(c, 1), elapse = wa_arg(c, 2), cb = wa_arg(c, 3);
        if (!id) id = 1u;
        int slot = -1;
        for (int i = 0; i < WA_MAX_TIMERS; i++) {
            if (p->timers[i].active && p->timers[i].hwnd == hwnd && p->timers[i].id == id) { slot = i; break; }
            if (!p->timers[i].active && slot < 0) slot = i;
        }
        if (slot >= 0) {
            p->timers[slot].active = true;
            p->timers[slot].hwnd = hwnd;
            p->timers[slot].id = id;
            p->timers[slot].period_ms = elapse ? elapse : 16u;
            p->timers[slot].next_fire_ms = wa_now_ms(p) + p->timers[slot].period_ms;
            p->timers[slot].callback = cb;
        }
        wa_ret(c, 4, id);
        return true;
    }
    if (!strcmp(name, "KillTimer")) {
        uint32_t hwnd = wa_arg(c, 0), id = wa_arg(c, 1);
        for (int i = 0; i < WA_MAX_TIMERS; i++) {
            if (p->timers[i].active && p->timers[i].hwnd == hwnd && p->timers[i].id == id) {
                p->timers[i].active = false;
            }
        }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "EnumDisplaySettingsA")) {
        uint32_t idx = wa_arg(c, 1), dm = wa_arg(c, 2);
        static const uint32_t modes[][2] = {{640, 480}, {800, 600}, {1024, 576}, {1024, 768}, {1280, 720}};
        uint32_t nmodes = (uint32_t)(sizeof(modes) / sizeof(modes[0]));
        if (idx == 0xffffffffu || idx == 0xfffffffeu) idx = 1u;
        if (idx >= nmodes) { wa_ret(c, 3, 0u); return true; }
        if (dm) {
            mem_wr16(c->mem, dm + 36u, 156u); // dmSize
            mem_wr32(c->mem, dm + 40u, 0x001c0000u);
            mem_wr32(c->mem, dm + 104u, 32u); // dmBitsPerPel
            mem_wr32(c->mem, dm + 108u, modes[idx][0]);
            mem_wr32(c->mem, dm + 112u, modes[idx][1]);
            mem_wr32(c->mem, dm + 120u, 60u);
        }
        wa_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "ChangeDisplaySettingsA")) { wa_ret(c, 2, 0u); return true; } // DISP_CHANGE_SUCCESSFUL
    if (!strcmp(name, "FindWindowA")) { wa_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "FindWindowExA")) { wa_ret(c, 4, 0u); return true; }
    if (!strcmp(name, "OpenInputDesktop")) { wa_ret(c, 3, 0x93000001u); return true; }
    if (!strcmp(name, "CloseDesktop")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "SystemParametersInfoA")) { wa_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "CharUpperA")) {
        uint32_t s = wa_arg(c, 0);
        if (s < 0x10000u) { wa_ret(c, 1, (uint32_t)toupper((int)(s & 0xffu))); return true; }
        for (char* q = (char*)(c->mem + s); *q; q++) *q = (char)toupper((unsigned char)*q);
        wa_ret(c, 1, s);
        return true;
    }
    if (!strcmp(name, "AdjustWindowRect") || !strcmp(name, "AdjustWindowRectEx")) {
        wa_ret(c, !strcmp(name, "AdjustWindowRect") ? 3 : 4, 1u); return true;
    }
    if (!strcmp(name, "SetRect")) {
        uint32_t r = wa_arg(c, 0);
        if (r) { mem_wr32(c->mem, r, wa_arg(c, 1)); mem_wr32(c->mem, r + 4, wa_arg(c, 2)); mem_wr32(c->mem, r + 8, wa_arg(c, 3)); mem_wr32(c->mem, r + 12, wa_arg(c, 4)); }
        wa_ret(c, 5, 1u); return true;
    }
    if (!strcmp(name, "CopyRect")) { memcpy(c->mem + wa_arg(c, 0), c->mem + wa_arg(c, 1), 16); wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SetRectEmpty")) { memset(c->mem + wa_arg(c, 0), 0, 16); wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "EqualRect")) { wa_ret(c, 2, memcmp(c->mem + wa_arg(c, 0), c->mem + wa_arg(c, 1), 16) == 0 ? 1u : 0u); return true; }
    if (!strcmp(name, "PtInRect")) {
        uint32_t r = wa_arg(c, 0); int32_t x = (int32_t)wa_arg(c, 1), y = (int32_t)wa_arg(c, 2);
        int32_t l = (int32_t)mem_rd32(c->mem, r), t = (int32_t)mem_rd32(c->mem, r + 4), ri = (int32_t)mem_rd32(c->mem, r + 8), b = (int32_t)mem_rd32(c->mem, r + 12);
        wa_ret(c, 3, (x >= l && x < ri && y >= t && y < b) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "OffsetRect")) {
        uint32_t r = wa_arg(c, 0); int32_t dx = (int32_t)wa_arg(c, 1), dy = (int32_t)wa_arg(c, 2);
        mem_wr32(c->mem, r, (uint32_t)((int32_t)mem_rd32(c->mem, r) + dx));
        mem_wr32(c->mem, r + 4, (uint32_t)((int32_t)mem_rd32(c->mem, r + 4) + dy));
        mem_wr32(c->mem, r + 8, (uint32_t)((int32_t)mem_rd32(c->mem, r + 8) + dx));
        mem_wr32(c->mem, r + 12, (uint32_t)((int32_t)mem_rd32(c->mem, r + 12) + dy));
        wa_ret(c, 3, 1u); return true;
    }
    if (!strcmp(name, "InflateRect")) {
        uint32_t r = wa_arg(c, 0); int32_t dx = (int32_t)wa_arg(c, 1), dy = (int32_t)wa_arg(c, 2);
        mem_wr32(c->mem, r, (uint32_t)((int32_t)mem_rd32(c->mem, r) - dx));
        mem_wr32(c->mem, r + 4, (uint32_t)((int32_t)mem_rd32(c->mem, r + 4) - dy));
        mem_wr32(c->mem, r + 8, (uint32_t)((int32_t)mem_rd32(c->mem, r + 8) + dx));
        mem_wr32(c->mem, r + 12, (uint32_t)((int32_t)mem_rd32(c->mem, r + 12) + dy));
        wa_ret(c, 3, 1u); return true;
    }
    if (!strcmp(name, "GetTopWindow")) {
        uint32_t par = wa_arg(c, 0), found = 0u;
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par) { found = p->windows[i].hwnd; break; }
        }
        wa_ret(c, 1, found);
        return true;
    }
    if (!strcmp(name, "GetWindow")) {
        uint32_t hwnd = wa_arg(c, 0), cmd = wa_arg(c, 1), found = 0u;
        WAWindow* w = find_win(p, hwnd);
        if (w) {
            if (cmd == 5u) { // GW_CHILD
                for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                    if (p->windows[i].used && p->windows[i].parent == hwnd) { found = p->windows[i].hwnd; break; }
                }
            } else if (cmd == 4u) { // GW_OWNER
                found = w->parent;
            } else if (cmd == 0u || cmd == 1u) { // GW_HWNDFIRST / GW_HWNDLAST
                for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                    if (p->windows[i].used && p->windows[i].parent == w->parent) {
                        found = p->windows[i].hwnd;
                        if (cmd == 0u) break;
                    }
                }
            } else if (cmd == 2u) { // GW_HWNDNEXT
                bool seen = false;
                for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                    if (!p->windows[i].used || p->windows[i].parent != w->parent) continue;
                    if (seen) { found = p->windows[i].hwnd; break; }
                    if (p->windows[i].hwnd == hwnd) seen = true;
                }
            } else if (cmd == 3u) { // GW_HWNDPREV
                uint32_t prev = 0u;
                for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                    if (!p->windows[i].used || p->windows[i].parent != w->parent) continue;
                    if (p->windows[i].hwnd == hwnd) { found = prev; break; }
                    prev = p->windows[i].hwnd;
                }
            }
        }
        wa_ret(c, 2, found);
        return true;
    }
    if (!strcmp(name, "GetMenu") || !strcmp(name, "GetSubMenu") || !strcmp(name, "GetLastActivePopup")) {
        wa_ret(c, !strcmp(name, "GetSubMenu") ? 2 : 1, 0u); return true;
    }
    if (!strcmp(name, "GetMenuItemCount") || !strcmp(name, "GetMenuItemID") || !strcmp(name, "GetMenuState")) {
        wa_ret(c, !strcmp(name, "GetMenuItemCount") ? 1 : (!strcmp(name, "GetMenuItemID") ? 2 : 3), 0u); return true;
    }
    if (!strcmp(name, "GetMenuCheckMarkDimensions")) { wa_ret(c, 0, 0x000d000du); return true; }
    if (!strcmp(name, "DestroyMenu") || !strcmp(name, "DestroyIcon") || !strcmp(name, "ClipCursor") || !strcmp(name, "LockWindowUpdate")) {
        wa_ret(c, 1, 1u); return true;
    }
    if (!strcmp(name, "GetQueueStatus")) { wa_ret(c, 1, p->msg_count ? 0x00ffu : 0u); return true; }
    if (!strcmp(name, "GetMessageTime")) { wa_ret(c, 0, wa_now_ms(p)); return true; }
    if (!strcmp(name, "GetMessagePos")) { wa_ret(c, 0, ((uint32_t)(p->mouse_y & 0xffff) << 16) | (uint32_t)(p->mouse_x & 0xffff)); return true; }
    if (!strcmp(name, "DrawTextA") || !strcmp(name, "DrawTextExA")) { wa_ret(c, !strcmp(name, "DrawTextA") ? 5 : 6, 14u); return true; }
    if (!strcmp(name, "MessageBeep")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "GetWindowPlacement") || !strcmp(name, "SetWindowPlacement")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "FlashWindow")) { wa_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "RegisterClipboardFormatA")) {
        static uint32_t next_cf = 0xc200u;
        wa_ret(c, 1, next_cf++);
        return true;
    }
    if (!strcmp(name, "OpenClipboard") || !strcmp(name, "CloseClipboard") || !strcmp(name, "EmptyClipboard") ||
        !strcmp(name, "IsClipboardFormatAvailable") || !strcmp(name, "GetClipboardData")) {
        wa_ret(c, (!strcmp(name, "CloseClipboard") || !strcmp(name, "EmptyClipboard")) ? 0 : 1, 0u);
        return true;
    }
    if (!strcmp(name, "SetClipboardData")) { wa_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "GetClassLongA")) { wa_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "CheckMenuItem") || !strcmp(name, "EnableMenuItem")) { wa_ret(c, 3, 0u); return true; }
    if (!strcmp(name, "ModifyMenuA") || !strcmp(name, "SetMenuItemBitmaps")) { wa_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "CreateIconIndirect")) { wa_ret(c, 1, 0x91000003u); return true; }
    if (!strcmp(name, "IntersectRect")) {
        uint32_t d = wa_arg(c, 0), a = wa_arg(c, 1), b = wa_arg(c, 2);
        int32_t l = (int32_t)mem_rd32(c->mem, a), t = (int32_t)mem_rd32(c->mem, a + 4);
        int32_t r = (int32_t)mem_rd32(c->mem, a + 8), bt = (int32_t)mem_rd32(c->mem, a + 12);
        int32_t l2 = (int32_t)mem_rd32(c->mem, b), t2 = (int32_t)mem_rd32(c->mem, b + 4);
        int32_t r2 = (int32_t)mem_rd32(c->mem, b + 8), bt2 = (int32_t)mem_rd32(c->mem, b + 12);
        if (l2 > l) l = l2;
        if (t2 > t) t = t2;
        if (r2 < r) r = r2;
        if (bt2 < bt) bt = bt2;
        if (l < r && t < bt) {
            mem_wr32(c->mem, d, (uint32_t)l); mem_wr32(c->mem, d + 4, (uint32_t)t);
            mem_wr32(c->mem, d + 8, (uint32_t)r); mem_wr32(c->mem, d + 12, (uint32_t)bt);
            wa_ret(c, 3, 1u);
        } else {
            memset(c->mem + d, 0, 16);
            wa_ret(c, 3, 0u);
        }
        return true;
    }
    if (!strcmp(name, "SubtractRect")) {
        uint32_t d = wa_arg(c, 0), a = wa_arg(c, 1), b = wa_arg(c, 2);
        int32_t l1 = (int32_t)mem_rd32(c->mem, a), t1 = (int32_t)mem_rd32(c->mem, a + 4);
        int32_t r1 = (int32_t)mem_rd32(c->mem, a + 8), b1 = (int32_t)mem_rd32(c->mem, a + 12);
        int32_t l2 = (int32_t)mem_rd32(c->mem, b), t2 = (int32_t)mem_rd32(c->mem, b + 4);
        int32_t r2 = (int32_t)mem_rd32(c->mem, b + 8), b2 = (int32_t)mem_rd32(c->mem, b + 12);
        if (l2 <= l1 && r2 >= r1) {
            if (t2 <= t1 && b2 > t1) t1 = b2;
            else if (b2 >= b1 && t2 < b1) b1 = t2;
        }
        if (t2 <= t1 && b2 >= b1) {
            if (l2 <= l1 && r2 > l1) l1 = r2;
            else if (r2 >= r1 && l2 < r1) r1 = l2;
        }
        if (l1 < r1 && t1 < b1) {
            mem_wr32(c->mem, d, (uint32_t)l1); mem_wr32(c->mem, d + 4, (uint32_t)t1);
            mem_wr32(c->mem, d + 8, (uint32_t)r1); mem_wr32(c->mem, d + 12, (uint32_t)b1);
            wa_ret(c, 3, 1u);
        } else {
            memset(c->mem + d, 0, 16);
            wa_ret(c, 3, 0u);
        }
        return true;
    }
    if (!strcmp(name, "MapWindowPoints")) {
        uint32_t hfrom = wa_arg(c, 0), hto = wa_arg(c, 1), pts = wa_arg(c, 2), cnt = wa_arg(c, 3);
        int32_t fx = 0, fy = 0, tx = 0, ty = 0;
        if (hfrom) wa_ui_get_window_origin(p, hfrom, &fx, &fy);
        if (hto) wa_ui_get_window_origin(p, hto, &tx, &ty);
        int32_t dx = fx - tx, dy = fy - ty;
        for (uint32_t i = 0; i < cnt && pts; i++) {
            int32_t x = (int32_t)mem_rd32(c->mem, pts + i * 8u) + dx;
            int32_t y = (int32_t)mem_rd32(c->mem, pts + i * 8u + 4u) + dy;
            mem_wr32(c->mem, pts + i * 8u, (uint32_t)x);
            mem_wr32(c->mem, pts + i * 8u + 4u, (uint32_t)y);
        }
        wa_ret(c, 4, ((uint32_t)(dy & 0xffff) << 16) | (uint32_t)(dx & 0xffff));
        return true;
    }
    if (!strcmp(name, "WindowFromPoint")) {
        int32_t x = (int32_t)wa_arg(c, 0), y = (int32_t)wa_arg(c, 1);
        uint32_t found = hit_test_window_at(p, x, y, false);
        wa_ret(c, 2, found);
        return true;
    }
    if (!strcmp(name, "ChildWindowFromPointEx")) {
        uint32_t par = wa_arg(c, 0);
        int32_t x = (int32_t)wa_arg(c, 1), y = (int32_t)wa_arg(c, 2);
        uint32_t flags = wa_arg(c, 3);
        uint32_t found = par;
        for (int i = WA_MAX_WINDOWS - 1; i >= 0; i--) {
            WAWindow* w = &p->windows[i];
            if (!w->used || w->parent != par) continue;
            if ((flags & 1u) && !w->visible) continue;
            if ((flags & 2u) && !w->enabled) continue;
            if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) { found = w->hwnd; break; }
        }
        wa_ret(c, 4, found);
        return true;
    }
    if (!strcmp(name, "MapDialogRect")) { wa_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "IsDialogMessageA")) {
        uint32_t hdlg = wa_arg(c, 0), lpmsg = wa_arg(c, 1);
        WAWindow* dw = find_win(p, hdlg);
        if (dw && dw->visible && lpmsg) {
            uint32_t m_msg = mem_rd32(c->mem, lpmsg + 4u);
            uint32_t m_wp = mem_rd32(c->mem, lpmsg + 8u);
            if (m_msg == 0x0100u && m_wp == 0x1bu) { // WM_KEYDOWN(VK_ESCAPE)
                wa_call_wndproc(p, dw->wndproc, hdlg, 0x0111u, 2u, 0u); // IDCANCEL
                wa_ret(c, 2, 1u);
                return true;
            }
            if (m_msg == 0x0100u && m_wp == 0x0du) { // WM_KEYDOWN(VK_RETURN) -> WM_COMMAND(IDOK=1)
                WAWindow* fw = p->focus_hwnd ? find_win(p, p->focus_hwnd) : NULL;
                if (!fw || fw->ctrl_kind != WA_CTRL_EDIT) {
                    wa_call_wndproc(p, dw->wndproc, hdlg, 0x0111u, 1u, 0u);
                    wa_ret(c, 2, 1u);
                    return true;
                }
            }
        }
        wa_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "GetNextDlgTabItem")) { wa_ret(c, 3, wa_arg(c, 1)); return true; }
    if (!strcmp(name, "SendDlgItemMessageA")) {
        uint32_t par = wa_arg(c, 0), id = wa_arg(c, 1), msg = wa_arg(c, 2), wp = wa_arg(c, 3), lp = wa_arg(c, 4);
        uint32_t res = 0u;
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                res = wa_call_wndproc(p, p->windows[i].wndproc, p->windows[i].hwnd, msg, wp, lp);
                break;
            }
        }
        wa_ret(c, 5, res);
        return true;
    }
    if (!strcmp(name, "IsDlgButtonChecked")) {
        uint32_t par = wa_arg(c, 0), id = wa_arg(c, 1), res = 0u;
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                res = p->windows[i].btn_check_state;
                break;
            }
        }
        wa_ret(c, 2, res);
        return true;
    }
    if (!strcmp(name, "GetDlgItemTextA")) {
        uint32_t par = wa_arg(c, 0), id = wa_arg(c, 1), dst = wa_arg(c, 2), mx = wa_arg(c, 3);
        uint32_t len = 0u;
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            WAWindow* ch = &p->windows[i];
            if (ch->used && ch->parent == par && ch->ctrl_id == id) {
                if (dst && mx > 0) {
                    ((char*)(c->mem + dst))[0] = '\0';
                    len = wa_call_wndproc(p, ch->wndproc, ch->hwnd, 0x000du, mx, dst);
                    if (len == 0u && ch->text[0] != '\0') {
                        snprintf((char*)(c->mem + dst), mx, "%s", ch->text);
                        len = (uint32_t)strlen((const char*)(c->mem + dst));
                    }
                }
                break;
            }
        }
        wa_ret(c, 4, len);
        return true;
    }
    if (!strcmp(name, "SetDlgItemTextA")) {
        uint32_t par = wa_arg(c, 0), id = wa_arg(c, 1), src = wa_arg(c, 2);
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                send_set_window_text(p, &p->windows[i], src);
                break;
            }
        }
        wa_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "GetDlgItemInt")) {
        uint32_t par = wa_arg(c, 0), id = wa_arg(c, 1), ok_va = wa_arg(c, 2);
        int val = 0; bool ok = false;
        for (int i = 0; i < WA_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                val = atoi(p->windows[i].text); ok = true; break;
            }
        }
        if (ok_va) mem_wr32(c->mem, ok_va, ok ? 1u : 0u);
        wa_ret(c, 4, (uint32_t)val);
        return true;
    }
    if (!strcmp(name, "EndDialog")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        if (w) { w->dialog_ended = true; w->dialog_result = (int32_t)wa_arg(c, 1); }
        purge_stale_mouse_msgs(p);
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GrayStringA")) { wa_ret(c, 9, 1u); return true; }
    if (!strcmp(name, "TabbedTextOutA")) { wa_ret(c, 8, 0x000e0040u); return true; }
    if (!strcmp(name, "WinHelpA")) { wa_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "mouse_event")) { wa_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "SetProcessDPIAware")) { wa_ret(c, 0, 1u); return true; }
    if (!strcmp(name, "AllowSetForegroundWindow")) { wa_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "SetLayeredWindowAttributes")) { wa_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "NotifyWinEvent")) { wa_ret(c, 4, 0u); return true; }
    if (!strcmp(name, "GetMonitorInfoA")) {
        uint32_t lpmi = wa_arg(c, 1);
        if (lpmi) {
            // MONITORINFO: cbSize(0), rcMonitor(4..16), rcWork(20..32), dwFlags(36)
            mem_wr32(c->mem, lpmi + 4u, 0u);
            mem_wr32(c->mem, lpmi + 8u, 0u);
            mem_wr32(c->mem, lpmi + 12u, 1280u);
            mem_wr32(c->mem, lpmi + 16u, 720u);
            mem_wr32(c->mem, lpmi + 20u, 0u);
            mem_wr32(c->mem, lpmi + 24u, 0u);
            mem_wr32(c->mem, lpmi + 28u, 1280u);
            mem_wr32(c->mem, lpmi + 32u, 720u);
            mem_wr32(c->mem, lpmi + 36u, 1u); // MONITORINFOF_PRIMARY
        }
        wa_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetScrollInfo")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t lpsi = wa_arg(c, 2), redraw = wa_arg(c, 3);
        if (w && lpsi) {
            uint32_t mask = mem_rd32(c->mem, lpsi + 4u);
            if (mask & 1u) { w->sb_min = (int32_t)mem_rd32(c->mem, lpsi + 8u); w->sb_max = (int32_t)mem_rd32(c->mem, lpsi + 12u); }
            if (mask & 2u) w->sb_page = (int32_t)mem_rd32(c->mem, lpsi + 16u);
            if (mask & 4u) w->sb_pos = (int32_t)mem_rd32(c->mem, lpsi + 20u);
            if (redraw) w->needs_paint = true;
        }
        wa_ret(c, 4, w ? (uint32_t)w->sb_pos : 0u);
        return true;
    }
    if (!strcmp(name, "GetScrollInfo")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t lpsi = wa_arg(c, 2);
        if (w && lpsi) {
            mem_wr32(c->mem, lpsi + 8u, (uint32_t)w->sb_min);
            mem_wr32(c->mem, lpsi + 12u, (uint32_t)w->sb_max);
            mem_wr32(c->mem, lpsi + 16u, (uint32_t)w->sb_page);
            mem_wr32(c->mem, lpsi + 20u, (uint32_t)w->sb_pos);
            mem_wr32(c->mem, lpsi + 24u, (uint32_t)w->sb_pos);
        }
        wa_ret(c, 3, w ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "SetScrollPos")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        int32_t old = w ? w->sb_pos : 0;
        if (w) { w->sb_pos = (int32_t)wa_arg(c, 2); if (wa_arg(c, 3)) w->needs_paint = true; }
        wa_ret(c, 4, (uint32_t)old);
        return true;
    }
    if (!strcmp(name, "GetScrollPos")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        wa_ret(c, 2, w ? (uint32_t)w->sb_pos : 0u);
        return true;
    }
    if (!strcmp(name, "SetScrollRange")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        if (w) { w->sb_min = (int32_t)wa_arg(c, 2); w->sb_max = (int32_t)wa_arg(c, 3); if (wa_arg(c, 4)) w->needs_paint = true; }
        wa_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "GetScrollRange")) {
        WAWindow* w = find_win(p, wa_arg(c, 0));
        uint32_t pmin = wa_arg(c, 2), pmax = wa_arg(c, 3);
        if (w) {
            if (pmin) mem_wr32(c->mem, pmin, (uint32_t)w->sb_min);
            if (pmax) mem_wr32(c->mem, pmax, (uint32_t)w->sb_max);
        }
        wa_ret(c, 4, w ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "CreateDialogParamA") || !strcmp(name, "CreateDialogIndirectParamA") || !strcmp(name, "DialogBoxParamA")) {
        bool indirect = !strcmp(name, "CreateDialogIndirectParamA");
        bool modal = !strcmp(name, "DialogBoxParamA");
        uint32_t tmpl_arg = wa_arg(c, 1), parent = wa_arg(c, 2), dlgproc = wa_arg(c, 3), init_lp = wa_arg(c, 4);
        uint32_t tmpl_va = 0, tmpl_sz = 0;
        if (indirect) {
            tmpl_va = tmpl_arg;
            tmpl_sz = 65536u;
        } else {
            const char* rn = (tmpl_arg >= 0x10000u) ? (const char*)(c->mem + tmpl_arg) : NULL;
            wa_find_resource(p, 5u, NULL, rn ? 0u : tmpl_arg, rn, &tmpl_va, &tmpl_sz); // RT_DIALOG = 5
        }
        if (!tmpl_va) { wa_ret(c, 5, modal ? UINT32_MAX : 0u); return true; }

        // Parse DLGTEMPLATE or DLGTEMPLATEEX
        uint32_t off = tmpl_va;
        bool ex = (mem_rd16(c->mem, off) == 1u && mem_rd16(c->mem, off + 2u) == 0xffffu);
        uint32_t style = 0, exstyle = 0;
        uint16_t cdit = 0;
        int16_t dx = 0, dy = 0, dcx = 640, dcy = 480;
        if (ex) {
            exstyle = mem_rd32(c->mem, off + 8u);
            style = mem_rd32(c->mem, off + 12u);
            cdit = mem_rd16(c->mem, off + 16u);
            dx = (int16_t)mem_rd16(c->mem, off + 18u);
            dy = (int16_t)mem_rd16(c->mem, off + 20u);
            dcx = (int16_t)mem_rd16(c->mem, off + 22u);
            dcy = (int16_t)mem_rd16(c->mem, off + 24u);
            off += 26u;
        } else {
            style = mem_rd32(c->mem, off + 0u);
            exstyle = mem_rd32(c->mem, off + 4u);
            cdit = mem_rd16(c->mem, off + 8u);
            dx = (int16_t)mem_rd16(c->mem, off + 10u);
            dy = (int16_t)mem_rd16(c->mem, off + 12u);
            dcx = (int16_t)mem_rd16(c->mem, off + 14u);
            dcy = (int16_t)mem_rd16(c->mem, off + 16u);
            off += 18u;
        }
        // Skip menu, class, read title
        for (int field = 0; field < 2; field++) {
            uint16_t v = mem_rd16(c->mem, off);
            if (v == 0u) off += 2u;
            else if (v == 0xffffu) off += 4u;
            else { while (mem_rd16(c->mem, off)) off += 2u; off += 2u; }
        }
        char dlg_title[128]; size_t ti = 0;
        while (mem_rd16(c->mem, off)) {
            uint16_t ch = mem_rd16(c->mem, off); off += 2u;
            if (ti + 1 < sizeof(dlg_title)) dlg_title[ti++] = (char)(ch & 0xffu);
        }
        dlg_title[ti] = '\0'; off += 2u;
        if (style & 0x40u) { // DS_SETFONT
            off += ex ? 6u : 2u;
            while (mem_rd16(c->mem, off)) off += 2u;
            off += 2u;
        }
        if (dcx > 0 && dcy > 0 && dcx < 600 && dcy < 440 && dx == 0 && dy == 0) {
            dx = (int16_t)((640 - dcx) / 2);
            dy = (int16_t)((480 - dcy) / 2);
        }
        printf("[WA Dialog] Creating %s dialog (id=%u, %dx%d @ %d,%d, controls=%u, title='%s')\n",
               modal ? "modal" : "modeless", tmpl_arg < 0x10000u ? tmpl_arg : 0u, dcx, dcy, dx, dy, cdit, dlg_title);
        fflush(stdout);

        uint32_t hdlg = create_window_internal(p, "#32770", dlg_title, style, exstyle, dx, dy, dcx, dcy, parent, 0, init_lp, true, dlgproc);
        // Instantiate all child controls
        for (uint16_t i = 0; i < cdit; i++) {
            off = (off + 3u) & ~3u;
            uint32_t cstyle = 0, cex = 0, cid = 0;
            int16_t cx = 0, cy = 0, cw = 0, ch = 0;
            if (ex) {
                cex = mem_rd32(c->mem, off + 4u);
                cstyle = mem_rd32(c->mem, off + 8u);
                cx = (int16_t)mem_rd16(c->mem, off + 12u);
                cy = (int16_t)mem_rd16(c->mem, off + 14u);
                cw = (int16_t)mem_rd16(c->mem, off + 16u);
                ch = (int16_t)mem_rd16(c->mem, off + 18u);
                cid = mem_rd32(c->mem, off + 20u);
                off += 24u;
            } else {
                cstyle = mem_rd32(c->mem, off + 0u);
                cex = mem_rd32(c->mem, off + 4u);
                cx = (int16_t)mem_rd16(c->mem, off + 8u);
                cy = (int16_t)mem_rd16(c->mem, off + 10u);
                cw = (int16_t)mem_rd16(c->mem, off + 12u);
                ch = (int16_t)mem_rd16(c->mem, off + 14u);
                cid = mem_rd16(c->mem, off + 16u);
                off += 18u;
            }
            char ccls[64] = "STATIC";
            uint16_t cv = mem_rd16(c->mem, off);
            if (cv == 0xffffu) {
                uint16_t atom = mem_rd16(c->mem, off + 2u); off += 4u;
                if (atom == 0x80u) strcpy(ccls, "BUTTON");
                else if (atom == 0x81u) strcpy(ccls, "EDIT");
                else if (atom == 0x82u) strcpy(ccls, "STATIC");
                else if (atom == 0x83u) strcpy(ccls, "LISTBOX");
                else if (atom == 0x84u) strcpy(ccls, "SCROLLBAR");
                else if (atom == 0x85u) strcpy(ccls, "COMBOBOX");
            } else if (cv == 0u) {
                off += 2u;
            } else {
                size_t ci = 0;
                while (mem_rd16(c->mem, off)) {
                    uint16_t ch2 = mem_rd16(c->mem, off); off += 2u;
                    if (ci + 1 < sizeof(ccls)) ccls[ci++] = (char)(ch2 & 0xffu);
                }
                ccls[ci] = '\0'; off += 2u;
            }
            char ctxt[128] = "";
            uint16_t tv = mem_rd16(c->mem, off);
            if (tv == 0xffffu) {
                off += 4u;
            } else if (tv == 0u) {
                off += 2u;
            } else {
                size_t cti = 0;
                while (mem_rd16(c->mem, off)) {
                    uint16_t ch2 = mem_rd16(c->mem, off); off += 2u;
                    if (cti + 1 < sizeof(ctxt)) ctxt[cti++] = (char)(ch2 & 0xffu);
                }
                ctxt[cti] = '\0'; off += 2u;
            }
            uint16_t extra_sz = mem_rd16(c->mem, off);
            off += 2u + extra_sz;
            create_window_internal(p, ccls, ctxt, cstyle, cex, cx, cy, cw, ch, hdlg, cid, 0, false, 0);
        }

        // Send WM_INITDIALOG (0x0110)
        WAWindow* dw = find_win(p, hdlg);
        if (dw) {
            wa_call_wndproc(p, dw->wndproc, hdlg, 0x0110u, 0, init_lp);
        }
        if (modal) {
            // Pump until EndDialog or quit
            while (dw && dw->used && !dw->dialog_ended && !p->quit_posted) {
                tick_timers_and_paint(p);
                if (p->msg_count == 0 && p->on_idle) p->on_idle(p);
                if (p->msg_count > 0) {
                    WAMsg m = p->msgs[p->msg_head];
                    p->msg_head = (p->msg_head + 1u) % WA_MAX_MSGS;
                    p->msg_count--;
                    WAWindow* mw = find_win(p, m.hwnd);
                    if (mw) wa_call_wndproc(p, mw->wndproc, m.hwnd, m.msg, m.wparam, m.lparam);
                } else {
                    break;
                }
            }
            int32_t dr = dw ? dw->dialog_result : 0;
            destroy_window_recursive(p, hdlg);
            wa_ret(c, 5, (uint32_t)dr);
            return true;
        }
        wa_ret(c, 5, hdlg);
        return true;
    }
    return false;
}
