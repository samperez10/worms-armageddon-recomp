#include "wa_runtime.h"
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Deterministic lock-step cooperative coroutine engine for Worms Armageddon's CPU AI
// scheduler (sub_564760 = step/resume, sub_564730 = yield).
//
// Strictly ONE thread accesses WAProcess / CpuContext at any instant:
//   - Main thread saves its CpuContext, loads the AI slot's CpuContext into p->cpu,
//     signals the AI worker thread, and blocks on condvar until the AI yields or completes.
//   - AI worker runs this->vtable[7]() directly with ctx == &p->cpu (so all (WAProcess*)ctx
//     Win32/runtime calls work seamlessly!) on a dedicated 1 MB guest stack in the upper arena.
//   - Works identically on Linux x86_64 and Android ARM64 (no ucontext.h or assembly needed).

#define WA_MAX_COROS         16
#define WA_CORO_STACK_BASE   0x21000000u
#define WA_CORO_STACK_STRIDE 0x00100000u

enum {
    CORO_TURN_MAIN   = 0,
    CORO_TURN_WORKER = 1,
};

typedef struct {
    bool used;
    bool finished;
    bool abort_req;
    bool exited;
    uint32_t obj_va;
    WAProcess* proc;
    CpuContext coro_cpu;
    jmp_buf abort_jb;
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int turn;
} WACoroSlot;

typedef struct {
    WACoroSlot slots[WA_MAX_COROS];
    WACoroSlot* running_slot;
} WACoroState;

static WACoroState* ensure_coro_state(WAProcess* p) {
    if (!p->coro_state) {
        p->coro_state = calloc(1, sizeof(WACoroState));
    }
    return (WACoroState*)p->coro_state;
}

static void abort_and_join_slot(WACoroSlot* sl) {
    if (!sl || !sl->used) return;
    pthread_mutex_lock(&sl->mu);
    sl->abort_req = true;
    sl->turn = CORO_TURN_WORKER;
    pthread_cond_signal(&sl->cv);
    pthread_mutex_unlock(&sl->mu);
    pthread_join(sl->thread, NULL);
    pthread_cond_destroy(&sl->cv);
    pthread_mutex_destroy(&sl->mu);
    memset(sl, 0, sizeof(*sl));
}

void wa_coroutine_destroy_all(WAProcess* p) {
    WACoroState* st = (WACoroState*)p->coro_state;
    if (!st) return;
    for (int i = 0; i < WA_MAX_COROS; i++) {
        if (st->slots[i].used) {
            abort_and_join_slot(&st->slots[i]);
        }
    }
    free(st);
    p->coro_state = NULL;
}

static void* coro_worker_fn(void* arg) {
    WACoroSlot* sl = (WACoroSlot*)arg;
    WAProcess* p = sl->proc;

    pthread_mutex_lock(&sl->mu);
    while (sl->turn != CORO_TURN_WORKER && !sl->abort_req) {
        pthread_cond_wait(&sl->cv, &sl->mu);
    }
    bool aborted = sl->abort_req;
    pthread_mutex_unlock(&sl->mu);
    if (aborted) return NULL;

    if (setjmp(sl->abort_jb) == 0) {
        uint32_t this_va = sl->obj_va;
        uint32_t vtbl = mem_rd32(p->cpu.mem, this_va);
        uint32_t run_fn = vtbl ? mem_rd32(p->cpu.mem, vtbl + 0x1cu) : 0u;
        mem_wr32(p->cpu.mem, this_va + 0x34u, 1u);
        mem_wr32(p->cpu.mem, this_va + 0xb8u, 1u);
        if (run_fn) {
            p->cpu.ecx = this_va;
            push32(&p->cpu, 0xdeadf020u);
            recomp_dispatch(&p->cpu, run_fn);
        }
        mem_wr32(p->cpu.mem, this_va + 0xb8u, 0u);
        mem_wr32(p->cpu.mem, this_va + 0x34u, 2u);
    } else {
        if (!sl->abort_req) {
            sl->exited = true;
        }
    }

    pthread_mutex_lock(&sl->mu);
    sl->finished = true;
    sl->coro_cpu = p->cpu;
    sl->turn = CORO_TURN_MAIN;
    pthread_cond_signal(&sl->cv);
    pthread_mutex_unlock(&sl->mu);
    return NULL;
}

static void wa_coroutine_step(WAProcess* p, uint32_t this_va) {
    WACoroState* st = ensure_coro_state(p);
    uint32_t state = mem_rd32(p->cpu.mem, this_va + 0x34u);

    if (state == 2u) {
        wa_ret(&p->cpu, 1, 0u);
        return;
    }
    if (state > 2u) {
        mem_wr32(p->cpu.mem, this_va + 0x34u, 2u);
        wa_ret(&p->cpu, 1, 1u);
        return;
    }

    WACoroSlot* sl = NULL;
    if (state == 0u) {
        // Reclaim any abandoned slot that previously lived at this_va
        for (int i = 0; i < WA_MAX_COROS; i++) {
            if (st->slots[i].used && st->slots[i].obj_va == this_va) {
                abort_and_join_slot(&st->slots[i]);
            }
        }
        int idx = -1;
        for (int i = 0; i < WA_MAX_COROS; i++) {
            if (!st->slots[i].used) { idx = i; break; }
        }
        if (idx < 0) {
            mem_wr32(p->cpu.mem, this_va + 0x34u, 2u);
            wa_ret(&p->cpu, 1, 0u);
            return;
        }
        sl = &st->slots[idx];
        memset(sl, 0, sizeof(*sl));
        sl->used = true;
        sl->obj_va = this_va;
        sl->proc = p;
        sl->turn = CORO_TURN_MAIN;
        pthread_mutex_init(&sl->mu, NULL);
        pthread_cond_init(&sl->cv, NULL);

        uint32_t stack_lo = WA_CORO_STACK_BASE + (uint32_t)idx * WA_CORO_STACK_STRIDE;
        uint32_t stack_hi = stack_lo + WA_CORO_STACK_STRIDE - 64u;
        mem_wr32(p->cpu.mem, this_va + 0xbcu, stack_hi);
        mem_wr32(p->cpu.mem, this_va + 0xc0u, stack_lo + 4096u);

        sl->coro_cpu = p->cpu;
        sl->coro_cpu.esp = stack_hi;
        sl->coro_cpu.ebp = stack_hi;
        sl->coro_cpu.jumps = NULL;
        sl->coro_cpu.fs0 = UINT32_MAX;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
        int rc = pthread_create(&sl->thread, &attr, coro_worker_fn, sl);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            pthread_cond_destroy(&sl->cv);
            pthread_mutex_destroy(&sl->mu);
            memset(sl, 0, sizeof(*sl));
            mem_wr32(p->cpu.mem, this_va + 0x34u, 2u);
            wa_ret(&p->cpu, 1, 0u);
            return;
        }
    } else {
        for (int i = 0; i < WA_MAX_COROS; i++) {
            if (st->slots[i].used && st->slots[i].obj_va == this_va) {
                sl = &st->slots[i];
                break;
            }
        }
        if (!sl) {
            mem_wr32(p->cpu.mem, this_va + 0x34u, 2u);
            wa_ret(&p->cpu, 1, 0u);
            return;
        }
    }

    CpuContext saved_caller = p->cpu;
    jmp_buf* saved_exit = p->exit_jump;
    WACoroSlot* prev_running = st->running_slot;

    st->running_slot = sl;
    p->cpu = sl->coro_cpu;
    p->exit_jump = &sl->abort_jb;
    mem_wr32(p->cpu.mem, this_va + 0xb8u, 1u);

    pthread_mutex_lock(&sl->mu);
    sl->turn = CORO_TURN_WORKER;
    pthread_cond_signal(&sl->cv);
    while (sl->turn != CORO_TURN_MAIN) {
        pthread_cond_wait(&sl->cv, &sl->mu);
    }
    pthread_mutex_unlock(&sl->mu);

    st->running_slot = prev_running;
    p->exit_jump = saved_exit;
    bool did_exit = sl->exited;
    bool is_done = sl->finished;
    p->cpu = saved_caller;
    mem_wr32(p->cpu.mem, this_va + 0xb8u, 0u);

    if (is_done) {
        pthread_join(sl->thread, NULL);
        pthread_cond_destroy(&sl->cv);
        pthread_mutex_destroy(&sl->mu);
        memset(sl, 0, sizeof(*sl));
    }
    if (did_exit && p->exit_jump) {
        longjmp(*p->exit_jump, 1);
    }
    wa_ret(&p->cpu, 1, 1u);
}

static void wa_coroutine_yield(WAProcess* p, uint32_t this_va) {
    WACoroState* st = (WACoroState*)p->coro_state;
    WACoroSlot* sl = st ? st->running_slot : NULL;
    if (!sl && st) {
        for (int i = 0; i < WA_MAX_COROS; i++) {
            if (st->slots[i].used && st->slots[i].obj_va == this_va) {
                sl = &st->slots[i];
                break;
            }
        }
    }
    wa_ret(&p->cpu, 1, 0u);
    if (!sl) return;

    sl->coro_cpu = p->cpu;

    pthread_mutex_lock(&sl->mu);
    sl->turn = CORO_TURN_MAIN;
    pthread_cond_signal(&sl->cv);
    while (sl->turn != CORO_TURN_WORKER && !sl->abort_req) {
        pthread_cond_wait(&sl->cv, &sl->mu);
    }
    bool aborted = sl->abort_req;
    pthread_mutex_unlock(&sl->mu);

    if (aborted) {
        longjmp(sl->abort_jb, 1);
    }
}

static inline bool wa_hook_ptr_ok(uint32_t va, uint32_t size) {
    return va >= 0x00010000u && size <= WA_ARENA_SIZE && va <= WA_ARENA_SIZE - size;
}

bool recomp_cheat_hook(CpuContext* ctx, uint32_t va, void (*orig)(CpuContext*)) {
    WAProcess* p = (WAProcess*)ctx;
    if (va == 0x00564760u) {
        wa_coroutine_step(p, wa_arg(ctx, 0));
        return true;
    }
    if (va == 0x00564730u) {
        wa_coroutine_yield(p, wa_arg(ctx, 0));
        return true;
    }
    // Hide desktop red pointer arrow in Weapon Panel (z=0xa000, sprite 0x20..0x25)
    // while keeping battlefield targeting crosshairs (Airstrike/Teleport/Homing) visible.
    if (va == 0x00541fe0u) {
        if (p->hide_cursor) {
            uint32_t z = wa_arg(ctx, 3);
            uint32_t sid = wa_arg(ctx, 2) & 0x00ffffffu;
            if (z == 0x0000a000u && sid >= 0x20u && sid <= 0x25u) {
                wa_ret(ctx, 4, 0u);
                return true;
            }
        }
        return false;
    }
    // Hide desktop red pointer arrow in Esc Pause Menu & Confirm Popup while preserving
    // box rendering, Volume slider, and button hover highlights.
    if (va == 0x00535046u) {
        if (p->hide_cursor && wa_hook_ptr_ok(ctx->esi, 0x450u)) {
            uint32_t session = ctx->esi;
            uint32_t saved_state = mem_rd32(ctx->mem, session + 0x434u);
            if (saved_state == 1u || saved_state == 2u) {
                mem_wr32(ctx->mem, session + 0x434u, 0u);
                orig(ctx);
                mem_wr32(ctx->mem, session + 0x434u, saved_state);
                return true;
            }
        }
        return false;
    }
    // Replace broken Windows "Minimize Game" (button ID 3) in Esc Pause Menu with "Resume Game"
    if (va == 0x005408f0u) {
        uint32_t btn_id = wa_arg(ctx, 0);
        uint32_t slider_ptr = wa_arg(ctx, 4);
        if (btn_id == 3u && slider_ptr == 0u) {
            if (!p->resume_str_va) {
                uint32_t va_str = wa_heap_alloc(p, 32u, true);
                if (va_str) {
                    memcpy(ctx->mem + va_str, "Resume Game", 12u);
                    p->resume_str_va = va_str;
                }
            }
            if (p->resume_str_va) {
                mem_wr32(ctx->mem, ctx->esp + 8u, p->resume_str_va);
            }
        }
        return false;
    }
    // Turn Esc Pause Menu button ID 3 click from Win32 minimize into clean Resume Game
    if (va == 0x00535b10u) {
        uint32_t session = ctx->edi;
        uint32_t app_ptr = mem_rd32(ctx->mem, 0x007a0884u);
        uint32_t prev_min = wa_hook_ptr_ok(app_ptr, 0x70u) ? mem_rd32(ctx->mem, app_ptr + 0x68u) : 0u;
        orig(ctx);
        app_ptr = mem_rd32(ctx->mem, 0x007a0884u);
        if (wa_hook_ptr_ok(app_ptr, 0x70u)) {
            uint32_t cur_min = mem_rd32(ctx->mem, app_ptr + 0x68u);
            if (cur_min != prev_min && cur_min != 0u) {
                mem_wr32(ctx->mem, app_ptr + 0x68u, 0u);
                if (wa_hook_ptr_ok(session, 0x450u)) {
                    mem_wr32(ctx->mem, session + 0x434u, 0u);
                }
            }
        }
        return true;
    }
    // Track active cam_mgr (0x554520) and turn_mgr (0x55a0c0) for 1:1 camera pan & targeting
    if (va == 0x00554520u) {
        uint32_t cm = wa_arg(ctx, 0);
        if (wa_hook_ptr_ok(cm, 0xc0u)) {
            p->active_cam_mgr = cm;
        }
        return false;
    }
    if (va == 0x0055a0c0u) {
        uint32_t tm = wa_arg(ctx, 0);
        if (wa_hook_ptr_ok(tm, 0x420u) && mem_rd32(ctx->mem, tm + 0x3cu) != 0u) {
            p->active_turn_mgr = tm;
        }
        return false;
    }
    // WA.exe GameNet 50Hz tick (CGameNetTCP::Tick 0x58c3d0 + CGameNet::Tick base 0x53dfd0):
    // 1) Clamp hardcoded 1999 dial-up packet batching countdown ([ecx+0x1c] = 50..100 ticks = 1..2s)
    //    to 0 so queued move/aim/attack commands flush on the very same 20ms tick (50x-100x faster,
    //    zero empty packets when idle, 100% LZSS framing & <75% backpressure preserved, 100% PC WA v3.8.1 compatible).
    // 2) For Host CGameNetTCP (0x58c3d0, [self+0xc] == 0), sanitize any peer slot with a NULL
    //    peer_sockets[i-1] pointer to disconnected (-2) so peer drops never crash Host.
    if (va == 0x0058c3d0u || va == 0x0053dfd0u) {
        uint32_t self = ctx->ecx;
        if (wa_hook_ptr_ok(self, 0x24u)) {
            mem_wr32(ctx->mem, self + 0x1cu, 0u);
        }
        if (va == 0x0058c3d0u && wa_hook_ptr_ok(self, 0xf38u) &&
            mem_rd32(ctx->mem, self + 0x0cu) == 0u) {
            int32_t npeers = (int32_t)mem_rd32(ctx->mem, self + 0xf30u);
            if (npeers > 0 && npeers <= 12) {
                for (int32_t i = 0; i < npeers; i++) {
                    uint32_t st_va = self + 0xed0u + (uint32_t)i * 4u;
                    int32_t st_val = (int32_t)mem_rd32(ctx->mem, st_va);
                    if (st_val >= -1) {
                        uint32_t psock = mem_rd32(ctx->mem, self + 0xf00u + (uint32_t)i * 4u);
                        if (!wa_hook_ptr_ok(psock, 0x0cu) || mem_rd32(ctx->mem, psock) == 0u) {
                            mem_wr32(ctx->mem, st_va, 0xfffffffeu); // -2 disconnected
                        }
                    }
                }
            }
        }
        orig(ctx);
        if (wa_hook_ptr_ok(self, 0x24u)) {
            mem_wr32(ctx->mem, self + 0x1cu, 0u);
        }
        return true;
    }
    return false;
}
