#include "recomp_runtime.h"
#include "wa_images.h"
#include "wa_runtime.h"
#include <math.h>

void wa_exe_dispatch(CpuContext* ctx, uint32_t va);

void recomp_dispatch_external(CpuContext* ctx, uint32_t va) {
    if (!wa_dispatch_external((WAProcess*)ctx, va)) {
        recomp_unimplemented(ctx, va, "unresolved indirect call target");
    }
}

void recomp_dispatch(CpuContext* ctx, uint32_t va) {
    // MSVC CRT __trandisp1 (_CIexp) unlifted special-case stubs
    if (va == 0x00606fa1u || va == 0x006070e1u) {
        double x = fpu_pop(ctx);
        fpu_push(ctx, exp(x));
        (void)pop32(ctx);
        return;
    }
    if (va == 0x005e9dddu) {
        (void)fpu_pop(ctx);
        fpu_push(ctx, 1.0);
        (void)pop32(ctx);
        return;
    }
    if (va == 0x005e9de2u) {
        mem_wr8(ctx->mem, ctx->ebp - 0x90u, 7u);
        (void)pop32(ctx);
        return;
    }
    if (va - WA_EXE_IMAGE_BASE < WA_EXE_IMAGE_SIZE) {
        wa_exe_dispatch(ctx, va);
    } else {
        recomp_dispatch_external(ctx, va);
    }
}
