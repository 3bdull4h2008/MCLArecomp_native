#include "diag_threads.h"
#include "patches.h"
#include "hooks/hooks.h"
#include "app.h"
#include "cpu/ppc_context.h"
#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "gpu_cp.h"
#include "gpu_device.h"
#include "gpu_mmio.h"
#include "guest_memory.h"
#include "logging.h"
#include "native_renderer.h"
#include "render_queue.h"
#include "render_thread.h"
#include "renderer_mode.h"
#include "fs/vfs_rpf.h"

#include "kernel/memory.h"
#include "kernel/xbox.h"
#include "kernel/kernel_objects.h"

void SignalSchedulerTickPublic();

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <io.h>
#include <windows.h>

extern "C" uint32_t KeReleaseSemaphore(void *, uint32_t, uint32_t, uint32_t);

static mcla::App::FunctionDispatcher *g_dispatcher = nullptr;
static uint8_t *g_virtual_membase = nullptr;

namespace {
namespace {

std::atomic<uint32_t> s_routerCalls{0};
}

PPC_FUNC_IMPL(__imp__sub_821C2AB8);
PPC_FUNC(sub_821C2AB8) {
  const uint32_t lr_val = static_cast<uint32_t>(ctx.lr);
  const uint32_t n = s_routerCalls.fetch_add(1) + 1;
  if (n <= 16 || n % 1024 == 0) {
    MCLA_LOG_WARN("POOL-ROUTER #{} r3={:08X} r4={:08X} lr={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32, lr_val);
  }
  __imp__sub_821C2AB8(ctx, base);
}

static PPCFunc *g_original_GpuKick = nullptr;

static const std::chrono::steady_clock::time_point g_wallClockStart =
    std::chrono::steady_clock::now();

static uint64_t GetWallClockDeltaBits() {
  auto now = std::chrono::steady_clock::now();
  double elapsed =
      std::chrono::duration<double>(now - g_wallClockStart).count();
  float elapsedF = static_cast<float>(elapsed);
  double result = static_cast<double>(elapsedF);
  uint64_t bits;
  std::memcpy(&bits, &result, sizeof(bits));
  return bits;
}
}

static constexpr uint32_t TIMER_STR_30690 = 0x822A0E28;
static constexpr uint32_t TIMER_STR_30770 = 0x822A0E3C;
static constexpr uint32_t TIMER_STR_30850 = 0x822A0E50;
static constexpr uint32_t TIMER_STR_30930 = 0x822A0E64;
static constexpr uint32_t TIMER_STR_30A18 = 0x822A0E78;

static constexpr uint32_t TIMER_OBJ_PTR = 0x82C30990;
static constexpr uint32_t TIMEBASE_STORE = 0x82C30AB0;

static void TimerHookDispatch(mcla::native::PPCContext &ctx, uint8_t *base,
                              uint32_t nameStr, bool returnOne) {
  uint32_t timerObj = PPC_LOAD_U32(TIMER_OBJ_PTR);
  uint64_t deltaBits = GetWallClockDeltaBits();

  PPC_STORE_U64(TIMEBASE_STORE, PPC_QUERY_TIMEBASE());

  static int timerCount = 0;
  timerCount++;

  mcla::gpu::CpAdvanceGuestPublication(1);

  if (timerObj) {
    if (timerCount <= 10) {
      MCLA_LOG_INFO(
          "Timer ARMED: obj=0x{:08X} name=0x{:08X} deltaBits=0x{:016X}",
          timerObj, nameStr, deltaBits);
    }
    ctx.r3.u64 = timerObj;
    ctx.r4.u64 = nameStr;
    ctx.r5.u64 = deltaBits;
    sub_821BE860(ctx, base);
    if (returnOne)
      ctx.r3.u64 = 1;
  } else {
    if (timerCount <= 10) {
      MCLA_LOG_INFO(
          "Timer UNARMED: name=0x{:08X} deltaBits=0x{:016X} origR3=0x{:08X}",
          nameStr, deltaBits, ctx.r3.u32);
    }
    uint32_t origR3 = ctx.r3.u32;
    ctx.r3.u64 = nameStr;
    ctx.r4.u64 = deltaBits;
    ctx.r5.u64 = origR3;
    sub_823D9750(ctx, base);
  }
}

extern "C" void hk_sub_82130690(mcla::native::PPCContext &ctx, uint8_t *base);
extern "C" void hk_sub_82130770(mcla::native::PPCContext &ctx, uint8_t *base);
extern "C" void hk_sub_82130850(mcla::native::PPCContext &ctx, uint8_t *base);
extern "C" void hk_sub_82130930(mcla::native::PPCContext &ctx, uint8_t *base);
extern "C" void hk_sub_82130A18(mcla::native::PPCContext &ctx, uint8_t *base);
extern "C" void hk_sub_822A3998(mcla::native::PPCContext &ctx, uint8_t *base);

PPC_FUNC_IMPL(__imp__sub_821F9380);
PPC_FUNC_IMPL(__imp__sub_82553DD0);
PPC_FUNC_IMPL(__imp__sub_822A6CE0);
PPC_FUNC_IMPL(__imp__sub_822C9DB8);
PPC_FUNC_IMPL(__imp__sub_82693E10);
PPC_FUNC_IMPL(__imp__sub_825578B8);
PPC_FUNC_IMPL(__imp__sub_821FBAA8);
extern "C" void hk_sub_82554590(mcla::native::PPCContext &ctx, uint8_t *base);
PPC_FUNC_IMPL(__imp__sub_82554590);
PPC_FUNC_IMPL(__imp__sub_82554800);
extern "C" void hk_GpuKick(mcla::native::PPCContext &ctx, uint8_t *base);

extern "C" void hk_sub_82411840(mcla::native::PPCContext &ctx, uint8_t *base);

PPC_FUNC_IMPL(__imp__sub_82413660);
PPC_FUNC_IMPL(__imp__sub_82411840);

PPC_FUNC_IMPL(hk_sub_82130690) {
  TimerHookDispatch(ctx, base, TIMER_STR_30690, false);
}

PPC_FUNC_IMPL(hk_sub_82130770) {
  TimerHookDispatch(ctx, base, TIMER_STR_30770, false);
}

PPC_FUNC_IMPL(hk_sub_82130850) {
  TimerHookDispatch(ctx, base, TIMER_STR_30850, false);
}

PPC_FUNC_IMPL(hk_sub_82130930) {
  TimerHookDispatch(ctx, base, TIMER_STR_30930, true);
}

PPC_FUNC_IMPL(hk_sub_82130A18) {
  TimerHookDispatch(ctx, base, TIMER_STR_30A18, false);
}

static uint32_t g_press_start_shim_thunk = 0;

namespace {
constexpr uint32_t kEpt3SigRva = 0x1C25A;
constexpr uint32_t kEpt3PatchRva = 0x1C262;
constexpr uint32_t kEpt3EpilogueRva = 0x1CAA8;
constexpr uint8_t kEpt3Signature[] = {0x39, 0xCA, 0x0F, 0x86, 0xC6,
                                      0x00, 0x00, 0x00, 0x8B, 0x05};
constexpr size_t kEpt3SignatureLen = sizeof(kEpt3Signature);
}

static void MclaPatchSdkExecutePacketType3Overflow() {
  HMODULE mod = GetModuleHandleW(L"rexgpu-xenos.dll");
  if (!mod) {
    MCLA_LOG_ERROR("SDK overflow patch: rexgpu-xenos.dll not loaded");
    return;
  }
  uint8_t *base = reinterpret_cast<uint8_t *>(mod);
  uint8_t *sig = base + kEpt3SigRva;
  if (memcmp(sig, kEpt3Signature, kEpt3SignatureLen) != 0) {
    MCLA_LOG_ERROR("SDK overflow patch: signature mismatch at 0x1C25A; "
                   "DLL build differs from expected - not patching");
    return;
  }
  uint8_t *target = base + kEpt3PatchRva;
  uint8_t patch[18];
  patch[0] = 0x8B;
  patch[1] = 0x43;
  patch[2] = 0x10;
  patch[3] = 0x89;
  patch[4] = 0x43;
  patch[5] = 0x0C;
  patch[6] = 0x41;
  patch[7] = 0xC7;
  patch[8] = 0xC6;
  patch[9] = 0x01;
  patch[10] = 0x00;
  patch[11] = 0x00;
  patch[12] = 0x00;
  patch[13] = 0xE9;
  int64_t rel = (base + kEpt3EpilogueRva) - (target + 18);
  memcpy(patch + 14, &rel, 4);
  DWORD old;
  if (!VirtualProtect(target, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
    MCLA_LOG_ERROR("SDK overflow patch: VirtualProtect failed ({})",
                   GetLastError());
    return;
  }
  memcpy(target, patch, sizeof(patch));
  FlushInstructionCache(GetCurrentProcess(), target, sizeof(patch));
  DWORD dummy;
  VirtualProtect(target, sizeof(patch), old, &dummy);
  MCLA_LOG_WARN("SDK overflow patch applied at 0x1C262: ExecutePacketType3 "
                "overflow now drains ring + returns true (non-fatal)");
}

MCLA_CVAR_STRING(mcla_patch_groups, "all", "MCLA Renderer",
                 "Which hook groups to install: all|none|sdk,guest,native");
MCLA_CVAR_BOOL(tu83_manual_spawn, false, "MCLA Kernel",
               "Enable manual TU83 worker spawn (EXPERIMENTAL - workaround for "
               "missing async trigger, defaults OFF)");
bool BisectGroupEnabled(std::string_view group) {
  const std::string_view groups = MCLA_CVAR_GET_STRING(mcla_patch_groups);
  if (groups == "all")
    return true;
  if (groups == "none")
    return false;
  size_t pos = 0;
  while (pos <= groups.size()) {
    size_t end = groups.find(',', pos);
    std::string_view item = groups.substr(pos, end == std::string_view::npos
                                                   ? std::string_view::npos
                                                   : end - pos);
    while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
      item.remove_prefix(1);
    while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
      item.remove_suffix(1);
    if (item == group)
      return true;
    if (end == std::string_view::npos)
      break;
    pos = end + 1;
  }
  return false;
}

void mcla_ApplyPatches(mcla::App::FunctionDispatcher *dispatcher) {
  MCLA_LOG_INFO("=== mcla_ApplyPatches ENTERED ===");
  const std::string_view groups = MCLA_CVAR_GET_STRING(mcla_patch_groups);
  MCLA_LOG_INFO("mcla_patch_groups = '{}'", groups);
  MCLA_LOG_INFO("BisectGroupEnabled('ke') = {} (dead group name: the KeWait hook it gated is deleted below)", BisectGroupEnabled("ke") ? "true" : "false");
  g_dispatcher = dispatcher;

  dispatcher->SetFunction(0x82554080, sub_82554080_stub);

  dispatcher->SetFunction(0x821BD618, sub_821BD618);

  mcla::native::RegisterGuestWatchRange(0x82839254u, 0x82839280u);

  const std::string_view mode = MCLA_CVAR_GET_STRING(renderer_mode);
  if (mode == "compat") {
    MCLA_LOG_WARN(
        "mcla_ApplyPatches: COMPAT mode - only 0x82554080 stub "
        "installed (backup 2026-07-16 parity); all guest patches skipped");
    return;
  }

  if (BisectGroupEnabled("sdk")) {
    MclaPatchSdkExecutePacketType3Overflow();
  }

  if (!BisectGroupEnabled("guest") && !BisectGroupEnabled("ke") &&
      !BisectGroupEnabled("fs") && !BisectGroupEnabled("in") &&
      !BisectGroupEnabled("gp") && !BisectGroupEnabled("ps")) {
    MCLA_LOG_WARN("mcla_patch_groups: no guest sub-group enabled - all guest "
                  "hooks (FS/input/GPU-kick/DPC/PressStart) skipped");
    MCLA_LOG_INFO("MCLA patches applied (stub only)");
    return;
  }

  if (BisectGroupEnabled("fs")) {
    MCLA_LOG_INFO(
        "mcla_patch_groups: fs group is a no-op -- the Nt* import thunks are "
        "owned by src/kernel/imports.cpp (RULE-4, 2026-09-28)");
  }

  if (BisectGroupEnabled("in")) {

    auto *ks = mcla::GetApp();
    if (ks) {
      g_virtual_membase = ks->GetPPCBase();
    }

    if (true) {
      mcla::gpu::CpInstallMmioRouting();
      mcla::gpu::InstallGpuHooks(dispatcher, mcla::gpu::GpuHooks{});

      g_original_GpuKick = dispatcher->GetFunction(0x82412710);
      if (g_original_GpuKick) {
        dispatcher->SetFunction(0x82412710, hk_GpuKick);
        MCLA_LOG_INFO("GPU Kick (sub_82412710) hooked for PM4 sanitization");
      } else {
        MCLA_LOG_WARN("GPU Kick (sub_82412710) not found in dispatcher");
      }
    }

    mcla::native::g_renderThread.start();
    MCLA_LOG_INFO("mcla_ApplyPatches: Render thread started (P4.5')");

    if (true) {
      dispatcher->SetFunction(0x82130690, hk_sub_82130690);
      dispatcher->SetFunction(0x82130770, hk_sub_82130770);
      dispatcher->SetFunction(0x82130850, hk_sub_82130850);
      dispatcher->SetFunction(0x82130930, hk_sub_82130930);
      dispatcher->SetFunction(0x82130A18, hk_sub_82130A18);
    }

    if (true) {
      g_press_start_shim_thunk =
          dispatcher->AllocateThunk(hk_press_start_shim, 0x82554080);
      if (g_press_start_shim_thunk == 0) {

        MCLA_LOG_ERROR("Press Start shim: no synthetic thunk available - "
                       "hook NOT registered");
      } else {
        dispatcher->SetFunction(g_press_start_shim_thunk, hk_press_start_shim);
        MCLA_LOG_INFO("Press Start shim thunk allocated+registered at 0x{:08X}",
                      g_press_start_shim_thunk);
      }
    }

    MCLA_LOG_WARN("X901-PROBES armed as compile-time PPC_FUNC overrides: "
                  "0x821F9380 (H1), 0x82693E10 (H2), 0x825578B8 (control), "
                  "0x821FBAA8 (H1 caller)");

    if (g_virtual_membase) {
      uint32_t cb2 = *(uint32_t *)(g_virtual_membase + 0x828DA3C4);
      MCLA_LOG_INFO("sub_82554590 callback at 0x828DA3C4 = 0x{:08X}", cb2);
    }

  }

  MCLA_LOG_INFO("MCLA patches applied (1 entry + 5 GPU hooks + 5 timer hooks + "
                "native renderer + screen hooks)");

  std::thread([ ] { mcla::diag::NameThisThread("patch-poke");
    std::this_thread::sleep_for(std::chrono::seconds(3));
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    void *sem_host = mem.Translate(0x40004D7C);
    if (sem_host) {

      SignalSchedulerTickPublic();
      MCLA_LOG_WARN("HOST-ONE-SHOT set scheduler-tick 0x40004D7C "
                    "(lr=0, host-origin, not a guest producer; F-316: 0 of "
                    "the polls satisfied)");
    } else {
      MCLA_LOG_ERROR("Failed to translate semaphore 0x40004D7C");
    }
  }).detach();
}

static constexpr uint32_t kMaxPm4Count = 0x800;
static constexpr uint32_t kPm4Type3Mask = 0xC0000000;
static constexpr uint32_t kPm4Type3Value = 0xC0000000;
static constexpr uint32_t kPm4OpcodeMask = 0x00007F00;
static constexpr uint32_t kPm4CountMask = 0x3FFF0000;
static constexpr uint32_t kPm4IndirectBufOpcode = 0x3F;

static void SanitizePm4Buffer(mcla::native::GuestMemoryView &view,
                              uint32_t base, uint32_t limit) {
  if (!base || base >= limit)
    return;
  uint32_t offset = 0;
  while (base + offset + 4 <= limit) {
    uint32_t header = 0;
    if (!view.ReadU32BE(base + offset, &header))
      break;
    if ((header & kPm4Type3Mask) != kPm4Type3Value) {
      offset += 4;
      continue;
    }
    uint32_t count = (header & kPm4CountMask) >> 16;
    uint32_t opcode = (header & kPm4OpcodeMask) >> 8;
    uint32_t packet_dwords = 1 + count;

    if (count > kMaxPm4Count) {
      uint32_t new_header = (header & ~kPm4CountMask) | (kMaxPm4Count << 16);
      view.WriteU32BE(base + offset, new_header);
      count = kMaxPm4Count;
      packet_dwords = 1 + count;
    }

    if (opcode == kPm4IndirectBufOpcode && count == 2) {
      uint32_t ib_base = 0, ib_dwords = 0;
      if (view.ReadU32BE(base + offset + 4, &ib_base) &&
          view.ReadU32BE(base + offset + 8, &ib_dwords)) {
        if (ib_dwords > kMaxPm4Count) {
          ib_dwords = kMaxPm4Count;
          view.WriteU32BE(base + offset + 8, ib_dwords);
        }
        if (ib_base && ib_dwords > 0) {
          SanitizePm4Buffer(view, ib_base, ib_base + ib_dwords * 4);
        }
      }
    }

    offset += packet_dwords * 4;
    if (offset > (limit - base))
      break;
  }
}

PPC_FUNC_IMPL(hk_GpuKick) {
  uint32_t mgr = ctx.r3.u32;
  if (mgr) {
    mcla::native::GuestMemoryView view;
    uint32_t write_ptr = 0, limit = 0, base = 0;
    static bool s_kick_diag_done = false;
    if (!s_kick_diag_done) {
      s_kick_diag_done = true;
      uint32_t d48 = 0, d52 = 0, d56 = 0;
      view.ReadU32BE(mgr + 48, &d48);
      view.ReadU32BE(mgr + 52, &d52);
      view.ReadU32BE(mgr + 56, &d56);
      MCLA_LOG_WARN("GpuKick diag: mgr=0x{:08X} +48(write)=0x{:08X} "
                    "+52(limit)=0x{:08X} +56={:08X}",
                    mgr, d48, d52, d56);
    }
    if (view.ReadU32BE(mgr + 48, &write_ptr) &&
        view.ReadU32BE(mgr + 52, &limit)) {
      if (!view.ReadU32BE(mgr + 56, &base) || !base) {
        base = limit - 0x10000;
      }
      if (base && write_ptr && write_ptr >= base && write_ptr <= limit) {
        SanitizePm4Buffer(view, base, write_ptr);
      }
    }
  }
  if (g_original_GpuKick)
    g_original_GpuKick(ctx, base);
}

static void X901ReadGuestCStr(mcla::native::GuestMemoryView &mem,
                              uint32_t va, char *out, size_t cap) {
  if (cap == 0)
    return;
  size_t i = 0;
  for (; i + 1 < cap; ++i) {
    uint8_t b = 0;
    if (!mem.ReadU8(va + i, &b) || b == 0)
      break;
    out[i] = (b >= 32 && b < 127) ? static_cast<char>(b) : '?';
  }
  out[i] = '\0';
}

PPC_FUNC(sub_82553DD0) {
  static std::atomic<uint32_t> s_natCalls{0};
  const uint32_t n = s_natCalls.fetch_add(1) + 1;
  uint32_t gObj = 0;
  if (mcla::log::DebugProbes()) {
    const uint32_t lrVal =
        static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0);
    auto &mem = mcla::native::GetActiveGuestMemoryView();
    uint32_t gState = 0, gFloat = 0;
    (void)mem.ReadU32BE(0x828DA3BC, &gObj);
    if (gObj != 0) {
      (void)mem.ReadU32BE(gObj + 12, &gState);
      (void)mem.ReadU32BE(gObj + 36, &gFloat);
    }
    const uint32_t r3 = ctx.r3.u32;
    uint32_t arg0 = 0, arg4 = 0;
    if (r3 != 0) {
      (void)mem.ReadU32BE(r3 + 0, &arg0);
      (void)mem.ReadU32BE(r3 + 4, &arg4);
    }

    uint32_t cA = 0, cB = 0, cC = 0;
    (void)mem.ReadU32BE(0x82000ED4u, &cA);
    (void)mem.ReadU32BE(0x828110CCu, &cB);
    (void)mem.ReadU32BE(0x82002C64u, &cC);
    if (n <= 4 || (n % 64) == 0) {
      float fA, fB, fC;
      memcpy(&fA, &cA, 4);
      memcpy(&fB, &cB, 4);
      memcpy(&fC, &cC, 4);
      MCLA_LOG_ERROR("X901-NATIVE-CONST #{} cA={:08X} ({:.3f}) cB={:08X} "
                     "({:.3f}) cC={:08X} ({:.3f})",
                     n, cA, fA, cB, fB, cC, fC);
    }
    if (n <= 16 || (n % 64) == 0) {
      MCLA_LOG_ERROR("X901-NATIVE #{} g={:08X} state={} float={:08X} r3={:08X} "
                     "arg0={:08X} arg4={:08X} lr={:08X}",
                     n, gObj, gState, gFloat, r3, arg0, arg4, lrVal);

      uint32_t gx[11] = {0};
      if (gObj != 0) {
        for (uint32_t i = 0u; i < 11u; ++i)
          (void)mem.ReadU32BE(gObj + i * 4u, &gx[i]);
      }
      uint8_t byteC0 = 0;
      uint32_t cb = 0;
      (void)mem.ReadU8(0x828DA3C0, &byteC0);
      (void)mem.ReadU32BE(0x828DA3C4, &cb);
      static bool ever2w = false;
      if (gObj != 0 && gx[3] == 2u) ever2w = true;
      MCLA_LOG_ERROR("X902-G-WINDOW #{} +0..+40=[{:08X},{:08X},{:08X},{:08X},"
                     "{:08X},{:08X},{:08X},{:08X},{:08X},{:08X}] bC0={:02X} "
                     "cb={:08X} ever2={}",
                     n,
                     gx[0], gx[1], gx[2], gx[3], gx[4],
                     gx[5], gx[6], gx[7], gx[8], gx[9],
                     static_cast<unsigned>(byteC0), cb, ever2w ? 1 : 0);
    }
  }
  __imp__sub_82553DD0(ctx, base);
  if (mcla::log::DebugProbes() && (n <= 16 || (n % 64) == 0)) {
    auto &mem = mcla::native::GetActiveGuestMemoryView();
    const uint32_t ret = ctx.r3.u32;
    uint32_t gState2 = 0, gFloat2 = 0;
    if (gObj != 0) {
      (void)mem.ReadU32BE(gObj + 12, &gState2);
      (void)mem.ReadU32BE(gObj + 36, &gFloat2);
    }
    MCLA_LOG_ERROR("X901-NATIVE-RET #{} ret={:08X} gState2={} gFloat2={:08X}",
                   n, ret, gState2, gFloat2);
  }
}

PPC_FUNC(sub_822A6CE0) {
  static std::atomic<uint32_t> s_findCalls{0};
  const uint32_t n = s_findCalls.fetch_add(1) + 1;
  const uint32_t r3 = ctx.r3.u32;
  const uint32_t r4 = ctx.r4.u32;
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  uint32_t mgr = 0;
  (void)mem.ReadU32BE(0x82874374u, &mgr);
  uint32_t arg0 = 0, arg4 = 0;
  if (r3 != 0) {
    (void)mem.ReadU32BE(r3 + 0, &arg0);
    (void)mem.ReadU32BE(r3 + 4, &arg4);
  }
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("X902-FINDOBJ #{} r3={:08X} r4={:08X} mgr={:08X} "
                   "arg0={:08X} arg4={:08X} lr={:08X}",
                   n, r3, r4, mgr, arg0, arg4,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_822A6CE0(ctx, base);
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("X902-FINDOBJ-RET #{} ret={:08X} r10={:08X}",
                   n, ctx.r3.u32, ctx.r10.u32);
  }
}

PPC_FUNC(sub_822C9DB8) {
  static std::atomic<uint32_t> s_loadP{0};
  const uint32_t n = s_loadP.fetch_add(1) + 1;
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("X902-LOADPLAYER #{} r3={:08X} r4={:08X} lr={:08X}",
                   n, ctx.r3.u32, ctx.r4.u32,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_822C9DB8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_826C0010);
PPC_FUNC(sub_826C0010) {
  static std::atomic<uint32_t> s_spawnPl{0};
  const uint32_t n = s_spawnPl.fetch_add(1) + 1;
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  const uint32_t sctx = ctx.r3.u32;
  uint32_t w0 = 0, w8 = 0, namePtr = 0, nameLen = 0;
  if (sctx != 0) {
    (void)mem.ReadU32BE(sctx + 0u, &w0);
    (void)mem.ReadU32BE(sctx + 8u, &w8);
    if (w8 != 0)
      (void)mem.ReadU32BE(w8 + 0u, &namePtr);
  }
  char nameBuf[65] = {};
  if (namePtr != 0) {
    X901ReadGuestCStr(mem, namePtr, nameBuf, sizeof(nameBuf));
    nameLen = static_cast<uint32_t>(strlen(nameBuf));
  }

  uint32_t cfgObj = 0, cfgArg = 0;
  (void)mem.ReadU32BE(0x82870000u - 10020u, &cfgObj);
  if (cfgObj != 0)
    (void)mem.ReadU32BE(cfgObj + 436u, &cfgArg);
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("C1-SPAWN #{} sctx={:08X} w0={:08X} w8={:08X} "
                   "namePtr={:08X} name='{}' len={} cfgObj={:08X} "
                   "cfgArg={:08X} lr={:08X}",
                   n, sctx, w0, w8, namePtr, nameBuf, nameLen, cfgObj, cfgArg,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_826C0010(ctx, base);
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("C1-SPAWN-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

PPC_FUNC_IMPL(__imp__sub_826C0068);
PPC_FUNC(sub_826C0068) {
  static std::atomic<uint32_t> s_spawnSc{0};
  const uint32_t n = s_spawnSc.fetch_add(1) + 1;
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  const uint32_t sctx = ctx.r3.u32;
  uint32_t w0 = 0, w8 = 0, namePtr = 0, nameLen = 0;
  if (sctx != 0) {
    (void)mem.ReadU32BE(sctx + 0u, &w0);
    (void)mem.ReadU32BE(sctx + 8u, &w8);
    if (w8 != 0)
      (void)mem.ReadU32BE(w8 + 0u, &namePtr);
  }
  char nameBuf[65] = {};
  if (namePtr != 0) {
    X901ReadGuestCStr(mem, namePtr, nameBuf, sizeof(nameBuf));
    nameLen = static_cast<uint32_t>(strlen(nameBuf));
  }

  uint32_t cfgObj = 0, cfgArg = 0;
  (void)mem.ReadU32BE(0x82870000u - 10020u, &cfgObj);
  if (cfgObj != 0)
    (void)mem.ReadU32BE(cfgObj + 440u, &cfgArg);
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("C1-SPAWN-SC #{} sctx={:08X} w0={:08X} w8={:08X} "
                   "namePtr={:08X} name='{}' len={} cfgObj={:08X} "
                   "cfgArg={:08X} lr={:08X}",
                   n, sctx, w0, w8, namePtr, nameBuf, nameLen, cfgObj, cfgArg,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_826C0068(ctx, base);
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("C1-SPAWN-SC-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

PPC_FUNC_IMPL(__imp__sub_821FF450);
PPC_FUNC(sub_821FF450) {
  static std::atomic<uint32_t> s_startup{0};
  const uint32_t n = s_startup.fetch_add(1) + 1;
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("C1-STARTUP #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}",
                   n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_821FF450(ctx, base);
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("C1-STARTUP-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

PPC_FUNC_IMPL(__imp__sub_82727668);
PPC_FUNC(sub_82727668) {
  static std::atomic<uint32_t> s_load{0};
  const uint32_t n = s_load.fetch_add(1) + 1;
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  const uint32_t pathPtr = ctx.r4.u32;
  char pathBuf[65] = {};
  if (pathPtr != 0) {
    X901ReadGuestCStr(mem, pathPtr, pathBuf, sizeof(pathBuf));
  }
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-LOADER #{} pathPtr={:08X} path='{}' r5={:08X} "
                   "r6={:08X} r7={:08X} r8={:08X} lr={:08X}",
                   n, pathPtr, pathBuf, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                   ctx.r8.u32,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_82727668(ctx, base);
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-LOADER-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

PPC_FUNC_IMPL(__imp__sub_82728010);
PPC_FUNC(sub_82728010) {
  static std::atomic<uint32_t> s_bchook{0};
  const uint32_t n = s_bchook.fetch_add(1) + 1;
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-BCHOOK #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}",
                   n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_82728010(ctx, base);
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-BCHOOK-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

PPC_FUNC_IMPL(__imp__sub_82557A68);
PPC_FUNC(sub_82557A68) {
  static std::atomic<uint32_t> s_reg57{0};
  const uint32_t n = s_reg57.fetch_add(1) + 1;
  if (n <= 16 || (n % 64) == 0) {
    auto &mem = mcla::native::GetActiveGuestMemoryView();

    char name3[49] = {}, name4[49] = {};
    uint32_t fnptr = 0;
    if (ctx.r3.u32 != 0 && ctx.r3.u32 != 0xCDCDCDCDu)
      X901ReadGuestCStr(mem, ctx.r3.u32, name3, sizeof(name3));
    if (ctx.r4.u32 != 0 && ctx.r4.u32 != 0xCDCDCDCDu)
      X901ReadGuestCStr(mem, ctx.r4.u32, name4, sizeof(name4));
    (void)mem.ReadU32BE(0x82811130u, &fnptr);
    MCLA_LOG_ERROR("C5-REG57NAME #{} r3={:08X} name3='{}' r4={:08X} "
                   "name4='{}' r5={:08X} fnptr82811130={:08X} lr={:08X}",
                   n, ctx.r3.u32, name3, ctx.r4.u32, name4, ctx.r5.u32, fnptr,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-REG57 #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}",
                   n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_82557A68(ctx, base);
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-REG57-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

namespace mcla::native { std::atomic<bool> g_moviePhase{false}; }

PPC_FUNC_IMPL(__imp__sub_823DB670);
PPC_FUNC(sub_823DB670) {
  static std::atomic<uint32_t> s_blob{0};
  const uint32_t n = s_blob.fetch_add(1) + 1;
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  const uint32_t pathPtr = ctx.r4.u32;
  char pathBuf[65] = {};
  if (pathPtr != 0 && pathPtr != 0xCDCDCDCDu)
    X901ReadGuestCStr(mem, pathPtr, pathBuf, sizeof(pathBuf));

  if (std::strstr(pathBuf, "activemovie") || std::strstr(pathBuf, "HUDMOVIE"))
    mcla::native::g_moviePhase.store(true, std::memory_order_relaxed);
  if (mcla::log::DebugProbes() && (n <= 16 || (n % 64) == 0)) {
    MCLA_LOG_ERROR("C5-BLOB #{} pathPtr={:08X} path='{}' r3={:08X} "
                   "r5={:08X} lr={:08X}",
                   n, pathPtr, pathBuf, ctx.r3.u32, ctx.r5.u32,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_823DB670(ctx, base);
  if (mcla::log::DebugProbes() && (n <= 16 || (n % 64) == 0)) {
    MCLA_LOG_ERROR("C5-BLOB-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

PPC_FUNC_IMPL(__imp__sub_82727DA8);
PPC_FUNC(sub_82727DA8) {
  static std::atomic<uint32_t> s_listins{0};
  const uint32_t n = s_listins.fetch_add(1) + 1;
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-LISTINS #{} r3={:08X} r4={:08X} lr={:08X}",
                   n, ctx.r3.u32, ctx.r4.u32,
                   static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  __imp__sub_82727DA8(ctx, base);
  if (n <= 16 || (n % 64) == 0) {
    MCLA_LOG_ERROR("C3-LISTINS-RET #{} ret={:08X}", n, ctx.r3.u32);
  }
}

PPC_FUNC(sub_821F9380) {
  static std::atomic<uint32_t> s_calls{0};
  const uint32_t n = s_calls.fetch_add(1) + 1;
  const uint32_t lrEntry =
      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0);
  const uint32_t self = ctx.r3.u32;
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  uint32_t uiMgr = 0;

  (void)mem.ReadU32BE(0x8286D804, &uiMgr);
  uint32_t f52 = 0;
  if (self != 0)
    (void)mem.ReadU32BE(self + 52, &f52);

  if (n <= 8 || (n % 64) == 0) {
    MCLA_LOG_WARN("X901-H1-BOOTSTRAP #{} self={:08X} [8286D804]={:08X} "
                  "self+52={:08X} lr={:08X}",
                  n, self, uiMgr, f52, lrEntry);
  }

  __imp__sub_821F9380(ctx, base);

  const uint32_t ret = ctx.r3.u32;  if (n <= 8 || (n % 64) == 0) {
    uint32_t f52After = 0;
    if (self != 0)
      (void)mem.ReadU32BE(self + 52, &f52After);
    MCLA_LOG_WARN("X901-H1-RET #{} ret={:08X} low={} self+52={:08X} ({})", n,
                  ret, ret & 0xFFu, f52After,
                  f52After == 0 ? "ZEROED" : "KEPT");
  }
}

PPC_FUNC(sub_825578B8) {
  static std::atomic<uint32_t> s_calls{0};
  const uint32_t n = s_calls.fetch_add(1) + 1;
  const uint32_t key = ctx.r4.u32;
  const uint32_t lrEntry =
      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0);

  __imp__sub_825578B8(ctx, base);

  const uint32_t ret = ctx.r3.u32;
  if (n <= 16 || (n % 64) == 0) {
    auto &mem = mcla::native::GetActiveGuestMemoryView();
    uint32_t vt = 0, w4 = 0, w8 = 0;
    if (ret != 0) {
      (void)mem.ReadU32BE(ret + 0, &vt);
      (void)mem.ReadU32BE(ret + 4, &w4);
      (void)mem.ReadU32BE(ret + 8, &w8);
    }
    MCLA_LOG_WARN("X902-CTL-LOOKUP #{} key={:08X} ret={:08X} vt={:08X} "
                  "+4={:08X} +8={:08X} lr={:08X}{}",
                  n, key, ret, vt, w4, w8, lrEntry,
                  (ret == 0) ? " <== MAP MISS (null -> 0x82554E70 derefs it)"
                             : "");
  }
}

PPC_FUNC(sub_821FBAA8) {
  static std::atomic<uint32_t> s_calls{0};
  const uint32_t n = s_calls.fetch_add(1) + 1;
  const uint32_t lrEntry =
      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0);
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  uint32_t uiMgr = 0;
  (void)mem.ReadU32BE(0x8286D804, &uiMgr);
  if (n <= 8 || (n % 64) == 0) {
    MCLA_LOG_WARN("X902-H1C-CALLER #{} [8286D804]={:08X} lr={:08X}", n, uiMgr,
                  lrEntry);
  }
  __imp__sub_821FBAA8(ctx, base);
}

PPC_FUNC(sub_82693E10) {
  static std::atomic<uint32_t> s_calls{0};
  const uint32_t n = s_calls.fetch_add(1) + 1;
  const uint32_t lrEntry =
      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0);
  const uint32_t obj = ctx.r3.u32;
  const uint32_t namep = ctx.r4.u32;
  auto &mem = mcla::native::GetActiveGuestMemoryView();
  char name[65];
  name[0] = '\0';
  X901ReadGuestCStr(mem, namep, name, sizeof(name));

  if (n <= 8 || (n % 64) == 0) {
    MCLA_LOG_WARN("X901-H2-CALL #{} obj={:08X} namePtr={:08X} name='{}' "
                  "lr={:08X}",
                  n, obj, namep, name, lrEntry);
  }

  __imp__sub_82693E10(ctx, base);

  const uint32_t ret = ctx.r3.u32;
  if (n <= 8 || (n % 64) == 0) {
    uint32_t p0 = 0, p4 = 0, p76 = 0;
    if (obj != 0) {
      (void)mem.ReadU32BE(obj + 0, &p0);
      (void)mem.ReadU32BE(obj + 4, &p4);
      (void)mem.ReadU32BE(obj + 76, &p76);
    }
    MCLA_LOG_WARN("X901-H2-RET #{} name='{}' ret={:08X} low={} obj0={:08X} "
                  "obj4={:08X} obj76={:08X}",
                  n, name, ret, ret & 0xFFu, p0, p4, p76);
  }
}

PPC_FUNC_IMPL(hk_sub_82411840) {

  static std::atomic<uint32_t> s_hookCount{0};
  const uint32_t n = s_hookCount.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t cls = ctx.r4.u32;
  const uint32_t arg = ctx.r5.u32;

  MCLA_LOG_INFO(
      "NATIVE DRAW CONSUMER: sub_82411840 #{} dev={:08X} class={} arg={:08X}",
      n, dev, cls, arg);

  __imp__sub_82411840(ctx, base);
}

PPC_FUNC_IMPL(hk_sub_822A3998) {

  MCLA_LOG_INFO("hk_sub_822A3998 called");
}

PPC_FUNC_IMPL(hk_sub_82554590) {

  static std::atomic<uint32_t> s_e54590{0};
  const uint32_t n = s_e54590.fetch_add(1) + 1;
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("X902-ENTRY54590 #{} lr={:08X} r3={:08X} r4={:08X}",
                   n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r4.u32);
  }
  __imp__sub_82554590(ctx, base);
}

PPC_FUNC(sub_82554800) {
  static std::atomic<uint32_t> s_e54800{0};
  const uint32_t n = s_e54800.fetch_add(1) + 1;
  if (n <= 16 || (n % 500) == 0) {
    MCLA_LOG_ERROR("X902-ENTRY54800 #{} lr={:08X} r3={:08X} r4={:08X}",
                   n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r4.u32);
  }
  __imp__sub_82554800(ctx, base);
}

PPC_FUNC_IMPL(hk_press_start_shim) {
  static int count = 0;
  count++;

  uint32_t screenObj = PPC_LOAD_U32(0x828DA3BC);
  uint32_t old = PPC_LOAD_U32(screenObj + 12);

  {
    uint32_t saved_r3 = ctx.r3.u32;
    uint32_t saved_r4 = ctx.r4.u32;
    ctx.r3.u64 = screenObj;
    ctx.r4.u64 = 0x828110D4;
    sub_82554590(ctx, base);
    ctx.r3.u64 = saved_r3;
    ctx.r4.u64 = saved_r4;
  }

  PPC_STORE_U32(screenObj + 12, 2);

  if (count <= 3) {
    uint32_t cb = PPC_LOAD_U32(0x828DA3C4);
    MCLA_LOG_WARN("hk_press_start_shim[{}]: screenObj=0x{:08X} old=0x{:08X} "
                  "cb=0x{:08X} -> flag=2",
                  count, screenObj, old, cb);
  }
}

PPC_FUNC_IMPL(sub_82554080_stub) {
  static int count = 0;
  count++;

  ctx.r3.u64 = g_press_start_shim_thunk;
  if (count <= 3) {
    MCLA_LOG_WARN("sub_82554080 stub[{}]: returning thunk 0x{:08X}", count,
                  ctx.r3.u32);
  }
}
