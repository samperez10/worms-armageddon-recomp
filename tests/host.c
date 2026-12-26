#include "wa_images.h"
#include "wa_runtime.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static jmp_buf g_exit_jmp;
static unsigned g_idle_ticks = 0;
static const char* g_dump_ppm = NULL;
static bool g_playtest = false;
static bool g_verify_saves = false;
static bool g_test_quit = false;
static bool g_modes_smoke = false;
static bool g_net_loopback = false;
static bool g_lan_host = false;
static bool g_lan_join = false;
static const char* g_lan_join_ip = NULL;
static const char* g_out_dir = NULL;
static uint32_t* g_last_frame = NULL;
static uint32_t g_last_w = 0, g_last_h = 0;

static uint32_t count_bright_pixels(int x0, int y0, int x1, int y1) {
    if (!g_last_frame || g_last_w == 0 || g_last_h == 0) return 0;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_last_w) x1 = (int)g_last_w;
    if (y1 > (int)g_last_h) y1 = (int)g_last_h;
    uint32_t cnt = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            uint32_t px = g_last_frame[(uint32_t)y * g_last_w + (uint32_t)x];
            uint32_t r = (px >> 16) & 0xffu, g = (px >> 8) & 0xffu, b = px & 0xffu;
            if (r + g + b >= 120u) cnt++;
        }
    }
    return cnt;
}

static void write_ppm(const char* path, const uint32_t* argb, uint32_t w, uint32_t h) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint32_t i = 0; i < w * h; i++) {
        uint32_t px = argb[i];
        fputc((int)((px >> 16) & 0xffu), f);
        fputc((int)((px >> 8) & 0xffu), f);
        fputc((int)(px & 0xffu), f);
    }
    fclose(f);
}

static void save_shot(const char* name) {
    if (!g_out_dir || !g_last_frame || !g_last_w || !g_last_h) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_out_dir, name);
    write_ppm(path, g_last_frame, g_last_w, g_last_h);
    printf("[WA Shot] Saved %s (%ux%u)\n", path, g_last_w, g_last_h);
    fflush(stdout);
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* message) {
    uint32_t ret = mem_rd32(ctx->mem, ctx->esp);
    fprintf(stderr, "[WA UNIMPLEMENTED] va=0x%08x esp=0x%08x ret=0x%08x: %s\n",
            va, ctx->esp, ret, message ? message : "(null)");
    exit(2);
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
        ctx->edx = (1u << 0) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26); // FPU, CMOV, MMX, SSE, SSE2
    }
}

static void on_present(WAProcess* p, const uint32_t* rgba, uint32_t w, uint32_t h) {
    uint32_t nonblack = 0;
    for (uint32_t i = 0; i < w * h; i++) if (rgba[i] & 0x00ffffffu) nonblack++;
    if (w != g_last_w || h != g_last_h || !g_last_frame) {
        free(g_last_frame);
        g_last_frame = (uint32_t*)malloc((size_t)w * (size_t)h * 4u);
        g_last_w = w; g_last_h = h;
    }
    memcpy(g_last_frame, rgba, (size_t)w * (size_t)h * 4u);
    if (p->present_count <= 5 || (p->present_count % 25) == 0) {
        printf("[WA Present] frame %llu (%ux%u, nonblack=%u, main_hwnd=0x%08x)\n",
               (unsigned long long)p->present_count, w, h, nonblack, p->main_hwnd);
        fflush(stdout);
    }
    if (g_dump_ppm && nonblack > 1000) {
        write_ppm(g_dump_ppm, rgba, w, h);
    }
}

static bool g_match_started = false;
static unsigned g_match_start_tick = 0;
static uint64_t g_audio_nonzero_samples = 0;
static double g_audio_sum_sq = 0.0;
static uint64_t g_audio_total_samples = 0;

static bool has_visible_ctrl(WAProcess* p, uint32_t ctrl_id) {
    for (int i = 0; i < WA_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].visible && p->windows[i].ctrl_id == ctrl_id) return true;
    }
    return false;
}

static WAWindow* find_visible_ctrl(WAProcess* p, uint32_t ctrl_id) {
    for (int i = WA_MAX_WINDOWS - 1; i >= 0; i--) {
        if (p->windows[i].used && p->windows[i].visible && p->windows[i].ctrl_id == ctrl_id) {
            return &p->windows[i];
        }
    }
    return NULL;
}

static bool get_esc_btn_center(WAProcess* p, uint32_t dlg_off, uint32_t btn_id, int32_t* out_x, int32_t* out_y) {
    uint32_t app = mem_rd32(p->cpu.mem, 0x007a0884u);
    if (app < 0x400000u) return false;
    uint32_t sess = mem_rd32(p->cpu.mem, app + 0xa0u);
    if (sess < 0x400000u) return false;
    uint32_t dlg = mem_rd32(p->cpu.mem, sess + dlg_off);
    if (dlg < 0x400000u) return false;
    int32_t ex = 0, ey = 0, ew = 0, eh = 0;
    if (!wa_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, NULL)) return false;
    for (uint32_t i = 0; i < 8u; i++) {
        uint32_t e = dlg + i * 0x38u;
        uint32_t id = mem_rd32(p->cpu.mem, e + 0x30u);
        uint32_t slider = mem_rd32(p->cpu.mem, e + 0x60u);
        int32_t x0 = (int32_t)mem_rd32(p->cpu.mem, e + 0x40u);
        int32_t y0 = (int32_t)mem_rd32(p->cpu.mem, e + 0x44u);
        int32_t x1 = (int32_t)mem_rd32(p->cpu.mem, e + 0x48u);
        int32_t y1 = (int32_t)mem_rd32(p->cpu.mem, e + 0x4cu);
        if (x1 > x0 && y1 > y0 && slider == 0u && id == btn_id) {
            *out_x = ex + (x0 + x1) / 2;
            *out_y = ey + (y0 + y1) / 2;
            return true;
        }
    }
    return false;
}

static void on_idle(WAProcess* p) {
    if (p->in_peek_message && (g_lan_host || g_lan_join) && g_last_w < 800u) return;
    g_idle_ticks++;
    p->time_offset_ms += 20;
    float mix_buf[882 * 2];
    wa_audio_mix_frames(p, mix_buf, 882);
    for (int i = 0; i < 882 * 2; i++) {
        float s = mix_buf[i];
        if (fabsf(s) > 1e-5f) g_audio_nonzero_samples++;
        g_audio_sum_sq += (double)s * (double)s;
        g_audio_total_samples++;
    }
    if (g_playtest) {
        if (g_idle_ticks == 60) {
            if (!has_visible_ctrl(p, 1753u)) {
                fprintf(stderr, "[WA Playtest] FAIL: Main Menu logo ctrl 1753 should be visible!\n");
                exit(10);
            }
            save_shot("01_mainmenu.ppm");
            printf("[WA Playtest] Clicking Single Player (197, 186)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 197, 186);
        } else if (g_idle_ticks == 62) {
            wa_inject_mouse_button(p, 0, true, 197, 186);
        } else if (g_idle_ticks == 64) {
            wa_inject_mouse_button(p, 0, false, 197, 186);
        } else if (g_idle_ticks == 120) {
            if (has_visible_ctrl(p, 1753u)) {
                fprintf(stderr, "[WA Playtest] FAIL: Main Menu logo ctrl 1753 leaked onto Single Player submenu!\n");
                exit(11);
            }
            save_shot("02_singleplayer.ppm");
            printf("[WA Playtest] Clicking Quickstart (187, 102)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 187, 102);
        } else if (g_idle_ticks == 122) {
            wa_inject_mouse_button(p, 0, true, 187, 102);
        } else if (g_idle_ticks == 124) {
            wa_inject_mouse_button(p, 0, false, 187, 102);
        } else if (g_idle_ticks > 140 && !g_match_started && g_last_w == 800 && g_last_h == 600) {
            uint32_t nb = 0;
            for (uint32_t i = 0; i < g_last_w * g_last_h; i++) if (g_last_frame[i] & 0x00ffffffu) nb++;
            if (nb > 200000) {
                g_match_started = true;
                g_match_start_tick = g_idle_ticks;
                printf("[WA Playtest] MATCH LOADED at tick=%u (nonblack=%u)!\n", g_idle_ticks, nb); fflush(stdout);
                save_shot("03_match_start.ppm");
            }
        }
        if (g_match_started) {
            unsigned dt = g_idle_ticks - g_match_start_tick;
            if (dt == 30) {
                save_shot("04_match_settled.ppm");
                // Walk right!
                wa_inject_key(p, 0x27u, true);
            } else if (dt == 45) {
                wa_inject_key(p, 0x27u, false);
                // Test VK_HOME active-worm camera refocus
                wa_inject_key(p, 0x24u, true);
            } else if (dt == 47) {
                wa_inject_key(p, 0x24u, false);
                wa_inject_key(p, 0x27u, true);
            } else if (dt == 60) {
                wa_inject_key(p, 0x27u, false);
                // Enable Hide Cursor (Android default) and open Weapon Panel (Right-click!)
                p->hide_cursor = true;
                wa_inject_mouse_button(p, 1, true, 400, 300);
            } else if (dt == 62) {
                wa_inject_mouse_button(p, 1, false, 400, 300);
            } else if (dt == 85) {
                WAWeaponPanelInfo wpi;
                if (!wa_ui_get_weapon_panel_info(p, &wpi) || !wpi.open || wpi.panel_w < 120 || wpi.panel_h < 200) {
                    fprintf(stderr, "[WA Playtest] FAIL: Weapon Panel did not open or invalid dims (open=%d %dx%d)!\n",
                            (int)wpi.open, wpi.panel_w, wpi.panel_h);
                    exit(14);
                }
                printf("[WA Playtest] Weapon Panel OPEN: rect=(%d,%d %dx%d) slide=0x%x can_switch_worm=%d\n",
                       wpi.panel_x, wpi.panel_y, wpi.panel_w, wpi.panel_h, wpi.slide_t, (int)wa_ui_can_switch_worm(p));
                fflush(stdout);
                if (wa_ui_can_switch_worm(p)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Quickstart scheme should have Select Worm disabled!\n");
                    exit(18);
                }
                save_shot("05_weapon_panel.ppm");
                // Tap Teleport slot (Row 8 = F8, Col 4 -> panel-local ~(131, 248)) to test Turn-1 cursor targeting!
                int32_t gx = wpi.panel_x + 131;
                int32_t gy = wpi.panel_y + 248;
                wa_inject_mouse_move(p, gx, gy);
                wa_inject_mouse_button(p, 0, true, gx, gy);
            } else if (dt == 88) {
                WAWeaponPanelInfo wpi;
                wa_ui_get_weapon_panel_info(p, &wpi);
                int32_t gx = wpi.panel_x + 131;
                int32_t gy = wpi.panel_y + 248;
                wa_inject_mouse_button(p, 0, false, gx, gy);
            } else if (dt == 104) {
                WAWeaponPanelInfo wpi;
                if (wa_ui_get_weapon_panel_info(p, &wpi) && wpi.open) {
                    fprintf(stderr, "[WA Playtest] FAIL: Clicking Teleport in Weapon Panel did not select/close panel!\n");
                    exit(15);
                }
                if (!wa_ui_is_targeting_mode(p)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Teleport did not enter targeting mode (turn_mgr+0x3d0)!\n");
                    exit(22);
                }
                // Test 1:1 touch camera pan (-100px finger drag -> +100px world camera X)
                uint32_t app = mem_rd32(p->cpu.mem, 0x007a0884u);
                uint32_t sess = mem_rd32(p->cpu.mem, app + 0xa0u);
                uint32_t env = mem_rd32(p->cpu.mem, sess + 0x488u);
                int32_t cam_x0 = (int32_t)mem_rd32(p->cpu.mem, env + 0x8cbcu);
                wa_ui_pan_camera(p, -100, 0);
                int32_t cam_x1 = (int32_t)mem_rd32(p->cpu.mem, env + 0x8cbcu);
                int32_t dcam = (cam_x1 - cam_x0) >> 16;
                printf("[WA Playtest] PASS: Cursor targeting active; 1:1 pan shifted camera X by %d px\n", dcam);
                fflush(stdout);
                if (dcam < 80 || dcam > 120) {
                    fprintf(stderr, "[WA Playtest] FAIL: 1:1 camera pan delta unexpected (%d px, expected ~100)!\n", dcam);
                    exit(23);
                }
            } else if (dt == 106) {
                // Direct 1-tap target placement at screen (520, 260) — must match cam + offset with ZERO camera jump!
                uint32_t app = mem_rd32(p->cpu.mem, 0x007a0884u);
                uint32_t sess = mem_rd32(p->cpu.mem, app + 0xa0u);
                uint32_t env = mem_rd32(p->cpu.mem, sess + 0x488u);
                int32_t cam_x_before = (int32_t)mem_rd32(p->cpu.mem, env + 0x8cbcu);
                int32_t cam_y_before = (int32_t)mem_rd32(p->cpu.mem, env + 0x8cc0u);
                wa_inject_mouse_move(p, 520, 260);
                int32_t tx = (int32_t)mem_rd32(p->cpu.mem, env + 0x7380u);
                int32_t ty = (int32_t)mem_rd32(p->cpu.mem, env + 0x7384u);
                int32_t exp_x = cam_x_before + (520 - 400) * 65536;
                int32_t exp_y = cam_y_before + (260 - 300) * 65536;
                printf("[WA Playtest] 1-tap target=(%d,%d) expected=(%d,%d)\n",
                       tx >> 16, ty >> 16, exp_x >> 16, exp_y >> 16);
                fflush(stdout);
                if (abs((tx - exp_x) >> 16) > 2 || abs((ty - exp_y) >> 16) > 2) {
                    fprintf(stderr, "[WA Playtest] FAIL: 1-tap target did not land at exact tapped world pixel!\n");
                    exit(24);
                }
            } else if (dt == 108) {
                save_shot("05b_targeting.ppm");
                // Tap LMB at (520, 260) to confirm Teleport!
                wa_inject_mouse_button(p, 0, true, 520, 260);
            } else if (dt == 110) {
                wa_inject_mouse_button(p, 0, false, 520, 260);
                wa_ui_refocus_camera(p);
                // Hold Space in case Teleport landed in solid terrain (falls back cleanly to firing!)
                wa_inject_key(p, 0x20u, true);
            } else if (dt == 130) {
                wa_inject_key(p, 0x20u, false);
            } else if (dt == 170) {
                save_shot("06_after_bazooka.ppm");
                printf("[WA Playtest] Player shot fired; running through full CPU AI turn...\n");
                fflush(stdout);
            } else if (dt == 470) {
                save_shot("07_after_ai_turn.ppm");
                // Open native Esc Pause Menu to test Hide Cursor, Volume slider drag & Resume Game
                wa_inject_key(p, 0x1bu, true);
            } else if (dt == 472) {
                wa_inject_key(p, 0x1bu, false);
            } else if (dt == 495) {
                int32_t ex = 0, ey = 0, ew = 0, eh = 0;
                uint32_t estate = 0;
                if (!wa_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, &estate) || estate != 1u || ex > 20 || ew < 80 || eh < 40) {
                    fprintf(stderr, "[WA Playtest] FAIL: Esc Pause Menu rect invalid (state=%u rect=%d,%d %dx%d)!\n",
                            estate, ex, ey, ew, eh);
                    exit(19);
                }
                uint32_t app = mem_rd32(p->cpu.mem, 0x007a0884u);
                uint32_t sess = mem_rd32(p->cpu.mem, app + 0xa0u);
                uint32_t vol_before = mem_rd32(p->cpu.mem, sess + 0x420u);
                printf("[WA Playtest] Esc Pause Menu OPEN: rect=(%d,%d %dx%d) state=%u vol_before=0x%x\n",
                       ex, ey, ew, eh, estate, vol_before);
                fflush(stdout);
                save_shot("07b_pause_menu.ppm");
                // Drag Volume slider (bottom row of Pause Menu) to ~40%
                int32_t vx = ex + (ew * 3) / 4;
                int32_t vy = ey + eh - 10;
                wa_inject_mouse_move(p, vx, vy);
                wa_inject_mouse_button(p, 0, true, vx, vy);
            } else if (dt == 498) {
                int32_t ex = 0, ey = 0, ew = 0, eh = 0;
                wa_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, NULL);
                int32_t vx = ex + (ew * 2) / 5;
                int32_t vy = ey + eh - 10;
                wa_inject_mouse_move(p, vx, vy);
            } else if (dt == 501) {
                int32_t ex = 0, ey = 0, ew = 0, eh = 0;
                wa_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, NULL);
                int32_t vx = ex + (ew * 2) / 5;
                int32_t vy = ey + eh - 10;
                wa_inject_mouse_button(p, 0, false, vx, vy);
            } else if (dt == 506) {
                uint32_t app = mem_rd32(p->cpu.mem, 0x007a0884u);
                uint32_t sess = mem_rd32(p->cpu.mem, app + 0xa0u);
                uint32_t vol_after = mem_rd32(p->cpu.mem, sess + 0x420u);
                printf("[WA Playtest] Volume after slider drag: 0x%x\n", vol_after);
                fflush(stdout);
                if (vol_after == 0x10000u || vol_after == 0u) {
                    fprintf(stderr, "[WA Playtest] FAIL: Volume slider drag did not change volume (0x%x)!\n", vol_after);
                    exit(21);
                }
                save_shot("07c_pause_menu_vol.ppm");
            } else if (dt == 508) {
                // Tap "Resume Game" (replaced former "Minimize Game", 4 rows up from bottom slider)
                int32_t ex = 0, ey = 0, ew = 0, eh = 0;
                wa_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, NULL);
                // Read exact Y bounds of button 0 (id=3) from dlg 0x30 for verification
                uint32_t app = mem_rd32(p->cpu.mem, 0x007a0884u);
                uint32_t sess = mem_rd32(p->cpu.mem, app + 0xa0u);
                uint32_t dlg = mem_rd32(p->cpu.mem, sess + 0x30u);
                int32_t b0_y0 = (int32_t)mem_rd32(p->cpu.mem, dlg + 0x44u);
                int32_t b0_y1 = (int32_t)mem_rd32(p->cpu.mem, dlg + 0x4cu);
                int32_t rx = ex + ew / 2;
                int32_t ry = ey + (b0_y0 + b0_y1) / 2;
                printf("[WA Playtest] Tapping Resume Game at (%d, %d) [local y=%d..%d]...\n", rx, ry, b0_y0, b0_y1);
                fflush(stdout);
                wa_inject_mouse_move(p, rx, ry);
                wa_inject_mouse_button(p, 0, true, rx, ry);
            } else if (dt == 511) {
                int32_t ex = 0, ey = 0, ew = 0, eh = 0;
                wa_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, NULL);
                wa_inject_mouse_button(p, 0, false, ex + ew / 2, ey + eh / 2);
            } else if (dt == 525) {
                if (wa_ui_is_esc_menu_open(p)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Clicking Resume Game did not close Esc Pause Menu!\n");
                    exit(20);
                }
                printf("[WA Playtest] PASS: Pause Menu Resume Game + Volume drag + Hide Cursor verified!\n");
                fflush(stdout);
                // Re-open Esc Pause Menu to verify "Force Sudden Death" -> "Are You Sure?" -> "Yes"!
                wa_inject_key(p, 0x1bu, true);
            } else if (dt == 527) {
                wa_inject_key(p, 0x1bu, false);
            } else if (dt == 545) {
                int32_t fx = 0, fy = 0;
                if (!get_esc_btn_center(p, 0x30u, 0u, &fx, &fy)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Could not locate Force Sudden Death button in Esc menu!\n");
                    exit(25);
                }
                printf("[WA Playtest] Clicking Force Sudden Death at (%d, %d)...\n", fx, fy);
                fflush(stdout);
                wa_inject_mouse_move(p, fx, fy);
                wa_inject_mouse_button(p, 0, true, fx, fy);
            } else if (dt == 550) {
                // Release LMB 5 ticks AFTER WA transitioned esc_state 1 -> 2 (simulating real human tap!).
                // Must NOT clobber dlg 0x38 cursor or slide "Are You Sure?" back up!
                wa_inject_mouse_button(p, 0, false, 60, 180);
            } else if (dt == 568) {
                int32_t ex = 0, ey = 0, ew = 0, eh = 0, ux = 0, uy = 0, uw = 0, uh = 0;
                uint32_t estate = 0;
                if (!wa_ui_get_esc_menu_union_rect(p, &ex, &ey, &ew, &eh, &ux, &uy, &uw, &uh, &estate) ||
                    estate != 2u || uh <= eh) {
                    fprintf(stderr, "[WA Playtest] FAIL: Esc confirm 'Are You Sure?' did not stay open (state=%u eh=%d uh=%d)!\n",
                            estate, eh, uh);
                    exit(26);
                }
                save_shot("07d_esc_confirm.ppm");
                int32_t yx = 0, yy = 0;
                if (!get_esc_btn_center(p, 0x38u, 0u, &yx, &yy)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Could not locate YES button in Are You Sure dialog!\n");
                    exit(27);
                }
                printf("[WA Playtest] Confirming Force Sudden Death YES at (%d, %d) (union=%d,%d %dx%d)...\n",
                       yx, yy, ux, uy, uw, uh);
                fflush(stdout);
                wa_inject_mouse_move(p, yx, yy);
                wa_inject_mouse_button(p, 0, true, yx, yy);
            } else if (dt == 571) {
                wa_inject_mouse_button(p, 0, false, 60, 260);
            } else if (dt == 582) {
                // Clicking YES closes Esc menu (open=0) and queues/consumes Force Sudden Death ([session+0x478])
                if (wa_ui_is_esc_menu_open(p)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Force Sudden Death YES did not close Esc menu!\n");
                    exit(28);
                }
                printf("[WA Playtest] PASS: Force Sudden Death confirmed cleanly (Esc menu closed)! Now testing Esc -> Quit The Game -> Yes...\n");
                fflush(stdout);
                wa_inject_key(p, 0x1bu, true);
            } else if (dt == 584) {
                wa_inject_key(p, 0x1bu, false);
            } else if (dt == 602) {
                int32_t qx = 0, qy = 0;
                if (!get_esc_btn_center(p, 0x30u, 2u, &qx, &qy)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Could not locate Quit The Game button!\n");
                    exit(29);
                }
                wa_inject_mouse_move(p, qx, qy);
                wa_inject_mouse_button(p, 0, true, qx, qy);
            } else if (dt == 606) {
                wa_inject_mouse_button(p, 0, false, 60, 220);
            } else if (dt == 622) {
                int32_t yx = 0, yy = 0;
                uint32_t estate = 0;
                if (!wa_ui_get_esc_menu_rect(p, NULL, NULL, NULL, NULL, &estate) || estate != 2u ||
                    !get_esc_btn_center(p, 0x38u, 0u, &yx, &yy)) {
                    fprintf(stderr, "[WA Playtest] FAIL: Quit The Game confirm dialog not open (state=%u)!\n", estate);
                    exit(30);
                }
                printf("[WA Playtest] Confirming Quit The Game YES at (%d, %d)...\n", yx, yy);
                fflush(stdout);
                wa_inject_mouse_move(p, yx, yy);
                wa_inject_mouse_button(p, 0, true, yx, yy);
            } else if (dt == 625) {
                wa_inject_mouse_button(p, 0, false, 60, 260);
            } else if (dt > 630 && g_last_w == 640 && g_last_h == 480) {
                bool dlg_vis = false;
                for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                    if (p->windows[i].used && p->windows[i].is_dialog && p->windows[i].visible) { dlg_vis = true; break; }
                }
                if (dlg_vis) {
                    save_shot("08_returned_to_menu.ppm");
                    double rms = g_audio_total_samples ? sqrt(g_audio_sum_sq / (double)g_audio_total_samples) : 0.0;
                    printf("[WA Playtest] COMPLETE incl. Weapon Panel + AI turn + Esc Force Sudden Death + Esc Quit-to-Menu (ticks=%u, presents=%llu, audio_nonzero=%llu/%llu, rms=%.4f)\n",
                           g_idle_ticks, (unsigned long long)p->present_count,
                           (unsigned long long)g_audio_nonzero_samples, (unsigned long long)g_audio_total_samples, rms);
                    if (g_audio_nonzero_samples < 50000 || rms < 0.002) {
                        fprintf(stderr, "[WA Playtest] FAIL: expected live audio output!\n");
                        exit(3);
                    }
                    longjmp(g_exit_jmp, 1);
                }
            } else if (dt >= 860) {
                fprintf(stderr, "[WA Playtest] FAIL: Did not return to 640x480 menu dialog after Esc Quit-to-Menu (%ux%u)!\n",
                        g_last_w, g_last_h);
                exit(17);
            }
        } else if (g_idle_ticks >= 2500) {
            save_shot("03_timeout.ppm");
            fprintf(stderr, "[WA Playtest] FAIL: Timed out waiting for match (ticks=%u, presents=%llu)\n",
                    g_idle_ticks, (unsigned long long)p->present_count);
            exit(4);
        }
        return;
    }
    if (g_test_quit) {
        if (g_idle_ticks == 50) {
            printf("[WA QuitTest] Clicking (1) QUIT at (494, 447)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 494, 447);
        } else if (g_idle_ticks == 52) {
            wa_inject_mouse_button(p, 0, true, 494, 447);
        } else if (g_idle_ticks == 54) {
            wa_inject_mouse_button(p, 0, false, 494, 447);
        } else if (g_idle_ticks >= 240) {
            fprintf(stderr, "[WA QuitTest] FAIL: Game did not exit cleanly after clicking QUIT (ticks=%u, quit_posted=%d)\n",
                    g_idle_ticks, (int)p->quit_posted);
            exit(12);
        }
        return;
    }
    if (g_lan_host || g_lan_join) {
        if (!p->in_peek_message) usleep(15000);
        // Step 1: Main Menu -> Network button (197, 342)
        if (g_idle_ticks == 30) {
            wa_inject_mouse_move(p, 197, 342);
            wa_inject_mouse_button(p, 0, true, 197, 342);
        } else if (g_idle_ticks == 32) {
            wa_inject_mouse_button(p, 0, false, 197, 342);
        } else if (g_idle_ticks == 65) {
            save_shot(g_lan_host ? "lan_host_network.ppm" : "lan_join_network.ppm");
            if (g_lan_host) {
                // Verify clicking "Open Wi-Fi / LAN" button (174, 246) opens LAN Lobby (not IPX toggle!)
                // Or click "Host / Join Wi-Fi IP" (170, 402) with blank IP to Direct-Host on TCP 17011!
                printf("[WA LanHost] Clicking 'Host / Join Wi-Fi IP' (170, 402) with blank IP to Host on TCP 17011...\n");
                fflush(stdout);
                wa_inject_mouse_move(p, 170, 402);
                wa_inject_mouse_button(p, 0, true, 170, 402);
            } else {
                // Click Player name edit field (410, 342) to give Client a unique name ("Client2")
                printf("[WA LanJoin] Clicking Player name field (410, 342) to set unique name...\n");
                fflush(stdout);
                wa_inject_mouse_move(p, 410, 342);
                wa_inject_mouse_button(p, 0, true, 410, 342);
            }
        } else if (g_idle_ticks == 67) {
            if (g_lan_host) {
                wa_inject_mouse_button(p, 0, false, 170, 402);
            } else {
                wa_inject_mouse_button(p, 0, false, 410, 342);
            }
        } else if (g_lan_join && g_idle_ticks == 70) {
            for (int k = 0; k < 12; k++) { wa_inject_key(p, 0x08u, true); wa_inject_key(p, 0x08u, false); }
            for (const char* s = "Client2"; *s; s++) wa_inject_char(p, (uint32_t)(unsigned char)*s);
            // Now click IP edit field (410, 402) and type target IP
            printf("[WA LanJoin] Clicking IP edit field (410, 402) and typing '%s'...\n", g_lan_join_ip);
            fflush(stdout);
            wa_inject_mouse_move(p, 410, 402);
            wa_inject_mouse_button(p, 0, true, 410, 402);
        } else if (g_lan_join && g_idle_ticks == 72) {
            wa_inject_mouse_button(p, 0, false, 410, 402);
        } else if (g_lan_join && g_idle_ticks == 75) {
            for (const char* s = g_lan_join_ip; s && *s; s++) {
                wa_inject_char(p, (uint32_t)(unsigned char)*s);
            }
        } else if (g_lan_join && g_idle_ticks == 82) {
            printf("[WA LanJoin] Clicking 'Host / Join Wi-Fi IP' (170, 402)...\n");
            fflush(stdout);
            wa_inject_mouse_move(p, 170, 402);
            wa_inject_mouse_button(p, 0, true, 170, 402);
        } else if (g_lan_join && g_idle_ticks == 84) {
            wa_inject_mouse_button(p, 0, false, 170, 402);
        } else if (g_lan_host && g_idle_ticks == 110) {
            // Confirm Host dialog ("Create game" popup: OK button at 204, 279)
            save_shot("lan_host_create_dlg.ppm");
            printf("[WA LanHost] Clicking Create Game OK (204, 279)...\n");
            fflush(stdout);
            wa_inject_mouse_move(p, 204, 279);
            wa_inject_mouse_button(p, 0, true, 204, 279);
        } else if (g_lan_host && g_idle_ticks == 112) {
            wa_inject_mouse_button(p, 0, false, 204, 279);
        } else if (g_lan_host && g_idle_ticks == 150) {
            save_shot("lan_host_lobby.ppm");
            WAWindow* start_btn = find_visible_ctrl(p, 7017u);
            if (!start_btn) {
                fprintf(stderr, "[WA LanHost] FAIL: LAN Lobby Start button (id=7017) not found!\n");
                exit(40);
            }
            if (start_btn->enabled || (start_btn->style & 0x08000000u) == 0u) {
                fprintf(stderr, "[WA LanHost] FAIL: Start button should be DISABLED with 0 teams (en=%d style=0x%x)!\n",
                        (int)start_btn->enabled, start_btn->style);
                exit(41);
            }
            int32_t sx = 0, sy = 0;
            wa_ui_get_window_origin(p, start_btn->hwnd, &sx, &sy);
            sx += start_btn->w / 2; sy += start_btn->h / 2;
            printf("[WA LanHost] Testing disabled 'Start the game' guard at (%d, %d)...\n", sx, sy);
            fflush(stdout);
            wa_inject_mouse_move(p, sx, sy);
            wa_inject_mouse_button(p, 0, true, sx, sy);
        } else if (g_lan_host && g_idle_ticks == 152) {
            WAWindow* start_btn = find_visible_ctrl(p, 7017u);
            if (start_btn) {
                int32_t sx = 0, sy = 0;
                wa_ui_get_window_origin(p, start_btn->hwnd, &sx, &sy);
                wa_inject_mouse_button(p, 0, false, sx + start_btn->w / 2, sy + start_btn->h / 2);
            }
        } else if (g_lan_host && g_idle_ticks == 170) {
            if (!find_visible_ctrl(p, 7017u) || g_last_w >= 800u) {
                fprintf(stderr, "[WA LanHost] FAIL: Clicking disabled Start button launched a 0-worm match!\n");
                exit(42);
            }
            printf("[WA LanHost] PASS: Disabled 'Start the game' ignored click (no 0-worm launch)!\n");
            fflush(stdout);
        } else if (g_lan_join && g_idle_ticks == 115) {
            save_shot("lan_join_connecting.ppm");
            printf("[WA LanJoin] Connecting snapshot saved (presents=%llu)\n", (unsigned long long)p->present_count);
            fflush(stdout);
        } else if ((g_lan_host && g_idle_ticks == 225) || (g_lan_join && g_idle_ticks == 135)) {
            // Single-click a team in Team Name list (Host picks row 0 = 1-UP, Client picks row 1 = 2-UP)
            int32_t ty = g_lan_host ? 155 : 169;
            printf("[%s] Clicking Team Name row at (200, %d) to add team...\n",
                   g_lan_host ? "WA LanHost" : "WA LanJoin", ty);
            fflush(stdout);
            wa_inject_mouse_move(p, 200, ty);
            wa_inject_mouse_button(p, 0, true, 200, ty);
        } else if ((g_lan_host && g_idle_ticks == 227) || (g_lan_join && g_idle_ticks == 137)) {
            int32_t ty = g_lan_host ? 155 : 169;
            wa_inject_mouse_button(p, 0, false, 200, ty);
        } else if ((g_lan_host && g_idle_ticks == 265) || (g_lan_join && g_idle_ticks == 165)) {
            // Click Ready lightbulb (center at 63, 190)
            printf("[%s] Clicking Ready lightbulb (63, 190)...\n", g_lan_host ? "WA LanHost" : "WA LanJoin");
            fflush(stdout);
            wa_inject_mouse_move(p, 63, 190);
            wa_inject_mouse_button(p, 0, true, 63, 190);
        } else if ((g_lan_host && g_idle_ticks == 267) || (g_lan_join && g_idle_ticks == 167)) {
            wa_inject_mouse_button(p, 0, false, 63, 190);
        } else if (g_lan_host && g_idle_ticks == 330) {
            save_shot("lan_host_ready.ppm");
            WAWindow* start_btn = find_visible_ctrl(p, 7017u);
            if (!start_btn || !start_btn->enabled) {
                fprintf(stderr, "[WA LanHost] FAIL: Start button did not enable after both players added teams & readied (btn=%p en=%d)!\n",
                        (void*)start_btn, start_btn ? (int)start_btn->enabled : -1);
                exit(43);
            }
            int32_t sx = 0, sy = 0;
            wa_ui_get_window_origin(p, start_btn->hwnd, &sx, &sy);
            sx += start_btn->w / 2; sy += start_btn->h / 2;
            printf("[WA LanHost] Start button ENABLED! Launching real LAN match at (%d, %d)...\n", sx, sy);
            fflush(stdout);
            wa_inject_mouse_move(p, sx, sy);
            wa_inject_mouse_button(p, 0, true, sx, sy);
        } else if (g_lan_host && g_idle_ticks == 332) {
            WAWindow* start_btn = find_visible_ctrl(p, 7017u);
            if (start_btn) {
                int32_t sx = 0, sy = 0;
                wa_ui_get_window_origin(p, start_btn->hwnd, &sx, &sy);
                wa_inject_mouse_button(p, 0, false, sx + start_btn->w / 2, sy + start_btn->h / 2);
            }
        } else if (!g_match_started && g_idle_ticks > 160 && g_last_w >= 800 && g_last_h >= 600 &&
                   count_bright_pixels(0, 0, 800, 600) > 100000u) {
            bool dlg_vis = false;
            for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].is_dialog && p->windows[i].visible) { dlg_vis = true; break; }
            }
            if (!dlg_vis) {
                g_match_started = true;
                g_match_start_tick = g_idle_ticks;
                uint8_t nteams = mem_rd8(p->cpu.mem, 0x0087d3f8u + 0x48cu);
                printf("[%s] LIVE LAN MATCH STARTED at tick=%u (%ux%u, nteams=%u)!\n",
                       g_lan_host ? "WA LanHost" : "WA LanJoin", g_idle_ticks, g_last_w, g_last_h, (unsigned)nteams);
                fflush(stdout);
                if (nteams < 2u) {
                    fprintf(stderr, "[%s] FAIL: LAN match started with <2 teams (%u)!\n",
                            g_lan_host ? "WA LanHost" : "WA LanJoin", (unsigned)nteams);
                    exit(44);
                }
            }
        } else if (g_match_started) {
            unsigned dt = g_idle_ticks - g_match_start_tick;
            if (dt == 60) {
                save_shot(g_lan_host ? "lan_host_in_match.ppm" : "lan_join_in_match.ppm");
                // Verify worms are actually alive in-match (did NOT immediately end to Next Match!)
                if (!p->in_game_opengl || g_last_w < 800) {
                    fprintf(stderr, "[%s] FAIL: LAN match ended prematurely before tick+60!\n",
                            g_lan_host ? "WA LanHost" : "WA LanJoin");
                    exit(45);
                }
                printf("[%s] PASS: Live LAN match running at tick+60 with worms active!\n",
                       g_lan_host ? "WA LanHost" : "WA LanJoin");
                fflush(stdout);
                if (g_lan_host) {
                    // Test Esc -> Quit The Game -> Yes in live LAN match!
                    wa_inject_key(p, 0x1bu, true);
                }
            } else if (g_lan_host && dt == 62) {
                wa_inject_key(p, 0x1bu, false);
            } else if (g_lan_host && dt == 80) {
                int32_t qx = 0, qy = 0;
                if (!get_esc_btn_center(p, 0x30u, 2u, &qx, &qy)) {
                    fprintf(stderr, "[WA LanHost] FAIL: Quit The Game button not found in LAN Esc menu!\n");
                    exit(46);
                }
                printf("[WA LanHost] Clicking LAN Esc 'Quit The Game' at (%d, %d)...\n", qx, qy);
                fflush(stdout);
                wa_inject_mouse_move(p, qx, qy);
                wa_inject_mouse_button(p, 0, true, qx, qy);
            } else if (g_lan_host && dt == 84) {
                wa_inject_mouse_button(p, 0, false, 60, 220);
            } else if (g_lan_host && dt == 100) {
                int32_t yx = 0, yy = 0;
                uint32_t estate = 0;
                if (!wa_ui_get_esc_menu_rect(p, NULL, NULL, NULL, NULL, &estate) || estate != 2u ||
                    !get_esc_btn_center(p, 0x38u, 0u, &yx, &yy)) {
                    fprintf(stderr, "[WA LanHost] FAIL: LAN Quit confirm 'Are You Sure?' slid up or missing (state=%u)!\n", estate);
                    exit(47);
                }
                save_shot("lan_host_esc_quit_confirm.ppm");
                printf("[WA LanHost] Confirming LAN Quit YES at (%d, %d)...\n", yx, yy);
                fflush(stdout);
                wa_inject_mouse_move(p, yx, yy);
                wa_inject_mouse_button(p, 0, true, yx, yy);
            } else if (g_lan_host && dt == 103) {
                wa_inject_mouse_button(p, 0, false, 60, 260);
            } else if (g_lan_host && dt > 108 && g_last_w == 640 && g_last_h == 480) {
                bool dlg_vis = false;
                for (int i = 0; i < WA_MAX_WINDOWS; i++) {
                    if (p->windows[i].used && p->windows[i].is_dialog && p->windows[i].visible) { dlg_vis = true; break; }
                }
                if (dlg_vis) {
                    save_shot("lan_host_after_quit.ppm");
                    printf("[WA LanHost] PASS: LAN match Esc -> Quit The Game -> Yes returned cleanly to frontend!\n");
                    fflush(stdout);
                    longjmp(g_exit_jmp, 1);
                }
            } else if (!g_lan_host && dt >= 130) {
                printf("[WA LanJoin] PASS: LAN client survived live match + host quit cleanly!\n");
                fflush(stdout);
                longjmp(g_exit_jmp, 1);
            } else if (dt >= 260) {
                fprintf(stderr, "[%s] FAIL: Timed out waiting for LAN Quit return to frontend!\n",
                        g_lan_host ? "WA LanHost" : "WA LanJoin");
                exit(48);
            }
        } else if (g_idle_ticks >= 2500) {
            save_shot(g_lan_host ? "lan_host_timeout.ppm" : "lan_join_timeout.ppm");
            fprintf(stderr, "[%s] FAIL: Timed out waiting for LAN match start (ticks=%u, presents=%llu)\n",
                    g_lan_host ? "WA LanHost" : "WA LanJoin", g_idle_ticks, (unsigned long long)p->present_count);
            exit(49);
        }
        return;
    }
    if (g_modes_smoke) {
        // Smoke-test Single Player, Multiplay, and Options + verify Esc cleanly returns to Main Menu!
        if (g_idle_ticks == 50) {
            if (!has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Main Menu not active\n"); exit(20); }
            printf("[WA ModesSmoke] Entering Single Player (197, 186)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 197, 186);
            wa_inject_mouse_button(p, 0, true, 197, 186);
        } else if (g_idle_ticks == 52) {
            wa_inject_mouse_button(p, 0, false, 197, 186);
        } else if (g_idle_ticks == 85) {
            if (has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Single Player did not open\n"); exit(21); }
            // Enter Deathmatch (bottom-right skull button in Single Player menu at (450, 290))
            printf("[WA ModesSmoke] Entering Deathmatch (450, 290)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 450, 290);
            wa_inject_mouse_button(p, 0, true, 450, 290);
        } else if (g_idle_ticks == 87) {
            wa_inject_mouse_button(p, 0, false, 450, 290);
        } else if (g_idle_ticks == 115) {
            WAWindow* dm_start = find_visible_ctrl(p, 1392u);
            WAWindow* dm_cancel = find_visible_ctrl(p, 1393u);
            if (!dm_start || !dm_cancel) {
                fprintf(stderr, "[WA ModesSmoke] FAIL: Deathmatch dialog (1392/1393) did not open!\n");
                exit(29);
            }
            save_shot("deathmatch_screen.ppm");
            // Verify disabled START (if no team selected) cannot launch match, then click CANCEL (1393)
            if (!dm_start->enabled) {
                int32_t sx = 0, sy = 0;
                wa_ui_get_window_origin(p, dm_start->hwnd, &sx, &sy);
                wa_inject_mouse_move(p, sx + dm_start->w / 2, sy + dm_start->h / 2);
                wa_inject_mouse_button(p, 0, true, sx + dm_start->w / 2, sy + dm_start->h / 2);
                wa_inject_mouse_button(p, 0, false, sx + dm_start->w / 2, sy + dm_start->h / 2);
            }
            int32_t cx = 0, cy = 0;
            wa_ui_get_window_origin(p, dm_cancel->hwnd, &cx, &cy);
            cx += dm_cancel->w / 2; cy += dm_cancel->h / 2;
            printf("[WA ModesSmoke] Deathmatch verified! Clicking CANCEL at (%d, %d)...\n", cx, cy); fflush(stdout);
            wa_inject_mouse_move(p, cx, cy);
            wa_inject_mouse_button(p, 0, true, cx, cy);
        } else if (g_idle_ticks == 117) {
            WAWindow* dm_cancel = find_visible_ctrl(p, 1393u);
            if (dm_cancel) {
                int32_t cx = 0, cy = 0;
                wa_ui_get_window_origin(p, dm_cancel->hwnd, &cx, &cy);
                wa_inject_mouse_button(p, 0, false, cx + dm_cancel->w / 2, cy + dm_cancel->h / 2);
            }
        } else if (g_idle_ticks == 145) {
            if (find_visible_ctrl(p, 1392u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Deathmatch CANCEL did not return!\n"); exit(30); }
            wa_inject_key(p, 0x1bu, true);
        } else if (g_idle_ticks == 147) {
            wa_inject_key(p, 0x1bu, false);
        } else if (g_idle_ticks == 175) {
            if (!has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Esc did not return from Single Player to Main Menu!\n"); exit(22); }
            printf("[WA ModesSmoke] Deathmatch + Single Player returned to Main Menu! Entering Multiplay (443, 186)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 443, 186);
            wa_inject_mouse_button(p, 0, true, 443, 186);
        } else if (g_idle_ticks == 177) {
            wa_inject_mouse_button(p, 0, false, 443, 186);
        } else if (g_idle_ticks == 215) {
            if (has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Multiplay did not open\n"); exit(23); }
            save_shot("multiplay_lobby.ppm");
            uint32_t start_px = count_bright_pixels(360, 352, 624, 391);
            uint32_t exit_px = count_bright_pixels(486, 419, 624, 447);
            uint32_t combo_px = count_bright_pixels(28, 265, 288, 279);
            printf("[WA ModesSmoke] Multiplay rendered text pixels: StartGame=%u Exit=%u SchemeCombo=%u\n",
                   start_px, exit_px, combo_px);
            fflush(stdout);
            if (start_px < 100 || exit_px < 40 || combo_px < 20) {
                fprintf(stderr, "[WA ModesSmoke] FAIL: Multiplay buttons/ComboBox appear black! (start=%u exit=%u combo=%u)\n",
                        start_px, exit_px, combo_px);
                exit(27);
            }
            // Click Scheme ComboBox to exercise sub_416260 (verifies 0x00416372 ASCII-seed crash is gone!)
            wa_inject_mouse_move(p, 158, 271);
            wa_inject_mouse_button(p, 0, true, 158, 271);
        } else if (g_idle_ticks == 217) {
            wa_inject_mouse_button(p, 0, false, 158, 271);
        } else if (g_idle_ticks == 230) {
            // Dismiss ComboBox dropdown and click Multiplay's actual Exit button (555, 433)
            // — overlaps Main Menu QUIT (425..563, 429..466) to prove zero click-through/bounce!
            wa_inject_mouse_button(p, 0, true, 158, 271);
        } else if (g_idle_ticks == 232) {
            wa_inject_mouse_button(p, 0, false, 158, 271);
        } else if (g_idle_ticks == 240) {
            wa_inject_mouse_move(p, 555, 433);
            wa_inject_mouse_button(p, 0, true, 555, 433);
        } else if (g_idle_ticks == 242) {
            wa_inject_mouse_button(p, 0, false, 555, 433);
        } else if (g_idle_ticks == 295) {
            if (!has_visible_ctrl(p, 1753u) || p->quit_posted) {
                fprintf(stderr, "[WA ModesSmoke] FAIL: Multiplay Exit button bounced or quit (mm=%d quit=%d)!\n",
                        (int)has_visible_ctrl(p, 1753u), (int)p->quit_posted);
                exit(24);
            }
            printf("[WA ModesSmoke] Multiplay Exit returned cleanly to Main Menu (zero bounce)! Entering Network/Wi-Fi (197, 342)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 197, 342);
            wa_inject_mouse_button(p, 0, true, 197, 342);
        } else if (g_idle_ticks == 297) {
            wa_inject_mouse_button(p, 0, false, 197, 342);
        } else if (g_idle_ticks == 333) {
            save_shot("network_screen.ppm");
            printf("[WA ModesSmoke] Clicking LAN Icon (174, 120)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 174, 120);
            wa_inject_mouse_button(p, 0, true, 174, 120);
        } else if (g_idle_ticks == 335) {
            wa_inject_mouse_button(p, 0, false, 174, 120);
        } else if (g_idle_ticks == 375) {
            save_shot("wifi_lan_lobby.ppm");
            wa_inject_key(p, 0x1bu, true);
        } else if (g_idle_ticks == 377) {
            wa_inject_key(p, 0x1bu, false);
        } else if (g_idle_ticks == 410) {
            wa_inject_key(p, 0x1bu, true);
        } else if (g_idle_ticks == 412) {
            wa_inject_key(p, 0x1bu, false);
        } else if (g_idle_ticks == 450) {
            if (!has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Esc did not return from Network to Main Menu!\n"); exit(28); }
            printf("[WA ModesSmoke] Esc returned to Main Menu! Entering Options (443, 342)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 443, 342);
            wa_inject_mouse_button(p, 0, true, 443, 342);
        } else if (g_idle_ticks == 452) {
            wa_inject_mouse_button(p, 0, false, 443, 342);
        } else if (g_idle_ticks == 490) {
            if (has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Options did not open\n"); exit(25); }
            // Click Options' Back button at (549, 438) — overlaps Main Menu QUIT (425..563, 429..466)!
            wa_inject_mouse_move(p, 549, 438);
            wa_inject_mouse_button(p, 0, true, 549, 438);
        } else if (g_idle_ticks == 492) {
            wa_inject_mouse_button(p, 0, false, 549, 438);
        } else if (g_idle_ticks == 555) {
            if (!has_visible_ctrl(p, 1753u) || p->quit_posted) {
                fprintf(stderr, "[WA ModesSmoke] FAIL: Options Back bounced or quit (mm=%d quit=%d)!\n",
                        (int)has_visible_ctrl(p, 1753u), (int)p->quit_posted);
                exit(26);
            }
            printf("[WA ModesSmoke] PASS: Single Player + Deathmatch + Multiplay + Network + Options (presents=%llu)\n",
                   (unsigned long long)p->present_count);
            fflush(stdout);
            longjmp(g_exit_jmp, 1);
        }
        return;
    }
    if (g_verify_saves) {
        if (g_idle_ticks >= 45) {
            longjmp(g_exit_jmp, 1);
        }
        return;
    }
    if (g_idle_ticks >= 90) {
        double rms = g_audio_total_samples ? sqrt(g_audio_sum_sq / (double)g_audio_total_samples) : 0.0;
        printf("[WA Boot] Reached interactive idle loop (ticks=%u, main_hwnd=0x%08x, presents=%llu, menu_music_nonzero=%llu/%llu, rms=%.4f)\n",
               g_idle_ticks, p->main_hwnd, (unsigned long long)p->present_count,
               (unsigned long long)g_audio_nonzero_samples, (unsigned long long)g_audio_total_samples, rms);
        if (g_audio_nonzero_samples < 10000 || rms < 0.002) {
            fprintf(stderr, "[WA Boot] FAIL: Main Menu background music (title.wav) did not play automatically!\n");
            exit(13);
        }
        longjmp(g_exit_jmp, 1);
    }
}

static void dummy_gamenet_tick(CpuContext* c) {
    // Verify flush_countdown was already clamped to 0 on entry, then reset to 0x32 like WA.exe
    if (mem_rd32(c->mem, c->ecx + 0x1cu) != 0u) {
        mem_wr32(c->mem, c->ecx + 0x20u, 0xbad00001u);
    }
    mem_wr32(c->mem, c->ecx + 0x1cu, 0x32u);
}

static uint32_t call_ws(WAProcess* p, const char* name, int nargs, const uint32_t* args) {
    CpuContext* c = &p->cpu;
    uint32_t saved_esp = c->esp;
    for (int i = nargs - 1; i >= 0; i--) push32(c, args[i]);
    push32(c, 0xdeadbeefu);
    if (!wa_net_call(p, "WS2_32.dll", name)) {
        fprintf(stderr, "[WA NetLoopback] FAIL: unhandled Winsock call %s\n", name);
        exit(30);
    }
    c->esp = saved_esp;
    return c->eax;
}

static int run_net_loopback_test(void) {
    uint8_t* arena = (uint8_t*)mmap(NULL, WA_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) { perror("mmap"); return 1; }
    WAProcess* p = (WAProcess*)calloc(1, sizeof(WAProcess));
    wa_process_init(p, arena, ".", ".");
    uint32_t wsa_va = wa_heap_alloc(p, 512, true);
    uint32_t a_start[2] = {0x0202u, wsa_va};
    if (call_ws(p, "WSAStartup", 2, a_start) != 0u) { fprintf(stderr, "WSAStartup failed\n"); return 31; }

    uint32_t a_sock[3] = {2u, 1u, 6u}; // AF_INET, SOCK_STREAM, IPPROTO_TCP
    uint32_t srv = call_ws(p, "socket", 3, a_sock);
    uint32_t cli = call_ws(p, "socket", 3, a_sock);
    if (srv == 0xffffffffu || cli == 0xffffffffu) { fprintf(stderr, "socket() failed\n"); return 32; }

    uint32_t sa_va = wa_heap_alloc(p, 32, true);
    mem_wr16(arena, sa_va + 0u, 2u); // AF_INET
    mem_wr16(arena, sa_va + 2u, 0u); // ephemeral port
    mem_wr32(arena, sa_va + 4u, 0x0100007fu); // 127.0.0.1 in network byte order
    uint32_t a_bind[3] = {srv, sa_va, 16u};
    if (call_ws(p, "bind", 3, a_bind) != 0u) { fprintf(stderr, "bind() failed\n"); return 33; }

    uint32_t namelen_va = wa_heap_alloc(p, 4, true);
    mem_wr32(arena, namelen_va, 16u);
    uint32_t a_gsn[3] = {srv, sa_va, namelen_va};
    if (call_ws(p, "getsockname", 3, a_gsn) != 0u) { fprintf(stderr, "getsockname() failed\n"); return 34; }
    uint16_t net_port = mem_rd16(arena, sa_va + 2u);
    uint16_t host_port = (uint16_t)(((net_port & 0xffu) << 8) | ((net_port >> 8) & 0xffu));

    uint32_t a_listen[2] = {srv, 4u};
    if (call_ws(p, "listen", 2, a_listen) != 0u) { fprintf(stderr, "listen() failed\n"); return 35; }

    // Register WSAAsyncSelect on BOTH server and client sockets to verify authentic
    // non-blocking connect() -> WSAEWOULDBLOCK -> FD_CONNECT + FD_WRITE, AND verify
    // re-enabling latches prevent duplicate FD_ACCEPT / FD_READ floods!
    uint32_t a_async[4] = {srv, 0x10001u, 0x047bu, 0x3fu};
    if (call_ws(p, "WSAAsyncSelect", 4, a_async) != 0u) { fprintf(stderr, "WSAAsyncSelect(srv) failed\n"); return 36; }
    uint32_t a_casync[4] = {cli, 0x10001u, 0x047bu, 0x3fu};
    if (call_ws(p, "WSAAsyncSelect", 4, a_casync) != 0u) { fprintf(stderr, "WSAAsyncSelect(cli) failed\n"); return 36; }

    uint32_t a_conn[3] = {cli, sa_va, 16u};
    uint32_t crc = call_ws(p, "connect", 3, a_conn);
    uint32_t cerr = call_ws(p, "WSAGetLastError", 0, NULL);
    if (crc != 0xffffffffu || cerr != 10035u) {
        fprintf(stderr, "non-blocking connect() must return SOCKET_ERROR/WSAEWOULDBLOCK, got rc=%#x err=%u\n", crc, cerr);
        return 37;
    }

    // Poll multiple times: must deliver FD_CONNECT + FD_WRITE on client and EXACTLY ONE FD_ACCEPT on server!
    bool saw_accept = false, saw_connect = false, saw_write = false;
    int accept_count = 0;
    for (int i = 0; i < 20; i++) {
        wa_net_poll(p);
        while (p->msg_count > 0) {
            WAMsg m = p->msgs[p->msg_head];
            p->msg_head = (p->msg_head + 1u) % WA_MAX_MSGS;
            p->msg_count--;
            if (m.msg == 0x047bu && m.wparam == srv && (m.lparam & 0x08u)) { saw_accept = true; accept_count++; }
            if (m.msg == 0x047bu && m.wparam == cli && (m.lparam & 0x10u)) { saw_connect = true; }
            if (m.msg == 0x047bu && m.wparam == cli && (m.lparam & 0x02u)) { saw_write = true; }
        }
        if (saw_accept && saw_connect && saw_write && i >= 5) break;
    }
    if (!saw_accept || !saw_connect || !saw_write || accept_count != 1) {
        fprintf(stderr, "WSAAsyncSelect poll mismatch: accept=%d(%d) connect=%d write=%d\n",
                (int)saw_accept, accept_count, (int)saw_connect, (int)saw_write);
        return 38;
    }

    uint32_t peer_va = wa_heap_alloc(p, 32, true);
    uint32_t peerlen_va = wa_heap_alloc(p, 4, true);
    mem_wr32(arena, peerlen_va, 16u);
    uint32_t a_acc[5] = {srv, peer_va, peerlen_va, 0u, 0u};
    uint32_t acc = call_ws(p, "WSAAccept", 5, a_acc);
    if (acc == 0xffffffffu) { fprintf(stderr, "WSAAccept() failed\n"); return 39; }

    const char* msg = "WORMS_WIFI_OK";
    uint32_t tx_va = wa_heap_alloc(p, 64, true);
    uint32_t rx_va = wa_heap_alloc(p, 64, true);
    memcpy(arena + tx_va, msg, strlen(msg) + 1);
    uint32_t a_send[4] = {cli, tx_va, (uint32_t)strlen(msg), 0u};
    if (call_ws(p, "send", 4, a_send) != (uint32_t)strlen(msg)) { fprintf(stderr, "send() failed\n"); return 40; }
    uint32_t a_recv[4] = {acc, rx_va, 63u, 0u};
    uint32_t got = call_ws(p, "recv", 4, a_recv);
    if (got != (uint32_t)strlen(msg) || strcmp((const char*)(arena + rx_va), msg) != 0) {
        fprintf(stderr, "recv() mismatch: got=%u '%s'\n", got, (const char*)(arena + rx_va));
        return 41;
    }

    uint32_t a_cl1[1] = {acc}, a_cl2[1] = {cli}, a_cl3[1] = {srv};
    // Verify getsockopt(SO_ERROR) + standard 3-arg accept() + UDP sendto/recvfrom loopback!
    uint32_t optval_va = wa_heap_alloc(p, 4, true);
    uint32_t optlen_va = wa_heap_alloc(p, 4, true);
    mem_wr32(arena, optlen_va, 4u);
    uint32_t a_gso[5] = {cli, 0xffffu, 0x1007u, optval_va, optlen_va};
    if (call_ws(p, "getsockopt", 5, a_gso) != 0u || mem_rd32(arena, optval_va) != 0u) {
        fprintf(stderr, "getsockopt(SO_ERROR) failed\n"); return 42;
    }
    // Verify TCP_NODELAY is enabled automatically on both client and accepted server sockets
    uint32_t a_nodelay_cli[5] = {cli, 6u, 1u, optval_va, optlen_va};
    if (call_ws(p, "getsockopt", 5, a_nodelay_cli) != 0u || mem_rd32(arena, optval_va) == 0u) {
        fprintf(stderr, "TCP_NODELAY not enabled on client socket\n"); return 48;
    }
    uint32_t a_nodelay_acc[5] = {acc, 6u, 1u, optval_va, optlen_va};
    if (call_ws(p, "getsockopt", 5, a_nodelay_acc) != 0u || mem_rd32(arena, optval_va) == 0u) {
        fprintf(stderr, "TCP_NODELAY not enabled on accepted socket\n"); return 49;
    }
    if (!wa_net_has_active_session(p)) {
        fprintf(stderr, "wa_net_has_active_session() should be true while connected\n"); return 50;
    }
    // Verify event-driven wa_net_wait_us wakes in < 5ms when a packet arrives + priority queue ordering
    p->msg_head = p->msg_tail = p->msg_count = 0;
    wa_post_msg(p, 0x10001u, 0x0200u, 0u, 1u); // trailing WM_MOUSEMOVE noise
    wa_post_msg(p, 0x10001u, 0x0200u, 0u, 2u);
    uint32_t a_async_acc[4] = {acc, 0x10001u, 0x047bu, 0x01u}; // FD_READ
    call_ws(p, "WSAAsyncSelect", 4, a_async_acc);
    if (call_ws(p, "send", 4, a_send) != (uint32_t)strlen(msg)) { fprintf(stderr, "send2 failed\n"); return 51; }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    bool woke = wa_net_wait_us(p, -1, 50000u);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double wake_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (!woke || wake_ms >= 5.0) {
        fprintf(stderr, "wa_net_wait_us slow or did not wake: woke=%d ms=%.3f\n", (int)woke, wake_ms);
        return 52;
    }
    if (p->msg_count < 3u || p->msgs[p->msg_head].msg != 0x047bu) {
        fprintf(stderr, "priority 0x47b socket msg did not jump ahead of WM_MOUSEMOVE (head=0x%x)\n",
                p->msgs[p->msg_head].msg);
        return 53;
    }
    int32_t rtt_ms = wa_net_get_rtt_ms(p);
    // Verify wa_net_wait_us ALSO wakes immediately when data is already buffered and read_notified==true
    // (critical for WA.exe's direct in-match recv() polling inside sub_58c7b0!)
    clock_gettime(CLOCK_MONOTONIC, &t0);
    bool woke_direct = wa_net_wait_us(p, -1, 50000u);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double direct_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (!woke_direct || direct_ms >= 5.0) {
        fprintf(stderr, "wa_net_wait_us direct-poll failed: woke=%d ms=%.3f\n", (int)woke_direct, direct_ms);
        return 55;
    }
    // Drain the second payload cleanly
    call_ws(p, "recv", 4, a_recv);
    // Verify 0x0058c3d0 GameNetTCP hook clamps flush_countdown ([ecx+0x1c]) to 0 & guards NULL peer_sockets
    uint32_t fake_gn = wa_heap_alloc(p, 0x1000u, true);
    mem_wr32(arena, fake_gn + 0x0cu, 0u);          // Host
    mem_wr32(arena, fake_gn + 0x1cu, 0x64u);       // 100-tick (2000ms) dial-up countdown
    mem_wr32(arena, fake_gn + 0xf30u, 1u);         // 1 peer
    mem_wr32(arena, fake_gn + 0xed0u, 1u);         // peer status alive
    mem_wr32(arena, fake_gn + 0xf00u, 0u);         // NULL peer_sockets[0]
    p->cpu.ecx = fake_gn;
    if (!recomp_cheat_hook(&p->cpu, 0x0058c3d0u, dummy_gamenet_tick)) {
        fprintf(stderr, "0x0058c3d0 hook did not fire\n"); return 61;
    }
    if (mem_rd32(arena, fake_gn + 0x20u) != 0u || mem_rd32(arena, fake_gn + 0x1cu) != 0u) {
        fprintf(stderr, "0x0058c3d0 hook did not clamp flush_countdown to 0\n"); return 62;
    }
    if (mem_rd32(arena, fake_gn + 0xed0u) != 0xfffffffeu) {
        fprintf(stderr, "0x0058c3d0 hook did not sanitize NULL peer_sockets[0]\n"); return 63;
    }
    // Test lazy PF + rep stosw/stosd bit-exactness right here too!
    set_szp8(&p->cpu, 0x03u); // even parity (2 bits) -> PF=1
    if (!cc_pf(&p->cpu)) { fprintf(stderr, "lazy PF failed for 0x03\n"); return 56; }
    recomp_sync_pf(&p->cpu);
    if (!(p->cpu.eflags & RECOMP_FLAG_PF)) { fprintf(stderr, "recomp_sync_pf failed for 0x03\n"); return 57; }
    set_szp32(&p->cpu, 0x01u); // odd parity (1 bit) -> PF=0
    if (cc_pf(&p->cpu)) { fprintf(stderr, "lazy PF failed for 0x01\n"); return 58; }
    recomp_sync_pf(&p->cpu);
    if (p->cpu.eflags & RECOMP_FLAG_PF) { fprintf(stderr, "recomp_sync_pf failed for 0x01\n"); return 59; }
    uint32_t stos_va = wa_heap_alloc(p, 64u, true);
    p->cpu.eflags &= ~RECOMP_FLAG_DF;
    p->cpu.edi = stos_va; p->cpu.eax = 0x12345678u; p->cpu.ecx = 4u;
    op_rep_stosd(&p->cpu);
    if (mem_rd32(arena, stos_va) != 0x12345678u || mem_rd32(arena, stos_va + 12u) != 0x12345678u || p->cpu.ecx != 0u) {
        fprintf(stderr, "op_rep_stosd failed\n"); return 60;
    }
    uint32_t cli2 = call_ws(p, "socket", 3, a_sock);
    uint32_t a_conn2[3] = {cli2, sa_va, 16u};
    if (call_ws(p, "connect", 3, a_conn2) != 0u) { fprintf(stderr, "connect2 failed\n"); return 43; }
    uint32_t a_acc3[3] = {srv, peer_va, peerlen_va};
    uint32_t acc2 = call_ws(p, "accept", 3, a_acc3);
    if (acc2 == 0xffffffffu) { fprintf(stderr, "3-arg accept() failed\n"); return 44; }
    uint32_t a_cl4[1] = {acc2}, a_cl5[1] = {cli2};
    call_ws(p, "closesocket", 1, a_cl4);
    call_ws(p, "closesocket", 1, a_cl5);

    uint32_t a_usock[3] = {2u, 2u, 17u}; // AF_INET, SOCK_DGRAM, IPPROTO_UDP
    uint32_t usrv = call_ws(p, "socket", 3, a_usock);
    uint32_t ucli = call_ws(p, "socket", 3, a_usock);
    uint32_t usa_va = wa_heap_alloc(p, 32, true);
    mem_wr16(arena, usa_va + 0u, 2u);
    mem_wr16(arena, usa_va + 2u, 0u);
    mem_wr32(arena, usa_va + 4u, 0x0100007fu);
    uint32_t a_ubind[3] = {usrv, usa_va, 16u};
    if (call_ws(p, "bind", 3, a_ubind) != 0u) { fprintf(stderr, "udp bind failed\n"); return 45; }
    uint32_t a_ugsn[3] = {usrv, usa_va, namelen_va};
    call_ws(p, "getsockname", 3, a_ugsn);
    uint32_t a_usto[6] = {ucli, tx_va, (uint32_t)strlen(msg), 0u, usa_va, 16u};
    if (call_ws(p, "sendto", 6, a_usto) != (uint32_t)strlen(msg)) { fprintf(stderr, "udp sendto failed\n"); return 46; }
    uint32_t urx_va = wa_heap_alloc(p, 64, true);
    uint32_t a_urfm[6] = {usrv, urx_va, 63u, 0u, peer_va, peerlen_va};
    if (call_ws(p, "recvfrom", 6, a_urfm) != (uint32_t)strlen(msg) || strcmp((const char*)(arena + urx_va), msg) != 0) {
        fprintf(stderr, "udp recvfrom mismatch\n"); return 47;
    }
    uint32_t a_clu1[1] = {usrv}, a_clu2[1] = {ucli};
    call_ws(p, "closesocket", 1, a_clu1);
    call_ws(p, "closesocket", 1, a_clu2);

    call_ws(p, "closesocket", 1, a_cl1);
    call_ws(p, "closesocket", 1, a_cl2);
    call_ws(p, "closesocket", 1, a_cl3);
    if (wa_net_has_active_session(p)) {
        fprintf(stderr, "wa_net_has_active_session() should be false after closing all TCP sockets\n"); return 54;
    }
    call_ws(p, "WSACleanup", 0, NULL);

    printf("[WA NetLoopback] PASS: TCP_NODELAY + wa_net_wait_us (%.3f ms) + priority 0x47b + RTT=%d ms + active_session lifecycle + UDP on port %u!\n",
           wake_ms, rtt_ms, host_port);
    fflush(stdout);
    wa_process_destroy(p);
    free(p);
    munmap(arena, WA_ARENA_SIZE);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "--net-loopback") == 0) {
        return run_net_loopback_test();
    }
    if (argc < 3 || (strcmp(argv[1], "--boot") != 0 && strcmp(argv[1], "--display") != 0 &&
                     strcmp(argv[1], "--playtest") != 0 && strcmp(argv[1], "--verify-saves") != 0 &&
                     strcmp(argv[1], "--quit") != 0 && strcmp(argv[1], "--modes-smoke") != 0 &&
                     strcmp(argv[1], "--lan-host") != 0 && strcmp(argv[1], "--lan-join") != 0)) {
        fprintf(stderr, "Usage: %s --boot|--display|--playtest|--verify-saves|--quit|--modes-smoke|--lan-host|--lan-join|--net-loopback <game_dir> [...]\n", argv[0]);
        return 1;
    }
    const char* game_dir = argv[2];
    if (strcmp(argv[1], "--display") == 0 && argc >= 4) g_dump_ppm = argv[3];
    if (strcmp(argv[1], "--playtest") == 0) {
        g_playtest = true;
        if (argc >= 4) g_out_dir = argv[3];
    }
    if (strcmp(argv[1], "--verify-saves") == 0) {
        g_verify_saves = true;
    }
    if (strcmp(argv[1], "--quit") == 0) {
        g_test_quit = true;
    }
    if (strcmp(argv[1], "--modes-smoke") == 0) {
        g_modes_smoke = true;
        if (argc >= 4) g_out_dir = argv[3];
    }
    if (strcmp(argv[1], "--lan-host") == 0) {
        g_lan_host = true;
        if (argc >= 4) g_out_dir = argv[3];
    }
    if (strcmp(argv[1], "--lan-join") == 0) {
        g_lan_join = true;
        g_lan_join_ip = (argc >= 4) ? argv[3] : "127.0.0.1";
        if (argc >= 5) g_out_dir = argv[4];
    }
    const char* save_dir = getenv("WA_SAVE_DIR");
    char tmp_save[256];
    if (!save_dir || !save_dir[0]) {
        const char* td = getenv("TMPDIR");
        snprintf(tmp_save, sizeof(tmp_save), "%s/wa_host_save", td ? td : ".");
        save_dir = tmp_save;
    }

    uint8_t* arena = (uint8_t*)mmap(NULL, WA_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) { perror("mmap"); return 1; }

    FILE* f = fopen("exe/image.bin", "rb");
    if (!f) { perror("open exe/image.bin"); return 1; }
    size_t got = fread(arena + WA_EXE_IMAGE_BASE, 1, WA_EXE_IMAGE_SIZE, f);
    fclose(f);
    if (got != WA_EXE_IMAGE_SIZE) {
        fprintf(stderr, "image.bin size mismatch: %zu vs %u\n", got, WA_EXE_IMAGE_SIZE);
        return 1;
    }

    WAProcess* p = (WAProcess*)calloc(1, sizeof(WAProcess));
    wa_process_init(p, arena, game_dir, save_dir);
    p->exit_jump = &g_exit_jmp;
    p->on_present = on_present;
    p->on_idle = on_idle;

    printf("Booting Worms Armageddon 3.8.1 (entry=0x%08x)...\n", WA_EXE_ENTRY);
    fflush(stdout);
    if (setjmp(g_exit_jmp) == 0) {
        push32(&p->cpu, 0u);
        recomp_dispatch(&p->cpu, WA_EXE_ENTRY);
        printf("WA entry returned cleanly.\n");
    } else {
        printf("WA boot completed via exit jump.\n");
    }

    wa_process_destroy(p);
    free(p);

    if (g_verify_saves) {
        char reg_path[512];
        snprintf(reg_path, sizeof(reg_path), "%s/wa_registry.ini", save_dir);
        FILE* rf = fopen(reg_path, "rb");
        if (!rf) { fprintf(stderr, "[WA SaveTest] FAIL: %s not created!\n", reg_path); return 5; }
        fseek(rf, 0, SEEK_END); long rsz = ftell(rf); fclose(rf);
        if (rsz < 100) { fprintf(stderr, "[WA SaveTest] FAIL: %s too small (%ld B)\n", reg_path, rsz); return 6; }
        // Relaunch a second WAProcess against the same save_dir to verify clean reload
        WAProcess* p2 = (WAProcess*)calloc(1, sizeof(WAProcess));
        g_idle_ticks = 0;
        memset(arena, 0, WA_ARENA_SIZE);
        FILE* f2 = fopen("exe/image.bin", "rb");
        if (!f2 || fread(arena + WA_EXE_IMAGE_BASE, 1, WA_EXE_IMAGE_SIZE, f2) != WA_EXE_IMAGE_SIZE) return 7;
        fclose(f2);
        wa_process_init(p2, arena, game_dir, save_dir);
        p2->exit_jump = &g_exit_jmp;
        p2->on_present = on_present;
        p2->on_idle = on_idle;
        if (setjmp(g_exit_jmp) == 0) {
            push32(&p2->cpu, 0u);
            recomp_dispatch(&p2->cpu, WA_EXE_ENTRY);
        }
        printf("[WA SaveTest] PASS: registry (%ld B) + User/ overlay persisted and reloaded cleanly (presents=%llu)\n",
               rsz, (unsigned long long)p2->present_count);
        wa_process_destroy(p2);
        free(p2);
    }

    munmap(arena, WA_ARENA_SIZE);
    return 0;
}
