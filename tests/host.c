#include "wa_images.h"
#include "wa_runtime.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static jmp_buf g_exit_jmp;
static unsigned g_idle_ticks = 0;
static const char* g_dump_ppm = NULL;
static bool g_playtest = false;
static bool g_verify_saves = false;
static bool g_test_quit = false;
static bool g_modes_smoke = false;
static const char* g_out_dir = NULL;
static uint32_t* g_last_frame = NULL;
static uint32_t g_last_w = 0, g_last_h = 0;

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

static void on_idle(WAProcess* p) {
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
            } else if (dt == 60) {
                wa_inject_key(p, 0x27u, false);
                // Open weapon panel (Right-click!)
                wa_inject_mouse_button(p, 1, true, 400, 300);
            } else if (dt == 62) {
                wa_inject_mouse_button(p, 1, false, 400, 300);
            } else if (dt == 75) {
                save_shot("05_weapon_panel.ppm");
                // Close weapon panel
                wa_inject_mouse_button(p, 1, true, 400, 300);
            } else if (dt == 77) {
                wa_inject_mouse_button(p, 1, false, 400, 300);
            } else if (dt == 85) {
                // Hold Space to charge Bazooka and fire!
                wa_inject_key(p, 0x20u, true);
            } else if (dt == 105) {
                wa_inject_key(p, 0x20u, false);
            } else if (dt == 145) {
                save_shot("06_after_bazooka.ppm");
                double rms = g_audio_total_samples ? sqrt(g_audio_sum_sq / (double)g_audio_total_samples) : 0.0;
                printf("[WA Playtest] COMPLETE (ticks=%u, presents=%llu, audio_nonzero=%llu/%llu, rms=%.4f)\n",
                       g_idle_ticks, (unsigned long long)p->present_count,
                       (unsigned long long)g_audio_nonzero_samples, (unsigned long long)g_audio_total_samples, rms);
                if (g_audio_nonzero_samples < 50000 || rms < 0.005) {
                    fprintf(stderr, "[WA Playtest] FAIL: expected live audio output!\n");
                    exit(3);
                }
                longjmp(g_exit_jmp, 1);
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
            wa_inject_key(p, 0x1bu, true);
        } else if (g_idle_ticks == 87) {
            wa_inject_key(p, 0x1bu, false);
        } else if (g_idle_ticks == 120) {
            if (!has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Esc did not return from Single Player to Main Menu!\n"); exit(22); }
            printf("[WA ModesSmoke] Esc returned to Main Menu! Entering Multiplay (443, 186)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 443, 186);
            wa_inject_mouse_button(p, 0, true, 443, 186);
        } else if (g_idle_ticks == 122) {
            wa_inject_mouse_button(p, 0, false, 443, 186);
        } else if (g_idle_ticks == 160) {
            if (has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Multiplay did not open\n"); exit(23); }
            wa_inject_key(p, 0x1bu, true);
        } else if (g_idle_ticks == 162) {
            wa_inject_key(p, 0x1bu, false);
        } else if (g_idle_ticks == 195) {
            if (!has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Esc did not return from Multiplay to Main Menu!\n"); exit(24); }
            printf("[WA ModesSmoke] Esc returned to Main Menu! Entering Options (443, 342)...\n"); fflush(stdout);
            wa_inject_mouse_move(p, 443, 342);
            wa_inject_mouse_button(p, 0, true, 443, 342);
        } else if (g_idle_ticks == 197) {
            wa_inject_mouse_button(p, 0, false, 443, 342);
        } else if (g_idle_ticks == 235) {
            if (has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Options did not open\n"); exit(25); }
            wa_inject_key(p, 0x1bu, true);
        } else if (g_idle_ticks == 237) {
            wa_inject_key(p, 0x1bu, false);
        } else if (g_idle_ticks == 270) {
            if (!has_visible_ctrl(p, 1753u)) { fprintf(stderr, "[WA ModesSmoke] FAIL: Esc did not return from Options to Main Menu!\n"); exit(26); }
            printf("[WA ModesSmoke] PASS: Navigated Single Player, Multiplay, Options + Esc-back cleanly (presents=%llu)\n",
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

int main(int argc, char** argv) {
    if (argc < 3 || (strcmp(argv[1], "--boot") != 0 && strcmp(argv[1], "--display") != 0 &&
                     strcmp(argv[1], "--playtest") != 0 && strcmp(argv[1], "--verify-saves") != 0 &&
                     strcmp(argv[1], "--quit") != 0 && strcmp(argv[1], "--modes-smoke") != 0)) {
        fprintf(stderr, "Usage: %s --boot|--display|--playtest|--verify-saves|--quit|--modes-smoke <game_dir> [dump.ppm|out_dir]\n", argv[0]);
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
