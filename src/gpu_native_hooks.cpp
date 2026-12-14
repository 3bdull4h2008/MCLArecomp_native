#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include <cpu/ppc_context.h>
#include "logging.h"
#include "kernel/memory.h"
#include "kernel/heap_arena.h"
#include "boot_host.h"
#include "gpu_cp.h"
#include "render_queue.h"
#include "gpu_native/gnh_p2.h"
#include "common/cvar.h"
#include "hooks/fn_fire.h"
#include "renderer/texture_decode.h"

#include <set>
#include <windows.h>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mcla::native {
extern std::atomic<uint64_t> g_dcCapBytes;
constexpr uint32_t kCapturedShaderDwords = 1u << 22u;
alignas(64) uint32_t g_capturedShaderWords[kCapturedShaderDwords];
}

namespace mcla::gamma { extern std::atomic<uint32_t> g_appliedType; }
namespace mcla::gpu {

uint32_t CpDecodeVertexElementsFromWords(const uint32_t *w, uint32_t dwords,
                                         mcla::native::CpVertexElement *out,
                                         uint32_t maxOut);
}

namespace {

uint32_t Rd(uint32_t va) { return va != 0 ? mcla::native::ReadGuestU32(va) : 0u; }

bool GnhDiag() {
  static const bool on = [] { const char *e = std::getenv("MCLA_GNH_DIAG"); return e && e[0] == '1'; }();
  return on;
}

float RdF(uint32_t va) {
  float v = 0.0f;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (va != 0 && mem.IsValid(va, 4))
    (void)mem.ReadF32BE(va, &v);
  return v;
}

bool Cadence(uint32_t n) { return n <= 16 || (n % 1000) == 0; }

std::atomic<uint32_t> s_clear{0}, s_clearF{0}, s_draw{0}, s_drawIdx{0},
    s_beginV{0}, s_swap{0};

}

namespace {

namespace rq = mcla::native;

constexpr uint32_t kDevFetch = 0x480;

constexpr uint32_t kDevVsConst = 0x780, kDevPsConst = 0x1780;
constexpr uint32_t kDevVs = 12696, kDevPs = 12692;

constexpr uint32_t kSnapOff[rq::kCpSnapRegCount] = {
    10564,
    10568,
    10572,
    10832,
    10836,
    10840,
    10844,
    10376,
    10372,
    10552,
    10460,
    10548,
    10556,
    10500,
    10504,
    10508,
    10512,
    10516,
    10520,
    10524,
    10436,
    10440,
    0,
    0,
    10496,
    10492,
    10584,
    10588,
    10592,
};
constexpr uint32_t kBank = 4096;
static_assert(kBank == rq::kDrawConstBankBytes, "native bank size matches the queued snapshot type");

mcla::gnh::Mode ReadMode() {
  const char *e = std::getenv("MCLA_RENDERER");
  const std::string_view v = e ? e : "";

  if (v == "pm4") return mcla::gnh::Mode::kPm4;
  if (v == "both") return mcla::gnh::Mode::kBoth;
  return mcla::gnh::Mode::kNative;
}
const mcla::gnh::Mode g_mode = ReadMode();
bool Producing() { return g_mode != mcla::gnh::Mode::kPm4; }

uint32_t XdkPhys(uint32_t va) {
  return (((va >> 20) + 0x200u) & 0x1000u) + (va & 0x1FFFFFFFu);
}

bool LeanCensus() {
  static const bool on = [] { const char *e = std::getenv("MCLA_NO_LEAN_CENSUS"); return !(e && e[0] == '1'); }();
  return on;
}
mcla::boot::PhysViewResult PhysView(uint32_t va, uint32_t *out) {
  return LeanCensus() ? mcla::boot::TranslatePhysViewToPoolVaQuiet(va, out)
                      : mcla::boot::TranslatePhysViewToPoolVa(va, out);
}

struct PhysCacheEntry { uint32_t tag = 0xFFFFFFFFu; uint32_t pool = 0; };
thread_local std::array<PhysCacheEntry, 256> t_physPoolCache;
thread_local std::array<PhysCacheEntry, 256> t_physViewCache;

inline uint32_t PhysToPool(uint32_t pa) {
  if (pa >= mcla::kernel::kConsolePhysicalBytes) return pa;
  const uint32_t page = pa >> 12;
  const uint32_t off = pa & 0xFFFu;
  auto &e = t_physPoolCache[(page ^ (page >> 8)) & 255u];
  if (e.tag == page) return e.pool ? (e.pool | off) : 0u;
  uint32_t out = 0;
  const uint32_t res = PhysView((pa & ~0xFFFu) | 0xC0000000u, &out) == mcla::boot::PhysViewResult::kMapped ? out : 0u;
  e.tag = page;
  e.pool = res;
  return res ? (res | off) : 0u;
}

inline uint32_t PhysViewPage(uint32_t pageAlignedVa) {
  const uint32_t page = pageAlignedVa >> 12;
  auto &e = t_physViewCache[(page ^ (page >> 8)) & 255u];
  if (e.tag == page) return e.pool;
  uint32_t out = 0;
  const uint32_t res = PhysView(pageAlignedVa, &out) == mcla::boot::PhysViewResult::kMapped ? out : 0u;
  e.tag = page;
  e.pool = res;
  return res;
}

bool LeanCopy() {
  static const bool on = [] { const char *e = std::getenv("MCLA_NO_LEAN_COPY"); return !(e && e[0] == '1'); }();
  return on;
}

constexpr int kProdStages = 9;
std::atomic<long long> g_prodStage[kProdStages]{};
thread_local long long t_prodMark = 0;
inline void ProdMark(int i) {
  if (!mcla::gnh::TempProducerOn()) return;
  LARGE_INTEGER c; QueryPerformanceCounter(&c);
  if (i >= 0) g_prodStage[i].fetch_add(c.QuadPart - t_prodMark, std::memory_order_relaxed);
  t_prodMark = c.QuadPart;
}

std::atomic<uint32_t> s_nBuilt{0}, s_nPushed{0}, s_nRefused{0}, s_nPm4Bridged{0},
    s_nPm4Suppressed{0}, s_nIdxUnproduced{0}, s_nCmpMatched{0}, s_nCmpClean{0},
    s_nCmpNativeOnly{0}, s_nCmpPm4Only{0};
constexpr const char *kFieldNames[] = {
    "vbBase", "vbSize", "vbStride", "vbFmt", "elemCount", "elements", "streams",
    "prim", "numIdx", "idxOffset", "initiator", "vsProg", "vsBody", "psProg",
    "psBody", "raster", "texCount", "texDesc", "texPool", "vsConst", "psConst"};
constexpr uint32_t kFields = sizeof(kFieldNames) / sizeof(kFieldNames[0]);
std::atomic<uint32_t> s_fieldMiss[kFields];

bool ReadProgram(uint32_t addrVa, uint32_t bytes, rq::CpShaderProgram &p,
                 uint32_t *full, uint32_t fullCap, uint32_t *fullN, bool rawVa = false,
                 uint32_t *outSrc = nullptr) {
  if (LeanCopy()) {
    p.present = p.addrSpace = p.guestAddr = p.dwords = p.embedded = p.captured = p.bodyRef = 0;
  } else {
    p = {};
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t phys = rawVa ? addrVa : XdkPhys(addrVa);
  const uint32_t dw = bytes >> 2;
  if (addrVa == 0 || dw == 0) return false;
  const uint32_t pool = PhysToPool(phys);
  uint32_t src = 0;
  uint32_t guestPhys = phys & ~3u;
  if (pool != 0 && pool != phys && mem.IsValid(pool, bytes)) {
    src = pool;
    p.addrSpace = rq::kCpShaderAddrKernel;
  } else if (mem.IsValid(phys, bytes)) {
    src = phys;
    p.addrSpace = rq::kCpShaderAddrGuest;
  } else if (addrVa >= 0xC0000000u && addrVa < 0xE0000000u) {
    const uint32_t pa = addrVa - 0xC0000000u;
    const uint32_t wcPool = 0xA0000000u + pa;
    if (mem.IsValid(wcPool, bytes)) {
      src = wcPool;
      guestPhys = pa & ~3u;
      p.addrSpace = rq::kCpShaderAddrKernel;
    } else {
      return false;
    }
  } else {
    return false;
  }
  p.present = 1;
  p.guestAddr = guestPhys;
  p.dwords = dw;
  p.captured = dw < 1024u ? dw : 1024u;
  const uint32_t n = full ? (p.captured < fullCap ? p.captured : fullCap)
                          : (p.captured < rq::kCpShaderBodyDwords ? p.captured
                                                                  : rq::kCpShaderBodyDwords);

  static thread_local uint32_t raw[1024];
  const uint8_t *const fp = (LeanCopy() && n <= 1024u) ? mcla::native::FastMemPtr(src, n * 4u) : nullptr;
  if (fp) {
    const uint32_t *const fp32 = reinterpret_cast<const uint32_t *>(fp);
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t v = __builtin_bswap32(fp32[i]);
      if (full) full[i] = v;
      if (i < rq::kCpShaderBodyDwords) p.body[i] = v;
    }
  } else if (n <= 1024u && mem.ReadBytes(src, raw, n * 4u)) {
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t v = __builtin_bswap32(raw[i]);
      if (full) full[i] = v;
      if (i < rq::kCpShaderBodyDwords) p.body[i] = v;
    }
  } else
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t v = 0;
    (void)mem.ReadU32BE(src + 4 * i, &v);
    if (full) full[i] = v;
    if (i < rq::kCpShaderBodyDwords) p.body[i] = v;
  }
  if (fullN) *fullN = n;
  if (outSrc) *outSrc = src;
  return true;
}

inline void CopyBankFast(const uint8_t *devPtr, uint32_t off, uint32_t src, uint8_t *out) {
  if (devPtr) {
    std::memcpy(out, devPtr + off, kBank);
    return;
  }
  if (const uint8_t *p = mcla::native::FastMemPtr(src, kBank)) {
    std::memcpy(out, p, kBank);
    return;
  }
  if (!mcla::kernel::GuestMemoryHeap::Instance().ReadBytes(src, out, kBank))
    std::memset(out, 0, kBank);
}

struct ImmStream { uint32_t va = 0, bytes = 0; bool on = false; uint32_t stride = 0; };

struct IdxSrc { uint32_t va = 0, bytes = 0, wide = 0, swap = 0; };

inline uint32_t RdDev(const uint8_t *devPtr, uint32_t dev, uint32_t off) {
  if (devPtr) {
    uint32_t v;
    std::memcpy(&v, devPtr + off, 4);
    return __builtin_bswap32(v);
  }
  return Rd(dev + off);
}

bool ReadVertexSlot(const uint8_t *devPtr, uint32_t dev, uint32_t slot, const ImmStream &imm,
                    uint32_t &base, uint32_t &size, uint32_t &endian) {
  if (imm.on && slot == 95) {
    base = PhysToPool(XdkPhys(imm.va));
    size = imm.bytes;
    endian = 2;
    return true;
  }
  const uint32_t d0 = RdDev(devPtr, dev, kDevFetch + 8 * slot);
  const uint32_t d1 = RdDev(devPtr, dev, kDevFetch + 8 * slot + 4);
  if ((d0 & 3u) != 3u) return false;
  base = PhysToPool((d0 >> 2) << 2);
  size = ((d1 >> 2) & 0x00FFFFFFu) << 2;
  endian = d1 & 3u;
  return true;
}

uint32_t ApplyShaderDefs(uint32_t a2, uint32_t a3, bool isPs, uint8_t *bank) {
  static std::atomic<uint32_t> s_defsCall[2], s_defsVec[2], s_defsMax[2], s_defsSkip[2];
  const uint32_t st = isPs ? 1u : 0u;
  const uint32_t tbl = Rd(a2 + 20);
  if (tbl == 0) return 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t v6 = tbl + a2;
  uint32_t p = v6 + 20;
  const uint32_t end = Rd(v6 + 16) + v6 + 20;
  uint32_t applied = 0;
  uint32_t maxEnd = 0, skipped = 0;
  for (uint32_t g = 0; p < end && g < 256; ++g, p += 8) {
    const uint32_t w0 = Rd(p);
    const uint32_t reg = w0 >> 16, cnt = w0 & 0xFFFFu;
    if (cnt == 0) break;
    const int32_t bankReg = int32_t(reg) - (isPs ? 256 : 0);
    if (bankReg < 0 || bankReg * 4 + cnt > kBank / 4) { ++skipped; continue; }
    if (uint32_t(bankReg * 4 + cnt) > maxEnd) maxEnd = uint32_t(bankReg * 4 + cnt);
    const uint32_t src = Rd(p + 4) + a3;
    const uint32_t pool = PhysToPool(XdkPhys(src));
    if (pool != 0) {
      if (const uint8_t *fp = mcla::native::FastMemPtr(pool, cnt * 4)) {
        std::memcpy(bank + bankReg * 16, fp, cnt * 4);
        ++applied;
      } else if (mem.IsValid(pool, cnt * 4) &&
                 mem.ReadBytes(pool, bank + bankReg * 16, cnt * 4)) {
        ++applied;
      }
    }
  }
  {
    const uint32_t calls = s_defsCall[st].fetch_add(1, std::memory_order_relaxed) + 1u;
    s_defsVec[st].fetch_add(applied, std::memory_order_relaxed);
    s_defsSkip[st].fetch_add(skipped, std::memory_order_relaxed);
    uint32_t cur = s_defsMax[st].load(std::memory_order_relaxed);
    while (maxEnd > cur && !s_defsMax[st].compare_exchange_weak(cur, maxEnd, std::memory_order_relaxed)) {}
    if (calls <= 4u || (calls % 20000u) == 0u)
      MCLA_LOG_INFO("DEFS-COVER stage={} calls={} vec={} maxEndReg={} skip={}", isPs ? "ps" : "vs",
                    calls, s_defsVec[st].load(), s_defsMax[st].load(), s_defsSkip[st].load());
  }
  return applied;
}

struct NativeDraw {
  rq::DrawCapturedCommand dc{};
  std::array<uint8_t, kBank> vs{}, ps{};
  bool constReuse = false;
  bool constPatch = false;
  uint64_t patchVs = 0, patchPs = 0;
  uint32_t patchDev = 0, patchVsProg = 0, patchPsProg = 0;
};

struct DrawDirtyMasks {
  uint64_t vs = 0, ps = 0;
  bool valid = false;
};
std::atomic<uint32_t> s_constPatch{0}, s_constPatchMismatch{0};
thread_local bool t_lastBankOk = false;
thread_local uint32_t t_lastBankVs = 0, t_lastBankPs = 0, t_lastBankDev = 0;
thread_local uint32_t t_lastConstSeq = 0;
thread_local std::shared_ptr<const rq::DrawConstBank> t_lastConstBank;
std::atomic<uint32_t> g_nativeSeq{0};
std::atomic<uint32_t> s_constReuse{0}, s_constReuseMismatch{0};
bool ConstDirtyVerify() {
  static const bool on = [] { const char *e = std::getenv("MCLA_CONST_DIRTY_VERIFY"); return e && e[0] == '1'; }();
  return on;
}
bool ConstDirtyOff() {
  static const bool off = [] { const char *e = std::getenv("MCLA_NO_CONST_DIRTY"); return e && e[0] == '1'; }();
  return off;
}

inline void ResetDrawCmd(rq::DrawCapturedCommand &dc) {
  auto *b = reinterpret_cast<uint8_t *>(&dc);
  constexpr size_t vs = offsetof(rq::DrawCapturedCommand, vsProgram), ps = offsetof(rq::DrawCapturedCommand, psProgram);
  constexpr size_t body = offsetof(rq::CpShaderProgram, body), prog = sizeof(rq::CpShaderProgram);
  constexpr size_t bank = offsetof(rq::DrawCapturedCommand, constBank);
  static_assert(vs + prog <= ps, "vsProgram precedes psProgram");
  static_assert(bank >= ps + prog, "constBank follows psProgram");
  std::memset(b, 0, vs + body);
  std::memset(b + vs + prog, 0, ps + body - (vs + prog));
  std::memset(b + ps + prog, 0, bank - (ps + prog));
  dc.constBank.reset();
}

thread_local NativeDraw t_draw;

bool NativeCbEnabled() {
  static const bool on = [] {
    const char *e = std::getenv("MCLA_NO_NATIVE_CB");
    return !(e && e[0] == '1');
  }();
  return on;
}

uint64_t ReadGuestU64BE(uint32_t va) {
  if (va == 0u) return 0ull;
  return (static_cast<uint64_t>(Rd(va)) << 32) | static_cast<uint64_t>(Rd(va + 4u));
}

std::atomic<uint32_t> g_ftDirect{0}, g_ftReplayDraws{0}, g_ftReplayPredSkip{0}, g_ftReplayUnsealed{0},
    g_ftReplayRuns{0}, g_ftRecorded{0};
bool FrameTraceOn() {
  static const bool on = [] { const char *e = std::getenv("MCLA_FRAME_TRACE"); return e && e[0] == '1'; }();
  return on;
}

struct RecordedCbOp {
  enum class Kind : uint8_t { Draw, Resolve, Clear, Query };
  Kind kind = Kind::Draw;
  rq::DrawCapturedCommand dc{};
  std::array<uint8_t, kBank> vsConst{};
  std::array<uint8_t, kBank> psConst{};
  uint64_t inheritVsMask = 0;
  uint64_t inheritPsMask = 0;
  rq::ResolveCommand resolve{};
  rq::ClearCommand clear{};
  rq::QueryOpCommand query{};
  uint32_t immBase = 0;
  std::vector<uint8_t> immBytes;
};

struct RecordedCbEntry {
  uint32_t dev = 0;
  uint64_t inheritVsMask = 0;
  uint64_t inheritPsMask = 0;
  bool recording = false;
  bool sealed = false;
  std::shared_ptr<std::vector<RecordedCbOp>> ops;
};

std::mutex s_cbMtx;
std::unordered_map<uint32_t, RecordedCbEntry> s_cbMap;

bool TryRecordCbDraw(uint32_t dev, const NativeDraw &nd, const ImmStream *imm) {
  if (g_mode != mcla::gnh::Mode::kNative || !NativeCbEnabled() || dev == 0u) return false;
  const uint32_t activeCb = Rd(dev + 13516u);
  if (activeCb == 0u) return false;
  const uint64_t vsDirty = ReadGuestU64BE(dev + 0u);
  const uint64_t psDirty = ReadGuestU64BE(dev + 8u);
  std::lock_guard<std::mutex> lk(s_cbMtx);
  auto it = s_cbMap.find(activeCb);
  if (it == s_cbMap.end() || !it->second.recording || !it->second.ops) return false;
  RecordedCbOp op;
  op.kind = RecordedCbOp::Kind::Draw;
  op.dc = nd.dc;
  op.vsConst = nd.vs;
  op.psConst = nd.ps;
  op.inheritVsMask = it->second.inheritVsMask & ~vsDirty;
  op.inheritPsMask = it->second.inheritPsMask & ~psDirty;
  if (imm && imm->on && imm->bytes != 0u && imm->bytes <= (4u << 20)) {
    op.immBase = PhysToPool(XdkPhys(imm->va));
    op.immBytes.resize(imm->bytes);
    if (op.immBase == 0u ||
        !mcla::kernel::GuestMemoryHeap::Instance().ReadBytes(op.immBase, op.immBytes.data(), imm->bytes)) {
      op.immBase = 0u;
      op.immBytes.clear();
    }
  }
  it->second.ops->push_back(std::move(op));
  g_ftRecorded.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool TryRecordCbResolve(uint32_t dev, const rq::ResolveCommand &rc) {
  if (g_mode != mcla::gnh::Mode::kNative || !NativeCbEnabled() || dev == 0u) return false;
  const uint32_t activeCb = Rd(dev + 13516u);
  if (activeCb == 0u) return false;
  std::lock_guard<std::mutex> lk(s_cbMtx);
  auto it = s_cbMap.find(activeCb);
  if (it == s_cbMap.end() || !it->second.recording || !it->second.ops) return false;
  RecordedCbOp op;
  op.kind = RecordedCbOp::Kind::Resolve;
  op.resolve = rc;
  it->second.ops->push_back(std::move(op));
  return true;
}

bool TryRecordCbClear(uint32_t dev, const rq::ClearCommand &cc) {
  if (g_mode != mcla::gnh::Mode::kNative || !NativeCbEnabled() || dev == 0u) return false;
  const uint32_t activeCb = Rd(dev + 13516u);
  if (activeCb == 0u) return false;
  std::lock_guard<std::mutex> lk(s_cbMtx);
  auto it = s_cbMap.find(activeCb);
  if (it == s_cbMap.end() || !it->second.recording || !it->second.ops) return false;
  RecordedCbOp op;
  op.kind = RecordedCbOp::Kind::Clear;
  op.clear = cc;
  it->second.ops->push_back(std::move(op));
  return true;
}

bool TryRecordCbQuery(uint32_t dev, const rq::QueryOpCommand &qc) {
  if (g_mode != mcla::gnh::Mode::kNative || !NativeCbEnabled() || dev == 0u) return false;
  const uint32_t activeCb = Rd(dev + 13516u);
  if (activeCb == 0u) return false;
  std::lock_guard<std::mutex> lk(s_cbMtx);
  auto it = s_cbMap.find(activeCb);
  if (it == s_cbMap.end() || !it->second.recording || !it->second.ops) return false;
  RecordedCbOp op;
  op.kind = RecordedCbOp::Kind::Query;
  op.query = qc;
  it->second.ops->push_back(std::move(op));
  return true;
}

constexpr uint32_t kVsPatchMax = 32u;
struct VsPatch {
  uint32_t vs = 0, dst = 0, variant = 0, n = 0;
  bool nz = false;
  uint32_t slot[kVsPatchMax] = {}, w[kVsPatchMax][3] = {};

  uint32_t fullN = 0, full[1024];
};
thread_local VsPatch t_vsPatch;
thread_local uint32_t t_dbgPatch[4];
struct VsProgCacheEntry {
  uint32_t vs = 0, variant = 0, img = 0, bytes = 0, src = 0;
  uint32_t vsN = 0, nEl = 0;
  rq::CpShaderProgram prog{};
  rq::CpVertexElement el[rq::kCpVertexElementMax]{};
};
thread_local std::array<VsProgCacheEntry, 128> t_vsProgCache;

struct PsProgCacheEntry {
  uint32_t ps = 0, va = 0, bytes = 0, src = 0;
  rq::CpShaderProgram prog{};
};
thread_local std::array<PsProgCacheEntry, 128> t_psProgCache;

struct ElemMemoEntry {
  uint32_t n = 0, hash = 0, nEl = 0;
  uint32_t words[1024]{};
  rq::CpVertexElement el[rq::kCpVertexElementMax]{};
};
thread_local std::array<ElemMemoEntry, 16> t_emCache;

bool ShaderBodyRefs() {
  static const bool on = [] {
    const char *e = std::getenv("MCLA_SHADER_BODY_REFS");
    return e && e[0] == '1';
  }();
  return on && g_mode == mcla::gnh::Mode::kNative;
}

void CaptureShaderBodyRef(rq::CpShaderProgram &prog) {
  if (!ShaderBodyRefs() || prog.captured == 0 || prog.captured > rq::kCpShaderBodyDwords) return;
  struct Entry {
    uint32_t offset;
    uint32_t count;
  };
  constexpr size_t kMaxEntries = 16384;
  static std::mutex mutex;
  static std::unordered_multimap<uint64_t, Entry> entries;
  static uint32_t used = 0;
  uint64_t hash = 0xcbf29ce484222325ull ^ prog.captured;
  for (uint32_t i = 0; i < prog.captured; ++i) hash = (hash ^ prog.body[i]) * 0x100000001b3ull;
  const size_t bytes = size_t{prog.captured} * sizeof(uint32_t);
  std::lock_guard lock(mutex);
  const auto [first, last] = entries.equal_range(hash);
  for (auto it = first; it != last; ++it) {
    const Entry &entry = it->second;
    if (entry.count == prog.captured &&
        std::memcmp(rq::g_capturedShaderWords + entry.offset, prog.body, bytes) == 0) {
      prog.bodyRef = entry.offset + 1u;
      return;
    }
  }
  if (entries.size() >= kMaxEntries || prog.captured > rq::kCapturedShaderDwords - used) return;
  entries.emplace(hash, Entry{used, prog.captured});
  std::memcpy(rq::g_capturedShaderWords + used, prog.body, bytes);
  prog.bodyRef = used + 1u;
  used += prog.captured;
}

inline bool VerifyCachedProg2(uint32_t src, const rq::CpShaderProgram &prog) {
  if (src == 0 || prog.captured == 0) return false;
  const uint8_t *const fp = mcla::native::FastMemPtr(src, 8);
  if (!fp) return false;
  const uint32_t *const body = prog.BodyData();
  uint32_t w0 = 0;
  std::memcpy(&w0, fp, 4);
  if (__builtin_bswap32(w0) != body[0]) return false;
  if (prog.captured >= 2u) {
    uint32_t w1 = 0;
    std::memcpy(&w1, fp + 4, 4);
    if (__builtin_bswap32(w1) != body[1]) return false;
  }
  return true;
}

inline void CopyCachedProg(rq::CpShaderProgram &dst, const rq::CpShaderProgram &src) {
  constexpr size_t hdr = offsetof(rq::CpShaderProgram, body);
  const uint32_t cap = src.bodyRef ? 0u : std::min(src.captured, rq::kCpShaderBodyDwords);
  std::memcpy(&dst, &src, hdr + cap * 4u);
}

bool BuildDraw(NativeDraw &nd, uint32_t dev, uint32_t prim,
               uint32_t count, uint32_t idxOffset,
               const ImmStream &imm, const IdxSrc &ix, const DrawDirtyMasks &dirty) {
  ResetDrawCmd(nd.dc);
  ProdMark(0);
  rq::DrawCapturedCommand &dc = nd.dc;
  const uint8_t *const devPtr = LeanCopy() ? mcla::native::FastMemPtr(dev, 13600u) : nullptr;
  static thread_local uint32_t vsFull[1024];
  uint32_t vsN = 0;
  const uint32_t vs = RdDev(devPtr, dev, kDevVs), ps = RdDev(devPtr, dev, kDevPs);
  static const bool s_noElemMemo = [] { const char* e = std::getenv("MCLA_NO_ELEM_MEMO"); return e && e[0] == '1'; }();
  rq::CpVertexElement el[rq::kCpVertexElementMax];
  uint32_t nEl = 0;
  bool elemsFromVsCache = false;
  if (vs != 0) {

    const uint32_t v = (ps == 0 && (Rd(vs + 872) & 0x20u)) ? 1u : 0u;
    const uint32_t ent = vs + Rd(vs + 896 + 8 * v);

    auto aliasWcToPool = [](uint32_t va) -> uint32_t {
      return (va >= 0xC0000000u && va < 0xE0000000u)
          ? (0xA0000000u + (va - 0xC0000000u))
          : va;
    };
    const uint32_t img = Rd(ent + 872) + Rd(vs + 32);
    const uint32_t imgPool = aliasWcToPool(img);
    const uint32_t vsBytes = Rd(ent + 876);

    static const bool s_noKeep = [] { const char* e = std::getenv("MCLA_NO_VS_PATCH_KEEP"); return e && e[0] == '1'; }();

    static thread_local VsPatch t_ptCopy;
    const bool copyPt = s_noKeep || !LeanCopy();
    if (copyPt) t_ptCopy = t_vsPatch;
    const VsPatch &pt = copyPt ? t_ptCopy : t_vsPatch;
    if (s_noKeep) t_vsPatch = {};
    t_dbgPatch[0] = pt.vs; t_dbgPatch[1] = pt.variant; t_dbgPatch[2] = v; t_dbgPatch[3] = pt.nz ? 1u : 0u;
    static const bool s_noRing = [] { const char* e = std::getenv("MCLA_NO_VS_RING_COPY"); return e && e[0] == '1'; }();
    const bool patchMayApply = !s_noRing && pt.vs == vs;
    VsProgCacheEntry &vce = t_vsProgCache[((vs >> 4) ^ (vs >> 10)) & 127u];
    if (!patchMayApply && !s_noElemMemo && LeanCopy() &&
        vce.vs == vs && vce.variant == v && vce.img == img && vce.bytes == vsBytes &&
        VerifyCachedProg2(vce.src, vce.prog)) {
      CopyCachedProg(dc.vsProgram, vce.prog);
      vsN = vce.vsN;
      nEl = vce.nEl;
      if (nEl) std::memcpy(el, vce.el, sizeof(el[0]) * nEl);
      elemsFromVsCache = true;
    } else {
      uint32_t vsSrc = 0;
      bool ringOk = false;
      if (!ReadProgram(img, vsBytes, dc.vsProgram, vsFull, 1024, &vsN, false, &vsSrc) && imgPool != img) {
        (void)ReadProgram(imgPool, vsBytes, dc.vsProgram, vsFull, 1024, &vsN, true, &vsSrc);
      }

      bool snapUsed = false;

      if (!s_noRing && pt.vs == vs && pt.variant == v && pt.fullN == vsN && vsN >= 2 &&
          pt.full[0] == vsFull[0] && pt.full[1] == vsFull[1]) {
        uint32_t diff = 0;
        for (uint32_t i = 0; i < vsN; ++i) {
          diff += vsFull[i] != pt.full[i];
          vsFull[i] = pt.full[i];
          if (i < rq::kCpShaderBodyDwords) dc.vsProgram.body[i] = pt.full[i];
        }
        snapUsed = true;
        static std::atomic<uint32_t> s_lk{0};
        const uint32_t c = s_lk.fetch_add(1) + 1;
        if (c <= 4 || c % 20000 == 0)
          MCLA_LOG_INFO("VS-LINK-COPY #{} vs={:08X} dst={:08X} dwords={} changed={}", c, vs, pt.dst, vsN, diff);
      }
      if (!snapUsed && !s_noRing && pt.vs == vs && pt.variant == v && pt.nz && vsN >= 2) {
        for (uint32_t i = 0; i < pt.n; ++i) {
          const uint32_t o = 3u * pt.slot[i];
          if (o + 2u >= vsN) continue;
          for (uint32_t k = 0; k < 3u; ++k) vsFull[o + k] = dc.vsProgram.body[o + k] = pt.w[i][k];
          snapUsed = true;
        }
        static std::atomic<uint32_t> s_su{0};
        const uint32_t c = s_su.fetch_add(1) + 1;
        if (c <= 4 || c % 20000 == 0)
          MCLA_LOG_INFO("VS-PATCH-APPLIED #{} vs={:08X} dst={:08X} img={:08X} n={} used={}", c, vs, pt.dst, img, pt.n, snapUsed ? 1 : 0);
      }
      if (!snapUsed && !s_noRing && pt.vs == vs && pt.dst != 0 && pt.dst != img &&
          aliasWcToPool(pt.dst) != imgPool && vsN >= 2) {

        static thread_local uint32_t ringFull[1024];
        rq::CpShaderProgram rp; uint32_t rn = 0;
        const uint32_t dstPool = aliasWcToPool(pt.dst);
        const uint32_t cands[2] = {pt.dst, dstPool};
        const char* why = "read-fail";
        for (const uint32_t cand : cands) {
          for (const bool raw : {false, true}) {
            if (!ReadProgram(cand, vsBytes, rp, ringFull, 1024, &rn, raw)) continue;
            if (rn != vsN) { why = "len-mismatch"; continue; }
            if (ringFull[0] != vsFull[0] || ringFull[1] != vsFull[1]) {
              why = "cf-mismatch";
              static std::atomic<uint32_t> s_cfDump{0};
              if (s_cfDump.fetch_add(1) < 8) {

                uint32_t d[3] = {0, 0, 0}; int committed = 0;
                const uint8_t* hp = mcla::kernel::GuestMemoryHeap::Instance().Base() + cand;
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(hp, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                  committed = 1;
                  std::memcpy(d, hp, sizeof(d));
                  for (uint32_t& w : d) w = _byteswap_ulong(w);
                }
                MCLA_LOG_ERROR("VS-RING-CF vs={:08X} cand={:08X} raw={} ring={:08X} {:08X} {:08X} {:08X} {:08X} {:08X} img={:08X} {:08X} {:08X} {:08X} {:08X} {:08X} hostRaw(c={})={:08X} {:08X} {:08X}",
                               vs, cand, raw ? 1 : 0, ringFull[0], ringFull[1], ringFull[2], ringFull[3], ringFull[4], ringFull[5],
                               vsFull[0], vsFull[1], vsFull[2], vsFull[3], vsFull[4], vsFull[5], committed, d[0], d[1], d[2]);
              }
              continue;
            }
            dc.vsProgram = rp; std::memcpy(vsFull, ringFull, rn * 4u); ringOk = true; break;
          }
          if (ringOk || dstPool == pt.dst) break;
        }
        static std::atomic<uint32_t> s_rc{0}, s_rf{0};
        const uint32_t c = (ringOk ? s_rc : s_rf).fetch_add(1) + 1;
        if (c <= 4 || c % 20000 == 0)
          MCLA_LOG_ERROR("VS-RING-COPY {} #{} vs={:08X} img={:08X} dst={:08X} variant={} why={} rn={} vsN={}", ringOk ? "read" : "unreadable", c, vs, img, pt.dst, pt.variant, ringOk ? "ok" : why, rn, vsN);
      }
      if (!patchMayApply && !s_noElemMemo && LeanCopy() && dc.vsProgram.present && vsSrc != 0 && vsN != 0) {
        nEl = mcla::gpu::CpDecodeVertexElementsFromWords(vsFull, vsN, el, rq::kCpVertexElementMax);
        vce.vs = vs;
        vce.variant = v;
        vce.img = img;
        vce.bytes = vsBytes;
        vce.src = vsSrc;
        vce.vsN = vsN;
        vce.nEl = nEl;
        CaptureShaderBodyRef(dc.vsProgram);
        CopyCachedProg(vce.prog, dc.vsProgram);
        if (nEl) std::memcpy(vce.el, el, sizeof(el[0]) * nEl);
        elemsFromVsCache = true;
      }
    }

  }
  ProdMark(1);
  if (ps == 0 && GnhDiag()) {
    static std::atomic<uint32_t> s_np{0};
    const uint32_t q = ++s_np;
    if (q <= 8 || q % 5000 == 0)
      MCLA_LOG_INFO("TEMP-NOPS-DIAG #{} vs={:08X} vsFlag20={} colorMask={:08X} colorInfo={:08X} depthCtl={:08X} depthInfo={:08X} blend0={:08X} prim={} count={}",
                    q, vs, (vs ? (Rd(vs + 872) >> 5) & 1u : 0u), RdDev(devPtr, dev, 10460), RdDev(devPtr, dev, 10372),
                    RdDev(devPtr, dev, 10548), RdDev(devPtr, dev, 10376), RdDev(devPtr, dev, 10552), prim, count);
  }
  if (GnhDiag()) {
    struct K { uint32_t surf, c0, c1, c2, c3, dep, idx, hasPs, cmask, dctl, blend, vte; };
    static std::mutex m; static std::vector<std::pair<K, uint32_t>> tab; static uint32_t total = 0;
    const K k{RdDev(devPtr, dev, 10368), RdDev(devPtr, dev, 10372), RdDev(devPtr, dev, 10380), RdDev(devPtr, dev, 10384), RdDev(devPtr, dev, 10388),
              RdDev(devPtr, dev, 10376), ix.bytes ? 1u : 0u, ps ? 1u : 0u,
              RdDev(devPtr, dev, 10460), RdDev(devPtr, dev, 10548), RdDev(devPtr, dev, 10552), RdDev(devPtr, dev, 10572)};
    std::lock_guard<std::mutex> lk(m);
    ++total;
    bool found = false;
    for (auto &e : tab) if (!std::memcmp(&e.first, &k, sizeof k)) { ++e.second; found = true; break; }
    if (!found && tab.size() < 160) {
      tab.push_back({k, 1});
      MCLA_LOG_WARN("TEMP-3DP-RT new#{} at draw {} surf={:08X}(pitch={} msaa={}) color0={:08X}(base={} fmt={}) c1={:08X} c2={:08X} c3={:08X} depth={:08X}(base={} fmt={}) indexed={} ps={} scissorBR={:08X} scissorTL={:08X}",
        tab.size(), total, k.surf, k.surf & 0x3FFF, (k.surf >> 16) & 3, k.c0, k.c0 & 0xFFF, (k.c0 >> 16) & 0xF,
        k.c1, k.c2, k.c3, k.dep, k.dep & 0xFFF, (k.dep >> 16) & 1, k.idx, k.hasPs, RdDev(devPtr, dev, 10428), RdDev(devPtr, dev, 10424));
    }
    if (total % 100000 == 0) {
      for (size_t i = 0; i < tab.size(); ++i)
        MCLA_LOG_WARN("TEMP-3DP-RT-TAB total={} #{} count={} surf={:08X} c0={:08X} dep={:08X} idx={} ps={} cmask={:08X} dctl={:08X} blend={:08X} vte={:08X}", total, i + 1, tab[i].second,
          tab[i].first.surf, tab[i].first.c0, tab[i].first.dep, tab[i].first.idx, tab[i].first.hasPs,
          tab[i].first.cmask, tab[i].first.dctl, tab[i].first.blend, tab[i].first.vte);
    }
  }
  if (ps != 0) {
    const uint32_t hdr = ps + Rd(ps + 64);
    const uint32_t psVa = Rd(hdr + 40) + Rd(ps + 24);
    const uint32_t psBytes = Rd(hdr + 44);
    PsProgCacheEntry &pce = t_psProgCache[((ps >> 4) ^ (ps >> 10)) & 127u];
    if (LeanCopy() && pce.ps == ps && pce.va == psVa && pce.bytes == psBytes &&
        VerifyCachedProg2(pce.src, pce.prog)) {
      CopyCachedProg(dc.psProgram, pce.prog);
    } else {
      uint32_t psSrc = 0;
      if (ReadProgram(psVa, psBytes, dc.psProgram, nullptr, 0, nullptr, false, &psSrc) &&
          LeanCopy() && psSrc != 0) {
        pce.ps = ps;
        pce.va = psVa;
        pce.bytes = psBytes;
        pce.src = psSrc;
        CaptureShaderBodyRef(dc.psProgram);
        CopyCachedProg(pce.prog, dc.psProgram);
      }
    }
  }
  if (!dc.vsProgram.present) dc.vsProgram.addrSpace = rq::kCpShaderAddrAbsent;
  if (!dc.psProgram.present) dc.psProgram.addrSpace = rq::kCpShaderAddrAbsent;
  ProdMark(2);

  if (!elemsFromVsCache && vsN) {
    if (!s_noElemMemo) {
      uint32_t h = 2166136261u ^ vsN;
      h = (h ^ vsFull[0]) * 16777619u;
      if (vsN > 1) h = (h ^ vsFull[vsN - 1]) * 16777619u;
      ElemMemoEntry &em = t_emCache[h & 15u];
      if (em.n == vsN && em.hash == h && std::memcmp(vsFull, em.words, vsN * 4u) == 0) {
        nEl = em.nEl;
        if (nEl) std::memcpy(el, em.el, sizeof(el[0]) * nEl);
      } else {
        nEl = mcla::gpu::CpDecodeVertexElementsFromWords(vsFull, vsN, el, rq::kCpVertexElementMax);
        em.n = vsN;
        em.hash = h;
        em.nEl = nEl;
        std::memcpy(em.words, vsFull, vsN * 4u);
        if (nEl) std::memcpy(em.el, el, sizeof(el[0]) * nEl);
      }
    } else {
      nEl = mcla::gpu::CpDecodeVertexElementsFromWords(vsFull, vsN, el, rq::kCpVertexElementMax);
    }
  }
  if (nEl == rq::kCpVertexElementMax) {
    static thread_local rq::CpVertexElement wide[32];
    const uint32_t all = mcla::gpu::CpDecodeVertexElementsFromWords(vsFull, vsN, wide, 32u);
    static std::atomic<uint32_t> s_capHit{0}, s_capTrunc{0};
    const uint32_t h = s_capHit.fetch_add(1) + 1;
    const uint32_t t = all > nEl ? s_capTrunc.fetch_add(1) + 1 : s_capTrunc.load();
    if (h <= 4 || h % 5000 == 0 || (all > nEl && (t <= 8 || t % 1000 == 0)))
      MCLA_LOG_WARN("GNH-ELEMCAP hit#{} trunc#{} vs={:08X} cap={} actual={}", h, t, vs, nEl, all);
  }
  const rq::CpVertexElement *stream = nullptr;
  uint32_t sBase = 0, sSize = 0;
  bool tooManyStreams = false;
  uint32_t slotTriedMask = 0, slotOkMask = 0;
  uint32_t slotBase[32], slotSize[32], slotEndian[32];
  const uint32_t immBase = imm.on ? PhysToPool(XdkPhys(imm.va)) : 0u;
  for (uint32_t i = 0; i < nEl; ++i) {
    uint32_t b = 0, sz = 0, en = 0;
    const uint32_t sl = el[i].slotIndex;
    if (imm.on && sl == 95u) {
      b = immBase;
      sz = imm.bytes;
      en = 2u;
    } else if (sl < 32u) {
      const uint32_t bit = 1u << sl;
      if ((slotTriedMask & bit) == 0u) {
        slotTriedMask |= bit;
        if (ReadVertexSlot(devPtr, dev, sl, imm, slotBase[sl], slotSize[sl], slotEndian[sl]))
          slotOkMask |= bit;
      }
      if ((slotOkMask & bit) == 0u) continue;
      b = slotBase[sl];
      sz = slotSize[sl];
      en = slotEndian[sl];
    } else {
      if (!ReadVertexSlot(devPtr, dev, sl, imm, b, sz, en)) continue;
    }
    rq::CpVertexElement &o = dc.vbElements[dc.vbElementCount];
    o = el[i];
    o.elementIndex = dc.vbElementCount++;
    o.endianness = en;

    static const bool s_noImmStride = [] { const char* e = std::getenv("MCLA_NO_IMM_STRIDE"); return e && e[0] == '1'; }();
    if (!s_noImmStride && imm.on && el[i].slotIndex == 95u && o.strideBytes == 0u && imm.stride != 0u &&
        o.offsetBytes >= 0 && uint32_t(o.offsetBytes) + o.fmt.bytes <= imm.stride && o.fmt.bytes != 0u) {
      o.strideBytes = imm.stride;
      static std::atomic<uint32_t> s_is{0};
      const uint32_t c = s_is.fetch_add(1) + 1;
      if (c <= 8 || c % 5000 == 0)
        MCLA_LOG_INFO("IMM-STRIDE-FILL #{} vs={:08X} off={} bytes={} stride={}", c, vs, o.offsetBytes, o.fmt.bytes, imm.stride);
    }
    static const bool s_noStrideFix = [] { const char* e = std::getenv("MCLA_NO_STREAM_STRIDE"); return e && e[0] == '1'; }();
    if (!s_noStrideFix && t_vsPatch.vs != vs && !(imm.on && sl == 95u) && sl < 96u && !o.miniFetch) {
      const uint32_t fd0 = RdDev(devPtr, dev, kDevFetch + 8 * sl) & 0x1FFFFFFCu;
      bool mapped = false;
      for (uint32_t s2 = 0; s2 < 16u && !mapped; ++s2) {
        const uint32_t vbo = RdDev(devPtr, dev, 12460u + 4u * s2);
        if (vbo == 0u) continue;
        const uint32_t vb0 = Rd(vbo + 24u) & 0x1FFFFFFCu, vbSz = ((Rd(vbo + 28u) >> 2) & 0x00FFFFFFu) << 2;
        if (fd0 < vb0 || fd0 >= vb0 + vbSz) continue;
        mapped = true;
        const uint32_t sw = RdDev(devPtr, dev, 12528u + (s2 & ~3u));
        const uint32_t want = ((sw >> (24u - 8u * (s2 & 3u))) & 0xFFu) * 4u;
        static std::atomic<uint32_t> s_chk{0}, s_bad{0}, s_badNoPs{0};
        s_chk.fetch_add(1, std::memory_order_relaxed);
        if (want != 0u && want != o.strideBytes) {
          const uint32_t nb = s_bad.fetch_add(1, std::memory_order_relaxed) + 1;
          if (ps == 0u) s_badNoPs.fetch_add(1, std::memory_order_relaxed);
          if (nb <= 8u || (nb % 2000u) == 0u)
            MCLA_LOG_INFO("STREAM-STRIDE-FIX #{} chk={} noPs={} vs={:08X} ps={:08X} slot={} stream={} decoded={} stream={} prim={} cnt={}",
                          nb, s_chk.load(), s_badNoPs.load(), vs, ps, sl, s2, o.strideBytes, want, prim, count);
          o.strideBytes = want;
        }
      }
    }
    if (o.miniFetch) continue;
    ++dc.vbFullCount;
    if (!stream) { stream = &o; sBase = b; sSize = sz; }
    bool found = false;
    for (uint32_t s = 0; s < dc.vbStreamCount; ++s)
      found |= dc.vbStreams[s].slotIndex == o.slotIndex &&
               dc.vbStreams[s].vbBase == b && dc.vbStreams[s].vbStride == o.strideBytes;
    if (!found) {
      if (dc.vbStreamCount < 4u) {
        auto &st = dc.vbStreams[dc.vbStreamCount++];
        st.slotIndex = o.slotIndex;
        st.vbBase = b;
        st.vbStride = o.strideBytes;
        st.vbSize = sz;
        st.endianness = en;
      } else {
        tooManyStreams = true;
      }
    }
  }
  dc.vbDescCount = dc.vbElementCount;
  if (dc.vbElementCount != nEl) {
    static std::atomic<uint32_t> s_drop{0};
    const uint32_t d = s_drop.fetch_add(1) + 1;
    if (d <= 8 || d % 5000 == 0) {
      std::string t;
      for (uint32_t i = 0; i < nEl; ++i)
        t += fmt::format(" [slot={} mini={} d0={:08X} d1={:08X} w1={:08X} fmt={} stride={} off={} dst={} cond={}]", el[i].slotIndex,
                         el[i].miniFetch, RdDev(devPtr, dev, kDevFetch + 8 * el[i].slotIndex),
                         RdDev(devPtr, dev, kDevFetch + 8 * el[i].slotIndex + 4), el[i].fetchWord1, el[i].fmt.xenos,
                         el[i].strideBytes, el[i].offsetBytes, el[i].dstReg, el[i].conditional);
      MCLA_LOG_WARN("GNH-ELEMDROP #{} idx={} vs={:08X} decoded={} kept={}{}", d,
                    ix.bytes ? 1 : 0, vs, nEl, dc.vbElementCount, t);
    }
  }
  bool badStream = (dc.vbStreamCount == 0u) || !stream || tooManyStreams;
  uint32_t badStreamIdx = 0u;
  if (!badStream) {
    for (uint32_t s = 0; s < dc.vbStreamCount; ++s) {
      if (dc.vbStreams[s].vbBase == 0u || dc.vbStreams[s].vbStride == 0u || dc.vbStreams[s].vbSize == 0u) {
        badStream = true;
        badStreamIdx = s;
        break;
      }
    }
  }
  if (badStream) {
    const uint32_t r = s_nRefused.fetch_add(1) + 1;
    static const bool s_why = [] { const char* e = std::getenv("MCLA_TEMP_REFUSE_WHY"); return e && e[0] == '1'; }();
    if (s_why) {
      static std::mutex rm; static std::vector<uint64_t> seenR;
      const uint32_t reasonCode = tooManyStreams ? 4u : (!stream || dc.vbStreamCount == 0u) ? 1u : (dc.vbStreams[badStreamIdx].vbBase == 0u ? 2u : 3u);
      const uint64_t key = (uint64_t(vs) << 8) | reasonCode;
      std::lock_guard<std::mutex> lk(rm);
      if (seenR.size() < 64 && std::find(seenR.begin(), seenR.end(), key) == seenR.end()) {
        seenR.push_back(key);
        std::string t;
        for (uint32_t i = 0; i < nEl; ++i)
          t += fmt::format(" [slot={} mini={} d0={:08X} d1={:08X} off={} fb={} xf={} st={}]", el[i].slotIndex, el[i].miniFetch,
                           RdDev(devPtr, dev, kDevFetch + 8 * el[i].slotIndex), RdDev(devPtr, dev, kDevFetch + 8 * el[i].slotIndex + 4),
                           el[i].offsetBytes, el[i].fmt.bytes, el[i].fmt.xenos, el[i].strideBytes);
        t += fmt::format(" immOn={} immStride={} patchVs={:08X} patchVar={} v={} patchNZ={}", imm.on ? 1 : 0, imm.stride,
                         t_dbgPatch[0], t_dbgPatch[1], t_dbgPatch[2], t_dbgPatch[3]);
        MCLA_LOG_ERROR("GNH-REFUSE-WHY vs={:08X} vsDw={} why={} sBase={:08X} stride={} imm={:08X}+{} kept={} decoded={} refusedTotal={} built={}{}",
                       vs, vsN, tooManyStreams ? ">4-streams" : (!stream || dc.vbStreamCount == 0u) ? "no-stream" : (dc.vbStreams[badStreamIdx].vbBase == 0u ? "base0" : "stride0"),
                       sBase, stream ? stream->strideBytes : 0u, imm.va, imm.bytes, dc.vbElementCount, nEl, r, s_nBuilt.load(), t);
      }
    }
    if (r <= 8 || r % 1000 == 0)
      MCLA_LOG_WARN("GNH-P2-REFUSE #{} {} vs={:08X} vsDw={} elems={} "
                    "decoded={} streams={} imm={:08X}+{} prim={} cnt={}",
                    r, tooManyStreams ? ">4-streams" : "no-vertex-stream", vs, vsN, dc.vbElementCount, nEl, dc.vbStreamCount, imm.va, imm.bytes, prim, count);
    return false;
  }
  dc.vbBase = dc.vbStreams[0].vbBase;
  dc.vbSize = dc.vbStreams[0].vbSize;
  dc.vbStride = dc.vbStreams[0].vbStride;
  dc.vbFormat = stream->fmt;
  if (ix.bytes && ps != 0 && GnhDiag()) {
    static std::mutex gm; static std::vector<uint64_t> seen; static std::atomic<uint32_t> gtot{0};
    uint64_t key = vs;
    for (uint32_t i = 0; i < dc.vbElementCount; ++i)
      key = key * 1099511628211ull ^ (dc.vbElements[i].fmt.xenos | (dc.vbElements[i].offsetBytes << 8) | (dc.vbElements[i].fetchWord1 << 16));
    std::lock_guard<std::mutex> lk(gm);
    gtot.fetch_add(1);
    bool f = false; for (auto k : seen) f |= (k == key);
    if (!f && seen.size() < 24) {
      seen.push_back(key);
      std::string t;
      for (uint32_t i = 0; i < dc.vbElementCount; ++i) {
        const auto &e = dc.vbElements[i];
        t += fmt::format(" [slot={} xfmt={} off={} st={} mini={} w1={:08X} dstReg={} dstSwz={:03X} endian={}]", e.slotIndex, e.fmt.xenos, e.offsetBytes, e.strideBytes, e.miniFetch, e.fetchWord1, e.dstReg, e.dstSwizzle, e.endianness);
      }
      std::string vtx;
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      for (uint32_t v = 0; v < 3; ++v) {
        vtx += " v" + std::to_string(v) + "=";
        for (uint32_t d = 0; d < stream->strideBytes / 4 && d < 12; ++d) {
          uint32_t w = 0; (void)mem.ReadU32BE(sBase + v * stream->strideBytes + 4 * d, &w);
          vtx += fmt::format("{:08X} ", w);
        }
      }
      std::string idx;
      for (uint32_t d = 0; d < 6; ++d) { uint32_t w = 0; (void)mem.ReadU32BE(ix.va + 4 * d, &w); idx += fmt::format("{:08X} ", w); }
      uint32_t nzPs = 0, nzVs = 0; std::string pc;
      for (uint32_t c = 0; c < kBank / 4; ++c) {
        const uint32_t pw = RdDev(devPtr, dev, kDevPsConst + 4 * c), vw = RdDev(devPtr, dev, kDevVsConst + 4 * c);
        nzPs += (pw << 1) != 0; nzVs += (vw << 1) != 0;
        if (pw << 1 && pc.size() < 160 && c < 64) pc += fmt::format("c{}={:08X} ", c, pw);
      }
      MCLA_LOG_WARN("TEMP-GEOM-PROBE new#{} draws={} vs={:08X} ps={:08X} numIdx={} prim={} vbBase={:08X} vbSize={} stride={} elems={}{} | verts:{} | idx:{} | vsConstNZ={} psConstNZ={} ps:{}",
        seen.size(), gtot.load(), vs, ps, count, prim, sBase, sSize, stream->strideBytes, dc.vbElementCount, t, vtx, idx, nzVs, nzPs, pc);
    }
  }

  ProdMark(3);
  dc.ibBase = dc.ibSize = dc.ibFmt = dc.ibSwap = 0;
  dc.numIndices = count;
  dc.idxOffset = idxOffset;
  dc.primitiveTopology = prim & 0x3Fu;
  dc.sourceSelect = 2u;
  dc.opcode = 0x22u;
  dc.initiator = (prim & 0x3Fu) | (count << 16) | 0x80u;
  if (ix.bytes) {
    dc.ibBase = ix.va;
    dc.ibSize = ix.bytes;
    dc.ibFmt = ix.wide;
    dc.ibSwap = ix.swap;
    dc.sourceSelect = 0u;
    dc.initiator = (prim & 0x3Fu) | (count << 16) | (ix.wide ? 0x800u : 0u);
  }

  static const bool s_noImmVbSnapshot = std::getenv("MCLA_NO_IMM_VB_SNAPSHOT") != nullptr;
  const uint64_t immSnapOff64 = (imm.stride != 0u) ? uint64_t(idxOffset) * imm.stride : 0ull;
  const uint64_t immSnapLen64 = (imm.stride != 0u) ? uint64_t(count) * imm.stride : 0ull;
  if (!s_noImmVbSnapshot && imm.on && dc.primitiveTopology == 8u && dc.sourceSelect == 2u &&
      dc.vbStreamCount == 1u && dc.vbStreams[0].slotIndex == 95u &&
      imm.stride > 0u && imm.stride == dc.vbStride &&
      immSnapLen64 != 0ull && immSnapLen64 <= sizeof(dc.rectVertexBytes) &&
      immSnapOff64 + immSnapLen64 <= imm.bytes && immSnapOff64 + immSnapLen64 <= dc.vbSize &&
      uint64_t(imm.va) + immSnapOff64 + immSnapLen64 <= (1ull << 32) &&
      mcla::kernel::GuestMemoryHeap::Instance().ReadBytes(
          imm.va + static_cast<uint32_t>(immSnapOff64), dc.rectVertexBytes,
          static_cast<uint32_t>(immSnapLen64))) {
    dc.rectVertexByteCount = static_cast<uint32_t>(immSnapLen64);
    dc.rectVertexByteOffset = static_cast<uint32_t>(immSnapOff64);
    static std::atomic<uint32_t> s_snapLog{0};
    const uint32_t sn = s_snapLog.fetch_add(1) + 1;
    if (sn <= 8u || (sn % 4096u) == 0u)
      MCLA_LOG_INFO("IMM-VB-SNAPSHOT #{} seq={} vs={:08X} ps={:08X} prim={} cnt={} stride={} off={} bytes={}",
                    sn, dc.cpSeq, vs, ps, dc.primitiveTopology, count, imm.stride,
                    dc.rectVertexByteOffset, dc.rectVertexByteCount);
  }

  dc.rtCaptured = 1;
  dc.rtSurfaceInfo = RdDev(devPtr, dev, 10368);
  dc.rtColorInfo = RdDev(devPtr, dev, 10372);
  dc.rtDepthInfo = RdDev(devPtr, dev, 10376);
  dc.rtScissorBr = RdDev(devPtr, dev, 10428);
  dc.rtColorInfoMrt[0] = dc.rtColorInfo;
  dc.rtColorInfoMrt[1] = RdDev(devPtr, dev, 10380);
  dc.rtColorInfoMrt[2] = RdDev(devPtr, dev, 10384);
  dc.rtColorInfoMrt[3] = RdDev(devPtr, dev, 10388);
  {
    const uint32_t colorMaskReg = RdDev(devPtr, dev, 10460);
    uint32_t boundMask = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
      const uint32_t surfPtr = RdDev(devPtr, dev, 12440u + 4u * i);
      const uint32_t nibble = (colorMaskReg >> (4u * i)) & 0xFu;
      if (surfPtr != 0u && (i == 0u || nibble != 0u)) {
        boundMask |= (1u << i);
      }
    }
    dc.rtBoundMask = boundMask;
  }
  for (uint32_t i = 0; i < rq::kCpSnapRegCount; ++i)
    dc.rasterState.regs[i] = RdDev(devPtr, dev, kSnapOff[i]);
  dc.rasterState.presentMask = (1u << rq::kCpSnapRegCount) - 1u;

  dc.rasterState.regs[rq::kCpSnapWinOffset] = 0u;
  dc.rasterState.regs[rq::kCpSnapDepthClear] = 0u;
  dc.rasterState.presentMask &= ~((1u << rq::kCpSnapWinOffset) | (1u << rq::kCpSnapDepthClear));
  {
    static const bool s_noExtra = [] { const char* e = std::getenv("MCLA_NO_EXTRA_REGS"); return e && e[0] == '1'; }();
    if (!s_noExtra) {
      for (uint32_t k = 0; k < 4u; ++k) dc.blendFactorBits[k] = RdDev(devPtr, dev, 10464u + 4u * k);
      dc.sqContextMisc = RdDev(devPtr, dev, 10532u);
      dc.extraRegPresent = 3u;
      static std::atomic<uint32_t> s_ex{0};
      const uint32_t c = s_ex.fetch_add(1) + 1;
      if (c <= 4 || c % 100000 == 0)
        MCLA_LOG_INFO("EXTRA-REGS #{} blend={:08X} {:08X} {:08X} {:08X} sqMisc={:08X}", c, dc.blendFactorBits[0],
                      dc.blendFactorBits[1], dc.blendFactorBits[2], dc.blendFactorBits[3], dc.sqContextMisc);
    }
  }
  if (GnhDiag()) {

    static std::mutex s_m; static std::set<std::array<uint32_t, 5>> s_seen;
    const std::array<uint32_t, 5> k{dc.rasterState.regs[rq::kCpSnapPaClVteCntl], dc.rtSurfaceInfo & 0x3FFFu,
                                    RdDev(devPtr, dev, 10520), RdDev(devPtr, dev, 10524), dc.rasterState.regs[rq::kCpSnapDepthControl]};
    std::lock_guard<std::mutex> lk(s_m);
    if (s_seen.size() < 48 && s_seen.insert(k).second) {
      float f[2]; std::memcpy(f, &k[2], 8);
      MCLA_LOG_DEBUG("TEMP-ZPORT-CENSUS vte={:08X} pitch={} zscale={} zoff={} depthcontrol={:08X} zenable={} zwrite={} zfunc={} depthInfo={:08X}",
                     k[0], k[1], f[0], f[1], k[4], (k[4] >> 1) & 1u, (k[4] >> 2) & 1u, (k[4] >> 4) & 7u, dc.rtDepthInfo);
    }
  }

  ProdMark(4);

  static const bool s_noTexBlock = [] { const char* e = std::getenv("MCLA_NO_TEX_BLOCK"); return e && e[0] == '1'; }();
  const uint8_t *const fb = s_noTexBlock ? nullptr : (devPtr ? (devPtr + kDevFetch) : mcla::native::FastMemPtr(dev + kDevFetch, 32u * 24u));
  if (fb) {
    for (uint32_t slot = 0; slot < 32u; ++slot) {
      const uint8_t *const sp = fb + 24u * slot;
      if ((sp[3] & 3u) != 2u) continue;
      if (dc.textureCount >= rq::kCpMaxTextureDescriptors) break;
      uint32_t d1, d5;
      std::memcpy(&d1, sp + 4, 4); d1 = __builtin_bswap32(d1);
      std::memcpy(&d5, sp + 20, 4); d5 = __builtin_bswap32(d5);
      if (GnhDiag()) {
        uint32_t d0, d2, d3, d4;
        std::memcpy(&d0, sp, 4); d0 = __builtin_bswap32(d0);
        std::memcpy(&d2, sp + 8, 4); d2 = __builtin_bswap32(d2);
        std::memcpy(&d3, sp + 12, 4); d3 = __builtin_bswap32(d3);
        std::memcpy(&d4, sp + 16, 4); d4 = __builtin_bswap32(d4);
        struct T { uint32_t base, fmt, w, h; };
        static std::mutex m; static std::vector<std::pair<T, uint32_t>> tab; static uint32_t total = 0;
        const T t{d1 & 0xFFFFF000u, d1 & 0x3Fu, (d2 & 0x1FFFu) + 1, ((d2 >> 13) & 0x1FFFu) + 1};
        std::lock_guard<std::mutex> lk(m);
        ++total;
        bool f = false;
        for (auto &e : tab) if (!std::memcmp(&e.first, &t, sizeof t)) { ++e.second; f = true; break; }
        if (!f && tab.size() < 200) {
          tab.push_back({t, 1});
          MCLA_LOG_WARN("TEMP-3DP-TEX new#{} base={:08X} fmt={} {}x{} slot={} ps={} (d0={:08X} d1={:08X} d2={:08X} d3={:08X} d4={:08X} d5={:08X})", tab.size(), t.base, t.fmt, t.w, t.h, slot, ps ? 1 : 0, d0, d1, d2, d3, d4, d5);
        }
        if (total % 400000 == 0)
          for (size_t i = 0; i < tab.size(); ++i)
            MCLA_LOG_WARN("TEMP-3DP-TEX-TAB total={} base={:08X} fmt={} {}x{} count={}", total, tab[i].first.base, tab[i].first.fmt, tab[i].first.w, tab[i].first.h, tab[i].second);
      }
      const uint32_t phys = d1 & 0xFFFFF000u;
      dc.texturePoolVa[dc.textureCount] = (phys < 0x20000000u) ? PhysToPool(phys) : PhysViewPage(phys);
      const uint32_t mipPhys = d5 & 0xFFFFF000u;
      dc.texturePoolVaMip[dc.textureCount] = mipPhys ? ((mipPhys < 0x20000000u) ? PhysToPool(mipPhys) : PhysViewPage(mipPhys)) : 0u;
      dc.textureFetchSlot[dc.textureCount] = static_cast<uint8_t>(slot);
      std::memcpy(dc.textureDescriptorBytes[dc.textureCount], sp, 24u);
      ++dc.textureCount;
    }
  } else {
    for (uint32_t slot = 0; slot < 32u; ++slot) {
      const uint32_t a = dev + kDevFetch + 24 * slot;
      if ((Rd(a) & 3u) != 2u) continue;
      if (dc.textureCount >= rq::kCpMaxTextureDescriptors) break;
      const uint32_t phys = Rd(a + 4) & 0xFFFFF000u;
      dc.texturePoolVa[dc.textureCount] = (phys < 0x20000000u) ? PhysToPool(phys) : PhysViewPage(phys);
      const uint32_t mipPhys = Rd(a + 20) & 0xFFFFF000u;
      dc.texturePoolVaMip[dc.textureCount] = mipPhys ? ((mipPhys < 0x20000000u) ? PhysToPool(mipPhys) : PhysViewPage(mipPhys)) : 0u;
      dc.textureFetchSlot[dc.textureCount] = static_cast<uint8_t>(slot);
      for (uint32_t d = 0; d < 6u; ++d) {
        const uint32_t w = Rd(a + 4 * d);
        for (uint32_t k = 0; k < 4u; ++k)
          dc.textureDescriptorBytes[dc.textureCount][4 * d + k] =
              static_cast<uint8_t>(w >> (24 - 8 * k));
      }
      ++dc.textureCount;
    }
  }

  static const bool s_tempReplayTail = [] {
    const char* e = std::getenv("MCLA_TEMP_REPLAY_TAIL");
    return e && e[0] == '1';
  }();
  if (s_tempReplayTail) {
    for (uint32_t i = 0; i < 48u; ++i) nd.dc.devTail[i] = RdDev(devPtr, dev, 0x2780 + 4 * i);
  }
  ProdMark(5);
  nd.constReuse = false;
  nd.constPatch = false;
  if (dirty.valid && !ConstDirtyOff() && t_lastBankOk && vs == t_lastBankVs && ps == t_lastBankPs &&
      dev == t_lastBankDev && t_lastConstBank && t_lastConstSeq != 0u &&
      g_nativeSeq.load(std::memory_order_relaxed) + 1u - t_lastConstSeq < 2048u) {
    if ((dirty.vs | dirty.ps) == 0u) {
      nd.constReuse = true;
    } else {
      nd.constPatch = true;
      nd.patchVs = dirty.vs;
      nd.patchPs = dirty.ps;
      nd.patchDev = dev;
      nd.patchVsProg = vs;
      nd.patchPsProg = ps;
    }
  }
  if ((nd.constReuse || nd.constPatch) && !ConstDirtyVerify()) {
    s_nBuilt.fetch_add(1, std::memory_order_relaxed);
    ProdMark(6);
    return true;
  }
  CopyBankFast(devPtr, kDevVsConst, dev + kDevVsConst, nd.vs.data());
  CopyBankFast(devPtr, kDevPsConst, dev + kDevPsConst, nd.ps.data());
  t_lastBankVs = vs;
  t_lastBankPs = ps;
  t_lastBankDev = dev;
  {
    const uint32_t dv = vs ? ApplyShaderDefs(vs + 872, Rd(vs + 32), false, nd.vs.data()) : 0;
    const uint32_t dp = ps ? ApplyShaderDefs(ps + 40, Rd(ps + 24), true, nd.ps.data()) : 0;
    static std::atomic<uint32_t> s_nd{0};
    const uint32_t q = s_nd.fetch_add(1) + 1;
    if (q <= 6 || (q % 50000) == 0)
      MCLA_LOG_WARN("TEMP-DEFS-APPLY #{} vs={:08X} defsVs={} ps={:08X} defsPs={} psC252.x(be)={:02X}{:02X}{:02X}{:02X}",
                    q, vs, dv, ps, dp, nd.ps[4032], nd.ps[4033], nd.ps[4034], nd.ps[4035]);
  }
  s_nBuilt.fetch_add(1, std::memory_order_relaxed);
  ProdMark(6);
  return true;
}

std::shared_ptr<rq::DrawConstBank> MakeConstSnapshot(const uint8_t *vs, const uint8_t *ps) {
  auto snap = std::make_shared_for_overwrite<rq::DrawConstBank>();
  std::memcpy(snap->vs, vs, kBank);
  std::memcpy(snap->ps, ps, kBank);
  return snap;
}
void BuildPatchedBank(const NativeDraw &nd, const rq::DrawConstBank &base, uint8_t *outVs, uint8_t *outPs) {
  std::memcpy(outVs, base.vs, kBank);
  std::memcpy(outPs, base.ps, kBank);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  auto patch = [&](uint64_t mask, uint32_t src, uint8_t *out) {
    if (mask == 0u) return;
    const uint8_t *fp = mcla::native::FastMemPtr(src, kBank);
    for (uint32_t b = 0; b < 64u; ++b) {
      if (!(mask & (1ull << (63u - b)))) continue;
      if (fp) std::memcpy(out + b * 64u, fp + b * 64u, 64u);
      else (void)mem.ReadBytes(src + b * 64u, out + b * 64u, 64u);
    }
  };
  patch(nd.patchVs, nd.patchDev + kDevVsConst, outVs);
  patch(nd.patchPs, nd.patchDev + kDevPsConst, outPs);
  if (nd.patchVsProg) (void)ApplyShaderDefs(nd.patchVsProg + 872, Rd(nd.patchVsProg + 32), false, outVs);
  if (nd.patchPsProg) (void)ApplyShaderDefs(nd.patchPsProg + 40, Rd(nd.patchPsProg + 24), true, outPs);
}

std::atomic<uint32_t> s_nBankDedup{0};

struct ImmSnapEntry { std::atomic<uint32_t> id{0}; uint32_t base = 0, len = 0; uint64_t start = 0; bool replay = false; };
constexpr uint32_t kImmEntries = 65536;
constexpr uint64_t kImmArena = 32ull << 20;
ImmSnapEntry *const g_immIndex =
    g_mode == mcla::gnh::Mode::kNative ? new ImmSnapEntry[kImmEntries] : nullptr;
uint8_t *const g_immArena =
    g_mode == mcla::gnh::Mode::kNative ? new uint8_t[kImmArena] : nullptr;
std::atomic<uint64_t> g_immCursor{0};

bool ImmSnapOff() {
  static const bool off = std::getenv("MCLA_NO_IMM_VB_SNAPSHOT") != nullptr;
  return off || !g_immIndex;
}

void PublishImm(uint32_t seq, uint32_t base, uint32_t len, uint64_t start, bool replay) {
  ImmSnapEntry &e = g_immIndex[seq % kImmEntries];
  e.id.store(0, std::memory_order_release);
  e.base = base;
  e.len = len;
  e.start = start;
  e.replay = replay;
  e.id.store(0x80000000u | (seq & 0x7FFFFFFFu), std::memory_order_release);
}

bool SnapshotImm(const ImmStream &imm, uint32_t seq) {
  if (ImmSnapOff() || !imm.on || imm.bytes == 0u || imm.bytes > kImmArena / 8u) return false;
  const uint32_t base = PhysToPool(XdkPhys(imm.va));
  if (base == 0u) return false;
  const uint64_t start = g_immCursor.fetch_add(imm.bytes, std::memory_order_acq_rel);
  const uint32_t off0 = static_cast<uint32_t>(start % kImmArena);
  const uint32_t first = static_cast<uint32_t>(std::min<uint64_t>(imm.bytes, kImmArena - off0));
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!mem.ReadBytes(base, g_immArena + off0, first)) return false;
  if (first < imm.bytes && !mem.ReadBytes(base + first, g_immArena, imm.bytes - first)) return false;
  PublishImm(seq, base, imm.bytes, start, false);
  return true;
}

void SnapshotImmBytes(uint32_t base, const std::vector<uint8_t> &bytes, uint32_t seq) {
  const uint32_t len = static_cast<uint32_t>(bytes.size());
  if (ImmSnapOff() || base == 0u || len == 0u || len > kImmArena / 8u) return;
  const uint64_t start = g_immCursor.fetch_add(len, std::memory_order_acq_rel);
  const uint32_t off0 = static_cast<uint32_t>(start % kImmArena);
  const uint32_t first = static_cast<uint32_t>(std::min<uint64_t>(len, kImmArena - off0));
  std::memcpy(g_immArena + off0, bytes.data(), first);
  if (first < len) std::memcpy(g_immArena, bytes.data() + first, len - first);
  PublishImm(seq, base, len, start, true);
}

bool ImmPubOff() {
  static const bool off = std::getenv("MCLA_NO_IMM_PUBLISH") != nullptr;
  return off || ImmSnapOff();
}

uint32_t ImmPubMax() {
  static const uint32_t cap = [] {
    const uint32_t dflt = 16384u;
    const uint64_t hard = kImmArena / 8u;
    const char *e = std::getenv("MCLA_IMM_PUB_MAX_BYTES");
    if (e == nullptr || e[0] == '\0') return dflt;
    const unsigned long long v = std::strtoull(e, nullptr, 10);
    if (v == 0ull) return dflt;
    return static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(v), hard));
  }();
  return cap;
}

std::atomic<uint32_t> s_immPubAtt{0}, s_immPubOk{0}, s_immPubCap{0}, s_immPubRange{0}, s_immPubFail{0};
std::atomic<uint64_t> s_immPubBytes{0};

void ImmPubLog() {
  const uint32_t n = s_immPubAtt.load(std::memory_order_relaxed);
  if (n == 0u || (n > 4u && (n % 20000u) != 0u)) return;
  const uint32_t ok = s_immPubOk.load(std::memory_order_relaxed);
  MCLA_LOG_INFO("IMM-SNAP-PUBLISH att={} ok={} readFail={} capSkip={} rangeSkip={} avgBytes={} maxBytes={}",
                n, ok, s_immPubFail.load(std::memory_order_relaxed),
                s_immPubCap.load(std::memory_order_relaxed),
                s_immPubRange.load(std::memory_order_relaxed),
                ok ? static_cast<double>(s_immPubBytes.load(std::memory_order_relaxed)) / static_cast<double>(ok) : 0.0,
                ImmPubMax());
}

void SnapshotImmWindow(const rq::DrawCapturedCommand &dc, uint32_t seq) {
  if (ImmPubOff() || dc.vbStreamCount == 0u) return;
  uint32_t base = 0, size = 0, stride = 0;
  for (uint32_t s = 0; s < dc.vbStreamCount && s < 4u; ++s) {
    if (dc.vbStreams[s].slotIndex != 95u) continue;
    base = dc.vbStreams[s].vbBase;
    size = dc.vbStreams[s].vbSize;
    stride = dc.vbStreams[s].vbStride;
    break;
  }
  if (base == 0u || size == 0u || stride == 0u) return;
  s_immPubAtt.fetch_add(1, std::memory_order_relaxed);
  uint64_t off64 = (dc.sourceSelect == 2u)
      ? static_cast<uint64_t>(dc.idxOffset) * static_cast<uint64_t>(stride)
      : 0ull;
  uint64_t len64 = static_cast<uint64_t>(dc.numIndices) * static_cast<uint64_t>(stride);
  if (len64 == 0ull) {
    len64 = static_cast<uint64_t>(size);
  }
  if (off64 >= static_cast<uint64_t>(size)) off64 = 0ull;
  if (len64 > static_cast<uint64_t>(size) - off64) len64 = static_cast<uint64_t>(size) - off64;
  if (len64 > static_cast<uint64_t>(ImmPubMax())) {
    len64 = static_cast<uint64_t>(ImmPubMax());
    s_immPubCap.fetch_add(1, std::memory_order_relaxed);
  }
  if (len64 == 0ull) {
    s_immPubRange.fetch_add(1, std::memory_order_relaxed);
    ImmPubLog();
    return;
  }
  const uint32_t src = base + static_cast<uint32_t>(off64);
  const uint32_t len = static_cast<uint32_t>(len64);
  const uint64_t start = g_immCursor.fetch_add(len64, std::memory_order_acq_rel);
  const uint32_t off0 = static_cast<uint32_t>(start % kImmArena);
  const uint32_t first = static_cast<uint32_t>(std::min<uint64_t>(len64, kImmArena - off0));
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!mem.ReadBytes(src, g_immArena + off0, first) ||
      (first < len && !mem.ReadBytes(src + first, g_immArena, len - first))) {
    s_immPubFail.fetch_add(1, std::memory_order_relaxed);
    ImmPubLog();
    return;
  }
  PublishImm(seq, src, len, start, false);
  s_immPubOk.fetch_add(1, std::memory_order_relaxed);
  s_immPubBytes.fetch_add(len64, std::memory_order_relaxed);
  {
    static std::atomic<uint32_t> s_psq{0};
    const uint32_t qn = s_psq.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (qn <= 8u || (qn % 200000u) == 0u)
      MCLA_LOG_INFO("IMM-PUB-SEQ #{} seq={} base={:08X} len={}", qn, seq, src, len);
  }
  ImmPubLog();
}

std::mutex g_cmpMutex;
std::deque<std::unique_ptr<NativeDraw>> g_cmpQueue;

void Submit(NativeDraw &nd, uint32_t dev = 0, const ImmStream *imm = nullptr,
            const RecordedCbOp *rop = nullptr, bool immPub = false) {
  if (dev != 0u && TryRecordCbDraw(dev, nd, imm)) {
    t_lastBankOk = false;
    return;
  }
  const uint32_t seq = g_nativeSeq.fetch_add(1, std::memory_order_relaxed) + 1;
  (rop ? g_ftReplayDraws : g_ftDirect).fetch_add(1, std::memory_order_relaxed);
  nd.dc.cpSeq = seq;
  nd.dc.dev = dev;
  bool published = false;
  if (imm) published = SnapshotImm(*imm, seq);
  else if (rop && rop->immBase != 0u) { SnapshotImmBytes(rop->immBase, rop->immBytes, seq); published = true; }
  if (!published && immPub) SnapshotImmWindow(nd.dc, seq);
  if (g_mode == mcla::gnh::Mode::kBoth) {
    auto copy = std::make_unique<NativeDraw>(nd);
    std::lock_guard<std::mutex> lk(g_cmpMutex);
    if (g_cmpQueue.size() >= 4096) {
      g_cmpQueue.pop_front();
      s_nCmpNativeOnly.fetch_add(1);
    }
    g_cmpQueue.push_back(std::move(copy));
    return;
  }

  static const bool s_noBankDedup = [] { const char *e = std::getenv("MCLA_NO_BANK_DEDUP"); return e && e[0] == '1'; }();
  uint32_t &t_lastSeq = t_lastConstSeq;
  uint32_t id = 0;
  std::shared_ptr<const rq::DrawConstBank> bankSnap;
  if (nd.constPatch && t_lastConstBank) {
    const rq::DrawConstBank &base = *t_lastConstBank;
    if (ConstDirtyVerify()) {
      static thread_local std::array<uint8_t, kBank> t_pvs, t_pps;
      BuildPatchedBank(nd, base, t_pvs.data(), t_pps.data());
      const bool bad = std::memcmp(t_pvs.data(), nd.vs.data(), kBank) != 0 || std::memcmp(t_pps.data(), nd.ps.data(), kBank) != 0;
      const uint32_t r = s_constPatch.fetch_add(1, std::memory_order_relaxed) + 1;
      const uint32_t m = bad ? s_constPatchMismatch.fetch_add(1, std::memory_order_relaxed) + 1
                             : s_constPatchMismatch.load(std::memory_order_relaxed);
      if (r == 1u || (r % 100000u) == 0u || (bad && m <= 16u))
        MCLA_LOG_ERROR("CONST-PATCH-VERIFY checked={} mismatch={} vsMask={:016X} psMask={:016X}", r, m, nd.patchVs, nd.patchPs);
    } else {
      id = 0x80000000u | (seq & 0x7FFFFFFFu);
      auto snap = std::make_shared_for_overwrite<rq::DrawConstBank>();
      BuildPatchedBank(nd, base, snap->vs, snap->ps);
      t_lastSeq = seq;
      t_lastConstBank = snap;
      bankSnap = snap;
      const uint32_t r = s_constPatch.fetch_add(1, std::memory_order_relaxed) + 1;
      if (r == 1u || (r % 1000000u) == 0u) MCLA_LOG_INFO("CONST-DIRTY-PATCH n={}", r);
    }
  }
  if (nd.constReuse && !ConstDirtyVerify()) {
    id = 0x80000000u | (t_lastSeq & 0x7FFFFFFFu);
    bankSnap = t_lastConstBank;
    const uint32_t r = s_constReuse.fetch_add(1, std::memory_order_relaxed) + 1;
    if (r == 1u || (r % 1000000u) == 0u)
      MCLA_LOG_INFO("CONST-DIRTY-REUSE n={}", r);
  }
  const uint32_t reuseExpect = 0x80000000u | (t_lastSeq & 0x7FFFFFFFu);
  if (id == 0 && !s_noBankDedup && t_lastSeq != 0 && seq - t_lastSeq < 2048u && t_lastConstBank &&
      std::memcmp(t_lastConstBank->vs, nd.vs.data(), kBank) == 0 &&
      std::memcmp(t_lastConstBank->ps, nd.ps.data(), kBank) == 0) {
    id = 0x80000000u | (t_lastSeq & 0x7FFFFFFFu);
    bankSnap = t_lastConstBank;
    s_nBankDedup.fetch_add(1, std::memory_order_relaxed);
  }
  if (id == 0) {
    id = 0x80000000u | (seq & 0x7FFFFFFFu);
    t_lastSeq = seq;
    bankSnap = MakeConstSnapshot(nd.vs.data(), nd.ps.data());
    t_lastConstBank = bankSnap;
  }
  if (nd.constReuse && ConstDirtyVerify()) {
    const uint32_t r = s_constReuse.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t m = id != reuseExpect ? s_constReuseMismatch.fetch_add(1, std::memory_order_relaxed) + 1
                                         : s_constReuseMismatch.load(std::memory_order_relaxed);
    if (r == 1u || (r % 100000u) == 0u || (id != reuseExpect && m <= 16u))
      MCLA_LOG_ERROR("CONST-DIRTY-VERIFY checked={} mismatch={} seq={}", r, m, seq);
  }
  t_lastBankOk = (rop == nullptr);
  ProdMark(7);
  nd.dc.frameId = id;
  nd.dc.constBank = std::move(bankSnap);
  if (LeanCopy()) {
    rq::g_commandQueue.push_draw(nd.dc);
  } else {
    rq::RenderCommand cmd;
    cmd.type = rq::RenderCommand::DRAW_CAPTURED;
    cmd.data = nd.dc;
    rq::g_commandQueue.push(std::move(cmd));
  }
  ProdMark(8);
  const uint32_t n = s_nPushed.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n % 100000 == 0) MCLA_LOG_INFO("GNH-BANK-DEDUP pushed={} reused={}", n, s_nBankDedup.load(std::memory_order_relaxed));
  if (nd.dc.vsProgram.bodyRef || nd.dc.psProgram.bodyRef) {
    static thread_local uint64_t refVs = 0, refPs = 0, refBytes = 0;
    refVs += nd.dc.vsProgram.bodyRef != 0;
    refPs += nd.dc.psProgram.bodyRef != 0;
    refBytes += 4u * ((nd.dc.vsProgram.bodyRef ? nd.dc.vsProgram.captured : 0u) +
                      (nd.dc.psProgram.bodyRef ? nd.dc.psProgram.captured : 0u));
    if (n <= 8 || n % 100000 == 0)
      MCLA_LOG_INFO("GNH-SHADER-REF pushes={} threadVs={} threadPs={} threadBytes={}", n, refVs, refPs, refBytes);
  }
  if (n <= 8 || n % 5000 == 0) {
    const auto &dc = nd.dc;
    MCLA_LOG_INFO("GNH-P2-DRAW #{} prim={} numIdx={} vb={:08X}+{} stride={} fmtB={} "
                  "elem={} full={} vsProg={:08X}/sp{}/{}d psProg={:08X}/sp{}/{}d "
                  "tex={} rs[clip={:08X} sc={:08X} vte={:08X} color={:08X} blend={:08X} "
                  "mask={:08X} depth={:08X}]",
                  n, dc.primitiveTopology, dc.numIndices, dc.vbBase, dc.vbSize,
                  dc.vbStride, dc.vbFormat.bytes, dc.vbElementCount, dc.vbFullCount,
                  dc.vsProgram.guestAddr, dc.vsProgram.addrSpace, dc.vsProgram.dwords,
                  dc.psProgram.guestAddr, dc.psProgram.addrSpace, dc.psProgram.dwords,
                  dc.textureCount, dc.rasterState.regs[0], dc.rasterState.regs[1],
                  dc.rasterState.regs[2], dc.rasterState.regs[8], dc.rasterState.regs[9],
                  dc.rasterState.regs[10], dc.rasterState.regs[11]);
  }
}

std::atomic<uint32_t> s_nIdxProduced{0};
void Produce(uint32_t dev, uint32_t prim, uint32_t count, uint32_t idxOffset,
             const ImmStream &imm, const IdxSrc &ix = IdxSrc{}, const DrawDirtyMasks &dirty = {}) {
  LARGE_INTEGER tp0; const bool tp = mcla::gnh::TempProducerOn(); if (tp) QueryPerformanceCounter(&tp0);
  struct TpEnd { LARGE_INTEGER s; bool on; ~TpEnd() { if (on) { LARGE_INTEGER e; QueryPerformanceCounter(&e); mcla::gnh::ProdTime(0, e.QuadPart - s.QuadPart); } } } tpEnd{tp0, tp};
  {
    static std::atomic<uint64_t> s_prim[32]{};
    static std::atomic<uint64_t> s_pt{0};
    s_prim[prim & 31u].fetch_add(1, std::memory_order_relaxed);
    const uint64_t pt = s_pt.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pt == 1 || (pt % 500000) == 0) {
      std::string h;
      for (uint32_t i = 0; i < 32; ++i) if (const uint64_t c = s_prim[i].load()) h += fmt::format(" p{}={}", i, c);
      MCLA_LOG_INFO("GNH-PRIM-HIST n={}{}", pt, h);
    }
  }
  ProdMark(-1);
  if (BuildDraw(t_draw, dev, prim, count, idxOffset, imm, ix, dirty)) {
    {
      static const uint32_t s_vbProbe = [](){
        const char* e = std::getenv("MCLA_VBPROBE");
        return (e && *e) ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
      }();
      if (s_vbProbe != 0u && t_draw.dc.vbBase == s_vbProbe) {
        static std::atomic<uint32_t> s_vbN{0};
        const uint32_t k = s_vbN.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (k <= 64u || (k % 1000u) == 0u)
          MCLA_LOG_INFO("VBPROBE #{} vb={:08X} psProg={:08X} vsProg={:08X} prim={} n={}",
                        k, t_draw.dc.vbBase, t_draw.dc.psProgram.guestAddr,
                        t_draw.dc.vsProgram.guestAddr, prim, count);
      }
    }
    Submit(t_draw, dev, imm.on ? &imm : nullptr, nullptr, true);
    if (ix.bytes) {
      const uint32_t n = s_nIdxProduced.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n % 2000 == 0) MCLA_LOG_INFO("GNH-IDXPROD #{} unproduced={} refused={}", n,
                                       s_nIdxUnproduced.load(), s_nRefused.load());
    }
  } else {
    t_lastBankOk = false;
  }
}

void Miss(uint32_t f, uint32_t nat, uint32_t pm4) {
  const uint32_t n = s_fieldMiss[f].fetch_add(1) + 1;
  if (n <= 4 || n % 2000 == 0)
    MCLA_LOG_WARN("GNH-CMP-MISS #{} field={} native={:08X} pm4={:08X}", n,
                  kFieldNames[f], nat, pm4);
}

uint32_t Fnv(const void *p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<const uint8_t *>(p)[i]) * 16777619u;
  return h;
}

void Compare(const NativeDraw &nd, const rq::DrawCapturedCommand &p) {
  const rq::DrawCapturedCommand &n = nd.dc;
  bool clean = true;
  auto chk = [&](uint32_t f, uint32_t a, uint32_t b) {
    if (a != b) { clean = false; Miss(f, a, b); }
  };
  chk(0, n.vbBase, p.vbBase);
  chk(1, n.vbSize, p.vbSize);
  chk(2, n.vbStride, p.vbStride);
  chk(3, n.vbFormat.xenos, p.vbFormat.xenos);
  chk(4, n.vbElementCount, p.vbElementCount);
  chk(5, Fnv(n.vbElements, sizeof n.vbElements), Fnv(p.vbElements, sizeof p.vbElements));
  chk(6, Fnv(n.vbStreams, sizeof n.vbStreams), Fnv(p.vbStreams, sizeof p.vbStreams));
  chk(7, n.primitiveTopology, p.primitiveTopology);
  chk(8, n.numIndices, p.numIndices);
  chk(9, n.idxOffset, p.idxOffset);
  chk(10, n.initiator, p.initiator);
  chk(11, n.vsProgram.guestAddr, p.vsProgram.guestAddr);
  chk(12, Fnv(n.vsProgram.body, sizeof n.vsProgram.body), Fnv(p.vsProgram.body, sizeof p.vsProgram.body));
  chk(13, n.psProgram.guestAddr, p.psProgram.guestAddr);
  chk(14, Fnv(n.psProgram.body, sizeof n.psProgram.body), Fnv(p.psProgram.body, sizeof p.psProgram.body));
  for (uint32_t i = 0; i < rq::kCpSnapRegCount; ++i)
    if ((p.rasterState.presentMask >> i) & 1u)
      chk(15, (i << 24) ^ n.rasterState.regs[i], (i << 24) ^ p.rasterState.regs[i]);
  chk(16, n.textureCount, p.textureCount);
  chk(17, Fnv(n.textureDescriptorBytes, sizeof n.textureDescriptorBytes),
      Fnv(p.textureDescriptorBytes, sizeof p.textureDescriptorBytes));
  chk(18, Fnv(n.texturePoolVa, sizeof n.texturePoolVa), Fnv(p.texturePoolVa, sizeof p.texturePoolVa));
  chk(21, Fnv(n.texturePoolVaMip, sizeof n.texturePoolVaMip), Fnv(p.texturePoolVaMip, sizeof p.texturePoolVaMip));
  static thread_local std::array<uint8_t, kBank> cv, cp;
  if (mcla::gpu::CpBuildShaderConstantBank(mcla::gpu::CpShaderStage::kVertex, cv.data(), kBank, nullptr))
    chk(19, Fnv(nd.vs.data(), kBank), Fnv(cv.data(), kBank));
  if (mcla::gpu::CpBuildShaderConstantBank(mcla::gpu::CpShaderStage::kPixel, cp.data(), kBank, nullptr))
    chk(20, Fnv(nd.ps.data(), kBank), Fnv(cp.data(), kBank));
  if (!clean && s_fieldMiss[19].load() >= 1 && s_fieldMiss[19].load() <= 3) {

    auto w = [](const uint8_t *b, int i) {
      return uint32_t(b[4 * i]) << 24 | uint32_t(b[4 * i + 1]) << 16 |
             uint32_t(b[4 * i + 2]) << 8 | b[4 * i + 3];
    };
    std::string t;
    auto diff = [&](const char *tag, const uint8_t *n, const uint8_t *c) {
      uint32_t cnt = 0;
      for (int e = 0; e < 256; ++e) {
        if (std::memcmp(n + 16 * e, c + 16 * e, 16) == 0) continue;
        if (cnt++ < 6)
          t += fmt::format(" {}c{}=[{:08X} {:08X} {:08X} {:08X}]/[{:08X} {:08X} {:08X} {:08X}]",
                           tag, e, w(n, 4 * e), w(n, 4 * e + 1), w(n, 4 * e + 2),
                           w(n, 4 * e + 3), w(c, 4 * e), w(c, 4 * e + 1),
                           w(c, 4 * e + 2), w(c, 4 * e + 3));
      }
      t += fmt::format(" {}DiffEntries={}", tag, cnt);
    };
    diff("vs", nd.vs.data(), cv.data());
    diff("ps", nd.ps.data(), cp.data());
    MCLA_LOG_WARN("GNH-CMP-CONST native/pm4{}", t);
  }
  s_nCmpMatched.fetch_add(1);
  if (clean) s_nCmpClean.fetch_add(1);
}

thread_local ImmStream t_imm;
thread_local uint32_t t_immDev = 0, t_immPrim = 0, t_immCount = 0;

void LogSum(uint32_t swaps) {
  static uint32_t lastSwaps = 0, lastPushed = 0, lastBridged = 0, lastBuilt = 0;
  const uint32_t built = s_nBuilt.load(), pushed = s_nPushed.load(),
                 bridged = s_nPm4Bridged.load();
  const uint32_t frames = swaps > lastSwaps ? swaps - lastSwaps : 1;
  std::string miss;
  for (uint32_t f = 0; f < kFields; ++f)
    if (uint32_t m = s_fieldMiss[f].load())
      miss += std::string(kFieldNames[f]) + "=" + std::to_string(m) + " ";
  MCLA_LOG_INFO("GNH-P2-SUM mode={} swaps={} native built={} pushed={} refused={} "
                "idxUnproduced={} idxProduced={} | pm4 bridged={} suppressed={} | perFrame "
                "nativeBuilt={:.1f} nativePushed={:.1f} pm4Bridged={:.1f} | cmp "
                "matched={} clean={} nativeOnly={} pm4Only={} miss[{}]",
                static_cast<uint32_t>(g_mode), swaps, built, pushed,
                s_nRefused.load(), s_nIdxUnproduced.load(), s_nIdxProduced.load(), bridged,
                s_nPm4Suppressed.load(), double(built - lastBuilt) / frames,
                double(pushed - lastPushed) / frames,
                double(bridged - lastBridged) / frames, s_nCmpMatched.load(),
                s_nCmpClean.load(), s_nCmpNativeOnly.load(), s_nCmpPm4Only.load(),
                miss);
  lastSwaps = swaps; lastPushed = pushed; lastBridged = bridged; lastBuilt = built;
}

}

namespace mcla::gnh {

Mode GetMode() { return g_mode; }
bool Pm4SubmitsDraws() { return g_mode != Mode::kNative; }
bool TempProducerOn() {
  static const bool on = [] {
    const char *e = std::getenv("MCLA_TEMP_PRODUCER");
    const char *p = std::getenv("MCLA_PERF_STAGES");
    return (e && e[0] == '1') || (p && p[0] == '1');
  }();
  return on;
}
void ProdTime(int which, long long ticks) {
  static std::atomic<long long> t[2]{}; static std::atomic<uint32_t> n[2]{}; static std::atomic<long long> last{0};
  t[which].fetch_add(ticks, std::memory_order_relaxed); n[which].fetch_add(1, std::memory_order_relaxed);
  LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f);
  long long l = last.load(std::memory_order_relaxed);
  if (l == 0) { last.store(c.QuadPart); return; }
  if (c.QuadPart - l < 2 * f.QuadPart || !last.compare_exchange_strong(l, c.QuadPart)) return;
  const long long t0 = t[0].exchange(0), t1 = t[1].exchange(0); const uint32_t n0 = n[0].exchange(0), n1 = n[1].exchange(0);
  MCLA_LOG_ERROR("TEMP-PRODUCER native: {} draws {:.1f} us/1000  pm4bridge: {} draws {:.1f} us/1000", n0,
                 n0 ? 1e9 * t0 / f.QuadPart / n0 : 0.0, n1, n1 ? 1e9 * t1 / f.QuadPart / n1 : 0.0);
  if (n0) {
    double s[kProdStages];
    for (int i = 0; i < kProdStages; ++i) s[i] = 1e9 * g_prodStage[i].exchange(0) / f.QuadPart / n0;
    MCLA_LOG_ERROR("TEMP-PRODUCER-STAGES ns/draw alloc={:.0f} vs={:.0f} ps={:.0f} elems={:.0f} rt={:.0f} tex={:.0f} banks={:.0f} constring={:.0f} push={:.0f}",
                   s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8]);
  }
}

void OnResolve(uint32_t dev, uint32_t flags, uint32_t rectVa, uint32_t destPointVa) {
  if (g_mode != Mode::kNative || dev == 0) return;
  static std::atomic<uint32_t> s_seq{0};
  const uint32_t n = s_seq.fetch_add(1) + 1;
  rq::ResolveCommand rc{};
  rc.flags = flags;
  rc.surfaceInfo = Rd(dev + 10368);
  const uint32_t rtIdx = flags & 7u;
  rc.colorInfo = rtIdx == 0 ? Rd(dev + 10372) : (rtIdx <= 3 ? Rd(dev + 10380 + 4 * (rtIdx - 1)) : Rd(dev + 10372));
  rc.depthInfo = Rd(dev + 10376);
  rc.scissorBr = Rd(dev + 10428);
  rc.copyControl = Rd(dev + 10776);
  rc.copyDestBase = Rd(dev + 10780);
  rc.copyDestPitch = Rd(dev + 10784);

  rc.copyDestInfo = Rd(dev + 10788);
  if (rc.copyDestInfo == 0u)
    rc.copyDestInfo = mcla::gpu::CpGuestRenderTargetInfo().copyDestInfo;

  rc.depthClear = Rd(dev + 10796);
  rc.colorClear[0] = Rd(dev + 10800);
  rc.colorClear[1] = Rd(dev + 10804);
  if (rectVa != 0) {
    rc.hasRect = 1;
    for (uint32_t i = 0; i < 4; ++i) rc.rect[i] = static_cast<int32_t>(Rd(rectVa + 4 * i));
  }
  if (destPointVa != 0) {
    rc.destX = static_cast<int32_t>(Rd(destPointVa));
    rc.destY = static_cast<int32_t>(Rd(destPointVa + 4));
  }
  rc.seq = n;
  static const bool s_vinylSync = rq::VinylReadbackOn();
  static uint32_t s_vinylBase = 0;
  const bool fmt6 = ((rc.copyDestInfo >> 7) & 0x3Fu) == 6u;
  const bool vinylBase = fmt6 && (rc.copyDestPitch & 0x3FFFu) == 512u && ((rc.copyDestPitch >> 16) & 0x3FFFu) == 512u;
  if (vinylBase) s_vinylBase = rc.copyDestBase;
  const bool vinylL0 = fmt6 && (rc.copyDestPitch & 0x3FFFu) == 1024u && ((rc.copyDestPitch >> 16) & 0x3FFFu) == 1024u;
  const bool vinyl = s_vinylSync && (vinylBase || vinylL0 || (fmt6 && s_vinylBase != 0u &&
                     rc.copyDestBase - s_vinylBase >= 0x100000u && rc.copyDestBase - s_vinylBase <= 0x157FFFu));
  if (TryRecordCbResolve(dev, rc)) {
    if (vinyl) {
      static std::atomic<uint32_t> s_cbv{0};
      if (s_cbv.fetch_add(1) < 8) MCLA_LOG_ERROR("VINYL-RB-SYNC cb-recorded dest={:08X} (no wait)", rc.copyDestBase);
    }
    return;
  }
  if (vinyl) rc.rbTicket = rq::g_vinylRbIssued.fetch_add(1) + 1;
  if (n <= 12 || (n % 1000) == 0)
    MCLA_LOG_WARN("TEMP-RESOLVE-PRODUCE #{} flags={:X} surf={:08X} color={:08X} depth={:08X} copyCtl={:08X} destBase={:08X} destPitch={:08X} destInfo={:08X} rect={}({},{},{},{}) dest=({},{}) clr={:08X}/{:08X} dclr={:08X}",
                  n, flags, rc.surfaceInfo, rc.colorInfo, rc.depthInfo, rc.copyControl, rc.copyDestBase,
                  rc.copyDestPitch, rc.copyDestInfo, rc.hasRect, rc.rect[0], rc.rect[1], rc.rect[2], rc.rect[3],
                  rc.destX, rc.destY, rc.colorClear[0], rc.colorClear[1], rc.depthClear);
  rq::RenderCommand cmd;
  cmd.type = rq::RenderCommand::RESOLVE_GUEST;
  cmd.data = rc;
  rq::g_commandQueue.push(std::move(cmd));
}

void OnClear(uint32_t dev, uint32_t flags, const float color[4], float z, uint32_t stencil, uint32_t rectVa,
             uint32_t count) {
  static const bool off = [] { const char *e = std::getenv("MCLA_NO_GUEST_CLEAR"); return e && e[0] == '1'; }();
  if (off || g_mode != Mode::kNative || dev == 0) return;
  static std::atomic<uint32_t> s_seq{0};
  rq::ClearCommand cc{};
  cc.flags = flags;
  cc.surfaceInfo = Rd(dev + 10368);
  cc.colorInfo = Rd(dev + 10372);
  cc.depthInfo = Rd(dev + 10376);
  cc.scissorBr = Rd(dev + 10428);
  std::memcpy(cc.color, color, sizeof cc.color);
  cc.z = z;
  cc.stencil = stencil;
  if (rectVa != 0 && count != 0) {
    cc.nRects = count > 8 ? 8 : count;
    for (uint32_t r = 0; r < cc.nRects; ++r)
      for (uint32_t i = 0; i < 4; ++i) cc.rect[r][i] = static_cast<int32_t>(Rd(rectVa + 16 * r + 4 * i));
  }
  cc.seq = s_seq.fetch_add(1) + 1;
  if (TryRecordCbClear(dev, cc)) return;
  rq::RenderCommand cmd;
  cmd.type = rq::RenderCommand::CLEAR_GUEST;
  cmd.data = cc;
  rq::g_commandQueue.push(std::move(cmd));
}

bool Pm4BridgeDraw(const mcla::native::DrawCapturedCommand &dc) {
  s_nPm4Bridged.fetch_add(1);
  {
    static std::atomic<uint32_t> byMode[8]; static std::atomic<uint32_t> nLog{0};
    const auto gt = mcla::gpu::CpGuestRenderTargetInfo();
    const uint32_t mm = byMode[gt.edramMode & 7].fetch_add(1) + 1;
    if (gt.edramMode == 6 || gt.edramMode == 5) {
      struct C { uint32_t base, pitch, info, ctl, cb, cf, sp; };
      static std::mutex m; static std::vector<std::pair<C, uint32_t>> tab;
      const C c{gt.copyDestBase, gt.copyDestPitch, gt.copyDestInfo, gt.copyControl, gt.colorBase, gt.colorFormat, gt.surfacePitch};
      const uint32_t q = nLog.fetch_add(1) + 1;
      std::lock_guard<std::mutex> lk(m);
      bool f = false;
      for (auto &e : tab) if (!std::memcmp(&e.first, &c, sizeof c)) { ++e.second; f = true; break; }
      if (!f && tab.size() < 80) {
        tab.push_back({c, 1});
        MCLA_LOG_WARN("TEMP-3DP-COPY new#{} at copy {} mode={} destBase={:08X} destPitch={:08X}(w={} h={}) destInfo={:08X} copyCtl={:08X} srcColorBase={} srcFmt={} surfPitch={} suppressed={}",
          tab.size(), q, gt.edramMode, c.base, c.pitch, c.pitch & 0x3FFF, (c.pitch >> 16) & 0x3FFF, c.info, c.ctl, c.cb, c.cf, c.sp, g_mode == Mode::kNative ? 1 : 0);
      }
      if (q % 100 == 0)
        for (size_t k = 0; k < tab.size(); ++k)
          MCLA_LOG_WARN("TEMP-3DP-COPY-TAB copies={} destBase={:08X} info={:08X} srcBase={} srcFmt={} count={}", q, tab[k].first.base, tab[k].first.info, tab[k].first.cb, tab[k].first.cf, tab[k].second);
    }
    (void)mm;
  }
  if (g_mode == Mode::kNative) {
    s_nPm4Suppressed.fetch_add(1);
    return false;
  }
  if (g_mode == Mode::kBoth && dc.opcode == 0x22u) {

    std::unique_ptr<NativeDraw> twin;
    {
      std::lock_guard<std::mutex> lk(g_cmpMutex);
      for (size_t i = 0; i < g_cmpQueue.size(); ++i) {
        const auto &c = g_cmpQueue[i]->dc;
        if (c.vbBase == dc.vbBase && c.numIndices == dc.numIndices &&
            c.primitiveTopology == dc.primitiveTopology) {
          twin = std::move(g_cmpQueue[i]);
          s_nCmpNativeOnly.fetch_add(static_cast<uint32_t>(i));
          g_cmpQueue.erase(g_cmpQueue.begin(), g_cmpQueue.begin() + i + 1);
          break;
        }
      }
    }
    if (twin) Compare(*twin, dc);
    else s_nCmpPm4Only.fetch_add(1);
  }
  return true;
}

int FillNativeImmVertexRange(uint32_t seq, uint32_t base, uint8_t *dst, uint32_t len,
                             uint32_t &hitOff, uint32_t &hitLen) {
  hitOff = 0u;
  hitLen = 0u;
  if (!g_immIndex || !g_immArena || seq == 0u || dst == nullptr || len == 0u) return 1;
  const uint32_t id = 0x80000000u | (seq & 0x7FFFFFFFu);
  ImmSnapEntry &e = g_immIndex[seq % kImmEntries];
  if (e.id.load(std::memory_order_acquire) != id) return 2;
  if (e.len == 0u) return 3;
  const uint64_t sBeg = e.base;
  const uint64_t sEnd = sBeg + static_cast<uint64_t>(e.len);
  const uint64_t rBeg = base;
  const uint64_t rEnd = rBeg + static_cast<uint64_t>(len);
  constexpr uint64_t addressLimit = 1ull << 32;
  if (sEnd > addressLimit || rEnd > addressLimit) return 3;
  const uint64_t oBeg = sBeg > rBeg ? sBeg : rBeg;
  const uint64_t oEnd = sEnd < rEnd ? sEnd : rEnd;
  if (oBeg >= oEnd) return 3;
  const bool replay = e.replay;
  if (replay && (oBeg != rBeg || oEnd != rEnd)) return 4;
  const uint64_t start = e.start + (oBeg - sBeg);
  const uint32_t off0 = static_cast<uint32_t>(start % kImmArena);
  const uint32_t n = static_cast<uint32_t>(oEnd - oBeg);
  const uint32_t dOff = static_cast<uint32_t>(oBeg - rBeg);
  const uint32_t first = static_cast<uint32_t>(std::min<uint64_t>(n, kImmArena - off0));
  std::memcpy(dst + dOff, g_immArena + off0, first);
  if (first < n) std::memcpy(dst + dOff + first, g_immArena, n - first);
  if (e.id.load(std::memory_order_acquire) != id ||
      g_immCursor.load(std::memory_order_acquire) - start > kImmArena) return 5;
  hitOff = dOff;
  hitLen = n;
  return replay ? 6 : 0;
}

static std::atomic<float> g_lastZClear{1.0f};
float LastGuestZClear() { return g_lastZClear.load(std::memory_order_relaxed); }
static void NoteZClear(double z) {
  if (z >= 0.0 && z <= 1.0) g_lastZClear.store(static_cast<float>(z), std::memory_order_relaxed);
}

}

PPC_FUNC_IMPL(__imp__sub_824195E8);
PPC_FUNC(sub_824195E8) {
  FN_FIRE("gpu_native_hooks:sub_824195E8");
  const uint32_t n = s_clear.fetch_add(1) + 1;
  if (Cadence(n))
    MCLA_LOG_INFO("GNH-CLEAR #{} dev={:08X} count={} rects={:08X} flags={:X} "
                  "color={:08X} z={} stencil={:X} edram={} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                  ctx.f1.f64, ctx.r9.u32, ctx.r10.u32, (uint32_t)ctx.lr);
  mcla::gnh::NoteZClear(ctx.f1.f64);
  const uint32_t dev = ctx.r3.u32, cnt = ctx.r4.u32, rects = ctx.r5.u32, flags = ctx.r6.u32, argb = ctx.r7.u32,
                 stencil = ctx.r9.u32;
  const float z = static_cast<float>(ctx.f1.f64);
  const float col[4] = {((argb >> 16) & 0xFFu) / 255.0f, ((argb >> 8) & 0xFFu) / 255.0f, (argb & 0xFFu) / 255.0f,
                        ((argb >> 24) & 0xFFu) / 255.0f};
  __imp__sub_824195E8(ctx, base);
  mcla::gnh::OnClear(dev, flags, col, z, stencil, rects, cnt);
}

PPC_FUNC_IMPL(__imp__sub_824194C0);
PPC_FUNC(sub_824194C0) {
  FN_FIRE("gpu_native_hooks:sub_824194C0");
  const uint32_t n = s_clearF.fetch_add(1) + 1;
  if (Cadence(n)) {
    const uint32_t dev = ctx.r3.u32, rect = ctx.r5.u32, col = ctx.r6.u32;
    MCLA_LOG_INFO("GNH-CLEARF #{} dev={:08X} flags={:X} rect={:08X}[{},{},{},{}] "
                  "color=({:.3f},{:.3f},{:.3f},{:.3f}) z={} stencil={:X} "
                  "rt0={:08X} ds={:08X}",
                  n, dev, ctx.r4.u32, rect, Rd(rect), Rd(rect + 4), Rd(rect + 8),
                  Rd(rect + 12), RdF(col), RdF(col + 4), RdF(col + 8),
                  RdF(col + 12), ctx.f1.f64, ctx.r8.u32, Rd(dev + 12440),
                  Rd(dev + 12456));
  }
  mcla::gnh::NoteZClear(ctx.f1.f64);
  const uint32_t dev = ctx.r3.u32, flags = ctx.r4.u32, rect = ctx.r5.u32, pc = ctx.r6.u32, stencil = ctx.r8.u32;
  const float z = static_cast<float>(ctx.f1.f64);
  const float col[4] = {pc ? RdF(pc) : 0.f, pc ? RdF(pc + 4) : 0.f, pc ? RdF(pc + 8) : 0.f, pc ? RdF(pc + 12) : 0.f};
  __imp__sub_824194C0(ctx, base);
  mcla::gnh::OnClear(dev, flags, col, z, stencil, rect, rect ? 1u : 0u);
}

PPC_FUNC_IMPL(__imp__sub_8241D230);
PPC_FUNC(sub_8241D230) {
  FN_FIRE("gpu_native_hooks:sub_8241D230");
  const uint32_t n = s_draw.fetch_add(1) + 1;
  if (Cadence(n)) {
    const uint32_t dev = ctx.r3.u32, vb0 = Rd(dev + 12460);
    MCLA_LOG_INFO("GNH-DRAW #{} dev={:08X} prim={} start={} count={} "
                  "vb0={:08X}(base={:08X} size={:08X}) vs={:08X} ps={:08X} lr={:08X}",
                  n, dev, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, vb0, Rd(vb0 + 24),
                  Rd(vb0 + 28), Rd(dev + 12696), Rd(dev + 12692),
                  (uint32_t)ctx.lr);
  }
  const uint32_t dev = ctx.r3.u32, prim = ctx.r4.u32, start = ctx.r5.u32,
                 cnt = ctx.r6.u32;
  __imp__sub_8241D230(ctx, base);

  if (Producing() && cnt != 0) Produce(dev, prim, cnt, start, ImmStream{});
}

bool Pm4Skip();
PPC_FUNC_IMPL(__imp__sub_8241D620);
PPC_FUNC(sub_8241D620) {
  FN_FIRE("gpu_native_hooks:sub_8241D620");
  const uint32_t n = s_drawIdx.fetch_add(1) + 1;
  if (Cadence(n)) {
    const uint32_t dev = ctx.r3.u32, ib = Rd(dev + 12436), vb0 = Rd(dev + 12460);
    MCLA_LOG_INFO("GNH-DRAWIDX #{} dev={:08X} prim={} baseVtx={} startIdx={} "
                  "idxCount={} ib={:08X}(hdr={:08X} base={:08X}) "
                  "vb0={:08X}(base={:08X} size={:08X}) vs={:08X} ps={:08X} lr={:08X}",
                  n, dev, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ib,
                  Rd(ib), Rd(ib + 24), vb0, Rd(vb0 + 24), Rd(vb0 + 28),
                  Rd(dev + 12696), Rd(dev + 12692), (uint32_t)ctx.lr);
  }

  const uint32_t pDev = ctx.r3.u32, pPrim = ctx.r4.u32, pBaseV = ctx.r5.u32,
                 pStart = ctx.r6.u32, pCnt = ctx.r7.u32;
  IdxSrc ix;
  bool ixOk = false;
  if (Producing()) {
    const uint32_t ib = Rd(pDev + 12436), hdr = Rd(ib);
    ix.wide = hdr >> 31;
    ix.swap = (hdr >> 29) & 3u;
    const uint32_t el = ix.wide ? 4u : 2u;
    ix.bytes = pCnt * el;
    ix.va = ib ? PhysToPool(XdkPhys(Rd(ib + 24) + pStart * el)) : 0u;
    ixOk = pCnt != 0 && ix.va != 0 && ix.bytes >= el;
    static std::atomic<uint32_t> s_h{0};
    const uint32_t h = s_h.fetch_add(1) + 1;
    if (h <= 12 || h % 100000 == 0)
      MCLA_LOG_INFO("GNH-IDXHDR #{} ib={:08X} hdr={:08X} wide={} swap={} base={:08X} "
                    "start={} cnt={} baseV={} -> pool={:08X}",
                    h, ib, hdr, ix.wide, ix.swap, Rd(ib + 24), pStart, pCnt,
                    static_cast<int32_t>(pBaseV), ix.va);
    if (!ixOk) s_nIdxUnproduced.fetch_add(1);
  }
  const uint32_t t3dDev = ctx.r3.u32, t3dBefore = Rd(t3dDev + 48);
  DrawDirtyMasks dirty;
  if (ixOk && Rd(pDev + 13516u) == 0u)
    dirty = {ReadGuestU64BE(pDev), ReadGuestU64BE(pDev + 8u), true};
  const uint32_t priorSeq = t_lastConstSeq;
  __imp__sub_8241D620(ctx, base);
  if (priorSeq != t_lastConstSeq) dirty.valid = false;
  if (ixOk) Produce(pDev, pPrim, pCnt, pBaseV, ImmStream{}, ix, dirty);
  else t_lastBankOk = false;
  {
    static std::atomic<uint32_t> s_k{0};
    const uint32_t k = s_k.fetch_add(1) + 1;
    if (k <= 12 || (k % 50000) == 0) {
      const uint32_t after = Rd(t3dDev + 48);
      MCLA_LOG_INFO("TEMP-3D-IDXRING #{} cur_before={:08X} cur_after={:08X} delta_dw={} dev+10940={:02X} "
                    "dev+13248..={:08X} {:08X} {:08X} | at before: {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                    k, t3dBefore, after, (int32_t)(after - t3dBefore) / 4, Rd(t3dDev + 10940) >> 24,
                    Rd(t3dDev + 13248), Rd(t3dDev + 13252), Rd(t3dDev + 13256),

                    Rd(t3dBefore), Rd(t3dBefore + 4), Rd(t3dBefore + 8), Rd(t3dBefore + 12),
                    Rd(t3dBefore + 16), Rd(t3dBefore + 20), Rd(t3dBefore + 24), Rd(t3dBefore + 28));
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_8241CD88);
PPC_FUNC(sub_8241CD88) {
  FN_FIRE("gpu_native_hooks:sub_8241CD88");
  const uint32_t n = s_beginV.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32, prim = ctx.r4.u32, cnt = ctx.r5.u32,
                 stride = ctx.r6.u32, lr = (uint32_t)ctx.lr;
  __imp__sub_8241CD88(ctx, base);

  if (Producing()) {
    t_imm = ImmStream{ctx.r3.u32, cnt * stride, ctx.r3.u32 != 0, stride};
    t_immDev = dev; t_immPrim = prim; t_immCount = cnt;
  }
  if (Cadence(n))
    MCLA_LOG_INFO("GNH-BEGINV #{} dev={:08X} prim={} count={} stride={} "
                  "ret={:08X} lr={:08X}",
                  n, dev, prim, cnt, stride, ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_8241D220);
PPC_FUNC(sub_8241D220) {
  FN_FIRE("gpu_native_hooks:sub_8241D220");
  const uint32_t dev = ctx.r3.u32;
  __imp__sub_8241D220(ctx, base);
  if (Producing() && t_imm.on && dev == t_immDev) {
    const uint32_t built0 = s_nBuilt.load();
    Produce(dev, t_immPrim, t_immCount, 0u, t_imm);
    if (t_imm.stride == 108u) {
      static std::atomic<uint32_t> s_n{0}, s_b{0};
      static std::mutex m; static std::vector<uint64_t> seen;
      const uint32_t ok = s_nBuilt.load() != built0 ? 1u : 0u;
      const uint32_t n = s_n.fetch_add(1) + 1, b = s_b.fetch_add(ok) + ok;
      const uint32_t vs = Rd(dev + kDevVs), ps = Rd(dev + kDevPs), bl = Rd(dev + 10552), dc = Rd(dev + 10548), cm = Rd(dev + 10460);
      const uint64_t key = (uint64_t(vs) << 32 | ps) ^ (uint64_t(bl) * 0x9E3779B97F4A7C15ull) ^ dc ^ (uint64_t(cm) << 17);
      bool fresh = false;
      { std::lock_guard<std::mutex> lk(m); if (seen.size() < 32 && std::find(seen.begin(), seen.end(), key) == seen.end()) { seen.push_back(key); fresh = true; } }
      if (fresh || n % 200 == 0)
        MCLA_LOG_WARN("PTFX-CENSUS n={} built~{} prim={} cnt={} vs={:08X} ps={:08X} blend0={:08X} depthCtl={:08X} colorMask={:08X} colorInfo={:08X} vte={:08X} vsC27=({},{},{},{}) psC128=({},{},{},{}) psC255=({},{},{},{}) vtx0col={:08X}{}",
                      n, b, t_immPrim, t_immCount, vs, ps, bl, dc, cm, Rd(dev + 10372), Rd(dev + 10572),
                      RdF(dev + kDevVsConst + 27 * 16), RdF(dev + kDevVsConst + 27 * 16 + 4), RdF(dev + kDevVsConst + 27 * 16 + 8), RdF(dev + kDevVsConst + 27 * 16 + 12),
                      RdF(dev + kDevPsConst + 128 * 16), RdF(dev + kDevPsConst + 128 * 16 + 4), RdF(dev + kDevPsConst + 128 * 16 + 8), RdF(dev + kDevPsConst + 128 * 16 + 12),
                      RdF(dev + kDevPsConst + 255 * 16), RdF(dev + kDevPsConst + 255 * 16 + 4), RdF(dev + kDevPsConst + 255 * 16 + 8), RdF(dev + kDevPsConst + 255 * 16 + 12),
                      Rd(t_imm.va + 24), fresh ? " NEW" : "");
    }
    t_imm.on = false;
  }
}

PPC_FUNC_IMPL(__imp__sub_82419E98);
PPC_FUNC(sub_82419E98) {
  FN_FIRE("gpu_native_hooks:sub_82419E98");
  const uint32_t n = s_swap.fetch_add(1) + 1;
  if (FrameTraceOn()) {
    static uint32_t s_lastRefused = 0;
    const uint32_t r = s_nRefused.load(std::memory_order_relaxed);
    MCLA_LOG_ERROR("GNH-FRAME swap={} direct={} replayDraws={} replayRuns={} predSkip={} unsealed={} recorded={} refused={}",
                   n, g_ftDirect.exchange(0), g_ftReplayDraws.exchange(0), g_ftReplayRuns.exchange(0),
                   g_ftReplayPredSkip.exchange(0), g_ftReplayUnsealed.exchange(0), g_ftRecorded.exchange(0),
                   r - s_lastRefused);
    s_lastRefused = r;
  }
  if (n <= 16 || (n % 300) == 0) {
    const uint32_t dev = ctx.r3.u32, fb = ctx.r4.u32;
    MCLA_LOG_INFO("GNH-SWAP #{} dev={:08X} front={:08X}(fetch+32={:08X} +36={:08X}) "
                  "params={:08X} devFrame={} lr={:08X}",
                  n, dev, fb, Rd(fb + 32), Rd(fb + 36), ctx.r5.u32,
                  Rd(dev + 16560), (uint32_t)ctx.lr);
    MCLA_LOG_INFO("GNH-SUM swaps={} clears={} clearFs={} draws={} drawIdx={} "
                  "beginV={}",
                  n, s_clear.load(), s_clearF.load(), s_draw.load(),
                  s_drawIdx.load(), s_beginV.load());
    if (Producing()) LogSum(n);
  }

  const std::string_view wantGamma =
      mcla::cvar::CVarSystem::Instance().GetString("mcla_display_gamma");
  const uint32_t wantedType =
      (wantGamma == "pc" || wantGamma == "PC" ||
       wantGamma == "srgb" || wantGamma == "sRGB") ? 1u : 2u;
  const uint32_t appliedType =
      mcla::gamma::g_appliedType.load(std::memory_order_relaxed);
  if (wantedType != appliedType) {
    static std::atomic<uint32_t> s_gammaRows{0};
    if (s_gammaRows.fetch_add(1) < 8)
      MCLA_LOG_INFO("DISPLAY-GAMMA swap #{} wantedType={} appliedType={} "
                    "hardwareRamp=NONE (backend applies no ramp; guest ramp "
                    "rebuild not attempted)", n, wantedType, appliedType);
  }

  __imp__sub_82419E98(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82322C78);
PPC_FUNC(sub_82322C78) {
  FN_FIRE("gpu_native_hooks:sub_82322C78");
  static const bool off = [] {
    const char *e = std::getenv("MCLA_CMDBUF_CACHE");
    return !(e && e[0] == '1');
  }();
  if (off) {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed))
      MCLA_LOG_INFO("CMDBUF-CACHE disabled (byte_8288D5D1 stays 0)");
    return;
  }
  __imp__sub_82322C78(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8241ABB8);
PPC_FUNC(sub_8241ABB8) {
  FN_FIRE("gpu_native_hooks:sub_8241ABB8");
  const uint32_t dev = ctx.r3.u32;
  const uint32_t pCB = ctx.r4.u32;
  __imp__sub_8241ABB8(ctx, base);
  if (mcla::gnh::GetMode() == mcla::gnh::Mode::kNative && NativeCbEnabled() && dev != 0u && pCB != 0u) {
    std::lock_guard<std::mutex> lk(s_cbMtx);
    RecordedCbEntry &e = s_cbMap[pCB];
    e.dev = dev;
    e.inheritVsMask = ReadGuestU64BE(pCB + 24u);
    e.inheritPsMask = ReadGuestU64BE(pCB + 32u);
    e.recording = true;
    e.sealed = false;
    e.ops = std::make_shared<std::vector<RecordedCbOp>>();
  }
}

PPC_FUNC_IMPL(__imp__sub_8241B6F0);
PPC_FUNC(sub_8241B6F0) {
  FN_FIRE("gpu_native_hooks:sub_8241B6F0");
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t pCB = ctx.r4.u32;
  const uint32_t pred = ctx.r5.u32;
  if (n <= 8 || (n % 500) == 0) {
    MCLA_LOG_INFO("TEMP-3D-CB run #{} dev={:08X} cb={:08X} cb[0..7]={:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} pred={} lr={:08X}",
                  n, dev, pCB, Rd(pCB), Rd(pCB + 4), Rd(pCB + 8), Rd(pCB + 12), Rd(pCB + 16), Rd(pCB + 20),
                  Rd(pCB + 24), Rd(pCB + 28), pred, (uint32_t)ctx.lr);
  }
  const bool hasPred = (pCB != 0u) && ((Rd(pCB + 108u) & 0x40u) != 0u);
  const bool predPass = !hasPred || (pred == 0u) || ((pred & Rd(dev + 12708u)) != 0u);
  __imp__sub_8241B6F0(ctx, base);
  g_ftReplayRuns.fetch_add(1, std::memory_order_relaxed);
  if (!predPass) g_ftReplayPredSkip.fetch_add(1, std::memory_order_relaxed);
  if (mcla::gnh::GetMode() == mcla::gnh::Mode::kNative && NativeCbEnabled() &&
      dev != 0u && pCB != 0u && predPass) {
    std::shared_ptr<const std::vector<RecordedCbOp>> opsPtr;
    {
      std::lock_guard<std::mutex> lk(s_cbMtx);
      auto it = s_cbMap.find(pCB);
      if (it != s_cbMap.end() && it->second.sealed) {
        opsPtr = it->second.ops;
      }
    }
    if (!opsPtr) g_ftReplayUnsealed.fetch_add(1, std::memory_order_relaxed);
    if (opsPtr && !opsPtr->empty()) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      const uint8_t *const vsConstPtr = mcla::native::FastMemPtr(dev + kDevVsConst, kBank);
      const uint8_t *const psConstPtr = mcla::native::FastMemPtr(dev + kDevPsConst, kBank);
      for (const auto &op : *opsPtr) {
        switch (op.kind) {
          case RecordedCbOp::Kind::Draw: {
            NativeDraw &nd = t_draw;
            nd.constReuse = false;
            nd.constPatch = false;
            nd.dc = op.dc;
            nd.vs = op.vsConst;
            nd.ps = op.psConst;
            if (op.inheritVsMask != 0ull) {
              for (uint32_t b = 0; b < 64u; ++b) {
                if (op.inheritVsMask & (1ull << (63u - b))) {
                  if (vsConstPtr) std::memcpy(nd.vs.data() + b * 64u, vsConstPtr + b * 64u, 64u);
                  else (void)mem.ReadBytes(dev + kDevVsConst + b * 64u, nd.vs.data() + b * 64u, 64u);
                }
              }
            }
            if (op.inheritPsMask != 0ull) {
              for (uint32_t b = 0; b < 64u; ++b) {
                if (op.inheritPsMask & (1ull << (63u - b))) {
                  if (psConstPtr) std::memcpy(nd.ps.data() + b * 64u, psConstPtr + b * 64u, 64u);
                  else (void)mem.ReadBytes(dev + kDevPsConst + b * 64u, nd.ps.data() + b * 64u, 64u);
                }
              }
            }
            Submit(nd, 0u, nullptr, &op);
            break;
          }
          case RecordedCbOp::Kind::Resolve: {
            static std::atomic<uint32_t> s_cbResSeq{0};
            rq::ResolveCommand rc = op.resolve;
            rc.seq = s_cbResSeq.fetch_add(1) + 1u;
            rq::RenderCommand cmd;
            cmd.type = rq::RenderCommand::RESOLVE_GUEST;
            cmd.data = rc;
            rq::g_commandQueue.push(std::move(cmd));
            break;
          }
          case RecordedCbOp::Kind::Clear: {
            static std::atomic<uint32_t> s_cbClrSeq{0};
            rq::ClearCommand cc = op.clear;
            cc.seq = s_cbClrSeq.fetch_add(1) + 1u;
            rq::RenderCommand cmd;
            cmd.type = rq::RenderCommand::CLEAR_GUEST;
            cmd.data = cc;
            rq::g_commandQueue.push(std::move(cmd));
            break;
          }
          case RecordedCbOp::Kind::Query: {
            if ((op.query.flags & 2u) != 0u) {
              for (uint32_t s = 0; s < op.query.reportCount && s < 8u; ++s) {
                if (op.query.reportVas[s] != 0u) {
                  for (uint32_t o = 0; o < 64u; o += 4u)
                    mcla::native::WriteGuestU32(op.query.reportVas[s] + o, 0u);
                }
              }
            } else if ((op.query.flags & 1u) != 0u && op.query.reportVa != 0u) {
              mcla::native::WriteGuestU32(op.query.reportVa + 16u, 0xFFFFFEEDu);
              mcla::native::WriteGuestU32(op.query.reportVa + 20u, 0xFFFFFEEDu);
            }
            rq::RenderCommand cmd;
            cmd.type = rq::RenderCommand::QUERY_OP;
            cmd.data = op.query;
            rq::g_commandQueue.push(std::move(cmd));
            break;
          }
        }
      }
      static std::atomic<uint32_t> s_cbReplayed{0};
      const uint32_t rn = s_cbReplayed.fetch_add(1) + 1u;
      if (rn <= 16 || (rn % 500) == 0) {
        MCLA_LOG_INFO("GNH-CB-REPLAY #{} cb={:08X} ops={}", rn, pCB, opsPtr->size());
      }
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_8241B318);
PPC_FUNC(sub_8241B318) {
  FN_FIRE("gpu_native_hooks:sub_8241B318");
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t pCB = dev ? Rd(dev + 13516u) : 0u;
  if (n <= 8 || (n % 500) == 0)
    MCLA_LOG_INFO("TEMP-3D-CB end #{} dev={:08X} cb={:08X} lr={:08X}", n, dev, pCB, (uint32_t)ctx.lr);
  __imp__sub_8241B318(ctx, base);
  if (mcla::gnh::GetMode() == mcla::gnh::Mode::kNative && NativeCbEnabled() && pCB != 0u) {
    std::lock_guard<std::mutex> lk(s_cbMtx);
    auto it = s_cbMap.find(pCB);
    if (it != s_cbMap.end() && it->second.recording) {
      it->second.recording = false;
      it->second.sealed = true;
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_82177DD0);
PPC_FUNC(sub_82177DD0) {
  FN_FIRE("gpu_native_hooks:sub_82177DD0");
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t dev = 0, fn = 0;
  (void)mem.ReadU32BE(0x82839254u, &dev);
  (void)mem.ReadU32BE(dev + ctx.r3.u32 + 64u, &fn);
  if (fn < 0x82130000u || fn >= 0x827BDE00u) {
    static std::atomic<uint32_t> s_bad{0};
    if (s_bad.fetch_add(1) < 20) {
      uint32_t w[8] = {};
      for (int i = 0; i < 8; ++i) (void)mem.ReadU32BE(dev + 424u + 4u * i, &w[i]);
      MCLA_LOG_WARN("TEMP-DEVFN dev={:08X} off={} fn={:08X} lr={:08X} dev+424=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                    dev, ctx.r3.u32, fn, static_cast<uint32_t>(ctx.lr), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
  }
  __imp__sub_82177DD0(ctx, base);
}

namespace mcla::gpu { uint32_t ZpdLastHdr(uint32_t *addr); void ZpdWatch(uint32_t, uint32_t); }

PPC_FUNC_IMPL(__imp__sub_8241DE08);
PPC_FUNC(sub_8241DE08) {
  FN_FIRE("gpu_native_hooks:sub_8241DE08");
  static const bool on = [] { const char *e = std::getenv("MCLA_TEMP_ZPD"); return e && e[0] == '1'; }();
  if (on) {
    static std::atomic<uint32_t> n{0};
    static std::atomic<uint32_t> byType[16]{};
    const uint32_t q = ctx.r3.u32, ty = Rd(q + 4) & 15u;
    const uint32_t k = n.fetch_add(1) + 1;
    byType[ty].fetch_add(1);
    if (k <= 12 || (k % 500) == 0)
      MCLA_LOG_ERROR("ZPD-ISSUE #{} q={:08X} type={} flags={:X} typeCounts[9]={} [10]={} lr={:08X} cpLastHdr={:08X}@{:08X}", k, q, ty,
                     ctx.r4.u32, byType[9].load(), byType[10].load(), (uint32_t)ctx.lr, [] { uint32_t a = 0; uint32_t h = mcla::gpu::ZpdLastHdr(&a); (void)a; return h; }(), [] { uint32_t a = 0; mcla::gpu::ZpdLastHdr(&a); return a; }());
  }
  const uint32_t q0 = ctx.r3.u32, fl0 = ctx.r4.u32;
  const uint32_t zdev = q0 ? Rd(q0) : 0u;
  const uint32_t zcur0 = on ? Rd(zdev + 48) : 0u;
  __imp__sub_8241DE08(ctx, base);
  {
    static const bool noHwZpd = [] {
      const char *e = std::getenv("MCLA_NO_HW_ZPD");
      const char *e2 = std::getenv("MCLA_NO_OCCLUSION_QUERY");
      return (e && e[0] == '1') || (e2 && e2[0] == '1');
    }();
    static const bool offLegacy = [] { const char *e = std::getenv("MCLA_NO_NATIVE_ZPD"); return e && e[0] == '1'; }();
    const uint8_t qType = q0 ? static_cast<uint8_t>(Rd(q0 + 4u) & 0xFFu) : 0u;
    if (q0 != 0u && !noHwZpd && mcla::gnh::GetMode() == mcla::gnh::Mode::kNative) {
      if ((qType & 15u) == 9u && (fl0 & 3u) != 0u) {
        const uint32_t repCountRaw = Rd(q0 + 148u);
        const uint32_t repCount = (repCountRaw >= 1u && repCountRaw <= 8u) ? repCountRaw : 1u;
        const uint32_t rep = Rd(q0 + 4u * (repCount + 6u));
        rq::QueryOpCommand qc{};
        qc.queryVa = q0;
        qc.reportVa = rep;
        qc.reportCount = repCount;
        for (uint32_t i = 0; i < repCount; ++i)
          qc.reportVas[i] = Rd(q0 + 28u + 4u * i);
        qc.queryType = qType;
        if ((fl0 & 2u) != 0u) {
          qc.flags = static_cast<uint8_t>(rq::QueryOpCommand::Op::Begin);
          for (uint32_t s = 0; s < repCount; ++s) {
            if (qc.reportVas[s] != 0u) {
              for (uint32_t o = 0; o < 64u; o += 4u)
                mcla::native::WriteGuestU32(qc.reportVas[s] + o, 0u);
            }
          }
        } else {
          qc.flags = static_cast<uint8_t>(rq::QueryOpCommand::Op::End);
          if (rep != 0u) {
            mcla::native::WriteGuestU32(rep + 16u, 0xFFFFFEEDu);
            mcla::native::WriteGuestU32(rep + 20u, 0xFFFFFEEDu);
          }
        }
        {
          static std::mutex zm; static std::unordered_map<uint32_t, uint32_t> zb;
          std::lock_guard<std::mutex> lk(zm);
          const uint32_t built = s_nBuilt.load(), refused = s_nRefused.load();
          if (qc.flags == static_cast<uint8_t>(rq::QueryOpCommand::Op::Begin)) zb[q0] = built;
          else {
            const auto bi = zb.find(q0);
            static std::atomic<uint32_t> s_zb{0};
            const uint32_t zn = s_zb.fetch_add(1) + 1;
            if (zn <= 16 || (zn % 500) == 0)
              MCLA_LOG_WARN("ZPD-GUEST-BRACKET #{} q={:08X} builtBetween={} refusedTotal={} cbRecording={}", zn, q0,
                            bi == zb.end() ? -1ll : static_cast<long long>(built - bi->second), refused, Rd(zdev + 13516u) != 0u ? 1 : 0);
          }
        }
        if (!TryRecordCbQuery(zdev, qc)) {
          rq::RenderCommand cmd;
          cmd.type = rq::RenderCommand::QUERY_OP;
          cmd.data = qc;
          rq::g_commandQueue.push(std::move(cmd));
        }
      }
    } else if (!offLegacy && (qType & 15u) == 9u && (fl0 & 3u) != 0u) {

      const uint32_t rep = Rd(q0 + 4u * (Rd(q0 + 148) + 6u));
      if (rep != 0u) {
        for (uint32_t o = 0; o < 32u; o += 4u) mcla::native::WriteGuestU32(rep + o, 0u);
        if ((fl0 & 1u) != 0u) {
          mcla::native::WriteGuestU32(rep + 16u, 1000u);
          mcla::native::WriteGuestU32(rep, 1000u);
        }
      }
    }
  }
  if (on) {
    static std::atomic<uint32_t> s_z{0};
    const uint32_t k = s_z.fetch_add(1) + 1, cur1 = Rd(zdev + 48);
    if (cur1 > zcur0 && cur1 - zcur0 <= 256u) mcla::gpu::ZpdWatch(zcur0, cur1);
    if (k <= 8 && cur1 > zcur0 && cur1 - zcur0 <= 256u) {
      std::string d; for (uint32_t a2 = zcur0; a2 <= cur1 && a2 < zcur0 + 160u; a2 += 4u) d += fmt::format(" {:08X}", Rd(a2));
      MCLA_LOG_ERROR("ZPD-APPEND #{} dev={:08X} flags={:X} cur {:08X}->{:08X} 10940={:08X} 13232={:08X} words:{}", k, zdev, fl0, zcur0, cur1, Rd(zdev + 10940), Rd(zdev + 13232), d);
    }
  }
  if (on) {
    static std::atomic<uint32_t> m{0};
    const uint32_t k = m.fetch_add(1) + 1;
    const uint32_t rep = Rd(q0 + 4u * (Rd(q0 + 148) + 6u));
    if (k <= 12 || (k % 500) == 0)
      MCLA_LOG_ERROR("ZPD-REPORT #{} flags={:X} report={:08X} w[0..7]={:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", k, fl0, rep,
                     Rd(rep), Rd(rep + 4), Rd(rep + 8), Rd(rep + 12), Rd(rep + 16), Rd(rep + 20), Rd(rep + 24), Rd(rep + 28));
  }
}

PPC_FUNC_IMPL(__imp__sub_82423A38);
PPC_FUNC(sub_82423A38) {
  FN_FIRE("gpu_native_hooks:sub_82423A38");
  VsPatch pt{ctx.r3.u32, ctx.r4.u32, ctx.r7.u32};
  __imp__sub_82423A38(ctx, base);

  const uint32_t ent = pt.vs + Rd(pt.vs + 896u + 8u * pt.variant);
  const uint32_t n = Rd(ent + 900u), list = ent + 872u + 4u * (Rd(ent + 896u) + 9u);
  for (uint32_t i = 0; i < n && pt.n < kVsPatchMax; ++i) {
    const uint32_t slot = Rd(list + 4u * i) & 0xFFFu, at = pt.dst + 12u * slot;
    pt.slot[pt.n] = slot;
    for (uint32_t k = 0; k < 3u; ++k) pt.w[pt.n][k] = Rd(at + 4u * k);
    pt.nz |= (pt.w[pt.n][2] & 0xFFu) != 0u;
    ++pt.n;
  }
  static const bool s_noLink = [] { const char* e = std::getenv("MCLA_NO_VS_LINK_COPY"); return e && e[0] == '1'; }();
  const uint32_t img = Rd(ent + 872u) + Rd(pt.vs + 32u);
  if (!s_noLink && pt.dst != img && (pt.dst & 0x1FFFFFFFu) != (img & 0x1FFFFFFFu)) {
    pt.fullN = std::min<uint32_t>(Rd(ent + 876u) >> 2, 1024u);
    for (uint32_t i = 0; i < pt.fullN; ++i) pt.full[i] = Rd(pt.dst + 4u * i);
  }
  static std::atomic<uint32_t> s_snap{0}, s_snapZero{0};
  const uint32_t c = s_snap.fetch_add(1) + 1, z = pt.nz ? s_snapZero.load() : s_snapZero.fetch_add(1) + 1;
  if (c <= 4 || c % 20000 == 0)
    MCLA_LOG_INFO("VS-PATCH-SNAP #{} vs={:08X} dst={:08X} variant={} n={} cap={} strideNZ={} zeroSnaps={}", c, pt.vs, pt.dst, pt.variant, n, pt.n, pt.nz ? 1 : 0, z);
  t_vsPatch = pt;
}

bool Pm4Skip() {
  static const bool on = [] { const char *e = std::getenv("MCLA_NO_PM4_SKIP"); return !(e && e[0] == '1'); }();
  return on;
}

PPC_FUNC_IMPL(__imp__sub_824238E0);
PPC_FUNC(sub_824238E0) {
  if (Pm4Skip()) return;
  __imp__sub_824238E0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82423788);
PPC_FUNC(sub_82423788) {
  if (Pm4Skip()) return;
  __imp__sub_82423788(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82423548);
PPC_FUNC(sub_82423548) {
  if (Pm4Skip()) return;
  __imp__sub_82423548(ctx, base);
}

namespace {
mcla::native::GuestTextureDesc VinylTexDesc(uint32_t obj) {
  mcla::native::GuestTextureDesc gd{};
  if (obj == 0u) return gd;
  uint8_t b[24];
  for (uint32_t i = 0; i < 6; ++i) {
    const uint32_t v = mcla::native::ReadGuestU32(obj + 28u + 4u * i);
    b[4 * i] = static_cast<uint8_t>(v >> 24); b[4 * i + 1] = static_cast<uint8_t>(v >> 16);
    b[4 * i + 2] = static_cast<uint8_t>(v >> 8); b[4 * i + 3] = static_cast<uint8_t>(v);
  }
  if (!mcla::native::DecodeGuestTextureDescriptor(b, gd)) gd = {};
  return gd;
}
uint32_t VinylNonZeroWords(uint32_t phys, uint32_t bytes) {
  uint32_t nz = 0;
  for (uint32_t o = 0; o + 4u <= bytes; o += 4u) nz += mcla::native::ReadGuestU32(0xA0000000u + phys + o) != 0u;
  return nz;
}
}

PPC_FUNC_IMPL(__imp__sub_8236F4F8);
PPC_FUNC(sub_8236F4F8) {
  FN_FIRE("gpu_native_hooks:sub_8236F4F8");
  const uint32_t wa = ctx.r3.u32;
  long long waitedUs = 0;
  bool ok = true;
  uint32_t want = 0;
  const bool readbackEnabled = mcla::native::VinylReadbackOn();
  if (readbackEnabled) {
    want = mcla::native::g_vinylRbIssued.load(std::memory_order_acquire);
    const auto w0 = std::chrono::steady_clock::now();
    while (mcla::native::g_vinylRbDone.load(std::memory_order_acquire) < want) {
      if (std::chrono::steady_clock::now() - w0 > std::chrono::milliseconds(1000)) { ok = false; break; }
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    waitedUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - w0).count();
  }
  static const bool s_vt = std::getenv("MCLA_TEMP_VINYL_TRACE") != nullptr;
  static const bool preserveSource = [] {
    const char *value = std::getenv("MCLA_VINYL_PRESERVE_BASE");
    return value && std::strcmp(value, "1") == 0;
  }();
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1u;
  if (!s_vt && !preserveSource) {
    if (n <= 8u || (n % 100u) == 0u || !ok)
      MCLA_LOG_INFO("VINYL-COMPRESS #{} ticket={} waited_us={} ok={}", n, want, waitedUs, ok ? 1 : 0);
    __imp__sub_8236F4F8(ctx, base);
    return;
  }
  const uint32_t dstObj = mcla::native::ReadGuestU32(wa + 16u);
  const bool player = dstObj == mcla::native::ReadGuestU32(wa + 8u);
  const uint32_t srcObj = mcla::native::ReadGuestU32(wa + (player ? 0u : 4u));
  const auto d3dTex = [&](uint32_t obj) -> uint32_t {
    if (obj == 0u) return 0u;
    const uint32_t fn = mcla::native::ReadGuestU32(mcla::native::ReadGuestU32(obj) + 72u);
    const PPCContext saved = ctx;
    ctx.r3.u64 = obj;
    PPC_CALL_INDIRECT_FUNC(fn);
    const uint32_t r = ctx.r3.u32;
    ctx = saved;
    return r;
  };
  const auto sd = VinylTexDesc(d3dTex(srcObj));
  const auto dd = VinylTexDesc(d3dTex(dstObj));
  if (dd.baseAddress) mcla::native::g_vinylDestBase[player ? 0u : 1u + n % 3u].store(dd.baseAddress & 0x1FFFFFFFu, std::memory_order_release);
  const uint32_t srcBytes = sd.width * sd.height * 4u;
  const uint32_t srcAddress = 0xA0000000u + (sd.baseAddress & 0x1FFFFFFFu);
  auto &memory = mcla::native::GetActiveGuestMemoryView();
  const bool preserveBase = preserveSource && readbackEnabled && want != 0 && ok && player && sd.baseAddress &&
                            sd.xenosFormat == 6u && sd.width == 1024u && sd.height == 1024u;
  std::vector<uint32_t> original(preserveBase ? srcBytes / sizeof(uint32_t) : 0u);
  if (preserveBase && !memory.ReadBytes(srcAddress, original.data(), srcBytes)) original.clear();
  if (!s_vt) {
    if (n <= 8u || (n % 100u) == 0u || !ok)
      MCLA_LOG_INFO("VINYL-COMPRESS #{} ticket={} waited_us={} ok={}", n, want, waitedUs, ok ? 1 : 0);
  }
  const uint32_t srcNz = sd.baseAddress ? VinylNonZeroWords(sd.baseAddress & 0x1FFFFFFFu, srcBytes) : 0u;
  const uint32_t paint = mcla::native::ReadGuestU32(wa + 244u);
  const uint32_t cfg = paint ? mcla::native::ReadGuestU32(paint + 132u) : 0u;
  uint32_t layers = 0;
  for (uint32_t i = 0; cfg && i < 224u; ++i) layers += mcla::native::ReadGuestU16(cfg + 64u + 2244u + 20u * i + 16u) != 0xFFFFu;
  const bool traceSource = s_vt && sd.baseAddress && n <= 12u;
  std::vector<uint8_t> raw(traceSource ? srcBytes : 0u);
  const auto dumpSource = [&](const char *phase) {
    if (raw.empty() || !mcla::native::GetActiveGuestMemoryView().ReadBytes(
                           0xA0000000u + (sd.baseAddress & 0x1FFFFFFFu), raw.data(), raw.size())) return;
    if (FILE *f = std::fopen(fmt::format("vinyl_src_{}{:02}_{}x{}.raw", phase, n, sd.width, sd.height).c_str(), "wb")) {
      std::fwrite(raw.data(), 1, raw.size(), f);
      std::fclose(f);
    }
  };
  dumpSource("before_");
  const auto t0 = std::chrono::steady_clock::now();
  __imp__sub_8236F4F8(ctx, base);
  const long long runUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
  const uint32_t dstNz = dd.baseAddress ? VinylNonZeroWords(dd.baseAddress & 0x1FFFFFFFu, dd.width * dd.height) : 0u;
  dumpSource("");
  if (!original.empty()) {
    const uint8_t *current = memory.GetHostPtr(srcAddress, srcBytes);
    const auto resolveTicketUnchanged = [&] {
      return mcla::native::g_vinylRbIssued.load(std::memory_order_acquire) == want;
    };
    const bool alreadyPreserved = current && std::memcmp(current, original.data(), srcBytes) == 0;
    bool matchesUntile = current && !alreadyPreserved && resolveTicketUnchanged();
    for (uint32_t y = 0; matchesUntile && y < sd.height; ++y) {
      for (uint32_t x = 0; x < sd.width; ++x) {
        const auto offset = mcla::native::GetTiledOffset2D(x, y, sd.width, 2u);
        if (std::memcmp(current + (y * sd.width + x) * sizeof(uint32_t),
                        &original[offset / sizeof(uint32_t)], sizeof(uint32_t)) != 0) {
          matchesUntile = false;
          break;
        }
      }
    }
    const bool restored = matchesUntile && resolveTicketUnchanged() &&
                          memory.WriteBytes(srcAddress, original.data(), srcBytes);
    MCLA_LOG_INFO("VINYL-PRESERVE-BASE #{} restored={}", n, restored);
  }
  if (!s_vt) return;
  MCLA_LOG_ERROR("VINYL-COMPRESS #{} player={} layers={} wa={:08X} src={:08X} base={:08X} mip={:08X} fmt={} {}x{} lv={} nz={} -> dst={:08X} base={:08X} mip={:08X} fmt={} {}x{} lv={} nz={} "
                 "ticket={} waited_us={} ok={} run_us={}",
                 n, player ? 1 : 0, layers, wa, srcObj, sd.baseAddress, sd.mipAddress, sd.xenosFormat, sd.width, sd.height, sd.mipMaxLevel, srcNz,
                 dstObj, dd.baseAddress, dd.mipAddress, dd.xenosFormat, dd.width, dd.height, dd.mipMaxLevel, dstNz,
                 want, waitedUs, ok ? 1 : 0, runUs);
}
