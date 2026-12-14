#include "diag_threads.h"
#include <stdafx.h>
#include <cpu/ppc_context.h>
#include <cpu/guest_thread.h>
#include <chrono>
#include <apu/audio.h>
#include "function.h"
#include "heap.h"
#include "memory.h"
#include <memory>
#include <cstring>
#include "xam.h"
#include "xdm.h"
#include "kernel_objects.h"

#include "port_kobj.h"
#include "port_net.h"

#include "ntstatus_dos_error_table.h"

#include "xex_console_exports.h"
#include <boot_host.h>
#include "logging.h"
#include <bit>
#include <cstdlib>
#include <fstream>
#include <unordered_set>
#include <vector>
#include <gpu_cp.h>
#include <user/config.h>
#include <os/logger.h>
#include "common/cvar.h"
#include <atomic>
#include <mutex>
#include "p0_ring.h"
#include "hooks/fn_fire.h"

extern std::atomic<uint32_t> g_step1Tag;
extern std::atomic<uint32_t> g_step1Handle;

PPC_FUNC(sub_821C08F8);
PPC_FUNC(sub_821C09C8);

std::atomic<uint32_t> g_mainGuestThreadId{0};

std::atomic<uint32_t> g_mainParkHandle{0};
std::atomic<uint32_t> g_mainParkLr{0};
std::atomic<uint64_t> g_mainParkNs{0};

namespace mcla::p0ring {
namespace {
constexpr uint32_t kFileOps = 128;
constexpr uint32_t kAllocs = 64;
struct FileOp {
    uint64_t us = 0;
    uint64_t off = 0;
    uint32_t tid = 0;
    uint32_t lr = 0;
    uint32_t handle = 0;
    uint32_t status = 0;
    uint32_t len = 0;
    uint32_t got = 0;
    uint32_t dst = 0;
    uint8_t kind = 0;
    uint8_t ok = 0;
    char path[96] = {};
};
struct AllocOp {
    uint32_t ret = 0;
    uint32_t size = 0;
    uint32_t lr = 0;
    uint32_t tid = 0;
};
std::atomic<uint32_t> s_fileSeq{0};
FileOp s_file[kFileOps];
std::atomic<uint32_t> s_allocSeq{0};
AllocOp s_alloc[kAllocs];
std::atomic<uint32_t> s_desc{0};
std::atomic<uint32_t> s_dumps{0};

uint64_t NowUs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
void CopyPath(char (&dst)[96], const char *src) {
    std::memset(dst, 0, sizeof(dst));
    if (src) std::strncpy(dst, src, sizeof(dst) - 1u);
}
void PushFile(FileOp &op) {
    op.tid = GetCurrentThreadId();
    op.us = NowUs();
    const uint32_t slot = s_fileSeq.fetch_add(1, std::memory_order_relaxed);
    s_file[slot % kFileOps] = op;
}
}

static bool P0InstrOn() {
    static const bool on = [] {
        const char *e = std::getenv("MCLA_NO_P0_INSTR");
        return !(e && e[0] == '1');
    }();
    return on;
}

void NoteOpen(const char *path, uint32_t handle, uint32_t status, bool ok, uint32_t lr) {
    if (!P0InstrOn()) return;
    FileOp op{};
    op.kind = 0;
    op.ok = ok ? 1u : 0u;
    op.handle = handle;
    op.status = status;
    op.lr = lr;
    CopyPath(op.path, path);
    PushFile(op);
}

void NoteRead(const char *path, uint32_t handle, uint64_t off, uint32_t len, uint32_t got,
              uint32_t status, bool ok, uint32_t lr, uint32_t dst) {
    if (!P0InstrOn()) return;
    FileOp op{};
    op.kind = 1;
    op.ok = ok ? 1u : 0u;
    op.handle = handle;
    op.off = off;
    op.len = len;
    op.got = got;
    op.status = status;
    op.lr = lr;
    op.dst = dst;
    CopyPath(op.path, path);
    PushFile(op);
}

void NoteAlloc(uint32_t ret, uint32_t size, uint32_t lr) {
    if (!P0InstrOn()) return;
    const uint32_t slot = s_allocSeq.fetch_add(1, std::memory_order_relaxed) % kAllocs;
    s_alloc[slot].ret = ret;
    s_alloc[slot].size = size;
    s_alloc[slot].lr = lr;
    s_alloc[slot].tid = GetCurrentThreadId();
}

void NoteDesc(uint32_t va) { s_desc.store(va, std::memory_order_relaxed); }

void Dump(const char *why) {
    const uint32_t n = s_dumps.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (n > 4u) return;
    const uint64_t now = NowUs();
    const uint32_t desc = s_desc.load(std::memory_order_relaxed);
    const uint32_t fileSeq = s_fileSeq.load(std::memory_order_relaxed);
    const uint32_t allocSeq = s_allocSeq.load(std::memory_order_relaxed);
    const uint32_t fileCount = fileSeq < kFileOps ? fileSeq : kFileOps;
    const uint32_t allocCount = allocSeq < kAllocs ? allocSeq : kAllocs;
    MCLA_LOG_ERROR("P0-RING dump={} why={} fileOps={}/{} allocs={}/{} desc={:08X}",
                   n, why, fileCount, fileSeq, allocCount, allocSeq, desc);
    for (uint32_t i = 0; i < fileCount; ++i) {
        const uint32_t idx = (fileSeq + kFileOps - fileCount + i) % kFileOps;
        const FileOp &op = s_file[idx];
        MCLA_LOG_ERROR("P0-RING-FILE #{} kind={} ok={} path='{}' h={:08X} off={:#x} len={} got={} dst={:08X} st={:08X} lr={:08X} tid={} ageMs={}",
                       i, op.kind == 0u ? "open" : "read", op.ok, op.path, op.handle, op.off, op.len,
                       op.got, op.dst, op.status, op.lr, op.tid, (now - op.us) / 1000u);
    }
    for (uint32_t i = 0; i < allocCount; ++i) {
        const uint32_t idx = (allocSeq + kAllocs - allocCount + i) % kAllocs;
        const AllocOp &a = s_alloc[idx];
        MCLA_LOG_ERROR("P0-RING-ALLOC #{} ret={:08X} size={:X} lr={:08X} tid={}",
                       i, a.ret, a.size, a.lr, a.tid);
    }
    if (desc != 0u) {
        auto &m = mcla::kernel::GuestMemoryHeap::Instance();
        for (uint32_t row = 0; row < 4u; ++row) {
            uint32_t w[4] = {};
            for (uint32_t k = 0; k < 4u; ++k)
                (void)m.ReadU32BE(desc + row * 16u + k * 4u, &w[k]);
            MCLA_LOG_ERROR("P0-RING-DESC {:08X}: {:08X} {:08X} {:08X} {:08X}",
                           desc + row * 16u, w[0], w[1], w[2], w[3]);
        }
    }
}
}


    static void SignalSchedulerTick();

    void SignalSchedulerTickPublic() { SignalSchedulerTick(); }

void MmTrackAllocationSize(uint32_t guestAddress, uint32_t size);
void StartGpuContextPoller();

uint32_t XexLoadImage(uint32_t moduleNamePtr, uint32_t moduleFlags,
                      uint32_t minVersion, be<uint32_t> *hModuleOut);
uint32_t XexLoadImageHeaders(XANSI_STRING *moduleName, uint32_t bufferOut,
                             uint32_t bufferSize);
uint32_t XexUnloadImage(uint32_t hModule);
uint32_t XexCheckExecutablePages(uint32_t hModule, uint32_t flags);
uint32_t XeCryptBnQwBeSigVerify(uint32_t sigPtr, uint32_t hashPtr,
                                uint32_t hashLen, uint32_t keyPtr);
uint32_t XeCryptSha(uint32_t input1Ptr, uint32_t input1Size,
                    uint32_t input2Ptr, uint32_t input2Size,
                    uint32_t input3Ptr, uint32_t input3Size,
                    uint32_t outputPtr, uint32_t outputSize);
uint32_t XeCryptRotSumSha(uint32_t in1Ptr, uint32_t in1QwCount,
                          uint32_t in2Ptr, uint32_t in2QwCount,
                          uint32_t outputPtr, uint32_t outputSize);
void XeKeysGetKey();
void sub_821305B8_NoOp();
namespace {
KernelObject *ResolveKernelObjectSafe(uint32_t handle);
}

namespace {

constexpr uint32_t kConsoleOomLastError = 8u;

constexpr uint32_t kXtlLastErrorUnread = 0xFFFFFFFFu;

std::atomic<uint64_t> g_xtlAllocSeen{0};
std::atomic<uint64_t> g_xtlAllocOk{0};
std::atomic<uint64_t> g_xtlAllocRefused{0};

uint32_t XtlGuestLastError() {
  const uint32_t r13 =
      g_ppcContext ? static_cast<uint32_t>(g_ppcContext->r13.u32) : 0u;
  if (r13 == 0u || r13 > 0xFFFFF000u)
    return kXtlLastErrorUnread;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!mem.IsValid(r13 + 0x100u, 4))
    return kXtlLastErrorUnread;
  uint32_t block = 0;
  if (!mem.ReadU32BE(r13 + 0x100u, &block))
    return kXtlLastErrorUnread;
  if (block == 0u || block > 0xFFFFF000u)
    return kXtlLastErrorUnread;
  if (!mem.IsValid(block + 0x160u, 4))
    return kXtlLastErrorUnread;
  uint32_t code = 0;
  if (!mem.ReadU32BE(block + 0x160u, &code))
    return kXtlLastErrorUnread;
  return code;
}

constexpr uint32_t kXtlTitleBank = 0x82830B18u;

constexpr uint32_t kXtlBankArrayOff = 4u;

constexpr uint32_t kXtlAllocFirstOff = 4u;
constexpr uint32_t kXtlAllocCapOff = 76u;

inline bool XtlTitleAllocEnabled() {
  static const bool kEnabled = [] {
    const char *e = std::getenv("mcla_xtl_title_alloc");
    return e == nullptr || e[0] != '0';
  }();
  return kEnabled;
}

std::atomic<uint64_t> g_xtlTitleAllocDelegated{0};
std::atomic<uint64_t> g_xtlTitleAllocFallback{0};
std::atomic<uint64_t> g_xtlTitleFreeDelegated{0};
std::atomic<uint64_t> g_xtlTitleFreeHostPath{0};

thread_local bool g_xtlTitleBusy = false;

struct XtlTitlePool {
  uint32_t allocObj = 0;
  uint32_t first = 0;
  uint32_t cap = 0;
  uint32_t lo = 0;
  uint32_t hi = 0;
  bool ready = false;
};

XtlTitlePool ReadXtlTitlePool() {
  XtlTitlePool p;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t obj = 0;
  if (!mem.ReadU32BE(kXtlTitleBank + kXtlBankArrayOff, &obj)) return p;
  if (obj == 0u || obj == 0xCDCDCDCDu) return p;
  uint32_t vt = 0, first = 0, cap = 0;
  if (!mem.ReadU32BE(obj + 0u, &vt)) return p;
  if (vt == 0u || vt == 0xCDCDCDCDu) return p;
  if (!mem.ReadU32BE(obj + kXtlAllocFirstOff, &first)) return p;
  if (!mem.ReadU32BE(obj + kXtlAllocCapOff, &cap)) return p;
  if (first == 0u || cap == 0u) return p;
  p.allocObj = obj;
  p.first = first;
  p.cap = cap;
  p.lo = first + 16u;
  p.hi = first + cap;
  p.ready = true;
  return p;
}

}

PPC_FUNC(__xtl_alloc) {
  FN_FIRE("imports:__xtl_alloc");
  uint32_t align = ctx.r5.u32;
  if (align < 16 || (align & (align - 1)) != 0)
    align = 16;
  const uint32_t size = ctx.r4.u32;
  const uint32_t glr =
      g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;

  const uint64_t seen =
      g_xtlAllocSeen.fetch_add(1, std::memory_order_relaxed) + 1;

  bool viaTitle = false;
  if (XtlTitleAllocEnabled()) {
    const XtlTitlePool pool = ReadXtlTitlePool();
    if (pool.ready && !g_xtlTitleBusy) {
      g_xtlTitleBusy = true;

      const uint32_t savedLr = static_cast<uint32_t>(ctx.lr);
      const uint32_t savedSp = ctx.r1.u32;
      ctx.r3.u32 = kXtlTitleBank;
      ctx.r4.u32 = size;
      ctx.r5.u32 = align;
      ctx.r6.u32 = 0;
      sub_821C08F8(ctx, base);
      ctx.lr = savedLr;
      ctx.r1.u32 = savedSp;
      g_xtlTitleBusy = false;
      viaTitle = true;
      g_xtlTitleAllocDelegated.fetch_add(1, std::memory_order_relaxed);
      const uint64_t dn = g_xtlTitleAllocDelegated.load(std::memory_order_relaxed);
      if (dn <= 8u || (dn % 512u) == 0u) {
        MCLA_LOG_WARN(
            "XTL-TITLE-ALLOC #{} size={} align={} -> {:08X} bank={:08X} "
            "allocObj={:08X} pool={:08X}-{:08X} glr={:08X} seen={} delegated={} "
            "fallback={}",
            dn, size, align, ctx.r3.u32, kXtlTitleBank, pool.allocObj,
            pool.lo, pool.hi, glr, seen, dn,
            g_xtlTitleAllocFallback.load(std::memory_order_relaxed));
      }
    } else {
      g_xtlTitleAllocFallback.fetch_add(1, std::memory_order_relaxed);
      const uint64_t fn = g_xtlTitleAllocFallback.load(std::memory_order_relaxed);
      if (fn <= 8u || (fn % 512u) == 0u) {
        MCLA_LOG_WARN(
            "XTL-TITLE-FALLBACK #{} size={} align={} bank={:08X} ready={} "
            "busy={} seen={} delegated={} fallback={}",
            fn, size, align, kXtlTitleBank, pool.ready ? 1 : 0,
            g_xtlTitleBusy ? 1 : 0, seen,
            g_xtlTitleAllocDelegated.load(std::memory_order_relaxed), fn);
      }
    }
  }

  if (!viaTitle) {

    ctx.r3.u32 = mcla::kernel::GuestMemoryHeap::Instance().Alloc(size, align);
  }

  if (ctx.r3.u32 == 0) {

    const uint64_t refused =
        g_xtlAllocRefused.fetch_add(1, std::memory_order_relaxed) + 1;
    if (refused <= 8u || (refused % 512u) == 0u) {
      const uint32_t le = XtlGuestLastError();
      MCLA_LOG_WARN(
          "XTL-ALLOC-REFUSED #{} size={} align={} -> returned 0 (console value) "
          "glr={:08X} guestLastError={:#x} consoleFailurePath={} seen={} ok={} "
          "refused={} :: caller does not test r3, sub_821378B8 memcpy follows",
          refused, size, align, glr, le,
          (le == kConsoleOomLastError)
              ? "LATCHED-by-guest"
              : (le == kXtlLastErrorUnread ? "unread" : "not-latched"),
          seen, g_xtlAllocOk.load(std::memory_order_relaxed), refused);
    }
    return;
  }

  const uint64_t n =
      g_xtlAllocOk.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8u || (n % 512u) == 0u) {
    MCLA_LOG_WARN("XTL-ALLOC #{} size={} align={} -> {:08X} glr={:08X} seen={} "
                  "refused={}",
                  n, size, align, ctx.r3.u32, glr, seen,
                  g_xtlAllocRefused.load(std::memory_order_relaxed));
  }
}

namespace {

std::atomic<uint64_t> g_xtlFreeSeen{0};
std::atomic<uint64_t> g_xtlFreeOk{0};
std::atomic<uint64_t> g_xtlFreeRej{0};
std::atomic<uint64_t> g_xtlFreeDescMismatch{0};

constexpr uint32_t kXtlFreeSumEvery = 64u;
constexpr uint32_t kXtlFreeSumFirst = 2u;
constexpr uint32_t kXtlFreeDetailCap = 256u;
constexpr uint32_t kXtlFreeDetailAfter = 512u;
constexpr uint32_t kXtlFreeRejEvery = 512u;

enum XtlFreeWhy : size_t {
  kXtlWhyOk = 0,
  kXtlWhyNull,
  kXtlWhyOutOfArena,
  kXtlWhyMisaligned,
  kXtlWhyBadSize,
  kXtlWhyNotUsed,
  kXtlWhyBadPointers,
  kXtlWhyUnmapped,
  kXtlWhyCount
};

const char *const kXtlFreeWhyName[kXtlWhyCount] = {
    "ok",          "null",     "out-of-arena", "misaligned",
    "bad-size",    "not-used", "bad-pointers", "unknown"};

std::atomic<uint64_t> g_xtlFreeRejWhy[kXtlWhyCount];

std::atomic<uint64_t> g_xtlFreeRejNullGuard{0};
std::atomic<uint64_t> g_xtlFreeRejNoTranslate{0};
std::atomic<uint64_t> g_xtlFreeRejProbe{0};
std::atomic<uint64_t> g_xtlFreeDetail{0};

int XtlFreeWhyIndex(Heap::LiveProbe::Reason r) {
  switch (r) {
    case Heap::LiveProbe::Reason::Ok: return kXtlWhyOk;
    case Heap::LiveProbe::Reason::Null: return kXtlWhyNull;
    case Heap::LiveProbe::Reason::OutOfArena: return kXtlWhyOutOfArena;
    case Heap::LiveProbe::Reason::Misaligned: return kXtlWhyMisaligned;
    case Heap::LiveProbe::Reason::BadSize: return kXtlWhyBadSize;
    case Heap::LiveProbe::Reason::NotUsed: return kXtlWhyNotUsed;
    case Heap::LiveProbe::Reason::BadPointers: return kXtlWhyBadPointers;
  }
  return kXtlWhyUnmapped;
}

const char *XtlFreeProbeReason(Heap::LiveProbe::Reason r) {
  return kXtlFreeWhyName[XtlFreeWhyIndex(r)];
}

void XtlFreeSummary(uint64_t seen, uint32_t ptr, uint32_t desc) {
  const uint64_t ok = g_xtlFreeOk.load(std::memory_order_relaxed);
  const uint64_t rej = g_xtlFreeRej.load(std::memory_order_relaxed);
  const uint64_t accounted = ok + rej;
  const uint32_t glr =
      g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
  MCLA_LOG_WARN(
      "XTL-FREE-SUM attempted={} honoured={} refused={} unaccounted={} "
      "honoured_pct={:.4f} rej[below-4KiB]={} rej[no-translate]={} "
      "rej[probe]={} rej_why[ok]={} rej_why[null]={} rej_why[out-of-arena]={} "
      "rej_why[misaligned]={} rej_why[bad-size]={} rej_why[not-used]={} "
      "rej_why[bad-pointers]={} rej_why[unknown]={} descmismatch={} "
      "detail_rows={} last_ptr={:08X} last_desc={:08X} last_glr={:08X}",
      seen, ok, rej, seen >= accounted ? seen - accounted : 0ull,

      seen ? (static_cast<double>(ok) * 100.0 /
              static_cast<double>(seen))
           : 0.0,
      g_xtlFreeRejNullGuard.load(std::memory_order_relaxed),
      g_xtlFreeRejNoTranslate.load(std::memory_order_relaxed),
      g_xtlFreeRejProbe.load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyOk].load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyNull].load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyOutOfArena].load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyMisaligned].load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyBadSize].load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyNotUsed].load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyBadPointers].load(std::memory_order_relaxed),
      g_xtlFreeRejWhy[kXtlWhyUnmapped].load(std::memory_order_relaxed),
      g_xtlFreeDescMismatch.load(std::memory_order_relaxed),
      g_xtlFreeDetail.load(std::memory_order_relaxed), ptr, desc, glr);
}
}

PPC_FUNC(__xtl_free) {
  FN_FIRE("imports:__xtl_free");

  const uint32_t desc = ctx.r3.u32;
  const uint32_t ptr = ctx.r4.u32;

  const uint64_t seen =
      g_xtlFreeSeen.fetch_add(1, std::memory_order_relaxed) + 1;

  const auto done = [&](uint32_t r3) {
    ctx.r3.u32 = r3;
    if (seen <= kXtlFreeSumFirst || (seen % kXtlFreeSumEvery) == 0u) {
      XtlFreeSummary(seen, ptr, desc);
    }
  };

  if (desc != 0x8F202000u) {
    g_xtlFreeDescMismatch.fetch_add(1, std::memory_order_relaxed);
  }

  if (XtlTitleAllocEnabled() && ptr != 0u) {
    const XtlTitlePool pool = ReadXtlTitlePool();

    bool owned = false;
    if (pool.ready) {
      auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
      uint32_t cnt = 0;
      if (gm.ReadU32BE(kXtlTitleBank + 36u, &cnt) && cnt > 0u && cnt <= 16u) {
        const uint32_t sLr = static_cast<uint32_t>(ctx.lr);
        const uint32_t sSp = ctx.r1.u32;
        for (uint32_t i = 0; i < cnt && !owned; ++i) {
          uint32_t a = 0, vt = 0, fn = 0;
          if (!gm.ReadU32BE(kXtlTitleBank + 4u + 4u * i, &a) || a == 0u || a == 0xCDCDCDCDu) break;
          if (!gm.ReadU32BE(a, &vt) || vt == 0u || !gm.ReadU32BE(vt + 80u, &fn) || fn == 0u) break;
          ctx.r3.u32 = a;
          ctx.r4.u32 = ptr;
          PPC_CALL_INDIRECT_FUNC(fn);
          owned = (ctx.r3.u32 & 0xFFu) != 0u;
        }
        ctx.lr = sLr;
        ctx.r1.u32 = sSp;
      }
    }
    if (pool.ready && !owned) {
      static std::atomic<uint32_t> s_unowned{0};
      const uint32_t q = s_unowned.fetch_add(1, std::memory_order_relaxed) + 1;
      if (q <= 16u || (q % 512u) == 0u)
        MCLA_LOG_WARN("XTL-FREE-UNOWNED #{} ptr={:08X} lr={:08X}", q, ptr,
                      g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
    }
    if (owned) {
      const uint32_t savedLr = static_cast<uint32_t>(ctx.lr);
      const uint32_t savedSp = ctx.r1.u32;
      ctx.r3.u32 = kXtlTitleBank;
      ctx.r4.u32 = ptr;
      sub_821C09C8(ctx, base);
      ctx.lr = savedLr;
      ctx.r1.u32 = savedSp;
      const uint64_t dn =
          g_xtlTitleFreeDelegated.fetch_add(1, std::memory_order_relaxed) + 1;
      const uint64_t ok =
          g_xtlFreeOk.fetch_add(1, std::memory_order_relaxed) + 1;
      if (dn <= 8u || (dn % 512u) == 0u) {
        MCLA_LOG_WARN(
            "XTL-TITLE-FREE #{} ptr={:08X} bank={:08X} allocObj={:08X} "
            "pool={:08X}-{:08X} seen={} ok={} delegated={} hostpath={}",
            dn, ptr, kXtlTitleBank, pool.allocObj, pool.lo, pool.hi, seen, ok,
            dn, g_xtlTitleFreeHostPath.load(std::memory_order_relaxed));
      }
      done(1);
      return;
    }
    g_xtlTitleFreeHostPath.fetch_add(1, std::memory_order_relaxed);
  }

  if (ptr == 0 || ptr < 4096u) {
    g_xtlFreeRej.fetch_add(1, std::memory_order_relaxed);
    g_xtlFreeRejNullGuard.fetch_add(1, std::memory_order_relaxed);
    if (seen <= 8 || (seen % 4096) == 0 ||
        (g_xtlFreeRej.load(std::memory_order_relaxed) % kXtlFreeRejEvery) == 0) {
      MCLA_LOG_WARN("XTL-FREE #{} ptr={:08X} desc={:08X} -> refused: below the "
                    "4 KiB null guard (guest=0 or the PAGE_NOACCESS window) "
                    "rej={} (running tally on XTL-FREE-SUM)",
                    seen, ptr, desc,
                    g_xtlFreeRej.load(std::memory_order_relaxed));
    }
    done(0);
    return;
  }

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  void *host = mem.Translate(ptr);
  if (host == nullptr) {
    g_xtlFreeRej.fetch_add(1, std::memory_order_relaxed);
    g_xtlFreeRejNoTranslate.fetch_add(1, std::memory_order_relaxed);
    if (seen <= 8 || (seen % 4096) == 0 ||
        (g_xtlFreeRej.load(std::memory_order_relaxed) % kXtlFreeRejEvery) == 0) {
      MCLA_LOG_WARN("XTL-FREE #{} ptr={:08X} desc={:08X} -> refused: not in the "
                    "4 GiB guest window rej={} (running tally on XTL-FREE-SUM)",
                    seen, ptr, desc,
                    g_xtlFreeRej.load(std::memory_order_relaxed));
    }
    done(0);
    return;
  }

  Heap::LiveProbe physProbe{};
  Heap::LiveProbe usrProbe{};
  const bool phys = g_userHeap.IsLiveAllocation(
      g_userHeap.physArenaBase, g_userHeap.physArenaSize, host, &physProbe);
  const bool usr =
      !phys && g_userHeap.IsLiveAllocation(g_userHeap.heapArenaBase,
                                           g_userHeap.heapArenaSize, host,
                                           &usrProbe);

  if (!phys && !usr) {

    const Heap::LiveProbe::Reason fired =
        g_userHeap.IsPhysicalArenaPtr(host) ? physProbe.reason : usrProbe.reason;
    g_xtlFreeRej.fetch_add(1, std::memory_order_relaxed);
    g_xtlFreeRejProbe.fetch_add(1, std::memory_order_relaxed);
    g_xtlFreeRejWhy[XtlFreeWhyIndex(fired)].fetch_add(1,
                                                      std::memory_order_relaxed);
    if (seen <= 8 || (seen % 4096) == 0 ||
        (g_xtlFreeRej.load(std::memory_order_relaxed) % kXtlFreeRejEvery) == 0) {
      const uint32_t glr =
          g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
      MCLA_LOG_WARN(
          "XTL-FREE #{} ptr={:08X} desc={:08X} -> REFUSED reason={} "
          "phys_why={} usr_why={} bytes kept, r3=0 (not honoured) "
          "arena=phys/{} glr={:08X} rej={}",
          seen, ptr, desc, XtlFreeProbeReason(fired),
          XtlFreeProbeReason(physProbe.reason),
          XtlFreeProbeReason(usrProbe.reason), phys ? 1 : 0, glr,
          g_xtlFreeRej.load(std::memory_order_relaxed));
    }
    done(0);
    return;
  }

  mem.Free(ptr, 0);

  const uint64_t ok = g_xtlFreeOk.fetch_add(1, std::memory_order_relaxed) + 1;

  const bool detailRow = ok <= kXtlFreeDetailCap ||
                         (ok > kXtlFreeDetailCap &&
                          (ok % kXtlFreeDetailAfter) == 0u);
  if (detailRow) {
    g_xtlFreeDetail.fetch_add(1, std::memory_order_relaxed);
    const Heap::LiveProbe& okProbe = phys ? physProbe : usrProbe;
    const uint32_t glr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    MCLA_LOG_WARN("XTL-FREE #{} ptr={:08X} desc={:08X} -> HONOURED frag={:#x} "
                  "arena={} seen={} ok={} rej={} descmismatch={} glr={:08X} "
                  "detail={}/{}",
                  seen, ptr, desc, okProbe.size, phys ? "phys" : "user", seen,
                  g_xtlFreeOk.load(std::memory_order_relaxed),
                  g_xtlFreeRej.load(std::memory_order_relaxed),
                  g_xtlFreeDescMismatch.load(std::memory_order_relaxed), glr,
                  g_xtlFreeDetail.load(std::memory_order_relaxed), ok);
  }
  done(1);

}

namespace {
struct HostFile {
  HANDLE h = INVALID_HANDLE_VALUE;
  bool dir = false;
  bool isContentWrite = false;
  uint64_t fixedSize = 0;
};
std::mutex g_hostFileLock;
std::unordered_map<uint32_t, HostFile> g_hostFiles;
std::unordered_map<std::string, std::filesystem::path> g_contentRoots;

constexpr uint32_t kStatusNoSuchFile = 0xC000000Fu;
constexpr uint32_t kStatusEndOfFile = 0xC0000011u;
constexpr uint32_t kStatusNameCollision = 0xC0000035u;
constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAu;
constexpr uint32_t kStatusHostDenied = 0xC0000022u;
constexpr uint32_t kStatusObjectNameInvalid = 0xC0000033u;

constexpr uint32_t kFileDirectoryFile = 0x00000001u;
constexpr uint32_t kFileNonDirectoryFile = 0x00000040u;

constexpr uint64_t kCachePartitionBytes = 0xFF000u;

std::string LowerAscii(std::string s) {
  for (char &c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool MarkerDue(std::atomic<uint32_t> &counter, uint32_t *n) {
  *n = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return *n <= 32 || (*n % 500) == 0;
}
std::atomic<uint32_t> g_mkSaveOpen{0}, g_mkSaveRead{0}, g_mkSaveWrite{0},
    g_mkSaveSetInfo{0}, g_mkCacheOpen{0}, g_mkCacheRead{0}, g_mkCacheWrite{0},
    g_mkGameDir{0};
}

std::filesystem::path McContentStoreDir() {
  wchar_t exe[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  const std::filesystem::path base =
      (n != 0 && n < MAX_PATH) ? std::filesystem::path(exe).parent_path()
                               : std::filesystem::current_path();
  return base / "content";
}

bool McContentMount(const std::string &root, const std::filesystem::path &dir) {
  std::lock_guard lk(g_hostFileLock);
  return g_contentRoots.emplace(LowerAscii(root), dir).second;
}

bool McContentUnmount(const std::string &root) {
  std::lock_guard lk(g_hostFileLock);
  return g_contentRoots.erase(LowerAscii(root)) != 0;
}

bool McHasOpenContentWriteHandles() {
  std::lock_guard lk(g_hostFileLock);
  for (const auto &entry : g_hostFiles) {
    if (entry.second.isContentWrite)
      return true;
  }
  return false;
}

bool McHostRawDeviceLength(uint32_t handle, uint64_t *length) {
  std::lock_guard lk(g_hostFileLock);
  auto it = g_hostFiles.find(handle);
  if (it == g_hostFiles.end() || it->second.fixedSize == 0)
    return false;
  *length = it->second.fixedSize;
  return true;
}

static bool LookupHostFile(uint32_t handle, HostFile *out) {
  std::lock_guard lk(g_hostFileLock);
  auto it = g_hostFiles.find(handle);
  if (it == g_hostFiles.end())
    return false;
  if (out)
    *out = it->second;
  return true;
}

static FileObject *HostFileObject(uint32_t handle) {
  if (handle == GUEST_INVALID_HANDLE_VALUE || !IsKernelObject(handle))
    return nullptr;
  KernelObject *o = GetKernelObject(handle);
  return (o && o->IsValid()) ? dynamic_cast<FileObject *>(o) : nullptr;
}

static uint64_t HostFileSize(const HostFile &hf) {
  LARGE_INTEGER s{};
  return (hf.h != INVALID_HANDLE_VALUE && GetFileSizeEx(hf.h, &s))
             ? static_cast<uint64_t>(s.QuadPart)
             : 0;
}

static uint64_t ResolveIoOffset(be<uint64_t> *byteOffset, FileObject *fo,
                                const HostFile &hf) {
  if (!byteOffset)
    return fo->fileHandle.position;
  const uint64_t v = byteOffset->get();
  if (v == ~0ull)
    return HostFileSize(hf);
  if (v == ~0ull - 1)
    return fo->fileHandle.position;
  return v;
}

static void SignalIoEvent(uint32_t event) {
  if (event == 0)
    return;
  Event *evt = nullptr;
  if (auto *id = LookupIdentityKernelObject(event)) {
    evt = dynamic_cast<Event *>(id);
  } else if (IsKernelObject(event)) {
    void *raw = mcla::kernel::GuestMemoryHeap::Instance().Translate(event);
    if (raw)
      evt = TryQueryKernelObject<Event>(*static_cast<XDISPATCHER_HEADER *>(raw));
  }
  if (evt && evt->IsValid()) {
    evt->Set();
    NotifyWaitMultipleGeneration();
  }
}

static bool ResolveContentPath(const char *guestPath,
                               std::filesystem::path *hostOut, bool *bad) {
  const char *colon = std::strchr(guestPath, ':');
  if (!colon)
    return false;
  const std::string root = LowerAscii(std::string(guestPath, colon));
  std::filesystem::path p;
  {
    std::lock_guard lk(g_hostFileLock);
    auto it = g_contentRoots.find(root);
    if (it == g_contentRoots.end())
      return false;
    p = it->second;
  }
  std::string seg;
  for (const char *c = colon + 1;; ++c) {
    if (*c == '\\' || *c == '/' || *c == '\0') {
      if (seg == ".." || seg.find(':') != std::string::npos)
        *bad = true;
      else if (!seg.empty() && seg != ".")
        p /= seg;
      seg.clear();
      if (*c == '\0')
        break;
    } else {
      seg += *c;
    }
  }
  *hostOut = p;
  return true;
}

static uint32_t HostOpenPath(const std::filesystem::path &p,
                             uint32_t disposition, uint32_t options,
                             HostFile *out, uint32_t *action) {
  std::error_code ec;
  const auto st = std::filesystem::status(p, ec);
  const bool exists = std::filesystem::exists(st);
  const bool isDir = std::filesystem::is_directory(st);
  if (disposition > 5)
    return STATUS_INVALID_PARAMETER;
  if (exists && isDir && (options & kFileNonDirectoryFile))
    return kStatusFileIsADirectory;
  if (!exists && (disposition == 1 || disposition == 4))
    return kStatusNoSuchFile;
  if (exists && disposition == 2)
    return kStatusNameCollision;
  if (!exists && !std::filesystem::is_directory(p.parent_path(), ec))
    return kStatusNoSuchFile;
  if (isDir || (!exists && (options & kFileDirectoryFile))) {
    if (!exists && !std::filesystem::create_directory(p, ec))
      return kStatusHostDenied;
    out->dir = true;
    *action = exists ? 1u : 2u;
    return STATUS_SUCCESS;
  }
  static constexpr DWORD kWin32Disposition[6] = {
      CREATE_ALWAYS, OPEN_EXISTING,     CREATE_NEW,
      OPEN_ALWAYS,   TRUNCATE_EXISTING, CREATE_ALWAYS};
  HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, kWin32Disposition[disposition],
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return kStatusHostDenied;
  out->h = h;
  if (!exists)
    *action = 2;
  else
    *action = disposition == 0 ? 0u : (disposition >= 4 ? 3u : 1u);
  return STATUS_SUCCESS;
}

static int CachePartitionIndex(const char *guestPath) {
  if (_stricmp(guestPath, "\\Device\\Harddisk0\\Cache0") == 0)
    return 0;
  if (_stricmp(guestPath, "\\Device\\Harddisk0\\Cache1") == 0)
    return 1;
  return -1;
}

static uint32_t OpenCachePartition(int index, HostFile *out,
                                   std::filesystem::path *hostPath) {
  std::error_code ec;
  const std::filesystem::path dir = McContentStoreDir();
  std::filesystem::create_directories(dir, ec);
  *hostPath = dir / fmt::format("cache{}.bin", index);
  HANDLE h = CreateFileW(hostPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return kStatusHostDenied;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(h, &size) ||
      static_cast<uint64_t>(size.QuadPart) != kCachePartitionBytes) {
    LARGE_INTEGER end{};
    end.QuadPart = static_cast<LONGLONG>(kCachePartitionBytes);
    if (!SetFilePointerEx(h, end, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) {
      CloseHandle(h);
      return kStatusHostDenied;
    }
  }
  out->h = h;
  out->fixedSize = kCachePartitionBytes;
  return STATUS_SUCCESS;
}

static uint32_t PublishFileObject(
    mcla::vfs::RpfVirtualFileSystem::OpenFileHandle &&fh) {
  auto *obj = CreateKernelObject<FileObject>(std::move(fh));
  if (!obj)
    return GUEST_INVALID_HANDLE_VALUE;
  const uint32_t handle = GetKernelHandle(obj);
  obj->identityHdrAddr = handle;
  {
    std::lock_guard guard{g_kernelLock};
    WrapperIdentityMap()[handle] = {obj, obj->header.Type};
  }
  return handle;
}

static uint32_t HostFileRead(const HostFile &hf, FileObject *fo,
                             be<uint64_t> *byteOffset, void *dst,
                             uint32_t length, uint64_t *offOut, uint64_t *got,
                             DWORD *err) {
  *got = 0;
  if (hf.dir || hf.h == INVALID_HANDLE_VALUE)
    return STATUS_INVALID_PARAMETER;
  const uint64_t off = ResolveIoOffset(byteOffset, fo, hf);
  *offOut = off;
  OVERLAPPED ov{};
  ov.Offset = static_cast<DWORD>(off);
  ov.OffsetHigh = static_cast<DWORD>(off >> 32);
  DWORD done = 0;
  if (!::ReadFile(hf.h, dst, length, &done, &ov)) {
    *err = ::GetLastError();
    return *err == ERROR_HANDLE_EOF ? kStatusEndOfFile : STATUS_UNSUCCESSFUL;
  }
  *got = done;
  fo->fileHandle.position = off + done;
  return (done == 0 && length != 0) ? kStatusEndOfFile : STATUS_SUCCESS;
}

static uint32_t HostFileWrite(uint32_t handle, const HostFile &hf,
                              uint32_t event, XIO_STATUS_BLOCK *ioStatus,
                              void *buffer, uint32_t length,
                              be<uint64_t> *byteOffset) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  FileObject *fo = HostFileObject(handle);
  const uint32_t bufAddr = mem.MapVirtual(buffer);
  uint32_t status = STATUS_SUCCESS;
  uint64_t off = 0;
  DWORD done = 0;
  if (hf.dir || hf.h == INVALID_HANDLE_VALUE || !fo) {
    status = STATUS_INVALID_PARAMETER;
  } else if (bufAddr == 0 || !mem.IsValid(bufAddr, length)) {
    status = 0xC0000005u;
  } else {
    off = ResolveIoOffset(byteOffset, fo, hf);
    if (hf.fixedSize != 0 && (off > hf.fixedSize || length > hf.fixedSize - off)) {

      status = kStatusEndOfFile;
    } else {
      OVERLAPPED ov{};
      ov.Offset = static_cast<DWORD>(off);
      ov.OffsetHigh = static_cast<DWORD>(off >> 32);
      if (!::WriteFile(hf.h, buffer, length, &done, &ov)) {
        status = STATUS_UNSUCCESSFUL;
      } else {
        fo->fileHandle.position = off + done;
        fo->fileHandle.size = HostFileSize(hf);
      }
    }
  }
  uint32_t n = 0;
  if (MarkerDue(hf.fixedSize ? g_mkCacheWrite : g_mkSaveWrite, &n)) {
    MCLA_LOG_WARN("{} #{} h={:08X} path='{}' off={:#x} len={} wrote={} "
                  "status={:08X} lr={:08X}",
                  hf.fixedSize ? "CACHE-PART-WRITE" : "SAVE-WRITE", n, handle,
                  fo ? fo->fileHandle.physical_path : std::string(), off,
                  length, done, status,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  if (ioStatus) {
    ioStatus->Status.set(status);
    ioStatus->Information.set(status == STATUS_SUCCESS ? done : 0);
  }
  if (status == STATUS_SUCCESS)
    SignalIoEvent(event);
  return status;
}

static uint32_t HostFileSetInfo(uint32_t handle, const HostFile &hf,
                                void *buffer, uint32_t length,
                                uint32_t infoClass, uint32_t *info) {
  *info = 0;
  if (infoClass != 13 && infoClass != 14 && infoClass != 19 && infoClass != 20)
    return STATUS_INVALID_INFO_CLASS;
  const uint32_t need = infoClass == 13 ? 1u : 8u;
  if (length < need)
    return STATUS_INFO_LENGTH_MISMATCH;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  FileObject *fo = HostFileObject(handle);
  const uint32_t addr = buffer ? mem.MapVirtual(buffer) : 0;
  if (!fo || addr == 0)
    return STATUS_INVALID_PARAMETER;
  uint64_t v = 0;
  if (need == 8 && !mem.ReadU64BE(addr, &v))
    return 0xC0000005u;
  switch (infoClass) {
  case 13:
    return STATUS_SUCCESS;
  case 14:
    fo->fileHandle.position = v;
    *info = 8;
    return STATUS_SUCCESS;
  case 19:
    *info = 8;
    return STATUS_SUCCESS;
  default: {
    if (hf.dir || hf.fixedSize != 0 || hf.h == INVALID_HANDLE_VALUE)
      return STATUS_INVALID_PARAMETER;
    LARGE_INTEGER end{};
    end.QuadPart = static_cast<LONGLONG>(v);
    if (!SetFilePointerEx(hf.h, end, nullptr, FILE_BEGIN) || !SetEndOfFile(hf.h))
      return STATUS_UNSUCCESSFUL;
    fo->fileHandle.size = v;
    *info = 8;
    return STATUS_SUCCESS;
  }
  }
}

static uint32_t NtQueryInformationFileImpl(uint32_t handle,
                                           uint32_t ioStatusAddr,
                                           uint32_t bufferAddr, uint32_t length,
                                           uint32_t infoClass) {

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  KernelObject *obj = nullptr;
  if (handle != GUEST_INVALID_HANDLE_VALUE && IsKernelObject(handle)) {
    KernelObject *o = GetKernelObject(handle);
    if (o && o->IsValid())
      obj = o;
  }
  FileObject *fileObj =
      (obj && obj->IsValid()) ? dynamic_cast<FileObject *>(obj) : nullptr;

  HostFile hostFile;
  const bool hosted = fileObj && LookupHostFile(handle, &hostFile);
  const bool hostDir = hosted && hostFile.dir;
  if (hosted && !hostDir)
    fileObj->fileHandle.size = HostFileSize(hostFile);

  if (fileObj && infoClass == 14 && bufferAddr != 0 && length >= 8) {
    (void)mem.WriteU64BE(bufferAddr, fileObj->fileHandle.position);
    if (ioStatusAddr) {
      (void)mem.WriteU32BE(ioStatusAddr, STATUS_SUCCESS);
      (void)mem.WriteU32BE(ioStatusAddr + 4, 8);
    }
    return STATUS_SUCCESS;
  }

  if (infoClass == 34 && bufferAddr != 0 && length >= 52 && fileObj) {

    const uint64_t fileSize = fileObj->fileHandle.size;
    (void)mem.WriteU64BE(bufferAddr + 0, 0);
    (void)mem.WriteU64BE(bufferAddr + 8, 0);
    (void)mem.WriteU64BE(bufferAddr + 16, 0);
    (void)mem.WriteU64BE(bufferAddr + 24, 0);
    (void)mem.WriteU64BE(bufferAddr + 32, fileSize);
    (void)mem.WriteU64BE(bufferAddr + 40, fileSize);
    (void)mem.WriteU32BE(bufferAddr + 48,
                         hostDir ? 0x10 : 0x20);
    if (ioStatusAddr) {
      (void)mem.WriteU32BE(ioStatusAddr, STATUS_SUCCESS);
      (void)mem.WriteU32BE(ioStatusAddr + 4, 52);
    }
    MCLA_LOG_INFO("NtQueryInformationFile: NETWORK_OPEN_INFO size={}",
                  fileSize);
    return STATUS_SUCCESS;
  }

  if (infoClass == 5 && bufferAddr != 0 && length >= 24 && fileObj) {
    const uint64_t fileSize = fileObj->fileHandle.size;
    (void)mem.WriteU64BE(bufferAddr + 0, fileSize);
    (void)mem.WriteU64BE(bufferAddr + 8, fileSize);
    (void)mem.WriteU32BE(bufferAddr + 16, 1);
    (void)mem.WriteU16BE(bufferAddr + 20,
                         hostDir ? 1 : 0);
    if (ioStatusAddr) {
      (void)mem.WriteU32BE(ioStatusAddr, STATUS_SUCCESS);
      (void)mem.WriteU32BE(ioStatusAddr + 4, 24);
    }
    return STATUS_SUCCESS;
  }

  if (infoClass != 5 && infoClass != 14 && infoClass != 34) {
    MCLA_LOG_WARN(
        "NtQueryInformationFile: class={} -> STATUS_INVALID_INFO_CLASS",
        infoClass);
    if (ioStatusAddr) {
      (void)mem.WriteU32BE(ioStatusAddr, STATUS_INVALID_INFO_CLASS);
      (void)mem.WriteU32BE(ioStatusAddr + 4, 0);
    }
    return STATUS_INVALID_INFO_CLASS;
  }

  MCLA_LOG_WARN("NtQueryInformationFile: class={} len={} handleValid={} -> "
                "INFO_LENGTH_MISMATCH",
                infoClass, length, fileObj != nullptr);
  if (ioStatusAddr) {
    (void)mem.WriteU32BE(ioStatusAddr, STATUS_INFO_LENGTH_MISMATCH);
    (void)mem.WriteU32BE(ioStatusAddr + 4, 0);
  }
  return STATUS_INFO_LENGTH_MISMATCH;
}

PPC_FUNC(__imp__NtQueryInformationFile) {
  FN_FIRE("imports:__imp__NtQueryInformationFile");

  ctx.r3.u32 = NtQueryInformationFileImpl(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                                          ctx.r6.u32, ctx.r7.u32);
}

uint32_t XGetGameRegion() {
  if (Config::Language == ELanguage::Japanese)
    return 0x0101;

  return 0x03FF;
}

uint32_t XamSessionCreateHandle(be<uint32_t> *handleOut) {
  if (!handleOut)
    return STATUS_INVALID_PARAMETER;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t obj = mem.Alloc(16, 8);
  if (obj == 0)
    return STATUS_NO_MEMORY;

  (void)mem.WriteU32BE(obj, 0);
  (void)mem.WriteU32BE(obj + 4, 0);
  handleOut->set(obj);
  return STATUS_SUCCESS;
}

uint32_t XamSessionRefObjByHandle(uint32_t handle, be<uint32_t> *objectOut) {
  if (!objectOut)
    return STATUS_INVALID_PARAMETER;
  if (handle == 0 || handle == 0xFFFFFFFF)
    return STATUS_INVALID_HANDLE;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t probe = 0;
  if (!mem.ReadU32BE(handle, &probe))
    return STATUS_INVALID_HANDLE;

  objectOut->set(handle);
  return STATUS_SUCCESS;
}

uint32_t XMsgStartIORequest(uint32_t App, uint32_t Message,
                            XXOVERLAPPED *lpOverlapped, void *Buffer,
                            uint32_t szBuffer) {

  {
    static std::atomic<uint32_t> s_xmsgCalls{0};
    const uint32_t n = s_xmsgCalls.fetch_add(1) + 1;
    if (n <= 100) {
      MCLA_LOG_INFO(
          "XMSG-IO #{} App={:08X} Msg={:08X} ovl={:08X} buf={:08X} sz={:08X} "
          "lr={:08X}",
          n, App, Message,
          lpOverlapped
              ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lpOverlapped))
              : 0,
          static_cast<uint32_t>(reinterpret_cast<uintptr_t>(Buffer)), szBuffer,
          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  (void)App;
  (void)Message;
  (void)Buffer;

  if (lpOverlapped) {

    lpOverlapped->Error.set(STATUS_SUCCESS);
    lpOverlapped->Length.set(szBuffer);

    if (lpOverlapped->hEvent) {
      XKEVENT *event =
          (XKEVENT *)mcla::kernel::GuestMemoryHeap::Instance().Translate(
              lpOverlapped->hEvent);
      if (event) {
        QueryKernelObject<Event>(*event)->Set();
        NotifyWaitMultipleGeneration();
      }
    }
  }

  return STATUS_SUCCESS;
}

namespace {

struct XamSyntheticProfile {
  uint64_t xuid;
  uint32_t signinState;
  const char *name;
};
constexpr XamSyntheticProfile kXamSynthProfile = {0xB13EBABEBABEBABEull, 1u,
                                                  "SWA"};

struct XamSynthCounters {
  std::atomic<uint64_t> attempts{0};
  std::atomic<uint64_t> refusals{0};
};
XamSynthCounters g_xamSynthSigninState, g_xamSynthSigninInfo,
    g_xamSynthSigninUI, g_xamSynthProfileSettings;

const char *XamSynthName() {
  static const std::string s_name = [] {
    std::string n;
    if (const char *e = std::getenv("MCLA_PROFILE_NAME")) {
      for (; *e && n.size() < 15; ++e)
        if (*e >= 0x20 && *e < 0x7F) n += *e;
    }
    return n.empty() ? std::string(kXamSynthProfile.name) : n;
  }();
  return s_name.c_str();
}

uint32_t XamSynthSignedInSlots() {
  static const uint32_t s_slots = [] {
    const char *e = std::getenv("MCLA_NO_SIGNIN");
    return (e && e[0] == '1') ? 1u : 4u;
  }();
  return s_slots;
}

void XamSynthEmit(const char *consumer, XamSynthCounters &c, uint64_t n,
                  const char *detail) {
  if (n <= 8 || (n % 200) == 0) {
    const uint64_t refusals =
        c.refusals.load(std::memory_order_relaxed);
    MCLA_LOG_WARN("SYNTH-PROFILE fabricated [{}] #{} attempts={} refusals={}: "
                  "xuid={:016X} signinState={} name=\"{}\" -- this host has NO "
                  "user profile (census: src/ has no profile store); {} "
                  "REMOVAL TRIGGER: delete kXamSynthProfile as ONE commit when "
                  "a real profile store exists, or when a soak reaches the menu "
                  "with this block deleted. glr={:08X}",
                  consumer, n, n, refusals, kXamSynthProfile.xuid,
                  kXamSynthProfile.signinState, XamSynthName(), detail,
                  g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }
}
}

uint32_t XamUserGetSigninState(uint32_t userIndex) {
  const uint64_t n = g_xamSynthSigninState.attempts.fetch_add(
                         1, std::memory_order_relaxed) +
                     1;

  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("XAM-SIGNIN-STATE #{} userIndex={} -> {} (SYNTHETIC signed in)",
                  n, userIndex, kXamSynthProfile.signinState);
  }

  if (userIndex >= XamSynthSignedInSlots()) {
    const uint64_t m = g_xamSynthSigninState.refusals.fetch_add(
                           1, std::memory_order_relaxed) +
                       1;
    if (m <= 8 || (m % 200) == 0) {
      MCLA_LOG_WARN("XAM-SIGNIN-STATE #{} slot {} -> 0 (NO SUCH USER): "
                    "xam_user.cc:64-68 only ever reads a profile for slot 0, and "
                    "this host has none. refusals={}",
                    n, userIndex, m);
    }
    return 0u;
  }
  XamSynthEmit("XamUserGetSigninState", g_xamSynthSigninState, n,
               "slot 0 answered from the constant, not from a profile.");
  return kXamSynthProfile.signinState;
}

uint32_t XamGetSystemVersion() {

  return 0x00021755;
}

uint32_t XamContentDelete(uint32_t userIndex, void *deviceId,
                          XCONTENT_DATA *contentData,
                          XXOVERLAPPED *overlapped) {
  (void)userIndex;
  (void)deviceId;
  (void)contentData;

  (void)overlapped;
  static std::atomic<uint64_t> s_seen{0};
  const uint64_t n = s_seen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("XAM-CONTENT-DELETE #{} -> X_ERROR_PATH_NOT_FOUND "
                  "(0x00000003): no content store on this host, so nothing was "
                  "deleted and the overlapped was NOT completed (was "
                  "ERROR_SUCCESS) glr={:08X}",
                  n,
                  g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }
  return 0x00000003u;
}

uint32_t XamContentGetCreator(uint32_t userIndex,
                              const XCONTENT_DATA *contentData,
                              be<uint32_t> *isCreator, be<uint64_t> *xuid,
                              XXOVERLAPPED *overlapped) {
  (void)userIndex;
  (void)contentData;
  (void)overlapped;
  if (isCreator)
    *isCreator = 0;
  if (xuid)
    *xuid = 0;
  static std::atomic<uint64_t> s_seen{0};
  const uint64_t n = s_seen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("XAM-CONTENT-CREATOR #{} -> isCreator=0 xuid=0 + "
                  "X_ERROR_PATH_NOT_FOUND (0x00000003): no content store, so "
                  "nobody created anything (was isCreator=1 with a fabricated "
                  "xuid 0xB13EBABEBABEBABE) glr={:08X}",
                  n,
                  g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }
  return 0x00000003u;
}

uint32_t NtSetEvent(uint32_t handle, uint32_t *previousState);

void McCompleteXamOverlapped(XXOVERLAPPED *ovl, uint32_t result,
                             uint32_t length) {
  if (!ovl)
    return;
  ovl->Error.set(result);
  ovl->Length.set(length);
  ovl->dwExtendedError.set(result == 0 ? 0u : ((result & 0xFFFFu) | 0x80070000u));
  if (ovl->hEvent != 0)
    NtSetEvent(ovl->hEvent, nullptr);
}

uint32_t XamContentGetDeviceState(uint32_t deviceId, XXOVERLAPPED *overlapped) {
  const bool known = (deviceId == 1 || deviceId == 2);
  static std::atomic<uint64_t> s_seen{0};
  const uint64_t n = s_seen.fetch_add(1, std::memory_order_relaxed) + 1;

  static std::atomic<uint64_t> s_dev1{0}, s_dev2{0}, s_devOther{0};
  (deviceId == 1 ? s_dev1 : deviceId == 2 ? s_dev2 : s_devOther)
      .fetch_add(1, std::memory_order_relaxed);
  if (n <= 16 || n % 1000 == 0) {
    MCLA_LOG_ERROR("XAM-DEVICE-STATE total={} dev1={} dev2={} other={} "
                   "lastDev={:08X} lastLr={:08X}",
                   n, s_dev1.load(std::memory_order_relaxed),
                   s_dev2.load(std::memory_order_relaxed),
                   s_devOther.load(std::memory_order_relaxed), deviceId,
                   g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("XAM-CONTENT-DEVICE #{} deviceId={:08X} -> {} ovl={} "
                  "glr={:08X}",
                  n, deviceId,
                  known ? "X_ERROR_SUCCESS (F-949 host content store)"
                        : "X_ERROR_DEVICE_NOT_CONNECTED (0x0000048F)",
                  overlapped ? 1 : 0,
                  g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }

  if (!known)
    return 0x0000048Fu;
  if (overlapped) {
    McCompleteXamOverlapped(overlapped, 0, 0);
    return 0x000003E5u;
  }
  return 0;
}

uint32_t XamUserGetSigninInfo(uint32_t userIndex, uint32_t flags,
                              XUSER_SIGNIN_INFO *info) {
  const uint64_t n = g_xamSynthSigninInfo.attempts.fetch_add(
                         1, std::memory_order_relaxed) +
                     1;
  if (!info) {

    g_xamSynthSigninInfo.refusals.fetch_add(1, std::memory_order_relaxed);
    MCLA_LOG_WARN("XAM-SIGNIN-INFO #{} -> ERROR_INVALID_PARAMETER (null info) "
                  "glr={:08X}",
                  n, g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
    return ERROR_INVALID_PARAMETER;
  }

  memset(info, 0, sizeof(*info));
  if (userIndex >= XamSynthSignedInSlots()) {

    const uint64_t m = g_xamSynthSigninInfo.refusals.fetch_add(
                           1, std::memory_order_relaxed) +
                       1;
    if (m <= 8 || (m % 200) == 0) {
      MCLA_LOG_WARN("XAM-SIGNIN-INFO #{} slot {} -> 0x00000525 "
                    "ERROR_NO_SUCH_USER (zero-filled per xam_user.cc:91) "
                    "refusals={}",
                    n, userIndex, m);
    }
    return 0x00000525;
  }
  (void)flags;
  info->xuid = kXamSynthProfile.xuid + userIndex;
  info->SigninState = kXamSynthProfile.signinState;
  strncpy(info->Name, XamSynthName(), sizeof(info->Name) - 1);
  info->Name[sizeof(info->Name) - 1] = '\0';
  XamSynthEmit("XamUserGetSigninInfo", g_xamSynthSigninInfo, n,
               "the three fields Xenia reads from user_profile() are constants.");
  return 0;
}

uint32_t XamShowSigninUI() {
  const uint64_t n = g_xamSynthSigninUI.attempts.fetch_add(
                         1, std::memory_order_relaxed) +
                     1;
  if (n <= 20 || (n % 100) == 0) {
    MCLA_LOG_INFO("XAM-CENSUS[SigninUI] #{:04} lr={:08X}", n,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  XamNotifyEnqueueEvent(0x0000000A, 1);

  XamNotifyEnqueueEvent(0x00000009, 0);
  XamSynthEmit("XamShowSigninUI", g_xamSynthSigninUI, n,
               "no UI is displayed; the two XN_SYS_* notifications Xenia sends "
               "are sent for real instead.");
  return 0;
}

uint32_t NtSetEvent(uint32_t handle, uint32_t *previousState);

uint32_t XamShowDeviceSelectorUI(uint32_t userIndex, uint32_t contentType,
                                 uint32_t contentFlags, uint64_t totalRequested,
                                 be<uint32_t> *deviceId,
                                 XXOVERLAPPED *overlapped) {
  XamNotifyEnqueueEvent(9, true);
  if (deviceId) *deviceId = 1;
  XamNotifyEnqueueEvent(9, false);
  if (overlapped) {
    overlapped->InternalLow = 0;
    overlapped->InternalHigh = 0;
    if (overlapped->hEvent != 0) {
      NtSetEvent(overlapped->hEvent, nullptr);
    }
    return 0x000003E5u;
  }
  return 0;
}

void XamShowDirtyDiscErrorUI() {

  MCLA_LOG_INFO("XamShowDirtyDiscErrorUI called (suppressed)");

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint64_t lr = g_ppcContext ? g_ppcContext->lr : 0;
  uint32_t sp = g_ppcContext ? g_ppcContext->r1.u32 : 0;
  for (int depth = 0; depth < 16; ++depth) {
    MCLA_LOG_INFO("  dirty-disc chain[{}]: lr=0x{:08X} sp=0x{:08X}", depth,
                  static_cast<uint32_t>(lr), sp);
    uint32_t nextSp = 0;
    uint32_t nextLr = 0;
    if (sp == 0 || !mem.ReadU32BE(sp, &nextSp) ||
        !mem.ReadU32BE(sp + 4, &nextLr))
      break;
    if (nextSp <= sp || (nextSp & 3) != 0)
      break;
    lr = nextLr;
    sp = nextSp;
  }
  spdlog::default_logger()->flush();
}

void XamEnableInactivityProcessing() {

}

void XamResetInactivity() {

}

uint32_t XamShowMessageBoxUIEx(uint32_t userIndex, be<uint16_t> *title,
                                be<uint16_t> *text, uint32_t buttons,
                                uint32_t pwszButtons, uint32_t focusButton,
                                uint32_t flags, uint32_t unk,
                                be<uint32_t> *result,
                                XXOVERLAPPED *overlapped) {
  static std::atomic<uint32_t> s_census{0};
  const uint32_t n = s_census.fetch_add(1) + 1;
  if (n <= 20 || (n % 100) == 0) {
    MCLA_LOG_INFO("XAM-CENSUS[MsgBoxUIEx] #{:04} user={} buttons={} flags=0x{:X} ovl={} lr={:08X}",
                  n, userIndex, buttons, flags, overlapped ? 1 : 0,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  (void)userIndex;
  (void)title;
  (void)text;
  (void)buttons;
  (void)pwszButtons;
  (void)focusButton;
  (void)flags;
  (void)unk;
  XamNotifyEnqueueEvent(9, 1);
  if (result)
    *result = 0;
  XamNotifyEnqueueEvent(9, 0);
  if (overlapped) {
    McCompleteXamOverlapped(overlapped, 0, 0);
    return 0x000003E5u;
  }
  return 0;
}

void XamLoaderTerminateTitle() {

  MCLA_LOG_INFO("XamLoaderTerminateTitle called");
  spdlog::default_logger()->flush();
}

static void EnsureXboxkrnlRuntimeInit();
static uint32_t GetExecutableXexHeaderVa();
uint32_t RtlImageXexHeaderField(uint32_t xexHeaderPtr, uint32_t field);

uint32_t XamGetExecutionId(uint32_t infoOutPtr) {
  if (!infoOutPtr) {
    return 0xC000000Du;
  }
  EnsureXboxkrnlRuntimeInit();
  const uint32_t hdrVa = GetExecutableXexHeaderVa();
  if (!hdrVa) {
    return 0xC0000225u;
  }
  const uint32_t execIdVa = RtlImageXexHeaderField(hdrVa, 0x00040006u);
  if (!execIdVa) {
    return 0xC0000225u;
  }
  if (!mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(infoOutPtr,
                                                            execIdVa)) {
    return 0xC000000Du;
  }
  return 0u;
}

void XamLoaderLaunchTitle() {

}

uint32_t XamLoaderMediaGetInfo(uint32_t mediaId, void *infoBuffer) {

  (void)infoBuffer;
  static std::atomic<uint64_t> s_seen{0};
  const uint64_t n = s_seen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("XAM-MEDIA-INFO #{} mediaId={:08X} -> "
                  "X_ERROR_DEVICE_NOT_CONNECTED (0x0000048F): no media on this "
                  "host, 0 bytes written to the info buffer (was "
                  "ERROR_SUCCESS plus a fabricated XAM_MEDIA_TYPE_GAME_DVD "
                  "record written to r4 rather than to the caller's buffer) "
                  "glr={:08X}",
                  n, mediaId,
                  g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }
  return 0x0000048Fu;
}

uint32_t XamLoaderGetDvdTrayState() {

  return 0;
}

uint32_t XGetLanguage() { return (uint32_t)Config::Language; }

uint32_t XGetAVPack() {

  return 3;
}

uint32_t NtCreateFile(be<uint32_t> *FileHandle, uint32_t DesiredAccess,
                      XOBJECT_ATTRIBUTES *Attributes,
                      XIO_STATUS_BLOCK *IoStatusBlock, uint64_t *AllocationSize,
                      uint32_t FileAttributes, uint32_t ShareAccess,
                      uint32_t CreateDisposition, uint32_t CreateOptions);

uint32_t NtOpenFile(be<uint32_t> *FileHandle, uint32_t DesiredAccess,
                    XOBJECT_ATTRIBUTES *Attributes,
                    XIO_STATUS_BLOCK *IoStatusBlock, uint32_t OpenOptions) {

  {
    static std::atomic<uint32_t> s_census{0};
    const uint32_t n = s_census.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (n % 100) == 0) {
      MCLA_LOG_INFO("NFS-CENSUS[Open] #{:04} disp=1 opts=0x{:X} access=0x{:X} "
                    "lr={:08X}",
                    n, OpenOptions, DesiredAccess,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u));
    }
  }

  return NtCreateFile(FileHandle, DesiredAccess, Attributes, IoStatusBlock,
                      nullptr, 0,
                      0, 1,
                      OpenOptions);
}

void RtlInitAnsiString(XANSI_STRING *destination, char *source) {
  const uint16_t length = source ? static_cast<uint16_t>(strlen(source)) : 0;

  destination->Length.set(length);
  destination->MaximumLength.set(length + 1);
  destination->Buffer = xpointer<char>(source);
}

uint32_t NtCreateFile(be<uint32_t> *FileHandle, uint32_t DesiredAccess,
                      XOBJECT_ATTRIBUTES *Attributes,
                      XIO_STATUS_BLOCK *IoStatusBlock, uint64_t *AllocationSize,
                      uint32_t FileAttributes, uint32_t ShareAccess,
                      uint32_t CreateDisposition, uint32_t CreateOptions) {

  {
    static std::atomic<uint32_t> s_census{0};
    const uint32_t n = s_census.fetch_add(1) + 1;
    if (n <= 20 || (n % 100) == 0) {
      MCLA_LOG_INFO("NFS-CENSUS[Create] #{:04} disp={} opts=0x{:X} lr={:08X}", n,
                    CreateDisposition, CreateOptions,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }
  (void)FileAttributes;
  (void)ShareAccess;
  (void)CreateDisposition;
  (void)CreateOptions;
  (void)AllocationSize;

  if (!FileHandle || !Attributes || !IoStatusBlock) {
    return 0xC000000D;
  }

  XANSI_STRING *name = Attributes->Name.get();
  if (!name || !name->Buffer) {
    IoStatusBlock->Status.set(0xC0000034);
    return 0xC0000034;
  }

  char guestPath[260];
  uint16_t length = name->Length.get();
  if (length >= sizeof(guestPath))
    length = sizeof(guestPath) - 1;

  void *srcPtr =
      mcla::kernel::GuestMemoryHeap::Instance().Translate(name->Buffer.ptr);
  if (!srcPtr) {
    IoStatusBlock->Status.set(0xC0000005);
    return 0xC0000005;
  }

  memcpy(guestPath, srcPtr, length);
  guestPath[length] = '\0';

  std::string virtualPath = mcla::vfs::GuestPathToVirtual(guestPath);
  MCLA_LOG_INFO("NtCreateFile: '{}' -> '{}'", guestPath, virtualPath);

  if (strstr(virtualPath.c_str(), ".bik") ||
      strstr(virtualPath.c_str(), ".BIK")) {
    MCLA_LOG_INFO("BIK MOVIE OPEN: '{}' -> '{}'", guestPath, virtualPath);
  }

  {
    HostFile hf;
    std::filesystem::path hostPath;
    uint32_t status = STATUS_SUCCESS;
    uint32_t action = 1;
    bool bad = false;
    const int cacheIdx = CachePartitionIndex(guestPath);
    const bool isCache = cacheIdx >= 0;
    if (isCache || ResolveContentPath(guestPath, &hostPath, &bad)) {
      if (isCache)
        status = OpenCachePartition(cacheIdx, &hf, &hostPath);
      else
        status = bad ? kStatusObjectNameInvalid
                     : HostOpenPath(hostPath, CreateDisposition, CreateOptions,
                                    &hf, &action);
      uint32_t handle = GUEST_INVALID_HANDLE_VALUE;
      if (status == STATUS_SUCCESS) {
        mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh{};
        fh.virtual_path = guestPath;
        fh.physical_path = hostPath.string();
        fh.size = hf.dir ? 0 : HostFileSize(hf);
        handle = PublishFileObject(std::move(fh));
        if (handle == GUEST_INVALID_HANDLE_VALUE) {
          if (hf.h != INVALID_HANDLE_VALUE)
            CloseHandle(hf.h);
          status = STATUS_NO_MEMORY;
        } else {

          constexpr uint32_t kWriteAccessMask = 0x40000000u | 0x10000000u | 0x2u | 0x4u;
          if (!isCache && (DesiredAccess & kWriteAccessMask) != 0u)
            hf.isContentWrite = true;
          {
            std::lock_guard lk(g_hostFileLock);
            g_hostFiles[handle] = hf;
          }
          FileHandle->set(handle);
        }
      }
      uint32_t n = 0;
      if (MarkerDue(isCache ? g_mkCacheOpen : g_mkSaveOpen, &n)) {
        MCLA_LOG_WARN("{} #{} guest='{}' host='{}' disp={} opts=0x{:X} "
                      "status={:08X} action={} dir={} h={:08X} lr={:08X}",
                      isCache ? "CACHE-PART-OPEN" : "SAVE-CREATE", n, guestPath,
                      hostPath.string(), CreateDisposition, CreateOptions,
                      status, action, hf.dir ? 1 : 0, handle,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      }
      IoStatusBlock->Status.set(status);
      IoStatusBlock->Information.set(status == STATUS_SUCCESS ? action : 0);
      return status;
    }
  }

  mcla::vfs::RpfVirtualFileSystem &vfs =
      mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fileHandle;
  const bool vfsOpened = vfs.OpenFile(virtualPath, fileHandle);
  if (!vfsOpened && vfs.IsDirectory(virtualPath)) {

    uint32_t status = STATUS_SUCCESS;
    if (CreateOptions & kFileNonDirectoryFile)
      status = kStatusFileIsADirectory;
    else if (CreateDisposition == 2)
      status = kStatusNameCollision;
    else if (CreateDisposition != 1 && CreateDisposition != 3)
      status = kStatusHostDenied;
    uint32_t n = 0;
    if (MarkerDue(g_mkGameDir, &n)) {
      MCLA_LOG_WARN("GAME-DIR-OPEN #{} guest='{}' vfs='{}' disp={} opts=0x{:X} "
                    "status={:08X} lr={:08X}",
                    n, guestPath, virtualPath, CreateDisposition, CreateOptions,
                    status,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
    if (status != STATUS_SUCCESS) {
      IoStatusBlock->Status.set(status);
      IoStatusBlock->Information.set(0);
      return status;
    }

    fileHandle = mcla::vfs::RpfVirtualFileSystem::OpenFileHandle{};
    fileHandle.virtual_path = virtualPath;
  } else if (!vfsOpened) {

    constexpr auto startsWithDevice = [](const char *p) {
      return std::strncmp(p, "\\Device\\", 8) == 0 ||
             std::strncmp(p, "/Device/", 8) == 0;
    };
    const bool isRawDevice = startsWithDevice(guestPath);
    if (!isRawDevice) {
      MCLA_LOG_WARN("NtCreateFile: FAILED '{}' (guest '{}') -> "
                    "STATUS_OBJECT_NAME_NOT_FOUND",
                    virtualPath, guestPath);
      mcla::p0ring::NoteOpen(virtualPath.c_str(), 0u, 0xC0000034u, false,
                             static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      IoStatusBlock->Status.set(0xC0000034);
      return 0xC0000034;
    }
    MCLA_LOG_INFO("NtCreateFile: raw device '{}' -> empty pseudo-file",
                  guestPath);
    fileHandle = mcla::vfs::RpfVirtualFileSystem::OpenFileHandle{};
    fileHandle.virtual_path = virtualPath;
    fileHandle.size = 0;
    fileHandle.position = 0;
  }

  const uint32_t kernelHandle = PublishFileObject(std::move(fileHandle));

  if (kernelHandle == GUEST_INVALID_HANDLE_VALUE) {
    IoStatusBlock->Status.set(STATUS_NO_MEMORY);
    IoStatusBlock->Information.set(0);
    return STATUS_NO_MEMORY;
  }
  FileHandle->set(kernelHandle);
  if (static const bool s_io = std::getenv("MCLA_IOTRACE") != nullptr; s_io)
    MCLA_LOG_ERROR("IOTRACE open '{}'", virtualPath);
  MCLA_LOG_INFO("NtCreateFile: '{}' opened, handle={:08X}", virtualPath,
                kernelHandle);
  mcla::p0ring::NoteOpen(virtualPath.c_str(), kernelHandle, 0u, true,
                         static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));

  IoStatusBlock->Status.set(STATUS_SUCCESS);
  IoStatusBlock->Information.set(1);

  return STATUS_SUCCESS;
}

uint32_t NtClose(uint32_t handle) {
  if (handle == GUEST_INVALID_HANDLE_VALUE)
    return 0xFFFFFFFF;
  if (handle == 0 || handle == CURRENT_THREAD_HANDLE)
    return STATUS_SUCCESS;
  if (ReleaseKernelHandleRef(handle))
    return STATUS_SUCCESS;

  if (IsKernelObject(handle)) {
    KernelObject *obj = GetKernelObject(handle);
    MCLA_LOG_DEBUG("NtClose: handle={:08X} valid={}", handle,
                   obj ? obj->IsValid() : false);
    if (obj && obj->IsValid()) {
      if (auto *th = dynamic_cast<GuestThreadHandle *>(obj)) {
        if (th == GetCurrentGuestThreadHandle() || !IsGuestThreadFinished(th)) {
          MCLA_LOG_DEBUG("NtClose: deferring live thread handle={:08X}", handle);
          return STATUS_SUCCESS;
        }
      }

      {
        std::lock_guard lk(g_hostFileLock);
        if (auto it = g_hostFiles.find(handle); it != g_hostFiles.end()) {
          if (it->second.h != INVALID_HANDLE_VALUE)
            CloseHandle(it->second.h);
          g_hostFiles.erase(it);
        }
      }

      FileObject *fileObj = dynamic_cast<FileObject *>(obj);
      if (fileObj) {
        mcla::vfs::RpfVirtualFileSystem::Instance().CloseFile(
            fileObj->fileHandle);
      }
      DestroyKernelObject(obj);
    }

    return 0;
  } else {
    return 0;
  }
}

namespace {
std::atomic<uint64_t> g_nfsSetInfoSeen{0};
std::atomic<uint64_t> g_nfsSetInfoRefused{0};

constexpr uint32_t kSetInfoClassSlots = 32;
std::atomic<uint64_t> g_nfsSetInfoByClass[kSetInfoClassSlots];
}

uint32_t NtSetInformationFile(uint32_t handle, XIO_STATUS_BLOCK *ioStatus,
                              void *buffer, uint32_t length,
                              uint32_t infoClass) {

  {
    HostFile hf;
    uint32_t info = 0;
    const uint32_t st = LookupHostFile(handle, &hf)
                            ? HostFileSetInfo(handle, hf, buffer, length,
                                              infoClass, &info)
                            : STATUS_INVALID_INFO_CLASS;
    if (st != STATUS_INVALID_INFO_CLASS) {
      uint32_t n = 0;
      if (MarkerDue(g_mkSaveSetInfo, &n)) {
        MCLA_LOG_WARN("SAVE-SETINFO #{} h={:08X} class={} len={} status={:08X} "
                      "lr={:08X}",
                      n, handle, infoClass, length, st,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      }
      if (ioStatus) {
        ioStatus->Status.set(st);
        ioStatus->Information.set(st == STATUS_SUCCESS ? info : 0);
      }
      return st;
    }
  }

  if (infoClass == 14) {
    FileObject *fileObj =
        dynamic_cast<FileObject *>(ResolveKernelObjectSafe(handle));
    if (fileObj) {
      if (length < 8) {
        if (ioStatus) {
          ioStatus->Status.set(STATUS_INFO_LENGTH_MISMATCH);
          ioStatus->Information.set(0);
        }
        return STATUS_INFO_LENGTH_MISMATCH;
      }
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      const uint32_t bufAddr = buffer ? mem.MapVirtual(buffer) : 0u;
      uint64_t pos = 0;
      if (bufAddr == 0 || !mem.ReadU64BE(bufAddr, &pos)) {
        if (ioStatus) {
          ioStatus->Status.set(0xC0000005u);
          ioStatus->Information.set(0);
        }
        return 0xC0000005u;
      }
      fileObj->fileHandle.position = pos;
      if (ioStatus) {
        ioStatus->Status.set(STATUS_SUCCESS);
        ioStatus->Information.set(8);
      }
      return STATUS_SUCCESS;
    }
  }

  const uint64_t seen =
      g_nfsSetInfoSeen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (infoClass < kSetInfoClassSlots) {
    g_nfsSetInfoByClass[infoClass].fetch_add(1, std::memory_order_relaxed);
  }
  g_nfsSetInfoRefused.fetch_add(1, std::memory_order_relaxed);

  if (seen <= 8 || (seen % 200) == 0) {
    const uint32_t glr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    MCLA_LOG_WARN(
        "NFS-SETINFO #{} h={:08X} class={} len={} -> REFUSED "
        "STATUS_INVALID_INFO_CLASS (0xC0000003): this function implements NO "
        "class (was STATUS_SUCCESS for every class and handle, with nothing "
        "written). Information=0, completion event NOT signalled. seen={} "
        "refused={} glr={:08X}",
        seen, handle, infoClass, length, seen,
        g_nfsSetInfoRefused.load(std::memory_order_relaxed), glr);
  }

  if (ioStatus) {
    ioStatus->Status.set(STATUS_INVALID_INFO_CLASS);
    ioStatus->Information.set(0);
  }
  return STATUS_INVALID_INFO_CLASS;
}

uint32_t FscSetCacheElementCount() {
  static std::atomic<uint64_t> s_seen{0};
  const uint64_t n = s_seen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("FSC-CACHECOUNT #{} -> ERROR_INVALID_FUNCTION (0x00000001): "
                  "not implemented, cache element count NOT changed (was "
                  "ERROR_SUCCESS with nothing done) glr={:08X}",
                  n,
                  g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }
  return 0x00000001u;
}

static constexpr uint8_t kIrqlPassive = 0;
static constexpr uint8_t kIrqlDispatch = 2;
static constexpr uint8_t kIrqlDpc = 3;

static thread_local uint8_t t_hostIrql = kIrqlPassive;

struct HostApc {
  uint32_t routine = 0;
  uint32_t context = 0;
  uint32_t arg1 = 0;
  uint32_t arg2 = 0;
};

static std::atomic<uint32_t> s_lookupOob{0};
static void MclaLogLookupOob(const char *site, uint32_t va) {
  const uint32_t n = s_lookupOob.fetch_add(1) + 1;
  if (n <= 8 || (n % 1000) == 0)
    MCLA_LOG_WARN("LOOKUP-OOB #{} site={} va={:08X} -- guest VA outside the "
                  "recompiled code range; lookup refused, the callback is "
                  "DROPPED",
                  n, site, va);
}

static constexpr uint32_t kMaxPendingApcs = 8;
static thread_local HostApc t_pendingApcs[kMaxPendingApcs];
static thread_local uint32_t t_pendingApcCount = 0;

static uint32_t DeliverPendingApcs() {
  uint32_t delivered = 0;
  while (t_pendingApcCount > 0) {
    const HostApc apc = t_pendingApcs[--t_pendingApcCount];
    uint8_t *base = mcla::kernel::g_memory.base;

    PPCFunc *fn = mcla::kernel::g_memory.FindFunction(apc.routine);
    if (fn == nullptr) {
      static std::atomic<uint32_t> s_apcUnresolved{0};
      const uint32_t n = s_apcUnresolved.fetch_add(1) + 1;
      if (n <= 8 || (n % 500) == 0)
        MCLA_LOG_WARN("APC-UNRESOLVED #{} routine={:08X} - not a registered "
                      "guest function; the APC is DROPPED (the console would "
                      "have called it)",
                      n, apc.routine);
      continue;
    }
    PPCContext ctx{};
    ctx.r3.u32 = apc.context;
    ctx.r4.u32 = apc.arg1;
    ctx.r5.u32 = apc.arg2;
    if (g_ppcContext) {
      ctx.r13 = g_ppcContext->r13;
      ctx.r1 = g_ppcContext->r1;
      ctx.msr = g_ppcContext->msr;
    }
    PPCContext *savedCtx = GetPPCContext();
    SetPPCContext(ctx);
    fn(ctx, base);
    if (savedCtx != nullptr)
      SetPPCContext(*savedCtx);
    ++delivered;
    static std::atomic<uint32_t> s_apcDelivered{0};
    const uint32_t dn = s_apcDelivered.fetch_add(1) + 1;
    if (dn <= 40 || (dn % 500) == 0)
      MCLA_LOG_INFO("APC-DELIVER #{} routine={:08X} context={:08X}", dn,
                    apc.routine, apc.context);
  }
  return delivered;
}

static inline bool HasPendingApc() { return t_pendingApcCount > 0; }

static void QueueGuestApc(uint32_t routine, uint32_t context, uint32_t arg1,
                          uint32_t arg2) {
  if (t_pendingApcCount >= kMaxPendingApcs) {
    static std::atomic<uint32_t> s_apcFull{0};
    const uint32_t n = s_apcFull.fetch_add(1) + 1;
    if (n <= 8 || (n % 500) == 0)
      MCLA_LOG_WARN("APC-QUEUE-FULL #{} (cap {}) - the APC is DROPPED", n,
                    kMaxPendingApcs);
    return;
  }
  t_pendingApcs[t_pendingApcCount++] = HostApc{routine, context, arg1, arg2};
  NotifyWaitMultipleGeneration();
}

static inline uint32_t HostRaiseIrql(uint8_t level) {
  const uint8_t old = t_hostIrql;
  t_hostIrql = level;
  return old;
}

static inline void HostLowerIrql(uint8_t level) {
  if (level > kIrqlDpc) {
    static std::atomic<uint32_t> s_badIrql{0};
    const uint32_t n = s_badIrql.fetch_add(1) + 1;
    if (n <= 8 || (n % 500) == 0)
      MCLA_LOG_WARN("IRQL-BAD-LEVEL #{} level={} -> PASSIVE", n,
                    static_cast<unsigned>(level));
    level = kIrqlPassive;
  }
  t_hostIrql = level;
  DeliverPendingApcs();
}

static inline uint8_t HostCurrentIrql() { return t_hostIrql; }

namespace {

struct SemCntSlot
{
    uint32_t handle;
    uint32_t hits;
    bool seenZero;
    bool starved;
};
constexpr uint32_t kSemCntSlots = 64;
SemCntSlot g_semCntSlots[kSemCntSlots] = {};
std::atomic<uint32_t> g_semCntRows{0};
std::atomic<uint64_t> g_semCntWaits{0};
std::atomic<uint64_t> g_semCntReleases{0};
std::atomic<uint64_t> g_semCntBlocked{0};

SemCntSlot* SemCntFind(uint32_t handle)
{
    for (uint32_t i = 0; i < kSemCntSlots; ++i)
        if (g_semCntSlots[i].handle == handle)
            return &g_semCntSlots[i];
    for (uint32_t i = 0; i < kSemCntSlots; ++i)
    {
        if (g_semCntSlots[i].handle == 0)
        {
            g_semCntSlots[i].handle = handle;
            return &g_semCntSlots[i];
        }
    }
    return nullptr;
}

void SemCntSnapshot(KernelObject *obj, uint32_t *cnt, uint32_t *max,
                    uint32_t *waiters)
{
    *cnt = 0xFFFFFFFFu;
    *max = 0;
    *waiters = 0;
    if (obj == nullptr)
        return;
    __try {
        if (!obj->IsValid())
            return;
        if (obj->header.Type == 5)
        {
            auto *s = static_cast<Semaphore *>(obj);
            *cnt = s->LiveCount();
            *max = s->maximumCount;
            *waiters = s->BlockedWaiters();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        MCLA_LOG_ERROR("STEP6 SemCntSnapshot FAULTED on obj={:p}!", (void*)obj);
        *cnt = 0xFFFFFFFFu;
    }
}

bool SemCntRow(const char *op, uint32_t handle, KernelObject *obj,
               uint32_t liveCount, uint32_t maxCount, uint32_t waiters,
               uint32_t extra, uint32_t lr, bool force)
{
    const char *cls = "other";
    uint32_t shown = liveCount;
    if (obj != nullptr)
    {
        if (SafeDynamicCast<Semaphore>(obj) != nullptr)
            cls = "sema";
        else if (SafeDynamicCast<Event>(obj) != nullptr)
            cls = "event";
    }
    if (std::strcmp(cls, "sema") != 0)
        shown = 0xFFFFFFFFu;

    bool print = force;
    SemCntSlot *slot = SemCntFind(handle);
    if (!print)
    {
        if (waiters > 0)
            print = true;
        else if (slot != nullptr)
        {
            if (liveCount == 0 && !slot->seenZero)
                print = true;
            else if (slot->starved)
                print = true;
            else if (slot->hits < 8 || (slot->hits % 500) == 0)
                print = true;
        }
        else if (liveCount == 0)
            print = true;
    }
    if (slot != nullptr)
    {
        if (liveCount == 0)
            slot->seenZero = true;
        if (waiters > 0)
            slot->starved = true;
        if (print)
            slot->hits++;
    }
    if (!print)
        return false;

    const uint32_t n = g_semCntRows.fetch_add(1) + 1;
    MCLA_LOG_TRACE("SEMACNT #{} {} h={:08X} obj={} cls={} cnt={} max={} "
                  "waiters={} x={:08X} tid={:08X} lr={:08X}",
                  n, op, handle, static_cast<const void *>(obj), cls, shown,
                  maxCount, waiters, extra, GetCurrentThreadId(), lr);
    return true;
}

void SemCntSelfTest()
{
    static std::atomic<bool> s_ran{false};
    bool expected = false;
    if (!s_ran.compare_exchange_strong(expected, true))
        return;

    {
        Semaphore s(3u, 32767u);
        const uint32_t before = s.LiveCount();
        const uint32_t st = s.Wait(INFINITE);
        SemCntRow("SELFTEST-WAIT", 0xFFFFFFFFu, &s, before, s.maximumCount,
                  s.BlockedWaiters(), INFINITE, 0, true);
        SemCntRow("SELFTEST-RETURNED", 0xFFFFFFFFu, &s, s.LiveCount(),
                  s.maximumCount, s.BlockedWaiters(), st, 0, true);
    }

    {
        Semaphore s(0u, 32767u);
        std::atomic<uint32_t> got{0xFFFFFFFFu};
        std::thread waiter([&] { got.store(s.Wait(INFINITE)); });
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        SemCntRow("SELFTEST-BLOCKED", 0xFFFFFFFFu, &s, s.LiveCount(),
                  s.maximumCount, s.BlockedWaiters(), INFINITE, 0, true);
        uint32_t prev = 0xFFFFFFFFu;
        s.Release(1, &prev);
        SemCntRow("SELFTEST-RELEASE", 0xFFFFFFFFu, &s, s.LiveCount(),
                  s.maximumCount, s.BlockedWaiters(), 1, 0, true);
        waiter.join();
        SemCntRow("SELFTEST-WOKEN", 0xFFFFFFFFu, &s, s.LiveCount(),
                  s.maximumCount, s.BlockedWaiters(), got.load(), 0, true);
    }
    MCLA_LOG_WARN("SEMACNT-SELFTEST done -- the census CAN print a non-zero "
                  "count and a RETURNED row, so a later cnt=0 is a "
                  "measurement");
}

}

uint32_t NtWaitForSingleObjectEx(uint32_t Handle, uint32_t WaitMode,
                                  uint32_t Alertable, be<int64_t> *Timeout) {

  {
    static std::atomic<uint32_t> s_waitCensus{0};
    const uint32_t n = s_waitCensus.fetch_add(1) + 1;
    if (n <= 60 || (n % 5000) == 0) {
      const uint32_t timeout = GuestTimeoutToMilliseconds(Timeout);
      const char* tclass = (timeout == 0) ? "poll" : (timeout == INFINITE) ? "inf" : "finite";
      MCLA_LOG_INFO("PARK-CENSUS[NTWFSO] #{:04} tid={:08X} h={:08X} class={} lr={:08X}",
                    n, GetCurrentThreadId(), Handle, tclass,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  {
    static std::atomic<uint32_t> s_wcNtw{0};
    const uint32_t n = s_wcNtw.fetch_add(1) + 1;
    const uint32_t lr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0;
    const bool hot = lr >= 0x82410000u && lr < 0x82430000u;
    if (hot || n <= 120 || (n % 300) == 0) {
      MCLA_LOG_INFO("WAIT[NTWFSO] #{:05}{} tid={:08X} handle={:08X} "
                    "alertable={} to={}ms lr={:08X}",
                    n, hot ? "!" : " ", GetCurrentThreadId(), Handle, Alertable,
                    GuestTimeoutToMilliseconds(Timeout), lr);
    }
  }

  {
    static std::atomic<uint32_t> s_parkLogs2{0};

    static std::atomic<uint64_t> s_parkPasses2{0};
    const uint64_t t = s_parkPasses2.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t mainId = g_mainGuestThreadId.load();

    if (mainId != 0 && GetCurrentThreadId() == mainId) {
      g_mainParkHandle.store(Handle, std::memory_order_relaxed);
      g_mainParkLr.store(g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u,
                         std::memory_order_relaxed);
      g_mainParkNs.store(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count()),
                         std::memory_order_relaxed);
    }
    if (mainId != 0 && GetCurrentThreadId() == mainId &&
        s_parkLogs2.fetch_add(1) < 200) {
      MCLA_LOG_INFO("[main-park] NtWaitForSingleObjectEx handle={:08X} "
                    "alertable={} lr={:08X} passes={}",
                    Handle, Alertable,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0), t);
    }

    if (mainId != 0 && GetCurrentThreadId() == mainId) {
      static std::atomic<uint32_t> s_lastParkHandle{0};
      static std::atomic<uint64_t> s_lastParkNs{0};
      const uint64_t nowNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count());
      constexpr uint64_t kMainWaitRepeatMs = 30000;
      const uint32_t prev = s_lastParkHandle.load(std::memory_order_relaxed);
      const uint64_t prevNs = s_lastParkNs.load(std::memory_order_relaxed);
      const bool changed = (prev != Handle);
      const bool stale = (nowNs - prevNs) > (kMainWaitRepeatMs * 1000000ull);
      if (changed || stale) {
        s_lastParkHandle.store(Handle, std::memory_order_relaxed);
        s_lastParkNs.store(nowNs, std::memory_order_relaxed);
        const uint32_t timeout = GuestTimeoutToMilliseconds(Timeout);
        const char* tclass = (timeout == 0) ? "poll"
                            : (timeout == INFINITE) ? "inf" : "finite";
        static std::atomic<uint64_t> s_mainWaitRows{0};
        const uint64_t mw = s_mainWaitRows.fetch_add(1, std::memory_order_relaxed) + 1;
        MCLA_LOG_WARN(
            "MAINWAIT-PARK #{} tid={:08X} h={:08X} class={} to={}ms alertable={} "
            "lr={:08X} changed={} passes={}",
            mw, GetCurrentThreadId(), Handle, tclass, timeout, Alertable,
            static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
            changed ? 1 : 0, t);
      }
    }
  }
  uint32_t timeout = GuestTimeoutToMilliseconds(Timeout);

  if (IsKernelObject(Handle)) {

    KernelObject *obj = LookupIdentityKernelObject(Handle);
    if (!obj)
      obj = GetKernelObject(Handle);
    if (!obj) { g_ppcContext->r3.u32 = STATUS_INVALID_HANDLE; return STATUS_INVALID_HANDLE; }

    {
      static std::atomic<uint32_t> s_waitRes{0};
      const uint32_t wn = s_waitRes.fetch_add(1) + 1;
      if (wn <= 60 || (wn % 500) == 0) {
        MCLA_LOG_WARN("WAITRES #{} handle={:08X} obj={} to={}ms tid={:08X} "
                      "lr={:08X}",
                      wn, Handle, static_cast<const void *>(obj), timeout,
                      GetCurrentThreadId(),
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      }
    }

    if (Alertable) {
      static std::atomic<uint32_t> s_alertable{0};
      const uint32_t an = s_alertable.fetch_add(1) + 1;
      if (an <= 40 || (an % 500) == 0)
        MCLA_LOG_WARN("WAIT-ALERTABLE #{} alertable={} is honoured only when "
                      "an APC is actually PENDING (the console delivers a "
                      "pending APC and returns STATUS_USER_APC; "
                      "xobject.cc:207-215). The host's APC queue is EMPTY "
                      "today -- the guest imports no APC-queueing export "
                      "(NtQueueApcThread / KeInsertQueueApc / KeInitializeApc "
                      "are all absent from the guest's 246-entry import "
                      "table) -- so this wait parks exactly as before. "
                      "handle={:08X} tid={:08X} lr={:08X}",
                      an, Alertable, Handle, GetCurrentThreadId(),
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      if (HasPendingApc()) {
        const uint32_t delivered = DeliverPendingApcs();
        MCLA_LOG_WARN("APC-WAKE #{} delivered={} handle={:08X} -> "
                      "STATUS_USER_APC",
                      static_cast<uint32_t>(GetCurrentThreadId()), delivered,
                      Handle);
        return STATUS_USER_APC;
      }
    }

    const bool waitImplemented =
        typeid(*obj) == typeid(Event) || typeid(*obj) == typeid(Semaphore) ||
        typeid(*obj) == typeid(FileObject) ||
        typeid(*obj) == typeid(SectionObject) ||
        typeid(*obj) == typeid(Mutant) ||
        typeid(*obj) == typeid(GuestThreadHandle) ||
        typeid(*obj) == typeid(TimerObject);
    if (!waitImplemented) {
      static std::atomic<uint32_t> s_noWait{0};
      const uint32_t nn = s_noWait.fetch_add(1) + 1;
      MCLA_LOG_WARN("WAIT-UNIMPLEMENTED #{} handle={:08X} type={} does not "
                    "override KernelObject::Wait -> refused with "
                    "STATUS_INVALID_HANDLE (was a silent STATUS_TIMEOUT) "
                    "tid={:08X} lr={:08X}",
                    nn, Handle, typeid(*obj).name(), GetCurrentThreadId(),
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      return STATUS_INVALID_HANDLE;
    }

    bool semCntWaitPrinted = false;
    {
        uint32_t c = 0, mx = 0, w = 0;
        SemCntSnapshot(obj, &c, &mx, &w);
        if (c == 0)
            g_semCntBlocked.fetch_add(1, std::memory_order_relaxed);
        const uint64_t waits =
            g_semCntWaits.fetch_add(1, std::memory_order_relaxed) + 1;
        semCntWaitPrinted =
            SemCntRow("WAIT", Handle, obj, c, mx, w, timeout,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                      false);

        if ((waits % 5000) == 0) {
            MCLA_LOG_WARN("SEMACNT-SUM waits={} releases={} blocked={} rows={}",
                          waits, g_semCntReleases.load(std::memory_order_relaxed),
                          g_semCntBlocked.load(std::memory_order_relaxed),
                          g_semCntRows.load(std::memory_order_relaxed));
        }
    }

    uint32_t waitTimeout = timeout;
    if (timeout == INFINITE) {

      const uint32_t c3MainId = g_mainGuestThreadId.load();
      if (c3MainId != 0 && GetCurrentThreadId() == c3MainId) {
        static int s_boundMs = -2;
        if (s_boundMs == -2) {
          const char* env = std::getenv("MCLA_MAINWAIT_BOUND_MS");
          s_boundMs = env ? std::atoi(env) : -1;
          if (s_boundMs >= 0)
            MCLA_LOG_WARN("MAINWAIT-BOUND ON -- main-thread INFINITE waits bounded to "
                          "{} ms (MCLA_MAINWAIT_BOUND_MS); returns STATUS_TIMEOUT on "
                          "expiry (alertable=0 measured, so the guest retry loop "
                          "surfaces 257 to its caller)",
                          s_boundMs);
        }
        if (s_boundMs >= 0) {
          waitTimeout = static_cast<uint32_t>(s_boundMs);
          static std::atomic<uint64_t> s_boundRows{0};
          const uint64_t bn = s_boundRows.fetch_add(1, std::memory_order_relaxed) + 1;
          if (bn <= 16 || (bn % 200u) == 0u)
            MCLA_LOG_WARN("MAINWAIT-BOUND #{} h={:08X} INFINITE->{}ms tid={:08X} lr={:08X}",
                          bn, Handle, waitTimeout, GetCurrentThreadId(),
                          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
        }
      }
    }
    const uint32_t st = obj->Wait(waitTimeout);
    {

        uint32_t c1 = 0, mx1 = 0, w1 = 0;
        SemCntSnapshot(obj, &c1, &mx1, &w1);
        SemCntRow("RETURNED", Handle, obj, c1, mx1, w1, st,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                  semCntWaitPrinted || g_semWaitBlocked);
    }
    {
      static std::atomic<uint32_t> s_wcNtwR{0};
      const uint32_t n = s_wcNtwR.fetch_add(1) + 1;
      const uint32_t lr2 =
          g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0;
      if ((lr2 >= 0x82410000u && lr2 < 0x82430000u) || n <= 120 ||
          (n % 300) == 0)
        MCLA_LOG_INFO("WAKE[NTWFSO] #{:05} tid={:08X} status={:08X} lr={:08X}",
                      n, GetCurrentThreadId(), st, lr2);
    }
    return st;
  } else {

    static std::atomic<uint32_t> s_badHandle{0};
    const uint32_t bn = s_badHandle.fetch_add(1) + 1;
    if (bn <= 40 || (bn % 500) == 0)
      MCLA_LOG_WARN("WAIT-BADHANDLE #{} handle={:08X} to={}ms is not a "
                    "resolvable kernel object -> STATUS_INVALID_HANDLE (was a "
                    "silent STATUS_TIMEOUT) tid={:08X} lr={:08X}",
                    bn, Handle, timeout, GetCurrentThreadId(),
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    g_ppcContext->r3.u32 = STATUS_INVALID_HANDLE;
    return STATUS_INVALID_HANDLE;
  }

}

namespace {

constexpr uint32_t kStatusAccessDenied = 0xC0000022u;
std::atomic<uint64_t> g_nfsWriteSeen{0};
std::atomic<uint64_t> g_nfsWriteRefused{0};
std::atomic<uint64_t> g_nfsWriteEmpty{0};
}

uint32_t NtWriteFile(uint32_t handle, uint32_t event, uint32_t apcRoutine,
                     uint32_t apcContext, XIO_STATUS_BLOCK *ioStatus,
                     void *buffer, uint32_t length, be<uint64_t> *byteOffset,
                     uint32_t *key) {
  (void)apcRoutine;
  (void)apcContext;
  (void)key;
  (void)byteOffset;

  const uint64_t seen =
      g_nfsWriteSeen.fetch_add(1, std::memory_order_relaxed) + 1;

  if (buffer == nullptr || length == 0) {
    bool resolvable = false;
    if (handle != GUEST_INVALID_HANDLE_VALUE && IsKernelObject(handle)) {
      KernelObject *o = GetKernelObject(handle);
      resolvable = (o != nullptr && o->IsValid());
    }
    if (resolvable) {
      g_nfsWriteEmpty.fetch_add(1, std::memory_order_relaxed);
      if (ioStatus) {
        ioStatus->Status.set(STATUS_SUCCESS);
        ioStatus->Information.set(0);
      }
      return STATUS_SUCCESS;
    }
    g_nfsWriteRefused.fetch_add(1, std::memory_order_relaxed);
    if (seen <= 8 || (seen % 200) == 0) {
      MCLA_LOG_WARN("NFS-WRITE #{} h={:08X} len=0 -> STATUS_INVALID_HANDLE "
                    "(0-length write on a handle we do not own)",
                    seen, handle);
    }
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INVALID_HANDLE);
      ioStatus->Information.set(0);
    }
    return STATUS_INVALID_HANDLE;
  }

  {
    HostFile hf;
    if (LookupHostFile(handle, &hf))
      return HostFileWrite(handle, hf, event, ioStatus, buffer, length,
                           byteOffset);
  }

  auto &guestMem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t bufferAddr = guestMem.MapVirtual(buffer);
  const bool bufferOk = (bufferAddr != 0) && (guestMem.Translate(bufferAddr) != nullptr);

  FileObject *fileObj = nullptr;
  if (handle != GUEST_INVALID_HANDLE_VALUE && IsKernelObject(handle)) {
    KernelObject *o = GetKernelObject(handle);
    if (o && o->IsValid())
      fileObj = dynamic_cast<FileObject *>(o);
  }

  g_nfsWriteRefused.fetch_add(1, std::memory_order_relaxed);
  if (seen <= 8 || (seen % 200) == 0) {
    const uint32_t glr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    MCLA_LOG_WARN(
        "NFS-WRITE #{} h={:08X} len={} buf={:08X} bufReadable={} "
        "vfsFile={} -> REFUSED STATUS_ACCESS_DENIED (0xC0000022), 0 bytes "
        "written, Information=0, completion event h={:08X} NOT signalled "
        "(was: STATUS_SUCCESS + Information=len with nothing written) "
        "seen={} refused={} empty={} glr={:08X}",
        seen, handle, length, bufferAddr, bufferOk ? 1 : 0, fileObj ? 1 : 0,
        event, seen, g_nfsWriteRefused.load(std::memory_order_relaxed),
        g_nfsWriteEmpty.load(std::memory_order_relaxed), glr);
  }

  if (ioStatus) {
    ioStatus->Status.set(kStatusAccessDenied);
    ioStatus->Information.set(0);
  }
  return kStatusAccessDenied;
}

uint32_t ExGetXConfigSetting(uint16_t Category, uint16_t Setting, void *Buffer,
                             uint16_t SizeOfBuffer,
                             be<uint32_t> *RequiredSize) {
  EnsureXboxkrnlRuntimeInit();
  uint32_t data[4]{};

  switch (Category) {

  case 0x0002: {
    switch (Setting) {

    case 0x0002:
      data[0] = ByteSwap(0x00001000);
      break;

    default:
      return 1;
    }
    break;
  }

  case 0x0003: {
    switch (Setting) {
    case 0x0001:
    case 0x0002:
    case 0x0003:
    case 0x0004:
    case 0x0005:
    case 0x0006:
    case 0x0007:
      data[0] = 0;
      break;

    case 0x0009:
      data[0] = ByteSwap((uint32_t)Config::Language);
      break;

    case 0x000A:
      data[0] = ByteSwap(0x00040000);
      break;

    case 0x000C:
      data[0] = ByteSwap(1);
      break;

    case 0x000E:
      data[0] = ByteSwap(103);
      break;

    default:
      return 1;
    }
  }
  }

  *RequiredSize = 4;
  memcpy(Buffer, data, std::min((size_t)SizeOfBuffer, sizeof(data)));

  return 0;
}

namespace {

constexpr uint32_t kXMemCommit = 0x00001000;
constexpr uint32_t kXMemReserve = 0x00002000;
constexpr uint32_t kXMemDecommit = 0x00004000;
constexpr uint32_t kXMemRelease = 0x00008000;
constexpr uint32_t kXMemFree = 0x00010000;
constexpr uint32_t kXMemPrivate = 0x00020000;
constexpr uint32_t kXMemReset = 0x00080000;
constexpr uint32_t kXMemTopDown = 0x00100000;
constexpr uint32_t kXMemNozero = 0x00800000;
constexpr uint32_t kXPageNoAccess = 0x00000001;
constexpr uint32_t kXPageReadWrite = 0x00000004;

using VirtualRegionInfo = mcla::kernel::GuestMemoryHeap::VirtualRegionInfo;

constexpr uint32_t kVirtPageSize =
    mcla::kernel::GuestMemoryHeap::kGuestVirtualPageSize;
inline uint32_t RoundUp64K(uint32_t v) {
  return (v + kVirtPageSize - 1) & ~(kVirtPageSize - 1);
}

void LogVirtualAlloc(const char *api, uint32_t baseIn, uint32_t baseOut,
                     uint32_t size, uint32_t type, uint32_t status) {
  static std::atomic<uint32_t> s_allocCalls{0};
  const uint32_t n = s_allocCalls.fetch_add(1) + 1;
  if (n <= 500 || n % 500 == 0) {
    MCLA_LOG_INFO(
        "{} #{} base={:08X}->{} size={:08X} type={:08X} st={:08X} lr={:08X}",
        api, n, baseIn, baseOut, size, type, status,
        static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
}

KernelObject *ResolveKernelObjectSafe(uint32_t handle) {
  using HeapT = mcla::kernel::GuestMemoryHeap;

  if (handle == 0 || handle < 0x1000u)
    return nullptr;

  if (static_cast<uint64_t>(handle) + sizeof(XDISPATCHER_HEADER) >=
      HeapT::kSize)
    return nullptr;

  if (!IsKernelObject(handle))
    return nullptr;

  void *raw = HeapT::Instance().Translate(handle);
  auto *o = GetKernelObject(handle);
  if (!raw || !o || IsInvalidKernelObject(o))
    return nullptr;

  const bool isHostWrapper = (LookupIdentityKernelObject(handle) == o);
  if (isHostWrapper) {
    if (!o->IsValid())
      return nullptr;
  } else {
    uint32_t sig = 0;
    if (!HeapT::Instance().ReadU32BE(
            handle + offsetof(XDISPATCHER_HEADER, WaitListHead.Flink), &sig) ||
        sig != OBJECT_SIGNATURE)
      return nullptr;
  }
  return o;
}
}

uint32_t NtQueryVirtualMemory(uint32_t baseAddress,
                              be<uint32_t> *memoryBasicInformation) {

  if (!memoryBasicInformation)
    return STATUS_INVALID_PARAMETER;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  VirtualRegionInfo info;
  if (!mem.QueryVirtualRegion(baseAddress, &info))
    return STATUS_INVALID_PARAMETER;

  const uint32_t xState =
      info.committed ? kXMemCommit : (info.reserved ? kXMemReserve : kXMemFree);
  const uint32_t xProtect =
      (baseAddress != 0 && !info.reserved) ? 0 : kXPageReadWrite;

  memoryBasicInformation[0].set(info.base);
  memoryBasicInformation[1].set(info.allocationBase);
  memoryBasicInformation[2].set(xProtect);
  memoryBasicInformation[3].set(info.size);
  memoryBasicInformation[4].set(xState);
  memoryBasicInformation[5].set(xProtect);
  memoryBasicInformation[6].set(kXMemPrivate);

  static std::atomic<uint32_t> s_queryCalls{0};
  const uint32_t n = s_queryCalls.fetch_add(1) + 1;
  if (n <= 64 || n % 500 == 0) {
    MCLA_LOG_INFO("NtQueryVM #{} base={:08X} region={:08X} size={:08X} "
                  "state={:08X} lr={:08X}",
                  n, baseAddress, info.base, info.size, xState,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  return STATUS_SUCCESS;
}

uint32_t MmQueryStatistics(uint32_t statsPtr) {
  auto &gmem = mcla::kernel::g_memory;
  if (!statsPtr || !gmem.base ||
      static_cast<uint64_t>(statsPtr) + 4u > gmem.size) {
    return STATUS_INVALID_PARAMETER;
  }

  auto *out = static_cast<be<uint32_t> *>(gmem.Translate(statsPtr));
  constexpr uint32_t kMmStatsSize = 0x68u;
  if (out[0].get() != kMmStatsSize) {
    return 0xC0000023u;
  }
  if (static_cast<uint64_t>(statsPtr) + kMmStatsSize > gmem.size) {
    return STATUS_INVALID_PARAMETER;
  }

  std::memset(out + 1, 0, kMmStatsSize - sizeof(uint32_t));
  out[0].set(kMmStatsSize);

  constexpr uint32_t kTotalPhysPages = 0x00020000u;
  constexpr uint32_t kKernelPages = 0x00000300u;
  constexpr uint32_t kFloorFreePages = 0x00002000u;
  const uint32_t maxTitlePages =
      kTotalPhysPages - kKernelPages - kFloorFreePages;

  uint64_t physAllocated = 0;
  uint64_t heapAllocated = 0;
  if (g_userHeap.physicalHeap || g_userHeap.heap) {
    mcla::boot::HeapGuardDisarm();
    if (g_userHeap.physicalHeap) {
      physAllocated = o1heapGetDiagnostics(g_userHeap.physicalHeap).allocated;
    }
    if (g_userHeap.heap) {
      heapAllocated = o1heapGetDiagnostics(g_userHeap.heap).allocated;
    }
    mcla::boot::HeapGuardArm();
  }

  const uint32_t rawPhysPages = static_cast<uint32_t>(physAllocated / 4096u);
  const uint32_t rawHeapPages = static_cast<uint32_t>(heapAllocated / 4096u);
  const uint32_t physPages = std::min(rawPhysPages, maxTitlePages);
  const uint32_t heapPages = std::min(rawHeapPages, maxTitlePages - physPages);
  const uint32_t availPages =
      kTotalPhysPages - kKernelPages - physPages - heapPages;

  out[1].set(kTotalPhysPages);
  out[2].set(kKernelPages);
  out[3].set(availPages);
  out[4].set(0x2FFF0000u);
  out[5].set(
      static_cast<uint32_t>(std::min<uint64_t>(heapAllocated, 0x2FFF0000u)));
  out[6].set(physPages);
  out[10].set(heapPages);
  out[25].set(0x0001FFFFu);
  return STATUS_SUCCESS;
}

uint32_t NtCreateEvent(be<uint32_t> *handle, void *objAttributes,
                       uint32_t eventType, uint32_t initialState) {
  if (!handle) return STATUS_INVALID_PARAMETER;

  *handle = CreateRegisteredKernelObject<Event>(
      eventType == 0 ? uint8_t(0) : uint8_t(1), !eventType, !!initialState);
  if (*handle == GUEST_INVALID_HANDLE_VALUE)
  {
    static std::atomic<uint32_t> s_evtOom{0};
    const uint32_t n = s_evtOom.fetch_add(1) + 1;
    if (n <= 16 || (n % 4096) == 0)
      MCLA_LOG_ERROR("EVENT-OOM #{} type={} init={} lr={:08X} tid={} "
                     "(physical pool exhausted -> STATUS_NO_MEMORY, no AV)",
                     n, eventType, initialState,
                     static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                     GetCurrentThreadId());
    return STATUS_NO_MEMORY;
  }

  {
    static std::atomic<uint32_t> s_evtCreates{0};
    const uint32_t n = s_evtCreates.fetch_add(1) + 1;
    if (n <= 500) {
      MCLA_LOG_INFO("EVENT-CREATE #{} h={:08X} type={} init={} lr={:08X}", n,
                    static_cast<uint32_t>(*handle), eventType, initialState,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));

      if (static_cast<uint32_t>(*handle) == 0xC9ADB800) {
        MCLA_LOG_WARN(
            "EVENT-CREATE TARGET C9ADB800 h={:08X} type={} init={} lr={:08X}",
            static_cast<uint32_t>(*handle), eventType, initialState,
            static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      }
    }
  }

  return 0;
}

uint32_t XexCheckExecutablePrivilege(uint32_t privilege) {
  EnsureXboxkrnlRuntimeInit();
  static std::atomic<uint64_t> s_seen{0};
  const uint64_t n = s_seen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("XEX-PRIV #{} privilege={} -> 1 (UNCONDITIONAL: the XEX's "
                  "XEX_HEADER_SYSTEM_FLAGS is not parsed anywhere in this tree, "
                  "so the real answer is (flags & (1<<privilege)) != 0 per "
                  "xboxkrnl_modules.cc:22-39 -- this is 1 for every privilege, "
                  "including ones the XEX does not grant) glr={:08X}",
                  n, privilege,
                  g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u);
  }
  return 1;
}

uint32_t DbgPrint(uint32_t formatVa) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  static std::atomic<uint64_t> s_dbgSeen{0};
  const uint64_t seen = s_dbgSeen.fetch_add(1, std::memory_order_relaxed) + 1;
  const bool census = (seen <= 8) || ((seen % 200) == 0);

  if (formatVa == 0) {
    if (census) {
      MCLA_LOG_WARN("DBGPRINT #{} format=NULL -> STATUS_INVALID_PARAMETER "
                    "(0xC000000D, xenia xbox.h:51; DbgPrint_entry :829-832) "
                    "lr={:08X}",
                    seen,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u));
    }
    return 0xC000000Du;
  }

  if (!mem.IsValid(formatVa, 1)) {
    if (census) {
      MCLA_LOG_WARN("DBGPRINT #{} format={:08X} is not a readable guest VA -> "
                    "STATUS_INVALID_PARAMETER (0xC000000D) lr={:08X}",
                    seen, formatVa,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u));
    }
    return 0xC000000Du;
  }

  kobjport::GuestFormatData data(formatVa);
  kobjport::GuestStackArgs args(1, mcla::kernel::g_memory.base);
  const int32_t count = kobjport::FormatCore(data, args, false);

  if (count <= 0) {

    if (census && data.formatUnreadable()) {
      MCLA_LOG_WARN("DBGPRINT #{} count={} the format string was unreadable "
                    "(guest VA {:08X}) lr={:08X}",
                    seen, count, formatVa,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u));
    }
    return STATUS_SUCCESS;
  }

  std::string text = data.str();
  const size_t last = text.find_last_not_of(" \t\r\n\f\v");
  if (last == std::string::npos) {
    text.clear();
  } else {
    text.erase(last + 1);
  }

  if (census) {
    MCLA_LOG_INFO("DBGPRINT #{} count={} \"{}\"", seen, count, text);
  } else if (s_dbgSeen.load(std::memory_order_relaxed) == 9) {

    MCLA_LOG_INFO("DBGPRINT reached guest DbgPrint; further lines are sampled "
                  "every 200th (marker DBGPRINT, counter in this function)");
  }
  return STATUS_SUCCESS;
}

uint32_t __C_specific_handler_x() {

  return 1u;
}

static uint32_t NtStatusToDosErrorImpl(uint32_t sourceStatus) {
  uint32_t status = sourceStatus;
  if (!status || (status & 0x20000000)) {
    return status;
  }

  if ((status >> 16) == 0x8007) {
    return status & 0xFFFF;
  }

  if ((status & 0xF0000000) == 0xD0000000) {

    status &= ~0x30000000;
  }

  for (const mcla::kernel::NtStatusDosErrorRow &row :
       mcla::kernel::kNtStatusDosErrorRows) {
    if (!row.base_code) {
      break;
    }
    if (status < row.base_code) {
      break;
    }
    const uint32_t index = status - row.base_code;
    if (index < row.count) {
      const uint32_t result = row.entries[index];
      if (!result) {
        break;
      }
      return result;
    }
  }

  if ((status >> 16) == 0xC001) {
    return status & 0xFFFF;
  }

  return 317;
}

uint32_t RtlNtStatusToDosError(uint32_t sourceStatus) {
  const uint32_t result = NtStatusToDosErrorImpl(sourceStatus);

  static std::atomic<uint32_t> s_census{0};
  const uint32_t n = s_census.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 20 || (n % 100) == 0) {
    MCLA_LOG_INFO("NT2DOS #{} lr={:08X} status=0x{:08X} -> dos=0x{:X}", n,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u),
                  sourceStatus, result);
  }
  return result;
}

static constexpr uint32_t kXexExecutableModuleHandle = 0x82000000u;
static constexpr uint32_t kXexSystemModuleHandleBase = 0xA1000000u;

static std::atomic<uint32_t> s_executableLdrVa{0};
static std::atomic<uint32_t> s_executableXexHeaderVa{0};
static uint32_t GetExecutableXexHeaderVa() {
  return s_executableXexHeaderVa.load(std::memory_order_acquire);
}

static bool XexEndsWithDefaultXex(const char *s) {
  if (!s || !*s)
    return false;
  const char *base = s;
  for (const char *p = s; *p; ++p) {
    if (*p == '\\' || *p == '/')
      base = p + 1;
  }
  constexpr char kTarget[] = "default.xex";
  for (size_t i = 0; i < sizeof(kTarget); ++i) {
    char c = base[i];
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c + 32);
    if (c != kTarget[i])
      return false;
  }
  return true;
}

static uint32_t XexReadBE32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

static const std::vector<uint8_t> &GetDefaultXexHeaderBytes() {
  static std::vector<uint8_t> s_header;
  static std::once_flag s_once;
  std::call_once(s_once, []() {
    auto tryReadStream = [](auto &readFn) -> bool {
      uint8_t probe[0x18] = {};
      if (!readFn(0, probe, sizeof(probe)))
        return false;
      if (XexReadBE32(probe) != 0x58455832u)
        return false;
      const uint32_t rawHdrSize = XexReadBE32(probe + 8);
      const uint32_t hdrSize =
          std::clamp<uint32_t>(rawHdrSize, 0x18u, 0x10000u);
      std::vector<uint8_t> buf(hdrSize, 0);
      if (!readFn(0, buf.data(), hdrSize))
        return false;
      s_header = std::move(buf);
      return true;
    };

    {
      auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
      mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh{};
      if (vfs.OpenFile("default.xex", fh)) {
        auto vfsReader = [&](uint64_t off, uint8_t *dst, size_t len) -> bool {
          fh.position = off;
          size_t got = 0;
          return vfs.ReadFile(fh, dst, len, got) && got == len;
        };
        const bool ok = tryReadStream(vfsReader);
        vfs.CloseFile(fh);
        if (ok)
          return;
      }
    }

    std::vector<std::filesystem::path> candidates;
#ifdef _WIN32
    char exePath[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
      const std::filesystem::path exeDir =
          std::filesystem::path(exePath).parent_path();
      candidates.push_back(exeDir / "game_data" / "default.xex");
      candidates.push_back(exeDir.parent_path() / "game_data" / "default.xex");
    }
#endif
    candidates.push_back("build/game_data/default.xex");
    candidates.push_back("game_data/default.xex");

    for (const auto &cand : candidates) {
      std::ifstream ifs(cand, std::ios::binary);
      if (!ifs.is_open())
        continue;
      auto fileReader = [&](uint64_t off, uint8_t *dst, size_t len) -> bool {
        ifs.clear();
        ifs.seekg(static_cast<std::streamoff>(off), std::ios::beg);
        ifs.read(reinterpret_cast<char *>(dst), static_cast<std::streamsize>(len));
        return static_cast<size_t>(ifs.gcount()) == len;
      };
      if (tryReadStream(fileReader))
        return;
    }

    s_header.assign(0x18u, 0u);
    s_header[0] = 'X';
    s_header[1] = 'E';
    s_header[2] = 'X';
    s_header[3] = '2';
    s_header[7] = 0x01;
    s_header[11] = 0x18;
  });
  return s_header;
}

static bool XexModuleNameEquals(const char *a, const char *b) {
  if (!a || !b) {
    return false;
  }
  while (*a && *b) {
    const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a + 32) : *a;
    const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b + 32) : *b;
    if (ca != cb) {
      return false;
    }
    ++a;
    ++b;
  }
  return *a == *b;
}

static const mcla::kernel::XexConsoleModule *
XexFindConsoleModuleByName(const char *name) {
  for (const auto &module : mcla::kernel::kXexConsoleModules) {
    if (XexModuleNameEquals(module.name, name)) {
      return &module;
    }
  }
  return nullptr;
}

static const mcla::kernel::XexConsoleModule *
XexFindConsoleModuleByHandle(uint32_t handle) {
  if (handle < kXexSystemModuleHandleBase) {
    return nullptr;
  }
  const uint32_t index = handle - kXexSystemModuleHandleBase;
  const uint32_t count = sizeof(mcla::kernel::kXexConsoleModules) /
                         sizeof(mcla::kernel::kXexConsoleModules[0]);
  if (index >= count) {
    return nullptr;
  }
  return &mcla::kernel::kXexConsoleModules[index];
}

static const mcla::kernel::XexConsoleExport *
XexFindConsoleExport(const mcla::kernel::XexConsoleModule &module,
                     uint16_t ordinal) {
  for (uint32_t i = 0; i < module.export_count; i++) {
    if (module.exports[i].ordinal == ordinal) {
      return &module.exports[i];
    }
  }
  return nullptr;
}

static const mcla::kernel::XexConsoleExport *
XexFindConsoleExportByName(const mcla::kernel::XexConsoleModule &module,
                            const char *name) {
  for (uint32_t i = 0; i < module.export_count; i++) {
    if (XexModuleNameEquals(module.exports[i].name, name)) {
      return &module.exports[i];
    }
  }
  return nullptr;
}

static bool GuestReadU32LE(uint32_t guestAddr, uint32_t *out) {
  if (!out) {
    return false;
  }
  uint8_t bytes[4] = {};
  if (!mcla::kernel::GuestMemoryHeap::Instance().ReadBytes(guestAddr, bytes, 4)) {
    return false;
  }
  *out = static_cast<uint32_t>(bytes[0]) |
         (static_cast<uint32_t>(bytes[1]) << 8) |
         (static_cast<uint32_t>(bytes[2]) << 16) |
         (static_cast<uint32_t>(bytes[3]) << 24);
  return true;
}

static bool GuestReadU16LE(uint32_t guestAddr, uint16_t *out) {
  if (!out) {
    return false;
  }
  uint8_t bytes[2] = {};
  if (!mcla::kernel::GuestMemoryHeap::Instance().ReadBytes(guestAddr, bytes, 2)) {
    return false;
  }
  *out = static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
  return true;
}

static bool GuestReadCString(uint32_t guestAddr, char *out, size_t capacity) {
  if (!out || capacity == 0) {
    return false;
  }
  for (size_t i = 0; i + 1 < capacity; i++) {
    uint8_t byte = 0;
    if (!mcla::kernel::GuestMemoryHeap::Instance().ReadU8(guestAddr + i, &byte)) {
      return false;
    }
    out[i] = static_cast<char>(byte);
    if (byte == 0) {
      return true;
    }
  }
  return false;
}

static uint32_t ResolveGuestModuleExport(uint32_t moduleBase, uint32_t ordinal) {
  if (!moduleBase) {
    return 0;
  }

  uint32_t lfanew = 0;
  if (!GuestReadU32LE(moduleBase + 0x3C, &lfanew) || lfanew > 0x10000000u) {
    return 0;
  }
  const uint32_t ntHeader = moduleBase + lfanew;
  uint32_t signature = 0;
  if (!GuestReadU32LE(ntHeader, &signature) || signature != 0x00004550u) {
    return 0;
  }
  const uint32_t optHeader = ntHeader + 24;
  uint16_t optMagic = 0;
  if (!GuestReadU16LE(optHeader, &optMagic) ||
      (optMagic != 0x010Bu && optMagic != 0x020Bu)) {
    return 0;
  }
  uint32_t numberOfRvaAndSizes = 0;
  if (!GuestReadU32LE(optHeader + 0x5C, &numberOfRvaAndSizes) ||
      numberOfRvaAndSizes < 1) {
    return 0;
  }
  const uint32_t dataDirectories = optHeader + 0x60;
  uint32_t exportRva = 0;
  uint32_t exportSize = 0;
  if (!GuestReadU32LE(dataDirectories + 0, &exportRva) ||
      !GuestReadU32LE(dataDirectories + 4, &exportSize) || exportRva == 0) {
    return 0;
  }

  const uint32_t exportDir = moduleBase + exportRva;
  uint32_t ordinalBase = 0;
  uint32_t numberOfFunctions = 0;
  uint32_t numberOfNames = 0;
  uint32_t addressOfFunctions = 0;
  uint32_t addressOfNames = 0;
  uint32_t addressOfNameOrdinals = 0;
  if (!GuestReadU32LE(exportDir + 0x10, &ordinalBase) ||
      !GuestReadU32LE(exportDir + 0x14, &numberOfFunctions) ||
      !GuestReadU32LE(exportDir + 0x18, &numberOfNames) ||
      !GuestReadU32LE(exportDir + 0x1C, &addressOfFunctions) ||
      !GuestReadU32LE(exportDir + 0x20, &addressOfNames) ||
      !GuestReadU32LE(exportDir + 0x24, &addressOfNameOrdinals)) {
    return 0;
  }

  auto functionAt = [&](uint32_t index) -> uint32_t {
    if (index >= numberOfFunctions) {
      return 0;
    }
    uint32_t functionRva = 0;
    if (!GuestReadU32LE(moduleBase + addressOfFunctions + index * 4, &functionRva)) {
      return 0;
    }
    if (functionRva == 0) {
      return 0;
    }
    return moduleBase + functionRva;
  };

  if ((ordinal & 0xFFFF0000u) != 0) {

    char wanted[256] = {};
    if (!GuestReadCString(ordinal, wanted, sizeof(wanted))) {
      return 0;
    }
    for (uint32_t i = 0; i < numberOfNames; i++) {
      uint32_t nameRva = 0;
      if (!GuestReadU32LE(moduleBase + addressOfNames + i * 4, &nameRva) || nameRva == 0) {
        return 0;
      }
      char name[256] = {};
      if (!GuestReadCString(moduleBase + nameRva, name, sizeof(name))) {
        return 0;
      }
      if (std::strcmp(name, wanted) != 0) {
        continue;
      }
      uint16_t index = 0;
      if (!GuestReadU16LE(moduleBase + addressOfNameOrdinals + i * 2, &index)) {
        return 0;
      }
      return functionAt(index);
    }
    return 0;
  }

  if (ordinal < ordinalBase) {
    return 0;
  }
  return functionAt(ordinal - ordinalBase);
}

static void HostXamInputGetUserVibrationLevel(PPCContext &__restrict ctx,
                                              uint8_t *base) {
  HostToGuestFunction<XamInputGetUserVibrationLevel>(ctx, base);
}

static void HostXamUserGetDeviceContext(PPCContext &__restrict ctx,
                                        uint8_t *base) {
  HostToGuestFunction<XamUserGetDeviceContext>(ctx, base);
}

static void HostXInputdFFNotImplemented(const char *name, uint16_t ordinal,
                                        PPCContext &ctx) {
  static std::atomic<uint32_t> s_calls{0};
  const uint32_t n = s_calls.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 3 || (n % 500) == 0) {
    MCLA_LOG_WARN("XINPUTDFF-STUB #{} {} (xboxkrnl.exe#{}) r3={:08X} "
                  "r4={:08X} r5={:08X} r6={:08X} r7={:08X} -> 0xC0000002 "
                  "STATUS_NOT_IMPLEMENTED (nothing written)",
                  n, name, ordinal, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                  ctx.r6.u32, ctx.r7.u32);
  }
  ctx.r3.u64 = 0xC0000002u;
}

#define MCLA_XINPUTDFF_STUB(symbol, ordinal, name)                            \
  static void symbol(PPCContext &__restrict ctx, uint8_t *) {                 \
    HostXInputdFFNotImplemented(name, ordinal, ctx);                          \
  }

MCLA_XINPUTDFF_STUB(HostXInputdFFGetDeviceInfo, 642, "XInputdFFGetDeviceInfo")
MCLA_XINPUTDFF_STUB(HostXInputdFFSetEffect, 643, "XInputdFFSetEffect")
MCLA_XINPUTDFF_STUB(HostXInputdFFUpdateEffect, 644, "XInputdFFUpdateEffect")
MCLA_XINPUTDFF_STUB(HostXInputdFFEffectOperation, 645,
                    "XInputdFFEffectOperation")
MCLA_XINPUTDFF_STUB(HostXInputdFFDeviceControl, 646, "XInputdFFDeviceControl")
MCLA_XINPUTDFF_STUB(HostXInputdFFSetDeviceGain, 647, "XInputdFFSetDeviceGain")
MCLA_XINPUTDFF_STUB(HostXInputdFFCancelIo, 648, "XInputdFFCancelIo")
MCLA_XINPUTDFF_STUB(HostXInputdFFSetRumble, 649, "XInputdFFSetRumble")

#undef MCLA_XINPUTDFF_STUB

struct XexRuntimeExport {
  const char *module;
  uint16_t ordinal;
  const char *name;
  PPCFunc *host;
  uint32_t thunkVa;
};

static XexRuntimeExport g_xexRuntimeExports[] = {
    {"xam.xex", 442, "XamInputGetUserVibrationLevel",
     &HostXamInputGetUserVibrationLevel, 0},
    {"xam.xex", 520, "XamUserGetDeviceContext", &HostXamUserGetDeviceContext,
     0},
    {"xboxkrnl.exe", 642, "XInputdFFGetDeviceInfo",
     &HostXInputdFFGetDeviceInfo, 0},
    {"xboxkrnl.exe", 643, "XInputdFFSetEffect", &HostXInputdFFSetEffect, 0},
    {"xboxkrnl.exe", 644, "XInputdFFUpdateEffect", &HostXInputdFFUpdateEffect,
     0},
    {"xboxkrnl.exe", 645, "XInputdFFEffectOperation",
     &HostXInputdFFEffectOperation, 0},
    {"xboxkrnl.exe", 646, "XInputdFFDeviceControl",
     &HostXInputdFFDeviceControl, 0},
    {"xboxkrnl.exe", 647, "XInputdFFSetDeviceGain",
     &HostXInputdFFSetDeviceGain, 0},
    {"xboxkrnl.exe", 648, "XInputdFFCancelIo", &HostXInputdFFCancelIo, 0},
    {"xboxkrnl.exe", 649, "XInputdFFSetRumble", &HostXInputdFFSetRumble, 0},
};

static std::mutex g_xexRuntimeExportLock;

static uint32_t ResolveXexRuntimeExportThunk(const char *moduleName,
                                             const char *exportName,
                                             uint16_t ordinal) {
  for (auto &entry : g_xexRuntimeExports) {
    if (!XexModuleNameEquals(moduleName, entry.module)) {
      continue;
    }
    const bool matches =
        exportName != nullptr ? XexModuleNameEquals(exportName, entry.name)
                              : (ordinal == entry.ordinal);
    if (!matches) {
      continue;
    }
    std::lock_guard<std::mutex> lock(g_xexRuntimeExportLock);
    if (entry.thunkVa == 0) {
      entry.thunkVa =
          mcla::kernel::AllocateSyntheticGuestThunk(entry.host, entry.name);
      if (entry.thunkVa == 0) {
        return 0;
      }
      MCLA_LOG_WARN("XEX-GPA-THUNK {}#{} {} -> {:08X} (host export thunk, "
                    "guest-callable inside the code range)",
                    entry.module, entry.ordinal, entry.name, entry.thunkVa);
    }
    return entry.thunkVa;
  }
  return 0;
}

uint32_t XexGetProcedureAddress(uint32_t hModule, uint32_t ordinal,
                                be<uint32_t> *outProc) {
  if (!outProc) {

    return 0xC000000D;
  }

  uint32_t resolved = 0;
  const char *moduleName = "<unknown>";
  const char *exportName = nullptr;
  const bool nameForm = (ordinal & 0xFFFF0000u) != 0;

  const uint32_t exeLdr = s_executableLdrVa.load(std::memory_order_acquire);
  if (hModule == kXexExecutableModuleHandle ||
      (exeLdr != 0 && hModule == exeLdr)) {

    moduleName = "<executable>";
    resolved = ResolveGuestModuleExport(kXexExecutableModuleHandle, ordinal);
  } else {
    const mcla::kernel::XexConsoleModule *module =
        XexFindConsoleModuleByHandle(hModule);
    if (module) {
      moduleName = module->name;
      if (nameForm) {

        char wanted[128] = {};
        if (GuestReadCString(ordinal, wanted, sizeof(wanted))) {
          const mcla::kernel::XexConsoleExport *entry =
              XexFindConsoleExportByName(*module, wanted);
          if (entry) {
            exportName = entry->name;
            resolved = entry->thunk_va;
          }

          if (resolved == 0) {
            resolved = ResolveXexRuntimeExportThunk(module->name, wanted, 0);
          }
        }
      } else {
        const mcla::kernel::XexConsoleExport *entry =
            XexFindConsoleExport(*module, static_cast<uint16_t>(ordinal & 0xFFFFu));
        if (entry) {
          exportName = entry->name;

          resolved = entry->thunk_va;
        }

        if (resolved == 0) {
          resolved = ResolveXexRuntimeExportThunk(
              module->name, nullptr,
              static_cast<uint16_t>(ordinal & 0xFFFFu));
        }
      }
    }
  }

  if (resolved == 0) {
    outProc->set(0);

    static std::atomic<uint32_t> s_census{0};
    const uint32_t n = s_census.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (n % 100) == 0) {
      MCLA_LOG_WARN("XEX-GPA #{} lr={:08X} module={:08X} name={} ordinal={} "
                    "export={} -> NOT FOUND "
                    "(0xC0000263 X_STATUS_DRIVER_ENTRYPOINT_NOT_FOUND)",
                    n, static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u),
                    hModule, moduleName, ordinal,
                    exportName ? exportName : "?");
    }

    return 0xC0000263;
  }

  outProc->set(resolved);
  {
    static std::atomic<uint32_t> s_censusFound{0};
    const uint32_t n = s_censusFound.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (n % 100) == 0) {
      MCLA_LOG_WARN("XEX-GPA-FOUND #{} lr={:08X} module={:08X} name={} "
                    "ordinal={} export={} -> FOUND 0x{:08X}",
                    n, static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u),
                    hModule, moduleName, ordinal,
                    exportName ? exportName : "?", resolved);
    }
  }
  return STATUS_SUCCESS;
}

uint32_t XexGetModuleSection(uint32_t hModule, uint32_t sectionNamePtr,
                             be<uint32_t> *sectionAddrOut,
                             be<uint32_t> *sectionSizeOut) {
  if (sectionAddrOut)
    sectionAddrOut->set(0);
  if (sectionSizeOut)
    sectionSizeOut->set(0);

  char wanted[32] = {};
  if (!sectionNamePtr ||
      !GuestReadCString(sectionNamePtr, wanted, sizeof(wanted)) ||
      wanted[0] == '\0') {
    return STATUS_INVALID_PARAMETER;
  }

  const uint32_t exeLdr = s_executableLdrVa.load(std::memory_order_acquire);
  if (hModule == 0 || hModule == kXexExecutableModuleHandle ||
      (exeLdr != 0 && hModule == exeLdr)) {
    auto &gmem = mcla::kernel::g_memory;
    const uint32_t peBase = kXexExecutableModuleHandle;
    if (!gmem.base || static_cast<uint64_t>(peBase) + 0x100u > gmem.size) {
      return 0xC0000034u;
    }
    const auto *pe = static_cast<const uint8_t *>(gmem.Translate(peBase));
    uint16_t mz = 0;
    std::memcpy(&mz, pe, sizeof(mz));
    if (mz != 0x5A4Du)
      return 0xC0000034u;

    uint32_t lfanew = 0;
    std::memcpy(&lfanew, pe + 0x3C, sizeof(lfanew));
    if (lfanew > 0x10000u ||
        static_cast<uint64_t>(peBase) + lfanew + 0x18u > gmem.size) {
      return 0xC0000034u;
    }

    uint32_t peSig = 0;
    std::memcpy(&peSig, pe + lfanew, sizeof(peSig));
    if (peSig != 0x00004550u)
      return 0xC0000034u;

    uint16_t numSections = 0;
    uint16_t optHdrSize = 0;
    std::memcpy(&numSections, pe + lfanew + 6, sizeof(numSections));
    std::memcpy(&optHdrSize, pe + lfanew + 20, sizeof(optHdrSize));

    const uint64_t secTableOff =
        static_cast<uint64_t>(lfanew) + 24u + optHdrSize;
    if (numSections > 96u ||
        static_cast<uint64_t>(peBase) + secTableOff +
                static_cast<uint64_t>(numSections) * 40u >
            gmem.size) {
      return 0xC0000034u;
    }

    const size_t wantedLen = std::strlen(wanted);
    if (wantedLen <= 8u) {
      for (uint16_t i = 0; i < numSections; ++i) {
        const uint8_t *sec = pe + secTableOff + static_cast<size_t>(i) * 40u;
        char secName[9] = {};
        std::memcpy(secName, sec, 8);
        if (std::strcmp(secName, wanted) == 0) {
          uint32_t virtSize = 0;
          uint32_t virtAddr = 0;
          std::memcpy(&virtSize, sec + 8, sizeof(virtSize));
          std::memcpy(&virtAddr, sec + 12, sizeof(virtAddr));
          if (sectionAddrOut)
            sectionAddrOut->set(peBase + virtAddr);
          if (sectionSizeOut)
            sectionSizeOut->set(virtSize);
          return STATUS_SUCCESS;
        }
      }
    }
    return 0xC0000034u;
  }

  if (XexFindConsoleModuleByHandle(hModule) != nullptr) {
    return 0xC0000034u;
  }
  return STATUS_INVALID_HANDLE;
}

uint32_t RtlUnicodeToMultiByteN(char *MultiByteString,
                                uint32_t MaxBytesInMultiByteString,
                                be<uint32_t> *BytesInMultiByteString,
                                const be<uint16_t> *UnicodeString,
                                uint32_t BytesInUnicodeString) {
  const auto reqSize = BytesInUnicodeString / sizeof(uint16_t);

  if (BytesInMultiByteString)
    BytesInMultiByteString->set(reqSize);

  if (reqSize > MaxBytesInMultiByteString)
    return STATUS_FAIL_CHECK;

  const be<uint16_t> *src = UnicodeString;
  if (!src)
    return STATUS_FAIL_CHECK;

  for (size_t i = 0; i < reqSize; i++) {
    uint16_t c = src[i].get();

    MultiByteString[i] = c < 256 ? static_cast<char>(c) : '?';
  }

  return STATUS_SUCCESS;
}

uint32_t KeDelayExecutionThread(uint32_t WaitMode, bool Alertable,
                                be<int64_t> *Timeout) {

  {
    static std::atomic<uint32_t> s_waitCensus{0};
    const uint32_t n = s_waitCensus.fetch_add(1) + 1;
    if (n <= 60 || (n % 5000) == 0) {
      const uint32_t timeout = GuestTimeoutToMilliseconds(Timeout);
      const char* tclass = (timeout == 0) ? "poll" : (timeout == INFINITE) ? "inf" : "finite";
      MCLA_LOG_INFO("PARK-CENSUS[KDELAY] #{:04} tid={:08X} class={} lr={:08X}",
                    n, GetCurrentThreadId(), tclass,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  if (Alertable && t_pendingApcCount != 0) {
    DeliverPendingApcs();
    return STATUS_USER_APC;
  }

  uint32_t timeout = GuestTimeoutToMilliseconds(Timeout);

  {
    static std::atomic<uint32_t> s_wcDelay{0};
    const uint32_t lr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0;
    const bool hot = lr >= 0x82410000u && lr < 0x82430000u;
    if ((hot && timeout >= 1) || ++s_wcDelay <= 60) {
      MCLA_LOG_INFO("WAIT[KDELAY] tid={:08X} to={}ms lr={:08X}{}",
                    GetCurrentThreadId(), timeout, lr, hot ? " !" : "");
    }
  }

  {
    static std::atomic<uint32_t> s_parkLogs{0};
    uint32_t mainId = g_mainGuestThreadId.load();
    if (mainId != 0 && GetCurrentThreadId() == mainId && timeout >= 8 &&
        s_parkLogs.fetch_add(1) < 200) {
      MCLA_LOG_INFO("[main-park] KeDelayExecutionThread timeout={}ms lr={:08X}",
                    timeout,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

#ifdef _WIN32
  Sleep(timeout);
#else
  if (timeout == 0)
    std::this_thread::yield();
  else
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
#endif

  return STATUS_SUCCESS;
}

namespace {

std::atomic<uint64_t> g_xpoolFreeSeen{0};
std::atomic<uint64_t> g_xpoolFreeOk{0};
std::atomic<uint64_t> g_xpoolFreeRej{0};
}

void ExFreePool(uint32_t baseAddress) {
  const uint64_t seen =
      g_xpoolFreeSeen.fetch_add(1, std::memory_order_relaxed) + 1;

  if (baseAddress == 0 || baseAddress < 4096u) {
    g_xpoolFreeRej.fetch_add(1, std::memory_order_relaxed);
    if (seen <= 8 || (seen % 200) == 0) {
      MCLA_LOG_WARN("XPOOL-FREE #{} base={:08X} -> refused: below the 4 KiB null "
                    "guard (guest 0 or the PAGE_NOACCESS window); no free "
                    "performed",
                    seen, baseAddress);
    }
    return;
  }

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  void *host = mem.Translate(baseAddress);
  if (host == nullptr) {
    g_xpoolFreeRej.fetch_add(1, std::memory_order_relaxed);
    if (seen <= 8 || (seen % 200) == 0) {
      MCLA_LOG_WARN(
          "XPOOL-FREE #{} base={:08X} -> refused: not inside the guest window; "
          "no free performed",
          seen, baseAddress);
    }
    return;
  }

  Heap::LiveProbe probe{};
  const bool usr = g_userHeap.IsLiveAllocation(
      g_userHeap.heapArenaBase, g_userHeap.heapArenaSize, host, &probe);
  const bool phys =
      !usr && g_userHeap.IsLiveAllocation(g_userHeap.physArenaBase,
                                          g_userHeap.physArenaSize, host, &probe);

  if (!usr && !phys) {
    g_xpoolFreeRej.fetch_add(1, std::memory_order_relaxed);
    if (seen <= 8 || (seen % 200) == 0) {
      const uint32_t glr =
          g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
      MCLA_LOG_WARN("XPOOL-FREE #{} base={:08X} -> REFUSED reason={} bytes "
                    "kept (no free performed) seen={} ok={} rej={} glr={:08X}",
                    seen, baseAddress, XtlFreeProbeReason(probe.reason), seen,
                    g_xpoolFreeOk.load(std::memory_order_relaxed),
                    g_xpoolFreeRej.load(std::memory_order_relaxed), glr);
    }
    return;
  }

  mem.Free(baseAddress, 0);

  g_xpoolFreeOk.fetch_add(1, std::memory_order_relaxed);
  if (seen <= 8 || (seen % 200) == 0) {
    const uint32_t glr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    MCLA_LOG_WARN("XPOOL-FREE #{} base={:08X} -> HONOURED frag={:#x} arena={} "
                  "seen={} ok={} rej={} glr={:08X}",
                  seen, baseAddress, probe.size, usr ? "user" : "phys", seen,
                  g_xpoolFreeOk.load(std::memory_order_relaxed),
                  g_xpoolFreeRej.load(std::memory_order_relaxed), glr);
  }

}

namespace {
constexpr uint32_t kXFileFsVolumeInformation = 1;
constexpr uint32_t kXFileFsSizeInformation = 3;
constexpr uint32_t kXFileFsDeviceInformation = 4;
constexpr uint32_t kXFileFsAttributeInformation = 5;

constexpr uint32_t VolumeInfoMinimumLength(uint32_t infoClass) {
  switch (infoClass) {
    case kXFileFsVolumeInformation:
      return 24;
    case kXFileFsSizeInformation:
      return 24;
    case kXFileFsDeviceInformation:
      return 8;
    case kXFileFsAttributeInformation:
      return 16;
    default:
      return 0;
  }
}
}

uint32_t NtQueryVolumeInformationFile(uint32_t handle,
                                      XIO_STATUS_BLOCK *ioStatus, void *fsInfo,
                                      uint32_t length, uint32_t infoClass) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t minimum = VolumeInfoMinimumLength(infoClass);
  if (minimum == 0) {
    MCLA_LOG_WARN("NtQueryVolumeInformationFile: class={} -> "
                  "STATUS_INVALID_INFO_CLASS lr={:08X}",
                  infoClass,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INVALID_INFO_CLASS);
      ioStatus->Information.set(0);
    }
    return STATUS_INVALID_INFO_CLASS;
  }

  if (length < minimum) {
    MCLA_LOG_WARN("NtQueryVolumeInformationFile: class={} len={} < {} -> "
                  "STATUS_INFO_LENGTH_MISMATCH lr={:08X}",
                  infoClass, length, minimum,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INFO_LENGTH_MISMATCH);
      ioStatus->Information.set(0);
    }
    return STATUS_INFO_LENGTH_MISMATCH;
  }

  FileObject *fileObj = dynamic_cast<FileObject *>(ResolveKernelObjectSafe(handle));
  if (!fileObj) {
    MCLA_LOG_WARN("NtQueryVolumeInformationFile: handle={:08X} is not a VFS "
                  "file -> STATUS_INVALID_HANDLE lr={:08X}",
                  handle,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INVALID_HANDLE);
      ioStatus->Information.set(0);
    }
    return STATUS_INVALID_HANDLE;
  }

  if (!fsInfo) {
    MCLA_LOG_WARN("NtQueryVolumeInformationFile: class={} with a null buffer -> "
                  "STATUS_INVALID_PARAMETER lr={:08X}",
                  infoClass,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INVALID_PARAMETER);
      ioStatus->Information.set(0);
    }
    return STATUS_INVALID_PARAMETER;
  }

  const uint32_t addr = mem.MapVirtual(fsInfo);
  if (addr == 0 || !mem.IsValid(addr, minimum)) {
    MCLA_LOG_WARN("NtQueryVolumeInformationFile: buffer outside the guest window "
                  "(class={} len={}) -> STATUS_ACCESS_VIOLATION lr={:08X}",
                  infoClass, length,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    if (ioStatus) {
      ioStatus->Status.set(0xC0000005);
      ioStatus->Information.set(0);
    }
    return 0xC0000005;
  }

  {
    constexpr uint32_t kMaxZeroFill = 4096;
    const uint32_t zeroable =
        std::min<uint32_t>(std::min<uint32_t>(length, kMaxZeroFill),
                           static_cast<uint32_t>(mem.Size() - addr));
    std::vector<uint8_t> zeros(zeroable, 0);
    if (zeroable)
      (void)mem.WriteBytes(addr, zeros.data(), zeroable);
  }

  uint32_t outLength = 0;
  uint32_t status = STATUS_SUCCESS;

  switch (infoClass) {
    case kXFileFsVolumeInformation: {

      (void)mem.WriteU64BE(addr + 0, 0);
      (void)mem.WriteU32BE(addr + 8, 0);
      (void)mem.WriteU32BE(addr + 12, 0);
      (void)mem.WriteU8(addr + 16, 0);
      outLength = 20;
      break;
    }

    case kXFileFsSizeInformation: {

      if (LowerAscii(fileObj->fileHandle.virtual_path)
              .rfind("/device/harddisk0/cache", 0) == 0) {
        constexpr uint64_t kUnits = kCachePartitionBytes / 0x8000;
        (void)mem.WriteU64BE(addr + 0, kUnits);
        (void)mem.WriteU64BE(addr + 8, kUnits);
        (void)mem.WriteU32BE(addr + 16, 0x40);
        (void)mem.WriteU32BE(addr + 20, 0x200);
        outLength = 24;
        break;
      }

      static std::atomic<uint32_t> s_sizeQ{0};
      const uint32_t n = s_sizeQ.fetch_add(1) + 1;
      MCLA_LOG_WARN("NtQueryVolumeInformationFile: FS_SIZE_INFORMATION on '{}' "
                    "-> STATUS_NOT_SUPPORTED #{} (no allocation-unit accounting "
                    "in RpfVirtualFileSystem) lr={:08X}",
                    fileObj->fileHandle.virtual_path, n,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      status = 0xC00000BB;
      outLength = 0;
      break;
    }

    case kXFileFsDeviceInformation: {
      MCLA_LOG_WARN("NtQueryVolumeInformationFile: FS_DEVICE_INFORMATION on '{}' "
                    "-> STATUS_NOT_SUPPORTED lr={:08X}",
                    fileObj->fileHandle.virtual_path,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      status = 0xC00000BB;
      outLength = 0;
      break;
    }

    case kXFileFsAttributeInformation: {

      (void)mem.WriteU32BE(addr + 0, 0);
      (void)mem.WriteU32BE(addr + 4, 0);
      (void)mem.WriteU32BE(addr + 8, 0);
      outLength = 12;
      break;
    }

    default:
      status = STATUS_INVALID_INFO_CLASS;
      outLength = 0;
      break;
  }

  if (ioStatus) {
    ioStatus->Status.set(status);
    ioStatus->Information.set(outLength);
  }

  static std::atomic<uint32_t> s_volQ{0};
  const uint32_t n = s_volQ.fetch_add(1) + 1;
  if (n <= 40 || (n % 500) == 0)
    MCLA_LOG_INFO("NtQueryVolumeInformationFile #{} h={:08X} path='{}' class={} "
                  "len={} -> st={:08X} out={} lr={:08X}",
                  n, handle, fileObj->fileHandle.virtual_path, infoClass,
                  length, status, outLength,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));

  return status;
}

namespace {
constexpr uint32_t kDirInfoHeaderSize = 0x40;
constexpr uint32_t kFileAttributeDirectory = 0x00000010;
constexpr uint32_t kFileAttributeNormal = 0x00000080;

Mutex g_dirScanLock;
std::unordered_map<uint32_t, size_t> g_dirScanCursor;

bool DirNameEqualsNoCase(const char *a, const char *b) {
  for (;; ++a, ++b) {
    const char ca = *a, cb = *b;
    const char la = (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca + 32) : ca;
    const char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb + 32) : cb;
    if (la != lb)
      return false;
    if (la == '\0')
      return true;
  }
}
}

uint32_t NtQueryDirectoryFile(uint32_t handle, uint32_t event,
                              uint32_t apcRoutine, uint32_t apcContext,
                              XIO_STATUS_BLOCK *ioStatus, void *fileInformation,
                              uint32_t length, XANSI_STRING *fileName,
                              uint32_t restartScan) {
  (void)event;
  (void)apcRoutine;
  (void)apcContext;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t status = STATUS_SUCCESS;
  uint32_t written = 0;

  FileObject *fileObj =
      dynamic_cast<FileObject *>(ResolveKernelObjectSafe(handle));
  if (!fileObj) {
    status = STATUS_INVALID_HANDLE;
    MCLA_LOG_WARN("NtQueryDirectoryFile: handle={:08X} is not a VFS file -> "
                  "STATUS_INVALID_HANDLE lr={:08X}",
                  handle,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  std::vector<std::string> entries;
  bool enumerated = false;
  const std::string *path = fileObj ? &fileObj->fileHandle.virtual_path : nullptr;

  std::filesystem::path hostDir;
  bool hostBad = false;
  const bool hostTree = path && ResolveContentPath(path->c_str(), &hostDir, &hostBad);
  std::unordered_map<std::string, std::pair<bool, uint64_t>> hostInfo;

  if (status == STATUS_SUCCESS && hostTree) {
    std::error_code ec;
    if (hostBad || !std::filesystem::is_directory(hostDir, ec)) {
      status = STATUS_INVALID_PARAMETER;
    } else {
      for (const auto &e : std::filesystem::directory_iterator(hostDir, ec)) {
        std::error_code ec2;
        const bool dir = e.is_directory(ec2);
        const std::string n = e.path().filename().string();
        entries.push_back(n);
        hostInfo[n] = {dir, dir ? 0 : static_cast<uint64_t>(e.file_size(ec2))};
      }
      if (ec)
        status = 0xC0000034u;
      else
        enumerated = true;
    }
    MCLA_LOG_INFO("NtQueryDirectoryFile: host dir '{}' -> {} entries st={:08X}",
                  hostDir.string(), entries.size(), status);
  } else if (status == STATUS_SUCCESS) {
    if (!vfs.IsDirectory(*path)) {

      status = STATUS_INVALID_PARAMETER;
      MCLA_LOG_WARN("NtQueryDirectoryFile: '{}' is not a directory -> "
                    "STATUS_INVALID_PARAMETER lr={:08X} (no directory handle is "
                    "producible today: vfs_rpf.cpp:493-496 OpenFile refuses "
                    "directories)",
                    *path,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    } else if (!vfs.ListDirectory(*path, entries)) {

      status = 0xC0000034u;
      MCLA_LOG_WARN("NtQueryDirectoryFile: ListDirectory('{}') failed -> "
                    "STATUS_OBJECT_NAME_NOT_FOUND lr={:08X}",
                    *path,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    } else {
      enumerated = true;
    }
  }

  std::string pattern;
  if (enumerated && fileName) {
    const uint32_t nameAddr = mem.MapVirtual(fileName);
    uint16_t nameLen = 0;
    uint32_t bufAddr = 0;
    if (nameAddr == 0 || !mem.ReadU16BE(nameAddr + 0, &nameLen) ||
        !mem.ReadU32BE(nameAddr + 4, &bufAddr)) {
      status = STATUS_INVALID_PARAMETER;
      MCLA_LOG_WARN("NtQueryDirectoryFile: unreadable FileName at {:p} -> "
                    "STATUS_INVALID_PARAMETER lr={:08X}",
                    (void *)fileName,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    } else if (nameLen != 0) {
      if (nameLen > 0x1000 || !mem.IsValid(bufAddr, nameLen)) {
        status = STATUS_INVALID_PARAMETER;
      } else {
        pattern.resize(nameLen);
        (void)mem.ReadBytes(bufAddr, pattern.data(), nameLen);
      }
    }
  }

  if (status == STATUS_SUCCESS && length < kDirInfoHeaderSize) {
    status = STATUS_INFO_LENGTH_MISMATCH;
    MCLA_LOG_WARN("NtQueryDirectoryFile: Length={} < {} -> "
                  "STATUS_INFO_LENGTH_MISMATCH lr={:08X}",
                  length, kDirInfoHeaderSize,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  uint32_t infoAddr = 0;
  if (status == STATUS_SUCCESS) {
    infoAddr = mem.MapVirtual(fileInformation);
    if (infoAddr == 0 || !mem.IsValid(infoAddr, length)) {
      status = 0xC0000005;
      MCLA_LOG_WARN("NtQueryDirectoryFile: FileInformation buffer outside the "
                    "guest window -> STATUS_ACCESS_VIOLATION lr={:08X}",
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  if (status == STATUS_SUCCESS) {
    size_t start = 0;
    {

      std::lock_guard cursorLock(g_dirScanLock);
      if (restartScan) {
        g_dirScanCursor[handle] = 0;
      } else if (auto it = g_dirScanCursor.find(handle);
                 it != g_dirScanCursor.end()) {
        start = it->second;
      }
    }

    uint32_t used = 0;
    size_t cursor = start;
    bool sawMatch = false;
    std::vector<uint32_t> offsets;
    offsets.reserve(16);

    for (size_t i = start; i < entries.size(); ++i) {
      const std::string &name = entries[i];
      if (!pattern.empty() && pattern != "." && pattern != "*" &&
          !DirNameEqualsNoCase(name.c_str(), pattern.c_str()))
        continue;
      sawMatch = true;

      const std::string child = *path + "/" + name;
      const bool isDir = hostTree ? hostInfo[name].first : vfs.IsDirectory(child);
      const uint64_t childSize = hostTree ? hostInfo[name].second : vfs.GetFileSize(child);
      const uint32_t nameLen = static_cast<uint32_t>(name.size());

      const uint32_t padded = (kDirInfoHeaderSize + nameLen + 7) & ~7u;
      if (used + padded > length)
        break;

      const uint32_t rec = infoAddr + used;
      (void)mem.WriteU32BE(rec + 0x00, 0);
      (void)mem.WriteU32BE(rec + 0x04, static_cast<uint32_t>(i));
      (void)mem.WriteU64BE(rec + 0x08, 0);
      (void)mem.WriteU64BE(rec + 0x10, 0);
      (void)mem.WriteU64BE(rec + 0x18, 0);
      (void)mem.WriteU64BE(rec + 0x20, 0);
      (void)mem.WriteU64BE(rec + 0x28, childSize);
      (void)mem.WriteU64BE(rec + 0x30, childSize);
      (void)mem.WriteU32BE(rec + 0x38, isDir ? kFileAttributeDirectory
                                             : kFileAttributeNormal);
      (void)mem.WriteU32BE(rec + 0x3C, nameLen);
      (void)mem.WriteBytes(rec + kDirInfoHeaderSize, name.data(), nameLen);

      offsets.push_back(used);
      used += padded;
      cursor = i + 1;
    }

    for (size_t k = 0; k < offsets.size(); ++k) {
      const uint32_t next = (k + 1 < offsets.size())
                                ? offsets[k + 1] - offsets[k]
                                : 0u;
      (void)mem.WriteU32BE(infoAddr + offsets[k] + 0x00, next);
    }

    {
      std::lock_guard cursorLock(g_dirScanLock);
      g_dirScanCursor[handle] = cursor;
    }

    written = used;
    if (used == 0) {

      if (sawMatch) {

        status = 0x80000005;
      } else if (pattern.empty() || pattern == "." || pattern == "*") {

        status = STATUS_NO_MORE_FILES;
      } else {

        status = 0xC000000F;
      }
    }
  }

  if (ioStatus) {
    ioStatus->Status.set(status);
    ioStatus->Information.set(written);
  }

  {
    static std::atomic<uint32_t> s_dirQ{0};
    const uint32_t n = s_dirQ.fetch_add(1) + 1;
    if (n <= 40 || (n % 500) == 0)
      MCLA_LOG_INFO("NtQueryDirectoryFile #{} h={:08X} path='{}' len={} "
                    "restart={} enumerated={} -> st={:08X} out={} lr={:08X}",
                    n, handle, path ? *path : "<none>", length, restartScan,
                    enumerated ? 1 : 0, status, written,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  return status;
}

uint32_t NtReadFile(uint32_t handle, uint32_t event, uint32_t apcRoutine,
                    uint32_t apcContext, XIO_STATUS_BLOCK *ioStatus,
                    void *buffer, uint32_t length, be<uint64_t> *byteOffset,
                    uint32_t *key) {

  {
    static std::atomic<uint32_t> s_census{0};
    const uint32_t n = s_census.fetch_add(1) + 1;
    if (n <= 320 || (n % 100) == 0) {
      MCLA_LOG_INFO("NFS-CENSUS[Read] #{:04} h={:08X} len={} off={:#x} "
                    "evt={:08X} apc={:08X} lr={:08X}",
                    n, handle, length,
                    byteOffset ? byteOffset->get() : 0, event, apcRoutine,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }
  (void)event;
  (void)apcRoutine;
  (void)apcContext;
  (void)key;

  if (buffer == nullptr || length == 0) {
    if (ioStatus)
      ioStatus->Status.set(STATUS_SUCCESS);
    return STATUS_SUCCESS;
  }

  auto &guestMem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t bufferAddr = guestMem.MapVirtual(buffer);
  void *hostPtr = (bufferAddr != 0) ? guestMem.Translate(bufferAddr) : nullptr;
  if (!hostPtr) {
    if (ioStatus)
      ioStatus->Status.set(0xC0000005);
    return 0xC0000005;
  }

  {
    auto &heapForBounds = mcla::kernel::GuestMemoryHeap::Instance();
    const uint64_t winSize = heapForBounds.Size();
    const uint64_t bufOff = bufferAddr;
    if (bufOff < winSize && length > winSize - bufOff) {
      length = static_cast<uint32_t>(winSize - bufOff);
    }
  }

  if (handle < 0x1000u ||
      static_cast<uint64_t>(handle) + sizeof(XDISPATCHER_HEADER) >=
          mcla::kernel::GuestMemoryHeap::kSize) {
    {
      static std::atomic<uint32_t> s_nfsBadHandle{0};
      const uint32_t bn = s_nfsBadHandle.fetch_add(1) + 1;
      if (bn <= 20 || (bn % 100) == 0)
        MCLA_LOG_WARN(
            "NFS-BADHANDLE #{} h={:08X} buf={:08X} req={} -> "
            "STATUS_INVALID_HANDLE (unnameable handle class; no bytes read, "
            "caller window untouched) lr={:08X}",
            bn, handle, bufferAddr, length,
            static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INVALID_HANDLE);
      ioStatus->Information.set(0);
    }
    return STATUS_INVALID_HANDLE;
  }

  FileObject *fileObj = nullptr;
  if (handle != GUEST_INVALID_HANDLE_VALUE && IsKernelObject(handle)) {
    KernelObject *obj = GetKernelObject(handle);
    if (obj && obj->IsValid())
      fileObj = dynamic_cast<FileObject *>(obj);
  }

  uint64_t bytesRead = 0;
  bool ok = false;
  DWORD hostErr = 0;

  uint32_t rawHandle = 0;
  uint64_t offDbg = 0;
  bool posDbg = false;
  const char *pathDbg = nullptr;

  uint8_t preFill[4] = {0, 0, 0, 0};
  uint32_t failStatus = 0xC000000D;
  HostFile hostFile;
  if (fileObj && LookupHostFile(handle, &hostFile)) {
    posDbg = byteOffset != nullptr;
    pathDbg = fileObj->fileHandle.physical_path.c_str();
    const uint32_t st = HostFileRead(hostFile, fileObj, byteOffset, hostPtr,
                                     length, &offDbg, &bytesRead, &hostErr);
    ok = (st == STATUS_SUCCESS);
    if (!ok)
      failStatus = st;
    uint32_t mk = 0;
    if (MarkerDue(hostFile.fixedSize ? g_mkCacheRead : g_mkSaveRead, &mk)) {
      MCLA_LOG_WARN("{} #{} h={:08X} path='{}' off={:#x} len={} got={} "
                    "status={:08X} lr={:08X}",
                    hostFile.fixedSize ? "CACHE-PART-READ" : "SAVE-READ", mk,
                    handle, pathDbg, offDbg, length, bytesRead, st,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  } else if (fileObj) {
    rawHandle = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        fileObj->fileHandle.handle));
    auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
    uint64_t offset = 0;
    if (byteOffset) {
      const uint64_t reqOff = byteOffset->get();
      if (reqOff == ~0ull || reqOff == ~0ull - 1) {
        offset = fileObj->fileHandle.position;
        ok = vfs.ReadFile(fileObj->fileHandle, hostPtr, length, bytesRead);
      } else {
        posDbg = true;

        offset = reqOff;
        ok = vfs.ReadFileAt(fileObj->fileHandle, offset, hostPtr, length,
                            bytesRead);
      }
    } else {
      offset = fileObj->fileHandle.position;

      ok = vfs.ReadFile(fileObj->fileHandle, hostPtr, length, bytesRead);
    }
    offDbg = offset;
    pathDbg = fileObj->fileHandle.virtual_path.c_str();
    hostErr = ::GetLastError();
    MCLA_LOG_DEBUG("NtReadFile: h={:08X} off={:#x} len={} -> {} bytes", handle,
                   offset, length, bytesRead);

    if (offset < 0x12D2180ull && offset + length > 0x12D0000ull) {
      const uint8_t *hb = static_cast<const uint8_t *>(hostPtr);
      MCLA_LOG_DEBUG("TEMP-C6-READ path='{}' off={:#x} len={} got={} ok={} "
                     "b0={:02X}{:02X}{:02X}{:02X} lr={:08X}",
                     pathDbg ? pathDbg : "?", offset, length, bytesRead, ok ? 1 : 0,
                     hb[0], hb[1], hb[2], hb[3],
                     static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  } else {

    if (length >= sizeof(preFill))
      (void)guestMem.ReadBytes(bufferAddr, preFill, sizeof(preFill));
    std::memset(hostPtr, 0, length);
    bytesRead = length;
    ok = true;
  }

  {
    static std::atomic<uint32_t> s_arm{0};
    const uint32_t an = s_arm.fetch_add(1) + 1;
    const bool zeroArm = (fileObj == nullptr);
    if (an <= 20 || (an % 100) == 0 || (zeroArm && an <= 60)) {
      uint8_t head8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      (void)guestMem.ReadBytes(bufferAddr, head8, sizeof(head8));
      char headHex[19] = "................";
      for (int q = 0; q < 8; ++q) {
        static const char kHex[] = "0123456789ABCDEF";
        headHex[q * 2] = kHex[(head8[q] >> 4) & 0xF];
        headHex[q * 2 + 1] = kHex[head8[q] & 0xF];
      }
      MCLA_LOG_WARN(
          "NFS-ARM #{} arm={} h={:08X} buf={:08X} req={} got={} pos={} "
          "off={:#x} raw={:08X} pre={:02X}{:02X}{:02X}{:02X} head={} "
          "path='{}' lr={:08X}",
          an, zeroArm ? "ZERO" : "READ", handle, bufferAddr, length, bytesRead,
          posDbg ? 1 : 0, offDbg, rawHandle, preFill[0], preFill[1], preFill[2],
          preFill[3], headHex, pathDbg ? pathDbg : "",
          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  {
    static const bool s_io = std::getenv("MCLA_IOTRACE") != nullptr;
    if (s_io) {
      uint8_t h8[8] = {0};
      (void)guestMem.ReadBytes(bufferAddr, h8, 8);
      std::string rawHead = "-";
      if (fileObj && !fileObj->fileHandle.physical_path.empty()) {
        std::ifstream rf(fileObj->fileHandle.physical_path, std::ios::binary);
        char rb[8] = {0};
        rf.seekg(static_cast<std::streamoff>(offDbg));
        rf.read(rb, 8);
        rawHead = fmt::format("{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}", uint8_t(rb[0]), uint8_t(rb[1]), uint8_t(rb[2]), uint8_t(rb[3]), uint8_t(rb[4]), uint8_t(rb[5]), uint8_t(rb[6]), uint8_t(rb[7]));
        rawHead += " phys=" + fileObj->fileHandle.physical_path;
      }
      MCLA_LOG_ERROR("IOTRACE raw={}", rawHead);
      MCLA_LOG_ERROR("IOTRACE read h={:08X} path='{}' off={:#x} len={} got={} ok={} ev={:08X} apc={:08X} buf={:08X} head={:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X} hp={:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X} lr={:08X} tid={}",
                     handle, pathDbg ? pathDbg : "", offDbg, length, bytesRead, ok ? 1 : 0, event, apcRoutine, bufferAddr,
                     h8[0], h8[1], h8[2], h8[3], h8[4], h8[5], h8[6], h8[7],
                     static_cast<const uint8_t *>(hostPtr)[0], static_cast<const uint8_t *>(hostPtr)[1], static_cast<const uint8_t *>(hostPtr)[2], static_cast<const uint8_t *>(hostPtr)[3],
                     static_cast<const uint8_t *>(hostPtr)[4], static_cast<const uint8_t *>(hostPtr)[5], static_cast<const uint8_t *>(hostPtr)[6], static_cast<const uint8_t *>(hostPtr)[7],
                     static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0), GetCurrentThreadId());
    }
  }
  if (ioStatus) {
    ioStatus->Status.set(ok ? STATUS_SUCCESS : failStatus);
    ioStatus->Information.set(static_cast<uint64_t>(bytesRead));
  }
  mcla::p0ring::NoteRead(pathDbg, handle, offDbg, length, static_cast<uint32_t>(bytesRead),
                         ok ? 0u : failStatus, ok,
                         static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                         bufferAddr);

  if (!ok || bytesRead < length) {
    static std::atomic<uint32_t> s_rdFail{0};
    const uint32_t fn = s_rdFail.fetch_add(1) + 1;
    if (fn <= 40 || (fn % 500) == 0)
      MCLA_LOG_WARN(
          "NtReadFile: {} h={:08X} off={:#x} len={} got={} status={:08X} "
          "lr={:08X} (#{}) [pos={} rawHandle={:08X} gle={} path='{}']",
          ok ? "SHORT" : "FAIL", handle, offDbg, length, bytesRead,
          ok ? 0u : failStatus,
          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0), fn,
          posDbg ? 1 : 0, rawHandle, hostErr, pathDbg ? pathDbg : "");
  }

  bool signaled = false;
  if (event != 0) {
    Event *evt = nullptr;
    if (auto *id = LookupIdentityKernelObject(event)) {
      evt = static_cast<Event *>(id);
    } else if (IsKernelObject(event)) {
      void *raw = mcla::kernel::GuestMemoryHeap::Instance().Translate(event);
      if (raw) {
        auto *hdr = reinterpret_cast<XDISPATCHER_HEADER *>(raw);
        evt = TryQueryKernelObject<Event>(*hdr);
      }
    }
    if (evt && evt->IsValid()) {
      evt->Set();
      NotifyWaitMultipleGeneration();
      signaled = true;
      static std::atomic<uint32_t> s_rdEvt{0};
      const uint32_t en = s_rdEvt.fetch_add(1) + 1;
      if (en <= 20 || (en % 500) == 0)
        MCLA_LOG_INFO("NtReadFile: signaled completion event h={:08X} "
                      "(async read {} bytes, #{})",
                      event, bytesRead, en);
    }
  }
  if ((apcRoutine & ~3u) != 0 &&
      mcla::kernel::g_memory.FindFunction(apcRoutine) != nullptr) {
    QueueGuestApc(apcRoutine, apcContext,
                  ioStatus ? guestMem.MapVirtual(ioStatus) : 0u, 0u);
  }

  if (ok && signaled && ioStatus) {
    return 259;
  }
  return ok ? STATUS_SUCCESS : failStatus;
}

namespace {
constexpr uint32_t kScatterElementSize = 8;
}

uint32_t NtReadFileScatter(uint32_t handle, uint32_t event, uint32_t apcRoutine,
                           uint32_t apcContext, XIO_STATUS_BLOCK *ioStatus,
                           void *scatterBuffer, uint32_t length,
                           be<uint64_t> *byteOffset, uint32_t *key) {
  (void)key;

  {
    static std::atomic<uint32_t> s_census{0};
    const uint32_t n = s_census.fetch_add(1) + 1;
    if (n <= 20 || (n % 100) == 0)
      MCLA_LOG_INFO("NFS-CENSUS[ReadScatter] #{:04} h={:08X} elements={} "
                    "off={:08X} evt={:08X} apc={:08X} lr={:08X}",
                    n, handle, length,
                    byteOffset ? static_cast<uint32_t>(byteOffset->get()) : 0,
                    event, apcRoutine,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  FileObject *fileObj =
      dynamic_cast<FileObject *>(ResolveKernelObjectSafe(handle));
  if (!fileObj) {
    MCLA_LOG_WARN("NtReadFileScatter: handle={:08X} is not a VFS file -> "
                  "STATUS_INVALID_HANDLE lr={:08X}",
                  handle,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INVALID_HANDLE);
      ioStatus->Information.set(0);
    }
    return STATUS_INVALID_HANDLE;
  }

  if (length == 0) {

    if (ioStatus) {
      ioStatus->Status.set(STATUS_SUCCESS);
      ioStatus->Information.set(0);
    }
    return STATUS_SUCCESS;
  }

  const uint32_t arrayAddr = mem.MapVirtual(scatterBuffer);
  const uint64_t arrayBytes =
      static_cast<uint64_t>(length) * kScatterElementSize;
  if (arrayAddr == 0 || arrayBytes > 0xFFFFFFFFull ||
      !mem.IsValid(arrayAddr, static_cast<size_t>(arrayBytes))) {
    MCLA_LOG_WARN("NtReadFileScatter: element array {:p} ({} elements) is not "
                  "in the guest window -> STATUS_INVALID_PARAMETER lr={:08X}",
                  scatterBuffer, length,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    if (ioStatus) {
      ioStatus->Status.set(STATUS_INVALID_PARAMETER);
      ioStatus->Information.set(0);
    }
    return STATUS_INVALID_PARAMETER;
  }

  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  bool positional = false;
  uint64_t offset = fileObj->fileHandle.position;
  if (byteOffset) {
    const uint64_t reqOff = byteOffset->get();
    if (reqOff != ~0ull && reqOff != ~0ull - 1) {
      positional = true;
      offset = reqOff;
    }
  }
  uint64_t totalBytes = 0;
  uint32_t status = STATUS_SUCCESS;
  uint32_t used = 0;

  for (uint32_t i = 0; i < length; ++i) {
    const uint32_t elemAddr = arrayAddr + i * kScatterElementSize;
    uint32_t bufferAddr = 0, elemLength = 0;

    if (!mem.ReadU32BE(elemAddr, &bufferAddr) ||
        !mem.ReadU32BE(elemAddr + 4, &elemLength)) {
      status = 0xC0000005;
      break;
    }

    if (elemLength == 0)
      continue;

    if (!mem.IsValid(bufferAddr, elemLength)) {

      static std::atomic<uint32_t> s_badElem{0};
      const uint32_t n = s_badElem.fetch_add(1) + 1;
      if (n <= 20 || (n % 500) == 0)
        MCLA_LOG_WARN("NtReadFileScatter #{}: element {} buffer={:08X} "
                      "len={:X} is outside the guest window "
                      "(gap to window end={}) lr={:08X}",
                      n, i, bufferAddr, elemLength,
                      bufferAddr < mem.Size() ? mem.Size() - bufferAddr : 0u,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      status = STATUS_INVALID_PARAMETER;
      break;
    }

    void *host = mem.Translate(bufferAddr);
    if (!host) {
      status = 0xC0000005;
      break;
    }

    uint64_t got = 0;
    if (!vfs.ReadFileAt(fileObj->fileHandle, offset, host, elemLength, got)) {

      const DWORD gle = ::GetLastError();
      static std::atomic<uint32_t> s_fail{0};
      const uint32_t n = s_fail.fetch_add(1) + 1;
      if (n <= 20 || (n % 500) == 0)
        MCLA_LOG_WARN("NtReadFileScatter #{}: element {} read FAILED "
                      "off={:#x} len={:X} got={} path='{}' gle={} lr={:08X}",
                      n, i, offset, elemLength, got,
                      fileObj->fileHandle.virtual_path, gle,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      if (got == 0)
        status = 0xC000000D;
      break;
    }

    totalBytes += got;
    offset += got;
    used = i + 1;
    if (got < elemLength) {

      static std::atomic<uint32_t> s_short{0};
      const uint32_t n = s_short.fetch_add(1) + 1;
      if (n <= 20 || (n % 500) == 0)
        MCLA_LOG_WARN("NtReadFileScatter: SHORT #{} at element {} off={:#x} "
                      "want={:X} got={} path='{}' lr={:08X}",
                      n, i, offset - got, elemLength, got,
                      fileObj->fileHandle.virtual_path,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      break;
    }
  }

  if (!positional && used != 0)
    fileObj->fileHandle.position += totalBytes;

  bool signaled = false;
  if (event != 0) {
    Event *evt = nullptr;
    if (auto *id = LookupIdentityKernelObject(event)) {
      evt = static_cast<Event *>(id);
    } else if (IsKernelObject(event)) {
      if (void *raw = mem.Translate(event))
        evt = TryQueryKernelObject<Event>(
            *reinterpret_cast<XDISPATCHER_HEADER *>(raw));
    }
    if (evt && evt->IsValid()) {
      evt->Set();
      NotifyWaitMultipleGeneration();
      signaled = true;
    }
  }

  if (ioStatus) {
    ioStatus->Status.set(status);
    ioStatus->Information.set(static_cast<uint32_t>(totalBytes));
  }
  if ((apcRoutine & ~3u) != 0 &&
      mcla::kernel::g_memory.FindFunction(apcRoutine) != nullptr) {
    QueueGuestApc(apcRoutine, apcContext, ioStatus ? mem.MapVirtual(ioStatus) : 0u,
                  0u);
  }

  {
    static std::atomic<uint32_t> s_calls{0};
    const uint32_t n = s_calls.fetch_add(1) + 1;
    if (n <= 40 || (n % 500) == 0 || status != STATUS_SUCCESS)
      MCLA_LOG_INFO("NtReadFileScatter #{} h={:08X} path='{}' elements={} "
                    "used={} bytes={} off={:#x} st={:08X} evt={} "
                    "apc={:08X}/{:08X} lr={:08X}",
                    n, handle, fileObj->fileHandle.virtual_path, length, used,
                    totalBytes, offset, status, signaled ? 1 : 0, apcRoutine,
                    apcContext,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  return status;
}

uint32_t NtDuplicateObject(uint32_t handle, be<uint32_t> *newHandlePtr,
                           uint32_t options) {
  if (handle == CURRENT_THREAD_HANDLE) {
    GuestThreadHandle *cur = GetCurrentGuestThreadHandle();
    uint32_t dup = CURRENT_THREAD_HANDLE;
    if (cur && cur->IsValid()) {
      dup = GetKernelHandle(cur);
      AddKernelHandleRef(dup);
    }
    if (newHandlePtr)
      newHandlePtr->set(dup);
    return STATUS_SUCCESS;
  }

  if (handle == 0 || handle == GUEST_INVALID_HANDLE_VALUE) {
    if (newHandlePtr)
      newHandlePtr->set(GUEST_INVALID_HANDLE_VALUE);
    return STATUS_INVALID_HANDLE;
  }

  KernelObject *obj = ResolveKernelObjectSafe(handle);
  if (!obj) {
    if (newHandlePtr)
      newHandlePtr->set(GUEST_INVALID_HANDLE_VALUE);
    return STATUS_INVALID_HANDLE;
  }

  if (!newHandlePtr) {
    if (options & 1u) {
      NtClose(handle);
      return STATUS_SUCCESS;
    }
    return STATUS_INVALID_PARAMETER;
  }

  if ((options & 1u) == 0) {
    AddKernelHandleRef(handle);
  }
  newHandlePtr->set(handle);
  return STATUS_SUCCESS;
}

uint32_t
NtAllocateVirtualMemory(be<uint32_t> *baseAddress, be<uint32_t> *regionSize,
                        uint32_t allocationType,
                        uint32_t protect ) {

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  if (!baseAddress || !regionSize)
    return STATUS_INVALID_PARAMETER;

  const uint32_t baseIn = baseAddress->get();
  const int32_t sizeSigned = static_cast<int32_t>(regionSize->get());

  if (sizeSigned == 0)
    return STATUS_INVALID_PARAMETER;
  if (!(allocationType & (kXMemCommit | kXMemReset | kXMemReserve)))
    return STATUS_INVALID_PARAMETER;
  if ((allocationType & kXMemReset) && (allocationType & ~kXMemReset))
    return STATUS_INVALID_PARAMETER;

  if (baseIn != 0 &&
      (baseIn < mcla::kernel::GuestMemoryHeap::kGuestVirtualBase ||
       baseIn >= mcla::kernel::GuestMemoryHeap::kGuestVirtualEnd)) {
    MCLA_LOG_WARN("NtAllocVM: base {:08X} outside guest-virtual window",
                  baseIn);
    LogVirtualAlloc("NtAllocVM", baseIn, 0, static_cast<uint32_t>(sizeSigned),
                    allocationType, STATUS_INVALID_PARAMETER);
    return STATUS_INVALID_PARAMETER;
  }

  const uint32_t pageSize =
      mcla::kernel::GuestMemoryHeap::kGuestVirtualPageSize;
  const uint32_t adjustedBase = baseIn - (baseIn % pageSize);
  const uint32_t adjustedSize = RoundUp64K(
      static_cast<uint32_t>(sizeSigned < 0 ? -sizeSigned : sizeSigned));

  bool commit = (allocationType & kXMemCommit) != 0;
  const bool zeroFresh = (allocationType & kXMemNozero) == 0;

  uint32_t address = 0;
  uint32_t status = STATUS_SUCCESS;
  if (adjustedBase != 0) {
    bool wasCommitted = false;
    if (!mem.AllocVirtualFixed(adjustedBase, adjustedSize, commit, zeroFresh,
                               &wasCommitted))
      status = STATUS_NO_MEMORY;
    else
      address = adjustedBase;
  } else {
    if (!mem.AllocVirtualAny(adjustedSize, (allocationType & kXMemTopDown) != 0,
                             commit, zeroFresh, &address))
      status = STATUS_NO_MEMORY;
  }

  LogVirtualAlloc("NtAllocVM", baseIn, address, adjustedSize, allocationType,
                  status);

  if (status != STATUS_SUCCESS)
    return status;

  baseAddress->set(address);
  regionSize->set(adjustedSize);
  return STATUS_SUCCESS;
}

uint32_t NtFreeVirtualMemory(be<uint32_t> *baseAddress,
                             be<uint32_t> *regionSize, uint32_t freeType) {

  if (!baseAddress || !regionSize)
    return STATUS_INVALID_PARAMETER;

  const uint32_t base = baseAddress->get();
  if (base == 0)
    return STATUS_MEMORY_NOT_ALLOCATED;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t status = STATUS_UNSUCCESSFUL;
  uint32_t outSize = 0;

  if (freeType & kXMemRelease) {
    outSize = 0;
    if (mem.ReleaseVirtual(base, &outSize)) {
      regionSize->set(outSize);
      status = STATUS_SUCCESS;
    } else {
      status = STATUS_MEMORY_NOT_ALLOCATED;
    }
  } else if (freeType & kXMemDecommit) {
    outSize = 0;
    if (mem.DecommitVirtual(base, regionSize->get(), &outSize)) {

      static const bool s_dc = [] { const char* e = std::getenv("MCLA_TEMP_MEMSEM_DECOMMIT"); return !(e && e[0] == '0'); }();
      if (s_dc) {
        const uint32_t pg = base >= 0x40000000u ? 0x10000u : 0x1000u;
        outSize = (regionSize->get() + pg - 1) & ~(pg - 1);
      }
      {
        static std::atomic<uint32_t> s_dn{0};
        const uint32_t dn = s_dn.fetch_add(1) + 1;
        if (dn <= 24 || (dn % 500) == 0)
          MCLA_LOG_WARN("NtFreeVM-DECOMMIT #{} base={:08X} requested={:08X} writtenBack={:08X}", dn, base, regionSize->get(), outSize);
      }
      regionSize->set(outSize);
      status = STATUS_SUCCESS;
    } else {
      status = STATUS_MEMORY_NOT_ALLOCATED;
    }
  } else {
    status = STATUS_INVALID_PARAMETER;
  }

  LogVirtualAlloc("NtFreeVM", base, 0, outSize, freeType, status);
  if (status == STATUS_SUCCESS)
    baseAddress->set(base);
  return status;
}

namespace {

Mutex g_obRefLock;
std::unordered_map<uint32_t, uint32_t> g_obRefCounts;
constexpr size_t kObRefMaxTracked = 4096;

bool BumpObRef(uint32_t object, uint32_t *outCount) {
  std::lock_guard lock(g_obRefLock);
  if (g_obRefCounts.size() >= kObRefMaxTracked &&
      g_obRefCounts.find(object) == g_obRefCounts.end()) {
    return false;
  }
  *outCount = ++g_obRefCounts[object];
  return true;
}

bool DropObRef(uint32_t object, uint32_t *outCount) {
  std::lock_guard lock(g_obRefLock);
  auto it = g_obRefCounts.find(object);
  if (it == g_obRefCounts.end())
    return false;
  *outCount = --it->second;
  if (it->second == 0)
    g_obRefCounts.erase(it);
  return true;
}

}

void ObDereferenceObject(uint32_t object) {
  if (object == 0 || object == GUEST_INVALID_HANDLE_VALUE)
    return;

  uint32_t remaining = 0;
  if (!DropObRef(object, &remaining)) {

    static std::atomic<uint32_t> s_unbalanced{0};
    const uint32_t n = s_unbalanced.fetch_add(1) + 1;
    if (n <= 20 || (n % 500) == 0)
      MCLA_LOG_WARN("OB-UNBALANCED-DEREF #{:04} object={:08X} lr={:08X}", n,
                    object,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return;
  }

  static std::atomic<uint32_t> s_derefs{0};
  const uint32_t n = s_derefs.fetch_add(1) + 1;
  if (n <= 20 || (n % 500) == 0)
    MCLA_LOG_INFO("OB-DEREF #{:04} object={:08X} remaining={} lr={:08X}", n,
                  object, remaining,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
}

static GuestThreadHandle *ResolveGuestThreadArg(uint32_t object) {
  if (object == 0 || object == GUEST_INVALID_HANDLE_VALUE ||
      object == CURRENT_THREAD_HANDLE)
    return nullptr;
  KernelObject *obj = GetKernelObject(object);
  return obj ? SafeDynamicCast<GuestThreadHandle>(obj) : nullptr;
}

int32_t KeSetBasePriorityThread(uint32_t hThread, int priority) {
#ifdef _WIN32
  if (priority == 16) {
    priority = 15;
  } else if (priority == -16) {
    priority = -15;
  }

  HANDLE native = nullptr;
  if (hThread == CURRENT_THREAD_HANDLE) {
    native = GetCurrentThread();
  } else if (GuestThreadHandle *th = ResolveGuestThreadArg(hThread)) {
    native = th->thread.native_handle();
  }
  if (!native)
    return 0;

  int prev = GetThreadPriority(native);
  if (prev == THREAD_PRIORITY_ERROR_RETURN)
    prev = 0;
  SetThreadPriority(native, priority);
  return static_cast<int32_t>(prev);
#else
  (void)hThread;
  (void)priority;
  return 0;
#endif
}

uint32_t ObReferenceObjectByHandle(uint32_t handle, uint32_t objectType,
                                   be<uint32_t> *object) {
  if (!object)
    return STATUS_INVALID_PARAMETER;

  if (handle == CURRENT_THREAD_HANDLE ||
      handle == GUEST_INVALID_HANDLE_VALUE) {
    static std::atomic<uint32_t> s_sentinel{0};
    const uint32_t n = s_sentinel.fetch_add(1) + 1;
    if (n <= 40 || (n % 500) == 0)
      MCLA_LOG_WARN("OB-REF-SENTINEL #{} handle={:08X} objectType={:08X} "
                    "(CURRENT_THREAD_HANDLE/invalid - no KTHREAD object) -> "
                    "STATUS_INVALID_HANDLE lr={:08X}",
                    n, handle, objectType,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return STATUS_INVALID_HANDLE;
  }

  KernelObject *obj = ResolveKernelObjectSafe(handle);
  if (!obj) {
    MCLA_LOG_WARN("OB-REF: handle={:08X} objectType={:08X} is not a resolvable "
                  "kernel object -> STATUS_INVALID_HANDLE lr={:08X}",
                  handle, objectType,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return STATUS_INVALID_HANDLE;
  }

  uint32_t refs = 0;
  if (!BumpObRef(handle, &refs)) {
    MCLA_LOG_WARN("OB-REF: ledger full ({} entries), reference to {:08X} not "
                  "recorded lr={:08X}",
                  kObRefMaxTracked, handle,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  {
    static std::atomic<uint32_t> s_refs{0};
    const uint32_t n = s_refs.fetch_add(1) + 1;
    if (n <= 40 || (n % 500) == 0)
      MCLA_LOG_INFO("OB-REF #{:04} handle={:08X} objectType={:08X} typeByte={:02X} "
                    "refs={} lr={:08X}",
                    n, handle, objectType,
                    static_cast<uint32_t>(obj->header.Type), refs,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }

  *object = handle;
  return STATUS_SUCCESS;
}

int32_t KeQueryBasePriorityThread(uint32_t hThread) {
#ifdef _WIN32
  HANDLE native = nullptr;
  if (hThread == CURRENT_THREAD_HANDLE) {
    native = GetCurrentThread();
  } else if (GuestThreadHandle *th = ResolveGuestThreadArg(hThread)) {
    native = th->thread.native_handle();
  }
  if (!native)
    return 0;

  const int prio = GetThreadPriority(native);
  return (prio == THREAD_PRIORITY_ERROR_RETURN) ? 0
                                                : static_cast<int32_t>(prio);
#else
  (void)hThread;
  return 0;
#endif
}

uint32_t NtSuspendThread(GuestThreadHandle *hThread, uint32_t *suspendCount) {

  if (!hThread) {
    static std::atomic<uint32_t> s_suspNull{0};
    const uint32_t n = s_suspNull.fetch_add(1) + 1;
    if (n <= 40 || (n % 500) == 0)
      MCLA_LOG_WARN("SUSP-FAIL-NULL #{} NtSuspendThread with a null thread "
                    "handle -> STATUS_INVALID_HANDLE lr={:08X}",
                    n,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return STATUS_INVALID_HANDLE;
  }
  if (hThread->GetThreadId() == GuestThread::GetCurrentThreadId()) {

    static constexpr uint32_t kStatusSuspendFailed = 0xC0000041u;
    static std::atomic<uint32_t> s_suspSelf{0};
    const uint32_t n = s_suspSelf.fetch_add(1) + 1;
    if (n <= 40 || (n % 500) == 0)
      MCLA_LOG_WARN("SUSP-FAIL-SELF #{} NtSuspendThread on the CALLING thread "
                    "(tid={:08X}) refused -> STATUS_SUSPEND_FAILED (was an "
                    "inverted, NDEBUG-compiled-out assert) lr={:08X}",
                    n, hThread->GetThreadId(),
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return kStatusSuspendFailed;
  }

  const bool wasSuspended = hThread->suspended.exchange(true);
  if (suspendCount)
    *suspendCount = wasSuspended ? 1u : 0u;
  hThread->suspended.wait(true);

  return S_OK;
}

uint32_t KeSetAffinityThread(uint32_t Thread, uint32_t Affinity,
                             be<uint32_t> *lpPreviousAffinity) {

  const uint32_t lowMask = Affinity & 0x3Fu;
  if (lowMask == 0)
    return STATUS_INVALID_PARAMETER;
  const uint8_t cpu = static_cast<uint8_t>(31 - std::countl_zero(lowMask));
  uint8_t prev = 0;
  if (!GuestThreadSetCpu(ResolveGuestThreadArg(Thread), cpu, &prev)) {
    static std::atomic<uint32_t> s_noRec{0};
    if (s_noRec.fetch_add(1) < 16)
      MCLA_LOG_WARN("KSAT-NORECORD thread={:08X} cpu={} - affinity NOT applied, previous reported as cpu 0",
                    Thread, cpu);
  }
  if (lpPreviousAffinity)
    *lpPreviousAffinity = 1u << prev;
  return 0;
}

void RtlLeaveCriticalSection(XRTL_CRITICAL_SECTION *cs) {
  int32_t recursionCount = cs->RecursionCount;
  if (recursionCount > 0) {
    recursionCount--;
    cs->RecursionCount = recursionCount;
    cs->LockCount = recursionCount - 1;
  }

  if (recursionCount != 0)
    return;

  std::atomic_ref owningThread(cs->OwningThread);

  if (g_ppcContext && owningThread.load() != g_ppcContext->r13.u32) {
    static std::atomic<uint32_t> s_n{0};
    const uint32_t n = s_n.fetch_add(1) + 1;
    if (n <= 32 || (n % 1000) == 0)
      MCLA_LOG_DEBUG("TEMP-CS-LEAVE-NOT-OWNER #{} cs={} owner={:08X} me={:08X} lr={:08X}", n,
                     static_cast<void *>(cs), static_cast<uint32_t>(owningThread.load()),
                     g_ppcContext->r13.u32, static_cast<uint32_t>(g_ppcContext->lr));
  }
  owningThread.store(0);
  owningThread.notify_one();
}

static void XtlHeapFinally(PPCContext &ctx, uint32_t flagOff, uint32_t heapOff) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t r31 = ctx.r1.u32;
  uint32_t flag = 0, heap = 0;
  const bool fr = mem.ReadU32BE(r31 + flagOff, &flag);
  (void)mem.ReadU32BE(r31 + heapOff, &heap);
  if (!fr || flag == 0)
    return;
  if (!mem.ReadU32BE(r31 + heapOff, &heap) || heap == 0)
    return;

  uint32_t csVa = 0;
  if (!mem.ReadU32BE(heap + 1408u, &csVa) || csVa == 0)
    return;
  auto *cs = static_cast<XRTL_CRITICAL_SECTION *>(mem.Translate(csVa));
  if (cs != nullptr)
    RtlLeaveCriticalSection(cs);
}
PPC_FUNC_IMPL(__imp__sub_821350D4);
PPC_FUNC(sub_821350D4) { (void)base; XtlHeapFinally(ctx, 104, 124); }
PPC_FUNC_IMPL(__imp__sub_821350FC);
PPC_FUNC(sub_821350FC) { (void)base; XtlHeapFinally(ctx, 104, 124); }
PPC_FUNC_IMPL(__imp__sub_821353C8);
PPC_FUNC(sub_821353C8) { (void)base; XtlHeapFinally(ctx, 84, 100); }
PPC_FUNC_IMPL(__imp__sub_821353F0);
PPC_FUNC(sub_821353F0) { (void)base; XtlHeapFinally(ctx, 84, 100); }
PPC_FUNC_IMPL(__imp__sub_82135C90);
PPC_FUNC(sub_82135C90) { (void)base; XtlHeapFinally(ctx, 96, 84); }
PPC_FUNC_IMPL(__imp__sub_82135CB0);
PPC_FUNC(sub_82135CB0) { (void)base; XtlHeapFinally(ctx, 96, 84); }

void RtlEnterCriticalSection(XRTL_CRITICAL_SECTION *cs) {
  uint32_t thisThread = g_ppcContext->r13.u32;
  assert(thisThread != NULL);

  std::atomic_ref owningThread(cs->OwningThread);

  while (true) {
    uint32_t previousOwner = 0;

    if (owningThread.compare_exchange_weak(previousOwner, thisThread) ||
        previousOwner == thisThread) {
      cs->RecursionCount = cs->RecursionCount + 1; cs->LockCount = cs->RecursionCount - 1;
      return;
    }

    static std::atomic<uint32_t> s_csContention{0};
    const uint32_t cn = s_csContention.fetch_add(1) + 1;
    const uint32_t lr = static_cast<uint32_t>(g_ppcContext->lr);
    if (cn <= 32 || (cn % 500) == 0) {
      MCLA_LOG_WARN("CS-CONTEND #{} cs={:08X} owner={:08X} waiter={:08X} "
                    "lr={:08X} rec={}",
                    cn, reinterpret_cast<uintptr_t>(cs), previousOwner,
                    thisThread, lr, static_cast<int32_t>(cs->RecursionCount));
    }

    for (int spin = 0; spin < 256; ++spin) {
      _mm_pause();
      previousOwner = 0;
      if (owningThread.compare_exchange_weak(previousOwner, thisThread) ||
          previousOwner == thisThread) {
        cs->RecursionCount = cs->RecursionCount + 1; cs->LockCount = cs->RecursionCount - 1;
        return;
      }
    }
    if (previousOwner != 0)
      owningThread.wait(previousOwner);
  }
}

uint32_t RtlImageXexHeaderField(uint32_t xexHeaderPtr, uint32_t field) {
  auto &gmem = mcla::kernel::g_memory;
  if (!xexHeaderPtr || !gmem.base ||
      static_cast<uint64_t>(xexHeaderPtr) + 0x18u > gmem.size) {
    return 0u;
  }

  const auto *hdr = static_cast<const uint8_t *>(gmem.Translate(xexHeaderPtr));
  if (XexReadBE32(hdr) != 0x58455832u) {
    return 0u;
  }

  const uint64_t availEntries =
      (gmem.size - (static_cast<uint64_t>(xexHeaderPtr) + 0x18u)) / 8ull;
  const uint32_t rawCount = XexReadBE32(hdr + 0x14u);
  const uint32_t headerCount = static_cast<uint32_t>(
      std::min<uint64_t>(rawCount, std::min<uint64_t>(availEntries, 64ull)));

  for (uint32_t i = 0; i < headerCount; ++i) {
    const uint8_t *entry = hdr + 0x18u + static_cast<size_t>(i) * 8u;
    const uint32_t key = XexReadBE32(entry);
    const uint32_t val = XexReadBE32(entry + 4);
    if (key == field) {
      switch (key & 0xFFu) {
      case 0x00u:
        return val;
      case 0x01u:
        return xexHeaderPtr + 0x18u + i * 8u + 4u;
      default:
        return (static_cast<uint64_t>(xexHeaderPtr) + val < gmem.size)
                   ? (xexHeaderPtr + val)
                   : 0u;
      }
    }
  }
  return 0u;
}

void HalReturnToFirmware(uint32_t type) {

  MCLA_LOG_INFO("HalReturnToFirmware: type={}", type);

}

void RtlFillMemoryUlong(void *destination, uint32_t length, uint32_t pattern) {
  if (!destination || length == 0)
    return;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t destAddr = mem.MapVirtual(destination);
  if (destAddr == 0) {

    MCLA_LOG_WARN("RtlFillMemoryUlong: dest outside the guest window, "
                  "len={} pattern={:08X} lr={:08X}",
                  length, pattern,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return;
  }

  const uint32_t words = length >> 2;
  if (words == 0)
    return;

  if (!mem.IsValid(destAddr, static_cast<size_t>(words) * 4)) {
    MCLA_LOG_WARN("RtlFillMemoryUlong: range {:08X}+{:X} leaves the guest window, "
                  "lr={:08X}",
                  destAddr, words * 4,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return;
  }

  constexpr uint32_t kWordsPerChunk = 4096;
  const uint8_t patBytes[4] = {static_cast<uint8_t>(pattern >> 24),
                               static_cast<uint8_t>(pattern >> 16),
                               static_cast<uint8_t>(pattern >> 8),
                               static_cast<uint8_t>(pattern)};
  std::vector<uint8_t> chunk(static_cast<size_t>(kWordsPerChunk) * 4);
  for (size_t w = 0; w < kWordsPerChunk; ++w) {
    chunk[w * 4 + 0] = patBytes[0];
    chunk[w * 4 + 1] = patBytes[1];
    chunk[w * 4 + 2] = patBytes[2];
    chunk[w * 4 + 3] = patBytes[3];
  }

  for (uint32_t done = 0; done < words; done += kWordsPerChunk) {
    const uint32_t n = std::min(kWordsPerChunk, words - done);
    if (!mem.WriteBytes(destAddr + done * 4, chunk.data(), n * 4)) {
      MCLA_LOG_WARN("RtlFillMemoryUlong: write of {:X} bytes at {:08X} failed "
                    "after {} words, lr={:08X}",
                    n * 4, destAddr + done * 4, done,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      return;
    }
  }
}

void KeBugCheckEx() { __builtin_debugtrap(); }

uint32_t KeGetCurrentProcessType() { return 1; }

uint32_t RtlCompareMemoryUlong(const void *source, uint32_t length,
                               uint32_t pattern) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t sourceAddr = source ? mem.MapVirtual(source) : 0;

  if (sourceAddr == 0 || (sourceAddr % 4) != 0 || (length % 4) != 0)
    return 0;

  const uint32_t words = length >> 2;
  uint32_t matches = 0;
  for (uint32_t i = 0; i < words; ++i) {
    uint32_t value = 0;
    if (!mem.ReadU32BE(sourceAddr + i * 4, &value)) {

      static std::atomic<uint32_t> s_shortScans{0};
      const uint32_t n = s_shortScans.fetch_add(1) + 1;
      if (n <= 20 || (n % 500) == 0)
        MCLA_LOG_WARN("RtlCompareMemoryUlong: read failed at word {} of {} "
                      "(src={:08X} len={}) -> partial count {} #{} lr={:08X}",
                      i, words, sourceAddr, length, matches, n,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      return matches;
    }
    if (value == pattern)
      ++matches;
  }

  {
    static std::atomic<uint32_t> s_scans{0};
    const uint32_t n = s_scans.fetch_add(1) + 1;
    if (n <= 20 || (n % 500) == 0)
      MCLA_LOG_INFO("RtlCompareMemoryUlong #{} src={:08X} words={} "
                    "pattern={:08X} matches={} lr={:08X}",
                    n, sourceAddr, words, pattern, matches,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  }
  return matches;
}

uint32_t RtlInitializeCriticalSection(XRTL_CRITICAL_SECTION *cs) {
  cs->Header.Absolute = 0;
  cs->LockCount = -1;
  cs->RecursionCount = 0;
  cs->OwningThread = 0;

  cs->Header.Lock = 0xFFFFFFFFu;

  static std::atomic<uint32_t> s_csInitCount{0};
  const uint32_t n = s_csInitCount.fetch_add(1) + 1;
  if (n <= 40) {
    const uint32_t guestCs = mcla::kernel::g_memory.MapVirtual(cs);
    MCLA_LOG_INFO("RtlInitializeCriticalSection #{} cs={:p} guest={:08X}", n,
                  (void *)cs, guestCs);
  }
  return 0;
}

void RtlRaiseException_x(PPCContext &ctx, uint8_t *base) {
  const uint32_t recVa = ctx.r3.u32;
  uint32_t code = 0, flags = 0, nest = 0, excAddr = 0, nparams = 0, info0 = 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const bool recOk = mem.ReadU32BE(recVa + 0, &code);
  (void)mem.ReadU32BE(recVa + 4, &flags);
  (void)mem.ReadU32BE(recVa + 8, &nest);
  (void)mem.ReadU32BE(recVa + 12, &excAddr);
  (void)mem.ReadU32BE(recVa + 16, &nparams);
  (void)mem.ReadU32BE(recVa + 24, &info0);

  constexpr uint32_t kGuestHandlerSlot = 0x8285FEA0u;
  uint32_t handler = 0;
  (void)mem.ReadU32BE(kGuestHandlerSlot, &handler);

  static std::atomic<uint32_t> s_raiseCount{0};
  const uint32_t n = s_raiseCount.fetch_add(1) + 1;

  bool delivered = false;
  if (handler != 0) {
    uint8_t *gbase = mcla::kernel::g_memory.base;

    PPCFunc *fn = mcla::kernel::g_memory.FindFunction(handler);
    if (fn != nullptr) {

      PPCContext hctx = ctx;
      hctx.r3.u32 = recVa;
      PPCContext *cur = GetPPCContext();
      if (cur != nullptr) {
        ScopedPPCContext scope(*cur, hctx);
        fn(hctx, gbase);
      } else {
        fn(hctx, gbase);
      }
      delivered = true;
    }
  }

  MCLA_LOG_WARN(
      "RAISE-EXC #{} lr={:08X} record={:08X} recordRead={} code=0x{:08X} "
      "flags=0x{:08X} nest=0x{:08X} addr=0x{:08X} nparams={} info0=0x{:08X} "
      "handlerSlot={:08X} handler={:08X} delivered={} -- the guest's raise was "
      "delivered to the guest's own registered handler IN GUEST CODE (the "
      "guest's C++ catch block is unreachable from the host: the recompiled "
      "flow cannot be redirected and the catch blocks are not function-table "
      "entries); the host stack was NOT unwound and the guest continues at "
      "the raise site's own continuation",
      n, static_cast<uint32_t>(ctx.lr), recVa, recOk ? 1 : 0, code, flags, nest,
      excAddr, nparams, info0, kGuestHandlerSlot, handler, delivered ? 1 : 0);
  spdlog::default_logger()->flush();
}

void KfReleaseSpinLock(uint32_t *spinLock, uint32_t oldIrql) {

  HostLowerIrql(static_cast<uint8_t>(oldIrql & 0xFF));
  std::atomic_ref spinLockRef(*spinLock);
  spinLockRef = 0;
}

static constexpr uint32_t bswap32(uint32_t v) { return __builtin_bswap32(v); }

uint32_t KfAcquireSpinLock(uint32_t *spinLock) {

  std::atomic_ref spinLockRef(*spinLock);
  const uint32_t selfBe = bswap32(g_ppcContext->r13.u32);

  uint32_t spins = 0;
  while (true) {
    uint32_t expected = 0;
    if (spinLockRef.compare_exchange_weak(expected, selfBe))
      break;

    const uint32_t n = ++spins;
    if ((n % 5000) == 0) {
      const uint32_t holder = bswap32(spinLockRef.load());
      MCLA_LOG_INFO("KFSPIN-CONTENDED lock@{:08X} holder_r13be={:08X} "
                    "spins={} lr={:08X}",
                    static_cast<uint32_t>(
                        reinterpret_cast<uintptr_t>(spinLock) -
                        reinterpret_cast<uintptr_t>(
                            mcla::kernel::g_memory.base)),
                    holder, n,
                    g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0);
    }

    static const bool s_noPause = [] { const char* e = std::getenv("MCLA_NO_SPIN_PAUSE"); return e && e[0] == '1'; }();
    if (!s_noPause && n <= 64) _mm_pause(); else std::this_thread::yield();
  }

  const uint32_t oldIrql = HostRaiseIrql(kIrqlDispatch);
  {
    static std::atomic<uint32_t> s_kfAcquire{0};
    const uint32_t n = s_kfAcquire.fetch_add(1) + 1;
    if (n <= 40 || (n % 5000) == 0)
      MCLA_LOG_INFO("IRQL-KFACQUIRE #{} lock={:08X} old_irql={} new_irql={}",
                    n,
                    static_cast<uint32_t>(
                        reinterpret_cast<uintptr_t>(spinLock) -
                        reinterpret_cast<uintptr_t>(
                            mcla::kernel::g_memory.base)),
                    oldIrql, static_cast<unsigned>(kIrqlDispatch));
  }
  return oldIrql;
}

uint64_t KeQueryPerformanceFrequency() {
  EnsureXboxkrnlRuntimeInit();
  return 49875000;
}

void MmFreePhysicalMemory(uint32_t type, uint32_t guestAddress) {
  if (guestAddress != NULL)
    g_userHeap.Free(
        mcla::kernel::GuestMemoryHeap::Instance().Translate(guestAddress));
}

bool VdPersistDisplay(uint32_t a1, uint32_t *a2) {
  if (a2) *a2 = NULL;
  return false;
}

void VdSwap(uint32_t buf, uint32_t fetch, uint32_t unk2, uint32_t unk3,
            uint32_t unk4, uint32_t fbuf, uint32_t fmt, uint32_t cs, uint32_t w,
            uint32_t h) {
  MCLA_LOG_INFO(
      "VdSwap: buf=0x{:08X} fetch=0x{:08X} unk2=0x{:08X} unk3=0x{:08X} "
      "unk4=0x{:08X} fbuf=0x{:08X} fmt=0x{:08X} cs=0x{:08X} w={} h={}",
      buf, fetch, unk2, unk3, unk4, fbuf, fmt, cs, w, h);

}

static const uint8_t kCmdBufferZero[0x94] = {0};

void VdGetSystemCommandBuffer(uint32_t p0, uint32_t p1) {

  if (mcla::gpu::CpDeferredConsumeEnabled()) {
    if (p0) {
      (void)mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(p0, kCmdBufferZero,
                                                                 0x94);
    }
    if (p1) {
      const uint32_t token = mcla::gpu::CpScbToken();
      (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(p1, token);
      static std::atomic<uint32_t> s_gscb{0};
      const uint32_t n = s_gscb.fetch_add(1) + 1;
      if (n <= 8 || (n % 500) == 0) {
        MCLA_LOG_INFO("VdGetSystemCommandBuffer[{}] token={} idAddr={:08X}", n,
                      token, mcla::gpu::CpGpuIdentifierAddress());
      }
    }
    return;
  }

  if (p0) {
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(p0, kCmdBufferZero,
                                                               0x94);
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(p0, 0xBEEF0000);
  }
  if (p1) {
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(p1, 0xBEEF0001);
  }
}

void KeReleaseSpinLockFromRaisedIrql(uint32_t *spinLock) {
  std::atomic_ref spinLockRef(*spinLock);
  spinLockRef = 0;
}

void KeAcquireSpinLockAtRaisedIrql(uint32_t *spinLock) {
  std::atomic_ref spinLockRef(*spinLock);
  const uint32_t selfBe = bswap32(g_ppcContext->r13.u32);

  uint32_t spins = 0;
  while (true) {
    uint32_t expected = 0;
    if (spinLockRef.compare_exchange_weak(expected, selfBe))
      break;

    const uint32_t n = ++spins;
    if ((n % 5000) == 0) {
      const uint32_t holder = bswap32(spinLockRef.load());
      MCLA_LOG_INFO("KFSPIN-CONTENDED lock@{:08X} holder_r13be={:08X} "
                    "spins={} lr={:08X}",
                    static_cast<uint32_t>(reinterpret_cast<uintptr_t>(spinLock) -
                                          reinterpret_cast<uintptr_t>(
                                              mcla::kernel::g_memory.base)),
                    holder, n,
                    g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0);
    }
    std::this_thread::yield();
  }
}

uint32_t KiApcNormalRoutineNop() { return 0; }

void VdEnableRingBufferRPtrWriteBack(uint32_t ringBuffer,
                                     uint32_t blockSizeLog2) {

  MCLA_LOG_INFO(
      "VdEnableRingBufferRPtrWriteBack: writeback=0x{:08X} blockLog2={}",
      ringBuffer, blockSizeLog2);
  mcla::gpu::CpEnableRPtrWriteBack(ringBuffer, blockSizeLog2);
}

void VdInitializeRingBuffer(uint32_t physAddr, uint32_t sizeLog2) {

  MCLA_LOG_INFO("VdInitializeRingBuffer: physAddr=0x{:08X} sizeLog2={}",
                physAddr, sizeLog2);
  if (physAddr) {
    mcla::gpu::CpInitializeRingBuffer(physAddr, sizeLog2);
  }
}

void VdSetSystemCommandBufferGpuIdentifierAddress(uint32_t gpuIdAddr) {
  MCLA_LOG_INFO("VdSetSystemCommandBufferGpuIdentifierAddress: 0x{:08X}",
                gpuIdAddr);

  mcla::gpu::CpRegisterGpuIdentifierAddress(gpuIdAddr);
}

void ExRegisterTitleTerminateNotification(uint32_t registration,
                                          uint32_t create) {
  (void)registration;
  (void)create;
}

void VdShutdownEngines() {}

void VdQueryVideoMode(XVIDEO_MODE *vm) {
  memset(vm, 0, sizeof(XVIDEO_MODE));
  vm->DisplayWidth = 1280;
  vm->DisplayHeight = 720;
  vm->IsInterlaced = false;
  vm->IsWidescreen = true;
  vm->IsHighDefinition = true;
  vm->RefreshRate = 0x42700000;
  vm->VideoStandard = 1;
  vm->Unknown4A = 0x4A;
  vm->Unknown01 = 0x01;
}

void VdGetCurrentDisplayInformation(uint32_t displayInfoPtr) {
  auto &gmem = mcla::kernel::g_memory;
  struct XDisplayInfo {
    be<uint16_t> frontBufferWidth;
    be<uint16_t> frontBufferHeight;
    uint8_t frontBufferColorFormat;
    uint8_t frontBufferPixelFormat;
    uint8_t pad06[2];
    be<uint32_t> scalerX1;
    be<uint32_t> scalerY1;
    be<uint32_t> scalerX2;
    be<uint32_t> scalerY2;
    be<uint32_t> scaledOutputWidth;
    be<uint32_t> scaledOutputHeight;
    be<uint32_t> verticalFilterType;
    be<uint32_t> verticalCoeff[3];
    be<uint32_t> horizontalFilterType;
    be<uint32_t> horizontalCoeff[3];
    be<uint16_t> overscanLeft;
    be<uint16_t> overscanTop;
    be<uint16_t> overscanRight;
    be<uint16_t> overscanBottom;
    be<uint16_t> displayWidth;
    be<uint16_t> displayHeight;
    be<uint32_t> displayRefreshRateBits;
    be<uint32_t> displayInterlaced;
    uint8_t displayColorFormat;
    uint8_t pad55;
    be<uint16_t> actualDisplayWidth;
  };
  static_assert(sizeof(XDisplayInfo) == 0x58);

  if (!displayInfoPtr || !gmem.base ||
      static_cast<uint64_t>(displayInfoPtr) + sizeof(XDisplayInfo) >
          gmem.size) {
    return;
  }

  auto *info = static_cast<XDisplayInfo *>(gmem.Translate(displayInfoPtr));
  std::memset(info, 0, sizeof(XDisplayInfo));
  info->frontBufferWidth.set(1280u);
  info->frontBufferHeight.set(720u);
  info->scalerX2.set(1280u);
  info->scalerY2.set(720u);
  info->scaledOutputWidth.set(1280u);
  info->scaledOutputHeight.set(720u);
  info->verticalFilterType.set(1u);
  info->horizontalFilterType.set(1u);
  info->overscanLeft.set(320u);
  info->overscanTop.set(180u);
  info->overscanRight.set(320u);
  info->overscanBottom.set(180u);
  info->displayWidth.set(1280u);
  info->displayHeight.set(720u);
  info->displayRefreshRateBits.set(0x42700000u);
  info->actualDisplayWidth.set(1280u);
}

uint32_t VdSetDisplayMode(uint32_t flags) {
  (void)flags;
  return 0u;
}

static std::atomic<uint32_t> s_vsyncCallback{0};
static std::atomic<uint32_t> s_vsyncUserData{0};

static constexpr uint32_t kBootWorkerPcr = 0x8F200000u;
static constexpr uint32_t kBootWorkerTls = 0x8F201000u;
static constexpr uint32_t kBootWorkerTeb = 0x8F205000u;

static uint32_t IsrThreadBlockVa() {
  static thread_local uint32_t t_blockVa = 0;
  static thread_local bool t_resolved = false;
  if (t_resolved)
    return t_blockVa;
  t_resolved = true;

  mcla::boot::GuestThreadBlock *block = mcla::boot::AllocateGuestThreadBlock("isr", 0);
  if (block == nullptr || !block->valid()) {
    MCLA_LOG_WARN("ISR-CTX #1 no thread block available - keeping the boot "
                  "worker's r13={:08X}; the guest's owner==r13 test stays "
                  "AMBIGUOUS between the ISR and the boot worker",
                  kBootWorkerPcr);
    return kBootWorkerPcr;
  }
  t_blockVa = block->pcrVa;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  (void)mem.WriteU32BE(t_blockVa + 0x000u, kBootWorkerTls);
  (void)mem.WriteU32BE(t_blockVa + 0x100u, kBootWorkerTeb);
  MCLA_LOG_INFO("ISR-CTX #1 block={:08X} tls={:08X} teb={:08X} (was r13={:08X})",
                t_blockVa, kBootWorkerTls, kBootWorkerTeb, kBootWorkerPcr);
  return t_blockVa;
}

static uint32_t DpcPcrCpuByte() { return IsrThreadBlockVa() + 268u; }

static constexpr uint32_t kDpcPerCpuPtrWord = 0x82000864u;

static constexpr uint32_t kDpcRingOffset = 0x2C3Cu;
static constexpr uint32_t kDpcCountOffset = 0x38u;
static constexpr uint32_t kDpcSlotsOffset = 0x40u;
static constexpr uint32_t kDpcSlots = 4u;
static constexpr uint32_t kDpcCpuStride = 80u;

static uint32_t GuestDpcRingBase(uint8_t cpu) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t pcr = 0;
  if (!mem.ReadU32BE(kDpcPerCpuPtrWord, &pcr))
    return 0;
  uint32_t base = 0;
  if (!mem.ReadU32BE(pcr, &base))
    return 0;
  return base + static_cast<uint32_t>(cpu) * kDpcCpuStride + kDpcRingOffset;
}

static uint32_t DispatchGuestDpcQueue() {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint8_t cpu = 0;
  (void)mem.ReadU8(DpcPcrCpuByte(), &cpu);

  const uint32_t ring = GuestDpcRingBase(cpu);
  if (ring == 0) {
    static std::atomic<uint32_t> s_noRing{0};
    const uint32_t n = s_noRing.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4 || (n % 500) == 0u) {
      uint32_t pcr = 0;
      (void)mem.ReadU32BE(kDpcPerCpuPtrWord, &pcr);
      MCLA_LOG_INFO("DPC-CENSUS #{} no-ring cpu={} pcrword={:08X} "
                    "(the per-CPU array is not mapped)",
                    n, static_cast<uint32_t>(cpu), pcr);
    }
    return 0;
  }

  uint32_t count = 0;
  if (!mem.ReadU32BE(ring + kDpcCountOffset, &count))
    return 0;
  if (count == 0)
    return 0;

  const uint32_t n = (count > kDpcSlots) ? kDpcSlots : count;
  uint32_t entries[kDpcSlots] = {0, 0, 0, 0};
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t slot = (count - n + i) & (kDpcSlots - 1u);
    (void)mem.ReadU32BE(ring + kDpcSlotsOffset + slot * 4u, &entries[i]);
  }

  (void)mem.WriteU32BE(ring + kDpcCountOffset, 0);

  uint8_t *base = mcla::kernel::g_memory.base;
  uint32_t dispatched = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t entry = entries[i];
    if (entry == 0)
      continue;

    PPCFunc *fn = mcla::kernel::g_memory.FindFunction(entry);
    uint32_t routine = entry;
    if (!fn) {
      uint32_t w0 = 0;
      if (mem.ReadU32BE(entry, &w0)) {
        PPCFunc *f2 = mcla::kernel::g_memory.FindFunction(w0);
        if (f2) {
          fn = f2;
          routine = w0;
        }
      }
    }
    if (!fn) {
      static std::atomic<uint32_t> s_unresolved{0};
      const uint32_t u = s_unresolved.fetch_add(1, std::memory_order_relaxed) + 1;
      if (u <= 20 || (u % 100) == 0u) {
        MCLA_LOG_WARN("DPC-UNRESOLVED #{} entry={:08X} ring={:08X} cpu={} - "
                      "not a registered guest function; dropped",
                      u, entry, ring, static_cast<uint32_t>(cpu));
      }
      continue;
    }
    static std::atomic<uint32_t> s_dpcRuns{0};
    const uint32_t rn = s_dpcRuns.fetch_add(1, std::memory_order_relaxed) + 1;
    if (rn <= 40 || (rn % 500) == 0u) {
      MCLA_LOG_INFO("DPC-DISPATCH #{} entry={:08X} routine={:08X} ring={:08X} "
                    "cpu={} count={}",
                    rn, entry, routine, ring, static_cast<uint32_t>(cpu), count);
    }

    PPCContext dpcCtx{};
    dpcCtx.r3.u32 = entry;
    dpcCtx.r4.u32 = 0;
    dpcCtx.r5.u32 = 0;
    dpcCtx.r13.u32 = IsrThreadBlockVa();

    dpcCtx.r1.u32 = 0x8F000000u;
    dpcCtx.lr = 0x00FFFFFFu;
    dpcCtx.msr = 0x200A000;
    PPCContext *prev = GetPPCContext();
    SetPPCContext(dpcCtx);
    fn(dpcCtx, base);
    if (prev)
      SetPPCContext(*prev);
    ++dispatched;
  }
  return dispatched;
}

static constexpr uint32_t kGuestClockTickPeriodMs = 40;

static void StartGuestClockTickThread()
{
    static std::atomic<bool> s_clockTickStarted{false};
    if (s_clockTickStarted.exchange(true))
        return;
    std::thread([]() { mcla::diag::NameThisThread("clock-tick");
        using namespace std::chrono;
        const auto period = milliseconds(kGuestClockTickPeriodMs);
        auto next = steady_clock::now() + period;
        while (true) {
            std::this_thread::sleep_until(next);
            const auto now = steady_clock::now();
            next += period;

            if (next <= now)
                next = now + period;
            SignalSchedulerTick();
        }
    }).detach();
}

static uint32_t XkDataCell(uint32_t bytes) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t va = mem.Alloc(bytes, 16);
  for (uint32_t o = 0; va != 0 && o < bytes; o += 4) (void)mem.WriteU32BE(va + o, 0);
  return va;
}
static void XkPublishVariable(uint32_t slot, uint32_t cell, const char *name) {
  if (cell == 0 || !mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(slot, cell)) {
    MCLA_LOG_ERROR("XK-DATA {}: slot {:08X} NOT published (cell={:08X})", name, slot, cell);
    return;
  }
  MCLA_LOG_WARN("XK-DATA {}: slot {:08X} -> cell {:08X}", name, slot, cell);
}
static void PublishXboxkrnlDataImports() {
  static std::atomic<bool> s_done{false};
  static const bool s_off = [] { const char *e = std::getenv("MCLA_NO_XKDATA"); return e && e[0] == '1'; }();
  if (s_off || s_done.exchange(true)) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const auto &xexHdr = GetDefaultXexHeaderBytes();
  const uint32_t xexHdrVa = XkDataCell(static_cast<uint32_t>(xexHdr.size()));
  if (xexHdrVa != 0 && !xexHdr.empty()) {
    (void)mem.WriteBytes(xexHdrVa, xexHdr.data(), xexHdr.size());
  }

  uint32_t peImageSize = 0x01000000u;
  uint32_t peEntryPoint = kXexExecutableModuleHandle;
  {
    auto &gmem = mcla::kernel::g_memory;
    if (gmem.base &&
        static_cast<uint64_t>(kXexExecutableModuleHandle) + 0x100u <=
            gmem.size) {
      const auto *pe =
          static_cast<const uint8_t *>(gmem.Translate(kXexExecutableModuleHandle));
      uint16_t mz = 0;
      std::memcpy(&mz, pe, sizeof(mz));
      uint32_t lfanew = 0;
      std::memcpy(&lfanew, pe + 0x3C, sizeof(lfanew));
      if (mz == 0x5A4Du && lfanew <= 0x10000u &&
          static_cast<uint64_t>(kXexExecutableModuleHandle) + lfanew + 0x60u <=
              gmem.size) {
        uint32_t peSig = 0;
        std::memcpy(&peSig, pe + lfanew, sizeof(peSig));
        if (peSig == 0x00004550u) {
          uint32_t rvaEntry = 0;
          uint32_t imgSize = 0;
          std::memcpy(&rvaEntry, pe + lfanew + 24 + 16, sizeof(rvaEntry));
          std::memcpy(&imgSize, pe + lfanew + 24 + 56, sizeof(imgSize));
          if (imgSize != 0)
            peImageSize = imgSize;
          if (rvaEntry != 0)
            peEntryPoint = kXexExecutableModuleHandle + rvaEntry;
        }
      }
    }
  }

  const uint32_t ldrVa = XkDataCell(0x64u);
  if (ldrVa) {
    (void)mem.WriteU32BE(ldrVa + 0x18u, kXexExecutableModuleHandle);
    (void)mem.WriteU32BE(ldrVa + 0x1Cu, kXexExecutableModuleHandle);
    (void)mem.WriteU32BE(ldrVa + 0x20u, peImageSize);
    (void)mem.WriteU32BE(ldrVa + 0x3Cu, peEntryPoint);
    (void)mem.WriteU8(ldrVa + 0x40u, 0u);
    (void)mem.WriteU8(ldrVa + 0x41u, 1u);
    (void)mem.WriteU32BE(ldrVa + 0x58u, xexHdrVa);
  }

  const uint32_t exeHandleCell = XkDataCell(4);
  if (exeHandleCell && ldrVa) {
    (void)mem.WriteU32BE(exeHandleCell, ldrVa);
  }
  s_executableLdrVa.store(ldrVa, std::memory_order_release);
  s_executableXexHeaderVa.store(xexHdrVa, std::memory_order_release);
  XkPublishVariable(0x820007B0u, exeHandleCell, "XexExecutableModuleHandle");
  XkPublishVariable(0x820007E8u, XkDataCell(4), "KeDebugMonitorData");
  XkPublishVariable(0x82000880u, XkDataCell(4), "KeCertMonitorData");
  const uint32_t ver = XkDataCell(8);
  if (ver) { (void)mem.WriteU32BE(ver, 0x0002FFFFu); (void)mem.WriteU32BE(ver + 4, 0xFFFF8000u); }
  XkPublishVariable(0x8200089Cu, ver, "XboxKrnlVersion");
  const uint32_t gpuClk = XkDataCell(4);
  if (gpuClk) (void)mem.WriteU32BE(gpuClk, 500u);
  XkPublishVariable(0x820008C8u, gpuClk, "VdGpuClockInMHz");
  const uint32_t hsioLockVa = XkDataCell(28);
  if (hsioLockVa) {
    if (auto *cs = static_cast<XRTL_CRITICAL_SECTION *>(mem.Translate(hsioLockVa))) {
      cs->Header.Lock = 0xFFFFFFFFu;
      cs->Header.Type = 1;
      cs->Header.Absolute = static_cast<uint8_t>((10000u + 255u) >> 8);
      cs->Header.SignalState = 0;
      cs->LockCount = -1;
      cs->RecursionCount = 0;
      cs->OwningThread = 0;
    }
  }
  XkPublishVariable(0x820008DCu, hsioLockVa, "VdHSIOCalibrationLock");
  const uint32_t hw = XkDataCell(16);
  if (hw) { (void)mem.WriteU32BE(hw, 0x00000020u); (void)mem.WriteU8(hw + 4, 0x06); }
  XkPublishVariable(0x8200096Cu, hw, "XboxHardwareInfo");
  (void)mem.WriteU32BE(0x820009E4u, 0xD01BBEEFu);
  static const char kCmd[] = "\"default.xex\"";
  const uint32_t cmd = XkDataCell(1024);
  if (cmd) for (uint32_t i = 0; i < sizeof(kCmd); ++i) (void)mem.WriteU8(cmd + i, static_cast<uint8_t>(kCmd[i]));
  XkPublishVariable(0x820009F4u, cmd, "ExLoadedCommandLine");
}

static void StartKeTimeStampBundle() {
  static std::atomic<bool> s_started{false};
  static const bool s_off = [] { const char *e = std::getenv("MCLA_NO_TSBUNDLE"); return e && e[0] == '1'; }();
  if (s_off || s_started.exchange(true)) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t bundle = mem.Alloc(32, 16);
  if (bundle == 0 || !mem.WriteU32BE(0x82000968u, bundle)) {
    MCLA_LOG_ERROR("KeTimeStampBundle: alloc/slot write FAILED bundle={:08X}", bundle);
    return;
  }
  MCLA_LOG_WARN("KeTimeStampBundle: bundle at {:08X}, slot 0x82000968 patched (was the loader placeholder)", bundle);
  std::thread([bundle]() { mcla::diag::NameThisThread("imp-bundle");
    using namespace std::chrono;
    auto &m = mcla::kernel::GuestMemoryHeap::Instance();
    const auto t0 = steady_clock::now();

    const uint64_t ft0 = static_cast<uint64_t>(
        duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() / 100) + 116444736000000000ull;
    while (true) {
      const uint64_t el100 = static_cast<uint64_t>(duration_cast<nanoseconds>(steady_clock::now() - t0).count() / 100);
      (void)m.WriteU64BE(bundle + 0, el100);
      (void)m.WriteU64BE(bundle + 8, ft0 + el100);
      (void)m.WriteU32BE(bundle + 16, static_cast<uint32_t>(el100 / 10000));
      std::this_thread::sleep_for(milliseconds(1));
    }
  }).detach();
}

static std::atomic<bool> s_xkRuntimeInitDone{false};
static void EnsureXboxkrnlRuntimeInitSlow() {
  static std::once_flag s_once;
  std::call_once(s_once, []() {
    PublishXboxkrnlDataImports();
    StartKeTimeStampBundle();
  });
}
static void EnsureXboxkrnlRuntimeInit() {
  if (!s_xkRuntimeInitDone.load(std::memory_order_acquire)) {
    EnsureXboxkrnlRuntimeInitSlow();
    s_xkRuntimeInitDone.store(true, std::memory_order_release);
  }
}

namespace mcla::kernel {
void EnsureXboxkrnlRuntimeInitOnBoot() {
  EnsureXboxkrnlRuntimeInit();
}
}

void VdSetGraphicsInterruptCallback(uint32_t callback, uint32_t userData) {
  MCLA_LOG_INFO(
      "VdSetGraphicsInterruptCallback: callback=0x{:08X} user=0x{:08X}",
      callback, userData);

  static std::atomic<bool> s_vsyncRunning{false};
  static uint32_t s_frameCounter = 0;

  s_vsyncCallback.store(callback);
  s_vsyncUserData.store(userData);
  EnsureXboxkrnlRuntimeInit();

  if (!s_vsyncRunning.exchange(true)) {
    std::thread([=]() { mcla::diag::NameThisThread("vsync");
      MCLA_LOG_INFO("VSync thread started: callback=0x{:08X}", callback);

      static const bool s_vblankPrecise = [] {
        const char *e = std::getenv("MCLA_VBLANK_PRECISE");
        return e == nullptr || e[0] != '0';
      }();
      static const auto kPeriod = [] {
        const char *e = std::getenv("MCLA_VBLANK_HZ");
        const double hz = e ? std::atof(e) : 0.0;
        const auto ns = (hz >= 30.0 && hz <= 480.0)
                            ? std::chrono::nanoseconds(static_cast<int64_t>(1e9 / hz))
                            : std::chrono::nanoseconds(16683333);
        MCLA_LOG_ERROR("VBLANK-RATE period_ns={}", ns.count());
        return ns;
      }();
      auto nextDeadline = std::chrono::steady_clock::now();
      while (true) {
        if (s_vblankPrecise) {
          nextDeadline += kPeriod;

          if (nextDeadline + kPeriod < std::chrono::steady_clock::now())
            nextDeadline = std::chrono::steady_clock::now();
          std::this_thread::sleep_until(nextDeadline);
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        uint32_t currentCallback = s_vsyncCallback.load();
        uint32_t currentUserData = s_vsyncUserData.load();
        if (currentCallback != 0) {
          uint8_t *base = mcla::kernel::g_memory.base;

          PPCFunc *fn = mcla::kernel::g_memory.FindFunction(currentCallback);
          if (fn == nullptr)
            MclaLogLookupOob("vsync-thread", currentCallback);
          if (fn) {
            PPCContext cbCtx{};

            cbCtx.r3.u32 = 0;
            cbCtx.r4.u32 = currentUserData;
            cbCtx.r5.u32 = 0;
            cbCtx.r13.u32 =
                IsrThreadBlockVa();

            cbCtx.r1.u32 = 0x8F000000;
            cbCtx.lr = 0x00FFFFFF;
            cbCtx.msr = 0x200A000;

            SetPPCContext(cbCtx);

            const uint32_t frame = s_frameCounter++;
            auto &memP = mcla::kernel::GuestMemoryHeap::Instance();
            uint32_t isrSpin = 0, flipCur = 0, flipTgt = 0, flipCb = 0;
            if (!memP.ReadU32BE(currentUserData + 16712, &isrSpin))
              isrSpin = 0xDEADBEEF;
            (void)memP.ReadU32BE(currentUserData + 16700, &flipCur);
            (void)memP.ReadU32BE(currentUserData + 16704, &flipTgt);
            (void)memP.ReadU32BE(currentUserData + 16544, &flipCb);
            if (frame < 60 || (frame % 5000) == 0) {
                MCLA_LOG_INFO("VSYNC-ISR enter f={} spin={:08X} flips={}/{} "
                              "cb={:08X}",
                              frame, isrSpin, flipCur, flipTgt, flipCb);
                fn(cbCtx, base);
                MCLA_LOG_INFO("VSYNC-ISR exit f={}", frame);
            } else {
                fn(cbCtx, base);
            }

            mcla::gpu::CpVblankDrainToWptr();

            StartGuestClockTickThread();

            DispatchGuestDpcQueue();

            if ((frame % 120) == 0) {
              auto &memProbe = mcla::kernel::GuestMemoryHeap::Instance();
              uint32_t ctxPtr = 0;
              if (memProbe.ReadU32BE(0x82839254, &ctxPtr) && ctxPtr != 0) {
                uint32_t p0 = 0, p1 = 0;
                const bool p0Ok = memProbe.ReadU32BE(ctxPtr + 0x30, &p0);
                const bool p1Ok = memProbe.ReadU32BE(ctxPtr + 0x38, &p1);
                uint8_t head[8] = {};
                bool headOk = true;
                for (int bi = 0; bi < 8; ++bi)
                  headOk &= memProbe.ReadU8(
                      0xC6224480 + static_cast<uint32_t>(bi), &head[bi]);

                uint32_t wbVal = 0;
                const bool wbOk = memProbe.ReadU32BE(0x072344BC, &wbVal);
                if (p0Ok && p1Ok && headOk && wbOk) {
                  MCLA_LOG_INFO(
                      "RING: ctx+30={:08X} ctx+38={:08X} "
                      "head={:02X}{:02X}{:02X}{:02X} {:02X}{:02X}{:02X}{:02X}"
                      " rptrWB={:08X} drains={} swaps={}",
                      p0, p1, head[0], head[1], head[2], head[3], head[4],
                      head[5], head[6], head[7], wbVal,
                      mcla::gpu::CpDrainCount(), mcla::gpu::CpSwapCount());
}
              }
            }
          }
        }
      }
    }).detach();
  }
}

void VdDispatchGraphicsInterrupt(uint32_t cpuMask) {
  static std::atomic<uint32_t> s_dispatched{0};
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  for (uint32_t n = 0; n < 6u; ++n) {
    if (!(cpuMask & (1u << n)))
      continue;
    const uint32_t cb = s_vsyncCallback.load();
    const uint32_t user = s_vsyncUserData.load();
    if (cb == 0)
      continue;
    uint8_t *base = mcla::kernel::g_memory.base;

    PPCFunc *fn = mcla::kernel::g_memory.FindFunction(cb);
    if (!fn) {
      MclaLogLookupOob("vd-dispatch", cb);
      continue;
    }

    const uint32_t kPcrCpuByte = IsrThreadBlockVa() + 268u;
    uint8_t oldCpu = 0;
    (void)mem.ReadU8(kPcrCpuByte, &oldCpu);
    (void)mem.WriteU8(kPcrCpuByte, static_cast<uint8_t>(n));
    PPCContext ctx{};
    ctx.r3.u32 = 1;
    ctx.r4.u32 = user;
    ctx.r5.u32 = 0;
    ctx.r13.u32 = IsrThreadBlockVa();
    ctx.r1.u32 = 0x8F000000u;
    ctx.lr = 0x00FFFFFFu;
    ctx.msr = 0x200A000;

    PPCContext *const prevCtx = GetPPCContext();
    SetPPCContext(ctx);
    const uint32_t dn = s_dispatched.fetch_add(1) + 1;
    MCLA_LOG_WARN("CP-INTERRUPT-DISPATCH #{} cpu={} cb={:08X} user={:08X} pcrOld={}",
                  dn, n, cb, user, static_cast<unsigned>(oldCpu));
    fn(ctx, base);
    if (prevCtx)
      SetPPCContext(*prevCtx);
    (void)mem.WriteU8(kPcrCpuByte, oldCpu);
    MCLA_LOG_WARN("CP-INTERRUPT-DISPATCH-POST #{} r3={:08X}", dn, ctx.r3.u32);
  }
}

static void SignalSchedulerTick() {
  constexpr uint32_t kSchedulerTickSem = 0x40004D7C;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  static std::atomic<uint32_t> s_tickProbes{0};
  const uint32_t probeN = s_tickProbes.fetch_add(1) + 1;
  auto logPath = [&](const char *path) {
    if (probeN <= 60 || (probeN % 5000) == 0)
      MCLA_LOG_INFO("TICK-PROBE #{} path={}", probeN, path);
  };

  if (!mem.IsValid(kSchedulerTickSem, 4)) {
    logPath("invalid");
    return;
  }

  auto *header = reinterpret_cast<XDISPATCHER_HEADER *>(
      static_cast<uint8_t *>(mem.Translate(kSchedulerTickSem)));
  if (!header) {
    return;
  }

  KernelObject *canonical = LookupKernelObjectByDispatcher(*header);
  Event *ev = canonical ? SafeDynamicCast<Event>(canonical) : nullptr;
  if (!ev && !canonical) {
    ev = QueryKernelObject<Event>(*header);
  }
  if (ev) {
    logPath("set-event");
    ev->Set();
    NotifyWaitMultipleGeneration();
    return;
  }

  if (canonical) {
    if (auto *sem = SafeDynamicCast<Semaphore>(canonical)) {
      logPath("release-semaphore");
      sem->Release(1, nullptr);
      NotifyWaitMultipleGeneration();
      return;
    }
  }
  logPath("no-object");
}

constexpr uint32_t kGpuCtxPtrAddr = 0x82839254;

uint32_t VdInitializeEngines(uint32_t unk, uint32_t cb, uint32_t arg,
                             uint32_t pfp, uint32_t me) {
  MCLA_LOG_INFO("VdInitializeEngines: unk=0x{:08X} cb=0x{:08X} arg=0x{:08X} "
                "pfp=0x{:08X} me=0x{:08X}",
                unk, cb, arg, pfp, me);

  uint32_t gpuCtxPtr = 0;
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(kGpuCtxPtrAddr,
                                                            &gpuCtxPtr);

  if (gpuCtxPtr != 0 && gpuCtxPtr < 0x90000000) {

    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(
        gpuCtxPtr + 0x4148, 0);
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(
        gpuCtxPtr + 0x4158, 0);

    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(gpuCtxPtr + 0x30,
                                                               0);
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(gpuCtxPtr + 0x38,
                                                               0);

    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(
        gpuCtxPtr + 0x40A0, 0);
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(
        gpuCtxPtr + 0x40A4, 0);

    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(gpuCtxPtr + 0xD0,
                                                               1);

    MCLA_LOG_INFO("VdInitializeEngines: initialized GPU context at 0x{:08X}",
                  gpuCtxPtr);
  } else {
    MCLA_LOG_WARN(
        "VdInitializeEngines: GPU context pointer not set at 0x82839254");
  }

  return 2;
}

void InitGpuBackendManual(uint32_t gpuCtxPtr) {
  MCLA_LOG_INFO("InitGpuBackendManual: Starting manual GPU backend "
                "initialization for GPU context 0x{:08X}",
                gpuCtxPtr);

  VdInitializeEngines(0x1B530000, 0x82425D78, 0, 0x82066110, 0x82066590);

  VdSetGraphicsInterruptCallback(0x82411478, gpuCtxPtr);

  MCLA_LOG_INFO("InitGpuBackendManual: GPU backend initialization complete");
}

static std::atomic<bool> s_gpuInitDone{false};
static std::atomic<bool> s_gpuPollerRunning{false};

void StartGpuContextPoller() {
  if (s_gpuPollerRunning.exchange(true))
    return;

  std::thread([]() { mcla::diag::NameThisThread("gpu-ctx-poller");
    MCLA_LOG_INFO(
        "GpuContextPoller: Started polling for GPU context at 0x82839254");
    while (!s_gpuInitDone.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));

      uint32_t gpuCtxPtr = 0;
      (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(kGpuCtxPtrAddr,
                                                                &gpuCtxPtr);

      if (gpuCtxPtr != 0 && gpuCtxPtr < 0x90000000 && !s_gpuInitDone.load()) {
        MCLA_LOG_INFO("GpuContextPoller: GPU context allocated at 0x{:08X}, "
                      "initializing...",
                      gpuCtxPtr);
        if (!s_gpuInitDone.exchange(true)) {
          InitGpuBackendManual(gpuCtxPtr);
        }
        break;
      }
    }
    MCLA_LOG_INFO("GpuContextPoller: Stopped");
  }).detach();
}

uint32_t VdQueryVideoFlags() {

  MCLA_LOG_INFO("VdQueryVideoFlags: returning 3 (widescreen|width>=1280)");
  return 3u;
}

uint32_t VdCallGraphicsNotificationRoutines(uint32_t unk0, uint32_t argsPtr) {
  (void)unk0;
  (void)argsPtr;
  return 0u;
}

uint32_t VdInitializeScalerCommandBuffer(
    uint32_t scalerSourceXy, uint32_t scalerSourceWh, uint32_t scaledOutputXy,
    uint32_t scaledOutputWh, uint32_t frontBufferWh,
    uint32_t verticalFilterType, uint32_t verticalFilterParams,
    uint32_t horizontalFilterType, uint32_t horizontalFilterParams,
    uint32_t unk9, uint32_t destPtr, uint32_t destCount) {
  (void)scalerSourceXy;
  (void)scalerSourceWh;
  (void)scaledOutputXy;
  (void)scaledOutputWh;
  (void)frontBufferWh;
  (void)verticalFilterType;
  (void)verticalFilterParams;
  (void)horizontalFilterType;
  (void)horizontalFilterParams;
  (void)unk9;

  auto &gmem = mcla::kernel::g_memory;
  if (!destPtr || destCount == 0 || !gmem.base ||
      static_cast<uint64_t>(destPtr) + 4u > gmem.size) {
    return 0u;
  }

  const uint32_t maxFit =
      static_cast<uint32_t>((gmem.size - destPtr) / sizeof(uint32_t));
  const uint32_t fillCount =
      std::min<uint32_t>(destCount, std::min<uint32_t>(maxFit, 0x10000u));
  if (fillCount == 0) {
    return 0u;
  }

  auto *dest = static_cast<be<uint32_t> *>(gmem.Translate(destPtr));
  for (uint32_t i = 0; i < fillCount; ++i) {
    dest[i].set(0x80000000u);
  }
  return 1u;
}

void KeLeaveCriticalRegion() {}

uint32_t VdRetrainEDRAM() { return 0; }

uint32_t VdRetrainEDRAMWorker(uint32_t unk0) {
  (void)unk0;
  return 0u;
}

uint32_t VdIsHSIOTrainingSucceeded() {

  return 1;
}

namespace mcla::gamma {
std::atomic<uint32_t> g_appliedType{2u};
}

MCLA_CVAR_STRING(mcla_display_gamma, "tv", "Display",
                 "Display gamma: tv (BT.709, type 2) or pc (sRGB, type 1)");

void VdGetCurrentDisplayGamma(be<uint32_t> *typePtr, be<uint32_t> *powerBitsPtr) {
  const std::string_view want =
      mcla::cvar::CVarSystem::Instance().GetString("mcla_display_gamma");
  const bool srgb = (want == "pc" || want == "PC" ||
                     want == "srgb" || want == "sRGB");
  const uint32_t type = srgb ? 1u : 2u;
  if (typePtr) {
    typePtr->set(type);
  }
  if (powerBitsPtr) {

    const float kPower = 2.22222233f;
    uint32_t bits = 0;
    std::memcpy(&bits, &kPower, sizeof(bits));
    powerBitsPtr->set(bits);
  }
  mcla::gamma::g_appliedType.store(type, std::memory_order_relaxed);
  static uint32_t s_lastLogged = 2u;
  if (type != s_lastLogged) {
    s_lastLogged = type;
    MCLA_LOG_INFO("DISPLAY-GAMMA VdGetCurrentDisplayGamma type={} want=\"{}\" "
                  "(hardware ramp is not applied by this backend)", type, want);
  }
}

void KeEnterCriticalRegion() {}

uint32_t MmAllocatePhysicalMemoryEx(uint32_t flags, uint32_t size,
                                    uint32_t protect, uint32_t minAddress,
                                    uint32_t maxAddress, uint32_t alignment) {

  static std::atomic<uint32_t> s_mmPhysBig{0};
  LOGF_UTILITY("0x{:x}, 0x{:x}, 0x{:x}, 0x{:x}, 0x{:x}, 0x{:x}", flags, size,
               protect, minAddress, maxAddress, alignment);

  if (size >= 0x10000000u) {
    const PPCContext* const pc = GetPPCContext();
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t w4304 = 0, w4308 = 0;
    (void)mem.ReadU32BE(0x827D4304u, &w4304);
    (void)mem.ReadU32BE(0x827D4308u, &w4308);
    MCLA_LOG_WARN(
        "MMAL-PHYS-BIG #{} size={:#x} flags={:#x} protect={:#x} min={:08X} max={:08X} "
        "align={:#x} glr={:08X} [0x827D4304]={:08X} [0x827D4308]={:08X} "
        "(glr-4 is a site id: 821BC114=A 821BC118=A2 82131CC8=B 8217B16C=C)",
        s_mmPhysBig.fetch_add(1) + 1, size, flags, protect, minAddress, maxAddress, alignment,
        pc ? static_cast<uint32_t>(pc->lr) : 0u, w4304, w4308);
  }
  void *ptr = g_userHeap.AllocPhysical(size, alignment);
  if (!ptr) {
    static std::atomic<uint32_t> s_allocFails{0};
    if (s_allocFails.fetch_add(1) < 50) {

      mcla::boot::HeapGuardDisarm();
      const auto d = o1heapGetDiagnostics(g_userHeap.physicalHeap);
      MCLA_LOG_WARN(
          "MmAllocatePhysicalMemoryEx: FAILED size={:#x} align={:#x} "
          "(count={}) cap={} allocated={} peak={} oomCount={} lr={:08X}",
          size, alignment, s_allocFails.load(), d.capacity, d.allocated,
          d.peak_allocated, d.oom_count,
          GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0);
      mcla::boot::HeapGuardArm();
    }
    return 0;
  }
  {

    static std::atomic<uint64_t> s_totalBytes{0};
    static std::atomic<uint32_t> s_totalAllocs{0};
    const uint64_t bytes =
        s_totalBytes.fetch_add(size + 0x420, std::memory_order_relaxed) +
        size + 0x420;
    const uint32_t allocs = s_totalAllocs.fetch_add(1) + 1;
    if (allocs <= 32 || (allocs % 2000) == 0 || bytes > (200ull << 20))
      MCLA_LOG_WARN("PHYS-CENSUS #{} size={:#x} total={:.1f}MB lr={:08X}",
                    allocs, size,
                    static_cast<double>(bytes) / (1024.0 * 1024.0),
                    GetPPCContext()
                        ? static_cast<uint32_t>(GetPPCContext()->lr)
                        : 0);
    if (bytes > (200ull << 20))
      s_totalBytes.store(0, std::memory_order_relaxed);
  }
  uint32_t guestAddr =
      mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(ptr);

  if ((guestAddr & 0xFFFF0000u) == 0x88820000u) {
    uint32_t lr = 0;
    if (const PPCContext *c = GetPPCContext())
      lr = static_cast<uint32_t>(c->lr);
    MCLA_LOG_WARN("ALLOC-WIN MmPhys -> {:08X} size={:#x} align={:#x} "
                  "flags={:08X} lr={:08X}",
                  guestAddr, size, alignment, flags, lr);
  }
  MmTrackAllocationSize(guestAddr, size);
  return guestAddr;
}

uint32_t MmGetPhysicalAddress(uint32_t address) {
  if (address == 0)
    return 0;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!mem.Translate(address)) {
    MCLA_LOG_WARN("MmGetPhysicalAddress: {:08X} is outside the 4 GiB guest "
                  "window -> 0 lr={:08X}",
                  address,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return 0;
  }

  uint32_t allocBase = 0, allocSize = 0, allocLr = 0;
  bool exact = false;
  if (mcla::kernel::MclaPhysAllocInfo(address, &allocBase, &allocSize, &allocLr,
                                      &exact) &&
      exact) {
    return address;
  }

  static std::atomic<uint32_t> s_noPa{0};
  const uint32_t n = s_noPa.fetch_add(1) + 1;
  if (n <= 20 || (n % 500) == 0) {
    uint32_t nearBase = 0, nearSize = 0;
    const bool haveNear =
        mcla::kernel::MclaPhysNearestAllocBelow(address, &nearBase, &nearSize);
    MCLA_LOG_WARN("MmGetPhysicalAddress: {:08X} is not a tracked physical "
                  "allocation -> 0 #{} [nearest below {:08X}+{:X} found={} "
                  "allocLr={:08X}] lr={:08X}",
                  address, n, nearBase, nearSize, haveNear ? 1 : 0, allocLr,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    (void)allocBase;
    (void)allocSize;
  }
  return 0;
}

static std::string ReadXAnsi(XANSI_STRING *s) {
  if (!s || !s->Buffer)
    return {};
  const char *p = static_cast<const char *>(
      mcla::kernel::GuestMemoryHeap::Instance().Translate(s->Buffer.ptr));
  return p ? std::string(p, s->Length.get()) : std::string{};
}

static std::string SymlinkRoot(std::string path) {
  path = LowerAscii(path);
  if (path.rfind("\\??\\", 0) == 0)
    path = path.substr(4);
  while (!path.empty() && (path.back() == ':' || path.back() == '\\'))
    path.pop_back();
  return path;
}

uint32_t ObCreateSymbolicLink(XANSI_STRING *pathPtr, XANSI_STRING *targetPtr) {
  const std::string path = ReadXAnsi(pathPtr), target = ReadXAnsi(targetPtr);
  const std::string root = SymlinkRoot(path), t = LowerAscii(target);
  constexpr const char *kCacheDev = "\\device\\harddisk0\\cache";
  uint32_t status = 0xC0000001u;
  if (!root.empty() && t.rfind(kCacheDev, 0) == 0 && t.size() > strlen(kCacheDev)) {
    const std::filesystem::path dir =
        McContentStoreDir() / ("cache" + std::string(1, t[strlen(kCacheDev)]) + "_fs");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!ec) {
      McContentUnmount(root);
      status = McContentMount(root, dir) ? 0u : 0xC0000001u;
    }
  }
  MCLA_LOG_INFO("SYMLINK-CREATE path='{}' target='{}' root='{}' -> st={:08X} lr={:08X}",
                path, target, root, status,
                static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  return status;
}

uint32_t ObDeleteSymbolicLink(XANSI_STRING *pathPtr) {
  const std::string path = ReadXAnsi(pathPtr);
  const uint32_t status = McContentUnmount(SymlinkRoot(path)) ? 0u : 0xC0000001u;
  MCLA_LOG_INFO("SYMLINK-DELETE path='{}' -> st={:08X}", path, status);
  return status;
}

uint32_t MmQueryAddressProtect(uint32_t guestAddress) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  if (guestAddress < 4096u) {
    return kXPageNoAccess;
  }

  if (!mem.Translate(guestAddress)) {
    static std::atomic<uint32_t> s_unmapped{0};
    const uint32_t n = s_unmapped.fetch_add(1) + 1;
    if (n <= 20 || (n % 500) == 0)
      MCLA_LOG_WARN("MmQueryAddressProtect: {:08X} is outside the guest window "
                    "-> 0 #{} lr={:08X}",
                    guestAddress, n,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return 0;
  }

  VirtualRegionInfo info;
  if (mem.QueryVirtualRegion(guestAddress, &info)) {
    if (!info.committed) {

      return kXPageNoAccess;
    }
    return kXPageReadWrite;
  }

  static std::atomic<uint32_t> s_flat{0};
  const uint32_t n = s_flat.fetch_add(1) + 1;
  if (n <= 20 || (n % 500) == 0)
    MCLA_LOG_INFO("MmQueryAddressProtect #{} {:08X} -> PAGE_READWRITE from the "
                  "flat window (untracked region) lr={:08X}",
                  n, guestAddress,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  return kXPageReadWrite;
}

uint32_t VdEnableDisableClockGating(uint32_t enabled) {
  (void)enabled;
  return 0u;
}

void KeBugCheck() { __builtin_debugtrap(); }

uint32_t KeLockL2(uint32_t index, uint32_t baseAddress, uint32_t size,
                  uint32_t lockMode, uint32_t flags) {
  (void)index;
  (void)baseAddress;
  (void)size;
  (void)lockMode;
  (void)flags;
  return 0u;
}

uint32_t KeUnlockL2(uint32_t index) {
  (void)index;
  return 0u;
}

bool KeSetEvent(XKEVENT *pEvent, uint32_t Increment, bool Wait) {

  {
    static std::atomic<uint32_t> s_signalLogs{0};
    const uint32_t n = s_signalLogs.fetch_add(1) + 1;
    if (n <= 40 || (n % 2000) == 0) {
      MCLA_LOG_INFO("SIGNAL KeSetEvent obj={:08X} inc={} wait={} lr={:08X}",
                    static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pEvent)),
                    Increment, Wait ? 1 : 0,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  bool result = QueryKernelObject<Event>(*pEvent)->Set();

  NotifyWaitMultipleGeneration();

  return result;
}

bool KeResetEvent(XKEVENT *pEvent) {
  return QueryKernelObject<Event>(*pEvent)->Reset();
}

static uint32_t KeWaitForSingleObjectImpl(XDISPATCHER_HEADER *Object, uint32_t WaitReason,
                               uint32_t WaitMode, bool Alertable,
                               be<int64_t> *Timeout) {

  {
    static std::atomic<uint32_t> s_wcKwfs{0};
    const uint32_t n = s_wcKwfs.fetch_add(1) + 1;
    const uint32_t lr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0;
    const bool hot = lr >= 0x82410000u && lr < 0x82430000u;
    if (hot || n <= 120 || (n % 300) == 0) {
      uint32_t r13 = g_ppcContext ? g_ppcContext->r13.u32 : 0;
      uint32_t objAddr =
          mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(Object);
      uint32_t pc = 0, pcBlk = 0, put = 0, rptrWb = 0, gpuCtx = 0;
      auto &memC = mcla::kernel::GuestMemoryHeap::Instance();
      if (r13 != 0) {
        if (memC.ReadU32BE(r13 + 256, &pcBlk) && pcBlk != 0)
          (void)memC.ReadU32BE(pcBlk + 88, &pc);
      }
      (void)memC.ReadU32BE(0x82839254u, &gpuCtx);
      if (gpuCtx != 0)
        (void)memC.ReadU32BE(gpuCtx + 10908u, &put);

      rptrWb = 0;
      const uint32_t wbVA = mcla::gpu::CpPrimaryWritebackVA();
      if (wbVA != 0)
        (void)memC.ReadU32BE(wbVA, &rptrWb);

      {
        uint32_t blk = 0, f0 = 0, f4 = 0, f8 = 0, f12 = 0, f16 = 0;
        const uint32_t c13 = g_ppcContext->r13.u32;
        (void)memC.ReadU32BE(c13 + 256u, &blk);
        (void)memC.ReadU32BE(c13 + 0u, &f0);
        (void)memC.ReadU32BE(c13 + 4u, &f4);
        (void)memC.ReadU32BE(c13 + 8u, &f8);
        (void)memC.ReadU32BE(c13 + 12u, &f12);
        (void)memC.ReadU32BE(c13 + 16u, &f16);
        MCLA_LOG_WARN("CAS-SITE #{} lr={:08X} r13={:08X} blk@+100={:08X} "
                      "f0..f3={:08X}/{:08X}/{:08X}/{:08X} tid={:08X} "
                      "obj={:08X} mode={} alertable={}",
                      n, static_cast<uint32_t>(g_ppcContext->lr), c13, blk, f0,
                      f4, f8, f12, GetCurrentThreadId(), objAddr, WaitMode,
                      Alertable ? 1 : 0);
      }
      MCLA_LOG_INFO("WAIT[KWFSO] #{:05}{} tid={:08X} obj@{:08X} reason={} "
                    "to={}ms lr={:08X} put={} rptrWB={:04X} "
                    "wb@{:08X}={:08X} pc={:08X}:{}",
                    n, hot ? "!" : " ", GetCurrentThreadId(), objAddr,
                    WaitReason, GuestTimeoutToMilliseconds(Timeout), lr, put,
                    rptrWb & 0xFFFF, wbVA, rptrWb, pcBlk, pc);
    }
  }

  {
    static std::atomic<uint32_t> s_parkLogs3{0};

    static std::atomic<uint64_t> s_parkPasses3{0};
    const uint64_t t = s_parkPasses3.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t mainId = g_mainGuestThreadId.load();

    if (mainId != 0 && GetCurrentThreadId() == mainId) {
      g_mainParkHandle.store(
          mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(Object),
          std::memory_order_relaxed);
      g_mainParkLr.store(g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u,
                         std::memory_order_relaxed);
      g_mainParkNs.store(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count()),
                         std::memory_order_relaxed);
    }
    if (mainId != 0 && GetCurrentThreadId() == mainId &&
        s_parkLogs3.fetch_add(1) < 200) {
      MCLA_LOG_INFO(
          "[main-park] KeWaitForSingleObject objptr={:08X} reason={} lr={:08X} passes={}",
          static_cast<uint32_t>(reinterpret_cast<uintptr_t>(Object)),
          WaitReason,
          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0), t);
    }
  }
  static const uint32_t s_kwfsoCapMs = [] {
    const char* e = std::getenv("MCLA_KWFSO_MAX_MS");
    return e ? static_cast<uint32_t>(std::atoi(e)) : 1u;
  }();
  const uint32_t timeoutRaw = GuestTimeoutToMilliseconds(Timeout);
  static const bool s_audioUncapped = [] {
    const char* e = std::getenv("MCLA_KWFSO_AUDIO_UNCAPPED");
    return !(e != nullptr && e[0] == '0');
  }();
  const bool audioRequestWait =
      s_audioUncapped && mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(Object) == 0x828CD9ACu;
  const uint32_t timeout =
      (audioRequestWait || s_kwfsoCapMs == 0u || timeoutRaw <= s_kwfsoCapMs) ? timeoutRaw : s_kwfsoCapMs;

  const bool alertable = Alertable || (WaitMode != 0);
  if (alertable) {
    static std::atomic<uint32_t> s_alertableKwfso{0};
    const uint32_t an = s_alertableKwfso.fetch_add(1) + 1;
    if (an <= 40 || (an % 500) == 0)
      MCLA_LOG_INFO("WAIT-ALERTABLE-KWFSO #{} alertable=1 obj={:08X} to={}ms "
                    "lr={:08X} (r5={} r6={}; the host used to read r6 only)",
                    an, mcla::kernel::g_memory.MapVirtual(Object), timeout,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                    WaitMode, Alertable ? 1 : 0);
  }
  if (alertable && HasPendingApc()) {
    const uint32_t delivered = DeliverPendingApcs();
    MCLA_LOG_WARN("APC-WAKE #{} delivered={} obj={:08X} -> STATUS_USER_APC "
                  "(the console returns X_STATUS_USER_APC after the APC ran)",
                  static_cast<uint32_t>(GetCurrentThreadId()), delivered,
                  mcla::kernel::g_memory.MapVirtual(Object));
    return STATUS_USER_APC;
  }

  uint8_t type = Object->Type;

  {
    static std::atomic<uint32_t> s_typeLogs{0};
    const uint32_t n = s_typeLogs.fetch_add(1) + 1;
    if (n <= 60 || (n % 5000) == 0) {

      MCLA_LOG_INFO("TYPE-CENSUS[KWFSO] #{:04} objptr={:08X} type={:02X} timeout_ms={} lr={:08X}",
                    n,
                    static_cast<uint32_t>(reinterpret_cast<uintptr_t>(Object)),
                    type, timeout,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  uint32_t waitStatus = STATUS_TIMEOUT;

  bool resolvedByIdentity = false;

  const uint32_t keCntHandle =
      mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(Object);
  auto keCntWait = [&](KernelObject *o, const char *tag) {
    uint32_t c = 0, mx = 0, w = 0;
    SemCntSnapshot(o, &c, &mx, &w);
    if (c == 0)
      g_semCntBlocked.fetch_add(1, std::memory_order_relaxed);
    g_semCntWaits.fetch_add(1, std::memory_order_relaxed);
    return SemCntRow(tag, keCntHandle, o, c, mx, w, timeout,
                     static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                     false);
  };
  if (KernelObject *canonical = LookupKernelObjectByDispatcher(*Object)) {
    if (auto *sem = SafeDynamicCast<Semaphore>(canonical)) {
      const bool kePrinted = keCntWait(sem, "KE-WAIT");
      waitStatus = sem->Wait(timeout);
      {
        uint32_t c = 0, mx = 0, w = 0;
        SemCntSnapshot(sem, &c, &mx, &w);
        SemCntRow("KE-RETURNED", keCntHandle, sem, c, mx, w, waitStatus,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                  kePrinted || g_semWaitBlocked);
      }
      resolvedByIdentity = true;
    } else if (auto *ev = SafeDynamicCast<Event>(canonical)) {
      waitStatus = ev->Wait(timeout);
      resolvedByIdentity = true;
    }
    static std::atomic<uint64_t> s_identityWaits{0};
    const uint64_t iw = s_identityWaits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (iw <= 8 || (iw % 4096u) == 0u) {
      MCLA_LOG_INFO("KEWAIT-IDENTITY #{:05} obj={:08X} type={:02X} "
                    "canonical={} (the guest-visible Type byte did NOT pick "
                    "the object)",
                    iw, mcla::kernel::g_memory.MapVirtual(Object), type,
                    resolvedByIdentity ? "hit" : "other-class");
    }
  }

  if (!resolvedByIdentity) {
  switch (type) {
  case 0:
  case 1: {

    Semaphore *sem = TryQueryKernelObject<Semaphore>(*Object);

    static std::atomic<uint64_t> s_resolveHit{0};
    static std::atomic<uint64_t> s_resolveMiss{0};
    if (sem) {
      s_resolveHit.fetch_add(1, std::memory_order_relaxed);
    } else {
      s_resolveMiss.fetch_add(1, std::memory_order_relaxed);
    }
    {
      const uint64_t h = s_resolveHit.load(std::memory_order_relaxed);
      const uint64_t m = s_resolveMiss.load(std::memory_order_relaxed);
      const uint64_t t = h + m;
      if (t <= 8 || (t % 4096u) == 0u) {
        MCLA_LOG_INFO("KEWAIT-RESOLVE hits={} misses={} total={} (hits take "
                      "sem->Wait, misses take fallback(event); total must "
                      "equal WAIT calls or the dispatch model is wrong)",
                      h, m, t);
      }
    }
    if (sem) {
      const bool kePrinted = keCntWait(sem, "KE-WAIT");
      waitStatus = sem->Wait(timeout);
      {
        uint32_t c = 0, mx = 0, w = 0;
        SemCntSnapshot(sem, &c, &mx, &w);
        SemCntRow("KE-RETURNED", keCntHandle, sem, c, mx, w, waitStatus,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                  kePrinted || g_semWaitBlocked);
      }
    } else {

      static std::atomic<uint64_t> s_semaFallback{0};
      const uint64_t fb =
          s_semaFallback.fetch_add(1, std::memory_order_relaxed) + 1;
      if (fb <= 8 || (fb % 4096u) == 0u) {
        MCLA_LOG_INFO("SEMA-FALLBACK-SUM fallback={} (map-miss event branch; "
                      "SEMA-wait/release rows cover the map-hit branch only)",
                      fb);
      }
      Event *ev = QueryKernelObject<Event>(*Object);
      waitStatus = ev->Wait(timeout);
    }
    break;
  }

  case 5: {

    static std::atomic<uint64_t> s_semaType5{0};
    const uint64_t t5 =
        s_semaType5.fetch_add(1, std::memory_order_relaxed) + 1;
    if (t5 <= 8 || (t5 % 4096u) == 0u) {
      MCLA_LOG_INFO("SEMA-TYPE5-SUM type5={} (direct-semaphore branch; "
                    "with FALLBACK-SUM and SEMA-wait/release this partitions "
                    "the wait stream)",
                    t5);
    }
    Semaphore *sem = QueryKernelObject<Semaphore>(*Object);
    const bool kePrinted = keCntWait(sem, "KE-WAIT");
    waitStatus = sem->Wait(timeout);
    {
      uint32_t c = 0, mx = 0, w = 0;
      SemCntSnapshot(sem, &c, &mx, &w);
      SemCntRow("KE-RETURNED", keCntHandle, sem, c, mx, w, waitStatus,
                static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                kePrinted || g_semWaitBlocked);
    }
    break;
  }

  default: {
    static std::atomic<uint32_t> s_typeCensus{};
    const uint32_t n = s_typeCensus.fetch_add(1) + 1;
    if (n <= 20 || (n % 500) == 0) {
      uint32_t objAddr =
          mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(Object);
      MCLA_LOG_WARN("KWFSO unknown-type #{:04} obj={:08X} type={:02X} "

                    "timeout_ms={} lr={:08X}",
                    n, objAddr, type, timeout,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
    return STATUS_TIMEOUT;
  }
  }
  }
  {
    static std::atomic<uint32_t> s_wcKwfsR{0};
    const uint32_t n = s_wcKwfsR.fetch_add(1) + 1;
    const uint32_t lr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0;
    if ((lr >= 0x82410000u && lr < 0x82430000u) || n <= 120 || (n % 300) == 0) {
      MCLA_LOG_INFO("WAKE[KWFSO] #{:05}{} tid={:08X} status={:08X} lr={:08X}",
                    n, (lr >= 0x82410000u && lr < 0x82430000u) ? "!" : " ",
                    GetCurrentThreadId(), waitStatus, lr);
    }
  }
  return waitStatus;
}

static std::vector<size_t> g_tlsFreeIndices;
static size_t g_tlsNextIndex = 0;
static Mutex g_tlsAllocationMutex;

static uint32_t &KeTlsGetValueRef(size_t index) {

  thread_local std::vector<uint32_t> s_tlsValues;

  if (s_tlsValues.size() <= index) {
    s_tlsValues.resize(index + 1, 0);
  }

  return s_tlsValues[index];
}

uint32_t KeTlsGetValue(uint32_t dwTlsIndex) {
  return KeTlsGetValueRef(dwTlsIndex);
}

uint32_t KeTlsSetValue(uint32_t dwTlsIndex, uint32_t lpTlsValue) {
  KeTlsGetValueRef(dwTlsIndex) = lpTlsValue;
  return TRUE;
}

uint32_t KeTlsAlloc() {
  std::lock_guard<Mutex> lock(g_tlsAllocationMutex);
  if (!g_tlsFreeIndices.empty()) {
    size_t index = g_tlsFreeIndices.back();
    g_tlsFreeIndices.pop_back();
    return index;
  }

  return g_tlsNextIndex++;
}

uint32_t KeTlsFree(uint32_t dwTlsIndex) {
  std::lock_guard<Mutex> lock(g_tlsAllocationMutex);
  g_tlsFreeIndices.push_back(dwTlsIndex);
  return TRUE;
}

uint32_t XMsgInProcessCall(uint32_t app, uint32_t message, be<uint32_t> *param1,
                           be<uint32_t> *param2) {

  if (message == 0x7001B && param1) {
    auto &m = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t controllerPtr = param1[1].get(), lockedPtr = param1[2].get();
    if (controllerPtr) (void)m.WriteU32BE(controllerPtr, 0);
    if (lockedPtr) (void)m.WriteU32BE(lockedPtr, 0);
  }

  return 0;
}

uint32_t XamUserReadProfileSettings(uint32_t titleId, uint32_t userIndex,
                                    uint32_t xuidCount, be<uint64_t> *xuids,
                                    uint32_t settingCount,
                                    be<uint32_t> *settingIds,
                                    be<uint32_t> *bufferSize, void *buffer,
                                    XXOVERLAPPED *overlapped) {
  const uint64_t n = g_xamSynthProfileSettings.attempts.fetch_add(
                         1, std::memory_order_relaxed) +
                     1;
  (void)titleId;

  if (settingCount < 1u || settingCount > 32u || !bufferSize) {
    g_xamSynthProfileSettings.refusals.fetch_add(1, std::memory_order_relaxed);
    return 0x00000057u;
  }

  const uint32_t effXuidCount = (xuids && xuidCount > 0u) ? 1u : 1u;
  uint32_t neededHeaderSize = 8u + settingCount * 40u * effXuidCount;
  uint32_t neededDataSize = 0u;
  for (uint32_t i = 0; i < settingCount; ++i) {
    const uint32_t sid = settingIds ? settingIds[i].get() : 0u;
    const uint32_t type = (sid >> 28) & 0xFu;
    const uint32_t sz = (sid >> 16) & 0xFFFu;
    if (type == 4u || type == 6u) {
      neededDataSize += sz;
    }
  }
  neededDataSize *= effXuidCount;
  const uint32_t neededSize = neededHeaderSize + neededDataSize;

  const uint32_t declaredSize = bufferSize->get();
  if (!buffer || declaredSize < neededSize) {
    if (declaredSize == 0u) {
      *bufferSize = neededSize;
    }
    g_xamSynthProfileSettings.refusals.fetch_add(1, std::memory_order_relaxed);
    XamSynthEmit("XamUserReadProfileSettings", g_xamSynthProfileSettings, n,
                 "insufficient buffer query -> X_ERROR_INSUFFICIENT_BUFFER (0x7A).");
    return 0x0000007Au;
  }

  std::memset(buffer, 0, declaredSize);

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t bufVa = mem.MapVirtual(buffer);
  if (bufVa != 0u && mem.IsValid(bufVa, neededHeaderSize)) {
    const uint32_t settingsVa = bufVa + 8u;

    (void)mem.WriteU32BE(bufVa + 0u, settingCount);
    (void)mem.WriteU32BE(bufVa + 4u, settingsVa);
    for (uint32_t i = 0; i < settingCount; ++i) {
      const uint32_t entryVa = settingsVa + i * 40u;
      const uint32_t sid = settingIds ? settingIds[i].get() : 0u;
      (void)mem.WriteU32BE(entryVa + 0u, 0u);
      if (xuids) {
        (void)mem.WriteU64BE(entryVa + 8u, xuids[0].get());
      } else {
        (void)mem.WriteU32BE(entryVa + 8u, userIndex);
      }
      (void)mem.WriteU32BE(entryVa + 16u, sid);
    }
  }

  XamSynthEmit("XamUserReadProfileSettings", g_xamSynthProfileSettings, n,
               "filled BE XUSER_READ_PROFILE_SETTING_RESULT (source=0); overlapped completed.");

  if (overlapped) {
    McCompleteXamOverlapped(overlapped, 0u, 0u);
    return 0x000003E5u;
  }
  return 0u;
}

uint32_t NetDll_WSAStartup(uint32_t dllSelector, uint16_t versionRequested,
                           void *wsaData) {

  const uint16_t reportedVersion = static_cast<uint16_t>(versionRequested);
  constexpr uint16_t kHighVersion = 0x0202;
  (void)dllSelector;

  if (wsaData) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t base = mem.MapVirtual(wsaData);
    if (base != 0) {
      (void)mem.WriteU16BE(base + 0,
                           reportedVersion);
      (void)mem.WriteU16BE(base + 2, kHighVersion);

      const char description[] = "MCLA native recomp winsock 2.2";
      (void)mem.WriteBytes(base + 4, description, sizeof(description));
      const char systemStatus[] = "Running";
      (void)mem.WriteBytes(base + 261, systemStatus, sizeof(systemStatus));

      (void)mem.WriteU16BE(base + 390, 1024);
      (void)mem.WriteU16BE(base + 392, 64);
      (void)mem.WriteU32BE(base + 396, 0);
    }
  }
  return 0;
}

namespace {

constexpr uint32_t kWsaENotSock = 0x2736u;
constexpr uint32_t kSocketError = 0xFFFFFFFFu;

std::atomic<uint64_t> g_netSeen{0};
std::atomic<uint64_t> g_netRefused{0};

inline uint64_t NetCensus(const char *op) {
  const uint64_t seen = g_netSeen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (seen <= 8 || (seen % 200) == 0) {
    const uint32_t glr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    MCLA_LOG_WARN("NET-REFUSE #{} op={} -> SOCKET_ERROR, WSAENOTSOCK(0x2736) "
                  "set for the guest; no socket, no bytes moved "
                  "(seen={} refused={}) glr={:08X}",
                  seen, op, seen,
                  g_netRefused.load(std::memory_order_relaxed), glr);
  }
  return seen;
}

inline uint32_t NetRefuse(const char *op) {
  NetCensus(op);
  g_netRefused.fetch_add(1, std::memory_order_relaxed);

  mcla::kernel::netport::SetLastError(kWsaENotSock);
  return kSocketError;
}
}

uint32_t NetDll_WSACleanup(uint32_t dllSelector) {
  (void)dllSelector;

  NetCensus("WSACleanup");
  return 0;
}

uint32_t NetDll_socket(uint32_t dllSelector, int af, int type, int protocol) {
  (void)dllSelector;
  (void)af;
  (void)type;
  (void)protocol;

  return NetRefuse("socket");
}

uint32_t NetDll_closesocket(uint32_t dllSelector, uint32_t s) {
  (void)dllSelector;
  (void)s;

  return NetRefuse("closesocket");
}

uint32_t NetDll_setsockopt(uint32_t dllSelector, uint32_t s, int level,
                           int optname, const char *optval, int optlen) {
  (void)dllSelector;
  (void)s;
  (void)level;
  (void)optname;
  (void)optval;
  (void)optlen;

  return NetRefuse("setsockopt");
}

uint32_t NetDll_bind(uint32_t dllSelector, uint32_t s, void *addr, int namelen) {
  (void)dllSelector;
  (void)s;
  (void)addr;
  (void)namelen;

  return NetRefuse("bind");
}

uint32_t NetDll_connect(uint32_t dllSelector, uint32_t s, void *addr,
                        int namelen) {
  (void)dllSelector;
  (void)s;
  (void)addr;
  (void)namelen;

  return NetRefuse("connect");
}

uint32_t NetDll_listen(uint32_t dllSelector, uint32_t s, int backlog) {
  (void)dllSelector;
  (void)s;
  (void)backlog;

  return NetRefuse("listen");
}

uint32_t NetDll_accept(uint32_t dllSelector, uint32_t s, void *addr,
                       int *addrlen) {
  (void)dllSelector;
  (void)s;
  (void)addr;
  (void)addrlen;

  return NetRefuse("accept");
}

uint32_t NetDll_select(uint32_t dllSelector, int nfds, void *readfds,
                       void *writefds, void *exceptfds, void *timeout) {
  (void)dllSelector;
  (void)nfds;
  (void)readfds;
  (void)writefds;
  (void)exceptfds;
  (void)timeout;

  return NetRefuse("select");
}

uint32_t NetDll_recv(uint32_t dllSelector, uint32_t s, void *buf, int len,
                     int flags) {
  (void)dllSelector;
  (void)s;
  (void)buf;
  (void)len;
  (void)flags;

  return NetRefuse("recv");
}

uint32_t NetDll_send(uint32_t dllSelector, uint32_t s, const void *buf, int len,
                     int flags) {
  (void)dllSelector;
  (void)s;
  (void)buf;
  (void)len;
  (void)flags;

  return NetRefuse("send");
}

PPC_FUNC(__imp__NetDll_inet_addr) {
  FN_FIRE("imports:__imp__NetDll_inet_addr");

  ctx.r3.u32 = 0xFFFFFFFF;
}

PPC_FUNC(__imp__NetDll___WSAFDIsSet) {
  FN_FIRE("imports:__imp__NetDll___WSAFDIsSet");

  ctx.r3.u32 = 0;
}

uint32_t XMsgStartIORequestEx(uint32_t app, uint32_t message, XXOVERLAPPED *overlapped, uint32_t buffer,
                              uint32_t bufferLength, void *unknown) {
  (void)buffer;
  (void)bufferLength;
  (void)unknown;
  const bool handled = app == 0xFA && message == 0x7001A;
  const uint32_t result = handled ? 0u : 0x80070057u;
  MCLA_LOG_WARN("XMSG-IO app={:08X} msg={:08X} ovl={} -> {:08X} lr={:08X}", app, message, overlapped ? 1 : 0,
                result, static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  if (overlapped) {
    McCompleteXamOverlapped(overlapped, result, 0);
    return 0x000003E5u;
  }
  return result;
}

uint32_t XexGetModuleHandle(uint32_t moduleName, be<uint32_t> *handle) {
  EnsureXboxkrnlRuntimeInit();
  if (handle) {
    handle->set(0);
  }
  if (!moduleName) {

    if (handle) {
      handle->set(kXexExecutableModuleHandle);
    }
    return 0;
  }

  char name[64] = {};
  if (!GuestReadCString(moduleName, name, sizeof(name))) {

    return 0xC0000225;
  }

  const mcla::kernel::XexConsoleModule *module =
      XexFindConsoleModuleByName(name);
  if (!module) {

    return 0xC0000225;
  }

  if (handle) {
    const uint32_t index = static_cast<uint32_t>(
        module - mcla::kernel::kXexConsoleModules);
    handle->set(kXexSystemModuleHandleBase + index);
  }
  return 0;
}

bool RtlTryEnterCriticalSection(XRTL_CRITICAL_SECTION *cs) {
  uint32_t thisThread = g_ppcContext->r13.u32;
  assert(thisThread != NULL);

  std::atomic_ref owningThread(cs->OwningThread);

  uint32_t previousOwner = 0;

  if (owningThread.compare_exchange_weak(previousOwner, thisThread) ||
      previousOwner == thisThread) {
    cs->RecursionCount = cs->RecursionCount + 1; cs->LockCount = cs->RecursionCount - 1;
    return true;
  }

  return false;
}

void RtlInitializeCriticalSectionAndSpinCount(XRTL_CRITICAL_SECTION *cs,
                                              uint32_t spinCount) {
  cs->Header.Absolute = (spinCount + 255) >> 8;
  cs->LockCount = -1;
  cs->RecursionCount = 0;
  cs->OwningThread = 0;

  cs->Header.Lock = 0xFFFFFFFFu;
}

void XeKeysGetKey() {

  if (g_ppcContext) {
    uint32_t keyType = g_ppcContext->r3.u32;
    uint32_t output = g_ppcContext->r4.u32;
    uint32_t outputSize = g_ppcContext->r5.u32;
    if (output && outputSize >= 0x140) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      uint8_t cert[0x140] = {};

      *reinterpret_cast<uint32_t *>(&cert[0]) = __builtin_bswap32(keyType);

      *reinterpret_cast<uint32_t *>(&cert[4]) = __builtin_bswap32(0x138);

      *reinterpret_cast<uint32_t *>(&cert[8]) = __builtin_bswap32(0x10001);

      uint32_t readSize = (std::min)(outputSize, 0x140u);
      (void)mem.WriteBytes(output, cert, readSize);
    }
  }
}

namespace {

class FipsSha1 {
public:
  FipsSha1() = default;

  void Update(const uint8_t *data, size_t len) {
    if (!data || len == 0)
      return;
    totalBytes_ += len;
    size_t off = 0;
    if (bufLen_ > 0) {
      const size_t take = std::min(len, size_t(64) - bufLen_);
      std::memcpy(buf_ + bufLen_, data, take);
      bufLen_ += take;
      off += take;
      if (bufLen_ == 64) {
        Transform(buf_);
        bufLen_ = 0;
      }
    }
    while (off + 64 <= len) {
      Transform(data + off);
      off += 64;
    }
    if (off < len) {
      bufLen_ = len - off;
      std::memcpy(buf_, data + off, bufLen_);
    }
  }

  void Finalize(uint8_t digest[20]) {
    const uint64_t totalBits = totalBytes_ * 8ull;
    const uint8_t pad = 0x80u;
    Update(&pad, 1);
    const uint8_t zero = 0x00u;
    while (bufLen_ != 56) {
      Update(&zero, 1);
    }
    uint8_t lenBe[8] = {};
    for (int i = 0; i < 8; ++i) {
      lenBe[i] = static_cast<uint8_t>((totalBits >> ((7 - i) * 8)) & 0xFFu);
    }

    std::memcpy(buf_ + 56, lenBe, 8);
    Transform(buf_);
    for (int i = 0; i < 5; ++i) {
      digest[i * 4 + 0] = static_cast<uint8_t>((h_[i] >> 24) & 0xFFu);
      digest[i * 4 + 1] = static_cast<uint8_t>((h_[i] >> 16) & 0xFFu);
      digest[i * 4 + 2] = static_cast<uint8_t>((h_[i] >> 8) & 0xFFu);
      digest[i * 4 + 3] = static_cast<uint8_t>(h_[i] & 0xFFu);
    }
  }

private:
  void Transform(const uint8_t blk[64]) {
    uint32_t w[80] = {};
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(blk[i * 4 + 0]) << 24) |
             (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
             static_cast<uint32_t>(blk[i * 4 + 3]);
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = h_[0];
    uint32_t b = h_[1];
    uint32_t c = h_[2];
    uint32_t d = h_[3];
    uint32_t e = h_[4];

    for (int i = 0; i < 80; ++i) {
      uint32_t f = 0;
      uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const uint32_t temp = std::rotl(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = std::rotl(b, 30);
      b = a;
      a = temp;
    }

    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
  }

  uint32_t h_[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u,
                    0xC3D2E1F0u};
  uint64_t totalBytes_ = 0;
  uint8_t buf_[64] = {};
  size_t bufLen_ = 0;
};

}

uint32_t XeCryptBnQwBeSigVerify(uint32_t sigPtr, uint32_t hashPtr,
                                uint32_t hashLen, uint32_t keyPtr) {
  (void)sigPtr;
  (void)hashPtr;
  (void)hashLen;
  (void)keyPtr;
  return 1u;
}

uint32_t XeCryptSha(uint32_t input1Ptr, uint32_t input1Size,
                    uint32_t input2Ptr, uint32_t input2Size,
                    uint32_t input3Ptr, uint32_t input3Size,
                    uint32_t outputPtr, uint32_t outputSize) {
  auto &gmem = mcla::kernel::g_memory;
  if (!gmem.base)
    return 0u;

  FipsSha1 sha;
  auto feed = [&](uint32_t ptr, uint32_t sz) {
    if (ptr != 0 && sz > 0 &&
        static_cast<uint64_t>(ptr) + sz <= gmem.size) {
      sha.Update(static_cast<const uint8_t *>(gmem.Translate(ptr)), sz);
    }
  };
  feed(input1Ptr, input1Size);
  feed(input2Ptr, input2Size);
  feed(input3Ptr, input3Size);

  uint8_t digest[20] = {};
  sha.Finalize(digest);

  const uint32_t writeLen = std::min<uint32_t>(20u, outputSize);
  if (outputPtr != 0 && writeLen > 0 &&
      static_cast<uint64_t>(outputPtr) + writeLen <= gmem.size) {
    std::memcpy(gmem.Translate(outputPtr), digest, writeLen);
  }
  return 0u;
}

uint32_t XeCryptRotSumSha(uint32_t in1Ptr, uint32_t in1QwCount,
                          uint32_t in2Ptr, uint32_t in2QwCount,
                          uint32_t outputPtr, uint32_t outputSize) {
  auto &gmem = mcla::kernel::g_memory;
  if (!gmem.base)
    return 0u;

  FipsSha1 sha;
  auto feedQw = [&](uint32_t ptr, uint32_t qws) {
    const uint64_t bytes = static_cast<uint64_t>(qws) * 8ull;
    if (ptr != 0 && bytes > 0 && static_cast<uint64_t>(ptr) + bytes <= gmem.size) {
      sha.Update(static_cast<const uint8_t *>(gmem.Translate(ptr)),
                 static_cast<size_t>(bytes));
    }
  };
  feedQw(in1Ptr, in1QwCount);
  feedQw(in2Ptr, in2QwCount);

  uint8_t digest[20] = {};
  sha.Finalize(digest);
  const uint32_t writeLen =
      outputSize ? std::min<uint32_t>(20u, outputSize) : 20u;
  if (outputPtr != 0 && static_cast<uint64_t>(outputPtr) + writeLen <= gmem.size) {
    std::memcpy(gmem.Translate(outputPtr), digest, writeLen);
  }
  return 0u;
}

void KeEnableFpuExceptions(uint32_t enabled) { (void)enabled; }

void RtlUnwind_x() {}

void RtlCaptureContext_x() {}

struct XFileNetworkOpenInformation {
  be<uint64_t> CreationTime;
  be<uint64_t> LastAccessTime;
  be<uint64_t> LastWriteTime;
  be<uint64_t> ChangeTime;
  be<uint64_t> AllocationSize;
  be<uint64_t> EndOfFile;
  be<uint32_t> Attributes;
  be<uint32_t> Pad;
};
static_assert(sizeof(XFileNetworkOpenInformation) == 56,
              "the guest reads 56 bytes of out-buffer (out+0 .. out+55)");

uint32_t NtQueryFullAttributesFile(XOBJECT_ATTRIBUTES *objAttribs,
                                   XFileNetworkOpenInformation *fileInfo) {
  if (!objAttribs || !fileInfo) {

    return 0xC000000D;
  }

  XANSI_STRING *name = objAttribs->Name.get();
  if (!name || !name->Buffer.get()) {

    return 0xC0000033;
  }

  char guestPath[260] = {};
  uint16_t length = name->Length.get();
  if (length >= sizeof(guestPath)) {
    length = static_cast<uint16_t>(sizeof(guestPath) - 1);
  }
  const char *source = name->Buffer.get();
  std::memcpy(guestPath, source, length);
  guestPath[length] = '\0';

  const std::string virtualPath = mcla::vfs::GuestPathToVirtual(guestPath);

  static std::atomic<uint32_t> s_census{0};
  const uint32_t n = s_census.fetch_add(1, std::memory_order_relaxed) + 1;
  const bool print = (n <= 20) || ((n % 100) == 0);

  mcla::vfs::RpfVirtualFileSystem &vfs =
      mcla::vfs::RpfVirtualFileSystem::Instance();
  if (!vfs.Exists(virtualPath)) {
    if (print) {
      MCLA_LOG_WARN("NQFA #{} lr={:08X} '{}' -> virtual '{}' NOT FOUND "
                    "(0xC000000F X_STATUS_NO_SUCH_FILE)",
                    n, static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u),
                    guestPath, virtualPath);
    }

    return 0xC000000F;
  }

  const bool isDirectory = vfs.IsDirectory(virtualPath);
  const uint64_t endOfFile = vfs.GetFileSize(virtualPath);

  fileInfo->CreationTime.set(0);
  fileInfo->LastAccessTime.set(0);
  fileInfo->LastWriteTime.set(0);
  fileInfo->ChangeTime.set(0);
  fileInfo->AllocationSize.set(endOfFile);
  fileInfo->EndOfFile.set(endOfFile);
  fileInfo->Attributes.set(isDirectory ? kFileAttributeDirectory
                                       : kFileAttributeNormal);
  fileInfo->Pad.set(0);

  if (print) {
    MCLA_LOG_INFO("NQFA #{} lr={:08X} '{}' -> virtual '{}' dir={} size={} "
                  "attrs=0x{:X} (0xC0000000 STATUS_SUCCESS)",
                  n, static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u),
                  guestPath, virtualPath, isDirectory, endOfFile,
                  isDirectory ? kFileAttributeDirectory : kFileAttributeNormal);
  }
  return STATUS_SUCCESS;
}

uint32_t RtlMultiByteToUnicodeN(be<uint16_t> *UnicodeString,
                                uint32_t MaxBytesInUnicodeString,
                                be<uint32_t> *BytesInUnicodeString,
                                const char *MultiByteString,
                                uint32_t BytesInMultiByteString) {
  uint32_t length =
      std::min(MaxBytesInUnicodeString / 2, BytesInMultiByteString);

  be<uint16_t> *dest = UnicodeString;
  if (!dest)
    return STATUS_FAIL_CHECK;

  for (size_t i = 0; i < length; i++) {
    dest[i].set(static_cast<uint16_t>(MultiByteString[i]));
  }

  if (BytesInUnicodeString != nullptr)
    BytesInUnicodeString->set(length * 2);

  return STATUS_SUCCESS;
}

void DbgBreakPoint() {
  MCLA_LOG_DEBUG("DbgBreakPoint hit lr={:08X}",
                 static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u));
}

static std::unordered_map<uint32_t, uint32_t> s_allocSizeMap;

static std::unordered_map<uint32_t, uint32_t> s_allocLrMap;
static std::mutex s_allocSizeMutex;

uint32_t MmQueryAllocationSize(uint32_t guestAddress) {

  std::lock_guard<std::mutex> lock(s_allocSizeMutex);
  auto it = s_allocSizeMap.find(guestAddress);
  if (it != s_allocSizeMap.end()) {

    static const bool s_q = [] { const char* e = std::getenv("MCLA_TEMP_MEMSEM_QSIZE"); return !(e && e[0] == '0'); }();
    return s_q ? ((it->second + 0xFFFu) & ~0xFFFu) : it->second;
  }

  if (guestAddress != 0) {
    void *hostPtr =
        mcla::kernel::GuestMemoryHeap::Instance().Translate(guestAddress);
    if (hostPtr) {
      size_t size = g_userHeap.Size(hostPtr);
      if (size > 0 && size < 0x1000000)
        return static_cast<uint32_t>(size);
    }
  }

  return 0x1000;
}

void MmTrackAllocationSize(uint32_t guestAddress, uint32_t size) {
  const uint32_t lr =
      GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0;
  std::lock_guard<std::mutex> lock(s_allocSizeMutex);
  s_allocSizeMap[guestAddress] = size;
  s_allocLrMap[guestAddress] = lr;
}

namespace mcla::kernel {
bool MclaPhysRangeEverAllocated(uint32_t addr) {
  std::lock_guard<std::mutex> lock(s_allocSizeMutex);
  for (const auto &kv : s_allocSizeMap) {
    if (addr - kv.first < kv.second)
      return true;
  }
  return false;
}

bool MclaPhysNearestAllocBelow(uint32_t addr, uint32_t *outBase,
                               uint32_t *outSize) {
  std::lock_guard<std::mutex> lock(s_allocSizeMutex);
  const auto *best = static_cast<const std::pair<const uint32_t, uint32_t> *>(nullptr);
  for (const auto &kv : s_allocSizeMap) {
    if (kv.first <= addr && (best == nullptr || kv.first > best->first))
      best = &kv;
  }
  if (best == nullptr)
    return false;
  if (outBase)
    *outBase = best->first;
  if (outSize)
    *outSize = best->second;
  return true;
}

bool MclaPhysAllocInfo(uint32_t addr, uint32_t *outBase, uint32_t *outSize,
                       uint32_t *outLr, bool *outExact) {
  std::lock_guard<std::mutex> lock(s_allocSizeMutex);
  const std::pair<const uint32_t, uint32_t> *best = nullptr;
  bool exact = false;
  for (const auto &kv : s_allocSizeMap) {
    if (addr - kv.first < kv.second) {
      best = &kv;
      exact = true;
      break;
    }
    if (kv.first <= addr && (best == nullptr || kv.first > best->first))
      best = &kv;
  }
  if (best == nullptr)
    return false;
  if (outBase)
    *outBase = best->first;
  if (outSize)
    *outSize = best->second;
  if (outExact)
    *outExact = exact;
  if (outLr) {
    const auto it = s_allocLrMap.find(best->first);
    *outLr = (it != s_allocLrMap.end()) ? it->second : 0u;
  }
  return true;
}
}

uint32_t NtClearEvent(uint32_t handle, uint32_t *previousState) {
  if (auto *id = LookupIdentityKernelObject(handle)) {
    if (auto *evt = static_cast<Event *>(id)) {
      evt->Reset();
      if (previousState) *previousState = 0;
      return 0;
    }
  }
  if (IsKernelObject(handle)) {
    void *raw = mcla::kernel::GuestMemoryHeap::Instance().Translate(handle);
    if (raw) {
      auto *hdr = reinterpret_cast<XDISPATCHER_HEADER *>(raw);
      if (auto *evt = TryQueryKernelObject<Event>(*hdr)) {
        evt->Reset();
        if (previousState) *previousState = 0;
        return 0;
      }
    }
  }
  return STATUS_INVALID_HANDLE;
}

uint32_t NtResumeThread(uint32_t hThread, uint32_t *suspendCount) {
  static const bool s_traceResume = std::getenv("MCLA_TRACE_RESUME") != nullptr;
  if (auto* obj = GetKernelObject(hThread)) {
    if (auto* th = SafeDynamicCast<GuestThreadHandle>(obj)) {
      assert(th != GetKernelObject(CURRENT_THREAD_HANDLE));
      if (s_traceResume)
        MCLA_LOG_WARN("RESUME-TRACE Nt handle={:08X} start={:08X} was_suspended={} lr={:08X}",
                      hThread, th->params.function, th->suspended.load() ? 1 : 0,
                      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));

      th->suspended = false;
      th->suspended.notify_all();

      return S_OK;
    }
    if (s_traceResume)
      MCLA_LOG_WARN("RESUME-TRACE Nt handle={:08X} resolved to a NON-THREAD object (destroyed)", hThread);
    DestroyKernelObject(obj);
  }
  if (s_traceResume)
    MCLA_LOG_WARN("RESUME-TRACE Nt handle={:08X} UNRESOLVED -> STATUS_INVALID_HANDLE", hThread);
  return STATUS_INVALID_HANDLE;
}

uint32_t NtSetEvent(uint32_t handle, uint32_t *previousState) {

  if (auto *id = LookupIdentityKernelObject(handle)) {
    if (auto *evt = SafeDynamicCast<Event>(id)) {
      evt->Set();
      NotifyWaitMultipleGeneration();
      if (previousState) *previousState = 0;
      return 0;
    }
  }
  if (IsKernelObject(handle)) {
    void *raw = mcla::kernel::GuestMemoryHeap::Instance().Translate(handle);
    if (raw) {
      auto *hdr = reinterpret_cast<XDISPATCHER_HEADER *>(raw);
      if (auto *evt = TryQueryKernelObject<Event>(*hdr)) {
        evt->Set();
        NotifyWaitMultipleGeneration();
        if (previousState) *previousState = 0;
        return 0;
      }
      if (g_userHeap.IsPhysicalArenaPtr(raw)) {
        auto *host = reinterpret_cast<Event *>(raw);
        if (host->IsValid()) {
          host->Set();
          NotifyWaitMultipleGeneration();
          if (previousState) *previousState = 0;
          return 0;
        }
      }
    }
  }
  return STATUS_INVALID_HANDLE;
}

uint32_t NtCreateSemaphore(be<uint32_t> *Handle,
                           XOBJECT_ATTRIBUTES *ObjectAttributes,
                           uint32_t InitialCount, uint32_t MaximumCount) {

  const uint32_t semHandle =
      CreateRegisteredKernelObject<Semaphore>(5, InitialCount, MaximumCount);
  Handle->set(semHandle);
  if (semHandle == GUEST_INVALID_HANDLE_VALUE)
  {
    static std::atomic<uint32_t> s_semaOom{0};
    const uint32_t n = s_semaOom.fetch_add(1) + 1;
    if (n <= 16 || (n % 4096) == 0)
      MCLA_LOG_ERROR("SEMA-OOM #{} init={} max={} lr={:08X} tid={} (physical "
                     "pool exhausted -> STATUS_NO_MEMORY, no AV)",
                     n, InitialCount, MaximumCount,
                     static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0),
                     GetCurrentThreadId());
    return STATUS_NO_MEMORY;
  }

  {
    static std::atomic<uint32_t> s_semaCreates{0};
    const uint32_t n = s_semaCreates.fetch_add(1) + 1;
    if (n <= 100) {
      MCLA_LOG_INFO("SEMA-CREATE #{} h={:08X} init={} max={} lr={:08X}", n,
                    static_cast<uint32_t>(*Handle), InitialCount, MaximumCount,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }

    mcla::boot::RegisterCountingSema(static_cast<uint32_t>(*Handle), InitialCount);
  }

  SemCntSelfTest();
  return STATUS_SUCCESS;
}

static bool SafeSemaphoreRelease(Semaphore *sem, uint32_t count, uint32_t *previousCount) {
  if (!sem) return false;
  t_inSafeExcept = true;
  __try {
    sem->Release(count, previousCount);
  } __except (1) {
    t_inSafeExcept = false;
    return false;
  }
  t_inSafeExcept = false;
  NotifyWaitMultipleGeneration();
  return true;
}

uint32_t NtReleaseSemaphore(XKSEMAPHORE *Handle, uint32_t ReleaseCount,
                            be<int32_t> *PreviousCount) {
  if (Handle == nullptr) {
    if (PreviousCount != nullptr)
      *PreviousCount = 0;
    return STATUS_SUCCESS;
  }

  const uint32_t guestHandle =
      static_cast<uint32_t>(reinterpret_cast<const uint8_t *>(Handle) -
                            mcla::kernel::g_memory.base);
  const uint32_t callerLr =
      static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0);
  const uint32_t targetHnd = g_step1Handle.load(std::memory_order_relaxed);

  static std::atomic<uint32_t> s_ntRelLogs{0};
  const uint32_t n = s_ntRelLogs.fetch_add(1) + 1;

  static std::atomic<uint32_t> s_ntRelMatchLogs{0};
  bool matchLog = false;
  if (targetHnd != 0 && guestHandle == targetHnd) {
    const uint32_t mn = s_ntRelMatchLogs.fetch_add(1) + 1;
    if (mn <= 40 || (mn % 2000) == 0) matchLog = true;
  }
  if (n <= 40 || (n % 2000) == 0 || matchLog) {
    MCLA_LOG_ERROR("STEP5-ENTRY NtReleaseSemaphore guest={:08X} count={} lr={:08X} target={:08X}",
                   guestHandle, ReleaseCount, callerLr, targetHnd);
  }

  Semaphore *sem = nullptr;
  const char *resBranch = "none";

  if (IsKernelObject(guestHandle)) {
    if (auto *id = LookupIdentityKernelObject(guestHandle)) {
      sem = SafeDynamicCast<Semaphore>(id);
      if (sem)
        resBranch = "identity-map";
      else
        resBranch = "identity-map-not-a-semaphore";
    } else {
      void *raw = mcla::kernel::GuestMemoryHeap::Instance().Translate(guestHandle);
      if (raw) {
        auto *hdr = reinterpret_cast<XDISPATCHER_HEADER *>(raw);
        sem = TryQueryKernelObject<Semaphore>(*hdr);
        if (sem) {
          resBranch = "try-query-header";
        } else if (g_userHeap.IsPhysicalArenaPtr(raw)) {
          auto *host = reinterpret_cast<Semaphore *>(
              reinterpret_cast<uint8_t *>(raw) - KernelObjectHeaderOffset());
          __try {
            if (host->IsValid()) {
              sem = host;
              resBranch = "physical-arena-reinterpret";
            } else {
              resBranch = "physical-arena-invalid";
            }
          } __except (1) {
            resBranch = "physical-arena-fault";
          }
        } else {
          resBranch = "raw-unusable";
        }
      } else {
        resBranch = "translate-null";
      }
    }
  } else {
    resBranch = "not-kernel-object";
  }

  if (!sem) {
    void *raw = mcla::kernel::GuestMemoryHeap::Instance().Translate(guestHandle);
    if (raw) {
      auto *hdr = reinterpret_cast<XDISPATCHER_HEADER *>(raw);
      if (auto *ev = TryQueryKernelObject<Event>(*hdr)) {
        __try {
          ev->Set();
          NotifyWaitMultipleGeneration();
          resBranch = "canonical-event-set";
        } __except (1) {
          resBranch = "canonical-event-fault";
        }
        MCLA_LOG_WARN("RELSEMA-EVENTSET guest={:08X} rel={} lr={:08X} "
                      "(canonical wrapper is an EVENT - set, not released)",
                      guestHandle, ReleaseCount, callerLr);
      } else {
        sem = QueryKernelObject<Semaphore>(*hdr);
        resBranch = "MINT-QueryKernelObject";
      }
    }
  }

  if (std::string_view(resBranch) == "canonical-event-set") {
    if (targetHnd != 0 && guestHandle == targetHnd) {
      MCLA_LOG_ERROR("STEP5-MATCH NtReleaseSemaphore SUCCEEDED (event): handle={:08X} lr={:08X}",
                     guestHandle, callerLr);
    }
    if (PreviousCount != nullptr)
      *PreviousCount = 0;
    return STATUS_SUCCESS;
  }

  if (!sem || !sem->IsValid()) {
    MCLA_LOG_ERROR("STEP5-DEAD NtReleaseSemaphore FAILED: handle={:08X} count={} lr={:08X} target={:08X} match={} branch={}",
                   guestHandle, ReleaseCount, callerLr, targetHnd, (targetHnd != 0 && guestHandle == targetHnd), resBranch);
    if (PreviousCount != nullptr)
      *PreviousCount = 0;
    return STATUS_SUCCESS;
  }

  if (targetHnd != 0 && guestHandle == targetHnd) {
    MCLA_LOG_ERROR("STEP5-MATCH NtReleaseSemaphore SUCCEEDED (sema): handle={:08X} count={} lr={:08X}",
                   guestHandle, ReleaseCount, callerLr);
  }

  uint32_t previousCount = 0;
  {
    uint32_t c = 0, mx = 0, w = 0;
    SemCntSnapshot(sem, &c, &mx, &w);
    g_semCntReleases.fetch_add(1, std::memory_order_relaxed);
    SemCntRow("RELEASE-BEFORE", guestHandle, sem, c, mx, w, ReleaseCount, callerLr, false);
  }

  if (!SafeSemaphoreRelease(sem, ReleaseCount, &previousCount)) {
    MCLA_LOG_ERROR("STEP5-DEAD NtReleaseSemaphore SafeSemaphoreRelease FAULTED: handle={:08X} lr={:08X}",
                   guestHandle, callerLr);
  }

  {
    uint32_t c = 0, mx = 0, w = 0;
    SemCntSnapshot(sem, &c, &mx, &w);
    SemCntRow("RELEASE-AFTER", guestHandle, sem, c, mx, w, ReleaseCount, callerLr, false);
  }

  if (PreviousCount != nullptr)
    *PreviousCount = static_cast<int32_t>(previousCount);

  return STATUS_SUCCESS;
}

static uint32_t WaitForMultipleKernelObjects(uint32_t count,
                                             KernelObject *const *objects,
                                             uint32_t waitType, bool alertable,
                                             uint64_t timeoutMs) {
  if (count == 0 || count > 64)
    return STATUS_INVALID_PARAMETER;

  if (alertable && HasPendingApc()) {
    DeliverPendingApcs();
    return STATUS_USER_APC;
  }

  const bool hasDeadline = (timeoutMs != 0 && timeoutMs != INFINITE);
  const auto deadline = hasDeadline
                            ? (std::chrono::steady_clock::now() +
                               std::chrono::milliseconds(timeoutMs))
                            : std::chrono::steady_clock::time_point{};

  auto remainingMs = [&]() -> uint32_t {
    if (timeoutMs == 0)
      return 0;
    if (timeoutMs == INFINITE)
      return INFINITE;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      return 0;
    const auto diff =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    if (diff <= 0)
      return 1u;
    return diff > 0x7FFFFFFFLL ? 0x7FFFFFFFu : static_cast<uint32_t>(diff);
  };

  if (waitType == 0) {
    if (count == 1) {
      while (true) {
        if (alertable && HasPendingApc()) {
          DeliverPendingApcs();
          return STATUS_USER_APC;
        }
        const uint32_t gen = WaitMultipleGenerationLoad();
        if (!objects[0] || objects[0]->Wait(0) == STATUS_SUCCESS)
          return STATUS_WAIT_0;
        const uint32_t rem = remainingMs();
        if (rem == 0)
          return STATUS_TIMEOUT;
        WaitMultipleGenerationWait(gen, rem);
      }
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (!objects[i])
        continue;
      if (alertable && HasPendingApc()) {
        DeliverPendingApcs();
        return STATUS_USER_APC;
      }
      const uint32_t rem = remainingMs();
      const uint32_t st = objects[i]->Wait(rem);
      if (st == STATUS_TIMEOUT)
        return STATUS_TIMEOUT;
    }
    return STATUS_WAIT_0;
  }

  while (true) {
    if (alertable && HasPendingApc()) {
      DeliverPendingApcs();
      return STATUS_USER_APC;
    }
    const uint32_t gen = WaitMultipleGenerationLoad();
    for (uint32_t i = 0; i < count; ++i) {
      if (objects[i] && objects[i]->Wait(0) == STATUS_SUCCESS)
        return STATUS_WAIT_0 + i;
    }
    const uint32_t rem = remainingMs();
    if (rem == 0)
      return STATUS_TIMEOUT;
    WaitMultipleGenerationWait(gen, rem);
  }
}

uint32_t NtWaitForMultipleObjectsEx(uint32_t Count, be<uint32_t> *Handles,
                                    uint32_t WaitType, uint32_t WaitMode,
                                    uint32_t Alertable, be<int64_t> *Timeout) {
  (void)WaitMode;
  if (Count == 0 || Count > 64 || !Handles || WaitType > 1)
    return STATUS_INVALID_PARAMETER;

  KernelObject *objs[64]{};
  for (uint32_t i = 0; i < Count; ++i) {
    const uint32_t h = Handles[i];
    KernelObject *obj = ResolveKernelObjectSafe(h);
    if (!obj || !obj->IsValid())
      return STATUS_INVALID_HANDLE;
    const bool waitImplemented =
        typeid(*obj) == typeid(Event) || typeid(*obj) == typeid(Semaphore) ||
        typeid(*obj) == typeid(FileObject) ||
        typeid(*obj) == typeid(SectionObject) ||
        typeid(*obj) == typeid(Mutant) ||
        typeid(*obj) == typeid(GuestThreadHandle) ||
        typeid(*obj) == typeid(TimerObject);
    if (!waitImplemented)
      return STATUS_INVALID_HANDLE;
    objs[i] = obj;
  }

  const uint64_t timeout = GuestTimeoutToMilliseconds(Timeout);
  return WaitForMultipleKernelObjects(Count, objs, WaitType, Alertable != 0,
                                      timeout);
}

static void RtlCompareStringNCensus(uint32_t length1, uint32_t length2,
                                    uint32_t caseInsensitive,
                                    uint32_t result) {
  static std::atomic<uint32_t> s_census{0};
  const uint32_t n = s_census.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 20 || (n % 1000) == 0) {
    MCLA_LOG_INFO("RTL-CMPN #{} lr={:08X} len1={} len2={} ci={} -> result=0x{:X} "
                  "({})",
                  n, static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0u),
                  length1, length2, caseInsensitive, result,
                  result == 0 ? "EQUAL" : "DIFFERENT");
  }
}

uint32_t RtlCompareStringN(char *string1, uint32_t string1Len, char *string2,
                           uint32_t string2Len, uint32_t caseInsensitive) {
  if (!string1 || !string2) {

    return 0xFFFFFFFFu;
  }

  constexpr uint32_t kMaxAutoLength = 4096;
  if (string1Len == 0xFFFFu) {
    string1Len = 0;
    while (string1Len < kMaxAutoLength && string1[string1Len] != '\0') {
      string1Len++;
    }
  }
  if (string2Len == 0xFFFFu) {
    string2Len = 0;
    while (string2Len < kMaxAutoLength && string2[string2Len] != '\0') {
      string2Len++;
    }
  }

  const uint32_t count = string1Len < string2Len ? string1Len : string2Len;

  auto fold = [caseInsensitive](uint8_t c) -> int {
    if (!caseInsensitive) {
      return static_cast<int>(c);
    }

    if (c >= 'A' && c <= 'Z') {
      return static_cast<int>(c - 'A' + 'a');
    }
    return static_cast<int>(c);
  };

  for (uint32_t i = 0; i < count; i++) {
    const int a = fold(static_cast<uint8_t>(string1[i]));
    const int b = fold(static_cast<uint8_t>(string2[i]));
    if (a != b) {

      const uint32_t difference =
          static_cast<uint32_t>(static_cast<int32_t>(a - b));
      RtlCompareStringNCensus(string1Len, string2Len, caseInsensitive,
                              difference);
      return difference;
    }
  }

  RtlCompareStringNCensus(string1Len, string2Len, caseInsensitive, 0);
  return 0;
}

uint32_t StfsControlDevice(uint32_t deviceObj, uint32_t irp) {
  (void)deviceObj;
  (void)irp;
  return STATUS_SUCCESS;
}

uint32_t StfsCreateDevice(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  return STATUS_SUCCESS;
}

void sub_821BD618(PPCContext &ctx, uint8_t *base) {
  (void)base;

  static std::atomic<uint32_t> s_fatalCalls{0};
  const uint32_t fatalCall = s_fatalCalls.fetch_add(1, std::memory_order_relaxed) + 1u;
  const bool fatalVerbose = fatalCall <= 8u || (fatalCall % 4096u) == 0u;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (fatalVerbose) {
  MCLA_LOG_ERROR("Fatal error dispatcher invoked - terminating game");
  MCLA_LOG_ERROR("  fatal-dispatch regs: lr=0x{:08X} r1=0x{:08X} r3=0x{:08X} "
                 "r4=0x{:08X} r5=0x{:08X} r6=0x{:08X}",
                 static_cast<uint32_t>(ctx.lr), ctx.r1.u32, ctx.r3.u32,
                 ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);

  uint32_t slotValue = 0;
  if (mem.ReadU32BE(0x8285FEA0, &slotValue))
    MCLA_LOG_ERROR("  slot 0x8285FEA0 = 0x{:08X}", slotValue);

  if (ctx.r3.u32 >= 0x82000000u && ctx.r3.u32 < 0x83000000u) {
    if (const void *p = mem.Translate(ctx.r3.u32))
      MCLA_LOG_ERROR("  fatal message: '{}'", static_cast<const char *>(p));
    if (ctx.r4.u32 >= 0x82000000u && ctx.r4.u32 < 0x83000000u) {
      if (const void *p4 = mem.Translate(ctx.r4.u32))
        MCLA_LOG_ERROR("  fatal aux r4: '{}'", static_cast<const char *>(p4));
    } else if (ctx.r4.u32 >= 0xA0000000u && ctx.r4.u32 < 0xC0000000u && mem.IsValid(ctx.r4.u32, 4)) {
      if (const void *ph = mem.Translate(ctx.r4.u32))
        MCLA_LOG_ERROR("  fatal %%s arg (heap): '{:.64}'", static_cast<const char *>(ph));
    } else if (ctx.r4.u32 >= 0x8E000000u && ctx.r4.u32 < 0x90000000u) {

      if (const void *ps = mem.Translate(ctx.r4.u32))
        MCLA_LOG_ERROR("  fatal %%s arg: '{}'", static_cast<const char *>(ps));
      uint32_t strPtr = 0;
      if (mem.ReadU32BE(ctx.r4.u32, &strPtr) && strPtr >= 0x82000000u &&
          strPtr < 0x83000000u) {
        if (const void *ps2 = mem.Translate(strPtr))
          MCLA_LOG_ERROR("  fatal %s indirection -> '{}'",
                         static_cast<const char *>(ps2));
      }
    }
  }

  uint64_t lr = ctx.lr;
  uint32_t sp = ctx.r1.u32;
  for (int depth = 0; depth < 16; ++depth) {
    MCLA_LOG_ERROR("  fatal chain[{}]: lr=0x{:08X} sp=0x{:08X}", depth,
                   static_cast<uint32_t>(lr), sp);
    uint32_t nextSp = 0;
    uint32_t nextLr = 0;
    if (sp == 0 || !mem.ReadU32BE(sp, &nextSp) ||
        !mem.ReadU32BE(sp + 4, &nextLr))
      break;
    if (nextSp <= sp || (nextSp & 3) != 0)
      break;
    lr = nextLr;
    sp = nextSp;
  }
  }
  spdlog::default_logger()->flush();
  if (fatalVerbose) mcla::p0ring::Dump("fatal");

  {
    char msgBuf[192] = {0};
    if (ctx.r3.u32 >= 0x82000000u && ctx.r3.u32 < 0x83000000u) {
      if (const void *p = mem.Translate(ctx.r3.u32))
        std::snprintf(msgBuf, sizeof(msgBuf), "%s",
                      static_cast<const char *>(p));
    }
    if (fatalVerbose)
      MCLA_LOG_WARN("FATAL-SOFT: '{}' lr={:08X} — guest paused, host window stays",
                    msgBuf, static_cast<uint32_t>(ctx.lr));

    const uint32_t lr32 = static_cast<uint32_t>(ctx.lr);
    const bool resourceFatal =
        lr32 == 0x8260A8B0u || lr32 == 0x82184514u ||
        lr32 == 0x821D2378u || lr32 == 0x821BC820u ||
        std::strstr(msgBuf, "Resource") != nullptr ||
        std::strstr(msgBuf, "resource") != nullptr ||
        std::strstr(msgBuf, "bad handle") != nullptr ||
        std::strstr(msgBuf, "GetResourceInfo") != nullptr ||
        std::strstr(msgBuf, "unknown type") != nullptr ||
        std::strstr(msgBuf, "Fixup") != nullptr ||
        lr32 == 0x825EF1FCu || lr32 == 0x825EF1A4u || lr32 == 0x825EF1DCu;
    spdlog::default_logger()->flush();
    if (resourceFatal) {
      static std::atomic<uint32_t> s_resPark{0};
      const uint32_t pn = s_resPark.fetch_add(1) + 1;
      struct ParkSig {
        std::atomic<uint32_t> lr{0};
        std::atomic<uint32_t> hits{0};
      };
      static ParkSig s_parkSig[4];
      uint32_t slot = 0;
      for (uint32_t i = 0; i < 4u; ++i) {
        if (s_parkSig[i].lr.load(std::memory_order_acquire) == lr32) { slot = i; break; }
        if (s_parkSig[i].lr.load(std::memory_order_acquire) == 0u) {
          uint32_t expected = 0;
          if (s_parkSig[i].lr.compare_exchange_strong(expected, lr32)) { slot = i; break; }
        }
      }
      if (s_parkSig[slot].lr.load(std::memory_order_acquire) != lr32) slot = 0;
      const uint32_t sameLr = s_parkSig[slot].hits.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (pn <= 8u || (pn % 4096u) == 0u)
        MCLA_LOG_WARN("FATAL-SOFT-RESOURCE-PARK #{} lr={:08X} r3={:08X} "
                      "r5={:08X} sameLr={} — soft-park return (guest retry)",
                      pn, lr32, ctx.r3.u32, ctx.r5.u32, sameLr);
      if (sameLr > 256u && (sameLr % 32u) == 0u) {
        if (sameLr == 512u)
          MCLA_LOG_ERROR("FATAL-SOFT-RESOURCE-PARK yield lr={:08X} r3={:08X} r5={:08X} — "
                         "identical resource retry storm; yielding 2 ms per 32 retries",
                         lr32, ctx.r3.u32, ctx.r5.u32);
        Sleep(2);
      }
      if (sameLr >= 4096u) {
        MCLA_LOG_ERROR("FATAL-SOFT-RESOURCE-PARK cap lr={:08X} r3={:08X} r5={:08X} — "
                       "4096 identical resource retries; parking the guest thread",
                       lr32, ctx.r3.u32, ctx.r5.u32);
        spdlog::default_logger()->flush();
        while (true) {
          Sleep(1000);
        }
      }
      spdlog::default_logger()->flush();
      return;
    }
    while (true) {
      Sleep(1000);
    }
  }
}

void sub_821305B8_NoOp() {

}

uint32_t NtFlushBuffersFile(uint32_t FileHandle, uint32_t IoStatusBlock) {
  (void)FileHandle;
  if (IoStatusBlock != 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.WriteU32BE(IoStatusBlock + 0, 0u);
    (void)mem.WriteU32BE(IoStatusBlock + 4, 0u);
  }
  return 0;
}

void KeQuerySystemTime(be<uint64_t> *time) {
  EnsureXboxkrnlRuntimeInit();
  constexpr int64_t FILETIME_EPOCH_DIFFERENCE = 116444736000000000LL;

  auto now = std::chrono::system_clock::now();
  auto timeSinceEpoch = now.time_since_epoch();

  int64_t currentTime100ns =
      std::chrono::duration_cast<
          std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(
          timeSinceEpoch)
          .count();
  currentTime100ns += FILETIME_EPOCH_DIFFERENCE;

  *time = currentTime100ns;
}

struct XTimeFields {
  be<uint16_t> Year;
  be<uint16_t> Month;
  be<uint16_t> Day;
  be<uint16_t> Hour;
  be<uint16_t> Minute;
  be<uint16_t> Second;
  be<uint16_t> Milliseconds;
  be<uint16_t> Weekday;
};
static_assert(sizeof(XTimeFields) == 16);

void RtlTimeToTimeFields(be<uint64_t> *timePtr, uint32_t fieldsPtr) {
  auto &gmem = mcla::kernel::g_memory;
  if (!fieldsPtr || !gmem.base ||
      static_cast<uint64_t>(fieldsPtr) + sizeof(XTimeFields) > gmem.size) {
    return;
  }

  auto *fields = static_cast<XTimeFields *>(gmem.Translate(fieldsPtr));
  std::memset(fields, 0, sizeof(XTimeFields));

#ifdef _WIN32
  FILETIME ft{};
  if (timePtr) {
    const uint64_t t = timePtr->get();
    ft.dwLowDateTime = static_cast<DWORD>(t & 0xFFFFFFFFull);
    ft.dwHighDateTime = static_cast<DWORD>((t >> 32) & 0xFFFFFFFFull);
  } else {
    GetSystemTimeAsFileTime(&ft);
  }

  SYSTEMTIME st{};
  if (FileTimeToSystemTime(&ft, &st)) {
    fields->Year.set(st.wYear);
    fields->Month.set(st.wMonth);
    fields->Day.set(st.wDay);
    fields->Hour.set(st.wHour);
    fields->Minute.set(st.wMinute);
    fields->Second.set(st.wSecond);
    fields->Milliseconds.set(st.wMilliseconds);
    fields->Weekday.set(st.wDayOfWeek);
  }
#else
  (void)timePtr;
#endif
}

namespace {
std::atomic<uint64_t> g_ansiFreeSeen{0};
std::atomic<uint64_t> g_ansiFreeFreed{0};
std::atomic<uint64_t> g_ansiFreeBorrowed{0};
}

void RtlFreeAnsiString(XANSI_STRING *string) {
  const uint64_t seen =
      g_ansiFreeSeen.fetch_add(1, std::memory_order_relaxed) + 1;

  if (string == nullptr) {
    return;
  }

  const uint32_t buf = static_cast<uint32_t>(string->Buffer.ptr.get());
  if (buf == 0) {

    string->Length.set(0);
    string->MaximumLength.set(0);
    string->Buffer = xpointer<char>(nullptr);
    return;
  }

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  void *host = mem.Translate(buf);
  Heap::LiveProbe probe{};
  bool ours = false;
  if (host != nullptr) {
    ours = g_userHeap.IsLiveAllocation(g_userHeap.heapArenaBase,
                                       g_userHeap.heapArenaSize, host, &probe) ||
           g_userHeap.IsLiveAllocation(g_userHeap.physArenaBase,
                                       g_userHeap.physArenaSize, host, &probe);
  }

  if (ours) {
    mem.Free(buf, 0);
    g_ansiFreeFreed.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_ansiFreeBorrowed.fetch_add(1, std::memory_order_relaxed);
    if (seen <= 8 || (seen % 200) == 0) {
      const uint32_t glr =
          g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
      MCLA_LOG_WARN("ANSI-FREE #{} buf={:08X} -> REFUSED the free: not a live "
                    "fragment of any heap arena, so RtlInitAnsiString borrowed "
                    "it (src/kernel/imports.cpp:667-673) and it is the caller's "
                    "buffer; struct reset only, bytes kept. seen={} freed={} "
                    "borrowed={} glr={:08X}",
                    seen, buf, seen,
                    g_ansiFreeFreed.load(std::memory_order_relaxed),
                    g_ansiFreeBorrowed.load(std::memory_order_relaxed), glr);
    }
  }

  string->Length.set(0);
  string->MaximumLength.set(0);
  string->Buffer = xpointer<char>(nullptr);
}

struct XUnicodeStringView {
  be<uint16_t> Length;
  be<uint16_t> MaximumLength;
  be<uint32_t> Buffer;
};
static_assert(sizeof(XUnicodeStringView) == 8);

uint32_t RtlUnicodeStringToAnsiString(XANSI_STRING *dest, uint32_t srcPtr,
                                      uint32_t allocDest) {
  auto &gmem = mcla::kernel::g_memory;
  if (!dest || !srcPtr || !gmem.base ||
      static_cast<uint64_t>(srcPtr) + sizeof(XUnicodeStringView) > gmem.size) {
    return STATUS_INVALID_PARAMETER;
  }

  const auto *src =
      static_cast<const XUnicodeStringView *>(gmem.Translate(srcPtr));
  const uint16_t charCount = src->Length.get() / 2u;
  const uint32_t srcBufVa = src->Buffer.get();
  if (charCount > 0 &&
      (!srcBufVa ||
       static_cast<uint64_t>(srcBufVa) + static_cast<uint64_t>(charCount) * 2ull >
           gmem.size)) {
    return STATUS_INVALID_PARAMETER;
  }

  uint32_t dstVa = 0;
  if (allocDest) {
    void *raw = g_userHeap.Alloc(static_cast<size_t>(charCount) + 1u);
    if (!raw)
      return STATUS_NO_MEMORY;
    dstVa = mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(raw);
    dest->Buffer = xpointer<char>(static_cast<char *>(raw));
    dest->MaximumLength.set(static_cast<uint16_t>(charCount + 1u));
  } else {
    dstVa = dest->Buffer.ptr;
    if (!dstVa || dest->MaximumLength.get() <= charCount) {
      return 0xC0000023u;
    }
  }

  if (static_cast<uint64_t>(dstVa) + static_cast<uint64_t>(charCount) + 1ull >
      gmem.size) {
    return STATUS_INVALID_PARAMETER;
  }

  auto *out = static_cast<char *>(gmem.Translate(dstVa));
  if (charCount > 0) {
    const auto *w = static_cast<const be<uint16_t> *>(gmem.Translate(srcBufVa));
    for (uint16_t i = 0; i < charCount; ++i) {
      const uint16_t ch = w[i].get();
      out[i] = (ch < 256u) ? static_cast<char>(ch) : '?';
    }
  }
  out[charCount] = '\0';
  dest->Length.set(charCount);
  return STATUS_SUCCESS;
}

void RtlInitUnicodeString(uint32_t destPtr, uint32_t sourceAddr) {
  auto &gmem = mcla::kernel::g_memory;
  if (!destPtr || !gmem.base ||
      static_cast<uint64_t>(destPtr) + sizeof(XUnicodeStringView) > gmem.size) {
    return;
  }

  auto *dest = static_cast<XUnicodeStringView *>(gmem.Translate(destPtr));
  if (!sourceAddr) {
    dest->Length.set(0);
    dest->MaximumLength.set(0);
    dest->Buffer.set(0);
    return;
  }

  uint16_t count = 0;
  while (count < 32766u &&
         static_cast<uint64_t>(sourceAddr) +
                 static_cast<uint64_t>(count + 1u) * 2ull <=
             gmem.size) {
    const auto *ch = static_cast<const be<uint16_t> *>(
        gmem.Translate(sourceAddr + static_cast<uint32_t>(count) * 2u));
    if (ch->get() == 0)
      break;
    ++count;
  }

  const uint16_t bytes = static_cast<uint16_t>(count * 2u);
  dest->Length.set(bytes);
  dest->MaximumLength.set(static_cast<uint16_t>(bytes + 2u));
  dest->Buffer.set(sourceAddr);
}

uint32_t ExTerminateThread(uint32_t exitCode) {
  static std::atomic<uint32_t> s_exTerm{0};
  const uint32_t n = s_exTerm.fetch_add(1) + 1;
  if (n <= 40 || (n % 500) == 0)
    MCLA_LOG_WARN("EX-TERMINATE #{} exit_code={} tid={:08X} lr={:08X} - "
                  "terminating THIS host thread now (console: xenia "
                  "xboxkrnl_threading.cc:155-159, 'this kills us right now')",
                  n, exitCode, GetCurrentThreadId(),
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));

#if defined(_WIN32)

  if (TerminateThread(GetCurrentThread(), static_cast<UINT>(exitCode)) != 0) {

    MCLA_LOG_ERROR("EX-TERMINATE #{} TerminateThread returned - the thread "
                   "was NOT killed",
                   n);
    return 0;
  }
#endif

  MCLA_LOG_ERROR("EX-TERMINATE #{} could not terminate the thread - REFUSING "
                 "and returning; the guest continues on this thread",
                 n);
  return 0;
}

uint32_t ExCreateThread(be<uint32_t> *handle, uint32_t stackSize,
                        be<uint32_t> *threadId, uint32_t xApiThreadStartup,
                        uint32_t startAddress, uint32_t startContext,
                        uint32_t creationFlags) {

  {
    static std::atomic<uint32_t> s_threadCreates{0};
    const uint32_t n = s_threadCreates.fetch_add(1) + 1;
    if (n <= 60) {
      MCLA_LOG_INFO(
          "THREAD-CREATE #{} start={:08X} ctx={:08X} flags={:08X} lr={:08X}", n,
          startAddress, startContext, creationFlags,
          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));

      if (startAddress == 0x821C91C8u && startContext != 0) {
        auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
        std::string words;
        for (uint32_t off = 0; off < 48; off += 4) {
          uint32_t w = 0;
          (void)mem.ReadU32BE(startContext + off, &w);
          words += fmt::format(" {:08X}", w);
        }
        MCLA_LOG_INFO("THREAD-NODE #{} @ {:08X}:{}", n, startContext, words);
      }

      if (startAddress == 0x824569C8u || startAddress == 0x823F69C8u) {
        MCLA_LOG_WARN(
            "THREAD-CREATE TU83 WORKER #{} start={:08X} ctx={:08X} "
            "flags={:08X} lr={:08X}",
            n, startAddress, startContext, creationFlags,
            static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      }
    }
  }

  LOGF_UTILITY("0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}",
               handle ? handle->get() : 0, stackSize,
               threadId ? threadId->get() : 0, xApiThreadStartup, startAddress,
               startContext, creationFlags);

  uint32_t hostThreadId;

  GuestThreadHandle *hThread = GuestThread::Start(
      {startAddress, startContext, creationFlags}, &hostThreadId);
  if (!hThread) {
    MCLA_LOG_ERROR("ExCreateThread: GuestThread::Start returned null (physical pool OOM)");
    return 0x80000000;
  }

  hThread->identityHdrAddr = GetKernelHandle(hThread);
  {
    std::lock_guard guard{g_kernelLock};
    WrapperIdentityMap()[hThread->identityHdrAddr] = {hThread,
                                                     hThread->header.Type};
  }
  uint32_t kernelHandle = hThread->identityHdrAddr;
  if (handle)
    handle->set(kernelHandle);

  if (threadId)
    threadId->set(hostThreadId);

  return 0;
}

namespace {
std::mutex g_createdDeviceLock;
std::unordered_set<uint32_t> g_createdDeviceSet;
}

uint32_t IoInvalidDeviceRequest(uint32_t deviceObject, uint32_t irp) {
  (void)deviceObject;
  (void)irp;
  return 0xC0000010u;
}

void ObReferenceObject(uint32_t object) {
  if (object == 0 || object == GUEST_INVALID_HANDLE_VALUE)
    return;
  uint32_t refs = 0;
  (void)BumpObRef(object, &refs);
}

uint32_t IoCreateDevice(uint32_t driverObject, uint32_t deviceExtensionSize,
                        uint32_t deviceNamePtr, uint32_t deviceType,
                        uint32_t deviceCharacteristics,
                        be<uint32_t> *deviceObjectOut) {
  (void)deviceNamePtr;
  if (!deviceObjectOut)
    return STATUS_INVALID_PARAMETER;
  deviceObjectOut->set(0);

  constexpr uint32_t kDeviceObjectSize = 256u;
  const uint32_t extSize = std::max<uint32_t>(
      std::min<uint32_t>(deviceExtensionSize, 0x100000u), 0x1000u);
  const uint32_t totalSize = kDeviceObjectSize + extSize;

  void *raw = g_userHeap.Alloc(totalSize);
  if (!raw)
    return STATUS_NO_MEMORY;
  std::memset(raw, 0, totalSize);

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t devVa = mem.MapVirtual(raw);
  const uint32_t extVa = devVa + kDeviceObjectSize;

  (void)mem.WriteU32BE(devVa + 12u, devVa);
  (void)mem.WriteU32BE(devVa + 16u, driverObject);
  (void)mem.WriteU32BE(devVa + 20u, 0u);
  (void)mem.WriteU32BE(devVa + 24u, extVa);
  (void)mem.WriteU32BE(devVa + 28u, deviceType);
  (void)mem.WriteU32BE(devVa + 32u, 0u);
  (void)mem.WriteU32BE(devVa + 36u, 0u);
  (void)mem.WriteU32BE(devVa + 44u, deviceCharacteristics);

  {
    std::lock_guard<std::mutex> lk(g_createdDeviceLock);
    g_createdDeviceSet.insert(devVa);
  }
  deviceObjectOut->set(devVa);
  return STATUS_SUCCESS;
}

void IoDeleteDevice(uint32_t deviceObject) {
  if (!deviceObject)
    return;
  bool owned = false;
  {
    std::lock_guard<std::mutex> lk(g_createdDeviceLock);
    owned = g_createdDeviceSet.erase(deviceObject) > 0;
  }
  if (owned) {
    auto &gmem = mcla::kernel::g_memory;
    if (gmem.base && static_cast<uint64_t>(deviceObject) < gmem.size) {
      g_userHeap.Free(gmem.Translate(deviceObject));
    }
  }
}

uint32_t ExAllocatePoolTypeWithTag(uint32_t poolType, uint32_t numberOfBytes,
                                   uint32_t tag, uint32_t lookasideListEx) {
  LOGF_UTILITY("poolType=0x{:X} size=0x{:X} tag=0x{:X} lookaside=0x{:X}",
               poolType, numberOfBytes, tag, lookasideListEx);

  static const bool s_pool = [] { const char* e = std::getenv("MCLA_TEMP_MEMSEM_POOL"); return !(e && e[0] == '0'); }();
  if (s_pool) {
    const uint32_t realSize = poolType;
    tag = numberOfBytes;
    numberOfBytes = realSize;
  }
  void *ptr = g_userHeap.Alloc(numberOfBytes);
  if (!ptr)
    return 0;
  uint32_t guestAddr =
      mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(ptr);

  if ((guestAddr & 0xFFFF0000u) == 0x88820000u) {
    uint32_t lr = 0;
    if (const PPCContext *c = GetPPCContext())
      lr = static_cast<uint32_t>(c->lr);
    MCLA_LOG_WARN("ALLOC-WIN Pool -> {:08X} size={:#x} tag={:08X} lr={:08X}",
                  guestAddr, numberOfBytes, tag, lr);
  }
  MmTrackAllocationSize(guestAddr, numberOfBytes);
  return guestAddr;
}

uint32_t RtlTimeFieldsToTime(uint32_t fieldsPtr, be<uint64_t> *timePtr) {
  auto &gmem = mcla::kernel::g_memory;
  if (!fieldsPtr || !timePtr || !gmem.base ||
      static_cast<uint64_t>(fieldsPtr) + sizeof(XTimeFields) > gmem.size) {
    return 0u;
  }

#ifdef _WIN32
  const auto *fields =
      static_cast<const XTimeFields *>(gmem.Translate(fieldsPtr));
  SYSTEMTIME st{};
  st.wYear = fields->Year.get();
  st.wMonth = fields->Month.get();
  st.wDay = fields->Day.get();
  st.wHour = fields->Hour.get();
  st.wMinute = fields->Minute.get();
  st.wSecond = fields->Second.get();
  st.wMilliseconds = fields->Milliseconds.get();

  FILETIME ft{};
  if (!SystemTimeToFileTime(&st, &ft)) {
    return 0u;
  }
  const uint64_t t =
      (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  timePtr->set(t);
  return 1u;
#else
  timePtr->set(0);
  return 0u;
#endif
}

void IoCompleteRequest(uint32_t irp, uint32_t priorityBoost) {
  (void)irp;
  (void)priorityBoost;
}

uint16_t RtlUpcaseUnicodeChar(uint16_t sourceChar) {
#ifdef _WIN32
  return static_cast<uint16_t>(reinterpret_cast<uintptr_t>(
      CharUpperW(reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(sourceChar)))));
#else
  return (sourceChar >= 'a' && sourceChar <= 'z')
             ? static_cast<uint16_t>(sourceChar - 32u)
             : sourceChar;
#endif
}

uint32_t ObIsTitleObject(uint32_t object) {
  if (object == 0 || object == GUEST_INVALID_HANDLE_VALUE)
    return 0u;
  {
    std::lock_guard<std::mutex> lk(g_createdDeviceLock);
    if (g_createdDeviceSet.find(object) != g_createdDeviceSet.end())
      return 1u;
  }
  return LookupIdentityKernelObject(object) != nullptr ? 1u : 0u;
}

namespace {
struct XShareAccess {
  uint8_t OpenCount;
  uint8_t Readers;
  uint8_t Writers;
  uint8_t Deleters;
  uint8_t SharedRead;
  uint8_t SharedWrite;
  uint8_t SharedDelete;
};
static_assert(sizeof(XShareAccess) == 7);

struct ShareAccessRecord {
  bool readAccess = false;
  bool writeAccess = false;
  bool deleteAccess = false;
  bool sharedRead = false;
  bool sharedWrite = false;
  bool sharedDelete = false;
};

std::mutex g_shareAccessLock;
std::unordered_map<uint64_t, ShareAccessRecord> g_shareAccessMap;

uint64_t ShareAccessKey(uint32_t fileObject, uint32_t sharePtr) {
  return (static_cast<uint64_t>(fileObject) << 32) | sharePtr;
}

ShareAccessRecord DecodeShareRequest(uint32_t desiredAccess,
                                     uint32_t desiredShareAccess) {
  ShareAccessRecord r{};

  r.readAccess = (desiredAccess & 0x90000021u) != 0;

  r.writeAccess = (desiredAccess & 0x50000006u) != 0;

  r.deleteAccess = (desiredAccess & 0x10010000u) != 0;
  r.sharedRead = (desiredShareAccess & 0x1u) != 0;
  r.sharedWrite = (desiredShareAccess & 0x2u) != 0;
  r.sharedDelete = (desiredShareAccess & 0x4u) != 0;
  return r;
}
}

uint32_t IoCheckShareAccess(uint32_t desiredAccess, uint32_t desiredShareAccess,
                            uint32_t fileObject, uint32_t shareAccessPtr,
                            uint32_t update) {
  auto &gmem = mcla::kernel::g_memory;
  if (!shareAccessPtr || !gmem.base ||
      static_cast<uint64_t>(shareAccessPtr) + sizeof(XShareAccess) >
          gmem.size) {
    return STATUS_INVALID_PARAMETER;
  }

  const ShareAccessRecord req =
      DecodeShareRequest(desiredAccess, desiredShareAccess);
  if (!req.readAccess && !req.writeAccess && !req.deleteAccess) {
    return STATUS_SUCCESS;
  }

  std::lock_guard<std::mutex> lk(g_shareAccessLock);
  auto *sa = static_cast<XShareAccess *>(gmem.Translate(shareAccessPtr));
  if ((req.readAccess && sa->SharedRead < sa->OpenCount) ||
      (req.writeAccess && sa->SharedWrite < sa->OpenCount) ||
      (req.deleteAccess && sa->SharedDelete < sa->OpenCount) ||
      (!req.sharedRead && sa->Readers > 0) ||
      (!req.sharedWrite && sa->Writers > 0) ||
      (!req.sharedDelete && sa->Deleters > 0)) {
    return 0xC0000043u;
  }

  if (update) {
    if (sa->OpenCount < 255)
      sa->OpenCount++;
    if (req.readAccess && sa->Readers < 255)
      sa->Readers++;
    if (req.writeAccess && sa->Writers < 255)
      sa->Writers++;
    if (req.deleteAccess && sa->Deleters < 255)
      sa->Deleters++;
    if (req.sharedRead && sa->SharedRead < 255)
      sa->SharedRead++;
    if (req.sharedWrite && sa->SharedWrite < 255)
      sa->SharedWrite++;
    if (req.sharedDelete && sa->SharedDelete < 255)
      sa->SharedDelete++;
    g_shareAccessMap[ShareAccessKey(fileObject, shareAccessPtr)] = req;
  }
  return STATUS_SUCCESS;
}

void IoSetShareAccess(uint32_t desiredAccess, uint32_t desiredShareAccess,
                      uint32_t fileObject, uint32_t shareAccessPtr) {
  auto &gmem = mcla::kernel::g_memory;
  if (!shareAccessPtr || !gmem.base ||
      static_cast<uint64_t>(shareAccessPtr) + sizeof(XShareAccess) >
          gmem.size) {
    return;
  }

  const ShareAccessRecord req =
      DecodeShareRequest(desiredAccess, desiredShareAccess);
  std::lock_guard<std::mutex> lk(g_shareAccessLock);
  auto *sa = static_cast<XShareAccess *>(gmem.Translate(shareAccessPtr));
  std::memset(sa, 0, sizeof(XShareAccess));
  if (req.readAccess || req.writeAccess || req.deleteAccess) {
    sa->OpenCount = 1;
    sa->Readers = req.readAccess ? 1 : 0;
    sa->Writers = req.writeAccess ? 1 : 0;
    sa->Deleters = req.deleteAccess ? 1 : 0;
    sa->SharedRead = req.sharedRead ? 1 : 0;
    sa->SharedWrite = req.sharedWrite ? 1 : 0;
    sa->SharedDelete = req.sharedDelete ? 1 : 0;
    g_shareAccessMap[ShareAccessKey(fileObject, shareAccessPtr)] = req;
  }
}

void IoRemoveShareAccess(uint32_t fileObject, uint32_t shareAccessPtr) {
  auto &gmem = mcla::kernel::g_memory;
  if (!shareAccessPtr || !gmem.base ||
      static_cast<uint64_t>(shareAccessPtr) + sizeof(XShareAccess) >
          gmem.size) {
    return;
  }

  std::lock_guard<std::mutex> lk(g_shareAccessLock);
  auto *sa = static_cast<XShareAccess *>(gmem.Translate(shareAccessPtr));
  const auto it = g_shareAccessMap.find(ShareAccessKey(fileObject, shareAccessPtr));
  if (it != g_shareAccessMap.end()) {
    const ShareAccessRecord &r = it->second;
    if (sa->OpenCount > 0)
      sa->OpenCount--;
    if (r.readAccess && sa->Readers > 0)
      sa->Readers--;
    if (r.writeAccess && sa->Writers > 0)
      sa->Writers--;
    if (r.deleteAccess && sa->Deleters > 0)
      sa->Deleters--;
    if (r.sharedRead && sa->SharedRead > 0)
      sa->SharedRead--;
    if (r.sharedWrite && sa->SharedWrite > 0)
      sa->SharedWrite--;
    if (r.sharedDelete && sa->SharedDelete > 0)
      sa->SharedDelete--;
    g_shareAccessMap.erase(it);
  } else if (sa->OpenCount > 0) {
    sa->OpenCount--;
  }
}

namespace {

std::atomic<uint64_t> g_synthXnetAttempts{0};
std::atomic<uint64_t> g_synthXnetOutcomes{0};
std::atomic<uint64_t> g_synthXnetParamsCaptured{0};
std::atomic<uint32_t> g_synthXnetSizeOfStruct{0};
std::atomic<uint32_t> g_synthXnetFlags{0};

constexpr uint32_t kXnetStartupParamsBytes = 13u;

constexpr uint32_t kXnetXnAddrBytes = 36u;
const uint8_t kXnetZeroes[kXnetXnAddrBytes] = {};
}

uint32_t NetDll_XNetStartup(uint32_t dllSelector, const void *xnaddr) {
  const uint64_t attempt =
      g_synthXnetAttempts.fetch_add(1, std::memory_order_relaxed) + 1;

  bool paramsRead = false;
  if (xnaddr != nullptr) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t guestAddr = mem.MapVirtual(xnaddr);
    uint8_t params[kXnetStartupParamsBytes] = {};
    if (guestAddr != 0 && mem.ReadBytes(guestAddr, params, sizeof(params))) {
      paramsRead = true;
      g_synthXnetSizeOfStruct.store(params[0], std::memory_order_relaxed);
      g_synthXnetFlags.store(params[1], std::memory_order_relaxed);
      g_synthXnetParamsCaptured.fetch_add(1, std::memory_order_relaxed);
    }
  }

  if (attempt <= 8 || (attempt % 200) == 0) {
    const uint32_t glr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    MCLA_LOG_WARN(
        "SYNTH-XNET #{} op=XNetStartup attempts={} outcomes={} "
        "params_captured={} sizeOfStruct={} flags={} selector={:08X} "
        "paramsRead={} -> returning 0 (SUCCESS) with NOTHING started behind it "
        "glr={:08X}",
        attempt, attempt,
        g_synthXnetOutcomes.load(std::memory_order_relaxed),
        g_synthXnetParamsCaptured.load(std::memory_order_relaxed),
        g_synthXnetSizeOfStruct.load(std::memory_order_relaxed),
        g_synthXnetFlags.load(std::memory_order_relaxed), dllSelector,
        paramsRead ? 1 : 0, glr);
  }
  g_synthXnetOutcomes.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

uint32_t NetDll_XNetGetTitleXnAddr(uint32_t dllSelector, void *xnaddr) {
  const uint64_t attempt =
      g_synthXnetAttempts.fetch_add(1, std::memory_order_relaxed) + 1;

  bool zeroed = false;
  if (xnaddr != nullptr) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t guestAddr = mem.MapVirtual(xnaddr);
    if (guestAddr != 0) {
      zeroed = mem.WriteBytes(guestAddr, kXnetZeroes, kXnetXnAddrBytes);
    }
  }

  if (attempt <= 8 || (attempt % 200) == 0) {
    const uint32_t glr =
        g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    MCLA_LOG_WARN(
        "SYNTH-XNET #{} op=XNetGetTitleXnAddr attempts={} outcomes={} "
        "selector={:08X} xnaddr_zeroed={} -> returning 4 (XNET_GET_XNADDR_STATIC; no address, no "
        "server, no MAC) glr={:08X}",
        attempt, attempt,
        g_synthXnetOutcomes.load(std::memory_order_relaxed), dllSelector,
        zeroed ? 1 : 0, glr);
  }
  g_synthXnetOutcomes.fetch_add(1, std::memory_order_relaxed);

  return 4;
}

uint32_t KeWaitForMultipleObjects(uint32_t Count,
                                  xpointer<XDISPATCHER_HEADER> *Objects,
                                  uint32_t WaitType, uint32_t WaitReason,
                                  uint32_t WaitMode, uint32_t Alertable,
                                  be<int64_t> *Timeout) {
  (void)WaitReason;
  (void)WaitMode;
  const uint64_t timeout = GuestTimeoutToMilliseconds(Timeout);

  {
    static std::atomic<uint32_t> s_waitCensus{0};
    const uint32_t n = s_waitCensus.fetch_add(1) + 1;
    if (n <= 60 || (n % 5000) == 0) {
      const char* tclass = (timeout == 0) ? "poll" : (timeout == INFINITE) ? "inf" : "finite";
      uint32_t obj0 = Objects ? static_cast<uint32_t>(
                                  reinterpret_cast<uintptr_t>(Objects[0].get()))
                            : 0;
      MCLA_LOG_INFO("PARK-CENSUS[KWFMULTI] #{:04} tid={:08X} cnt={} obj0={:08X} class={} lr={:08X}",
                    n, GetCurrentThreadId(), Count, obj0, tclass,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  {
    static std::atomic<uint32_t> s_parkLogs4{0};
    uint32_t mainId = g_mainGuestThreadId.load();
    if (mainId != 0 && GetCurrentThreadId() == mainId &&
        s_parkLogs4.fetch_add(1) < 200) {
      MCLA_LOG_INFO("[main-park] KeWaitForMultipleObjects count={} waitType={} "
                    "obj0={:08X} lr={:08X}",
                    Count, WaitType,
                    Objects ? static_cast<uint32_t>(
                                  reinterpret_cast<uintptr_t>(Objects[0].get()))
                            : 0,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  if (Count == 0 || Count > 64 || !Objects || WaitType > 1)
    return STATUS_INVALID_PARAMETER;

  KernelObject *objs[64]{};
  for (uint32_t i = 0; i < Count; ++i) {
    xpointer<XDISPATCHER_HEADER> obj = Objects[i];
    if (!obj) {
      objs[i] = nullptr;
      continue;
    }
    if (KernelObject *canonical = LookupKernelObjectByDispatcher(*obj)) {
      objs[i] = canonical;
      continue;
    }
    switch (obj->Type) {
    case 0:
    case 1: {
      KernelObject *sem = TryQueryKernelObject<Semaphore>(*obj);
      objs[i] = sem ? sem : QueryKernelObject<Event>(*obj);
      break;
    }
    case 5:
      objs[i] = QueryKernelObject<Semaphore>(*obj);
      break;
    default:
      MCLA_LOG_WARN("KeWaitForMultipleObjects: unrecognized object type={} lr={:08X}",
                    obj->Type,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
      return STATUS_INVALID_HANDLE;
    }
  }

  return WaitForMultipleKernelObjects(Count, objs, WaitType, Alertable != 0,
                                      timeout);
}

uint32_t KeRaiseIrqlToDpcLevel() {
  const uint32_t oldIrql = HostRaiseIrql(kIrqlDpc);
  {
    static std::atomic<uint32_t> s_raise{0};
    const uint32_t n = s_raise.fetch_add(1) + 1;
    if (n <= 40 || (n % 5000) == 0)
      MCLA_LOG_INFO("IRQL-RAISE #{} old_irql={} new_irql={} lr={:08X}", n,
                    oldIrql, static_cast<unsigned>(kIrqlDpc),
                    g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0);
  }
  return oldIrql;
}

void KfLowerIrql(uint32_t oldIrql) {
  HostLowerIrql(static_cast<uint8_t>(oldIrql & 0xFF));
  {
    static std::atomic<uint32_t> s_lower{0};
    const uint32_t n = s_lower.fetch_add(1) + 1;
    if (n <= 40 || (n % 5000) == 0)
      MCLA_LOG_INFO("IRQL-LOWER #{} old_irql={} now={} lr={:08X}", n, oldIrql,
                    static_cast<unsigned>(HostCurrentIrql()),
                    g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0);
  }
}

extern "C" uint32_t KeReleaseSemaphore(XKSEMAPHORE *semaphore, uint32_t increment,
                            uint32_t adjustment, uint32_t wait) {

  {
    static std::atomic<uint32_t> s_signalLogs2{0};
    const uint32_t n = s_signalLogs2.fetch_add(1) + 1;
    if (n <= 40 || (n % 2000) == 0) {
      MCLA_LOG_INFO(
          "SIGNAL KeReleaseSemaphore obj={:08X} inc={} adj={} lr={:08X}",
          static_cast<uint32_t>(reinterpret_cast<uintptr_t>(semaphore)),
          increment, adjustment,
          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  {
    static std::atomic<uint32_t> s_typeRelLogs2{0};
    const uint32_t n = s_typeRelLogs2.fetch_add(1) + 1;
    if (n <= 60 || (n % 5000) == 0) {
      const uint32_t hdrAddr = static_cast<uint32_t>(
          reinterpret_cast<const uint8_t *>(&semaphore->Header) -
          mcla::kernel::g_memory.base);
      const uint8_t hdrType = semaphore->Header.Type;
      MCLA_LOG_INFO("TYPE-CENSUS[REL] #{:04} obj={:08X} type={:02X} site=release res=QueryKernelObject(Semaphore) lr={:08X}",
                    n, hdrAddr, hdrType,
                    static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    }
  }

  Semaphore *sem = QueryKernelObject<Semaphore>(semaphore->Header);
  sem->Release(adjustment, nullptr);

  NotifyWaitMultipleGeneration();

  return STATUS_SUCCESS;
}

uint32_t XAudioGetVoiceCategoryVolume(uint32_t Driver, be<uint32_t> *Volume) {

  (void)Driver;
  if (Volume) *Volume = 0;
  return 0;
}

uint32_t XAudioGetVoiceCategoryVolumeChangeMask(uint32_t Driver,
                                                be<uint32_t> *Mask) {
  *Mask = 0;
  return 0;
}

uint32_t KeResumeThread(uint32_t object) {
  GuestThreadHandle *th = ResolveGuestThreadArg(object);
  if (!th) {
    MCLA_LOG_WARN("KE-RESUME: object={:08X} is not a guest thread - not resumed lr={:08X}",
                  object, static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
    return 0;
  }
  th->suspended = false;
  th->suspended.notify_all();
  return 0;
}

void KeInitializeSemaphore(XKSEMAPHORE *semaphore, uint32_t count,
                           uint32_t limit) {
  semaphore->Header.Type = 5;
  semaphore->Header.SignalState.set(count);
  semaphore->Limit.set(limit);

  (void)QueryKernelObject<Semaphore>(semaphore->Header);
}

void XMAReleaseContext(uint32_t contextPtr) {
  apu::XmaReleaseContext(contextPtr);
}

uint32_t XMACreateContext(be<uint32_t> *outContext) {
  uint32_t ptr = 0;
  if (!apu::XmaCreateContext(&ptr)) {
    if (outContext) *outContext = 0;
    return 0;
  }
  if (outContext) *outContext = ptr;
  return ptr;
}

uint32_t XAudioRegisterRenderDriverClient(be<uint32_t> *callback,
                                          be<uint32_t> *driver) {
  MCLA_LOG_DEBUG("[AUDIO-TRACE] XAudioRegisterRenderDriverClient called: callbackPtr={} driverPtr={}",
                 (void*)callback, (void*)driver);
  if (callback) {
    MCLA_LOG_DEBUG("[AUDIO-TRACE]   callback[0]=0x{:08X} callback[1]=0x{:08X}",
                   (uint32_t)callback[0], (uint32_t)callback[1]);
  } else {
    MCLA_LOG_DEBUG("[AUDIO-TRACE]   callback is null");
  }
  if (driver) {
    if (callback) {
      *driver = apu::RegisterClient(callback[0], callback[1]);
      MCLA_LOG_DEBUG("[AUDIO-TRACE]   registered, driver handle set to 0x{:08X}", (uint32_t)*driver);
    } else {
      *driver = apu::RegisterClient(0, 0);
      MCLA_LOG_DEBUG("[AUDIO-TRACE]   registered with null callback, driver handle set to 0x{:08X}", (uint32_t)*driver);
    }
  } else {
    MCLA_LOG_DEBUG("[AUDIO-TRACE]   driver ptr is null, cannot return handle");
  }
  return 0;
}

uint32_t XAudioUnregisterRenderDriverClient(uint32_t driver) {
  (void)driver;
  apu::UnregisterClient();
  return 0;
}

uint32_t XAudioSubmitRenderDriverFrame(uint32_t driver, void *samples) {
  (void)driver;
  apu::SubmitFrames(samples);
  return 0;
}

uint32_t XAudioGetSpeakerConfig(be<uint32_t> *config) {
  if (config) {
    *config = 0x00010001;
  }
  return 0;
}

GUEST_FUNCTION_HOOK(__imp__XGetVideoMode, VdQueryVideoMode);
GUEST_FUNCTION_HOOK(__imp__XNotifyGetNext, XNotifyGetNext);
GUEST_FUNCTION_HOOK(__imp__XGetGameRegion, XGetGameRegion);
GUEST_FUNCTION_HOOK(__imp__XMsgStartIORequest, XMsgStartIORequest);
GUEST_FUNCTION_HOOK(__imp__XamUserGetSigninState, XamUserGetSigninState);
GUEST_FUNCTION_HOOK(__imp__XamGetSystemVersion, XamGetSystemVersion);
GUEST_FUNCTION_HOOK(__imp__XamContentCreateEx, XamContentCreateEx);
GUEST_FUNCTION_HOOK(__imp__XamContentDelete, XamContentDelete);
GUEST_FUNCTION_HOOK(__imp__XamContentClose, XamContentClose);
GUEST_FUNCTION_HOOK(__imp__XamContentGetCreator, XamContentGetCreator);
GUEST_FUNCTION_HOOK(__imp__XamContentCreateEnumerator,
                    XamContentCreateEnumerator);
GUEST_FUNCTION_HOOK(__imp__XamContentGetDeviceState, XamContentGetDeviceState);
GUEST_FUNCTION_HOOK(__imp__XamContentGetDeviceData, XamContentGetDeviceData);
GUEST_FUNCTION_HOOK(__imp__XamEnumerate, XamEnumerate);
GUEST_FUNCTION_HOOK(__imp__XamNotifyCreateListener, XamNotifyCreateListener);
GUEST_FUNCTION_HOOK(__imp__XamUserGetSigninInfo, XamUserGetSigninInfo);
GUEST_FUNCTION_HOOK(__imp__XamShowSigninUI, XamShowSigninUI);
GUEST_FUNCTION_HOOK(__imp__XamShowDeviceSelectorUI, XamShowDeviceSelectorUI);
GUEST_FUNCTION_HOOK(__imp__XamShowMessageBoxUI, XamShowMessageBoxUI);
GUEST_FUNCTION_HOOK(__imp__XamShowDirtyDiscErrorUI, XamShowDirtyDiscErrorUI);
GUEST_FUNCTION_HOOK(__imp__XamEnableInactivityProcessing,
                    XamEnableInactivityProcessing);
GUEST_FUNCTION_HOOK(__imp__XamResetInactivity, XamResetInactivity);
GUEST_FUNCTION_HOOK(__imp__XamShowMessageBoxUIEx, XamShowMessageBoxUIEx);
GUEST_FUNCTION_HOOK(__imp__XGetLanguage, XGetLanguage);
GUEST_FUNCTION_HOOK(__imp__XGetAVPack, XGetAVPack);
GUEST_FUNCTION_HOOK(__imp__XamLoaderTerminateTitle, XamLoaderTerminateTitle);

GUEST_FUNCTION_HOOK(__imp__XamGetExecutionId, XamGetExecutionId);
GUEST_FUNCTION_HOOK(__imp__XamLoaderLaunchTitle, XamLoaderLaunchTitle);
GUEST_FUNCTION_HOOK(__imp__XamLoaderMediaGetInfo, XamLoaderMediaGetInfo);
GUEST_FUNCTION_HOOK(__imp__XamLoaderGetDvdTrayState, XamLoaderGetDvdTrayState);
GUEST_FUNCTION_HOOK(__imp__NtOpenFile, NtOpenFile);
GUEST_FUNCTION_HOOK(__imp__RtlInitAnsiString, RtlInitAnsiString);
GUEST_FUNCTION_HOOK(__imp__NtCreateFile, NtCreateFile);
GUEST_FUNCTION_HOOK(__imp__NtClose, NtClose);
GUEST_FUNCTION_HOOK(__imp__NtSetInformationFile, NtSetInformationFile);
GUEST_FUNCTION_HOOK(__imp__FscSetCacheElementCount, FscSetCacheElementCount);
GUEST_FUNCTION_HOOK(__imp__NtWaitForSingleObjectEx, NtWaitForSingleObjectEx);
GUEST_FUNCTION_HOOK(__imp__NtWriteFile, NtWriteFile);
GUEST_FUNCTION_HOOK(__imp__ExGetXConfigSetting, ExGetXConfigSetting);
GUEST_FUNCTION_HOOK(__imp__NtQueryVirtualMemory, NtQueryVirtualMemory);
GUEST_FUNCTION_HOOK(__imp__MmQueryStatistics, MmQueryStatistics);
GUEST_FUNCTION_HOOK(__imp__NtCreateEvent, NtCreateEvent);
GUEST_FUNCTION_HOOK(__imp__XexCheckExecutablePrivilege,
                    XexCheckExecutablePrivilege);
GUEST_FUNCTION_HOOK(__imp__DbgPrint, DbgPrint);
GUEST_FUNCTION_HOOK(__imp____C_specific_handler, __C_specific_handler_x);
GUEST_FUNCTION_HOOK(__imp__RtlNtStatusToDosError, RtlNtStatusToDosError);
GUEST_FUNCTION_HOOK(__imp__XexGetProcedureAddress, XexGetProcedureAddress);
GUEST_FUNCTION_HOOK(__imp__XexGetModuleSection, XexGetModuleSection);
GUEST_FUNCTION_HOOK(__imp__RtlUnicodeToMultiByteN, RtlUnicodeToMultiByteN);
GUEST_FUNCTION_HOOK(__imp__KeDelayExecutionThread, KeDelayExecutionThread);
GUEST_FUNCTION_HOOK(__imp__ExFreePool, ExFreePool);

GUEST_FUNCTION_HOOK(__imp__NtQueryVolumeInformationFile,
                    NtQueryVolumeInformationFile);
GUEST_FUNCTION_HOOK(__imp__NtQueryDirectoryFile, NtQueryDirectoryFile);
GUEST_FUNCTION_HOOK(__imp__NtReadFileScatter, NtReadFileScatter);
GUEST_FUNCTION_HOOK(__imp__NtReadFile, NtReadFile);
GUEST_FUNCTION_HOOK(__imp__NtDuplicateObject, NtDuplicateObject);
GUEST_FUNCTION_HOOK(__imp__NtAllocateVirtualMemory, NtAllocateVirtualMemory);
GUEST_FUNCTION_HOOK(__imp__NtFreeVirtualMemory, NtFreeVirtualMemory);
GUEST_FUNCTION_HOOK(__imp__ObDereferenceObject, ObDereferenceObject);
GUEST_FUNCTION_HOOK(__imp__KeSetBasePriorityThread, KeSetBasePriorityThread);
GUEST_FUNCTION_HOOK(__imp__ObReferenceObjectByHandle,
                    ObReferenceObjectByHandle);
GUEST_FUNCTION_HOOK(__imp__KeQueryBasePriorityThread,
                    KeQueryBasePriorityThread);
GUEST_FUNCTION_HOOK(__imp__NtSuspendThread, NtSuspendThread);
GUEST_FUNCTION_HOOK(__imp__KeSetAffinityThread, KeSetAffinityThread);
GUEST_FUNCTION_HOOK(__imp__RtlLeaveCriticalSection, RtlLeaveCriticalSection);
GUEST_FUNCTION_HOOK(__imp__RtlEnterCriticalSection, RtlEnterCriticalSection);
GUEST_FUNCTION_HOOK(__imp__RtlImageXexHeaderField, RtlImageXexHeaderField);
GUEST_FUNCTION_HOOK(__imp__HalReturnToFirmware, HalReturnToFirmware);
GUEST_FUNCTION_HOOK(__imp__RtlFillMemoryUlong, RtlFillMemoryUlong);
GUEST_FUNCTION_HOOK(__imp__KeBugCheckEx, KeBugCheckEx);
GUEST_FUNCTION_HOOK(__imp__KeGetCurrentProcessType, KeGetCurrentProcessType);
GUEST_FUNCTION_HOOK(__imp__RtlCompareMemoryUlong, RtlCompareMemoryUlong);
GUEST_FUNCTION_HOOK(__imp__RtlInitializeCriticalSection,
                    RtlInitializeCriticalSection);

PPC_FUNC(__imp__RtlRaiseException) { RtlRaiseException_x(ctx, base); }
GUEST_FUNCTION_HOOK(__imp__KfReleaseSpinLock, KfReleaseSpinLock);
GUEST_FUNCTION_HOOK(__imp__KfAcquireSpinLock, KfAcquireSpinLock);
GUEST_FUNCTION_HOOK(__imp__KeQueryPerformanceFrequency,
                    KeQueryPerformanceFrequency);
GUEST_FUNCTION_HOOK(__imp__MmFreePhysicalMemory, MmFreePhysicalMemory);
GUEST_FUNCTION_HOOK(__imp__VdPersistDisplay, VdPersistDisplay);

extern "C" void Hooked_VdSwap(PPCContext &ctx, unsigned char *base);
PPC_FUNC(__imp__VdSwap) { Hooked_VdSwap(ctx, base); }
GUEST_FUNCTION_HOOK(__imp__VdGetSystemCommandBuffer, VdGetSystemCommandBuffer);
GUEST_FUNCTION_HOOK(__imp__KeReleaseSpinLockFromRaisedIrql,
                    KeReleaseSpinLockFromRaisedIrql);
GUEST_FUNCTION_HOOK(__imp__KeAcquireSpinLockAtRaisedIrql,
                    KeAcquireSpinLockAtRaisedIrql);
GUEST_FUNCTION_HOOK(__imp__KiApcNormalRoutineNop, KiApcNormalRoutineNop);
GUEST_FUNCTION_HOOK(__imp__VdEnableRingBufferRPtrWriteBack,
                    VdEnableRingBufferRPtrWriteBack);
GUEST_FUNCTION_HOOK(__imp__VdInitializeRingBuffer, VdInitializeRingBuffer);
GUEST_FUNCTION_HOOK(__imp__MmGetPhysicalAddress, MmGetPhysicalAddress);
GUEST_FUNCTION_HOOK(__imp__VdSetSystemCommandBufferGpuIdentifierAddress,
                    VdSetSystemCommandBufferGpuIdentifierAddress);
GUEST_FUNCTION_HOOK(__imp__ExRegisterTitleTerminateNotification,
                    ExRegisterTitleTerminateNotification);
GUEST_FUNCTION_HOOK(__imp__VdShutdownEngines, VdShutdownEngines);
GUEST_FUNCTION_HOOK(__imp__VdQueryVideoMode, VdQueryVideoMode);
GUEST_FUNCTION_HOOK(__imp__VdGetCurrentDisplayInformation,
                    VdGetCurrentDisplayInformation);
GUEST_FUNCTION_HOOK(__imp__VdSetDisplayMode, VdSetDisplayMode);
GUEST_FUNCTION_HOOK(__imp__VdSetGraphicsInterruptCallback,
                    VdSetGraphicsInterruptCallback);
GUEST_FUNCTION_HOOK(__imp__VdInitializeEngines, VdInitializeEngines);
GUEST_FUNCTION_HOOK(__imp__VdIsHSIOTrainingSucceeded,
                    VdIsHSIOTrainingSucceeded);
GUEST_FUNCTION_HOOK(__imp__VdGetCurrentDisplayGamma, VdGetCurrentDisplayGamma);
GUEST_FUNCTION_HOOK(__imp__VdQueryVideoFlags, VdQueryVideoFlags);
GUEST_FUNCTION_HOOK(__imp__VdCallGraphicsNotificationRoutines,
                    VdCallGraphicsNotificationRoutines);
GUEST_FUNCTION_HOOK(__imp__VdInitializeScalerCommandBuffer,
                    VdInitializeScalerCommandBuffer);
GUEST_FUNCTION_HOOK(__imp__KeLeaveCriticalRegion, KeLeaveCriticalRegion);
GUEST_FUNCTION_HOOK(__imp__VdRetrainEDRAM, VdRetrainEDRAM);
GUEST_FUNCTION_HOOK(__imp__VdRetrainEDRAMWorker, VdRetrainEDRAMWorker);
GUEST_FUNCTION_HOOK(__imp__KeEnterCriticalRegion, KeEnterCriticalRegion);
GUEST_FUNCTION_HOOK(__imp__ObDeleteSymbolicLink, ObDeleteSymbolicLink);
GUEST_FUNCTION_HOOK(__imp__ObCreateSymbolicLink, ObCreateSymbolicLink);
GUEST_FUNCTION_HOOK(__imp__MmQueryAddressProtect, MmQueryAddressProtect);
GUEST_FUNCTION_HOOK(__imp__VdEnableDisableClockGating,
                    VdEnableDisableClockGating);
GUEST_FUNCTION_HOOK(__imp__KeBugCheck, KeBugCheck);
GUEST_FUNCTION_HOOK(__imp__KeLockL2, KeLockL2);
GUEST_FUNCTION_HOOK(__imp__KeUnlockL2, KeUnlockL2);
GUEST_FUNCTION_HOOK(__imp__KeSetEvent, KeSetEvent);
GUEST_FUNCTION_HOOK(__imp__KeResetEvent, KeResetEvent);
uint32_t KeWaitForSingleObject(XDISPATCHER_HEADER *Object, uint32_t WaitReason, uint32_t WaitMode, bool Alertable,
                               be<int64_t> *Timeout) {
  return KeWaitForSingleObjectImpl(Object, WaitReason, WaitMode, Alertable, Timeout);
}
GUEST_FUNCTION_HOOK(__imp__KeWaitForSingleObject, KeWaitForSingleObject);
GUEST_FUNCTION_HOOK(__imp__KeTlsGetValue, KeTlsGetValue);
GUEST_FUNCTION_HOOK(__imp__KeTlsSetValue, KeTlsSetValue);
GUEST_FUNCTION_HOOK(__imp__KeTlsAlloc, KeTlsAlloc);
GUEST_FUNCTION_HOOK(__imp__KeTlsFree, KeTlsFree);
GUEST_FUNCTION_HOOK(__imp__XMsgInProcessCall, XMsgInProcessCall);
GUEST_FUNCTION_HOOK(__imp__XamUserReadProfileSettings,
                    XamUserReadProfileSettings);
GUEST_FUNCTION_HOOK(__imp__NetDll_WSAStartup, NetDll_WSAStartup);
GUEST_FUNCTION_HOOK(__imp__NetDll_WSACleanup, NetDll_WSACleanup);
GUEST_FUNCTION_HOOK(__imp__NetDll_socket, NetDll_socket);
GUEST_FUNCTION_HOOK(__imp__NetDll_closesocket, NetDll_closesocket);
GUEST_FUNCTION_HOOK(__imp__NetDll_setsockopt, NetDll_setsockopt);
GUEST_FUNCTION_HOOK(__imp__NetDll_bind, NetDll_bind);
GUEST_FUNCTION_HOOK(__imp__NetDll_connect, NetDll_connect);
GUEST_FUNCTION_HOOK(__imp__NetDll_listen, NetDll_listen);
GUEST_FUNCTION_HOOK(__imp__NetDll_accept, NetDll_accept);
GUEST_FUNCTION_HOOK(__imp__NetDll_select, NetDll_select);
GUEST_FUNCTION_HOOK(__imp__NetDll_recv, NetDll_recv);
GUEST_FUNCTION_HOOK(__imp__NetDll_send, NetDll_send);

GUEST_FUNCTION_HOOK(__imp__XMsgStartIORequestEx, XMsgStartIORequestEx);
GUEST_FUNCTION_HOOK(__imp__XamInputGetCapabilities, XamInputGetCapabilities);
GUEST_FUNCTION_HOOK(__imp__XamInputGetState, XamInputGetState);
GUEST_FUNCTION_HOOK(__imp__XamInputSetState, XamInputSetState);
GUEST_FUNCTION_HOOK(__imp__XexGetModuleHandle, XexGetModuleHandle);
GUEST_FUNCTION_HOOK(__imp__XexLoadImage, XexLoadImage);
GUEST_FUNCTION_HOOK(__imp__XexLoadImageHeaders, XexLoadImageHeaders);
GUEST_FUNCTION_HOOK(__imp__XexUnloadImage, XexUnloadImage);
GUEST_FUNCTION_HOOK(__imp__XexCheckExecutablePages, XexCheckExecutablePages);
GUEST_FUNCTION_HOOK(__imp__RtlTryEnterCriticalSection,
                    RtlTryEnterCriticalSection);
GUEST_FUNCTION_HOOK(__imp__RtlInitializeCriticalSectionAndSpinCount,
                    RtlInitializeCriticalSectionAndSpinCount);
GUEST_FUNCTION_HOOK(__imp__XeCryptBnQwBeSigVerify, XeCryptBnQwBeSigVerify);
GUEST_FUNCTION_HOOK(__imp__XeKeysGetKey, XeKeysGetKey);
GUEST_FUNCTION_HOOK(__imp__XeCryptRotSumSha, XeCryptRotSumSha);
GUEST_FUNCTION_HOOK(__imp__XeCryptSha, XeCryptSha);
GUEST_FUNCTION_HOOK(__imp__KeEnableFpuExceptions, KeEnableFpuExceptions);
GUEST_FUNCTION_HOOK(__imp__RtlUnwind, RtlUnwind_x);
GUEST_FUNCTION_HOOK(__imp__RtlCaptureContext, RtlCaptureContext_x);
GUEST_FUNCTION_HOOK(__imp__NtQueryFullAttributesFile,
                    NtQueryFullAttributesFile);
GUEST_FUNCTION_HOOK(__imp__RtlMultiByteToUnicodeN, RtlMultiByteToUnicodeN);
GUEST_FUNCTION_HOOK(__imp__DbgBreakPoint, DbgBreakPoint);
GUEST_FUNCTION_HOOK(__imp__MmQueryAllocationSize, MmQueryAllocationSize);
GUEST_FUNCTION_HOOK(__imp__NtClearEvent, NtClearEvent);
GUEST_FUNCTION_HOOK(__imp__NtResumeThread, NtResumeThread);
GUEST_FUNCTION_HOOK(__imp__NtSetEvent, NtSetEvent);
GUEST_FUNCTION_HOOK(__imp__NtCreateSemaphore, NtCreateSemaphore);
GUEST_FUNCTION_HOOK(__imp__NtReleaseSemaphore, NtReleaseSemaphore);
GUEST_FUNCTION_HOOK(__imp__NtWaitForMultipleObjectsEx,
                    NtWaitForMultipleObjectsEx);
GUEST_FUNCTION_HOOK(__imp__RtlCompareStringN, RtlCompareStringN);
GUEST_FUNCTION_HOOK(__imp__NtFlushBuffersFile, NtFlushBuffersFile);
GUEST_FUNCTION_HOOK(__imp__KeQuerySystemTime, KeQuerySystemTime);
GUEST_FUNCTION_HOOK(__imp__RtlTimeToTimeFields, RtlTimeToTimeFields);
GUEST_FUNCTION_HOOK(__imp__RtlFreeAnsiString, RtlFreeAnsiString);
GUEST_FUNCTION_HOOK(__imp__RtlUnicodeStringToAnsiString,
                    RtlUnicodeStringToAnsiString);
GUEST_FUNCTION_HOOK(__imp__RtlInitUnicodeString, RtlInitUnicodeString);
GUEST_FUNCTION_HOOK(__imp__ExTerminateThread, ExTerminateThread);
GUEST_FUNCTION_HOOK(__imp__ExCreateThread, ExCreateThread);
GUEST_FUNCTION_HOOK(__imp__IoInvalidDeviceRequest, IoInvalidDeviceRequest);
GUEST_FUNCTION_HOOK(__imp__ObReferenceObject, ObReferenceObject);
GUEST_FUNCTION_HOOK(__imp__IoCreateDevice, IoCreateDevice);
GUEST_FUNCTION_HOOK(__imp__IoDeleteDevice, IoDeleteDevice);
GUEST_FUNCTION_HOOK(__imp__ExAllocatePoolTypeWithTag,
                    ExAllocatePoolTypeWithTag);
GUEST_FUNCTION_HOOK(__imp__RtlTimeFieldsToTime, RtlTimeFieldsToTime);
GUEST_FUNCTION_HOOK(__imp__IoCompleteRequest, IoCompleteRequest);
GUEST_FUNCTION_HOOK(__imp__RtlUpcaseUnicodeChar, RtlUpcaseUnicodeChar);
GUEST_FUNCTION_HOOK(__imp__ObIsTitleObject, ObIsTitleObject);
GUEST_FUNCTION_HOOK(__imp__IoCheckShareAccess, IoCheckShareAccess);
GUEST_FUNCTION_HOOK(__imp__IoSetShareAccess, IoSetShareAccess);
GUEST_FUNCTION_HOOK(__imp__IoRemoveShareAccess, IoRemoveShareAccess);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetStartup, NetDll_XNetStartup);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetGetTitleXnAddr,
                    NetDll_XNetGetTitleXnAddr);
GUEST_FUNCTION_HOOK(__imp__KeWaitForMultipleObjects, KeWaitForMultipleObjects);
GUEST_FUNCTION_HOOK(__imp__KeRaiseIrqlToDpcLevel, KeRaiseIrqlToDpcLevel);
GUEST_FUNCTION_HOOK(__imp__StfsControlDevice, StfsControlDevice);
GUEST_FUNCTION_HOOK(__imp__StfsCreateDevice, StfsCreateDevice);
GUEST_FUNCTION_HOOK(__imp__KfLowerIrql, KfLowerIrql);
GUEST_FUNCTION_HOOK(__imp__KeReleaseSemaphore, KeReleaseSemaphore);
GUEST_FUNCTION_HOOK(__imp__XAudioGetVoiceCategoryVolume,
                    XAudioGetVoiceCategoryVolume);
GUEST_FUNCTION_HOOK(__imp__XAudioGetVoiceCategoryVolumeChangeMask,
                    XAudioGetVoiceCategoryVolumeChangeMask);
GUEST_FUNCTION_HOOK(__imp__KeResumeThread, KeResumeThread);
GUEST_FUNCTION_HOOK(__imp__KeInitializeSemaphore, KeInitializeSemaphore);
GUEST_FUNCTION_HOOK(__imp__XMAReleaseContext, XMAReleaseContext);
GUEST_FUNCTION_HOOK(__imp__XMACreateContext, XMACreateContext);
GUEST_FUNCTION_HOOK(sub_821305B8, sub_821305B8_NoOp);

uint32_t XexLoadImage(uint32_t moduleNamePtr, uint32_t moduleFlags,
                      uint32_t minVersion, be<uint32_t> *hModuleOut) {
  (void)moduleFlags;
  (void)minVersion;
  if (hModuleOut) {
    hModuleOut->set(0);
  }

  char name[256] = {};
  if (!moduleNamePtr || !GuestReadCString(moduleNamePtr, name, sizeof(name)) ||
      name[0] == '\0') {
    return STATUS_INVALID_PARAMETER;
  }

  if (const mcla::kernel::XexConsoleModule *module =
          XexFindConsoleModuleByName(name)) {
    if (hModuleOut) {
      const uint32_t index =
          static_cast<uint32_t>(module - mcla::kernel::kXexConsoleModules);
      hModuleOut->set(kXexSystemModuleHandleBase + index);
    }
    return STATUS_SUCCESS;
  }

  if (XexEndsWithDefaultXex(name)) {
    if (hModuleOut) {
      const uint32_t exeLdr =
          s_executableLdrVa.load(std::memory_order_acquire);
      hModuleOut->set(exeLdr ? exeLdr : kXexExecutableModuleHandle);
    }
    return STATUS_SUCCESS;
  }

  return 0xC000000Fu;
}

uint32_t XexLoadImageHeaders(XANSI_STRING *moduleName, uint32_t bufferOut,
                             uint32_t bufferSize) {
  auto &gmem = mcla::kernel::g_memory;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!moduleName || !bufferOut || !gmem.base ||
      static_cast<uint64_t>(bufferOut) + bufferSize > gmem.size) {
    return STATUS_INVALID_PARAMETER;
  }
  if (bufferSize < 0x18u) {
    return 0xC0000023u;
  }

  const uint32_t namePtr = moduleName->Buffer.ptr;
  const uint16_t nameLen = std::min<uint16_t>(moduleName->Length, 511u);
  if (!namePtr || nameLen == 0 ||
      static_cast<uint64_t>(namePtr) + nameLen > gmem.size) {
    return STATUS_INVALID_PARAMETER;
  }
  std::string guestPath(nameLen, '\0');
  if (!mem.ReadBytes(namePtr, guestPath.data(), nameLen)) {
    return STATUS_INVALID_PARAMETER;
  }

  const std::string virtualPath = mcla::vfs::GuestPathToVirtual(guestPath);
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh{};
  if (vfs.OpenFile(virtualPath, fh)) {
    uint8_t probe[0x18] = {};
    fh.position = 0;
    size_t got = 0;
    const bool probeOk = vfs.ReadFile(fh, probe, sizeof(probe), got);
    if (!probeOk || got < sizeof(probe) || XexReadBE32(probe) != 0x58455832u) {
      vfs.CloseFile(fh);
      return 0xC000012Fu;
    }
    const uint32_t hdrSize =
        std::clamp<uint32_t>(XexReadBE32(probe + 8), 0x18u, 0x10000u);
    if (hdrSize > bufferSize) {
      vfs.CloseFile(fh);
      return 0xC0000023u;
    }
    const uint32_t copySize = static_cast<uint32_t>(
        std::min<uint64_t>(hdrSize, fh.size));
    std::vector<uint8_t> buf(copySize, 0u);
    fh.position = 0;
    size_t totalGot = 0;
    const bool readOk = vfs.ReadFile(fh, buf.data(), copySize, totalGot);
    vfs.CloseFile(fh);
    if (!readOk || totalGot == 0) {
      return STATUS_UNSUCCESSFUL;
    }
    (void)mem.WriteBytes(bufferOut, buf.data(), totalGot);
    return STATUS_SUCCESS;
  }

  if (XexEndsWithDefaultXex(guestPath.c_str())) {
    const auto &hdr = GetDefaultXexHeaderBytes();
    if (hdr.size() > bufferSize) {
      return 0xC0000023u;
    }
    (void)mem.WriteBytes(bufferOut, hdr.data(), hdr.size());
    return STATUS_SUCCESS;
  }

  return 0xC000000Fu;
}

uint32_t XexUnloadImage(uint32_t hModule) {
  if (hModule == 0 || hModule == GUEST_INVALID_HANDLE_VALUE) {
    return STATUS_INVALID_HANDLE;
  }
  return STATUS_SUCCESS;
}

uint32_t XexCheckExecutablePages(uint32_t hModule, uint32_t flags) {
  (void)hModule;
  (void)flags;
  return STATUS_SUCCESS;
}

GUEST_FUNCTION_HOOK(__imp__MmAllocatePhysicalMemoryEx,
                    MmAllocatePhysicalMemoryEx);

GUEST_FUNCTION_HOOK(__imp__XAudioGetSpeakerConfig, XAudioGetSpeakerConfig);

GUEST_FUNCTION_HOOK(__imp__XamSessionCreateHandle, XamSessionCreateHandle);
GUEST_FUNCTION_HOOK(__imp__XamSessionRefObjByHandle, XamSessionRefObjByHandle);
GUEST_FUNCTION_HOOK(__imp__XAudioRegisterRenderDriverClient,
                    XAudioRegisterRenderDriverClient);
GUEST_FUNCTION_HOOK(__imp__XAudioUnregisterRenderDriverClient,
                    XAudioUnregisterRenderDriverClient);
GUEST_FUNCTION_HOOK(__imp__XAudioSubmitRenderDriverFrame,
                    XAudioSubmitRenderDriverFrame);
