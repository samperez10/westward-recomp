#include "recomp_runtime.h"
#include "ww_images.h"
#include "ww_runtime.h"
#include <stdio.h>
#include <stdlib.h>

void ww_exe_dispatch(CpuContext* ctx, uint32_t va);

void recomp_dispatch_external(CpuContext* ctx, uint32_t va) {
    WWProcess* p = (WWProcess*)ctx;
    if (ww_securom_f_dispatch(p, va)) return;
    if (ww_dispatch_external(p, va)) return;
    recomp_unimplemented(ctx, va, "unresolved indirect call target");
}

void recomp_dispatch(CpuContext* ctx, uint32_t va) {
    if (va - WW_EXE_IMAGE_BASE < WW_EXE_IMAGE_SIZE) {
        // Fast check for the 5 SecuROM Idiom F helpers (0x0053c980..0x0053ddf0)
        if (__builtin_expect((va & 0xFFFF0000u) == 0x00530000u, 0)) {
            if (ww_securom_f_dispatch((WWProcess*)ctx, va)) return;
        }
        ww_exe_dispatch(ctx, va);
    } else {
        recomp_dispatch_external(ctx, va);
    }
}

void recomp_import_call(CpuContext* ctx, uint32_t iat_va, const char* dll, const char* sym) {
    (void)iat_va;
    WWProcess* p = (WWProcess*)ctx;
    if (ww_gapidraw_call(p, dll, sym)) return;
    if (ww_bass_call(p, dll, sym)) return;
    if (ww_zlib_call(p, dll, sym)) return;
    if (ww_gdi_call(p, dll, sym)) return;
    if (ww_win32_call(p, dll, sym)) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "unimplemented import %s!%s", dll ? dll : "?", sym ? sym : "?");
    recomp_unimplemented(ctx, iat_va, msg);
}

void recomp_cpuid(CpuContext* ctx) {
    uint32_t leaf = ctx->eax;
    if (leaf == 0) {
        ctx->eax = 1;
        ctx->ebx = 0x756e6547u; // "Genu"
        ctx->edx = 0x49656e69u; // "ineI"
        ctx->ecx = 0x6c65746eu; // "ntel"
    } else if (leaf == 1) {
        ctx->eax = 0x000006F6u;
        ctx->ebx = 0;
        ctx->ecx = 0;
        ctx->edx = (1u << 0) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26);
    } else {
        ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0;
    }
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* msg) {
    WWProcess* p = (WWProcess*)ctx;
    uint32_t ret0 = (ctx->esp >= WW_STACK_BASE && ctx->esp < WW_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp) : 0;
    uint32_t ret1 = (ctx->esp + 4 >= WW_STACK_BASE && ctx->esp + 4 < WW_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp + 4) : 0;
    uint32_t ret2 = (ctx->esp + 8 >= WW_STACK_BASE && ctx->esp + 8 < WW_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp + 8) : 0;
    uint32_t ret3 = (ctx->esp + 12 >= WW_STACK_BASE && ctx->esp + 12 < WW_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp + 12) : 0;
    snprintf(p->last_error, sizeof(p->last_error),
             "Trap at 0x%08x (ret=0x%08x esp=0x%08x eax=0x%08x ecx=0x%08x): %s",
             va, ret0, ctx->esp, ctx->eax, ctx->ecx, msg ? msg : "unknown");
    fprintf(stderr, "[WWRecomp] FATAL: %s [stk: %08x %08x %08x %08x]\n",
            p->last_error, ret0, ret1, ret2, ret3);
    if (p->on_error) p->on_error(p->cb_user, p->last_error);
    p->exited = true;
    p->exit_code = -1;
    if (p->exit_jb_valid) {
        longjmp(p->exit_jb, 1);
    }
    abort();
}
