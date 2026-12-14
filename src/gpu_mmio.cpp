#include "gpu_mmio.h"
#include "native_renderer.h"
#include "logging.h"

namespace mcla::gpu {

static GpuHooks g_hooks;

static PPCFunc* orig_sub_824238E0 = nullptr;
static PPCFunc* orig_sub_82422EF8 = nullptr;

static int g_bitstreamWriteCount = 0;

static const char* MmioAddrSpace(uint32_t a, uint32_t* physForm) {
    if (a == 0) { *physForm = 0; return "null"; }
    if (a < 0x20000000u)          { *physForm = a | 0xC0000000u; return "PHYS"; }
    if (a >= 0xC0000000u)         { *physForm = a & ~0xC0000000u; return "KERNEL-VA"; }
    if ((a & 0xFFFF0000u) == 0x7FC80000u ||
        (a & 0xFFFF0000u) == 0xFFC80000u) { *physForm = a; return "MMIO"; }
    *physForm = a;
    return "CACHED";
}

PPC_FUNC_IMPL(gpu_MmioWriteHook) {
    g_bitstreamWriteCount++;

    if (g_bitstreamWriteCount <= 5 || (g_bitstreamWriteCount % 1000 == 0)) {
        uint32_t mgr       = ctx.r3.u32;
        uint32_t writePtr  = ctx.r4.u32;
        uint32_t bitstream = ctx.r5.u32;
        uint32_t bsSize    = ctx.r6.u32;

        uint32_t mgrPhys = 0, bsPhys = 0;
        const char* mgrSpace = MmioAddrSpace(mgr, &mgrPhys);
        const char* bsSpace  = MmioAddrSpace(bitstream, &bsPhys);

        MCLA_LOG_INFO("sub_824238E0[%d] mgr=0x%08X(%s,phys=0x%08X) wptr=0x%08X "
                      "bs=0x%08X(%s,phys=0x%08X) sz=%u lr=0x%08X",
                    g_bitstreamWriteCount, mgr, mgrSpace, mgrPhys, writePtr,
                    bitstream, bsSpace, bsPhys, bsSize,
                    static_cast<uint32_t>(ctx.lr));
    }

    if (g_hooks.onGpuKick)
        g_hooks.onGpuKick(ctx);

    if (orig_sub_824238E0) orig_sub_824238E0(ctx, base);
}

PPC_FUNC_IMPL(gpu_MmioWriteHelperHook) {
    if (g_hooks.onGpuKick) g_hooks.onGpuKick(ctx);
    if (orig_sub_82422EF8) orig_sub_82422EF8(ctx, base);
}

void NotifyGpuSubmit(PPCContext& ctx, uint8_t*) {
    if (g_hooks.onDrawCall) g_hooks.onDrawCall(ctx);
}

void InstallGpuHooks(mcla::App::FunctionDispatcher* dispatcher, const GpuHooks& hooks) {
    g_hooks = hooks;

    orig_sub_824238E0 = dispatcher->GetFunction(0x824238E0);
    orig_sub_82422EF8 = dispatcher->GetFunction(0x82422EF8);

    dispatcher->SetFunction(0x824238E0, gpu_MmioWriteHook);
    dispatcher->SetFunction(0x82422EF8, gpu_MmioWriteHelperHook);

    MCLA_LOG_WARN("GPU hooks installed: 4 intercept+passthrough; submit is "
                  "renderer-owned. F-612: the live MMIO aperture is NOT these "
                  "hooks - it is guest_memory.cpp:342 -> CpMmioWrite "
                  "(gpu_cp.cpp:2206); a 'sub_824238E0' line here means the "
                  "producer finally fired and the F-612 alias census starts.");

    MCLA_LOG_WARN("F640-PHYSALIAS phase=gpu_mmio site=gpu_mmio.cpp:83(MmioAddrSpace) "
                  "adopted=0 attempts=0 role=LABEL-ONLY reads_no_memory "
                  "physForm=pa|0xC0000000_is_the_C_VIEW_address_0x20000000_above_the_pool_byte "
                  "NOT_translated_here_writers_are_elsewhere");

}

}
