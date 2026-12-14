#include "diag_threads.h"
#include "gpu_device.h"
#include "raw_inflate.h"
#include "xmem_lzx.h"
#include "asset_cache.h"
#include "gpu_cp.h"
#include "render_queue.h"
#include "gpu_native/gnh_p2.h"
#include "renderer_mode.h"
#include "renderer_hook_dispatch.h"
#include "capture_hooks.h"
#include "native_renderer.h"
#include "boot_host.h"

#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "generated/ppc_xenon/ppc_context.h"
#include "kernel/memory.h"
#include "kernel/heap.h"
#include "common/cvar.h"
#include "hooks/wave3_midhooks.h"
#include "hooks/fn_fire.h"
#include "kernel/xdm.h"
#include "kernel/kernel_objects.h"
#include "kernel/p0_ring.h"
#include "logging.h"
#include <cpu/ppc_context.h>
#include "fs/vfs_rpf.h"

#include <lzx.h>
#include <mspack.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string_view>
#include <cstring>
#include <fstream>
#include <mutex>
#include <map>
#include <dbghelp.h>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

MCLA_CVAR_BOOL(mcla_motion_blur, true, "Display", "Motion blur (live toggle)");

extern std::atomic<uint32_t> g_mainGuestThreadId;

void SignalSchedulerTickPublic();
extern std::atomic<bool> s_inUILoad;

static void EnsureMemoryDeviceVtable();
static constexpr uint32_t kMemDeviceObj = 0x827D838Cu;

static constexpr uint32_t kBdf20WrapArray = 0x82860C18u;
static constexpr uint32_t kBdf20WrapStride = 40u;
static constexpr uint32_t kBdf20WindowBase = 0x82860DF8u;
static constexpr uint32_t kBdf20WindowStride = 4096u;

static constexpr uint32_t kBdf20SlotCountAddr = 0x827D8864u;

static bool MclaWinwrIsWindowBase(uint32_t dest) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t slots = 0;
  (void)mem.ReadU32BE(kBdf20SlotCountAddr, &slots);
  if (slots == 0u || slots > 0x1000u)
    return false;
  if (dest < kBdf20WindowBase)
    return false;
  const uint32_t off = dest - kBdf20WindowBase;
  if (off >= slots * kBdf20WindowStride)
    return false;
  return (off % kBdf20WindowStride) == 0u;
}

static int64_t MclaBdf20WrapIndex(uint32_t obj) {
  if (obj < kBdf20WrapArray)
    return -1;
  const uint32_t d = obj - kBdf20WrapArray;
  if (d % kBdf20WrapStride != 0u)
    return -1;
  return static_cast<int64_t>(d / kBdf20WrapStride);
}

static bool MclaMemNative() {
  static const bool v = [] {
    const char *e = std::getenv("MCLA_MEMSTREAM_NATIVE");
    return !(e && e[0] == '0');
  }();
  return v;
}
static bool MclaSlotTableBindingApplies(uint32_t dev) {
  return dev == kMemDeviceObj;
}

static void MclaSanitizePath(char *buf, size_t cap) {
  buf[cap - 1] = 0;
  for (size_t i = 0; i + 1 < cap; ++i) {
    unsigned char c = static_cast<unsigned char>(buf[i]);
    if (c == 0) break;
    if (c < 0x20 || c > 0x7E) {
      buf[i] = 0;
      break;
    }
  }
}

static constexpr size_t kGuestPathMax = 255;

static constexpr size_t kGuestPathBuf = kGuestPathMax + 1;

static size_t MclaReadGuestPath(char *dst, size_t cap, uint32_t guestPtr) {
  if (!dst || cap == 0)
    return 0;
  dst[0] = '\0';
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const size_t maxBytes = cap;
  size_t n = 0;
  bool sawNul = false;
  while (n < maxBytes) {
    const size_t want = std::min<size_t>(64, maxBytes - n);
    char tmp[64] = {0};
    if (mem.ReadBytes(guestPtr + static_cast<uint32_t>(n), tmp,
                      static_cast<uint32_t>(want))) {
      size_t take = 0;
      while (take < want && tmp[take] != '\0')
        ++take;
      std::memcpy(dst + n, tmp, take);
      n += take;
      if (take < want) {
        dst[n] = '\0';
        sawNul = true;
        break;
      }
      continue;
    }
    if (n == 0)
      break;

    size_t k = 0;
    for (; n + k < maxBytes; ++k) {
      char c = 0;
      if (!mem.ReadBytes(guestPtr + static_cast<uint32_t>(n + k), &c, 1))
        break;
      if (c == '\0') {
        dst[n + k] = '\0';
        sawNul = true;
        n += k;
        break;
      }
      dst[n + k] = c;
    }
    if (sawNul)
      break;
    n += k;
    break;
  }
  if (!sawNul) {

    dst[0] = '\0';
    return 0;
  }
  dst[n] = '\0';
  return n;
}

struct XsfTocInfo {
  uint32_t entry = 0;
  uint32_t w[4] = {0, 0, 0, 0};
  int32_t openRet = -999;
  uint32_t bodyHits = 0;
};
static std::mutex g_xsfMtx;
static std::unordered_map<std::string, XsfTocInfo> g_xsfToc;

static constexpr bool kPathBEnqueueUI = true;

static bool MclaNoHostServe(int bit) { static const int v = [] { const char *e = std::getenv("MCLA_NO_HOST_SERVE"); return e ? std::atoi(e) : 55; }(); return (v & bit) != 0; }

static bool MclaPureVa(uint32_t va) {
  static const uint32_t lo = [] { const char *e = std::getenv("MCLA_PURE_LO"); return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u; }();
  static const uint32_t hi = [] { const char *e = std::getenv("MCLA_PURE_HI"); return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0xFFFFFFFFu; }();
  static const std::vector<uint32_t> lst = [] { std::vector<uint32_t> v; if (const char *e = std::getenv("MCLA_PURE_LIST")) { for (const char *c = e; *c;) { char *end; v.push_back(static_cast<uint32_t>(std::strtoul(c, &end, 16))); c = (*end == ',') ? end + 1 : end; if (end == c - 0 && *end == 0) break; } } return v; }();
  if (!lst.empty()) return MclaNoHostServe(8) && std::find(lst.begin(), lst.end(), va) != lst.end();
  return MclaNoHostServe(8) && va >= lo && va < hi;
}

static void MclaPureCall(uint32_t va, void (*imp)(PPCContext &, uint8_t *), PPCContext &ctx, uint8_t *base) {
  static const std::vector<uint32_t> tl = [] { std::vector<uint32_t> v; if (std::getenv("MCLA_IOTRACE")) if (const char *e = std::getenv("MCLA_TRACE_LIST")) { for (const char *c = e; *c;) { char *end; v.push_back(static_cast<uint32_t>(std::strtoul(c, &end, 16))); if (end == c) break; c = (*end == ',') ? end + 1 : end; } } return v; }();
  if (tl.empty() || std::find(tl.begin(), tl.end(), va) == tl.end()) { imp(ctx, base); return; }
  const uint32_t a3 = ctx.r3.u32, a4 = ctx.r4.u32, a5 = ctx.r5.u32, a6 = ctx.r6.u32, lr = static_cast<uint32_t>(ctx.lr);
  auto &m = mcla::kernel::GuestMemoryHeap::Instance();
  auto str = [&](uint32_t a) { std::string o; char ch; for (int i = 0; i < 80 && a >= 0x1000 && m.IsValid(a + i, 1) && m.ReadBytes(a + i, &ch, 1) && ch >= 32 && ch < 127; ++i) o += ch; return o; };
  MCLA_LOG_ERROR("IOTRACE call {:08X} r3={:08X}'{}' r4={:08X}'{}' r5={:08X} r6={:08X} lr={:08X} tid={}", va, a3, str(a3), a4, str(a4), a5, a6, lr, GetCurrentThreadId());
  imp(ctx, base);
  MCLA_LOG_ERROR("IOTRACE ret  {:08X} r3={:08X} tid={}", va, ctx.r3.u32, GetCurrentThreadId());
}

extern "C" void __imp__sub_82203058(PPCContext &, uint8_t *);
extern "C" void __imp__sub_821C9790(PPCContext &, uint8_t *);
PPC_FUNC(sub_82203058) {
  FN_FIRE("gpu_device:sub_82203058");
  static const bool s_io = std::getenv("MCLA_IOTRACE") != nullptr;
  if (!s_io) { __imp__sub_82203058(ctx, base); return; }
  auto &m = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t a1 = ctx.r3.u32, a2 = ctx.r4.u32, lr = static_cast<uint32_t>(ctx.lr);
  uint32_t g = 0, g2 = 0;
  (void)m.ReadU32BE(a1 + 128, &g);
  if (g) (void)m.ReadU32BE(g + 4, &g2);
  std::string nm; char ch;
  for (int i = 0; i < 48 && a2 >= 0x1000 && m.IsValid(a2 + i, 1) && m.ReadBytes(a2 + i, &ch, 1) && ch >= 32 && ch < 127; ++i) nm += ch;
  {
    auto hx = [&](uint32_t a) { std::string o; for (int i = 0; i < 12; ++i) { uint32_t w = 0; if (a) (void)m.ReadU32BE(a + 4 * i, &w); o += fmt::format("{:08X} ", w); } return o; };
    MCLA_LOG_ERROR("IOTRACE garray-dump ctx={:08X} ctx0=[{}] g=[{}] g4=[{}] g2=[{}]", a1, hx(a1), hx(g), hx(g + 4), hx(g2));
  }
  {
    uint32_t src = 0; (void)m.ReadU32BE(a1 + 28, &src);
    if (src >= 0x1000 && m.IsValid(src, 0xF0000)) {
      std::string o;
      for (uint32_t c = 0; c < 15; ++c) { uint64_t h = 1469598103934665603ull; const uint8_t *p = static_cast<const uint8_t *>(m.Translate(src + c * 0x10000)); for (uint32_t i = 0; i < 0x10000; ++i) h = (h ^ p[i]) * 1099511628211ull; o += fmt::format("{:04X} ", static_cast<uint32_t>(h ^ (h >> 32)) & 0xFFFF); }
      if (const char *dd = std::getenv("MCLA_IOTRACE_DUMP")) {
        FILE *f = std::fopen(fmt::format("{}_{:08X}.bin", dd, a1).c_str(), "wb");
        if (f) { std::fwrite(m.Translate(src), 1, 0xF0000, f); std::fclose(f); }
      }
      MCLA_LOG_ERROR("IOTRACE garray-src ctx={:08X} src={:08X} chunks={}", a1, src, o);
    }
  }
  if (g) {
    PPCContext c2 = ctx; c2.r3.u64 = a2; c2.r4.u64 = 0;
    __imp__sub_821C9790(c2, base);
    const uint32_t hh = c2.r3.u32;
    uint32_t bk = 0, bw = 0; (void)m.ReadU32BE(g + 4, &bk); (void)m.ReadU32BE(g + 8, &bw);
    const uint32_t nb = bw >> 16, ne = bw & 0xFFFF;
    std::string ks; uint32_t found = 0, tot = 0;
    for (uint32_t b2 = 0; b2 < nb && b2 < 4096; ++b2) {
      uint32_t e = 0; (void)m.ReadU32BE(bk + 4 * b2, &e);
      for (int d = 0; e && d < 64; ++d) { uint32_t k = 0, nx = 0; (void)m.ReadU32BE(e, &k); (void)m.ReadU32BE(e + 16, &nx); ++tot; if (k == hh) ++found; ks += fmt::format("{:08X} ", k); e = nx; }
    }
    MCLA_LOG_ERROR("IOTRACE garray-keys ctx={:08X} hash={:08X} nb={} ne={} walked={} found={} keys={}", a1, hh, nb, ne, tot, found, ks);
  }
  MCLA_LOG_ERROR("IOTRACE garray ctx={:08X} [ctx+128]={:08X} [g+4]={:08X} name='{}' lr={:08X} tid={}", a1, g, g2, nm, lr, GetCurrentThreadId());
  __imp__sub_82203058(ctx, base);
}

extern "C" void __imp__sub_821D3810(PPCContext &, uint8_t *);
void RelCycleReq(uint32_t res);
PPC_FUNC(sub_821D3810) {
  FN_FIRE("gpu_device:sub_821D3810");
  RelCycleReq(ctx.r4.u32);
  static const bool s_io = std::getenv("MCLA_IOTRACE") != nullptr;
  if (s_io) {
    auto &m = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t h = 0, sz = 0;
    (void)m.ReadU32BE(ctx.r4.u32 + 4, &h); (void)m.ReadU32BE(ctx.r4.u32 + 8, &sz);
    MCLA_LOG_ERROR("IOTRACE streamreq res={:08X} handle={:08X} w8={:08X} prio={} cb={:08X} arg={:08X} lr={:08X} tid={}", ctx.r4.u32, h, sz, ctx.f1.f64, ctx.r6.u32, ctx.r7.u32, static_cast<uint32_t>(ctx.lr), GetCurrentThreadId());
  }
  __imp__sub_821D3810(ctx, base);
}

static constexpr bool kF474NoPrematureJoinClear = true;

static constexpr bool kF468AlignRecordIndex = false;


static std::atomic<uint32_t> g_f481Window{0};
static std::atomic<uint32_t> g_f481Calls{0};
static std::atomic<uint32_t> g_f481Moves{0};
static std::atomic<uint32_t> g_f481FirstOff{0};
static std::atomic<uint32_t> g_f481LastOff{0};
static std::atomic<uint32_t> g_f481NonZeroLen{0};
static std::atomic<uint32_t> g_f481RetZero{0};
static std::atomic<uint32_t> g_f481RetPos{0};
static std::atomic<uint32_t> g_f481RetNeg{0};
static std::atomic<uint32_t> g_f481Infl{0};
static std::atomic<uint32_t> g_f481Seeded{0};
static std::atomic<uint32_t> g_f481ExpNZ{0};
static std::atomic<uint32_t> g_f481OutNZ{0};
static std::atomic<uint32_t> g_f481MaxProd{0};
static std::atomic<uint32_t> g_f481Lzx{0};

static std::atomic<uint32_t> g_f481Sleeps{0};
static std::atomic<uint32_t> g_f481SleepMs{0};

static constexpr bool kF510BindToOpenWindow = false;
static std::atomic<uint32_t> g_f510WinPkg[12]{};

static constexpr bool kF507ForceGen0Length = true;


static bool MclaIsCurrentJob2Pbase(uint32_t outPtr);

static bool MclaDynOnly() { static const bool v = [] { const char *e = std::getenv("MCLA_DYN_ONLY"); return e && e[0] == '1'; }(); return v; }
static bool MclaFixedAddrLive(uint32_t a) { return !MclaDynOnly() || MclaIsCurrentJob2Pbase(a); }

static thread_local bool t_inStreamerRequest = false;
static uint32_t GetActiveStreamerRecordOffset();
static bool StreamerRequestOwnsDest() { return t_inStreamerRequest && GetActiveStreamerRecordOffset() != 0u; }

static bool IsJob2UiDest(uint32_t outPtr) {
  if (StreamerRequestOwnsDest())
    return false;

  if (kPathBEnqueueUI &&
      (MclaDynOnly() || (outPtr != 0xB7B01000u && outPtr != 0xB7AC1000u)) &&
      MclaIsCurrentJob2Pbase(outPtr))
    return true;
  if (MclaDynOnly())
    return false;
  switch (outPtr) {
  case 0xB7B41000u:
  case 0xB7981000u:
  case 0xB79A1000u:
  case 0xB79B1000u:
  case 0xB7B61000u:
  case 0xB7B71000u:
  case 0xB79C1000u:
  case 0xB7B69000u:
  case 0xB79C7000u:

  case 0xB79E1000u:
  case 0xB7001000u:
  case 0xB700F000u:
  case 0xB7021000u:
  case 0xB7041000u:
  case 0xB7061000u:
  case 0xB7081000u:
  case 0xB70A1000u:
  case 0xB70C1000u:
  case 0xB70E1000u:
  case 0xB7101000u:
    return true;
  default:
    return false;
  }
}

static bool PathLooksLikeArchiveContent(const char *path) {
  if (!path || !path[0])
    return false;
  char folded[300];
  size_t i = 0;
  for (; path[i] && i < sizeof(folded) - 1; ++i)
    folded[i] = static_cast<char>(
        std::tolower(static_cast<unsigned char>(path[i])));
  folded[i] = '\0';
  return std::strstr(folded, ".xsf") != nullptr ||
         std::strstr(folded, ".xtd") != nullptr ||
         std::strstr(folded, ".list") != nullptr ||
         std::strstr(folded, ".xml") != nullptr ||
         std::strstr(folded, ".lst") != nullptr ||
         std::strstr(folded, ".dcl") != nullptr ||
         std::strstr(folded, ".fxc") != nullptr ||
         std::strstr(folded, "globaltex") != nullptr ||
         std::strstr(folded, "preload") != nullptr ||
         std::strstr(folded, "shaders/") != nullptr ||
         std::strstr(folded, "textures/") != nullptr ||
         std::strstr(folded, "resources/") != nullptr ||

         std::strstr(folded, "tune/") != nullptr ||

         std::strstr(folded, ".dds") != nullptr ||
         std::strstr(folded, "ui/fonts/") != nullptr;
}

static bool PathLooksLikeUiBody(const char *path) {
  return PathLooksLikeArchiveContent(path);
}

static void XsfTocCache(const char *path, uint32_t entry,
                        const uint32_t w[4]) {
  if (!PathLooksLikeUiBody(path))
    return;
  std::lock_guard<std::mutex> lk(g_xsfMtx);
  auto &e = g_xsfToc[path];
  const bool firstRow = (e.entry == 0);
  e.entry = entry;
  if (!firstRow)
    return;
  for (int i = 0; i < 4; ++i)
    e.w[i] = w[i];
}

struct MclaRscPkg {
  uint32_t off;
  uint32_t size;
};
static std::mutex g_rscTabMtx;
static std::vector<MclaRscPkg> g_rscTab;
static std::atomic<bool> g_rscTabBuilt{false};

static void BuildRscPackageTable() {
  if (g_rscTabBuilt.load(std::memory_order_acquire))
    return;
  std::lock_guard<std::mutex> lk(g_rscTabMtx);
  if (g_rscTabBuilt.load(std::memory_order_relaxed))
    return;
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  if (!vfs.OpenFile("xarchive_cache.rpf", fh)) {
    MCLA_LOG_WARN("RSC-TAB: open xarchive_cache.rpf failed");
    g_rscTabBuilt.store(true, std::memory_order_release);
    return;
  }
  constexpr uint32_t kScan = 0x2000000u;
  constexpr uint32_t kWin = 0x80000u;
  std::vector<uint8_t> buf(kWin);
  std::vector<uint32_t> offs;
  for (uint32_t base = 0; base < kScan; base += kWin) {
    uint64_t got = 0;
    if (!vfs.ReadFileAt(fh, base, buf.data(), kWin, got) || got < 16)
      break;
    for (uint32_t i = 0; i + 16 <= got; ++i) {
      if (buf[i] == 0x05 && buf[i + 1] == 'C' && buf[i + 2] == 'S' &&
          buf[i + 3] == 'R') {
        const uint32_t xc = (uint32_t(buf[i + 12]) << 24) |
                            (uint32_t(buf[i + 13]) << 16) |
                            (uint32_t(buf[i + 14]) << 8) | buf[i + 15];
        if (xc == 0x0FF512EFu)
          offs.push_back(base + i);
      }
    }
  }
  vfs.CloseFile(fh);
  for (size_t i = 0; i < offs.size(); ++i) {
    MclaRscPkg p{};
    p.off = offs[i];
    p.size = (i + 1 < offs.size()) ? (offs[i + 1] - offs[i]) : 0x40000u;
    if (p.size < 0x800)
      p.size = 0x800;
    g_rscTab.push_back(p);
  }
  MCLA_LOG_WARN("RSC-TAB: {} RSC5 packages in first {}MB; head offs "
                "{:08X} {:08X} {:08X}",
                g_rscTab.size(), kScan >> 20,
                g_rscTab.size() > 0 ? g_rscTab[0].off : 0u,
                g_rscTab.size() > 1 ? g_rscTab[1].off : 0u,
                g_rscTab.size() > 2 ? g_rscTab[2].off : 0u);
  g_rscTabBuilt.store(true, std::memory_order_release);
}

static std::mutex g_destPkgMtx;
static std::unordered_map<uint32_t, uint32_t> g_destPkgOff;
static std::unordered_map<uint32_t, uint32_t> g_destPkgWalk;
static std::unordered_map<uint32_t, uint32_t> g_pkgUsed;

static std::atomic<uint32_t> s_pendingUiPkg{0};

static constexpr bool kF518BindSlotRanges = false;

static constexpr bool kF519BindJobOwned = true;

struct MclaUiSlotRange {
  uint32_t lo, hi, pkg, job;
};
static std::mutex g_uiSlotRangeMtx;
static std::vector<MclaUiSlotRange> g_uiSlotRanges;

static std::atomic<uint32_t> g_f525CurJob{0};

static std::atomic<bool> g_f525CurGen0{false};

static uint32_t MclaUiPkgOwningDestForCurrentJob(uint32_t dest) {
  const uint32_t job = g_f525CurJob.load(std::memory_order_relaxed);
  if (job == 0u)
    return 0u;
  std::lock_guard<std::mutex> rlk(g_uiSlotRangeMtx);
  for (const auto &R : g_uiSlotRanges)
    if (R.job == job && dest >= R.lo && dest < R.hi)
      return R.pkg;
  return 0u;
}

static std::mutex g_f537Mtx;
static std::unordered_set<uint32_t> g_f537ServedJobs;
static bool MclaUiServeClaim(uint32_t job) {
  if (job == 0u)
    return false;
  std::lock_guard<std::mutex> lk(g_f537Mtx);
  return g_f537ServedJobs.insert(job).second;
}

static std::atomic<uint32_t> s_activeStreamerTag{0};
static std::atomic<uint32_t> s_activeStreamerSlotAddr{0};
static thread_local const char *t_tempSrc = "none";

static bool GetActiveStreamerRecordInfo(uint32_t *outTag, uint32_t *outLen, uint32_t *outPkgOff) {
  const uint32_t tag = s_activeStreamerTag.load(std::memory_order_relaxed);
  if (tag == 0 || tag == 0xFFFFFFFFu)
    return false;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t arb = 0, cap = 0;
  if (!mem.ReadU32BE(0x8283D190u + 52u, &arb) || !mem.ReadU32BE(0x8283D190u + 24u, &cap) ||
      arb == 0 || cap == 0)
    return false;
  const uint32_t rec = arb + (tag & (cap - 1u)) * 28u;
  uint32_t recTag = 0;
  if (!mem.ReadU32BE(rec + 0u, &recTag) || recTag != tag)
    return false;
  if (outTag) *outTag = tag;
  if (outLen) (void)mem.ReadU32BE(rec + 4u, outLen);
  if (outPkgOff) (void)mem.ReadU32BE(rec + 24u, outPkgOff);
  return true;
}

static uint32_t GetActiveStreamerRecordOffset() {
  uint32_t off = 0;
  if (GetActiveStreamerRecordInfo(nullptr, nullptr, &off))
    return off;
  return 0;
}

static uint32_t AssignPackageForDest(uint32_t outPtr) {
  BuildRscPackageTable();
  std::lock_guard<std::mutex> lk(g_destPkgMtx);
  auto it = g_destPkgOff.find(outPtr);
  if (StreamerRequestOwnsDest()) {

    const uint32_t ownOff = GetActiveStreamerRecordOffset();
    if (it == g_destPkgOff.end() || it->second != ownOff) {
      static std::atomic<uint32_t> s_rebindN{0};
      const uint32_t rn = s_rebindN.fetch_add(1) + 1;
      MCLA_LOG_DEBUG("TEMP-REBIND #{} dest={:08X} old={:08X} -> recOff={:08X} tag={:08X}", rn, outPtr,
                     it == g_destPkgOff.end() ? 0u : it->second, ownOff,
                     s_activeStreamerTag.load(std::memory_order_relaxed));
      g_destPkgOff[outPtr] = ownOff;
      g_destPkgWalk[outPtr] = 0;
      g_pkgUsed[ownOff] = outPtr;
      return ownOff;
    }
  }
  if (it != g_destPkgOff.end())
    return it->second;

  {
    const uint32_t pend = s_pendingUiPkg.load();
    if (pend != 0 && outPtr >= 0xB0000000u && outPtr < 0xC0000000u &&
        !IsJob2UiDest(outPtr)) {
      g_destPkgOff[outPtr] = pend;
      g_destPkgWalk[outPtr] = 0;
      g_pkgUsed[pend] = outPtr;
      s_pendingUiPkg.store(0);
      MCLA_LOG_WARN("DEST-PKG outPtr={:08X} -> off={:08X} (PATHB-PENDING real pkg)",
                    outPtr, pend);
      return pend;
    }
  }

  if ((kF518BindSlotRanges || kF519BindJobOwned) && outPtr >= 0xB0000000u &&
      outPtr < 0xC0000000u) {
    uint32_t rp = 0, rlo = 0, rhi = 0;
    {

      const uint32_t curJob = g_f525CurJob.load(std::memory_order_relaxed);
      std::lock_guard<std::mutex> rlk(g_uiSlotRangeMtx);
      for (int pass = 0; pass < 2 && rp == 0u; ++pass) {
        for (const auto &R : g_uiSlotRanges) {
          if (outPtr < R.lo || outPtr >= R.hi)
            continue;
          if (pass == 0 ? R.job != curJob : false)
            continue;
          rp = R.pkg;
          rlo = R.lo;
          rhi = R.hi;
          break;
        }
      }
    }
    if (rp != 0u) {
      g_destPkgOff[outPtr] = rp;
      g_destPkgWalk[outPtr] = 0;
      g_pkgUsed[rp] = outPtr;
      static std::mutex s_f518Mtx;
      static std::unordered_map<uint32_t, uint32_t> s_f518Cnt;
      uint32_t fn = 0;
      {
        std::lock_guard<std::mutex> flk(s_f518Mtx);
        fn = s_f518Cnt[outPtr]++;
      }
      if (fn < 4u)
        MCLA_LOG_WARN("F518-RANGEBIND dest={:08X} -> off={:08X} (inside own-slot "
                      "{:08X}..{:08X}, replaces the rscTab guess)",
                      outPtr, rp, rlo, rhi);
      return rp;
    }
  }
  const uint32_t reqPkg = GetActiveStreamerRecordOffset();
  uint32_t chosen = 0;
  if (reqPkg != 0) {
    chosen = reqPkg;
  } else if (IsJob2UiDest(outPtr)) {
    chosen = 0xA0000u;
  } else {

    for (const auto &p : g_rscTab) {
      if (g_pkgUsed.find(p.off) == g_pkgUsed.end()) {
        chosen = p.off;
        break;
      }
    }
    if (chosen == 0 && !g_rscTab.empty())
      chosen = g_rscTab[0].off;
    if (chosen == 0)
      chosen = 0x60000u;
  }
  g_destPkgOff[outPtr] = chosen;
  g_destPkgWalk[outPtr] = 0;
  g_pkgUsed[chosen] = outPtr;
  MCLA_LOG_WARN("DEST-PKG outPtr={:08X} -> off={:08X} ({})", outPtr, chosen,
                IsJob2UiDest(outPtr) ? "job2" : "job1/other");
  return chosen;
}

static uint32_t PackageSizeAt(uint32_t off) {
  BuildRscPackageTable();
  std::lock_guard<std::mutex> lk(g_rscTabMtx);
  for (const auto &p : g_rscTab) {
    if (p.off == off)
      return p.size;
  }
  return 0x40000u;
}

static const std::vector<uint8_t> &MclaUiXsfGolden(uint32_t pkg);

static bool IsUiXsfPkg(uint32_t off) {
  return off == 0x64CB0000u || off == 0x64980000u || off == 0x64CA3000u ||
         off == 0x6496F000u;
}

static uint32_t PeekPackageForDest(uint32_t outPtr) {
  const uint32_t reqPkg = GetActiveStreamerRecordOffset();
  if (reqPkg != 0) {
    return reqPkg;
  }
  std::lock_guard<std::mutex> lk(g_destPkgMtx);
  const auto it = g_destPkgOff.find(outPtr);
  return it == g_destPkgOff.end() ? 0u : it->second;
}

static std::mutex g_uiDecMtx;
static std::unordered_map<uint32_t, uint32_t> g_uiDecDone;
static std::unordered_set<uint64_t> g_uiDecSkip;
static inline uint64_t UiDecKey(uint32_t dest, uint32_t pkg) {
  return (static_cast<uint64_t>(dest) << 32) | pkg;
}
enum UiDecAct { kUiDecTry, kUiDecComplete, kUiDecSkipGuest };
static UiDecAct UiDecClassify(uint32_t dest, uint32_t pkg) {
  std::lock_guard<std::mutex> lk(g_uiDecMtx);
  if (g_uiDecSkip.count(UiDecKey(dest, pkg)))
    return kUiDecSkipGuest;
  const auto it = g_uiDecDone.find(dest);
  if (it != g_uiDecDone.end() && it->second == pkg)
    return kUiDecComplete;
  return kUiDecTry;
}

static inline uint64_t UiFnv1a(const uint8_t *p, size_t n) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= static_cast<uint64_t>(p[i]);
    h *= 1099511628211ull;
  }
  return h;
}
struct UiDecExpect {
  uint32_t pkg = 0;
  uint32_t unc = 0;
  uint64_t hash = 0;
  bool verified = false;
};
static std::unordered_map<uint32_t, UiDecExpect> g_uiDecExpect;
static void UiDecRecordExpect(uint32_t dest, uint32_t pkg, const uint8_t *data,
                              size_t len) {
  UiDecExpect ex;
  ex.pkg = pkg;
  ex.unc = static_cast<uint32_t>(len);
  ex.hash = UiFnv1a(data, len);
  std::lock_guard<std::mutex> lk(g_uiDecMtx);
  g_uiDecExpect[dest] = ex;
}

static uint32_t MclaBE(const uint8_t *p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

static bool MclaHeadIsRscOrXc(const uint8_t *p, uint32_t n) {
  if (!p || n < 4)
    return false;
  const uint32_t be = MclaBE(p);
  return be == 0x05435352u || be == 0x0FF512EFu;
}

static uint32_t MclaPkgOffFromTocW2(uint32_t w2) {

  return w2 & 0xFFFFF000u;
}

static uint32_t MclaPreferredPkgOffForPath(const char *path) {
  if (!path)
    return 0;

  if (std::strstr(path, ".list") || std::strstr(path, "globaltex") ||
      std::strstr(path, "preload"))
    return 0;
  if (std::strstr(path, "meshtextures"))
    return 0x60000u;
  if (std::strstr(path, ".xsf") || std::strstr(path, ".xtd") ||
      std::strstr(path, "resources/ui"))
    return 0xA0000u;
  return 0;
}

constexpr uint32_t kPkgWindowMax = 0x400000u;

static constexpr bool kUiXsfCompareGuestCopy = true;



static constexpr bool kUiXsfChunkedHostFill = true;



static uint32_t MclaUiXsfPkgForPath(const char *path) {
  if (!path)
    return 0u;
  if (std::strstr(path, "raceeditor"))
    return 0x64CB0000u;
  if (std::strstr(path, "garage"))
    return 0x64980000u;
  if (std::strstr(path, "policecam"))
    return 0x64CA3000u;
  if (std::strstr(path, "credits"))
    return 0x6496F000u;
  return 0u;
}

struct MclaUiXsfGuestCopy {
  uint32_t buf = 0u;
  uint32_t size = 0u;
};
static std::mutex g_uiXsfCopyMtx;
static std::unordered_map<uint32_t, MclaUiXsfGuestCopy> g_uiXsfGuestCopy;

static void MclaUiXsfRecordGuestCopy(const char *path, uint32_t buf,
                                     uint32_t size) {
  const uint32_t pkg = MclaUiXsfPkgForPath(path);
  if (pkg == 0u || buf == 0u || size == 0u)
    return;
  {
    std::lock_guard<std::mutex> lk(g_uiXsfCopyMtx);
    g_uiXsfGuestCopy[pkg] = MclaUiXsfGuestCopy{buf, size};
  }
  MCLA_LOG_WARN("UIXSF-GUESTCOPY-REG pkg={:08X} buf={:08X} size={} path='{}'",
                pkg, buf, size, path);
}

static void MclaUiXsfCompareGuestCopy(uint32_t n, uint32_t pkg, uint32_t walk,
                                      const uint8_t *ours, uint32_t len) {
  if (!kUiXsfCompareGuestCopy || pkg == 0u || len < 16u)
    return;
  uint32_t buf = 0u, size = 0u;
  {
    std::lock_guard<std::mutex> lk(g_uiXsfCopyMtx);
    const auto it = g_uiXsfGuestCopy.find(pkg);
    if (it == g_uiXsfGuestCopy.end())
      return;
    buf = it->second.buf;
    size = it->second.size;
  }
  static std::mutex s_cntMtx;
  static std::unordered_map<uint32_t, uint32_t> s_cnt;
  uint32_t seen = 0u;
  {
    std::lock_guard<std::mutex> ck(s_cntMtx);
    seen = ++s_cnt[pkg];
  }
  if (seen > 6u)
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (buf == 0u || walk >= size || !mem.IsValid(buf + walk, 4))
    return;
  uint32_t cmp = size - walk;
  if (cmp > len)
    cmp = len;
  std::vector<uint8_t> theirs(cmp, 0u);
  if (!mem.ReadBytes(buf + walk, theirs.data(), cmp))
    return;
  uint32_t diff = 0u, first = cmp;
  for (uint32_t i = 0u; i < cmp; ++i) {
    if (theirs[i] != ours[i]) {
      ++diff;
      if (i < first)
        first = i;
    }
  }
  uint32_t oh1 = 0u, gh1 = 0u;
  if (first + 4u <= cmp) {
    oh1 = static_cast<uint32_t>((ours[first] << 24) | (ours[first + 1] << 16) |
                                (ours[first + 2] << 8) | ours[first + 3]);
    gh1 = static_cast<uint32_t>(
        (theirs[first] << 24) | (theirs[first + 1] << 16) |
        (theirs[first + 2] << 8) | theirs[first + 3]);
  }
  MCLA_LOG_WARN("UIXSF-GUESTCOPY #{} pkg={:08X} walk={:08X} cmp={} diff={} "
                "firstdiff={} match={} ours_at_first={:08X} "
                "guest_at_first={:08X} guest_head={:08X} guest_buf={:08X} "
                "guest_size={}",
                n, pkg, walk, cmp, diff, first, diff == 0u ? 1 : 0, oh1, gh1,
                MclaBE(theirs.data()), buf, size);
}

static constexpr int kXcWindowBits = 17;

static constexpr bool kRsc5XmemDecode = true;

static constexpr bool kPathBHostFullDecode = true;


static constexpr bool kUiServeAdvance = false;

static constexpr bool kUiXsfChunkFeed = true;

static constexpr bool kUiXsfSetExpected = true;



static constexpr bool kUiXsfLocate = true;









static constexpr bool kF406SkipFabricatedServe = true;

static constexpr bool kF434BreakNoProgressSpin = true;


static constexpr bool kJ2DistReplay = true;

static uint32_t MclaRsc5DeclaredSize(const uint8_t *p, uint32_t n) {
  if (!p || n < 20)
    return 0;
  if (MclaBE(p) != 0x05435352u || MclaBE(p + 12) != 0x0FF512EFu)
    return 0;
  const uint32_t sz = MclaBE(p + 16);
  return (sz >= 0x20u && sz <= kPkgWindowMax) ? sz : 0;
}

static bool MclaLoadPkgWindow(uint32_t fileOff, uint32_t walk, uint32_t want,
                              std::vector<uint8_t> &out) {
  BuildRscPackageTable();
  const uint32_t pkgSz = PackageSizeAt(fileOff);
  if (walk >= pkgSz + kPkgWindowMax)
    return false;
  uint32_t n = want ? want : 0x8000u;
  if (n > kPkgWindowMax)
    n = kPkgWindowMax;
  if (walk + n > pkgSz + kPkgWindowMax)
    n = (pkgSz + kPkgWindowMax > walk) ? (pkgSz + kPkgWindowMax - walk) : 0;
  if (n < 16)
    return false;
  out.resize(n);
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  if (!vfs.OpenFile("xarchive_cache.rpf", fh))
    return false;
  uint64_t got = 0;
  const bool ok = vfs.ReadFileAt(fh, fileOff + walk, out.data(), n, got) &&
                  got >= 16;
  vfs.CloseFile(fh);
  if (!ok)
    return false;
  out.resize(static_cast<size_t>(got));
  const uint32_t be = MclaBE(out.data());
  if (walk == 0 && be != 0x05435352u && be != 0x0FF512EFu)
    return false;
  return true;
}

struct MclaLastServe {
  uint32_t sbuf = 0;
  uint32_t pos = 0;
  uint32_t size = 0;
  uint32_t stCand = 0;
  uint32_t dest = 0;
  uint32_t want = 0;
  uint32_t head = 0;
  uint32_t srcPkg = 0;
  std::string path;
};
static std::mutex g_lastServeMtx;
static std::unordered_map<uint32_t, MclaLastServe> g_lastServeBySt;
static std::unordered_map<uint32_t, MclaLastServe> g_lastServeByDest;

static void MclaRecordLastServe(const MclaLastServe &ls) {
  if (!ls.sbuf || !ls.size)
    return;
  std::lock_guard<std::mutex> lk(g_lastServeMtx);
  if (ls.stCand)
    g_lastServeBySt[ls.stCand] = ls;
  if (ls.dest)
    g_lastServeByDest[ls.dest] = ls;
}

struct MclaLastServeTally {
  std::mutex mtx;
  uint64_t total = 0;
  uint64_t rows = 0;
  std::unordered_set<uint32_t> dest, lsDest, lsSrcPkg, destPkg, lsSt;
};
static constexpr uint32_t kLsmHead = 32;
static constexpr uint64_t kLsmRowStride = 65536;
static constexpr size_t kLsmSetCap = 256;

static std::string MclaLsmJoin(const std::unordered_set<uint32_t> &s,
                               size_t *shown, size_t cap = kLsmSetCap) {
  std::vector<uint32_t> v(s.begin(), s.end());
  std::sort(v.begin(), v.end());
  if (v.size() > cap)
    v.resize(cap);
  std::string out;
  for (size_t i = 0; i < v.size(); ++i) {
    if (i)
      out += ',';
    out += fmt::format("{:08X}", v[i]);
  }
  *shown = v.size();
  return out;
}

static bool MclaFindLastServe(uint32_t st, uint32_t dest,
                              MclaLastServe *out) {
  if (!out)
    return false;
  MclaLastServe lsSt, lsDest;
  bool haveSt = false, haveDest = false;
  {

    std::lock_guard<std::mutex> lk(g_lastServeMtx);
    if (st) {
      auto it = g_lastServeBySt.find(st);
      if (it != g_lastServeBySt.end() && it->second.sbuf) {
        lsSt = it->second;
        haveSt = true;
      }
    }
    if (dest) {
      auto it = g_lastServeByDest.find(dest);
      if (it != g_lastServeByDest.end() && it->second.sbuf) {
        lsDest = it->second;
        haveDest = true;
      }
    }
  }
  if (haveSt) {
    if (dest != 0u && lsSt.dest != 0u && lsSt.dest != dest) {

      const uint32_t destPkg = PeekPackageForDest(dest);
      const uint32_t destPkgRep = destPkg != 0u ? destPkg : 0xFFFFFFFFu;

      static MclaLastServeTally s_tally;
      uint64_t n = 0;
      bool printRow = false, printSummary = false;
      {

        std::lock_guard<std::mutex> lk(s_tally.mtx);
        n = ++s_tally.total;
        s_tally.dest.insert(dest);
        s_tally.lsDest.insert(lsSt.dest);
        s_tally.lsSrcPkg.insert(lsSt.srcPkg);
        s_tally.destPkg.insert(destPkgRep);
        s_tally.lsSt.insert(st);

        printRow = (n <= kLsmHead) || ((n % kLsmRowStride) == 0);
        if (printRow)
          ++s_tally.rows;

        printSummary = ((n & (n - 1)) == 0);
      }
      if (printRow) {
        MCLA_LOG_WARN(
            "XSF-LASTSERVE-MISMATCH #{} dest={:08X} ls_dest={:08X} ls_st={:08X} "
            "ls_sbuf={:08X} ls_srcPkg={:08X} ls_pos={} ls_size={} destPkg={:08X} "
            "action=blocked",
            n, dest, lsSt.dest, st, lsSt.sbuf, lsSt.srcPkg, lsSt.pos, lsSt.size,
            destPkgRep);
      }
      if (printSummary) {

        uint64_t total = 0, rows = 0;
        size_t nDest = 0, nLsDest = 0, nLsSrcPkg = 0, nDestPkg = 0, nLsSt = 0;
        size_t shownDest = 0, shownLsDest = 0, shownLsSrcPkg = 0, shownDestPkg = 0,
               shownLsSt = 0;
        std::string sDest, sLsDest, sLsSrcPkg, sDestPkg, sLsSt;
        {
          std::lock_guard<std::mutex> lk(s_tally.mtx);
          total = s_tally.total;
          rows = s_tally.rows;

          nDest = s_tally.dest.size();
          nLsDest = s_tally.lsDest.size();
          nLsSrcPkg = s_tally.lsSrcPkg.size();
          nDestPkg = s_tally.destPkg.size();
          nLsSt = s_tally.lsSt.size();
          sDest = MclaLsmJoin(s_tally.dest, &shownDest);
          sLsDest = MclaLsmJoin(s_tally.lsDest, &shownLsDest);
          sLsSrcPkg = MclaLsmJoin(s_tally.lsSrcPkg, &shownLsSrcPkg);
          sDestPkg = MclaLsmJoin(s_tally.destPkg, &shownDestPkg);
          sLsSt = MclaLsmJoin(s_tally.lsSt, &shownLsSt);
        }

        MCLA_LOG_WARN(
            "XSF-LASTSERVE-MISMATCH-SUMMARY total={} rows={} head={} stride={} "
            "cadence=pow2 note=exact-totals-uncapped-lists-capped-at-{} "
            "ndest={} dest_shown={} dest=[{}] nls_dest={} ls_dest_shown={} "
            "ls_dest=[{}] nls_srcPkg={} ls_srcPkg_shown={} ls_srcPkg=[{}] "
            "ndestPkg={} destPkg_shown={} destPkg=[{}] nls_st={} ls_st_shown={} "
            "ls_st=[{}]",
            total, rows, kLsmHead, kLsmRowStride, kLsmSetCap, nDest, shownDest,
            sDest, nLsDest, shownLsDest, sLsDest, nLsSrcPkg, shownLsSrcPkg, sLsSrcPkg,
            nDestPkg, shownDestPkg, sDestPkg, nLsSt, shownLsSt, sLsSt);
      }
    } else {
      *out = lsSt;
      return true;
    }
  }
  if (haveDest) {
    *out = lsDest;
    return true;
  }
  return false;
}

static void MclaStampPageCache(uint32_t inner, uint32_t filePos, uint32_t want,
                               uint32_t bodyBuf, uint32_t pathHash) {
  if (inner < 0xA0000000u || inner == 0xCDCDCDCDu || !bodyBuf || !want)
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  for (int slot = 0; slot < 3; ++slot) {
    const uint32_t sBase = inner + 296u + static_cast<uint32_t>(slot) * 40u;
    uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
    (void)mem.ReadU32BE(sBase + 0, &w0);
    (void)mem.ReadU32BE(sBase + 4, &w1);
    (void)mem.ReadU32BE(sBase + 8, &w2);
    (void)mem.ReadU32BE(sBase + 12, &w3);
    MCLA_LOG_WARN(
        "PAGESLOT-CENSUS inner={:08X} slot={} @={:08X} "
        "[{:08X} {:08X} {:08X} {:08X}] filePos={:08X} want={} body={:08X}",
        inner, slot, sBase, w0, w1, w2, w3, filePos, want, bodyBuf);
  }
  (void)pathHash;
}

static constexpr uint32_t kTocMemberOffMask = 0x7FFFFFFFu;

static constexpr uint32_t kTocMemberStoredMask = 0x3FFFFFu;

static constexpr uint32_t kTocServeGateBit1 = 0x00000002u;
static constexpr uint32_t kTocServeGateBit0 = 0x00000001u;

static inline bool MclaTocServeGateFatal(uint32_t w3) {
  return (w3 & (kTocServeGateBit1 | kTocServeGateBit0)) == kTocServeGateBit1;
}

static std::atomic<uint32_t> g_tocArrayBase{0};

static inline void MclaTocPublishArrayBase(uint32_t base) {
  if (base == 0) return;
  g_tocArrayBase.store(base, std::memory_order_release);
}

static std::string MclaTocCapturePath(const char* leaf) {
  char exe[MAX_PATH] = {0};
  const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return std::string(leaf);
  std::string s(exe, n);
  const size_t cut = s.find_last_of("\\/");
  if (cut == std::string::npos) return std::string(leaf);
  s.resize(cut + 1);
  s += leaf;
  return s;
}

struct MclaTocDumpResult {
  bool wrote = false;
  bool okRead = false;
  uint32_t nonzero = 0;
  uint32_t len = 0;
  std::string path;
};

static MclaTocDumpResult MclaTocWriteCapture(const char* leaf, uint32_t region,
                                             uint32_t len) {
  MclaTocDumpResult r;
  r.len = len;
  r.path = MclaTocCapturePath(leaf);
  if (region == 0 || len == 0) return r;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  std::vector<uint8_t> tmp(len);
  bool okAll = true;
  for (uint32_t o = 0; o < len; o += 4096u) {
    const uint32_t piece = (len - o < 4096u) ? (len - o) : 4096u;
    if (!mem.ReadBytes(region + o, reinterpret_cast<char*>(&tmp[o]), piece)) {
      okAll = false;
      MCLA_LOG_WARN("TOC-CAPTURE {} short read at +{} region={:08X}", leaf, o,
                    region);
      break;
    }
  }
  r.okRead = okAll;
  if (!okAll) return r;
  for (uint32_t i = 0; i < len; ++i)
    if (tmp[i]) ++r.nonzero;
  FILE* fp = nullptr;
  if (fopen_s(&fp, r.path.c_str(), "wb") == 0 && fp != nullptr) {
    r.wrote = fwrite(tmp.data(), 1, len, fp) == len;
    fclose(fp);
  }
  return r;
}

static void MclaTocLogCapture(const char* marker, const char* leaf,
                              const MclaTocDumpResult &r, uint32_t region) {
  const uint32_t pct = r.len ? (r.nonzero * 100u / r.len) : 0u;
  MCLA_LOG_WARN("{} file='{}' region={:08X} len={} wrote={} okread={} "
                "nonzero={} ({:3}%) allZero={}",
                marker, leaf, region, r.len, r.wrote ? 1 : 0, r.okRead ? 1 : 0,
                r.nonzero, pct, (r.okRead && r.nonzero == 0u) ? 1 : 0);
}


struct MclaXsfWindow {
  uint32_t off = 0;
  uint32_t stored = 0;
  uint32_t logical = 0;
};

static int XsfOffsetCandidates(uint32_t w0, uint32_t w1, uint32_t w2,
                               uint32_t w3, MclaXsfWindow *out, int maxOut) {
  (void)w0;
  if (out == nullptr || maxOut <= 0)
    return 0;
  MclaXsfWindow win;
  win.logical = w1;
  win.off = w2 & kTocMemberOffMask;
  win.stored = w3 & kTocMemberStoredMask;

  if (win.off == 0 || win.logical == 0 || win.stored == 0)
    return 0;
  if (win.stored > 0x1000000u || win.logical > 0x1000000u)
    return 0;
  out[0] = win;
  return 1;
}

struct MclaListMemberSpan {
  const char *path;
  uint32_t off;
  uint32_t stored;
  uint32_t logical;
};
constexpr MclaListMemberSpan kListMemberSpans[] = {
    {"shaders/ui/preload.list", 0x001DD11Cu, 126u, 260u},
    {"shaders/city/preload.list", 0x001F41FBu, 452u, 1246u},
    {"shaders/cars/preload.list", 0x0027F1AFu, 460u, 1108u},
    {"shaders/characters/preload.list", 0x002DB9A1u, 132u, 496u},
    {"shaders/effects/preload.list", 0x00304E12u, 188u, 368u},
    {"textures/global/cars/globaltex.list", 0x000D0000u, 236u, 575u},
};

constexpr bool kExpandListInArchive = true;

constexpr bool kExpandTypeMembersInArchive = true;
struct MclaTypeMemberSpan {
  uint32_t off;
  uint32_t stored;
  uint32_t logical;
};

constexpr MclaTypeMemberSpan kTypeMemberSpans[] = {
    {0x0032C000u, 256u, 0x1E5u}, {0x0032C729u, 236u, 0x1E2u},
    {0x0032E767u, 246u, 0x1E1u}, {0x0035CA43u, 255u, 0x1E0u},
    {0x0127E226u, 248u, 0x1E9u}, {0x0127EBB1u, 259u, 0x1ECu},
    {0x0127FCB8u, 312u, 0x288u}, {0x03F0C65Au, 293u, 0x22Bu},
    {0x055233B5u, 286u, 0x21Eu}, {0x055301D0u, 313u, 0x225u},
};

static void MclaNoteRegisteredSpan(const char *path, uint32_t off,
                                   uint32_t stored, uint32_t logical);

void MclaMarkKnownListMembers() {
  if (!kExpandListInArchive)
    return;

  for (const auto &m : kListMemberSpans) {
    mcla::vfs::MarkMemberExpandedIn("xarchive_cache.rpf", m.off, m.stored,
                                    m.logical);
    MclaNoteRegisteredSpan(m.path, m.off, m.stored, m.logical);
    MCLA_LOG_WARN("MEMBER-EXPAND-MARK-EARLY path='{}' off={:08X} stored={} "
                  "logical={}",
                  m.path, m.off, m.stored, m.logical);
  }
  if (kExpandTypeMembersInArchive) {
    for (const auto &m : kTypeMemberSpans) {
      mcla::vfs::MarkMemberExpandedIn("xarchive_cache.rpf", m.off, m.stored,
                                      m.logical);
      MCLA_LOG_WARN("MEMBER-EXPAND-MARK-TYPE off={:08X} stored={} logical={}",
                    m.off, m.stored, m.logical);
    }
  }
}

namespace {

std::mutex g_hostServeReadMtx;
std::set<uint32_t> g_hostServeReadSeen;
std::atomic<uint64_t> g_hostServeReadCalls{0};
std::atomic<uint64_t> g_hostServeReadRows{0};
std::atomic<uint64_t> g_hostServeReadWindow{0};
std::atomic<uint64_t> g_hostServeReadRawStored{0};
constexpr uint64_t kHostServeReadEveryN = 64;
constexpr size_t kHostServeReadMaxRows = 256;

std::string HostServeHeadHex(const std::vector<uint8_t> &b, size_t n = 16) {
  static const char *kHex = "0123456789ABCDEF";
  std::string out;
  const size_t take = std::min(n, b.size());
  out.reserve(take * 2);
  for (size_t i = 0; i < take; ++i) {
    out.push_back(kHex[b[i] >> 4]);
    out.push_back(kHex[b[i] & 0x0F]);
  }
  return out;
}

void MclaNoteHostServeRead(const char *path, const char *site, uint32_t off,
                           uint32_t req, uint64_t got, uint32_t storedLen,
                           uint32_t logicalLen, bool rawPositional,
                           const std::vector<uint8_t> &buf) {
  const uint64_t call = g_hostServeReadCalls.fetch_add(1) + 1;
  if (std::strcmp(site, "window") == 0)
    g_hostServeReadWindow.fetch_add(1, std::memory_order_relaxed);
  else
    g_hostServeReadRawStored.fetch_add(1, std::memory_order_relaxed);

  if ((call % kHostServeReadEveryN) == 0) {
    MCLA_LOG_WARN("HOSTSERVE-READ-TOTAL call={} window={} raw-stored={} rows={} "
                  "(every {}th call, UNSAMPLED: the per-offset rows are "
                  "rate-limited and a sample must not be read as the whole)",
                  call, g_hostServeReadWindow.load(std::memory_order_relaxed),
                  g_hostServeReadRawStored.load(std::memory_order_relaxed),
                  g_hostServeReadRows.load(std::memory_order_relaxed),
                  kHostServeReadEveryN);
  }

  bool firstTime = false;
  {
    std::lock_guard<std::mutex> lk(g_hostServeReadMtx);
    if (g_hostServeReadSeen.size() < kHostServeReadMaxRows &&
        g_hostServeReadSeen.insert(off).second)
      firstTime = true;
  }
  if (!firstTime)
    return;
  const uint64_t row = g_hostServeReadRows.fetch_add(1) + 1;
  MCLA_LOG_WARN("HOSTSERVE-WINDOW-READ #{} call={} site={} path='{}' "
                "off={:08X} stored={} logical={} req={} got={} "
                "raw_positional={} head={} (one row per distinct member "
                "offset; head is the buffer's own bytes as the archive layer "
                "returned them, which is what the decode decision below is "
                "taken on. the totals row carries the unsampled call count)",
                row, call, site, path ? path : "", off, storedLen, logicalLen,
                req, got, rawPositional ? 1 : 0, HostServeHeadHex(buf));
}
}

static std::atomic<uint64_t> g_serveFreeReused{0};
static std::atomic<uint64_t> g_serveFreeReusedBytes{0};
static std::atomic<uint64_t> g_serveFreeUnpublished{0};
static std::atomic<uint64_t> g_serveFreeUnpublishedBytes{0};

static uint32_t HostServeUiBody(const char *path, uint32_t &outSize,
                                bool *outProved, uint32_t reuseBuf);

static bool MclaVerifyServedListBody(const char *path,
                                     const std::string &physicalPath,
                                     uint32_t off, uint32_t storedLen,
                                     uint32_t logicalLen,
                                     const std::vector<uint8_t> &served) {
  if (physicalPath.empty() || off == 0 || storedLen == 0 || logicalLen == 0)
    return false;
  std::vector<uint8_t> raw;
  {
    std::ifstream f(physicalPath, std::ios::binary);
    if (!f)
      return false;
    f.seekg(static_cast<std::streamoff>(off), std::ios::beg);
    raw.resize(storedLen);
    f.read(reinterpret_cast<char *>(raw.data()),
           static_cast<std::streamsize>(storedLen));
    if (static_cast<size_t>(f.gcount()) != storedLen)
      return false;
  }
  std::vector<uint8_t> real;
  if (!mcla::RawInflate(raw.data(), raw.size(), real,
                        static_cast<size_t>(logicalLen) + 0x10000u))
    return false;
  const size_t n = served.size() < real.size() ? served.size() : real.size();
  const bool same = n != 0 && std::memcmp(served.data(), real.data(), n) == 0 &&
                    served.size() == real.size();
  MCLA_LOG_WARN("LIST-SERVE-VERIFY path='{}' off={:08X} stored={} logical={} "
                "ok={} served={} real={} servedHead={:08X} realHead={:08X} "
                "firstDiff={}",
                path, off, storedLen, logicalLen, same ? 1 : 0, served.size(),
                real.size(), served.empty() ? 0u : MclaBE(served.data()),
                real.empty() ? 0u : MclaBE(real.data()),
                same ? static_cast<int32_t>(-1)
                     : static_cast<int32_t>([&] {
                         for (size_t i = 0; i < n; ++i)
                           if (served[i] != real[i])
                             return static_cast<int32_t>(i);
                         return static_cast<int32_t>(n);
                       }()));
  if (!same)
    MCLA_LOG_WARN("LIST-CONTENT-MISMATCH path='{}' off={:08X} -- the served "
                  "body is NOT this member's inflated bytes (see "
                  "MEMBER-SPAN-OVERLAP for the span that overwrote it)",
                  path, off);
  return same;
}

struct MclaRegisteredSpan {
  uint32_t off;
  uint32_t stored;
  uint32_t logical;
  std::string path;
};
static std::mutex g_regSpanMtx;
static std::vector<MclaRegisteredSpan> g_regSpans;

static void MclaNoteRegisteredSpan(const char *path, uint32_t off,
                                   uint32_t stored, uint32_t logical) {
  if (off == 0 || stored == 0 || logical == 0)
    return;

  static std::unordered_set<uint32_t> s_regOffs;
  std::lock_guard<std::mutex> lk(g_regSpanMtx);
  if (!s_regOffs.insert(off).second)
    return;
  g_regSpans.push_back({off, stored, logical, path ? path : ""});
}

static uint32_t HostServeUiBody(const char *path, uint32_t &outSize,
                                bool *outProved = nullptr,
                                uint32_t reuseBuf = 0) {
  outSize = 0;
  bool proved = false;
  if (outProved)
    *outProved = false;

  uint32_t w[4] = {0, 0, 0, 0};
  std::string pathKey = path ? path : "";
  {
    std::lock_guard<std::mutex> lk(g_xsfMtx);
    auto it = g_xsfToc.find(pathKey);
    if (it == g_xsfToc.end() || it->second.entry == 0) {

      if (pathKey.size() > 11 &&
          _strnicmp(pathKey.c_str(), "a:/archive/", 11) == 0) {
        pathKey = pathKey.substr(11);
        it = g_xsfToc.find(pathKey);
      }
    }
    if (it == g_xsfToc.end() || it->second.entry == 0)
      return 0;
    for (int i = 0; i < 4; ++i)
      w[i] = it->second.w[i];
  }
  MclaXsfWindow win[1];
  const int ncand =
      XsfOffsetCandidates(w[0], w[1], w[2], w[3], win, 1);
  if (ncand == 0)
    return 0;

  const uint32_t off = win[0].off;
  const uint32_t storedLen = win[0].stored;
  const uint32_t logicalLen = win[0].logical;
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  if (!vfs.OpenFile("xarchive_cache.rpf", fh))
    return 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t dst = 0;

  constexpr uint32_t kHeadRpf3 = 0x52504633u;

  constexpr uint32_t kHeadRgxa = 0x72677861u;
  constexpr uint32_t kHeadRsc5 = 0x05435352u;
  constexpr uint32_t kHeadXcmp = 0x0FF512EFu;
  const uint64_t packSz = vfs.GetFileSize("xarchive_cache.rpf");

  const uint32_t readLen = logicalLen;
  if (off == 0 || readLen < 0x40 || readLen > 0x400000 ||
      storedLen == 0 || storedLen > 0x1000000 ||
      (packSz != 0 && static_cast<uint64_t>(off) + readLen > packSz))
    return 0;

  uint32_t rsc5Declared = 0;
  uint32_t rsc5Decoded = 0;
  uint32_t anchorOff = 0;

  const bool isXsf =
      std::strstr(path, ".xsf") != nullptr ||
      std::strstr(path, ".xtd") != nullptr;
  for (int pass = 0; pass < 2 && dst == 0; ++pass) {
  for (int c = 0; c < ncand && dst == 0; ++c) {
    std::vector<uint8_t> tmp(readLen);
    uint64_t got = 0;

    const bool windowOk = vfs.ReadFileAt(fh, off, tmp.data(), readLen, got);
    MclaNoteHostServeRead(path, "window", off, readLen, got, storedLen,
                          logicalLen, fh.raw_positional, tmp);
    if (!windowOk || got < 0x40)
      continue;
    uint32_t be = (uint32_t(tmp[0]) << 24) | (uint32_t(tmp[1]) << 16) |
                  (uint32_t(tmp[2]) << 8) | uint32_t(tmp[3]);

    if (be == 0xCDCDCDCDu || be == 0 || be == 0xFFFFFFFFu)
      continue;

    if (pass == 0 && anchorOff == 0 && (off & 0xFFFu) != 0 &&
        std::strstr(path, ".xspm") != nullptr &&
        be != kHeadRgxa && be != kHeadRsc5 && be != kHeadXcmp &&
        be != kHeadRpf3) {
      const uint32_t base = MclaPkgOffFromTocW2(off);
      std::vector<uint8_t> head(20);
      uint64_t got20 = 0;
      const bool probeOk =
          base != 0 && base != off &&
          static_cast<uint64_t>(base) + readLen <= packSz;

      bool savedRaw = fh.raw_positional;
      fh.raw_positional = true;
      uint64_t got20b = 0;
      const bool readOk = vfs.ReadFileAt(fh, base, head.data(), 20, got20b) && got20b >= 20;
      fh.raw_positional = savedRaw;
      const bool probeOk2 = probeOk && readOk;
      if (probeOk2 && MclaBE(head.data()) == kHeadRsc5 &&
          MclaBE(head.data() + 8) == w[3] &&
          MclaBE(head.data() + 16) != 0 &&
          MclaBE(head.data() + 16) + 20u == logicalLen) {
        anchorOff = base;
        be = kHeadRsc5;
        MCLA_LOG_WARN("XSPM-REANCHOR path='{}' w1={} w2={:08X} w3={:08X} "
                      "off={:08X} -> base={:08X} declared={}",
                      path, logicalLen, w[2], w[3], off, base,
                      MclaBE(head.data() + 16));
      }
    }

    if (storedLen != logicalLen && be != kHeadRgxa && be != kHeadRsc5 &&
        be != kHeadXcmp && be != kHeadRpf3 && storedLen <= got) {
      std::vector<uint8_t> inf;
      bool inflated = mcla::RawInflate(tmp.data(), storedLen, inf) &&
                      inf.size() == logicalLen;

      if (!inflated) {
        mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fhRaw;
        std::vector<uint8_t> rawStored;
        uint64_t rawGot = 0;
        if (vfs.OpenFile("xarchive_cache.rpf", fhRaw)) {
          fhRaw.raw_positional = true;
          fhRaw.read_member_off = off;
          rawStored.resize(storedLen);

          const bool rawReadOk = vfs.ReadFileAt(fhRaw, off, rawStored.data(),
                                                storedLen, rawGot);
          MclaNoteHostServeRead(path, "raw-stored", off, storedLen, rawGot,
                                storedLen, logicalLen, fhRaw.raw_positional,
                                rawStored);
          const bool rawOk = rawReadOk && rawGot >= storedLen;
          vfs.CloseFile(fhRaw);
          if (rawOk) {
            std::vector<uint8_t> infRaw;
            if (mcla::RawInflate(rawStored.data(), storedLen, infRaw) &&
                infRaw.size() == logicalLen) {
              inf.swap(infRaw);
              inflated = true;
              MCLA_LOG_WARN("XSF-INFLATE-STORED path='{}' off={:08X} stored={} "
                            "logical={} spanHead={:08X} (the expanded span is "
                            "incomplete: decoded the FILE's stored extent with "
                            "the span table bypassed)",
                            path, off, storedLen, logicalLen, be);
            }
          }
        }
      }
      if (inflated) {
        const uint32_t ibe = (uint32_t(inf[0]) << 24) |
                             (uint32_t(inf[1]) << 16) |
                             (uint32_t(inf[2]) << 8) | uint32_t(inf[3]);
        MCLA_LOG_WARN("XSF-INFLATE path='{}' off={:08X} stored={} "
                      "expanded={} head={:08X}->{:08X}",
                      path, off, storedLen, inf.size(), be, ibe);
        tmp.swap(inf);
        be = ibe;
      } else {

        MCLA_LOG_WARN("XSF-INFLATE-SIZE path='{}' off={:08X} stored={} "
                      "logical={} head={:08X} (not raw DEFLATE, span or file; "
                      "served stored)",
                      path, off, storedLen, logicalLen, be);
      }
    }
    if (pass == 0 && be != kHeadRgxa && be != kHeadRsc5 && be != kHeadXcmp &&
        be != kHeadRpf3)
      continue;

    uint32_t serveOff = anchorOff ? anchorOff : off;
    std::vector<uint8_t> serveBytes = tmp;
    uint32_t pkgSubst = 0;
    {
      const uint32_t pathPkg = MclaPreferredPkgOffForPath(path);
      const uint32_t tocPkg = MclaPkgOffFromTocW2(w[2]);

      const bool wantsPkg =
          anchorOff != 0 ||
          ((pathPkg != 0 || tocPkg != 0) &&
           !MclaHeadIsRscOrXc(tmp.data(), static_cast<uint32_t>(got)) &&
           !(got >= 4 && MclaBE(tmp.data()) == kHeadRpf3));

      const bool isList =
          std::strstr(path, ".list") != nullptr ||
          std::strstr(path, ".lst") != nullptr ||
          std::strstr(path, "globaltex") != nullptr ||
          std::strstr(path, "preload") != nullptr;
      if (wantsPkg && !isList) {

        uint32_t pkgOff = 0;
        {
          std::vector<uint8_t> probe;
          if (tocPkg != 0 && MclaLoadPkgWindow(tocPkg, 0, 64, probe) &&
              probe.size() >= 12 && MclaBE(probe.data()) == 0x05435352u &&
              MclaBE(probe.data() + 8) == w[3])
            pkgOff = tocPkg;
          else if (pathPkg != 0)
            pkgOff = pathPkg;
        }
        if (anchorOff != 0) {
          std::vector<uint8_t> cont(readLen);
          uint64_t cgot = 0;
          bool savedRaw2 = fh.raw_positional;
          fh.raw_positional = true;
          const bool cread = vfs.ReadFileAt(fh, anchorOff, cont.data(), readLen, cgot);
          fh.raw_positional = savedRaw2;
          if (cread && cgot >= readLen) {
            const uint32_t cbe = MclaBE(cont.data());
            if (cbe == 0x05435352u || cbe == 0x0FF512EFu) {
              serveOff = anchorOff;
              serveBytes.swap(cont);
              pkgSubst = anchorOff;
              MCLA_LOG_WARN("PKG-SUBST path='{}' tocOff={:08X} tocHead={:08X} "
                            "-> pkg={:08X} head={:08X} n={} (anchored .xspm, "
                            "read through the vfs)",
                            path, off, be, anchorOff, cbe, serveBytes.size());

              rsc5Declared = MclaRsc5DeclaredSize(
                  serveBytes.data(), static_cast<uint32_t>(serveBytes.size()));
              bool cacheBad = false;
              std::vector<uint8_t> cached;
              if (rsc5Declared != 0 &&
                  mcla_asset_cache::Load(path, rsc5Declared, cached, &cacheBad)) {
                serveBytes.swap(cached);
                rsc5Decoded = rsc5Declared;
                MCLA_LOG_WARN("ASSET-CACHE-HIT path='{}' off={:08X} declared={}",
                              path, serveOff, rsc5Declared);
              } else {
                if (cacheBad)
                  MCLA_LOG_WARN("ASSET-CACHE-BAD path='{}' off={:08X} declared={}",
                                path, serveOff, rsc5Declared);
                std::vector<uint8_t> decoded;
                const int lzxPath = mcla_lzx::host_decode_ui_xsf(
                    serveBytes.data(), static_cast<size_t>(serveBytes.size()),
                    decoded, kXcWindowBits,
                    std::strstr(path, ".xsf") != nullptr);
                if (lzxPath != 0 && rsc5Declared != 0 &&
                    decoded.size() == static_cast<size_t>(rsc5Declared)) {
                  rsc5Decoded = static_cast<uint32_t>(decoded.size());
                  serveBytes.swap(decoded);
                  MCLA_LOG_WARN(
                      "RSC5-XMEM-DECODE path='{}' off={:08X} lzxPath={} "
                      "declared={} decoded={} w1={} w1delta={} -- container and "
                      "decode AGREE, w1 does not (see SERVE-PROOF)",
                      path, serveOff, lzxPath, rsc5Declared, rsc5Decoded,
                      logicalLen,
                      static_cast<int32_t>(logicalLen) -
                          static_cast<int32_t>(rsc5Declared));
                  if (!mcla_asset_cache::Store(path, serveBytes))
                    MCLA_LOG_WARN("ASSET-CACHE-STORE-FAIL path='{}' off={:08X}",
                                  path, serveOff);
                } else {
                  MCLA_LOG_WARN(
                      "RSC5-XMEM-DECODE-FAIL path='{}' off={:08X} lzxPath={} "
                      "declared={} decoded={} -- served as the container stands",
                      path, serveOff, lzxPath, rsc5Declared,
                      static_cast<uint32_t>(decoded.size()));
                }
              }
            }
          }
        }
        if (pkgOff != 0 && anchorOff == 0) {

        uint32_t pkgSz = PackageSizeAt(pkgOff);
        if (pkgSz < 0x8000u)
          pkgSz = 0x8000u;
        if (pkgSz > kPkgWindowMax)
          pkgSz = kPkgWindowMax;
        {
          std::vector<uint8_t> head;
          if (MclaLoadPkgWindow(pkgOff, 0, 64, head)) {
            const uint32_t declared = MclaRsc5DeclaredSize(
                head.data(), static_cast<uint32_t>(head.size()));

            if (declared != 0)
              pkgSz = declared;
          }
        }
        std::vector<uint8_t> pkg;
        if (MclaLoadPkgWindow(pkgOff, 0, pkgSz, pkg) && pkg.size() >= 16) {
          const uint32_t pbe = MclaBE(pkg.data());
          if (pbe == 0x05435352u || pbe == 0x0FF512EFu) {

            uint32_t useOff = pkgOff;
            serveOff = useOff;
            serveBytes.swap(pkg);
            pkgSubst = useOff;
            MCLA_LOG_WARN("PKG-SUBST path='{}' tocOff={:08X} tocHead={:08X} "
                          "-> pkg={:08X} head={:08X} n={}",
                          path, off, be, pkgOff, pbe, serveBytes.size());

            if constexpr (kRsc5XmemDecode) {
              rsc5Declared = MclaRsc5DeclaredSize(
                  serveBytes.data(), static_cast<uint32_t>(serveBytes.size()));

              bool cacheHit = false;
              bool cacheBad = false;
              std::vector<uint8_t> cached;
              if (rsc5Declared != 0 &&
                  mcla_asset_cache::Load(path, rsc5Declared, cached, &cacheBad)) {
                cacheHit = true;
                serveBytes.swap(cached);
                rsc5Decoded = rsc5Declared;
                MCLA_LOG_WARN("ASSET-CACHE-HIT path='{}' off={:08X} declared={}",
                              path, serveOff, rsc5Declared);
              } else {
                if (cacheBad)
                  MCLA_LOG_WARN("ASSET-CACHE-BAD path='{}' off={:08X} declared={}",
                                path, serveOff, rsc5Declared);
                std::vector<uint8_t> decoded;
                const int lzxPath = mcla_lzx::host_decode_ui_xsf(
                    serveBytes.data(), static_cast<size_t>(serveBytes.size()),
                    decoded, kXcWindowBits,
                    std::strstr(path, ".xsf") != nullptr);
                if (lzxPath != 0 && rsc5Declared != 0 &&
                    decoded.size() == static_cast<size_t>(rsc5Declared)) {
                  rsc5Decoded = static_cast<uint32_t>(decoded.size());
                  serveBytes.swap(decoded);
                  MCLA_LOG_WARN(
                      "RSC5-XMEM-DECODE path='{}' off={:08X} lzxPath={} "
                      "declared={} decoded={} w1={} w1delta={} -- container and "
                      "decode AGREE, w1 does not (see SERVE-PROOF)",
                      path, serveOff, lzxPath, rsc5Declared, rsc5Decoded,
                      logicalLen,
                      static_cast<int32_t>(logicalLen) -
                          static_cast<int32_t>(rsc5Declared));
                  if (!mcla_asset_cache::Store(path, serveBytes))
                    MCLA_LOG_WARN("ASSET-CACHE-STORE-FAIL path='{}' off={:08X}",
                                  path, serveOff);
                } else {
                  MCLA_LOG_WARN(
                      "RSC5-XMEM-DECODE-FAIL path='{}' off={:08X} lzxPath={} "
                      "declared={} decoded={} -- served as the container stands",
                      path, serveOff, lzxPath, rsc5Declared,
                      static_cast<uint32_t>(decoded.size()));
                }
              }
              (void)cacheHit;
            }
          }
        }
        }
      }
    }

    bool listProved = false;

    const bool verifyEligible = (storedLen != logicalLen) && (pkgSubst == 0);
    const bool wouldPassListNameGate =
        std::strstr(path, ".list") != nullptr ||
        std::strstr(path, ".lst") != nullptr;
    if (verifyEligible) {
      listProved = MclaVerifyServedListBody(path, fh.physical_path, off,
                                            storedLen, logicalLen, serveBytes);
    }
    MCLA_LOG_WARN("SERVE-PROOF-SCOPE path='{}' off={:08X} stored={} logical={} "
                  "served={} ran={} ok={} listName={} pkgSubst={:08X}",
                  path, off, storedLen, logicalLen, serveBytes.size(),
                  verifyEligible ? 1 : 0, listProved ? 1 : 0,
                  wouldPassListNameGate ? 1 : 0, pkgSubst);

    proved = (logicalLen != 0) &&
             ((listProved && serveBytes.size() == logicalLen) ||
              (storedLen == logicalLen && serveBytes.size() == logicalLen) ||

              (rsc5Declared != 0 && rsc5Decoded == rsc5Declared &&
               serveBytes.size() == rsc5Decoded) ||

              (isXsf && storedLen != logicalLen && serveBytes.size() == logicalLen));

    const bool isRsc5Class = (rsc5Declared != 0);
    const bool isXsfClass = (isXsf && storedLen != logicalLen);
    const int32_t w1delta =
        isRsc5Class ? static_cast<int32_t>(logicalLen) -
                          static_cast<int32_t>(rsc5Declared)
                    : 0;
    MCLA_LOG_WARN("SERVE-PROOF path='{}' off={:08X} serveOff={:08X} stored={} "
                  "logical={} served={} head={:08X} declared={} listProved={} "
                  "proved={} cls={} decoded={} w1delta={} w1disagrees={}",
                  path, off, serveOff, storedLen, logicalLen, serveBytes.size(),
                  MclaBE(serveBytes.data()), rsc5Declared, listProved ? 1 : 0,
                  proved ? 1 : 0,
                  isRsc5Class ? "rsc5" : (isXsfClass ? "xsf" : "other"),
                  rsc5Decoded, w1delta,
                  (isRsc5Class && w1delta != 0) ? 1 : 0);

    bool reused = false;
    if (reuseBuf != 0u && !serveBytes.empty() &&
        serveBytes.size() <= 0x1000000u) {
      std::vector<uint8_t> have(serveBytes.size());
      if (mem.ReadBytes(reuseBuf, have.data(),
                        static_cast<uint32_t>(have.size())) &&
          std::memcmp(have.data(), serveBytes.data(), have.size()) == 0) {
        dst = reuseBuf;
        reused = true;
      }
    }

    static std::mutex s_dedupMtx;
    static std::unordered_map<std::string, uint32_t> s_dedup;
    const std::string dedupKey =
        std::string(path ? path : "") + "#" + std::to_string(serveBytes.size());
    if (!reused && !serveBytes.empty() && serveBytes.size() <= 0x1000000u) {
      uint32_t cand = 0;
      {
        std::lock_guard lk(s_dedupMtx);
        if (auto it = s_dedup.find(dedupKey); it != s_dedup.end())
          cand = it->second;
      }
      std::vector<uint8_t> have(cand ? serveBytes.size() : 0);
      if (cand && mem.ReadBytes(cand, have.data(), static_cast<uint32_t>(have.size())) &&
          std::memcmp(have.data(), serveBytes.data(), have.size()) == 0) {
        dst = cand;
        reused = true;
      }
    }
    if (!reused) {
      dst = mem.AllocHostBody(serveBytes.size());
      if (!dst)
        continue;
      if (!mem.WriteBytes(dst, serveBytes.data(),
                          static_cast<uint32_t>(serveBytes.size()))) {

        mem.Free(dst, 0);
        const uint64_t n = g_serveFreeUnpublished.fetch_add(1) + 1;
        const uint64_t tot =
            g_serveFreeUnpublishedBytes.fetch_add(serveBytes.size()) +
            serveBytes.size();
        if (n <= 16u || (n % 256u) == 0u)
          MCLA_LOG_WARN("XSF-SERVE-FREE #{} kind=WRITEFAIL path='{}' size={} "
                        "buf={:08X} bytes={} total_bytes={} n={}",
                        n, path, static_cast<uint32_t>(serveBytes.size()), dst,
                        static_cast<uint64_t>(serveBytes.size()), tot, n);
        dst = 0;
        continue;
      }
      std::lock_guard lk(s_dedupMtx);
      s_dedup[dedupKey] = dst;
    }
    if (reused) {

      const uint64_t n = g_serveFreeReused.fetch_add(1) + 1;
      const uint64_t tot =
          g_serveFreeReusedBytes.fetch_add(serveBytes.size()) +
          serveBytes.size();
      if (n <= 16u || (n % 256u) == 0u)
        MCLA_LOG_WARN("XSF-SERVE-FREE #{} kind=REUSED path='{}' off={:08X} "
                      "size={} buf={:08X} bytes={} total_bytes={} n={}",
                      n, path, off, static_cast<uint32_t>(serveBytes.size()),
                      dst, static_cast<uint64_t>(serveBytes.size()), tot, n);
    }
    outSize = static_cast<uint32_t>(serveBytes.size());
    if (outProved)
      *outProved = proved;

    MCLA_LOG_WARN("XSF-HOSTSERVE path='{}' off={:08X} size={} stored={} "
                  "logical={} buf={:08X} head={:08X} pkgSubst={:08X} pass={} "
                  "toc=[{:08X} {:08X} {:08X} {:08X}]",
                  path, serveOff, outSize, storedLen, logicalLen, dst,
                  MclaBE(serveBytes.data()), pkgSubst, pass, w[0], w[1], w[2],
                  w[3]);
  }
  }
  vfs.CloseFile(fh);
  return dst;
}

struct MclaServedBody {
  uint32_t buf = 0;
  uint32_t size = 0;
  uint32_t pos = 0;
  uint32_t dev = 0;
  uint32_t handle = 0xFFFFFFFFu;
  uint32_t tocEntry = 0;
  uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
  std::string path;
};
static std::mutex g_servedMtx;
static std::unordered_map<std::string, MclaServedBody> g_servedByPath;
static std::unordered_map<uint32_t, MclaServedBody> g_servedByEntry;
static std::unordered_map<uint32_t, MclaServedBody> g_servedByDevH;
static std::unordered_set<std::string> g_globtexNames;
static std::atomic<uint32_t> g_globtexServedInserted{0};

static std::string MclaNormalizeArchivePath(const char *path) {
  std::string p = path ? path : "";
  static const char kPfx[] = "a:/archive/";
  if (p.size() >= 11 && _strnicmp(p.c_str(), kPfx, 11) == 0)
    p = p.substr(11);
  return p;
}

static uint32_t MclaDevHandleKey(uint32_t dev, uint32_t h) {
  return (dev & 0x0FFFFFFFu) ^ (h * 0x9E3779B9u);
}

static void MclaRegisterServedBody(const char *path, uint32_t buf,
                                   uint32_t size, uint32_t dev,
                                   uint32_t handle, uint32_t tocEntry,
                                   const uint32_t w[4]) {
  if (!buf || !size)
    return;
  MclaServedBody b;
  b.buf = buf;
  b.size = size;
  b.pos = 0;
  b.dev = dev;
  b.handle = handle;
  b.tocEntry = tocEntry;
  b.w0 = w[0];
  b.w1 = w[1];
  b.w2 = w[2];
  b.w3 = w[3];
  b.path = MclaNormalizeArchivePath(path);
  std::lock_guard<std::mutex> lk(g_servedMtx);
  g_servedByPath[b.path] = b;
  if (tocEntry)
    g_servedByEntry[tocEntry] = b;

  if (dev && handle != 0xFFFFFFFFu)
    g_servedByDevH[MclaDevHandleKey(dev, handle)] = b;
}

static bool MclaFindServedBody(uint32_t dev, uint32_t handle, uint32_t flagWord,
                               uint32_t tocEntry, uint32_t w3,
                               MclaServedBody *out) {
  if (!out)
    return false;
  std::lock_guard<std::mutex> lk(g_servedMtx);
  if (tocEntry) {
    auto it = g_servedByEntry.find(tocEntry);
    if (it != g_servedByEntry.end()) {
      *out = it->second;
      return true;
    }
  }

  if (dev && handle != 0xFFFFFFFFu) {
    auto it = g_servedByDevH.find(MclaDevHandleKey(dev, handle));
    if (it != g_servedByDevH.end()) {
      static std::atomic<uint32_t> s_dhSkip{0};
      const uint32_t k = s_dhSkip.fetch_add(1) + 1;
      if (k <= 24)
        MCLA_LOG_WARN("T413O-SKIP #{} key=devh dev={:08X} h={} would-serve "
                      "path='{}' size={}", k, dev, handle, it->second.path,
                      it->second.size);
    }
  }

  if (flagWord) {
    for (const auto &kv : g_servedByPath) {
      const uint32_t w2 = kv.second.w2;
      if (w2 == 0)
        continue;
      if ((w2 & 0xFFFFFF00u) == (flagWord & 0xFFFFFF00u)) {
        static std::atomic<uint32_t> s_fwSkip{0};
        const uint32_t k = s_fwSkip.fetch_add(1) + 1;
        if (k <= 24)
          MCLA_LOG_WARN("T413O-SKIP #{} key=flagWord {:08X} would-serve "
                        "path='{}' size={}", k, flagWord, kv.second.path,
                        kv.second.size);
        break;
      }
    }

  }

  if (dev) {
    const MclaServedBody *best = nullptr;
    for (const auto &kv : g_servedByPath) {
      if (kv.second.dev == dev && kv.second.buf)
        best = &kv.second;
    }
    if (best) {
      static std::atomic<uint32_t> s_devSkip{0};
      const uint32_t k = s_devSkip.fetch_add(1) + 1;
      if (k <= 24)
        MCLA_LOG_WARN("T413O-SKIP #{} key=dev dev={:08X} would-serve "
                      "path='{}' size={}", k, dev, best->path, best->size);
    }
  }
  return false;
}

PPC_FUNC_IMPL(__imp__sub_821854C8);

static uint32_t MclaSyntheticGuestStackTop(auto &mem) {
  static std::mutex s_synStackMtx;
  static uint32_t s_synStackTop = 0;
  std::lock_guard<std::mutex> lk(s_synStackMtx);
  if (s_synStackTop == 0) {
    constexpr uint32_t kBytes = 0x10000u;
    const uint32_t stackBase = mem.Alloc(kBytes, 16);
    if (stackBase == 0)
      return 0;
    const std::vector<uint8_t> zero(kBytes, 0);
    (void)mem.WriteBytes(stackBase, zero.data(), kBytes);
    s_synStackTop = stackBase + kBytes;

    MCLA_LOG_WARN("SYNCTX-STACK base={:08X} top={:08X} bytes={:08X} r13={:08X}",
                  stackBase, s_synStackTop, kBytes, 0x8F200000u);
  }
  return s_synStackTop;
}

static PPCContext MclaSyntheticGuestCtx(auto &mem) {
  PPCContext c{};
  c.r13.u64 = mcla::boot::HostSynthR13();
  c.r1.u64 = MclaSyntheticGuestStackTop(mem);
  return c;
}

static int MclaInsertNamesFromBytes(uint8_t *base, uint32_t noneObj,
                                    const uint8_t *data, uint32_t len,
                                    const char *tag) {
  if (!base || !data || len == 0 || noneObj == 0)
    return 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  {
    char ascii[48] = {0};
    const uint32_t n = len < 32 ? len : 32u;
    for (uint32_t i = 0; i < n; ++i) {
      const uint8_t c = data[i];
      ascii[i] = (c >= 32 && c < 127) ? static_cast<char>(c) : '.';
    }
    uint32_t w0 = 0, w1 = 0;
    if (len >= 4)
      w0 = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
           (uint32_t(data[2]) << 8) | data[3];
    if (len >= 8)
      w1 = (uint32_t(data[4]) << 24) | (uint32_t(data[5]) << 16) |
           (uint32_t(data[6]) << 8) | data[7];
    MCLA_LOG_WARN("GLOBTEX-BODY {} len={} head={:08X} {:08X} ascii='{}'", tag,
                  len, w0, w1, ascii);
  }
  int inserted = 0;
  std::string cur;
  bool skipLineRest = false;
  auto flushTok = [&]() {
    if (cur.size() >= 2 && cur[0] != '#') {
      std::lock_guard<std::mutex> lk(g_servedMtx);
      if (g_globtexNames.find(cur) != g_globtexNames.end()) {
        cur.clear();
        return;
      }
      g_globtexNames.insert(cur);
      const uint32_t nameAddr =
          mem.Alloc(static_cast<size_t>(cur.size()) + 1, 16);
      if (nameAddr != 0) {
        (void)mem.WriteBytes(nameAddr, cur.c_str(),
                             static_cast<uint32_t>(cur.size()) + 1);
        PPCContext tmp = MclaSyntheticGuestCtx(mem);
        tmp.r3.u32 = noneObj;
        tmp.r4.u32 = nameAddr;

        if (tmp.r1.u32 != 0)
          __imp__sub_821854C8(tmp, base);
        ++inserted;
      }
    }
    cur.clear();
  };
  for (uint32_t i = 0; i < len; ++i) {
    const char c = static_cast<char>(data[i]);
    if (c == '\n' || c == '\r' || c == 0) {
      flushTok();
      skipLineRest = false;
      continue;
    }
    if (c == ' ' || c == '\t' || c == ',' || c == ';') {
      if (!cur.empty()) {
        flushTok();
        skipLineRest = true;
      }
      continue;
    }
    if (c < 32 || c >= 127) {

      flushTok();
      skipLineRest = false;
      continue;
    }
    if (skipLineRest)
      continue;
    if (cur.size() < 96)
      cur.push_back(c);
  }
  flushTok();
  g_globtexServedInserted.fetch_add(static_cast<uint32_t>(inserted));
  MCLA_LOG_WARN("GLOBTEX-SERVE inserted={} tag='{}' total={}", inserted, tag,
                g_globtexServedInserted.load());
  return inserted;
}

constexpr bool kHostGlobaltexNameInjection = true;

static void MclaBootstrapGlobaltexFromServed(uint8_t *base) {
  if (!kHostGlobaltexNameInjection)
    return;
  uint32_t noneObj = 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  (void)mem.ReadU32BE(0x82839CF0, &noneObj);
  if (noneObj == 0) {
    MCLA_LOG_WARN("GLOBTEX-SERVE skipped: none object not ready");
    return;
  }
  std::vector<MclaServedBody> lists;
  {
    std::lock_guard<std::mutex> lk(g_servedMtx);
    for (const auto &kv : g_servedByPath) {
      if (kv.first.find("globaltex") != std::string::npos &&
          kv.first.find(".list") != std::string::npos && kv.second.buf &&
          kv.second.size)
        lists.push_back(kv.second);

      if (kv.first.find("preload.list") != std::string::npos &&
          kv.second.buf && kv.second.size)
        lists.push_back(kv.second);
    }
  }
  int total = 0;
  for (const auto &b : lists) {
    std::vector<uint8_t> tmp(b.size);
    if (!mem.ReadBytes(b.buf, tmp.data(), b.size))
      continue;
    total += MclaInsertNamesFromBytes(base, noneObj, tmp.data(), b.size,
                                      b.path.c_str());
  }
  MCLA_LOG_WARN("GLOBTEX-SERVE-DONE lists={} inserted={} noneObj={:08X}",
                lists.size(), total, noneObj);
}

static std::atomic<uint32_t> s_rsRealThunkHits{0};
void HostRsRealPassthrough(PPCContext &__restrict ctx, uint8_t *base);

static std::mutex g_drawMutex;

namespace mcla::gpu {

namespace {

std::atomic<uint32_t> g_deviceAddr{0};
std::atomic<bool> g_layoutDumped{false};

constexpr uint32_t kDevicePublishSlot = 0x82000864;

constexpr uint32_t kDumpBytes =
    0x400;

void DumpDeviceLayout(uint32_t dev) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  for (uint32_t off = 0; off < kDumpBytes; off += 16) {
    uint32_t w[4] = {};
    bool ok = true;
    for (int i = 0; i < 4; ++i) {
      ok &= mem.ReadU32BE(dev + off + 4u * static_cast<uint32_t>(i), &w[i]);
    }
    if (!ok) {
      MCLA_LOG_WARN("DEVICE: read failed at +{:04X}", off);
      return;
    }

    MCLA_LOG_INFO("DEVICE +{:04X}: {:08X} {:08X} {:08X} {:08X}", off, w[0],
                  w[1], w[2], w[3]);
  }
}

void OnDeviceCreated(uint32_t dev) {
  g_deviceAddr.store(dev, std::memory_order_relaxed);

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t slotPtr = 0;
  uint32_t published = 0;
  if (mem.ReadU32BE(kDevicePublishSlot, &slotPtr) && slotPtr != 0 &&
      mem.ReadU32BE(slotPtr, &published)) {
    MCLA_LOG_INFO(
        "DEVICE: created @ {:08X} (publish slot {:08X} -> {:08X}, {})", dev,
        slotPtr, published, published == dev ? "match" : "MISMATCH");
  } else {
    MCLA_LOG_INFO("DEVICE: created @ {:08X} (publish slot unreadable)", dev);
  }

  if (!g_layoutDumped.exchange(true)) {
    DumpDeviceLayout(dev);
  }
}

}

uint32_t DeviceGuestAddr() {
  return g_deviceAddr.load(std::memory_order_relaxed);
}

}

static std::atomic<uint32_t> s_rsThunkHits{0};

static void HostRsUnimplementedPassthrough(PPCContext &__restrict ctx,
                                           uint8_t *base) {

  const uint32_t hits = s_rsThunkHits.fetch_add(1) + 1;
  if (hits <= 12 || (hits % 500) == 0) {
    MCLA_LOG_INFO("DEVICE: RS-default-thunk hit #{} r3={:08X} r4={:08X}", hits,
                  ctx.r3.u32, ctx.r4.u32);
  }
  if (PPCFunc *orig = mcla::kernel::g_memory.FindFunction(
          static_cast<uint32_t>(PPC_CODE_BASE))) {
    orig(ctx, base);
  }
}

namespace mcla::gpu {
namespace {

void RedirectDefaultRenderStateSlots(uint32_t dev) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t fnOffset = mcla::kernel::AllocateSyntheticGuestThunk(
      &HostRsUnimplementedPassthrough, "rs-default");
  if (fnOffset == 0) {
    MCLA_LOG_ERROR("DEVICE: no synthetic thunk for the default RS slots - "
                   "table left unredirected");
    return;
  }

  uint32_t redirected = 0;
  constexpr uint32_t kSlots = 0x65;
  for (uint32_t slot = 0; slot < kSlots; ++slot) {
    const uint32_t addr = dev + 0x40u + slot * 4u;
    uint32_t cur = 0;
    if (!mem.ReadU32BE(addr, &cur)) {
      return;
    }
    if (cur == static_cast<uint32_t>(PPC_CODE_BASE)) {
      (void)mem.WriteU32BE(addr, fnOffset);
      ++redirected;
    }
  }

  uint32_t readBack = 0;
  const bool tableOk = mem.ReadU32BE(dev + 0x40u, &readBack);
  PPCFunc *resolved = mcla::kernel::g_memory.FindFunction(fnOffset);
  MCLA_LOG_INFO(
      "DEVICE: redirected {}/{} default RS slots -> {:08X} | readback={} "
      "(slot0={:08X}) | thunkResolved={}",
      redirected, kSlots, fnOffset, tableOk ? "ok" : "FAIL", readBack,
      resolved != nullptr);
}

constexpr uint32_t kRealSlotOffset = 0x68;
constexpr uint32_t kRealSlotOriginal = 0x82414078;

void RedirectFirstRealRenderStateSlot(uint32_t dev) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t slotAddr = dev + kRealSlotOffset;
  uint32_t cur = 0;
  if (!mem.ReadU32BE(slotAddr, &cur)) {
    MCLA_LOG_WARN("DEVICE: real-slot redirect read failed @ {:08X}", slotAddr);
    return;
  }
  if (cur != kRealSlotOriginal) {
    MCLA_LOG_WARN(
        "DEVICE: real-slot @ {:08X} holds {:08X} (expected {:08X}) - skipping",
        slotAddr, cur, kRealSlotOriginal);
    return;
  }

  const uint32_t fnOffset = mcla::kernel::AllocateSyntheticGuestThunk(
      &HostRsRealPassthrough, "rs-real");
  if (fnOffset == 0) {
    MCLA_LOG_ERROR("DEVICE: no synthetic thunk for the real RS slot - left "
                   "unredirected");
    return;
  }
  (void)mem.WriteU32BE(slotAddr, fnOffset);

  uint32_t readBack = 0;
  const bool ok = mem.ReadU32BE(slotAddr, &readBack) && readBack == fnOffset &&
                  mcla::kernel::g_memory.FindFunction(fnOffset) != nullptr;
  MCLA_LOG_INFO("DEVICE: real RS slot +{:X} -> {:08X} | selftest={}",
                kRealSlotOffset, fnOffset, ok ? "ok" : "FAIL");

}

}
}

PPC_FUNC_IMPL(__imp__sub_82413588);

PPC_FUNC_IMPL(__imp__sub_821873E8);
static void LogFabricatedShader(const char *tag, uint32_t obj);
static std::atomic<uint32_t> s_821873E8_hits{0};
static std::atomic<uint32_t> s_821873E8_live{0};

PPC_FUNC(sub_821873E8) {
  FN_FIRE("gpu_device:sub_821873E8");
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t n = s_821873E8_hits.fetch_add(1) + 1;

  uint32_t tlsTable = 0;
  uint32_t slot12 = 0;
  const bool tlsOk =
      ctx.r13.u32 != 0 && mem.ReadU32BE(ctx.r13.u32, &tlsTable) &&
      tlsTable != 0 && tlsTable != 0xCDCDCDCDu;
  if (tlsOk)
    (void)mem.ReadU32BE(tlsTable + 12, &slot12);

  const bool slotLive = slot12 != 0 && slot12 != 0xCDCDCDCDu;
  if (tlsOk && slotLive) {

    const uint32_t nl = s_821873E8_live.fetch_add(1) + 1;
    if (nl <= 8 || (nl % 500) == 0)
      MCLA_LOG_WARN("F358-821873E8-ALIVE #{} of {} hits r13={:08X} tlsTable={:08X} "
                    "slot12={:08X} lr={:08X}",
                    nl, n, ctx.r13.u32, tlsTable, slot12,
                    static_cast<uint32_t>(ctx.lr));

    __imp__sub_821873E8(ctx, base);
    return;
  }

  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("FIX-821873E8 #{} TLSDEAD r13={:08X} tlsTable={:08X} "
                  "slot12={:08X} lr={:08X} - host-complete alloc72 + chain init",
                  n, ctx.r13.u32, tlsTable, slot12,
                  static_cast<uint32_t>(ctx.lr));

  if (tlsOk && (slot12 == 0 || slot12 == 0xCDCDCDCDu)) {
    static std::mutex s_tlsChainMtx;
    static std::unordered_set<uint32_t> s_tlsChainDone;
    std::lock_guard<std::mutex> lk(s_tlsChainMtx);
    uint32_t cur = 0;
    (void)mem.ReadU32BE(tlsTable + 12, &cur);
    if ((cur == 0 || cur == 0xCDCDCDCDu) && s_tlsChainDone.find(tlsTable) == s_tlsChainDone.end()) {
      MCLA_LOG_WARN("FIX-821873E8 initializing TLS chain for tlsTable={:08X}", tlsTable);
      uint32_t allocatorObj = mem.Alloc(16, 16);
      uint32_t vtable = mem.Alloc(16, 16);
      if (allocatorObj != 0 && vtable != 0) {
        for (uint32_t o = 0; o < 16; o += 4) {
          (void)mem.WriteU32BE(vtable + o, 0);
          (void)mem.WriteU32BE(allocatorObj + o, 0);
        }
        (void)mem.WriteU32BE(vtable + 8, 0x82130528);
        (void)mem.WriteU32BE(allocatorObj + 0, vtable);
        (void)mem.WriteU32BE(tlsTable + 12, allocatorObj);
      }
      s_tlsChainDone.insert(tlsTable);
    }
  }

  uint32_t obj = mem.Alloc(72, 16);
  if (obj == 0) {
    ctx.r3.u64 = 0;
    return;
  }
  for (uint32_t off = 0; off < 72; off += 4)
    (void)mem.WriteU32BE(obj + off, 0);
  if (auto *initFn = mcla::kernel::g_memory.FindFunction(0x82188CF8u)) {
    PPCContext newCtx;
    newCtx.r1 = ctx.r1;
    newCtx.r13 = ctx.r13;
    newCtx.fpscr = ctx.fpscr;
    newCtx.r3.u64 = obj;
    mcla::boot::FaultContextScope initCtx(&newCtx, "tls-alloc72-init");
    initFn(newCtx, mcla::kernel::g_memory.base);
  }
  ctx.r3.u64 = obj;
  LogFabricatedShader("FIX-821873E8 HANDOFF", obj);
}

static bool MclaUnskip(const char *name) {
  const char *e = std::getenv("MCLA_UNSKIP");
  if (!e || !*e)
    return true;
  if (std::strcmp(e, "0") == 0 || std::strcmp(e, "none") == 0)
    return false;
  return std::strstr(e, name) || std::strstr(e, "all");
}
PPC_FUNC_IMPL(__imp__sub_82189438);
static std::atomic<uint32_t> s_82189438_hits{0};
PPC_FUNC(sub_82189438) {
  FN_FIRE("gpu_device:sub_82189438");
  const uint32_t n = s_82189438_hits.fetch_add(1) + 1;
  if (n <= 8 || (n % 500) == 0)
    MCLA_LOG_WARN("FIX-82189438 #{} lr={:08X} r3={:08X} r4={:08X} "
                  "enter ({})",
                  n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r4.u32,
                  MclaUnskip("82189438") ? "runs original" : "MITIGATION: returning 0, skipping wait");
  {
    auto &m7 = mcla::kernel::GuestMemoryHeap::Instance();
    char a[49] = {}, b[49] = {};
    unsigned char t[48] = {};
    if (m7.ReadBytes(ctx.r3.u32, t, 48)) for (int k = 0; k < 48 && t[k]; ++k) a[k] = (t[k] >= 32 && t[k] < 127) ? char(t[k]) : '?';
    if (m7.ReadBytes(ctx.r4.u32, t, 48)) for (int k = 0; k < 48 && t[k]; ++k) b[k] = (t[k] >= 32 && t[k] < 127) ? char(t[k]) : '?';
    MCLA_LOG_DEBUG("TEMP-C7-ENTER-82189438 #{} lr={:08X} r3={:08X}'{}' r4={:08X}'{}' r5={:08X}",
                   n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32, a, ctx.r4.u32, b, ctx.r5.u32);
  }
  if (MclaUnskip("82189438")) {
    __imp__sub_82189438(ctx, base);
    MCLA_LOG_DEBUG("UNSKIP-82189438 lr={:08X} ret={:08X}", static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
    return;
  }

  ctx.r3.u32 = 0;
  return;
}

PPC_FUNC(sub_82413588) {
  FN_FIRE("gpu_device:sub_82413588");

  const uint32_t outPtr = ctx.r8.u32;

  static std::atomic<bool> entryLogged{false};
  if (!entryLogged.exchange(true)) {
    MCLA_LOG_INFO("DEVICE: create entry hit (out={:08X})", outPtr);
  }

  __imp__sub_82413588(ctx, base);

  if (outPtr != 0) {
    uint32_t dev = 0;
    if (mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(outPtr, &dev) &&
        dev != 0) {
      mcla::gpu::OnDeviceCreated(dev);
      mcla::gpu::RedirectDefaultRenderStateSlots(dev);
      mcla::gpu::RedirectFirstRealRenderStateSlot(dev);
    } else {
      static std::atomic<bool> warned{false};
      if (!warned.exchange(true)) {
        MCLA_LOG_WARN("DEVICE: create produced no device (out={:08X})", outPtr);
      }
    }
  }
}

void HostRsRealPassthrough(PPCContext &__restrict ctx, uint8_t *base) {
  const uint32_t n = s_rsRealThunkHits.fetch_add(1) + 1;
  if (n <= 12 || (n % 500) == 0)
    MCLA_LOG_INFO("DEVICE: RS-real-thunk hit #{} r3={:08X} r4={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32);
  if (PPCFunc *orig =
          mcla::kernel::g_memory.FindFunction(mcla::gpu::kRealSlotOriginal))
    orig(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82411180);
static std::atomic<uint32_t> s_h11180{0};
static std::atomic<uint32_t> s_h11180done{0};
PPC_FUNC(sub_82411180) {
  FN_FIRE("gpu_device:sub_82411180");
  const uint32_t n = s_h11180.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  uint32_t mask = 0, subctx = 0, published4 = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev + 14900, &mask);
    if (mem.ReadU32BE(dev + 10896, &subctx) && subctx != 0)
      (void)mem.ReadU32BE(subctx + 4, &published4);
  }
  if (n <= 16 || (n % 2000) == 0)
    MCLA_LOG_INFO("HELPER-thunk sub_82411180 hit #{} r3={:08X} r4={:08X} "
                  "r5={:08X} msk={:X} sc={:X} wb4={:X}",
                  n, dev, ctx.r4.u32, ctx.r5.u32, mask, subctx, published4);
  __imp__sub_82411180(ctx, base);
  const uint32_t d = s_h11180done.fetch_add(1) + 1;
  if (n <= 16 || (n % 2000) == 0)
    MCLA_LOG_INFO("HELPER-thunk sub_82411180 RETURNED #{} (r3={:08X})", d,
                  ctx.r3.u32);
}

PPC_FUNC_IMPL(__imp__sub_82411618);
static std::atomic<uint32_t> s_h11618{0};
PPC_FUNC(sub_82411618) {
  FN_FIRE("gpu_device:sub_82411618");
  const uint32_t n = s_h11618.fetch_add(1) + 1;
  if (n <= 12 || (n % 2000) == 0)
    MCLA_LOG_INFO("HELPER-thunk sub_82411618 hit #{} r3={:08X}", n, ctx.r3.u32);
  __imp__sub_82411618(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82411CD0);
static std::atomic<uint32_t> s_h11CD0{0};
PPC_FUNC(sub_82411CD0) {
  FN_FIRE("gpu_device:sub_82411CD0");
  const uint32_t n = s_h11CD0.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t lr = ctx.lr;
  uint32_t putBefore = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev + 10908u, &putBefore);
  }
  if (n <= 16 || (n % 2000) == 0)
    MCLA_LOG_WARN("F595-PUTADV #{} dev={:08X} putBefore={} lr={:08X}", n, dev,
                  putBefore, lr);
  __imp__sub_82411CD0(ctx, base);
  if (n <= 16) {
    uint32_t putAfter = 0;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev + 10908u, &putAfter);
    MCLA_LOG_WARN("F595-PUTADV-RET #{} dev={:08X} putBefore={} putAfter={}", n,
                  dev, putBefore, putAfter);
  }
}

PPC_FUNC_IMPL(__imp__sub_82412588);
static std::atomic<uint32_t> s_h12588{0};

PPC_FUNC(sub_82412588) {
  FN_FIRE("gpu_device:sub_82412588");
  const uint32_t n = s_h12588.fetch_add(1) + 1;
  if (n <= 16 || (n % 2000) == 0)
    MCLA_LOG_WARN("F596-12588 #{} r3={:08X} lr={:08X}", n, ctx.r3.u32, ctx.lr);
  __imp__sub_82412588(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8242FEF8);
static std::atomic<uint32_t> s_h2FEF8{0};
PPC_FUNC(sub_8242FEF8) {
  FN_FIRE("gpu_device:sub_8242FEF8");
  const uint32_t n = s_h2FEF8.fetch_add(1) + 1;
  if (n <= 16 || (n % 2000) == 0)
    MCLA_LOG_WARN("F595-2FEF8 #{} r3={:08X} lr={:08X}", n, ctx.r3.u32, ctx.lr);
  __imp__sub_8242FEF8(ctx, base);
}

namespace {

constexpr uint32_t kPktCapMaxDwords = 256;
constexpr uint32_t kPktCapFullDumps = 16;
constexpr uint32_t kPktCapPendingMax = 64;

struct PendingWindow {
  uint32_t addr;
  uint32_t dwords;
  uint32_t flags;
  uint32_t alignBytes;
};
static std::mutex s_pendingMtx;
PendingWindow g_pending[kPktCapPendingMax] = {};
uint32_t g_pendingCount = 0;

struct PktCapStats {
  std::atomic<uint32_t> descriptors{0};
  std::atomic<uint32_t> dwords{0};
  std::atomic<uint32_t> clsDescBatch{0};
  std::atomic<uint32_t> clsIndirect{0};
  std::atomic<uint32_t> clsRawEnvelope{0};
  std::atomic<uint32_t> type0{0};
  std::atomic<uint32_t> type1{0};
  std::atomic<uint32_t> type2Nop{0};
  std::atomic<uint32_t> t3Nop{0};
  std::atomic<uint32_t> t3DrawIndx{0};
  std::atomic<uint32_t> t3DrawIndx2{0};
  std::atomic<uint32_t> t3ImLoad{0};
  std::atomic<uint32_t> t3SetConstant{0};
  std::atomic<uint32_t> t3LoadAluConst{0};
  std::atomic<uint32_t> t3MemWrite{0};
  std::atomic<uint32_t> t3EventWrite{0};
  std::atomic<uint32_t> t3Other{0};
  std::atomic<uint32_t> clampedWindow{0};
  std::atomic<uint32_t> midPacket{0};
  std::atomic<uint32_t> oddBytes{0};
};

PktCapStats g_pktCap;

std::atomic<uint32_t> g_submitDummy{0};
std::atomic<uint32_t> g_submitPlausible{0};

bool IsEventOpcode(uint32_t op) {
  return op == 0x46 || (op >= 0x58 && op <= 0x5b);
}

void ClassifyT3(uint32_t op) {
  switch (op) {
  case 0x10:
    ++g_pktCap.t3Nop;
    break;
  case 0x22:
    ++g_pktCap.t3DrawIndx;
    break;
  case 0x36:
    ++g_pktCap.t3DrawIndx2;
    break;
  case 0x27:
  case 0x2b:
    ++g_pktCap.t3ImLoad;
    break;
  case 0x2d:
    ++g_pktCap.t3SetConstant;
    break;
  case 0x2f:
    ++g_pktCap.t3LoadAluConst;
    break;
  case 0x3d:
    ++g_pktCap.t3MemWrite;
    break;
  default:
    if (IsEventOpcode(op))
      ++g_pktCap.t3EventWrite;
    else
      ++g_pktCap.t3Other;
    break;
  }
}

void ScanPackets(const uint32_t *w, uint32_t n) {

  uint32_t i = 0;
  while (i < n) {
    const uint32_t hdr = w[i];
    uint32_t next = i + 1;
    switch (hdr >> 30) {
    case 0:
      ++g_pktCap.type0;
      next = i + ((hdr >> 16) & 0x3FFFu) + 2;
      break;
    case 1:
      ++g_pktCap.type1;
      next = i + 3;
      break;
    case 2:
      ++g_pktCap.type2Nop;
      next = i + 1;
      break;
    default:
      ClassifyT3((hdr >> 8) & 0xFFu);
      next = i + ((hdr >> 16) & 0x3FFFu) + 2;
      break;
    }
    if (next > n) {
      ++g_pktCap.midPacket;
      return;
    }
    i = next;
  }
}

}

PPC_FUNC_IMPL(__imp__sub_82411640);
static std::atomic<uint32_t> s_h11640{0};

namespace {

void CaptureWindow(uint32_t n, uint32_t dev, const PendingWindow &pw) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  if (pw.dwords == 0)
    ++g_pktCap.oddBytes;

  uint64_t availDwords = pw.dwords;
  if (availDwords > kPktCapMaxDwords)
    availDwords = kPktCapMaxDwords;
  if (pw.addr == 0)
    return;
  const uint64_t vaRoomDwords = (uint64_t(0x100000000ull) - pw.addr) / 4u;
  if (vaRoomDwords < availDwords)
    availDwords = vaRoomDwords;

  const uint32_t wordCount = uint32_t(availDwords);
  if (wordCount < pw.dwords)
    ++g_pktCap.clampedWindow;

  uint32_t words[kPktCapMaxDwords] = {};
  bool readOk = wordCount > 0;
  static const bool s_bulk = [] { const char *e = std::getenv("MCLA_PKT_CAP_BULK"); return e && e[0] == '1'; }();
  if (readOk && s_bulk) {
    if (mem.ReadBytes(pw.addr, words, wordCount * 4u)) {
      for (uint32_t i = 0; i < wordCount; ++i) words[i] = __builtin_bswap32(words[i]);
    } else {
      readOk = false;
    }
  } else {
    for (uint32_t i = 0; i < wordCount; ++i)
      readOk &= mem.ReadU32BE(pw.addr + i * 4u, &words[i]);
  }

  if (!readOk) {
    static std::atomic<bool> readWarned{false};
    if (!readWarned.exchange(true))
      MCLA_LOG_WARN("PKT-CAP: window read failed dev={:08X} @ {:08X}", dev,
                    pw.addr);
    return;
  }

  ++g_pktCap.descriptors;
  g_pktCap.dwords.fetch_add(wordCount, std::memory_order_relaxed);

  mcla::gpu::CpConsumePushWindow(pw.addr + pw.dwords * 4u, pw.dwords);

  if ((pw.flags & 1u) != 0) {
    if (pw.alignBytes >= 32)
      ++g_pktCap.clsDescBatch;
    else
      ++g_pktCap.clsIndirect;
  } else if (pw.alignBytes >= 32) {
    ++g_pktCap.clsRawEnvelope;
  }
  ScanPackets(words, wordCount);

  if (n <= kPktCapFullDumps) {
    std::string hex;
    hex.reserve(wordCount * 9);
    for (uint32_t i = 0; i < wordCount; ++i)
      fmt::format_to(std::back_inserter(hex), "{:08X} ", words[i]);
    MCLA_LOG_INFO("PKT-CAP #{:04X}: dev={:08X} f={} a={} win={:08X} n={} | {}",
                  n, dev, pw.flags, pw.alignBytes, pw.addr, pw.dwords, hex);
  }
}

void LogSummary(uint32_t n) {
  MCLA_LOG_INFO(
      "PKT-CAP summary: desc={} dw={} descBatch={} indirect={} rawEnv={} "
      "t0={} t1={} t2nop={} t3nop={} draw_indx={} draw_indx2={} "
      "im_load={} set_const={} load_alu={} mem_write={} event_write={} "
      "other_t3={} clamped={} midpkt={} oddbytes={} "
      "submitPlausible={} submitDummy={}",
      g_pktCap.descriptors.load(), g_pktCap.dwords.load(),
      g_pktCap.clsDescBatch.load(), g_pktCap.clsIndirect.load(),
      g_pktCap.clsRawEnvelope.load(), g_pktCap.type0.load(),
      g_pktCap.type1.load(), g_pktCap.type2Nop.load(), g_pktCap.t3Nop.load(),
      g_pktCap.t3DrawIndx.load(), g_pktCap.t3DrawIndx2.load(),
      g_pktCap.t3ImLoad.load(), g_pktCap.t3SetConstant.load(),
      g_pktCap.t3LoadAluConst.load(), g_pktCap.t3MemWrite.load(),
      g_pktCap.t3EventWrite.load(), g_pktCap.t3Other.load(),
      g_pktCap.clampedWindow.load(), g_pktCap.midPacket.load(),
      g_pktCap.oddBytes.load(), g_submitPlausible.load(),
      g_submitDummy.load());
}

}

PPC_FUNC(sub_82411640) {
  FN_FIRE("gpu_device:sub_82411640");
  const uint32_t n = s_h11640.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t flags = ctx.r4.u32;
  const uint32_t slotAddr = ctx.r5.u32;
  const uint32_t alignBytes = ctx.r6.u32;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t requested = 0;
  const bool haveReq = mem.ReadU32BE(slotAddr, &requested);
  if (!haveReq) {
    static std::atomic<bool> slotWarned{false};
    if (!slotWarned.exchange(true))
      MCLA_LOG_WARN("PKT-CAP: size-slot read failed dev={:08X} @ {:08X}", dev,
                    slotAddr);
    __imp__sub_82411640(ctx, base);
    return;
  }

  __imp__sub_82411640(ctx, base);

  uint32_t consumed = 0;
  if (!mem.ReadU32BE(slotAddr, &consumed))
    return;

  const uint32_t window = ctx.r3.u32;

  {
    std::lock_guard<std::mutex> lock(s_pendingMtx);
    for (uint32_t i = 0; i < g_pendingCount; ++i)
      CaptureWindow(n, dev, g_pending[i]);
    g_pendingCount = 0;

    if (window != 0 && consumed != 0 && g_pendingCount < kPktCapPendingMax) {
      g_pending[g_pendingCount].addr = window;
      g_pending[g_pendingCount].dwords = consumed / 4u;
      g_pending[g_pendingCount].flags = flags;
      g_pending[g_pendingCount].alignBytes = alignBytes;
      ++g_pendingCount;
    }
  }

  if (n <= 16 || (n % 5000) == 0)
    MCLA_LOG_INFO("HELPER-thunk sub_82411640 hit #{} dev={:08X} f={} req={}", n,
                  dev, flags, requested);

  if (n <= 32 || (n % 100) == 0) {
    {
      std::lock_guard<std::mutex> lock(s_pendingMtx);
      for (uint32_t i = 0; i < g_pendingCount; ++i)
        CaptureWindow(n, dev, g_pending[i]);
      g_pendingCount = 0;
    }
    LogSummary(n);
  }
}

struct CapturedDrawV1 {
  uint32_t primTypeFlags;
  uint32_t vbDesc[2][4];
  uint32_t ibDesc[4];
  uint32_t ibBase;
  uint32_t ibCounts;
  uint32_t indexWidthBits;
  uint32_t dirtyMask[6];
  static constexpr uint32_t kShadowDwords = 437;
  uint32_t shadow[kShadowDwords];
  uint32_t seq;
};

static CapturedDrawV1 g_lastDraw{};
static std::atomic<uint32_t> g_capturedDrawCount{0};

static uint32_t DecodeIndexedCount(uint32_t packedCounts,
                                   uint32_t indexWidthBits,
                                   uint32_t tilingFlags) {
  const uint32_t widthAdjust = ((indexWidthBits >> 31) & 0x1u) * 2u + 1u;
  if ((tilingFlags & 0x600u) == 0x400u)
    return (packedCounts & 0x7FFu) + widthAdjust;
  return (packedCounts & 0x1FFFu) + widthAdjust;
}

const CapturedDrawV1 *mcla_gpu_GetLastCapturedDraw(uint32_t *outTotal);

const CapturedDrawV1 *mcla_gpu_GetLastCapturedDraw(uint32_t *outTotal) {
  if (outTotal) {
    *outTotal = g_capturedDrawCount.load(std::memory_order_relaxed);
  }
  return &g_lastDraw;
}

PPC_FUNC_IMPL(__imp__sub_82420BA8);
static std::atomic<uint32_t> s_h20BA8{0};
struct MclaResolveShadowCapture {
  bool active = false;
  uint32_t dev = 0;
  uint32_t copyControl = 0;
  uint32_t copyDestInfo = 0;
};
static thread_local MclaResolveShadowCapture *t_resolveCapPtr = nullptr;

PPC_FUNC(sub_82420BA8) {
  FN_FIRE("gpu_device:sub_82420BA8");

  mcla::renderer::RecordDrawBuild();
  const uint32_t dev = ctx.r3.u32;
  static const bool s_captureDrawDetails = []() {
    const char *e = std::getenv("MCLA_CAPTURE_DRAW");
    return e && e[0] == '1';
  }();
  if (s_captureDrawDetails) {
  const uint32_t n = s_h20BA8.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const bool devOk = dev != 0 && mem.IsValid(dev + 0x2FA0, 4);
  if (devOk) {
    const uint32_t r5 = ctx.r5.u32, r6 = ctx.r6.u32, r7 = ctx.r7.u32;
    const bool vb0Ok = mem.IsValid(r5, 16);
    const bool vb1Ok = mem.IsValid(r7, 16);
    const bool ibOk = mem.IsValid(r6, 0x2C);
    CapturedDrawV1 cap{};
    cap.primTypeFlags = ctx.r4.u32;
    if (vb0Ok && vb1Ok && ibOk) {
      for (uint32_t i = 0; i < 4; ++i) {
        (void)mem.ReadU32BE(r5 + i * 4, &cap.vbDesc[0][i]);
        (void)mem.ReadU32BE(r7 + i * 4, &cap.vbDesc[1][i]);
        (void)mem.ReadU32BE(r6 + i * 4, &cap.ibDesc[i]);
      }
      (void)mem.ReadU32BE(r6 + 0x20, &cap.ibBase);
      (void)mem.ReadU32BE(r6 + 0x24, &cap.ibCounts);
      (void)mem.ReadU32BE(r6 + 0x28, &cap.indexWidthBits);
    }
    for (uint32_t w = 0; w < 6; ++w) {
      (void)mem.ReadU32BE(dev + 0x10 + w * 4, &cap.dirtyMask[w]);
    }
    for (uint32_t d = 0; d < CapturedDrawV1::kShadowDwords; ++d) {
      (void)mem.ReadU32BE(dev + 0x28CC + d * 4, &cap.shadow[d]);
    }
    cap.seq = n;

    {
      std::lock_guard<std::mutex> lock(g_drawMutex);
      g_lastDraw = cap;
    }
    const uint32_t total = g_capturedDrawCount.fetch_add(1) + 1;
    if (total == 1 || (total % 500) == 0) {
      MCLA_LOG_INFO(
          "P4'-CAPTURE draw #{} prim={:08X} ibBase={:08X} ibCnt={:08X} "
          "dirty={:08X}{:08X}",
          total, cap.primTypeFlags, cap.ibBase, cap.ibCounts, cap.dirtyMask[1],
          cap.dirtyMask[0]);
    }
  }
  if (n <= 12 || (n % 1000) == 0) {
    uint32_t r5w0 = 0, r5w1 = 0, r5w2 = 0, r5w3 = 0;
    uint32_t r6w0 = 0, r6w1 = 0, r6w2 = 0, r6w3 = 0;
    if (ctx.r5.u32 != 0 && mem.IsValid(ctx.r5.u32, 16)) {
      (void)mem.ReadU32BE(ctx.r5.u32 + 0, &r5w0);
      (void)mem.ReadU32BE(ctx.r5.u32 + 4, &r5w1);
      (void)mem.ReadU32BE(ctx.r5.u32 + 8, &r5w2);
      (void)mem.ReadU32BE(ctx.r5.u32 + 12, &r5w3);
    }
    if (ctx.r6.u32 != 0 && mem.IsValid(ctx.r6.u32, 16)) {
      (void)mem.ReadU32BE(ctx.r6.u32 + 0, &r6w0);
      (void)mem.ReadU32BE(ctx.r6.u32 + 4, &r6w1);
      (void)mem.ReadU32BE(ctx.r6.u32 + 8, &r6w2);
      (void)mem.ReadU32BE(ctx.r6.u32 + 12, &r6w3);
    }
    uint32_t streamCount = 0, vb0base = 0, vb0stride = 0, vb0size = 0;
    if (dev != 0 && mem.IsValid(dev + 12748, 16)) {
      (void)mem.ReadU32BE(dev + 12748, &streamCount);
      (void)mem.ReadU32BE(dev + 12756, &vb0base);
      (void)mem.ReadU32BE(dev + 12760, &vb0stride);
      (void)mem.ReadU32BE(dev + 12764, &vb0size);
    }
    MCLA_LOG_INFO("SUBMIT-census sub_82420BA8 #{} dev={:08X} flags={:X} lr={:08X} "
                  "streams={} vb0=[{:08X},{:08X},{:08X}] "
                  "r5={:08X} [{:08X} {:08X} {:08X} {:08X}] "
                  "r6={:08X} [{:08X} {:08X} {:08X} {:08X}] "
                  "r7={:08X} r8={:08X} r9={:08X} r10={:08X} "
                  "plausible={} dummy={}",
                  n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr),
                  streamCount, vb0base, vb0stride, vb0size,
                  ctx.r5.u32, r5w0, r5w1, r5w2, r5w3,
                  ctx.r6.u32, r6w0, r6w1, r6w2, r6w3, ctx.r7.u32, ctx.r8.u32,
                  ctx.r9.u32, ctx.r10.u32,
                  g_submitPlausible.load(), g_submitDummy.load());
  }

  {
    mcla::native::DrawIndexedCommand dic{};
    dic.primitiveTopology = ctx.r4.u32 & 7u;
    if (ctx.r5.u32 != 0 && mem.IsValid(ctx.r5.u32, 16)) {
      (void)mem.ReadU32BE(ctx.r5.u32 + 0, &dic.vbAddr);
      (void)mem.ReadU32BE(ctx.r5.u32 + 4, &dic.vbStride);
      (void)mem.ReadU32BE(ctx.r5.u32 + 8, &dic.vbSize);
    }
    if (ctx.r6.u32 != 0 && mem.IsValid(ctx.r6.u32, 0x34)) {
      (void)mem.ReadU32BE(ctx.r6.u32 + 0, &dic.ibAddr);
      (void)mem.ReadU32BE(ctx.r6.u32 + 4, &dic.ibSize);
      (void)mem.ReadU32BE(ctx.r6.u32 + 8, &dic.ibFormat);
    }
    if (ctx.r6.u32 != 0 && mem.IsValid(ctx.r6.u32 + 0x24, 4)) {
      uint32_t ibCntRaw = 0;
      uint32_t ibWidthRaw = 0;
      uint32_t ibTilingRaw = 0;
      (void)mem.ReadU32BE(ctx.r6.u32 + 0x24, &ibCntRaw);
      (void)mem.ReadU32BE(ctx.r6.u32 + 0x28, &ibWidthRaw);
      (void)mem.ReadU32BE(ctx.r6.u32 + 0x30, &ibTilingRaw);
      dic.indexCount = DecodeIndexedCount(ibCntRaw, ibWidthRaw, ibTilingRaw);
      dic.startIndexLocation = 0;
      dic.baseVertexLocation = 0;
    }

    if (dev != 0 && mem.IsValid(dev + 0x3188, 4)) {
      (void)mem.ReadU32BE(dev + 0x3184, &dic.vsProgram);
      (void)mem.ReadU32BE(dev + 0x3188, &dic.psProgram);
    }

    const bool plausible = dic.vbAddr >= 0x10000u && dic.vbSize != 0 &&
                           dic.vbStride != 0 && dic.ibAddr >= 0x10000u &&
                           dic.ibSize != 0 && dic.indexCount != 0;
    if (plausible) {
      const uint32_t pl = g_submitPlausible.fetch_add(1) + 1;
      if (pl <= 8 || (pl % 200) == 0)
        MCLA_LOG_INFO("DRAW-GATE plausible #{} vb={:08X} ib={:08X} cnt={}", pl,
                      dic.vbAddr, dic.ibAddr, dic.indexCount);
    } else {
      const uint32_t du = g_submitDummy.fetch_add(1) + 1;
      if (du <= 8 || (du % 500) == 0)
        MCLA_LOG_INFO("DRAW-GATE dummy #{} vb={:08X}/{:X} ib={:08X}/{:X} "
                      "stride={} cnt={}",
                      du, dic.vbAddr, dic.vbSize, dic.ibAddr, dic.ibSize,
                      dic.vbStride, dic.indexCount);
    }
  }
  }

  if (dev != 0) {
    mcla::native::GetDrawAccumulator()->OnDrawBuild(
        reinterpret_cast<::MclaGpuContext*>(base + dev), ctx);
  }

  const uint32_t resFlags = ctx.r4.u32, resRect = ctx.r5.u32, resPoint = ctx.r7.u32;
  const uint32_t resDev = ctx.r3.u32;
  MclaResolveShadowCapture cap{true, resDev, 0u, 0u};
  t_resolveCapPtr = &cap;
  __imp__sub_82420BA8(ctx, base);
  t_resolveCapPtr = nullptr;

  auto &rmem = mcla::kernel::GuestMemoryHeap::Instance();
  bool restoredCtl = false, restoredInfo = false;
  if (cap.copyControl != 0u) {
    uint32_t cur = 0;
    if (rmem.ReadU32BE(resDev + 10776u, &cur) && cur == 0u)
      restoredCtl = rmem.WriteU32BE(resDev + 10776u, cap.copyControl);
  }
  if (cap.copyDestInfo != 0u) {
    uint32_t cur = 0;
    if (rmem.ReadU32BE(resDev + 10788u, &cur) && cur == 0u)
      restoredInfo = rmem.WriteU32BE(resDev + 10788u, cap.copyDestInfo);
  }
  mcla::gnh::OnResolve(resDev, resFlags, resRect, resPoint);
  if (restoredCtl)
    (void)rmem.WriteU32BE(resDev + 10776u, 0u);
  if (restoredInfo)
    (void)rmem.WriteU32BE(resDev + 10788u, 0u);
}

PPC_FUNC_IMPL(__imp__sub_8241BE78);
static std::atomic<uint32_t> s_h41BE78{0};
PPC_FUNC(sub_8241BE78) {
  FN_FIRE("gpu_device:sub_8241BE78");
  const uint32_t n = s_h41BE78.fetch_add(1) + 1;
  if (n <= 16 || (n % 200) == 0) {
    MCLA_LOG_INFO("SETSTREAMS-census sub_8241BE78 #{} dev={:08X} count={:08X} "
                  "vbArray={:08X} extra={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8241BE78(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8241C308);
static std::atomic<uint32_t> s_h41C308{0};
PPC_FUNC(sub_8241C308) {
  FN_FIRE("gpu_device:sub_8241C308");
  const uint32_t n = s_h41C308.fetch_add(1) + 1;
  if (n <= 16 || (n % 200) == 0) {
    MCLA_LOG_INFO("DRAWWRAP-census sub_8241C308 #{} dev={:08X} flags={:08X} "
                  "r5={:08X} r6={:08X} r7={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  ctx.r7.u32, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8241C308(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8217A470);
static std::atomic<uint32_t> s_h17A470{0};
PPC_FUNC(sub_8217A470) {
  FN_FIRE("gpu_device:sub_8217A470");
  const uint32_t n = s_h17A470.fetch_add(1) + 1;
  if (n <= 16 || (n % 200) == 0) {
    MCLA_LOG_INFO("SETSTREAMS-CALLER sub_8217A470 #{} r3={:08X} r4={:08X} "
                  "r5={:08X} r6={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8217A470(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82227428);
static std::atomic<uint32_t> s_h227428{0};
PPC_FUNC(sub_82227428) {
  FN_FIRE("gpu_device:sub_82227428");
  const uint32_t n = s_h227428.fetch_add(1) + 1;
  if (n <= 32 || (n % 200) == 0) {
    MCLA_LOG_INFO("DRAWDISP-census sub_82227428 #{} r3={:08X} r4={:08X} "
                  "r5={:08X} r6={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_82227428(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82178F38);
static std::atomic<uint32_t> s_h178F38{0};
PPC_FUNC(sub_82178F38) {
  FN_FIRE("gpu_device:sub_82178F38");
  __imp__sub_82178F38(ctx, base);
  const uint32_t n = s_h178F38.fetch_add(1) + 1;
  if (n <= 16 || (n % 200) == 0) {
    MCLA_LOG_INFO("LOADGATE-census sub_82178F38 #{} ret={} lr={:08X}",
                  n, ctx.r3.s32, static_cast<uint32_t>(ctx.lr));
  }
}

PPC_FUNC_IMPL(__imp__sub_82180A30);
static std::atomic<uint32_t> s_h180A30{0};

PPC_FUNC_IMPL(__imp__sub_821854C8);
static void MclaBootstrapGlobaltexNames(uint8_t *base) {
  if (!kHostGlobaltexNameInjection)
    return;
  static std::atomic<bool> s_done{false};
  if (s_done.exchange(true))
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t noneObj = 0;
  (void)mem.ReadU32BE(0x82839CF0, &noneObj);
  if (noneObj == 0) {
    MCLA_LOG_WARN("GLOBTEX-BOOT skipped: none object not ready");
    return;
  }
  const char *paths[] = {
      "build/game_data/xarchive_cache/textures/global/cars/globaltex.list",
      "build/game_data/xarchive_cache/textures/global/city/globaltex.list",
  };
  int inserted = 0;
  for (const char *path : paths) {
    std::ifstream in(path);
    if (!in)
      continue;
    std::string line;
    while (std::getline(in, line)) {

      const auto sp = line.find_first_of(" \t\r");
      std::string name = (sp == std::string::npos) ? line : line.substr(0, sp);
      while (!name.empty() && (name.back() == '\r' || name.back() == '\n'))
        name.pop_back();
      if (name.empty() || name[0] == '#')
        continue;
      const uint32_t nameAddr =
          mem.Alloc(static_cast<size_t>(name.size()) + 1, 16);
      if (nameAddr == 0)
        continue;
      (void)mem.WriteBytes(nameAddr, name.c_str(),
                           static_cast<uint32_t>(name.size()) + 1);
      PPCContext tmp = MclaSyntheticGuestCtx(mem);
      tmp.r3.u32 = noneObj;
      tmp.r4.u32 = nameAddr;

      if (tmp.r1.u32 != 0)
        __imp__sub_821854C8(tmp, base);
      ++inserted;
    }
  }
  MCLA_LOG_INFO("GLOBTEX-BOOT inserted={} noneObj={:08X} (file-cache; served "
                "bodies follow via GLOBTEX-SERVE)",
                inserted, noneObj);

  MclaBootstrapGlobaltexFromServed(base);
}

PPC_FUNC(sub_82180A30) {
  FN_FIRE("gpu_device:sub_82180A30");
  const uint32_t n = s_h180A30.fetch_add(1) + 1;
  MCLA_LOG_INFO("TEXINIT-census sub_82180A30 #{} lr={:08X}",
                n, static_cast<uint32_t>(ctx.lr));
  __imp__sub_82180A30(ctx, base);
  if (n == 1)
    MclaBootstrapGlobaltexNames(base);
}

PPC_FUNC_IMPL(__imp__sub_82177248);
static std::atomic<uint32_t> s_h177248{0};
PPC_FUNC(sub_82177248) {
  FN_FIRE("gpu_device:sub_82177248");
  const uint32_t n = s_h177248.fetch_add(1) + 1;
  MCLA_LOG_INFO("TEXINIT-CALLER sub_82177248 #{} lr={:08X}",
                n, static_cast<uint32_t>(ctx.lr));
  __imp__sub_82177248(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82177948);
static std::atomic<uint32_t> s_h177948{0};
PPC_FUNC(sub_82177948) {
  FN_FIRE("gpu_device:sub_82177948");
  const uint32_t n = s_h177948.fetch_add(1) + 1;
  MCLA_LOG_INFO("GFXINIT-census sub_82177948 #{} lr={:08X}",
                n, static_cast<uint32_t>(ctx.lr));
  __imp__sub_82177948(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82189138);
static std::atomic<uint32_t> s_h189138{0};
PPC_FUNC(sub_82189138) {
  FN_FIRE("gpu_device:sub_82189138");
  const uint32_t n = s_h189138.fetch_add(1) + 1;
  const uint32_t name = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  __imp__sub_82189138(ctx, base);

  const int32_t result = static_cast<int32_t>(ctx.r3.s32);

  if (result == -1 || n <= 32 || (n % 50) == 0) {
    char nameStr[80] = {0};
    if (name != 0 && name >= 0x82000000 && name < 0x82AD3000) {
      const char *p =
          static_cast<const char *>(mcla::kernel::MmGetHostAddress(name));
      if (p) {
        for (int i = 0; i < 79 && p[i]; ++i)
          nameStr[i] = (p[i] >= 32 && p[i] < 127) ? p[i] : '.';
      }
    }
    if (result == -1) {
      MCLA_LOG_WARN("DICTLOOKUP-MISS #{} name='{}' ({:08X}) lr={:08X}",
                    n, nameStr, name, lr);
    } else {
      MCLA_LOG_INFO("DICTLOOKUP-OK #{} name='{}' ({:08X}) slot={} lr={:08X}",
                    n, nameStr, name, result, lr);
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_8218B000);
static std::atomic<uint32_t> s_h18B000{0};
PPC_FUNC(sub_8218B000) {
  FN_FIRE("gpu_device:sub_8218B000");
  const uint32_t n = s_h18B000.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;

  if (n <= 16 || (n % 50) == 0) {
    MCLA_LOG_INFO("TEXDICT-CALLER sub_8218B000 #{} r3={:08X} r4={:08X} lr={:08X}",
                  n, obj, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8218B000(ctx, base);
  if (n <= 12) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t w[8] = {};
    if (obj != 0 && mem.IsValid(obj, 32)) {
      for (int i = 0; i < 8; ++i)
        (void)mem.ReadU32BE(obj + i * 4, &w[i]);
    }
    MCLA_LOG_INFO("TEXDICT-OBJ #{} @{:08X} [{:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X}]",
                  n, obj, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  }
}

PPC_FUNC_IMPL(__imp__sub_821FB1C8);
static std::atomic<uint32_t> s_h1FB1C8{0};
extern "C" void __imp__sub_821FB1C8(PPCContext &, uint8_t *); PPC_FUNC(sub_821FB1C8) { if (MclaPureVa(0x821FB1C8u)) { MclaPureCall(0x821FB1C8u, __imp__sub_821FB1C8, ctx, base); return; }
  const uint32_t n = s_h1FB1C8.fetch_add(1) + 1;
  if (n <= 16 || (n % 50) == 0) {
    MCLA_LOG_INFO("TEXINSERT-CALLER sub_821FB1C8 #{} r3={:08X} r4={:08X} "
                  "r5={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821FB1C8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82185648);
static std::atomic<uint32_t> s_h185648{0};
PPC_FUNC(sub_82185648) {
  FN_FIRE("gpu_device:sub_82185648");
  const uint32_t n = s_h185648.fetch_add(1) + 1;
  if (n <= 8) {
    MCLA_LOG_INFO("TEXLOAD-census sub_82185648 #{} r3={:08X} r4={:08X} "
                  "r5={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_82185648(ctx, base);
}

static constexpr uint32_t kCadHead = 32;
static constexpr uint64_t kXmemStride = 1ull << 18;
static constexpr uint64_t kInflateStride = 1ull << 18;
static constexpr uint64_t kOpenCensusStride = 1ull << 18;

PPC_FUNC_IMPL(__imp__sub_8244FF20);
static std::atomic<uint32_t> s_h44FF20{0};
extern "C" void __imp__sub_8244FF20(PPCContext &, uint8_t *); PPC_FUNC(sub_8244FF20) { if (MclaPureVa(0x8244FF20u)) { MclaPureCall(0x8244FF20u, __imp__sub_8244FF20, ctx, base); return; }
  const uint32_t n = s_h44FF20.fetch_add(1) + 1;
  const uint32_t ctxp = ctx.r3.u32;
  const uint32_t dest = ctx.r4.u32;
  const uint32_t destSz = ctx.r5.u32;
  const uint32_t src = ctx.r6.u32;
  const uint32_t srcSz = ctx.r7.u32;

  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  auto &xmemMem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t realDestSz = 0, realSrcSz = 0;
  if (destSz)
    (void)xmemMem.ReadU32BE(destSz, &realDestSz);
  if (srcSz)
    (void)xmemMem.ReadU32BE(srcSz, &realSrcSz);

  if (n <= 12 && src != 0u && realSrcSz >= 16u && xmemMem.IsValid(src, 16u)) {
    uint32_t sh[4] = {0};
    for (int i = 0; i < 4; ++i)
      (void)xmemMem.ReadU32BE(src + i * 4u, &sh[i]);
    MCLA_LOG_WARN("XMEM-SRCHEAD #{} src={:08X} srcSz={} head=[{:08X} {:08X} "
                  "{:08X} {:08X}]",
                  n, src, realSrcSz, sh[0], sh[1], sh[2], sh[3]);
  }

  auto peekW = [&xmemMem](uint32_t a) {
    uint32_t v = 0;
    if (a != 0u && xmemMem.IsValid(a, 4))
      (void)xmemMem.ReadU32BE(a, &v);
    return v;
  };
  struct CtxSnap {
    uint32_t codec, frames, produced, leftover, cursor, hdrpos, latch, stagbase,
        stagpos, lastsrc, lastdst;
  };
  auto snapCtx = [&peekW, ctxp]() {
    return CtxSnap{peekW(ctxp + 4u),      peekW(ctxp + 11992u),
                   peekW(ctxp + 11044u),  peekW(ctxp + 12292u),
                   peekW(ctxp + 12296u),  peekW(ctxp + 12300u),
                   peekW(ctxp + 12304u),  peekW(ctxp + 12284u),
                   peekW(ctxp + 12288u),  peekW(ctxp + 11032u),
                   peekW(ctxp + 11040u)};
  };
  const CtxSnap pre = snapCtx();
  __imp__sub_8244FF20(ctx, base);
  const uint32_t ret = ctx.r3.u32;
  uint32_t outDestSz = 0, outSrcSz = 0;
  if (destSz)
    (void)xmemMem.ReadU32BE(destSz, &outDestSz);
  if (srcSz)
    (void)xmemMem.ReadU32BE(srcSz, &outSrcSz);

  const uint32_t destPkg = PeekPackageForDest(dest);
  const bool uiDest = IsUiXsfPkg(destPkg) || dest == 0xB7B01000u ||
                      dest == 0xB7AC1000u || dest == 0xB7441000u ||
                      dest == 0xB74E1000u;

  static std::mutex s_uiCntMtx;
  static std::unordered_map<uint32_t, uint32_t> s_uiCnt;
  bool uiLogged = false;
  {
    std::lock_guard<std::mutex> clk(s_uiCntMtx);
    uiLogged = uiDest && s_uiCnt[dest]++ < 8u;
  }
  if (static const bool s_io = std::getenv("MCLA_IOTRACE") != nullptr; s_io) {
    uint32_t w0 = 0, s0 = 0;
    if (outDestSz && xmemMem.IsValid(dest, 4)) (void)xmemMem.ReadU32BE(dest, &w0);
    if (src && xmemMem.IsValid(src, 4)) (void)xmemMem.ReadU32BE(src, &s0);
    MCLA_LOG_ERROR("IOTRACE xmem #{} ctx={:08X} dest={:08X} in={} out={} src={:08X} srcin={} srcused={} ret={:08X} srcw0={:08X} destw0={:08X} lr={:08X}",
                   n, ctxp, dest, realDestSz, outDestSz, src, realSrcSz, outSrcSz, ret, s0, w0, lr);
  }
  if (n <= 24 || uiLogged)
    MCLA_LOG_WARN("XMEM-SZPTR #{} dest={:08X} *destSz(in)={} *srcSz(in)={} "
                  "src={:08X} *destSz(out)={} *srcSz(out)={} ret={:08X} "
                  "lr={:08X}",
                  n, dest, realDestSz, realSrcSz, src, outDestSz, outSrcSz, ret,
                  lr);

  {
    static std::mutex s_f517Mtx;
    static std::unordered_map<uint32_t, uint32_t> s_f517Cnt;
    bool f517Logged = false;
    {
      std::lock_guard<std::mutex> clk(s_f517Mtx);
      f517Logged = dest >= 0xA0000000u && dest < 0xE0000000u &&
                   s_f517Cnt[dest]++ < 2u;
    }
    if (f517Logged) {
      uint8_t probe[16] = {0};
      auto &dm = mcla::kernel::GuestMemoryHeap::Instance();
      const bool have = dm.ReadBytes(dest, probe, 16u);
      const uint32_t cand[] = {0x64CB0000u, 0x64980000u, 0x64CA3000u, 0x6496F000u};
      uint32_t foundPkg = 0, foundAt = 0xFFFFFFFFu, refSize = 0;
      uint32_t sameAsDestPkg = 0;
      for (const uint32_t rp : cand) {
        const std::vector<uint8_t> &refb = MclaUiXsfGolden(rp);
        if (refb.size() < 16u)
          continue;
        const uint8_t *base = refb.data();
        const uint8_t *end = base + refb.size() - 15u;
        const uint8_t *p = base;
        while (p < end) {
          const void *hit = std::memchr(p, probe[0],
                                        static_cast<size_t>(end - p) + 15u);
          if (hit == nullptr)
            break;
          const uint8_t *hp = static_cast<const uint8_t *>(hit);
          if (hp >= end)
            break;
          if (std::memcmp(hp, probe, 16u) == 0) {
            foundPkg = rp;
            foundAt = static_cast<uint32_t>(hp - base);
            refSize = static_cast<uint32_t>(refb.size());
            break;
          }
          p = hp + 1u;
        }
        if (foundPkg != 0u)
          break;
      }
      if (!have) {
        foundPkg = 0u;
        foundAt = 0xFFFFFFFFu;
      }
      if (destPkg != 0u && foundPkg == destPkg)
        sameAsDestPkg = 1u;
      MCLA_LOG_WARN("F517-GUESTOUT dest={:08X} destPkg={:08X} src={:08X} "
                    "*destSz(in)={} *destSz(out)={} ret={:08X} probe={:02X}{:02X}"
                    "{:02X}{:02X} found_pkg={:08X}@{:X} (refsize={}) {}",
                    dest, destPkg, src, realDestSz, outDestSz, ret, probe[0], probe[1],
                    probe[2], probe[3], foundPkg, foundAt, refSize,
                    foundPkg == 0u
                      ? "NONE-OF-FOUR"
                      : (sameAsDestPkg ? "OWN-CONTAINER" : "WRONG-CONTAINER"));
    }
  }

  if (n <= 24 || uiLogged) {
    const CtxSnap post = snapCtx();

    MCLA_LOG_WARN(
        "XMEM-CTX #{} ctx={:08X} codec={} dest={:08X} pkg={:08X} "
        "frames {}->{} ctxprod {}->{} leftover {}->{} w12296={:08X} "
        "w12300 {}->{} latch {}->{} stagbase={:08X} stagpos={}->{} "
        "lastsrc={:08X} lastdst={:08X}",
        n, ctxp, post.codec, dest, destPkg, pre.frames, post.frames,
        pre.produced, post.produced, pre.leftover, post.leftover, post.cursor,
        pre.hdrpos, post.hdrpos, pre.latch, post.latch, post.stagbase,
        pre.stagpos, post.stagpos, post.lastsrc, post.lastdst);
  }

  if (uiDest && ret == 0) {
    static std::unordered_set<uint32_t> s_dumpedUi;
    if (s_dumpedUi.size() < 8 && s_dumpedUi.insert(dest).second) {
      uint32_t w[8] = {0};
      for (int i = 0; i < 8; ++i)
        if (xmemMem.IsValid(dest + i * 4, 4))
          (void)xmemMem.ReadU32BE(dest + i * 4, &w[i]);

      uint32_t valid = 0;
      for (uint32_t off = 0; off + 4 <= 0x200000u; off += 4) {
        uint32_t word = 0;
        if (!xmemMem.IsValid(dest + off, 4) ||
            !xmemMem.ReadU32BE(dest + off, &word))
          break;
        if (word == 0xCDCDCDCDu || word == 0u)
          break;
        valid = off + 4;
      }
      uint32_t nzwords = 0, runs = 0;
      bool inRun = false;
      for (uint32_t off = 0; off + 4 <= 0x1000u; off += 4) {
        uint32_t word = 0;
        if (!xmemMem.IsValid(dest + off, 4) ||
            !xmemMem.ReadU32BE(dest + off, &word))
          break;
        const bool nz = word != 0xCDCDCDCDu && word != 0u;
        if (nz) {
          ++nzwords;
          if (!inRun) {
            ++runs;
            inRun = true;
          }
        } else {
          inRun = false;
        }
      }
      MCLA_LOG_WARN("XMEM-UIHEAD #{} dest={:08X} pkg={:08X} validbytes={} "
                    "nzwords={} runs={} words=[{:08X} "
                    "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                    n, dest, destPkg, valid, nzwords, runs, w[0], w[1], w[2],
                    w[3], w[4], w[5], w[6],
                    w[7]);
    }
  }
  {
    static std::mutex s_t413n2Mtx;
    static std::unordered_set<uint64_t> s_seen;
    const uint64_t key =
        (static_cast<uint64_t>(src >> 16) << 32) | srcSz;
    std::lock_guard<std::mutex> lk(s_t413n2Mtx);
    if (s_seen.size() < 64 && s_seen.insert(key).second)

      MCLA_LOG_WARN("T413N2-XMEM #{} src={:08X} srcSzPtr={:08X} srcLen={} dest={:08X} "
                    "destSzPtr={:08X} destLen={} ret={:08X} lr={:08X}",
                    n, src, srcSz, realSrcSz, dest, destSz, realDestSz, ret, lr);
  }

  static std::atomic<uint64_t> s_xmemRows{0};
  const bool xmemRow = (n <= kCadHead) || ((n % kXmemStride) == 0);
  const bool xmemSummary = ((n & (n - 1)) == 0);
  if (xmemRow) {
    s_xmemRows.fetch_add(1, std::memory_order_relaxed);
    MCLA_LOG_INFO("XMEM #{} ctx={:08X} dest={:08X} destLen={} src={:08X} "
                  "srcLen={} ret={:08X} lr={:08X}",
                  n, ctxp, dest, realDestSz, src, realSrcSz, ret,
                  static_cast<uint32_t>(ctx.lr));
  }
  if (xmemSummary)

    MCLA_LOG_INFO("XMEM-SUMMARY total={} rows={} head={} stride={} cadence=pow2 "
                  "note=exact-total-unaltered-row-format",
                  n, s_xmemRows.load(std::memory_order_relaxed), kCadHead,
                  kXmemStride);
  if (n <= 6 && ret == 0 && dest != 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t head = 0;
    if (mem.IsValid(dest, 4))
      (void)mem.ReadU32BE(dest, &head);
    MCLA_LOG_INFO("XMEM-OUT #{} dest={:08X} head={:08X}", n, dest, head);
  }
}

PPC_FUNC_IMPL(__imp__sub_82216B98);
static std::atomic<uint32_t> s_h216B98{0};
PPC_FUNC(sub_82216B98) {
  FN_FIRE("gpu_device:sub_82216B98");
  const uint32_t n = s_h216B98.fetch_add(1) + 1;
  MCLA_LOG_INFO("STREAMTEX-LOADER sub_82216B98 #{} lr={:08X}",
                n, static_cast<uint32_t>(ctx.lr));
  __imp__sub_82216B98(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821FD6B0);
static std::atomic<uint32_t> s_h1FD6B0{0};
extern "C" void __imp__sub_821FD6B0(PPCContext &, uint8_t *); PPC_FUNC(sub_821FD6B0) { if (MclaPureVa(0x821FD6B0u)) { MclaPureCall(0x821FD6B0u, __imp__sub_821FD6B0, ctx, base); return; }
  const uint32_t n = s_h1FD6B0.fetch_add(1) + 1;
  if (n <= 16 || (n % 50) == 0) {
    MCLA_LOG_INFO("STREAMTEX-census sub_821FD6B0 #{} r3={:08X} r4={:08X} "
                  "r5={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821FD6B0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821FD640);
static std::atomic<uint32_t> s_h1FD640{0};
extern "C" void __imp__sub_821FD640(PPCContext &, uint8_t *); PPC_FUNC(sub_821FD640) { if (MclaPureVa(0x821FD640u)) { MclaPureCall(0x821FD640u, __imp__sub_821FD640, ctx, base); return; }
  const uint32_t n = s_h1FD640.fetch_add(1) + 1;
  if (n <= 8) {
    MCLA_LOG_INFO("STREAMTEX-PARENT sub_821FD640 #{} lr={:08X}",
                  n, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821FD640(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_822012E8);
static std::atomic<uint32_t> s_h2012E8{0};
PPC_FUNC(sub_822012E8) {
  FN_FIRE("gpu_device:sub_822012E8");
  const uint32_t n = s_h2012E8.fetch_add(1) + 1;
  if (n <= 16 || (n % 50) == 0) {
    MCLA_LOG_INFO("UILOAD-census sub_822012E8 #{} r3={:08X} r4={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_822012E8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8218BF20);
static std::atomic<uint32_t> s_h18BF20{0};
PPC_FUNC(sub_8218BF20) {
  FN_FIRE("gpu_device:sub_8218BF20");
  const uint32_t n = s_h18BF20.fetch_add(1) + 1;
  if (n <= 48 || (n % 100) == 0) {

    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t buf = 0, pos = 0, end = 0;
    mem.ReadU32BE(ctx.r4.u32 + 8, &buf);
    mem.ReadU32BE(ctx.r4.u32 + 24, &pos);
    mem.ReadU32BE(ctx.r4.u32 + 28, &end);
    char name[80] = {0};
    uint8_t len = 0;
    if (end > pos && buf != 0) {
      const uint8_t *p =
          static_cast<const uint8_t *>(mcla::kernel::MmGetHostAddress(buf + pos));
      if (p) {
        len = p[0];
        if (len > 0 && len < 70) {
          for (uint32_t i = 0; i < len; ++i)
            name[i] = (p[1 + i] >= 32 && p[1 + i] < 127) ? static_cast<char>(p[1 + i]) : '.';
        }
      }
    }
    MCLA_LOG_INFO("DICTFACT-census sub_8218BF20 #{} r3={:08X} r4={:08X} "
                  "r5={:08X} lr={:08X} stream buf={:08X} pos={:08X} end={:08X} "
                  "left={} name[{}]='{}'",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                  static_cast<uint32_t>(ctx.lr), buf, pos, end,
                  end > pos ? end - pos : 0, len, name);
  }
  __imp__sub_8218BF20(ctx, base);
}

static std::string MclaFdSlotPath(uint32_t fd);
PPC_FUNC_IMPL(__imp__sub_821BDDE8);
static std::atomic<uint32_t> s_h1BDDE8{0};
extern "C" void __imp__sub_821BDDE8(PPCContext &, uint8_t *); PPC_FUNC(sub_821BDDE8) { if (MclaPureVa(0x821BDDE8u)) { MclaPureCall(0x821BDDE8u, __imp__sub_821BDDE8, ctx, base); return; }
  const uint32_t n = s_h1BDDE8.fetch_add(1) + 1;
  if (n <= 32 || (n % 100) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    char a[48] = {0}, b[48] = {0};
    auto dumpstr = [&](uint32_t addr, char *out, size_t cap) {
      if (addr < 0x82000000 || addr > 0x82AD3000) {
        snprintf(out, cap, "%08X", addr);
        return;
      }
      const char *p =
          static_cast<const char *>(mcla::kernel::MmGetHostAddress(addr));
      if (!p) {
        snprintf(out, cap, "%08X?", addr);
        return;
      }
      size_t i = 0;
      for (; i < 40 && p[i]; ++i)
        out[i] = (static_cast<unsigned char>(p[i]) >= 32 &&
                  static_cast<unsigned char>(p[i]) < 127)
                     ? p[i]
                     : '.';
      out[i] = 0;
    };
    dumpstr(ctx.r4.u32, a, sizeof(a));
    dumpstr(ctx.r5.u32, b, sizeof(b));
    MCLA_LOG_INFO("DICTSLOT-ALLOC sub_821BDDE8 #{} r4='{}' r5='{}' lr={:08X}",
                  n, a, b, static_cast<uint32_t>(ctx.lr));
  }

  {
    constexpr uint32_t kTblBase = 0x82860C18u;
    constexpr uint32_t kTblStride = 40u;
    constexpr uint32_t kTblSlots = 12u;
    auto &mem3 = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t freeSlots = 0;
    uint32_t bestSlot = 0xFFFFFFFF;
    uint64_t bestPos = 0;
    for (uint32_t s = 0; s < kTblSlots; ++s) {
      const uint32_t slot = kTblBase + s * kTblStride;
      uint32_t dev = 0;
      if (!mem3.ReadU32BE(slot, &dev) || dev == 0) {
        ++freeSlots;
        continue;
      }
      uint32_t posLo = 0, posHi = 0;
      (void)mem3.ReadU32BE(slot + 16, &posLo);
      (void)mem3.ReadU32BE(slot + 20, &posHi);
      const uint64_t pos = (static_cast<uint64_t>(posHi) << 32) | posLo;
      if (pos >= bestPos && (bestSlot == 0xFFFFFFFF || pos > 0 || s < bestSlot)) {
        bestPos = pos;
        bestSlot = s;
      }
    }
    if (freeSlots <= 2) {

      MCLA_LOG_WARN("DICTSLOT-TABLE n={} free={} best={} bestPos={} "
                    "[0]={:08X} [1]={:08X} [2]={:08X} [11]={:08X} lr={:08X}",
                    n, freeSlots, bestSlot, bestPos,
                    [&]{ uint32_t v=0; mem3.ReadU32BE(kTblBase,&v); return v; }(),
                    [&]{ uint32_t v=0; mem3.ReadU32BE(kTblBase+40,&v); return v; }(),
                    [&]{ uint32_t v=0; mem3.ReadU32BE(kTblBase+80,&v); return v; }(),
                    [&]{ uint32_t v=0; mem3.ReadU32BE(kTblBase+440,&v); return v; }(),
                    static_cast<uint32_t>(ctx.lr));
    }
    if (freeSlots == 0) {
      static std::atomic<uint32_t> s_c8full{0};
      if (s_c8full.fetch_add(1) < 3) {
        for (uint32_t s2 = 0; s2 < kTblSlots; ++s2) {
          uint32_t w[10] = {};
          for (int k = 0; k < 10; ++k) (void)mem3.ReadU32BE(kTblBase + s2 * kTblStride + k * 4u, &w[k]);
          MCLA_LOG_DEBUG("TEMP-C8-SLOTS slot={} w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] fdPath='{}' lr={:08X}",
                         s2, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9],
                         MclaFdSlotPath(w[1]), static_cast<uint32_t>(ctx.lr));
        }
      }
    }
    if (freeSlots == 0 && bestSlot != 0xFFFFFFFF) {

      const uint32_t slot = kTblBase + bestSlot * kTblStride;
      mem3.WriteU32BE(slot + 0, 0);
      mem3.WriteU32BE(slot + 4, 0xFFFFFFFF);
      static std::atomic<uint32_t> s_rescued{0};
      const uint32_t r = s_rescued.fetch_add(1) + 1;
      MCLA_LOG_WARN("DICTSLOT-RESCUE #{} slot={} addr={:08X} pos={} free={} "
                    "(T43.23v3: freed slot PRE-CALL to prevent fatal)",
                    r, bestSlot, slot, bestPos, freeSlots);
    }
  }
  __imp__sub_821BDDE8(ctx, base);

  {
    const uint32_t slotAddr = ctx.r3.u32;
    constexpr uint32_t kTableBase = 0x82860C18u;
    constexpr uint32_t kSlotStride = 40u;
    constexpr uint32_t kTableSlots = 12u;
    if (slotAddr >= kTableBase &&
        slotAddr < kTableBase + kTableSlots * kSlotStride) {
      const uint32_t slotIdx = (slotAddr - kTableBase) / kSlotStride;
      if (slotIdx == 0) {

        auto &mem2 = mcla::kernel::GuestMemoryHeap::Instance();
        char a2[48] = {0}, b2[48] = {0};
        auto dumpstr2 = [&](uint32_t addr, char *out, size_t cap) {
          if (addr < 0x82000000 || addr > 0x82AD3000) {
            snprintf(out, cap, "%08X", addr);
            return;
          }
          const char *p =
              static_cast<const char *>(mcla::kernel::MmGetHostAddress(addr));
          if (!p) {
            snprintf(out, cap, "%08X?", addr);
            return;
          }
          size_t i = 0;
          for (; i < 40 && p[i]; ++i)
            out[i] = (static_cast<unsigned char>(p[i]) >= 32 &&
                      static_cast<unsigned char>(p[i]) < 127)
                       ? p[i]
                       : '.';
          out[i] = 0;
        };
        dumpstr2(ctx.r4.u32, a2, sizeof(a2));
        dumpstr2(ctx.r5.u32, b2, sizeof(b2));
        MCLA_LOG_WARN(
            "DICTSLOT-ZERO #{} slot=0 addr={:08X} r4='{}' r5='{}' lr={:08X} "
            "(T43.22: slot-0 occupant trace)",
            n, slotAddr, a2, b2, static_cast<uint32_t>(ctx.lr));
      } else if (n <= 32 || (n % 100) == 0) {
        MCLA_LOG_INFO("DICTSLOT-RET #{} slot={} addr={:08X} lr={:08X}",
                      n, slotIdx, slotAddr, static_cast<uint32_t>(ctx.lr));
      }
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_821854C8);
static std::atomic<uint32_t> s_h1854C8{0};
PPC_FUNC(sub_821854C8) {
  FN_FIRE("gpu_device:sub_821854C8");
  const uint32_t n = s_h1854C8.fetch_add(1) + 1;
  if (n <= 16 || (n % 50) == 0) {
    MCLA_LOG_INFO("TEXINSERT2-census sub_821854C8 #{} r3={:08X} r4={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821854C8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8218D120);
static std::atomic<uint32_t> s_h18D120{0};
PPC_FUNC(sub_8218D120) {
  FN_FIRE("gpu_device:sub_8218D120");
  const uint32_t n = s_h18D120.fetch_add(1) + 1;
  if (n <= 16 || (n % 50) == 0) {
    MCLA_LOG_INFO("DICTREQ-census sub_8218D120 #{} r3={:08X} r4={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8218D120(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8218CB10);
static std::atomic<uint32_t> s_h18CB10{0};
PPC_FUNC(sub_8218CB10) {
  FN_FIRE("gpu_device:sub_8218CB10");
  const uint32_t n = s_h18CB10.fetch_add(1) + 1;
  if (n <= 16 || (n % 50) == 0) {
    MCLA_LOG_INFO("DICTREQ2-census sub_8218CB10 #{} r3={:08X} r4={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8218CB10(ctx, base);
}

static std::atomic<uint32_t> s_presentKickCount{0};
static std::atomic<uint32_t> s_lastFbAddr{0};

namespace mcla::gpu {

static std::atomic<uint32_t> g_frameCounter{0};
}

namespace {
struct SurfaceCandidate {
  uint32_t va = 0;
  uint32_t score = 0;
  const char* src = "";
  uint32_t w = 0, h = 0;
};
constexpr size_t kMaxCandidates = 8;
SurfaceCandidate g_candidates[kMaxCandidates];
std::mutex g_candMutex;
std::atomic<uint32_t> g_resolvedSurfaceVA{0};

uint32_t ScoreSurfacePixels(uint32_t va, uint32_t w, uint32_t h) {
  if (va == 0 || w == 0 || h == 0) return 0;
  auto& mem = mcla::kernel::GuestMemoryHeap::Instance();

  uint32_t distinct = 0;
  uint32_t nonzero = 0;
  uint32_t lastRGB = 0xFFFFFFFF;
  constexpr uint32_t kGrid = 16;
  uint8_t pix[4];
  for (uint32_t gy = 0; gy < kGrid; ++gy) {
    for (uint32_t gx = 0; gx < kGrid; ++gx) {
      const uint32_t sx = (gx * w) / kGrid;
      const uint32_t sy = (gy * h) / kGrid;
      const uint32_t off = (sy * w + sx) * 4;
      if (!mem.ReadBytes(va + off, pix, 4)) return 0;
      const uint32_t rgb = (uint32_t(pix[0]) << 16) | (uint32_t(pix[1]) << 8) | pix[2];
      if (rgb != 0) ++nonzero;
      if (rgb != lastRGB) { ++distinct; lastRGB = rgb; }
    }
  }
  if (nonzero == 0) return 0;

  uint32_t score = distinct * nonzero / (kGrid * kGrid);
  if (score == 0) score = 1;
  if (score > 1000) score = 1000;
  return score;
}

void AddSurfaceCandidate(uint32_t va, uint32_t w, uint32_t h, const char* src) {
  if (va == 0) return;
  std::lock_guard<std::mutex> lock(g_candMutex);

  for (auto& c : g_candidates) {
    if (c.va == va) {
      c.score = ScoreSurfacePixels(va, w, h);
      c.w = w; c.h = h; c.src = src;
      return;
    }
  }

  SurfaceCandidate* slot = &g_candidates[0];
  for (auto& c : g_candidates) {
    if (c.va == 0) { slot = &c; break; }
    if (c.score < slot->score) slot = &c;
  }
  slot->va = va;
  slot->w = w; slot->h = h; slot->src = src;
  slot->score = ScoreSurfacePixels(va, w, h);
}

constexpr uint32_t kSurfHead = 12;
constexpr uint32_t kSurfChangeHead = 20;
void RefreshResolvedSurface() {
  static std::atomic<uint32_t> s_refreshCalls{0};
  static std::atomic<uint32_t> s_suppressed{0};
  static std::atomic<uint32_t> s_changed{0};
  static std::atomic<uint32_t> s_srcChg{0};
  const uint32_t k = s_refreshCalls.fetch_add(1) + 1;
  const bool rescore = (k <= 8u) || ((k % 30u) == 0u);
  std::lock_guard<std::mutex> lock(g_candMutex);
  uint32_t bestVA = 0, bestScore = 0;
  const char *bestSrc = "";
  uint32_t live = 0;
  for (auto& c : g_candidates) {
    if (c.va == 0) continue;
    ++live;
    if (rescore)
      c.score = ScoreSurfacePixels(c.va, c.w ? c.w : 1280, c.h ? c.h : 720);
    if (c.score > bestScore) {
      bestScore = c.score;
      bestVA = c.va;
      bestSrc = c.src;
    }
  }

  const uint32_t prev = bestVA != 0
                            ? g_resolvedSurfaceVA.exchange(bestVA)
                            : g_resolvedSurfaceVA.load();
  const uint32_t chgTotal = (prev != bestVA) ? s_changed.fetch_add(1) + 1
                                            : s_changed.load();

  static char s_lastSrc[32] = {0};
  char curSrc[32] = {0};
  std::snprintf(curSrc, sizeof(curSrc), "%s",
                bestSrc != nullptr ? bestSrc : "-");
  const bool srcMoved = std::strcmp(curSrc, s_lastSrc) != 0;
  const uint32_t srcTotal =
      srcMoved ? s_srcChg.fetch_add(1) + 1 : s_srcChg.load();
  if (srcMoved)
    std::snprintf(s_lastSrc, sizeof(s_lastSrc), "%s", curSrc);

  const bool speak = (k <= kSurfHead) || ((k % 200u) == 0u) ||
                     (chgTotal != 0 && chgTotal <= kSurfChangeHead);
  const uint32_t supp = speak ? 0u : (s_suppressed.fetch_add(1) + 1);
  if (speak) {
    MCLA_LOG_WARN("PRESENT-SURF #{} va={:08X} score={} (was {:08X}) src='{}' "
                  "cands={} rescore={} changed={} suppressed={} changedTotal={} "
                  "srcChg={}",
                  k, bestVA, bestScore, prev, curSrc, live, rescore ? 1 : 0,
                  prev != bestVA ? 1 : 0, supp, chgTotal, srcTotal);
  }
}
}

uint32_t mcla::gpu::ResolvedPresentSurfaceVA() {
  return g_resolvedSurfaceVA.load(std::memory_order_relaxed);
}

extern "C" void mcla_gpu_AddSurfaceCandidate(uint32_t va, uint32_t w,
                                              uint32_t h, const char* src) {
  AddSurfaceCandidate(va, w, h, src);
  RefreshResolvedSurface();
}

PPC_FUNC_IMPL(__imp__sub_824294E0);
PPC_FUNC(sub_824294E0) {
  FN_FIRE("gpu_device:sub_824294E0");
  const uint32_t n = s_presentKickCount.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t fbAddr = ctx.r4.u32;
  s_lastFbAddr.store(fbAddr, std::memory_order_relaxed);
  const uint32_t frame =
      mcla::gpu::g_frameCounter.fetch_add(1, std::memory_order_relaxed) + 1;

  uint32_t bbBase = 0, bbCount = 0, bbIdx = 0;
  uint32_t resolvedSurf = 0;
  {
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    if (dev != 0 && mem.IsValid(dev + 0x5498, 4)) {
      (void)mem.ReadU32BE(dev + 0x548c, &bbBase);
      (void)mem.ReadU32BE(dev + 0x5494, &bbCount);
      (void)mem.ReadU32BE(dev + 0x5498, &bbIdx);
    }
    uint32_t f5480 = 0, f5484 = 0, f5488 = 0, f5490 = 0, f549c = 0, f54a0 = 0;
    if (dev != 0) {
      (void)mem.ReadU32BE(dev + 0x5480, &f5480);
      (void)mem.ReadU32BE(dev + 0x5484, &f5484);
      (void)mem.ReadU32BE(dev + 0x5488, &f5488);
      (void)mem.ReadU32BE(dev + 0x5490, &f5490);
      (void)mem.ReadU32BE(dev + 0x549c, &f549c);
      (void)mem.ReadU32BE(dev + 0x54a0, &f54a0);
    }
    if (bbBase != 0 && bbCount != 0) {
      const uint32_t pickIdx = (bbIdx >= 3) ? 0 : (bbIdx + 1);
      if (pickIdx < bbCount) {
        resolvedSurf = bbBase + pickIdx * 2 * 4;
        AddSurfaceCandidate(resolvedSurf, 1280, 720, "picker");
      }
    }
    const uint32_t scanFields[] = {f5480, f5484, f5488, f5490, f549c, f54a0};
    for (uint32_t fv : scanFields) {
      if (fv >= 0xC0000000u && fv < 0xF0000000u) {
        AddSurfaceCandidate(fv, 1280, 720, "devfield");
      }
    }
    if (n <= 16 || (n % 500) == 0) {
      MCLA_LOG_WARN("PRESENT-KICK-CENSUS #{} dev={:08X} fb={:08X} "
                    "bbBase={:08X} bbCount={} bbIdx={} "
                    "dev+5480={:08X}/5484={:08X}/5488={:08X}/5490={:08X}"
                    "/549c={:08X}/54a0={:08X} resolvedSurf={:08X}",
                    n, dev, fbAddr, bbBase, bbCount, bbIdx,
                    f5480, f5484, f5488, f5490, f549c, f54a0, resolvedSurf);
    }
  }
  RefreshResolvedSurface();

  if (n <= 8 || (n % 500) == 0)
    MCLA_LOG_INFO("P4'-PRESENT kick #{} dev={:08X} fb={:08X} surf={:08X}",
                  n, dev, fbAddr, mcla::gpu::ResolvedPresentSurfaceVA());

  __imp__sub_824294E0(ctx, base);

  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t tableBase = 0, queued = 0;
    if (dev != 0 && mem.ReadU32BE(dev + 10896, &tableBase) &&
        tableBase != 0 && mem.ReadU32BE(dev + 21628, &queued)) {
      const uint32_t ts = static_cast<uint32_t>(
          mcla::native::QueryGuestTimebase() & 0xFFFFFFFFu) | 1u;

      for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t off = (((queued + k) & 7u) + 16u) * 4u;
        (void)mem.WriteU32BE(tableBase + off, __builtin_bswap32(ts));
      }
      if (n <= 8 || (n % 500) == 0)
        MCLA_LOG_WARN("SWAP-FILL #{} table={:08X} queued={} ts={:08X}", n,
                      tableBase, queued, ts);
    }
  }

  mcla::native::GetDrawAccumulator()->OnFrameEnd();
  mcla::native::EnqueueNativePresent(frame, dev, fbAddr);
  mcla::renderer::RecordFramePresented();
}

PPC_FUNC_IMPL(__imp__sub_82419E90);
static std::atomic<uint32_t> s_h19E90{0};
PPC_FUNC(sub_82419E90) {
  FN_FIRE("gpu_device:sub_82419E90");
  const uint32_t n = s_h19E90.fetch_add(1) + 1;
  if (n <= 8 || (n % 200) == 0)
    MCLA_LOG_INFO("FRAME-END sub_82419E90 #{} dev={:08X} lr={:08X}", n,
                  ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_82419E90(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82431A40);
static std::atomic<uint32_t> s_h31A40{0};
PPC_FUNC(sub_82431A40) {
  FN_FIRE("gpu_device:sub_82431A40");
  const uint32_t n = s_h31A40.fetch_add(1) + 1;
  const uint32_t dst = ctx.r3.u32;
  const uint32_t w = ctx.r4.u32;
  const uint32_t h = ctx.r5.u32;
  const uint32_t srcOrigin = ctx.r6.u32;
  const uint32_t src = ctx.r7.u32;
  const uint32_t pitch = ctx.r8.u32;
  const uint32_t rectPtr = ctx.r9.u32;
  const uint32_t fmt = ctx.r10.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  const bool log = (n <= 1024) || (n % 256) == 0;

  uint32_t x0 = 0, y0 = 0, x1 = w, y1 = h;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (rectPtr != 0) {
    (void)mem.ReadU32BE(rectPtr + 0, &x0);
    (void)mem.ReadU32BE(rectPtr + 4, &y0);
    (void)mem.ReadU32BE(rectPtr + 8, &x1);
    (void)mem.ReadU32BE(rectPtr + 12, &y1);
  }

  uint32_t sd[8] = {};
  if (log && src != 0) {
    for (uint32_t i = 0; i < 8; ++i)
      (void)mem.ReadU32BE(src + i * 4, &sd[i]);
  }

  const bool dstPhys = (dst >= 0xA0000000u);
  uint32_t aBase = 0, aSize = 0, aLr = 0;
  bool exact = false;
  const bool haveAlloc =
      dstPhys &&
      mcla::kernel::MclaPhysAllocInfo(dst, &aBase, &aSize, &aLr, &exact);

  const uint32_t rectW = (x1 > x0) ? (x1 - x0) : 0u;
  const uint32_t rectH = (y1 > y0) ? (y1 - y0) : 0u;
  const uint64_t need = static_cast<uint64_t>(rectW) * rectH;
  const bool overrun = haveAlloc && exact && need > aSize;

  if (log)
    MCLA_LOG_WARN("BLIT-CAP #{} dst={:08X} src={:08X} pitch={:#x} fmt={:08X} "
                  "rect=[{},{},{},{}] wh={}x{} srcOrigin={:08X} lr={:08X} "
                  "alloc={} size={:#x} allocLr={:08X} exact={} need={:#x} "
                  "overrunBy={:#x}",
                  n, dst, src, pitch, fmt, x0, y0, x1, y1, w, h, srcOrigin, lr,
                  haveAlloc ? aBase : 0u, haveAlloc ? aSize : 0u,
                  haveAlloc ? aLr : 0u, exact, need,
                  overrun ? static_cast<uint32_t>(need - aSize) : 0u);
  if (log)
    MCLA_LOG_WARN("BLIT-SRC #{} src={:08X} [{:08X} {:08X} {:08X} {:08X}] "
                  "[{:08X} {:08X} {:08X} {:08X}]",
                  n, src, sd[0], sd[1], sd[2], sd[3], sd[4], sd[5], sd[6], sd[7]);

  if (!overrun && dst != 0 && rectW >= 320 && rectH >= 240) {
    AddSurfaceCandidate(dst, rectW, rectH, "blit");
  }

  if (overrun) {
    static std::atomic<uint32_t> s_blitGuards{0};
    const uint32_t g = s_blitGuards.fetch_add(1) + 1;
    if (g <= 64 || (g % 500) == 0)
      MCLA_LOG_ERROR("BLIT-OOB-GUARD #{} SKIPPED dst={:08X} size={:#x} "
                     "need={:#x} overrunBy={:#x} rect=[{},{},{},{}] fmt={:08X} "
                     "src={:08X} lr={:08X} allocLr={:08X}",
                     g, dst, aSize, need, static_cast<uint32_t>(need - aSize),
                     x0, y0, x1, y1, fmt, src, lr, aLr);
    return;
  }

  __imp__sub_82431A40(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_824321E0);
static std::atomic<uint32_t> s_h321E0{0};
PPC_FUNC(sub_824321E0) {
  FN_FIRE("gpu_device:sub_824321E0");
  const uint32_t n = s_h321E0.fetch_add(1) + 1;
  const uint32_t dstW = ctx.r3.u32;
  const uint32_t dstH = ctx.r4.u32;
  const uint32_t tileShift = ctx.r5.u32;
  const uint32_t fmtEnum = ctx.r6.u32;
  const uint32_t flag = ctx.r7.u32;
  const uint32_t dstBase = ctx.r8.u32;
  const uint32_t origin = ctx.r9.u32;
  const uint32_t src = ctx.r10.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  if (n <= 1024 || (n % 256) == 0) {
    uint32_t aBase = 0, aSize = 0, aLr = 0;
    bool exact = false;
    const bool haveAlloc =
        (dstBase >= 0xA0000000u) &&
        mcla::kernel::MclaPhysAllocInfo(dstBase, &aBase, &aSize, &aLr, &exact);

    const uint64_t need =
        static_cast<uint64_t>(dstW) * static_cast<uint64_t>(dstH);
    MCLA_LOG_WARN("BLITWRAP #{} dstW={} dstH={} tileShift={} fmtEnum={:#x} "
                  "flag={} dstBase={:08X} origin={:08X} src={:08X} lr={:08X} "
                  "alloc={} size={:#x} exact={} need={:#x} overrunBy={:#x}",
                  n, dstW, dstH, tileShift, fmtEnum, flag, dstBase, origin, src,
                  lr, haveAlloc ? aBase : 0u, haveAlloc ? aSize : 0u, exact,
                  need,
                  (haveAlloc && exact && need > aSize)
                      ? static_cast<uint32_t>(need - aSize)
                      : 0u);
  }

  __imp__sub_824321E0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_824286A0);
static std::atomic<uint32_t> s_h86A0{0};
PPC_FUNC(sub_824286A0) {
  FN_FIRE("gpu_device:sub_824286A0");
  const uint32_t n = s_h86A0.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t completed = 0, queued = 0, tableBase = 0;
  if (dev != 0) {
    (void)mem.ReadU32BE(dev + 21624, &completed);
    (void)mem.ReadU32BE(dev + 21628, &queued);
    (void)mem.ReadU32BE(dev + 10896, &tableBase);
  }
  __imp__sub_824286A0(ctx, base);
  if (n <= 24 || (n % 500) == 0) {
    uint32_t after = 0;
    (void)mem.ReadU32BE(dev + 21624, &after);
    MCLA_LOG_WARN(
        "SWAP-COMP #{} dev={:08X} completed={}->{} queued={} table={:08X}",
        n, dev, completed, after, queued, tableBase);
    if (tableBase != 0) {

      for (uint32_t i = 0; i < 8; ++i) {
        uint32_t v = 0;
        (void)mem.ReadU32BE(tableBase + (16 + i) * 4, &v);
        MCLA_LOG_WARN("  SWAP-COMP slot[{}] = {:08X}", i, v);
      }
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_82458030);
static std::atomic<uint32_t> s_h58030{0};
extern "C" void __imp__sub_82458030(PPCContext &, uint8_t *); PPC_FUNC(sub_82458030) { if (MclaPureVa(0x82458030u)) { MclaPureCall(0x82458030u, __imp__sub_82458030, ctx, base); return; }
  const uint32_t n = s_h58030.fetch_add(1) + 1;
  __imp__sub_82458030(ctx, base);
  if (ctx.r3.u32 != 0)
    return;

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t dev = 0;
  (void)mem.ReadU32BE(0x82839254, &dev);
  if (dev == 0)
    return;
  uint32_t queued = 0, completed = 0;
  (void)mem.ReadU32BE(dev + 21628, &queued);
  (void)mem.ReadU32BE(dev + 21624, &completed);
  const uint32_t gap = queued - completed;
  if (gap != 0) {

    ctx.r3.u32 = 0x20u;
    if (n <= 16 || (n % 1000) == 0)
      MCLA_LOG_WARN("SWAP-STATUS #{} dev={:08X} queued={} completed={} gap={} "
                    "-> bit26 (emu status; guest chain [0x820007E8]->0x10059 "
                    "reads 0)",
                    n, dev, queued, completed, gap);
  }
}

namespace mcla::gpu {

static CapturedDrawV2 g_lastDrawV2{};

uint32_t mcla_gpu_GetFrameCounter() {
  return g_frameCounter.load(std::memory_order_relaxed);
}

const CapturedDrawV2 *mcla_gpu_GetLastDrawV2() {
  std::lock_guard<std::mutex> lock(g_drawMutex);
  return &g_lastDrawV2;
}

}

PPC_FUNC_IMPL(__imp__sub_82413660);
static std::atomic<uint32_t> s_h13660{0};
PPC_FUNC(sub_82413660) {
  FN_FIRE("gpu_device:sub_82413660");
  const uint32_t n = s_h13660.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t r4 = ctx.r4.u32;
  const uint32_t r5 = ctx.r5.u32;
  const uint32_t r6 = ctx.r6.u32;

  if (n <= 10 || (n % 1000) == 0) {
    MCLA_LOG_INFO(
        "DRAW-SEAM sub_82413660 #{} dev={:08X} r4={:08X} r5={:08X} "
        "r6={:08X} r7={:08X} r8={:08X} r9={:08X} r10={:08X} lr={:08X}",
        n, dev, r4, r5, r6, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32,
        ctx.lr);
  }

  __imp__sub_82413660(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82411840);
static std::atomic<uint32_t> s_h11840{0};
PPC_FUNC(sub_82411840) {
  FN_FIRE("gpu_device:sub_82411840");
  if (t_resolveCapPtr && t_resolveCapPtr->active &&
      ctx.r3.u32 == t_resolveCapPtr->dev) {
    auto &rmem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)rmem.ReadU32BE(t_resolveCapPtr->dev + 10776u,
                         &t_resolveCapPtr->copyControl);
    (void)rmem.ReadU32BE(t_resolveCapPtr->dev + 10788u,
                         &t_resolveCapPtr->copyDestInfo);
  }
  const uint32_t n = s_h11840.fetch_add(1) + 1;
  if (n <= 12 || (n % 5000) == 0)
    MCLA_LOG_INFO("SUBMIT-census sub_82411840 #{} dev={:08X} cls={} a={}", n,
                  ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
  __imp__sub_82411840(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8241BD08);
static std::atomic<uint32_t> s_h1BD08{0};
PPC_FUNC(sub_8241BD08) {
  FN_FIRE("gpu_device:sub_8241BD08");
  const uint32_t n = s_h1BD08.fetch_add(1) + 1;

  mcla::renderer::RecordSubmit();
  mcla::renderer::hooks::DispatchBeforeSubmit(ctx, base);
  const uint32_t dev1BD08 = ctx.r3.u32;
  if (dev1BD08 != 0 && dev1BD08 >= 0x1000u) {
    mcla::native::GetDrawAccumulator()->OnSubmit(
        reinterpret_cast<::MclaGpuContext*>(base + dev1BD08), ctx.r4.u32);
  }
  if (n <= 12 || (n % 1000) == 0)
    MCLA_LOG_INFO("SUBMIT-census sub_8241BD08(flush) #{} dev={:08X} r4={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32);
  __imp__sub_8241BD08(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82429570);
static std::atomic<uint32_t> s_h29570{0};

static void FlowLodRow() {
  static const bool on = [] { const char *e = std::getenv("MCLA_FLOW_LOD"); return e && e[0] == '1'; }();
  if (!on) return;
  static std::atomic<uint64_t> tick{0};
  const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  uint64_t last = tick.load();
  if (now < last + 2000 || !tick.compare_exchange_strong(last, now)) return;
  auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
  auto U = [&](uint32_t a) { uint32_t v = 0; (void)gm.ReadU32BE(a, &v); return v; };
  auto F = [&](uint32_t a) { uint32_t v = U(a); float f = 0.0f; std::memcpy(&f, &v, 4); return f; };
  const uint32_t camIdx = U(0x827E5640u);
  const uint32_t camBase = U(0x8287E064u) + (camIdx << 6);
  MCLA_LOG_ERROR("FLOW-LOD focus=({:.1f},{:.1f},{:.1f}) stream cur={:.1f} normal={:.1f} allocFail={:.1f} "
                 "camIdx={} camView=({:.1f},{:.1f},{:.1f}) camBase={:08X}",
                 F(0x8287C8D0u), F(0x8287C8D4u), F(0x8287C8D8u),
                 F(0x827E0E34u), F(0x827E0E48u), F(0x827E0E4Cu),
                 camIdx, F(camBase + 240u), F(camBase + 244u), F(camBase + 248u), camBase);
}

PPC_FUNC(sub_82429570) {
  FN_FIRE("gpu_device:sub_82429570");
  const uint32_t n = s_h29570.fetch_add(1) + 1;
  FlowLodRow();
  const uint32_t dev = ctx.r3.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (dev != 0 && mem.IsValid(dev + 0x5498, 4)) {
    uint32_t bbIdx = 0, bbCount = 0, bbBase = 0;
    (void)mem.ReadU32BE(dev + 0x5498, &bbIdx);
    (void)mem.ReadU32BE(dev + 0x5494, &bbCount);
    (void)mem.ReadU32BE(dev + 0x548c, &bbBase);

    if (bbBase != 0 && bbCount != 0) {
      const uint32_t pickIdx = (bbIdx >= 3) ? 0 : (bbIdx + 1);
      if (pickIdx < bbCount) {
        const uint32_t surfVA = bbBase + pickIdx * 2 * 4;
        AddSurfaceCandidate(surfVA, 1280, 720, "picker");
        if (n <= 12 || (n % 1000) == 0)
          MCLA_LOG_WARN("PRESENT-SURF picker #{} va={:08X} bbBase={:08X} "
                        "idx={} count={}",
                        n, surfVA, bbBase, pickIdx, bbCount);
      }
    }
    if (n <= 12 || (n % 1000) == 0)
      MCLA_LOG_INFO(
          "P4'-PRESENT picker #{} dev={:08X} bb idx={} count={} base={:08X}", n,
          dev, bbIdx, bbCount, bbBase);
  }

  if (dev != 0) {
    uint32_t subctx = 0, pub4 = 0, pub8 = 0, pub12 = 0;
    uint32_t put = 0, mask = 0, rptr = 0;
    if (mem.ReadU32BE(dev + 10896, &subctx) && subctx != 0) {
      (void)mem.ReadU32BE(subctx + 0, &pub4);
      (void)mem.ReadU32BE(subctx + 4, &pub8);
      (void)mem.ReadU32BE(subctx + 8, &pub12);
    }
    (void)mem.ReadU32BE(dev + 10908, &put);
    (void)mem.ReadU32BE(dev + 14900, &mask);
    (void)mem.ReadU32BE(dev + 10912, &rptr);
    if (n <= 20 || (n % 500) == 0)
      MCLA_LOG_INFO("LOADING-GATE post-kick #{} dev={:08X} subctx={:08X} "
                    "pub[0..2]={:08X}/{:08X}/{:08X} put={:08X} rptr={:08X} "
                    "mask={:08X} diff={:08X}",
                    n, dev, subctx, pub4, pub8, pub12, put, rptr, mask,
                    (put > pub4) ? (put - pub4) : 0);
  }

  s_presentKickCount.fetch_add(1, std::memory_order_relaxed);
  __imp__sub_82429570(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82411218);
static std::atomic<uint32_t> s_h11218{0};
PPC_FUNC(sub_82411218) {
  FN_FIRE("gpu_device:sub_82411218");
  const uint32_t n = s_h11218.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t target = ctx.r4.u32;
  const uint32_t bytes = ctx.r5.u32;
  if (dev != 0) {
    mcla::gpu::CpAttachDriverCtx(dev);
  }
  if (n <= 16 || (n % 2000) == 0) {
    uint32_t mask = 0, subctx = 0, published = 0;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev + 14900, &mask);
    if (mem.ReadU32BE(dev + 10896, &subctx) && subctx != 0)
      (void)mem.ReadU32BE(subctx + 60, &published);

    uint32_t pcBlk = 0, pcVal = 0, pumpObj = 0, blocker = 0;
    if (PPCContext *pctx = GetPPCContext()) {
      const uint32_t tls = pctx->r13.u32;
      if (tls != 0 && mem.ReadU32BE(tls + 256, &pcBlk) && pcBlk != 0)
        (void)mem.ReadU32BE(pcBlk + 88, &pcVal);
      (void)mem.ReadU32BE(dev + 13432, &pumpObj);
      (void)mem.ReadU32BE(0x827CDA3C, &blocker);
    }
    const bool wraps = ((target + bytes) & ~mask) != (target & ~mask);
    MCLA_LOG_INFO("RW #{:04X} tgt={:05X} b={:X} msk={:X} sc={:X} wb={:X} "
                  "pc={}:{} pump={:08X} blk={:08X} wrap={}",
                  n, target, bytes, mask, subctx, published, pcBlk, pcVal,
                  pumpObj, blocker, wraps ? 1 : 0);
  }
  __imp__sub_82411218(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82411928);
static std::atomic<uint32_t> s_h11928{0};
static std::atomic<uint32_t> s_h11928done{0};
PPC_FUNC(sub_82411928) {
  FN_FIRE("gpu_device:sub_82411928");
  const uint32_t n = s_h11928.fetch_add(1) + 1;
  if (n <= 12 || (n % 2000) == 0)
    MCLA_LOG_INFO("DOORBELL sub_82411928 #{} r3={:08X} r4={:08X} r5={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
  __imp__sub_82411928(ctx, base);
  const uint32_t d = s_h11928done.fetch_add(1) + 1;
  if (d <= 12 || (d % 2000) == 0)
    MCLA_LOG_INFO("DOORBELL sub_82411928 RETURNED #{}", d);
}

PPC_FUNC_IMPL(__imp__sub_82411DC0);
PPC_FUNC(sub_82411DC0) {
  FN_FIRE("gpu_device:sub_82411DC0");
  const uint32_t chain = ctx.r8.u32, ib = ctx.r5.u32, dw = ctx.r6.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t before = 0, after = 0;
  const bool okB = chain != 0 && mem.ReadU32BE(chain + 4, &before);
  __imp__sub_82411DC0(ctx, base);
  if (okB && mem.ReadU32BE(chain + 4, &after) && after != before) {
    static std::atomic<uint32_t> s_n{0};
    const uint32_t n = s_n.fetch_add(1) + 1;
    if (n <= 8 || (n % 1000) == 0)
      MCLA_LOG_WARN("CHAIN-SUBMIT #{} chain={:08X} rec={:08X}->{:08X} ib={:08X} dwords={:X}", n, chain, before, after, ib, dw);
    mcla::gpu::CpChainEnqueue(ib, dw);
  }
}

PPC_FUNC_IMPL(__imp__sub_82411E98);
static std::atomic<uint32_t> s_h11E98{0};
static std::atomic<uint32_t> s_h11E98done{0};
PPC_FUNC(sub_82411E98) {
  FN_FIRE("gpu_device:sub_82411E98");
  const uint32_t n = s_h11E98.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t needed = ctx.r4.u32;
  const uint32_t arg5 = ctx.r5.u32;
  const uint32_t flags = ctx.r7.u32 & 0xFF;
  if (dev != 0) {
    mcla::gpu::CpAttachDriverCtx(dev);
  }
  uint32_t put = 0, subctx = 0, pub0 = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev + 10908, &put);
    if (mem.ReadU32BE(dev + 10896, &subctx) && subctx != 0) {
      (void)mem.ReadU32BE(subctx + 0, &pub0);
    }
  }

  const bool waitsAtEntry = needed != 0 && ((put - needed) < (put - pub0));
  if (n <= 16 || (n % 500) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t flag13232 = 0, pcBlk = 0, pcVal = 0;
    (void)mem.ReadU32BE(dev + 13232, &flag13232);
    if (PPCContext *pctx = GetPPCContext()) {
      const uint32_t tls = pctx->r13.u32;
      if (tls != 0 && mem.ReadU32BE(tls + 256, &pcBlk) && pcBlk != 0) {
        (void)mem.ReadU32BE(pcBlk + 88, &pcVal);
      }
    }
    MCLA_LOG_INFO("E98 #{:04X} dev={:08X} need={:08X} put={:08X} pub={:08X} "
                  "f13232={} flg={} wait={} a5={:08X} pc={}:{}",
                  n, dev, needed, put, pub0, flag13232 != 0, flags,
                  waitsAtEntry ? 1 : 0, arg5, pcBlk, pcVal);
  }

  static const bool s_honorE98 = []() {
    const char *e = std::getenv("MCLA_FENCE_HONOR");
    return e && *e && std::strcmp(e, "0") != 0;
  }();
  if (waitsAtEntry && subctx != 0 && !s_honorE98) {
    const uint32_t mainId = g_mainGuestThreadId.load();
    if (mainId != 0 && GetCurrentThreadId() == mainId) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      MCLA_LOG_INFO("KDELAY-SC #{} E98 stall: tid={:08X} need={:08X} pub={:08X} "
                    "put={:08X} -> forcing pub0={:08X}",
                    n, mainId, needed, pub0, put, needed);
      (void)mem.WriteU32BE(subctx + 0, needed);

      uint32_t pcBlk = 0, pcVal = 0;
      if (PPCContext *pctx = GetPPCContext()) {
        const uint32_t tls = pctx->r13.u32;
        if (tls != 0 && mem.ReadU32BE(tls + 256, &pcBlk) && pcBlk != 0) {
          if (mem.ReadU32BE(pcBlk + 88, &pcVal)) {
            (void)mem.WriteU32BE(pcBlk + 88, pcVal + 6000);
          }
        }
      }
      ctx.r3.u32 = 0;
      return;
    }
  }

  __imp__sub_82411E98(ctx, base);
  const uint32_t d = s_h11E98done.fetch_add(1) + 1;
  if (d <= 16 || (d % 500) == 0)
    MCLA_LOG_INFO("E98 RETURNED #{}", d);
}

PPC_FUNC_IMPL(__imp__sub_82419718);
static std::atomic<uint32_t> s_h19718{0};
PPC_FUNC(sub_82419718) {
  FN_FIRE("gpu_device:sub_82419718");
  const uint32_t n = s_h19718.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  if (n <= 12 || (n % 2000) == 0) {
    uint32_t cb = 0, q0 = 0, q1 = 0, q2 = 0;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev + 16544, &cb);
    (void)mem.ReadU32BE(dev + 16572, &q0);
    (void)mem.ReadU32BE(dev + 16580, &q1);
    (void)mem.ReadU32BE(dev + 16588, &q2);
    MCLA_LOG_INFO("FLIP sub_82419718 #{} dev={:08X} cb={:08X} "
                  "q[0..2]={:08X}/{:08X}/{:08X}",
                  n, dev, cb, q0, q1, q2);
  }

  __imp__sub_82419718(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82460270);
static std::atomic<uint32_t> s_h60270{0};

static std::atomic<uint32_t> s_workerSelf{0};
extern "C" void __imp__sub_82460270(PPCContext &, uint8_t *); PPC_FUNC(sub_82460270) { if (MclaPureVa(0x82460270u)) { MclaPureCall(0x82460270u, __imp__sub_82460270, ctx, base); return; }
  const uint32_t n = s_h60270.fetch_add(1) + 1;
  const uint32_t ms = ctx.r3.u32;
  const uint32_t alertable = ctx.r4.u32 & 0xFF;
  const uint32_t callerLr = static_cast<uint32_t>(ctx.lr);
  if (n <= 40 || (n % 200) == 0)
    MCLA_LOG_INFO("SLEEP60270 #{} ms={} al={} callerLR={:08X}", n, ms,
                  alertable, callerLr);

  if (callerLr == 0x824F0090u) {
    const uint32_t self = s_workerSelf.load(std::memory_order_relaxed);
    uint8_t st = 0;
    uint32_t w0 = 0, w4 = 0, w12 = 0;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    if (self != 0u) {
      (void)mem.ReadU8(self + 16u, &st);
      (void)mem.ReadU32BE(self + 0u, &w0);
      (void)mem.ReadU32BE(self + 4u, &w4);
      (void)mem.ReadU32BE(self + 12u, &w12);
    }
    if (n <= 40 || (n % 200) == 0) {
      MCLA_LOG_INFO("SLEEP60270-W #{} self={:08X} state={:02X} doneBit7={} "
                    "self0={:08X} self4={:08X} self12={:08X}",
                    n, self, static_cast<uint32_t>(st), (st & 0x80u) ? 1 : 0,
                    w0, w4, w12);
    }
  }

  static const bool s_noFix = [] { const char* e = std::getenv("MCLA_TEMP_NOSLEEPFIX"); return e && e[0] == '1'; }();
  if (!s_noFix && callerLr == 0x82136738u && ms == 0u) ctx.r3.u32 = 1u;
  __imp__sub_82460270(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_824F0028);
PPC_FUNC(sub_824F0028) {
  FN_FIRE("gpu_device:sub_824F0028");
  const uint32_t self = ctx.r3.u32;
  s_workerSelf.store(self, std::memory_order_relaxed);
  uint8_t st = 0;
  uint32_t w0 = 0, w4 = 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  (void)mem.ReadU8(self + 16u, &st);
  (void)mem.ReadU32BE(self + 0u, &w0);
  (void)mem.ReadU32BE(self + 4u, &w4);
  MCLA_LOG_WARN("WORKER-THREAD #1 proc=824F0028 self={:08X} state={:02X} "
                "doneBit7={} self0={:08X} self4={:08X}",
                self, static_cast<uint32_t>(st), (st & 0x80u) ? 1 : 0, w0, w4);
  __imp__sub_824F0028(ctx, base);
}

static void F370SemaRow(const char *op, uint32_t handle, uint32_t extra, uint32_t lr) {
  uint32_t init = 0;
  if (!mcla::boot::IsCountingSema(handle, &init))
    return;
  if (!mcla::boot::CountingSemaAllow(handle))
    return;
  static std::atomic<uint32_t> s_rows{0};
  const uint32_t k = s_rows.fetch_add(1) + 1;
  MCLA_LOG_WARN("F370-SEMA #{} {} h={:08X} init={} x={:08X} tid={:08X} lr={:08X}", k, op, handle,
                init, extra, GetCurrentThreadId(), lr);
}

PPC_FUNC_IMPL(__imp__sub_82135DC0);
static std::atomic<uint32_t> s_h135DC0{0};
static std::atomic<uint32_t> s_h135DC0done{0};
PPC_FUNC(sub_82135DC0) {
  FN_FIRE("gpu_device:sub_82135DC0");
  const uint32_t n = s_h135DC0.fetch_add(1) + 1;
  const uint32_t handle = ctx.r3.u32;
  const uint32_t timeoutArg = ctx.r4.u32;
  const uint32_t alertable = ctx.r5.u32 & 0xFF;

  const bool finite = timeoutArg != 0xFFFFFFFFu;

  if ((finite && n <= 400) || n <= 12 || (n % 1000) == 0)
    MCLA_LOG_WARN("WAITHELP sub_82135DC0 #{} h={:08X} t={} al={} lr={:08X}", n,
                  handle, timeoutArg, alertable, ctx.lr);
  const uint32_t lrIn370 = static_cast<uint32_t>(ctx.lr);
  F370SemaRow("WAIT", handle, timeoutArg, lrIn370);
  __imp__sub_82135DC0(ctx, base);
  F370SemaRow("RETURNED", handle, ctx.r3.u32, lrIn370);
  const uint32_t d = s_h135DC0done.fetch_add(1) + 1;
  if (d <= 12 || (d % 1000) == 0)
    MCLA_LOG_WARN("WAITHELP RETURNED #{} r3={:08X} (257=timeout)", d,
                  ctx.r3.u32);
}

PPC_FUNC_IMPL(__imp__sub_82135DB8);
static std::atomic<uint32_t> s_h135DB8{0};
PPC_FUNC(sub_82135DB8) {
  FN_FIRE("gpu_device:sub_82135DB8");
  const uint32_t n = s_h135DB8.fetch_add(1) + 1;
  const uint32_t lrIn370 = static_cast<uint32_t>(ctx.lr);
  if (n <= 24 || (n % 1000) == 0)
    MCLA_LOG_WARN("WAITB8 sub_82135DB8 #{} h={:08X} t={} lr={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32, ctx.lr);
  const uint32_t h370 = ctx.r3.u32;
  F370SemaRow("WAIT-B8", h370, ctx.r4.u32, lrIn370);
  __imp__sub_82135DB8(ctx, base);
  F370SemaRow("RETURNED-B8", h370, ctx.r3.u32, lrIn370);
}

PPC_FUNC_IMPL(__imp__sub_821C90C0);
static std::atomic<uint32_t> s_h90C0{0};
extern "C" void __imp__sub_821C90C0(PPCContext &, uint8_t *); PPC_FUNC(sub_821C90C0) { if (MclaPureVa(0x821C90C0u)) { MclaPureCall(0x821C90C0u, __imp__sub_821C90C0, ctx, base); return; }
  const uint32_t n = s_h90C0.fetch_add(1) + 1;
  const uint32_t handle = ctx.r3.u32;
  const uint32_t caller = ctx.lr;
  if (n <= 24 || (n % 1000) == 0)
    MCLA_LOG_WARN("WAITSYNC sub_821C90C0 #{} h={:08X} caller={:08X}", n, handle,
                  caller);
  __imp__sub_821C90C0(ctx, base);
}

static constexpr bool kF483DeferRelease = false;
constexpr uint32_t kF483Ring = 32u;
static std::atomic<uint32_t> g_f483Pushed[kF483Ring]{};
static std::atomic<uint32_t> g_f483PushN{0};
static std::atomic<uint32_t> g_f483Dispatched[kF483Ring]{};
static std::atomic<uint32_t> g_f483DispN{0};
static void F483Add(std::atomic<uint32_t>* ring,
                    std::atomic<uint32_t>& ctr, uint32_t tag) {
  if (tag == 0 || tag == 0xFFFFFFFFu) return;
  const uint32_t i = ctr.fetch_add(1, std::memory_order_relaxed) % kF483Ring;
  ring[i].store(tag, std::memory_order_relaxed);
}
static constexpr bool kF501RestoreLength = true;
static constexpr uint32_t kF501Ring = 32;

struct F501Body {
  std::atomic<uint32_t> h{0}, rec{0}, w4{0}, w16{0}, w20{0}, w24{0};
};
static F501Body g_f501[kF501Ring]{};
static std::atomic<uint32_t> g_f501N{0};
static void F501Note(uint32_t h, uint32_t rec, uint32_t w4, uint32_t w16,
                     uint32_t w20, uint32_t w24) {
  if (rec == 0 || w4 == 0) return;
  const uint32_t i = g_f501N.fetch_add(1, std::memory_order_relaxed) % kF501Ring;
  g_f501[i].rec.store(rec, std::memory_order_relaxed);
  g_f501[i].w4.store(w4, std::memory_order_relaxed);
  g_f501[i].w16.store(w16, std::memory_order_relaxed);
  g_f501[i].w20.store(w20, std::memory_order_relaxed);
  g_f501[i].w24.store(w24, std::memory_order_relaxed);

  g_f501[i].h.store(h, std::memory_order_relaxed);
}
static const F501Body *F501Find(uint32_t h) {
  const uint32_t n = g_f501N.load(std::memory_order_relaxed);
  const uint32_t lim = n < kF501Ring ? n : kF501Ring;
  const F501Body *best = nullptr;
  for (uint32_t i = 0; i < lim; ++i)
    if (g_f501[i].h.load(std::memory_order_relaxed) == h) best = &g_f501[i];
  return best;
}

static std::atomic<uint32_t> g_f483Retired[kF483Ring]{};
static std::atomic<uint32_t> g_f483RetN{0};

constexpr uint32_t kTaskJoinCountAddr = 0x8283D1A8u;
constexpr uint32_t kTaskJoinEntriesAddr = 0x8283D1C4u;
constexpr uint32_t kTaskJoinStride = 28u;

PPC_FUNC_IMPL(__imp__sub_821E5640);
PPC_FUNC_IMPL(__imp__sub_8244ED10);
static std::atomic<uint32_t> s_h5640{0};
extern "C" void __imp__sub_821E5640(PPCContext &, uint8_t *); PPC_FUNC(sub_821E5640) { if (MclaPureVa(0x821E5640u)) { MclaPureCall(0x821E5640u, __imp__sub_821E5640, ctx, base); return; }
  const uint32_t n = s_h5640.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  const uint32_t blocking = ctx.r4.u32 & 0xFF;
  const uint32_t releaseFlag = ctx.r5.u32 & 0xFF;
  uint32_t tag = 0, state = 0, evt = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(obj + 0, &tag);
    (void)mem.ReadU32BE(obj + 4, &state);
    (void)mem.ReadU32BE(obj + 8, &evt);
  }

  if (n <= 24 || (n % 500) == 0)
    MCLA_LOG_INFO("FENCE sub_821E5640 #{} obj={:08X} tag={:08X} st={} "
                  "ev={:08X} blk={} lr={:08X}",
                  n, obj, tag, state, evt, blocking, ctx.lr);
  __imp__sub_821E5640(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BD220);
static std::atomic<uint32_t> s_hBD220{0};
extern "C" void __imp__sub_821BD220(PPCContext &, uint8_t *); PPC_FUNC(sub_821BD220) { if (MclaPureVa(0x821BD220u)) { MclaPureCall(0x821BD220u, __imp__sub_821BD220, ctx, base); return; }
  const uint32_t n = s_hBD220.fetch_add(1) + 1;
  const uint32_t tag = ctx.r3.u32;
  uint32_t count = 0, entries = 0, entry = 0, key = 0, busy = 0, idx = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(kTaskJoinCountAddr, &count);
    (void)mem.ReadU32BE(kTaskJoinEntriesAddr, &entries);
    if (entries != 0 && count != 0) {
      idx = tag & (count - 1u);
      entry = entries + idx * kTaskJoinStride;
      (void)mem.ReadU32BE(entry + 0, &key);
      (void)mem.ReadU32BE(entry + 12, &busy);
    }
  }
  if (n <= 32 || (n % 200) == 0)
    MCLA_LOG_INFO("TASKJOIN sub_821BD220 #{} tag={:08X} count={} idx={} "
                  "entry={:08X} key={:08X} busy={:08X} lr={:08X}",
                  n, tag, count, idx, entry, key, busy, ctx.lr);

  __imp__sub_821BD220(ctx, base);
}

constexpr uint32_t kXCompressMagic = 0x0FF512EFu;

constexpr uint32_t kRgxaMagic = 0x61786772u;
static bool BufLooksLikeRgxa(uint32_t buf) {
  if (buf == 0 || buf == 0xCDCDCDCDu || buf == 0xFFFFFFFFu)
    return false;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t w = 0;
  return mem.ReadU32BE(buf, &w) && w == kRgxaMagic;
}

static const char *MclaClassifyHead(uint32_t w) {
  if (w == kRgxaMagic)
    return "RGXA";
  if (w == 0xCDCDCDCDu)
    return "POISON";
  if ((w & 0xFFFF0000u) == 0x82080000u)
    return "swfC-obj";
  if ((w & 0xFFFFFF00u) == 0x44495500u || (w & 0xFFFFFF00u) == 0x44365500u)
    return "RSC-res";
  if (w == 0)
    return "zero";
  return "unknown";
}
static void DumpBufHead(const char *tag, uint32_t buf) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t w[4] = {0};
  for (int i = 0; i < 4; ++i)
    (void)mem.ReadU32BE(buf + static_cast<uint32_t>(i * 4), &w[i]);
  MCLA_LOG_WARN("BUF-HEAD {} @{:08X} {:08X} {:08X} {:08X} {:08X} rgxa={}", tag,
                buf, w[0], w[1], w[2], w[3],
                (w[0] == kRgxaMagic) ? "yes" : "no");
}

static void UiDecVerifyReadback(uint32_t dest) {
  UiDecExpect ex;
  {
    std::lock_guard<std::mutex> lk(g_uiDecMtx);
    const auto it = g_uiDecExpect.find(dest);
    if (it == g_uiDecExpect.end() || it->second.verified)
      return;
    it->second.verified = true;
    ex = it->second;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  std::vector<uint8_t> body(ex.unc);
  if (ex.unc == 0 || !mem.ReadBytes(dest, body.data(), ex.unc)) {
    MCLA_LOG_WARN("PATHB-HOSTVERIFY dest={:08X} pkg={:08X} unc={} read=FAIL",
                  dest, ex.pkg, ex.unc);
    return;
  }
  const uint64_t got = UiFnv1a(body.data(), body.size());
  MCLA_LOG_WARN("PATHB-HOSTVERIFY dest={:08X} pkg={:08X} unc={} want={:016X} "
                "got={:016X} match={}",
                dest, ex.pkg, ex.unc, ex.hash, got,
                (got == ex.hash) ? "true" : "false");
}

struct MclaRebaseRegion {
  uint32_t vbase, pbase, size;
};
constexpr int kMclaRebaseMax = 24;
MclaRebaseRegion g_mclaRebaseMap[kMclaRebaseMax] = {};
int g_mclaRebaseCount = 0;

constexpr int kMclaGuestRebaseMax = 32;

static MclaRebaseRegion s_gGuestRebase[kMclaGuestRebaseMax] = {};
static int s_gGuestRebaseCount = 0;
static uint32_t s_gGuestRebaseTbl = 0;
static uint16_t s_gGuestRebaseCountA = 0, s_gGuestRebaseCountB = 0;

static MclaRebaseRegion s_mclaJobMap[kMclaRebaseMax] = {};
static int s_mclaJobMapCount = 0;

extern uint32_t g_mclaNestedPlaceObj[];
extern int g_mclaNestedPlaceN;

static uint32_t s_gRebaseTable = 0;
static std::atomic<uint32_t> s_maxInflateOut{0};

static void MclaRebuildAnswerMap()
{
  int n = 0;
  for (int i = 0; i < s_gGuestRebaseCount && n < kMclaRebaseMax; ++i)
    g_mclaRebaseMap[n++] = s_gGuestRebase[i];
  for (int i = 0; i < s_mclaJobMapCount && n < kMclaRebaseMax; ++i)
  {
    bool covered = false;
    for (int j = 0; j < s_gGuestRebaseCount; ++j)
      if (s_gGuestRebase[j].vbase == s_mclaJobMap[i].vbase)
      {
        covered = true;
        break;
      }
    if (!covered)
      g_mclaRebaseMap[n++] = s_mclaJobMap[i];
  }

  const int want = s_gGuestRebaseCount + s_mclaJobMapCount;
  if (want > kMclaRebaseMax)
    MCLA_LOG_WARN("REBASE-MERGE-TRUNCATED kept={} want={} guestRows={} "
                  "jobRows={} cap={}",
                  n, want, s_gGuestRebaseCount, s_mclaJobMapCount,
                  kMclaRebaseMax);
  g_mclaRebaseCount = n;
}

static void MclaCaptureGuestRebaseTable(uint32_t tbl)
{
  if (tbl == 0u || tbl == 0xCDCDCDCDu || tbl == 0xFFFFFFFFu)
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint16_t cA = 0, cB = 0;
  if (!mem.ReadU16BE(tbl + 0u, &cA))
    return;
  if (!mem.ReadU16BE(tbl + 2u, &cB))
    return;
  const uint32_t total = static_cast<uint32_t>(cA) + static_cast<uint32_t>(cB);
  if (total == 0u || total > static_cast<uint32_t>(kMclaGuestRebaseMax))
    return;
  MclaRebaseRegion rows[kMclaGuestRebaseMax] = {};
  for (uint32_t i = 0; i < total; ++i)
  {
    const uint32_t e = tbl + 4u + i * 12u;
    if (!mem.ReadU32BE(e + 0u, &rows[i].vbase))
      return;
    if (!mem.ReadU32BE(e + 4u, &rows[i].pbase))
      return;
    if (!mem.ReadU32BE(e + 8u, &rows[i].size))
      return;
  }
  bool changed = (tbl != s_gGuestRebaseTbl) || (cA != s_gGuestRebaseCountA) ||
                 (cB != s_gGuestRebaseCountB) ||
                 (total != static_cast<uint32_t>(s_gGuestRebaseCount));
  for (uint32_t i = 0; i < total && !changed; ++i)
    changed = (rows[i].vbase != s_gGuestRebase[i].vbase) ||
              (rows[i].pbase != s_gGuestRebase[i].pbase) ||
              (rows[i].size != s_gGuestRebase[i].size);
  if (!changed)
    return;
  for (uint32_t i = 0; i < total; ++i)
    s_gGuestRebase[i] = rows[i];
  s_gGuestRebaseCount = static_cast<int>(total);
  s_gGuestRebaseTbl = tbl;
  s_gGuestRebaseCountA = cA;
  s_gGuestRebaseCountB = cB;
  MclaRebuildAnswerMap();
  const MclaRebaseRegion &e0 = s_gGuestRebase[0];
  const MclaRebaseRegion &e1 =
      (s_gGuestRebaseCount > 1) ? s_gGuestRebase[1] : s_gGuestRebase[0];
  MCLA_LOG_WARN("GUEST-REBASE-TBL tbl={:08X} countA={} countB={} n={} "
                "e0=[{:08X} {:08X} {:08X}] e1=[{:08X} {:08X} {:08X}] "
                "jobRows={} answerRows={}",
                tbl, cA, cB, s_gGuestRebaseCount, e0.vbase, e0.pbase, e0.size,
                e1.vbase, e1.pbase, e1.size, s_mclaJobMapCount,
                g_mclaRebaseCount);
}

static uint32_t MclaXsfChainTotalUnc(const uint8_t *pkg, size_t len,
                                      int *framesOut)
{
  size_t src = 20;
  uint64_t total = 0;
  int nf = 0;
  while (src + 2 <= len)
  {
    const uint8_t b0 = pkg[src];
    int hdr = 2;
    uint32_t frameUnc = 0x8000u;
    uint32_t pay = 0;
    if (b0 == 0xFFu)
    {
      if (src + 5 > len)
        break;
      hdr = 5;
      frameUnc = (static_cast<uint32_t>(pkg[src + 1]) << 8) |
                 static_cast<uint32_t>(pkg[src + 2]);
      pay = (static_cast<uint32_t>(pkg[src + 3]) << 8) |
            static_cast<uint32_t>(pkg[src + 4]);
    }
    else
    {
      pay = (static_cast<uint32_t>(b0) << 8) | static_cast<uint32_t>(pkg[src + 1]);
    }
    if (pay == 0u || src + static_cast<size_t>(hdr) + pay > len)
      break;
    total += frameUnc;
    ++nf;
    src += static_cast<size_t>(hdr) + pay;
  }
  if (framesOut)
    *framesOut = nf;
  return static_cast<uint32_t>(total);
}

static bool MclaXsfChainProbe(uint32_t pkg, uint32_t *totalUnc, int *frames,
                              std::vector<uint8_t> *decoded)
{
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  std::vector<uint8_t> raw(0x400000);
  uint64_t got = 0;
  if (!vfs.OpenFile("xarchive_cache.rpf", fh))
    return false;
  const bool rd = vfs.ReadFileAt(fh, pkg, raw.data(), 0x400000, got) && got >= 24;
  vfs.CloseFile(fh);
  if (!rd)
    return false;
  if (MclaBE(raw.data()) != 0x05435352u)
    return false;
  const uint32_t declared = MclaBE(raw.data() + 16u);
  int nf = 0;
  const uint32_t total = MclaXsfChainTotalUnc(raw.data(),
                                               static_cast<size_t>(got), &nf);
  if (total == 0u)
    return false;
  if (totalUnc)
    *totalUnc = total;
  if (frames)
    *frames = nf;
  if (!decoded)
    return true;
  if (total > declared)
  {
    raw[16] = static_cast<uint8_t>(total >> 24);
    raw[17] = static_cast<uint8_t>(total >> 16);
    raw[18] = static_cast<uint8_t>(total >> 8);
    raw[19] = static_cast<uint8_t>(total);
  }
  decoded->clear();
  return mcla_lzx::host_decode_ui_xsf(raw.data(), static_cast<size_t>(got),
                                       *decoded, kXcWindowBits) == 2;
}

static bool MclaPlaceContainerAtGuestAddr(uint32_t obj)
{
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (obj == 0u || obj == 0xCDCDCDCDu)
    return false;

  static std::atomic<uint32_t> s_placeDoneObj{0};
  if (s_placeDoneObj.load() == obj)
    return true;
  if (s_gGuestRebaseCount <= 0)
  {
    MCLA_LOG_WARN("PLACE-CONTAINER SKIPPED reason=NO-GUEST-TABLE obj={:08X}",
                  obj);
    return false;
  }

  int owner = -1;
  for (int i = 0; i < s_gGuestRebaseCount; ++i)
  {
    const auto &r = s_gGuestRebase[i];
    if (r.size == 0u || r.pbase == 0u)
      continue;
    if (obj >= r.pbase && obj < r.pbase + r.size)
    {
      owner = i;
      break;
    }
  }
  if (owner < 0)
  {
    MCLA_LOG_WARN("PLACE-CONTAINER SKIPPED reason=OBJ-NOT-IN-GUEST-TABLE "
                  "obj={:08X} rows={}",
                  obj, s_gGuestRebaseCount);
    return false;
  }
  const uint32_t vbase = s_gGuestRebase[owner].vbase +
                         (obj - s_gGuestRebase[owner].pbase);

  uint64_t cover = 0;
  for (int i = 0; i < s_gGuestRebaseCount; ++i)
    cover += s_gGuestRebase[i].size;

  static constexpr uint32_t kUiPkgs[] = {0x000A0000u, 0x64CB0000u,
                                         0x64980000u, 0x64CA3000u,
                                         0x6496F000u};

  uint32_t chosen = 0u;
  uint32_t chainTotal = 0u;
  int chosenFrames = 0;
  for (uint32_t p : kUiPkgs)
  {
    uint32_t tot = 0u;
    int fr = 0;
    if (!MclaXsfChainProbe(p, &tot, &fr, nullptr))
      continue;
    MCLA_LOG_WARN("PLACE-CONTAINER-CAND pkg={:08X} chainUnc={} frames={} "
                  "cover={} exact={}",
                  p, tot, fr, static_cast<uint32_t>(cover),
                  (tot == cover) ? 1 : 0);
    if (tot == cover)
    {
      chosen = p;
      chainTotal = tot;
      chosenFrames = fr;
      break;
    }
    if (chosen == 0u && tot <= cover && tot > chainTotal)
    {
      chosen = p;
      chainTotal = tot;
      chosenFrames = fr;
    }
  }
  if (chosen == 0u)
  {
    MCLA_LOG_WARN("PLACE-CONTAINER SKIPPED reason=NO-USABLE-PACKAGE obj={:08X} "
                  "cover={}",
                  obj, static_cast<uint32_t>(cover));
    return false;
  }
  std::vector<uint8_t> blob;
  uint32_t tot2 = 0u;
  int fr2 = 0;
  if (!MclaXsfChainProbe(chosen, &tot2, &fr2, &blob) || blob.empty())
  {
    MCLA_LOG_WARN("PLACE-CONTAINER SKIPPED reason=DECODE-FAILED pkg={:08X}",
                  chosen);
    return false;
  }

  int order[kMclaGuestRebaseMax] = {};
  int nOrder = 0;
  for (int i = 0; i < s_gGuestRebaseCount && nOrder < kMclaGuestRebaseMax; ++i)
    order[nOrder++] = i;
  for (int i = 1; i < nOrder; ++i)
  {
    const int t = order[i];
    int j = i - 1;
    while (j >= 0 && s_gGuestRebase[order[j]].vbase > s_gGuestRebase[t].vbase)
    {
      order[j + 1] = order[j];
      --j;
    }
    order[j + 1] = t;
  }
  uint32_t virt = vbase;
  uint32_t band = vbase & 0xF0000000u;
  size_t boff = 0;
  uint64_t placed = 0;
  int rowsUsed = 0;
  uint32_t gapAt = 0u;
  bool gap = false;
  while (boff < blob.size())
  {

    int hit = -1;
    for (int k = 0; k < nOrder; ++k)
    {
      const auto &r = s_gGuestRebase[order[k]];
      if (r.size == 0u || r.pbase == 0u)
        continue;
      if ((r.vbase & 0xF0000000u) != band)
        continue;
      if (virt >= r.vbase && virt < r.vbase + r.size)
      {
        hit = order[k];
        break;
      }
    }
    if (hit < 0)
    {

      bool hole = false;
      int next = -1;
      for (int k = 0; k < nOrder; ++k)
      {
        const auto &r = s_gGuestRebase[order[k]];
        if (r.size == 0u || r.pbase == 0u)
          continue;
        const uint32_t rb = r.vbase & 0xF0000000u;
        if (rb == band)
        {
          if (r.vbase > virt)
            hole = true;
        }
        else if (rb > band)
        {
          if (next < 0 || r.vbase < s_gGuestRebase[next].vbase)
            next = order[k];
        }
      }
      if (hole || next < 0)
      {
        gap = true;
        gapAt = virt;
        break;
      }

      band = s_gGuestRebase[next].vbase & 0xF0000000u;
      virt = s_gGuestRebase[next].vbase;
      continue;
    }
    const auto &r = s_gGuestRebase[hit];
    const uint32_t off = virt - r.vbase;
    uint64_t take = r.size - off;
    if (take > static_cast<uint64_t>(blob.size() - boff))
      take = static_cast<uint64_t>(blob.size() - boff);
    if (!mem.WriteBytes(r.pbase + off, blob.data() + boff,
                        static_cast<uint32_t>(take)))
    {
      MCLA_LOG_WARN("PLACE-CONTAINER WRITE-FAIL phys={:08X} n={}",
                    r.pbase + off, static_cast<uint32_t>(take));
      break;
    }
    boff += static_cast<size_t>(take);
    virt += static_cast<uint32_t>(take);
    placed += take;
    ++rowsUsed;
  }

  uint32_t head = 0, p12 = 0, p24 = 0, p56 = 0;
  uint16_t p16 = 0, p50 = 0, p60 = 0;
  (void)mem.ReadU32BE(obj + 0u, &head);
  (void)mem.ReadU32BE(obj + 12u, &p12);
  (void)mem.ReadU16BE(obj + 16u, &p16);
  (void)mem.ReadU32BE(obj + 24u, &p24);
  (void)mem.ReadU16BE(obj + 50u, &p50);
  (void)mem.ReadU32BE(obj + 56u, &p56);
  (void)mem.ReadU16BE(obj + 60u, &p60);
  MCLA_LOG_WARN("PLACE-CONTAINER #{} obj={:08X} vbase={:08X} pkg={:08X} "
                "bytes={} cover={} chainUnc={} frames={} rows={} placed={} "
                "gap={} gapAt={:08X} head={:08X} p12={:08X} p16={} p24={:08X} "
                "p50={} p56={:08X} p60={}",
                1, obj, vbase, chosen, static_cast<uint32_t>(blob.size()),
                static_cast<uint32_t>(cover), tot2, fr2, rowsUsed, placed,
                gap ? 1 : 0, gapAt, head, p12, static_cast<uint32_t>(p16), p24,
                static_cast<uint32_t>(p50), p56, static_cast<uint32_t>(p60));
  if (!gap && placed == blob.size())
    s_placeDoneObj.store(obj);

  {
    std::string rows;
    for (int i = 0; i < s_gGuestRebaseCount && i < 20; ++i)
    {
      rows += " r" + std::to_string(i) + "=[";
      char b[64];
      (void)snprintf(b, sizeof(b), "%08X:%08X:%08X", s_gGuestRebase[i].vbase,
                      s_gGuestRebase[i].pbase, s_gGuestRebase[i].size);
      rows += b;
      rows += "]";
    }
    MCLA_LOG_WARN("GUEST-REBASE-ROWS n={} rows={}", s_gGuestRebaseCount, rows);
  }

  return !gap && placed == blob.size();
}

PPC_FUNC_IMPL(__imp__sub_825EF238);
static std::atomic<uint32_t> s_hEF238{0};
static std::atomic<uint32_t> s_hEF238Place{0};
extern "C" void __imp__sub_825EF238(PPCContext &, uint8_t *);
PPC_FUNC(sub_825EF238)
{
  if (MclaNoHostServe(16)) { __imp__sub_825EF238(ctx, base); return; }
  const uint32_t n = s_hEF238.fetch_add(1) + 1;
  const uint32_t grp = ctx.r4.u32;
  if (grp != 0u && grp != 0xCDCDCDCDu && grp != 0xFFFFFFFFu)
  {
    uint32_t tbl = 0;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    if (mem.ReadU32BE(grp + 0u, &tbl))
      MclaCaptureGuestRebaseTable(tbl);

    const uint32_t pn = s_hEF238Place.fetch_add(1) + 1;
    if (pn <= 4 && ctx.r3.u32 != 0u && ctx.r3.u32 != 0xCDCDCDCDu)
    {
      uint32_t head = 0;
      const bool already = mem.ReadU32BE(ctx.r3.u32 + 0u, &head) &&
                           head == 0x44495500u;
      if (!already)
        (void)MclaPlaceContainerAtGuestAddr(ctx.r3.u32);
    }
  }
  if (n <= 4)
    MCLA_LOG_WARN("PLACE-ENTRY #{} grp={:08X} lr={:08X}", n, grp,
                  static_cast<uint32_t>(ctx.lr));
  __imp__sub_825EF238(ctx, base);
}

static void MclaPublishGuestRebaseTable()
{
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const int nmap = g_mclaRebaseCount;
  if (nmap <= 0 || nmap > kMclaRebaseMax)
    return;
  if (s_gRebaseTable == 0)
  {
    s_gRebaseTable = mem.Alloc(static_cast<size_t>(kMclaRebaseMax) * 12u + 16u,
                               16);
  }
  if (s_gRebaseTable == 0)
    return;

  (void)mem.WriteU32BE(s_gRebaseTable + 0,
                       static_cast<uint32_t>(nmap) << 16);
  for (int i = 0; i < nmap; ++i)
  {
    const uint32_t e =
        s_gRebaseTable + 4u + static_cast<uint32_t>(i) * 12u;
    (void)mem.WriteU32BE(e + 0, g_mclaRebaseMap[i].vbase);
    (void)mem.WriteU32BE(e + 4, g_mclaRebaseMap[i].pbase);
    (void)mem.WriteU32BE(e + 8, g_mclaRebaseMap[i].size);
  }
  MCLA_LOG_WARN("REBASE-TABLE @{:08X} n={} (D828-form vbase/pbase/size) "
                "src={} guestTbl={:08X} guestRows={} jobRows={}",
                s_gRebaseTable, nmap,
                (s_gGuestRebaseCount > 0) ? "guest+job" : "job",
                s_gGuestRebaseTbl, s_gGuestRebaseCount, s_mclaJobMapCount);
}

static bool MclaArmRebaseCtx(uint32_t rebaseCtx)
{
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  for (uint32_t off = 0; off < 64; off += 4)
    (void)mem.WriteU32BE(rebaseCtx + off, 0);
  if (s_gRebaseTable == 0)
    return false;
  (void)mem.WriteU32BE(rebaseCtx + 0, s_gRebaseTable);
  return true;
}

static bool MclaPlaceWouldFatal(uint32_t obj, bool armed)
{
  static const bool gate = [] {
    const char *e = std::getenv("MCLA_RSC_PLACE_GATE");
    return !(e && e[0] == '0');
  }();
  if (armed || !gate)
    return false;
  uint32_t p24 = 0;
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(obj + 24, &p24);
  if (p24 == 0)
    return false;
  MCLA_LOG_WARN("RSC-PLACE-NOCTX obj={:08X} +24={:08X} nmap={} guestRows={} jobRows={} "
                "- empty range table; guest sub_821D2378 would fatal, place skipped",
                obj, p24, g_mclaRebaseCount, s_gGuestRebaseCount, s_mclaJobMapCount);
  return true;
}

static bool MclaIsPstreamVirtual(uint32_t p)
{
  return p >= 0x50000000u && p < 0x70000000u;
}

bool MclaPtrInRebaseMap(uint32_t p)
{
  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax; ++i)
  {
    const uint32_t vb = g_mclaRebaseMap[i].vbase;
    const uint32_t pb = g_mclaRebaseMap[i].pbase;
    const uint32_t sz = g_mclaRebaseMap[i].size;
    if (sz == 0)
      continue;
    if (p >= vb && p < vb + sz)
      return true;
    if (p >= pb && p < pb + sz)
      return true;
  }
  return false;
}

static std::mutex g_job2PbaseSeenMtx;
static std::unordered_set<uint32_t> g_job2PbaseSeen;
static void MclaNoteJob2Pbase(uint32_t pbase) {
  if (pbase >= 0xB0000000u && pbase < 0xC0000000u) {
    std::lock_guard<std::mutex> lk(g_job2PbaseSeenMtx);
    g_job2PbaseSeen.insert(pbase);
  }
}
static bool MclaIsCurrentJob2Pbase(uint32_t outPtr)
{
  if (outPtr < 0xB0000000u || outPtr >= 0xC0000000u)
    return false;

  for (int i = 0; i < s_mclaJobMapCount && i < kMclaRebaseMax; ++i)
    if (s_mclaJobMap[i].pbase == outPtr && s_mclaJobMap[i].size != 0)
      return true;
  {
    std::lock_guard<std::mutex> lk(g_job2PbaseSeenMtx);
    if (g_job2PbaseSeen.count(outPtr))
      return true;
  }
  return false;
}

bool MclaPtrIsKnownPhys(uint32_t p)
{

  return p >= 0x80000000u;
}

bool MclaPtrIsGateBad(uint32_t p)
{
  if (p == 0 || p == 0xFFFFFFFFu)
    return false;
  if (p == 0xCDCDCDCDu || (p & 0xFFFFFF00u) == 0xCDCD0000u)
    return false;
  if (MclaIsPstreamVirtual(p))
    return !MclaPtrInRebaseMap(p);
  if (MclaPtrIsKnownPhys(p))
    return false;
  if (MclaPtrInRebaseMap(p))
    return false;
  return true;
}

static int MclaCensusSwfcChildren(auto &mem, uint32_t *outPtrs, uint32_t *outVts,
                                   int maxOut) {
  static const uint32_t kScan[] = {
      0xB7B41000u, 0xB7981000u, 0xB79A1000u, 0xB79B1000u, 0xB7B61000u,
      0xB7B69000u, 0xB7B71000u, 0xB79C1000u, 0xB79C7000u, 0xB79E1000u,
      0xB7001000u, 0xB7021000u, 0xB7041000u, 0xB7061000u, 0xB7081000u,
      0xB70A1000u, 0xB70C1000u, 0xB70E1000u, 0xB7101000u,
      0xB7996E00u, 0xB7996E40u,
      0xB7B6D9B0u, 0xB7B6D9B4u,
      0xB79B0C20u,
  };
  int n = 0;
  uint32_t seen[16] = {0};

  {
    uint32_t aw[16] = {0};
    for (int i = 0; i < 16; ++i)
      (void)mem.ReadU32BE(0xB7B6D9B4u + static_cast<uint32_t>(i * 4), &aw[i]);
    MCLA_LOG_WARN("W25-ARR-DUMP B7B6D9B4 "
                  "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                  aw[0], aw[1], aw[2], aw[3], aw[4], aw[5], aw[6], aw[7],
                  aw[8], aw[9], aw[10], aw[11], aw[12], aw[13], aw[14],
                  aw[15]);
  }

  {
    uint32_t p24 = 0, lw[8] = {0};
    (void)mem.ReadU32BE(0xB7B41000u + 24u, &p24);
    for (int i = 0; i < 8; ++i)
      (void)mem.ReadU32BE(0xB79B0C20u + static_cast<uint32_t>(i * 4), &lw[i]);
    MCLA_LOG_WARN("W26-PLUS24-HEAD obj+24={:08X} B79B0C20="
                  "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                  p24, lw[0], lw[1], lw[2], lw[3], lw[4], lw[5], lw[6], lw[7]);
  }
  for (uint32_t base : kScan) {

    const uint32_t span =
        (base == 0xB7B6D9B0u || base == 0xB7B6D9B4u) ? 0x80u
        : (base == 0xB7996E00u || base == 0xB7996E40u) ? 0x80u
                                                        : 0x800u;
    for (uint32_t off = 0; off + 4 <= span && n < maxOut; off += 4) {
      uint32_t a = 0, vt = 0;
      if (!mem.ReadU32BE(base + off, &a))
        break;

      uint32_t obj = 0;
      if ((a & 0xFFFF0000u) == 0x82080000u) {
        obj = base + off;
        vt = a;
      } else if (a >= 0x80000000u && a < 0xC0000000u && a != 0xCDCDCDCDu &&
                 a != 0xFFFFFFFFu && mem.ReadU32BE(a, &vt) &&
                 (vt & 0xFFFF0000u) == 0x82080000u) {
        obj = a;
      } else {
        continue;
      }
      bool dup = false;
      for (int i = 0; i < n; ++i)
        if (seen[i] == obj)
          dup = true;
      if (dup)
        continue;
      seen[n] = obj;
      if (outPtrs)
        outPtrs[n] = obj;
      if (outVts)
        outVts[n] = vt;
      uint32_t w[6] = {0};
      for (int k = 0; k < 6; ++k)
        (void)mem.ReadU32BE(obj + static_cast<uint32_t>(k * 4), &w[k]);
      MCLA_LOG_WARN("W25-CHILD-CENSUS #{} obj={:08X} vt={:08X} "
                    "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] "
                    "scanBase={:08X}+{:02X}",
                    n, obj, vt, w[0], w[1], w[2], w[3], w[4], w[5], base,
                    off);
      ++n;
    }
  }
  return n;
}

extern "C" void __imp__sub_821D5E10(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_8244FF20(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_82460370(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_82461530(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_824619C0(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_82461E68(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_82461B98(PPCContext &ctx, uint8_t *base);
static std::atomic<uint32_t> s_guestInflaterR3{0};
static std::atomic<uint32_t> s_xmemCtx{0};
static std::atomic<uint32_t> s_joinSlotAddr{0};

void MclaCompleteRscRebaseBeforePlace(uint32_t obj);

bool MclaW32OpenConstructWalk(uint32_t obj, uint32_t stack, bool redispatch);
template <typename Mem>
static bool MclaIsValidXMemCtx(Mem &mem, uint32_t ctx) {
  if (ctx < 0x10000u || ctx == 0xCDCDCDCDu || ctx == 0xFFFFFFFFu ||
      (ctx >= 0x82000000u && ctx < 0x83000000u))
    return false;
  uint32_t c0 = 0, c1 = 0;
  return mem.ReadU32BE(ctx + 0u, &c0) && mem.ReadU32BE(ctx + 4u, &c1) &&
         c0 == 0x76C3F251u && c1 == 1u;
}

static uint32_t MclaXcFreshCtx(auto &mem, uint32_t stack) {
  static std::mutex s_xcMtx;
  static uint32_t s_xcCtx = 0;
  std::lock_guard<std::mutex> lk(s_xcMtx);

  constexpr uint32_t kXcCtxBytes = 0x38000u;
  if (s_xcCtx == 0)
    s_xcCtx = mem.Alloc(kXcCtxBytes, 16);
  if (!s_xcCtx)
    return 0;

  {
    std::vector<uint8_t> z(kXcCtxBytes, 0);
    (void)mem.WriteBytes(s_xcCtx, z.data(), kXcCtxBytes);
  }

  PPCContext p{};
  p.r1.u64 = stack ? stack : 0x006D8EC0u;
  p.r13.u64 = mcla::boot::HostSynthR13();
  p.r3.u64 = 0u;
  p.r4.u64 = 1u;
  p.r5.u64 = s_xcCtx;
  p.r6.u64 = 0u;
  p.lr = 0x821BC380u;
  __imp__sub_82460370(p, mcla::kernel::g_memory.base);
  return s_xcCtx;
}

static uint32_t MclaXcDecodeGuestFrames(auto &mem, uint32_t pkgBounce,
                                        uint32_t pkgSz, uint32_t dest,
                                        uint32_t destCap, uint32_t stack) {
  if (!pkgBounce || !dest || destCap < 16)
    return 0;
  uint32_t ph[6] = {0};
  for (int i = 0; i < 6; ++i)
    (void)mem.ReadU32BE(pkgBounce + static_cast<uint32_t>(i * 4), &ph[i]);
  uint32_t payloadOff = 0;
  uint32_t wantOut = destCap;
  uint32_t compLimit = 0;
  if (ph[0] == 0x05435352u && ph[3] == kXCompressMagic) {
    payloadOff = 20u;
    if (ph[4] > 16u && ph[4] < 0x400000u)
      compLimit = ph[4];
  } else if (ph[0] == kXCompressMagic) {
    payloadOff = 8u;
    if (ph[1] > 16u && ph[1] < 0x400000u)
      wantOut = ph[1];
  } else {
    return 0;
  }
  if (wantOut > destCap)
    wantOut = destCap;

  uint32_t src = pkgBounce + payloadOff;
  uint32_t srcLeft = (pkgSz > payloadOff) ? (pkgSz - payloadOff) : 0;
  if (compLimit > 0 && compLimit < srcLeft)
    srcLeft = compLimit;
  if (srcLeft < 4)
    return 0;

  {
    uint8_t peek[32] = {0};
    (void)mem.ReadBytes(src, peek, 32);
    uint32_t be[8] = {0};
    for (int i = 0; i < 8; ++i)
      be[i] = MclaBE(peek + i * 4);
    MCLA_LOG_WARN("W27-XC-FRAMES src={:08X} left={} wantOut={} "
                  "head=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X}]",
                  src, srcLeft, wantOut, be[0], be[1], be[2], be[3], be[4],
                  be[5], be[6], be[7]);
  }

  static std::mutex s_xcDecMtx;
  std::lock_guard<std::mutex> dlock(s_xcDecMtx);
  static uint32_t s_xcSt = 0;
  static uint32_t s_xcProd = 0;
  if (s_xcSt == 0)
    s_xcSt = mem.Alloc(32, 16);
  if (s_xcProd == 0)
    s_xcProd = mem.Alloc(32, 16);
  if (!s_xcSt || !s_xcProd)
    return 0;

  uint32_t produced = 0;
  int frameN = 0;
  int failN = 0;
  const uint32_t xcCtx = MclaXcFreshCtx(mem, stack);
  if (!xcCtx)
    return 0;
  while (srcLeft >= 2 && produced < wantOut && frameN < 256) {
    uint8_t hb[8] = {0};
    if (!mem.ReadBytes(src, hb, 8))
      break;
    uint32_t hdr = 0;
    uint32_t uncomp = 0;
    uint32_t payLen = 0;
    uint32_t hdrSz = 0;
    if (hb[0] == 0xFF) {
      if (srcLeft < 5)
        break;
      hdrSz = 5;
      uncomp = (uint32_t(hb[1]) << 8) | uint32_t(hb[2]);
      payLen = (uint32_t(hb[3]) << 8) | uint32_t(hb[4]);
    } else {
      hdrSz = 2;
      uncomp = 0x8000u;
      payLen = (uint32_t(hb[0]) << 8) | uint32_t(hb[1]);
    }
    hdr = MclaBE(hb);
    const uint32_t frameTotal = payLen + hdrSz;
    if (payLen == 0 || frameTotal > srcLeft + 16u) {
      MCLA_LOG_WARN("W27-XC-FRAME-BAD #{} src={:08X} hdr={:08X} payLen={} "
                    "srcLeft={} hdrSz={}",
                    frameN, src, hdr, payLen, srcLeft, hdrSz);
      break;
    }
    const uint32_t outRoom = wantOut - produced;
    const uint32_t tryOut = (uncomp > 0 && uncomp < outRoom) ? uncomp : outRoom;
    if (tryOut < 16)
      break;

    uint32_t frameOut = 0;
    uint32_t ret = 0;
    const uint32_t ctx = xcCtx;
    (void)mem.WriteU32BE(s_xcProd + 0, 0);
    (void)mem.WriteU32BE(s_xcSt + 0, tryOut);
    (void)mem.WriteU32BE(s_xcSt + 4, payLen);

    auto *fn = mcla::kernel::g_memory.FindFunction(0x82461530u);
    if (!fn) {
      MCLA_LOG_WARN("W27-XC-NOFN 82461530 missing");
      return 0;
    }
    PPCContext p{};
    p.r1.u64 = stack ? stack : 0x006D8EC0u;
    p.r13.u64 = mcla::boot::HostSynthR13();
    p.r3.u64 = ctx + 20u;
    p.r4.u64 = uncomp ? uncomp : tryOut;
    p.r5.u64 = src + hdrSz;
    p.r6.u64 = payLen;
    p.r7.u64 = dest + produced;
    p.r8.u64 = tryOut;
    p.r9.u64 = s_xcProd;
    p.lr = 0x821BC380u;
    fn(p, mcla::kernel::g_memory.base);
    ret = p.r3.u32;
    (void)mem.ReadU32BE(s_xcProd + 0, &frameOut);
    if (frameN < 12 || (frameN % 32) == 0) {
      uint32_t dh[4] = {0};
      for (int k = 0; k < 4; ++k)
        (void)mem.ReadU32BE(dest + produced + static_cast<uint32_t>(k * 4),
                            &dh[k]);
      MCLA_LOG_WARN("W27-XC-FRAME #{} src={:08X} hdr={:08X} hdrSz={} "
                    "payLen={} uncomp={} ret={:08X} frameOut={} "
                    "dest+prod={:08X} head=[{:08X} {:08X} {:08X} {:08X}]",
                    frameN, src, hdr, hdrSz, payLen, uncomp, ret, frameOut,
                    dest + produced, dh[0], dh[1], dh[2], dh[3]);
    }
    if (ret != 0 || frameOut == 0) {
      ++failN;

      src += frameTotal;
      srcLeft -= frameTotal;
      ++frameN;
      if (failN >= 8 && produced == 0)
        break;
      continue;
    }
    produced += frameOut;
    src += frameTotal;
    srcLeft -= (frameTotal <= srcLeft) ? frameTotal : srcLeft;
    ++frameN;
  }

  uint32_t dh[8] = {0};
  for (int k = 0; k < 8; ++k)
    (void)mem.ReadU32BE(dest + static_cast<uint32_t>(k * 4), &dh[k]);
  uint32_t mid = 0;
  if (produced > 64)
    (void)mem.ReadU32BE(dest + 32, &mid);
  MCLA_LOG_WARN("W27-XC-FRAMES-DONE frames={} failN={} produced={} "
                "wantOut={} dest={:08X} head=[{:08X} {:08X} {:08X} {:08X} "
                "{:08X} {:08X} {:08X} {:08X}] mid32={:08X}",
                frameN, failN, produced, wantOut, dest, dh[0], dh[1], dh[2],
                dh[3], dh[4], dh[5], dh[6], dh[7], mid);
  return produced;
}

template <typename Mem>
static void MclaXcSoftResetStream(Mem &mem, uint32_t ctx) {
  if (!MclaIsValidXMemCtx(mem, ctx))
    return;
  uint32_t srcBase = 0, dstBase = 0;
  (void)mem.ReadU32BE(ctx + 20u + 12264u, &srcBase);
  (void)mem.ReadU32BE(ctx + 20u + 12276u, &dstBase);
  for (uint32_t off = 12264u; off <= 12304u; off += 4)
    (void)mem.WriteU32BE(ctx + 20u + off, 0);
  if (srcBase != 0)
    (void)mem.WriteU32BE(ctx + 20u + 12264u, srcBase);
  if (dstBase != 0)
    (void)mem.WriteU32BE(ctx + 20u + 12276u, dstBase);
  (void)mem.WriteU32BE(ctx + 4u, 1);
}

static uint32_t MclaXcDecodeFullStream(auto &mem, uint32_t pkgBounce,
                                       uint32_t pkgSz, uint32_t dest,
                                       uint32_t destCap, uint32_t stack,
                                       bool forceFresh = false) {
  if (!pkgBounce || !dest || destCap < 16)
    return 0;
  uint32_t ph[6] = {0};
  for (int i = 0; i < 6; ++i)
    (void)mem.ReadU32BE(pkgBounce + static_cast<uint32_t>(i * 4), &ph[i]);
  uint32_t payloadOff = 20u;
  uint32_t tryOut = destCap;
  uint32_t hint = 0;
  uint32_t compLimit = 0;
  if (ph[0] == 0x05435352u && ph[3] == kXCompressMagic) {
    payloadOff = 20u;
    if (ph[4] > 16u && ph[4] < 0x400000u) {
      hint = ph[4];
      compLimit = ph[4];
    }
  } else if (ph[0] == kXCompressMagic) {
    payloadOff = 8u;
    if (ph[1] > 16u && ph[1] < 0x400000u)
      hint = ph[1];
  } else {
    return 0;
  }

  if (destCap > hint)
    tryOut = destCap;
  else if (hint > 16u)
    tryOut = hint;
  if (tryOut > destCap)
    tryOut = destCap;
  uint32_t srcN =
      (pkgSz > payloadOff + 8u) ? (pkgSz - payloadOff) : 0u;
  if (compLimit > 0 && compLimit < srcN)
    srcN = compLimit;
  if (srcN < 8)
    return 0;

  static std::mutex s_xcFullMtx;
  std::lock_guard<std::mutex> lk(s_xcFullMtx);
  static uint32_t s_sz = 0;
  if (s_sz == 0)
    s_sz = mem.Alloc(32, 16);
  if (!s_sz)
    return 0;

  (void)forceFresh;
  const uint32_t ctx = MclaXcFreshCtx(mem, stack);
  const bool warm = false;
  if (!ctx)
    return 0;

  uint32_t producedTotal = 0;
  uint32_t srcAdv = 0;
  const uint32_t srcBase = pkgBounce + payloadOff;
  for (int call = 0; call < 64 && producedTotal + 16 < tryOut; ++call) {
    const uint32_t srcLeft = (srcN > srcAdv) ? (srcN - srcAdv) : 0;
    if (srcLeft < 4)
      break;
    const uint32_t destRoom = tryOut - producedTotal;
    (void)mem.WriteU32BE(s_sz + 0, destRoom);
    (void)mem.WriteU32BE(s_sz + 4, srcLeft);
    if (call == 0) {
      std::vector<uint8_t> z(64, 0);
      (void)mem.WriteBytes(dest, z.data(), 64);
    }
    PPCContext p{};
    p.r1.u64 = stack ? stack : 0x006D8EC0u;
    p.r13.u64 = mcla::boot::HostSynthR13();
    p.r3.u64 = ctx;
    p.r4.u64 = dest + producedTotal;
    p.r5.u64 = s_sz + 0;
    p.r6.u64 = srcBase + srcAdv;
    p.r7.u64 = s_sz + 4;
    p.lr = 0x821D5EBCu;
    __imp__sub_8244FF20(p, mcla::kernel::g_memory.base);
    const uint32_t ret = p.r3.u32;
    uint32_t dSz = 0, sSz = 0;
    (void)mem.ReadU32BE(s_sz + 0, &dSz);
    (void)mem.ReadU32BE(s_sz + 4, &sSz);
    uint32_t dh[4] = {0};
    for (int k = 0; k < 4; ++k)
      (void)mem.ReadU32BE(dest + producedTotal + static_cast<uint32_t>(k * 4),
                          &dh[k]);

    uint32_t consumed = sSz;
    if (consumed == 0 || consumed > srcLeft) {

      const uint32_t alt = srcLeft - sSz;
      if (alt > 0 && alt <= srcLeft)
        consumed = alt;
    }
    if (call < 8 || (call % 8) == 0) {
      MCLA_LOG_WARN("W27-XC-FULL#{} ctx={:08X} warm={} dest+={} "
                    "src+={:08X} destRoom={} ret={:08X} dSz={} sSz={} "
                    "consumed={} head=[{:08X} {:08X} {:08X} {:08X}]",
                    call, ctx, warm ? 1 : 0, producedTotal,
                    srcBase + srcAdv, destRoom, ret, dSz, sSz, consumed,
                    dh[0], dh[1], dh[2], dh[3]);
    }

    if (call < 6) {
      uint32_t st[6] = {0};
      for (uint32_t i = 0; i < 6; ++i)
        (void)mem.ReadU32BE(ctx + 20u + 12264u + i * 4u, &st[i]);
      MCLA_LOG_WARN("F380-XCPOST #{} ctx={:08X} dstArg={:08X} dSz={} produced={} st=[{:08X} {:08X} "
                    "{:08X} {:08X} {:08X} {:08X}]",
                    call, ctx, dest + producedTotal, dSz, producedTotal, st[0], st[1], st[2], st[3],
                    st[4], st[5]);
    }
    if (dSz > 0 && dSz <= destRoom) {
      producedTotal += dSz;
    } else if (dSz > destRoom) {
      producedTotal = tryOut;
    }
    if (consumed == 0 && dSz == 0)
      break;
    srcAdv += consumed ? consumed : (dSz ? 4u : 0u);
    if (srcAdv >= srcN)
      break;

    if (warm)
      MclaXcSoftResetStream(mem, ctx);
  }
  uint32_t dh[8] = {0};
  for (int k = 0; k < 8; ++k)
    (void)mem.ReadU32BE(dest + static_cast<uint32_t>(k * 4), &dh[k]);
  MCLA_LOG_WARN("W27-XC-FULL-DONE ctx={:08X} warm={} dest={:08X} "
                "producedTotal={} tryOut={} srcAdv={} "
                "head=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                "{:08X}]",
                ctx, warm ? 1 : 0, dest, producedTotal, tryOut, srcAdv,
                dh[0], dh[1], dh[2], dh[3], dh[4], dh[5], dh[6], dh[7]);

  const bool entropyHead =
      dh[0] != 0 && dh[0] != 0xCDCDCDCDu &&
      (dh[0] & 0xFFFFFF00u) != 0x44365500u &&
      (dh[0] & 0xFFFFFF00u) != 0x44495500u && (dh[0] & 0xFFFFu) != 0x5500u &&
      dh[0] != 0x00019249u && dh[0] != 0x05435352u && dh[0] != 0x0FF512EFu;
  if (entropyHead && warm && ctx && srcN > 32) {
    const uint32_t j1DestSz = 7179940u;
    const uint32_t j1SrcSz = 7179936u;
    static uint32_t s_j1sz = 0;
    if (s_j1sz == 0)
      s_j1sz = mem.Alloc(32, 16);
    if (s_j1sz) {
      std::vector<uint8_t> z(64, 0);
      (void)mem.WriteBytes(dest, z.data(), 64);
      (void)mem.WriteU32BE(s_j1sz + 0, j1DestSz);
      (void)mem.WriteU32BE(s_j1sz + 4, j1SrcSz);
      (void)mem.WriteU32BE(ctx + 4u, 1);
      PPCContext p{};
      p.r1.u64 = stack ? stack : 0x006D8EC0u;
      p.r13.u64 = mcla::boot::HostSynthR13();
      p.r3.u64 = ctx;
      p.r4.u64 = dest;
      p.r5.u64 = s_j1sz + 0;
      p.r6.u64 = srcBase;
      p.r7.u64 = s_j1sz + 4;
      p.lr = 0x821D5EBCu;
      __imp__sub_8244FF20(p, mcla::kernel::g_memory.base);
      uint32_t jdSz = 0, jsSz = 0, jh[4] = {0};
      (void)mem.ReadU32BE(s_j1sz + 0, &jdSz);
      (void)mem.ReadU32BE(s_j1sz + 4, &jsSz);
      for (int k = 0; k < 4; ++k)
        (void)mem.ReadU32BE(dest + static_cast<uint32_t>(k * 4), &jh[k]);
      const bool j1live =
          (jh[0] & 0xFFFFFF00u) == 0x44365500u ||
          (jh[0] & 0xFFFFFF00u) == 0x44495500u ||
          (jh[0] & 0xFFFFu) == 0x5500u || jh[0] == 0x00019249u;
      MCLA_LOG_WARN(
          "W28-XC-J1CONV ctx={:08X} dest={:08X} ret dSz={} sSz={} "
          "head=[{:08X} {:08X} {:08X} {:08X}] live={}",
          ctx, dest, jdSz, jsSz, jh[0], jh[1], jh[2], jh[3],
          j1live ? 1 : 0);
      if (j1live) {

        uint32_t lim = jdSz;
        if (lim > destCap)
          lim = destCap;
        if (lim < 64)
          lim = 64;
        return lim;
      }
    }
  }
  const bool live = (dh[0] != 0 && dh[0] != 0xCDCDCDCDu &&
                     dh[0] != 0xFFFFFFFFu) ||
                    (dh[0] == 0 && dh[1] != 0 && dh[1] != 0xCDCDCDCDu) ||
                    (producedTotal > 64 && dh[0] != 0xCDCDCDCDu);
  return live ? producedTotal : 0;
}

static uint32_t MclaXcDecodeGuestInflate(auto &mem, uint32_t pkgBounce,
                                         uint32_t pkgSz, uint32_t dest,
                                         uint32_t destCap, uint32_t stack) {
  const uint32_t inflater = s_guestInflaterR3.load();
  if (!inflater || inflater < 0x80000000u || inflater == 0xCDCDCDCDu)
    return 0;
  if (!pkgBounce || !dest || destCap < 16)
    return 0;
  static std::mutex s_giMtx;
  std::lock_guard<std::mutex> lk(s_giMtx);
  static uint32_t s_giSt = 0;
  if (s_giSt == 0)
    s_giSt = mem.Alloc(64, 16);
  if (!s_giSt)
    return 0;
  const uint32_t srcOff = 12u;
  const uint32_t srcN =
      (pkgSz > srcOff + 16u) ? (pkgSz - srcOff) : 0x8000u;
  (void)mem.WriteU32BE(s_giSt + 0, srcN);
  (void)mem.WriteU32BE(s_giSt + 4, pkgBounce + srcOff);
  (void)mem.WriteU32BE(s_giSt + 8, 0);
  (void)mem.WriteU32BE(s_giSt + 12, destCap);
  (void)mem.WriteU32BE(s_giSt + 16, destCap);
  (void)mem.WriteU32BE(s_giSt + 20, dest);
  (void)mem.WriteU32BE(s_giSt + 24, 0);
  {
    std::vector<uint8_t> z(64, 0);
    (void)mem.WriteBytes(dest, z.data(), 64);
  }
  PPCContext p{};
  p.r1.u64 = stack ? stack : 0x006D8EC0u;
  p.r13.u64 = mcla::boot::HostSynthR13();
  p.r3.u64 = inflater;
  p.r4.u64 = s_giSt;
  p.lr = 0x821BC380u;
  __imp__sub_821D5E10(p, mcla::kernel::g_memory.base);
  uint32_t produced = 0, dh[8] = {0};
  (void)mem.ReadU32BE(s_giSt + 24, &produced);
  for (int k = 0; k < 8; ++k)
    (void)mem.ReadU32BE(dest + static_cast<uint32_t>(k * 4), &dh[k]);
  MCLA_LOG_WARN("W27-XC-INF r3={:08X} dest={:08X} destCap={} produced={} "
                "head=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                "{:08X}]",
                inflater, dest, destCap, produced, dh[0], dh[1], dh[2], dh[3],
                dh[4], dh[5], dh[6], dh[7]);
  const bool live = (dh[0] != 0 && dh[0] != 0xCDCDCDCDu &&
                     dh[0] != 0xFFFFFFFFu) ||
                    (dh[0] == 0 && dh[1] != 0 && dh[1] != 0xCDCDCDCDu);
  return live ? produced : 0;
}

struct MclaInflateR3Tally {
  std::mutex mtx;
  uint64_t total = 0;
  uint64_t rows = 0;
  uint64_t n = 0;
  std::unordered_set<uint32_t> infR3, w0, w1, w2, w3, w4, w5, w6, w7;
  std::unordered_set<uint32_t> xmemCtx, joinSlot, slot0, slot1, slot2, jentries;
};
static constexpr uint32_t kR3Head = 32;
static constexpr uint64_t kR3RowStride = 1024;
static constexpr size_t kR3SetCap = 16;

static void MclaCensusInflaterFamily(auto &mem, uint32_t infR3,
                                     uint32_t ord = 0) {
  uint32_t iw[8] = {0};
  if (infR3 && infR3 >= 0x80000000u && infR3 != 0xCDCDCDCDu) {
    for (int i = 0; i < 8; ++i)
      (void)mem.ReadU32BE(infR3 + static_cast<uint32_t>(i * 4), &iw[i]);
    uint32_t xctx = iw[0];
    if (xctx != 0 && xctx != 0xCDCDCDCDu)
      s_xmemCtx.store(xctx);
  }

  uint32_t jcount = 0, jentries = 0;
  (void)mem.ReadU32BE(0x8283D1A8u, &jcount);
  (void)mem.ReadU32BE(0x8283D1C4u, &jentries);
  uint32_t slotCand = s_joinSlotAddr.load();
  uint32_t slotWords[4] = {0};
  if (jentries && jcount) {
    for (uint32_t ji = 0; ji < 4 && ji < jcount; ++ji) {
      const uint32_t e = jentries + ji * 28u;
      uint32_t key = 0, obj = 0;
      (void)mem.ReadU32BE(e + 0, &key);
      (void)mem.ReadU32BE(e + 8, &obj);

      if (obj && obj >= 0x80000000u && obj != 0xCDCDCDCDu) {
        for (uint32_t idx = 0; idx < 4; ++idx) {
          const uint32_t slot = obj + 32u + idx * 4u;
          uint32_t p = 0;
          if (mem.ReadU32BE(slot, &p) && p >= 0x80000000u &&
              p != 0xCDCDCDCDu && p < 0xC0000000u) {
            uint32_t p0 = 0;
            if (mem.ReadU32BE(p, &p0) && MclaIsValidXMemCtx(mem, p0)) {
              if (slotCand == 0) {
                slotCand = slot;
                s_joinSlotAddr.store(slot);
                if (s_guestInflaterR3.load() == 0)
                  s_guestInflaterR3.store(p);
                if (s_xmemCtx.load() == 0)
                  s_xmemCtx.store(p0);
              }
              slotWords[0] = slot;
              slotWords[1] = p;
              slotWords[2] = p0;
            }
          }
        }
      }
    }
  }

  static MclaInflateR3Tally s_tally;
  uint64_t n = 0;
  bool printRow = false, printSummary = false;
  {

    std::lock_guard<std::mutex> lk(s_tally.mtx);
    n = ++s_tally.total;
    s_tally.infR3.insert(infR3);
    for (int i = 0; i < 8; ++i) {

      switch (i) {
      case 0: s_tally.w0.insert(iw[0]); break;
      case 1: s_tally.w1.insert(iw[1]); break;
      case 2: s_tally.w2.insert(iw[2]); break;
      case 3: s_tally.w3.insert(iw[3]); break;
      case 4: s_tally.w4.insert(iw[4]); break;
      case 5: s_tally.w5.insert(iw[5]); break;
      case 6: s_tally.w6.insert(iw[6]); break;
      default: s_tally.w7.insert(iw[7]); break;
      }
    }
    s_tally.xmemCtx.insert(s_xmemCtx.load());
    s_tally.joinSlot.insert(slotCand);
    s_tally.slot0.insert(slotWords[0]);
    s_tally.slot1.insert(slotWords[1]);
    s_tally.slot2.insert(slotWords[2]);
    s_tally.jentries.insert(jentries);

    if (ord != 0u)
      s_tally.n = ord;

    printRow = (n <= kR3Head) || ((n % kR3RowStride) == 0);
    if (printRow)
      ++s_tally.rows;

    printSummary = ((n & (n - 1)) == 0);
  }
  if (printRow) {
    MCLA_LOG_WARN("INFLATE-R3-CENSUS infR3={:08X} words=[{:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] "
                  "xmemCtx={:08X} joinSlot={:08X} slot=[{:08X} {:08X} {:08X}] "
                  "jentries={:08X}",
                  infR3, iw[0], iw[1], iw[2], iw[3], iw[4], iw[5], iw[6],
                  iw[7], s_xmemCtx.load(), slotCand, slotWords[0], slotWords[1],
                  slotWords[2], jentries);
  }
  if (printSummary) {

    uint64_t total = 0, rows = 0, nord = 0;
    size_t shownInfR3 = 0, shownJoinSlot = 0, shownJentries = 0;
    std::string sInfR3, sJoinSlot, sJentries;
    size_t nInfR3, nW0, nW1, nW2, nW3, nW4, nW5, nW6, nW7, nXmemCtx, nJoinSlot;
    size_t nSlot0, nSlot1, nSlot2, nJentries;
    {
      std::lock_guard<std::mutex> lk(s_tally.mtx);
      total = s_tally.total;
      rows = s_tally.rows;
      nord = s_tally.n;

      nInfR3 = s_tally.infR3.size();
      nW0 = s_tally.w0.size();
      nW1 = s_tally.w1.size();
      nW2 = s_tally.w2.size();
      nW3 = s_tally.w3.size();
      nW4 = s_tally.w4.size();
      nW5 = s_tally.w5.size();
      nW6 = s_tally.w6.size();
      nW7 = s_tally.w7.size();
      nXmemCtx = s_tally.xmemCtx.size();
      nJoinSlot = s_tally.joinSlot.size();
      nSlot0 = s_tally.slot0.size();
      nSlot1 = s_tally.slot1.size();
      nSlot2 = s_tally.slot2.size();
      nJentries = s_tally.jentries.size();
      sInfR3 = MclaLsmJoin(s_tally.infR3, &shownInfR3, kR3SetCap);
      sJoinSlot = MclaLsmJoin(s_tally.joinSlot, &shownJoinSlot, kR3SetCap);
      sJentries = MclaLsmJoin(s_tally.jentries, &shownJentries, kR3SetCap);
    }

    MCLA_LOG_WARN(
        "INFLATE-R3-CENSUS-SUMMARY total={} rows={} head={} stride={} "
        "cadence=pow2 n={} note=exact-totals-uncapped-lists-capped-at-{} "
        "ninfR3={} infR3_shown={} infR3=[{}] nw0={} nw1={} nw2={} nw3={} nw4={} "
        "nw5={} nw6={} nw7={} nxmemCtx={} njoinSlot={} joinSlot_shown={} "
        "joinSlot=[{}] nslot0={} nslot1={} nslot2={} njentries={} "
        "jentries_shown={} jentries=[{}]",
        total, rows, kR3Head, kR3RowStride, nord, kR3SetCap, nInfR3, shownInfR3,
        sInfR3, nW0, nW1, nW2, nW3, nW4, nW5, nW6, nW7, nXmemCtx, nJoinSlot,
        shownJoinSlot, sJoinSlot, nSlot0, nSlot1, nSlot2, nJentries,
        shownJentries, sJentries);
  }
}

static int MclaCensusPlus24List(auto &mem, uint32_t obj,
                                uint32_t *outPtrs, uint32_t *outVts,
                                int maxOut) {
  uint32_t bases[4] = {0, 0xB79B0C20u, 0, 0};
  if (obj && obj != 0xCDCDCDCDu)
    (void)mem.ReadU32BE(obj + 24, &bases[0]);
  int n = 0;
  uint32_t seen[16] = {0};
  for (int bi = 0; bi < 4; ++bi) {
    const uint32_t base = bases[bi];
    if (!base || base < 0x80000000u || base >= 0xC0000000u ||
        base == 0xCDCDCDCDu)
      continue;
    uint32_t w[16] = {0};
    for (int i = 0; i < 16; ++i)
      (void)mem.ReadU32BE(base + static_cast<uint32_t>(i * 4), &w[i]);
    MCLA_LOG_WARN("W26-PLUS24 base={:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                  base, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8],
                  w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
    for (int i = 0; i < 16 && n < maxOut; ++i) {
      const uint32_t a = w[i];
      uint32_t objC = 0, vt = 0;
      if ((a & 0xFFFF0000u) == 0x82080000u) {
        objC = base + static_cast<uint32_t>(i * 4);
        vt = a;
      } else if (a >= 0x80000000u && a < 0xC0000000u && a != 0xCDCDCDCDu &&
                 a != 0xFFFFFFFFu && mem.ReadU32BE(a, &vt) &&
                 (vt & 0xFFFF0000u) == 0x82080000u) {
        objC = a;
      } else {

        const bool destRange =
            a >= 0xB7000000u && a < 0xB8000000u && a != 0xCDCDCDCDu;
        if (destRange && (i < 8)) {
          uint32_t dw[4] = {0};
          for (int k = 0; k < 4; ++k)
            (void)mem.ReadU32BE(a + static_cast<uint32_t>(k * 4), &dw[k]);
          MCLA_LOG_WARN("W26-PLUS24-DEST base={:08X}[{}]={:08X} "
                        "[{:08X} {:08X} {:08X} {:08X}]",
                        base, i, a, dw[0], dw[1], dw[2], dw[3]);
        }
        continue;
      }
      bool dup = false;
      for (int j = 0; j < n; ++j)
        if (seen[j] == objC)
          dup = true;
      if (dup)
        continue;
      seen[n] = objC;
      if (outPtrs)
        outPtrs[n] = objC;
      if (outVts)
        outVts[n] = vt;
      MCLA_LOG_WARN("W26-PLUS24-SWFC #{} obj={:08X} vt={:08X} base={:08X}+{}",
                    n, objC, vt, base, i);
      ++n;
    }
  }
  return n;
}

static constexpr bool MclaRepeatedRscFill(const uint32_t (&words)[8]) {
  return words[0] == words[4] && words[1] == words[5] &&
         words[2] == words[6] && words[3] == words[7] &&
         (words[2] == 0xAD76AD75u || words[3] == 0xAAAAAAAAu);
}

static bool MclaHeadIsResourceImage(uint32_t h) {
  return (h & 0xFFFFFF00u) == 0x44365500u ||
         (h & 0xFFFFFF00u) == 0x44495500u || (h & 0xFFFFu) == 0x5500u ||
         h == 0x00019249u;
}

static bool MclaHeadIsPlaceVt(uint32_t h) {
  return (h & 0xFFFF0000u) == 0x82080000u;
}
static bool MclaRscPlaceAdmissible(uint32_t obj, const uint32_t (&h)[8],
                                   const char *tok, bool zeroHeadOk) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const char *why = nullptr;
  const bool guestVt = MclaHeadIsPlaceVt(h[0]);
  const bool rawImage = !guestVt && h[1] != 0u &&
                        ((h[0] & 0xFFFFFF00u) == 0x44495500u ||
                         (h[0] & 0xFFFFFF00u) == 0x44365500u ||
                         h[0] == 0x00019249u);
  uint32_t arr = 0, p24 = 0;
  uint16_t cnt = 0, cnt50 = 0;
  if (obj < 0x80000000u || obj >= 0xC0000000u || (obj & 3u))
    why = "obj-not-guest-aligned";
  else if (!guestVt && !rawImage && !(zeroHeadOk && h[0] == 0u))
    why = "head-neither-vt-nor-image";
  else if (guestVt) {
    (void)mem.ReadU32BE(obj + 12u, &arr);
    (void)mem.ReadU32BE(obj + 24u, &p24);
    (void)mem.ReadU16BE(obj + 16u, &cnt);
    (void)mem.ReadU16BE(obj + 50u, &cnt50);
    const bool badArr = arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu &&
                        (arr < 0x80000000u || arr >= 0xC0000000u || (arr & 3u));
    const bool badP24 = p24 && p24 != 0xCDCDCDCDu && p24 != 0xFFFFFFFFu &&
                        (p24 < 0x80000000u || p24 >= 0xC0000000u || (p24 & 3u));
    if (cnt > 8u) why = "cnt-over-slot-cap";
    else if (cnt50 > 32u) why = "cnt50-over-walk-cap";
    else if (badArr) why = "arr-not-guest-aligned";
    else if (badP24) why = "p24-not-guest-aligned";
  }
  if (!why) return true;
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  if (n <= 8u || (n % 256u) == 0u)
    MCLA_LOG_WARN("{} #{} obj={:08X} head={:08X} {:08X} {:08X} {:08X} - {}; "
                  "no walk, no rebase, no redispatch",
                  tok, n, obj, h[0], h[1], h[2], h[3], why);
  return false;
}
static int MclaW30BindPstreamChildren(auto &mem, uint32_t obj,
                                      uint32_t stack) {
  if (!obj || obj == 0xCDCDCDCDu)
    return 0;
  uint32_t vt = 0, arr = 0;
  uint16_t cnt = 0;
  (void)mem.ReadU32BE(obj + 0, &vt);
  (void)mem.ReadU32BE(obj + 12, &arr);
  (void)mem.ReadU16BE(obj + 16, &cnt);
  const bool placeVt = MclaHeadIsPlaceVt(vt);
  const bool rscHead = MclaHeadIsResourceImage(vt);

  constexpr uint32_t kHeads[] = {
      0xB7B41000u, 0xB7981000u, 0xB79A1000u, 0xB7B61000u,
      0xB7B71000u, 0xB79C1000u, 0xB79E1000u,
  };
  for (uint32_t d : kHeads) {
    uint32_t h[4] = {0};
    for (int k = 0; k < 4; ++k)
      (void)mem.ReadU32BE(d + static_cast<uint32_t>(k * 4), &h[k]);
    MCLA_LOG_WARN("W30-DESTHEAD @{:08X} [{:08X} {:08X} {:08X} {:08X}]", d,
                  h[0], h[1], h[2], h[3]);
  }

  uint32_t kids[16] = {0}, kvts[16] = {0};
  int n = 0;
  uint32_t seen[16] = {0};
  auto consider = [&](uint32_t ptr) {
    if (n >= 16)
      return;
    if (ptr < 0x80000000u || ptr >= 0xC0000000u || ptr == 0xCDCDCDCDu ||
        ptr == 0xFFFFFFFFu)
      return;
    uint32_t cvt = 0;
    if (!mem.ReadU32BE(ptr, &cvt))
      return;
    if (!MclaHeadIsPlaceVt(cvt))
      return;
    for (int i = 0; i < n; ++i)
      if (seen[i] == ptr)
        return;
    seen[n] = ptr;
    kids[n] = ptr;
    kvts[n] = cvt;
    ++n;
  };

  static const uint32_t kLead[] = {
      0xB7984DE0u, 0xB79B0C20u, 0xB79BE0F0u, 0xB7B6CC00u,
      0xB7988D10u, 0xB7B6BF60u, 0xB7B6C6E0u, 0xB7B67C60u, 0xB7B6C8C0u,
      0xB7981000u, 0xB79A1000u, 0xB79B1000u, 0xB7B61000u,
      0xB7B71000u, 0xB79C1000u, 0xB79E1000u, 0xB7B6D9B4u,
  };
  for (uint32_t base : kLead) {
    if (n >= 16)
      break;
    const uint32_t page = base & 0xFFFFF000u;
    const uint32_t span =
        (page >= 0xB7000000u && page < 0xB8000000u && (base & 0xFFFu) == 0)
            ? 0x800u
            : 0x100u;
    for (uint32_t off = 0; off + 4 <= span && n < 16; off += 4) {
      uint32_t a = 0;
      if (!mem.ReadU32BE(base + off, &a))
        break;
      if (MclaHeadIsPlaceVt(a))
        consider(base + off);
      else
        consider(a);
    }
  }

  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax && n < 16; ++i) {
    const uint32_t pb = g_mclaRebaseMap[i].pbase;
    const uint32_t sz = g_mclaRebaseMap[i].size;
    if (pb < 0xB7000000u || pb >= 0xB8000000u || sz < 4)
      continue;
    const uint32_t span = sz < 0x800u ? sz : 0x800u;
    for (uint32_t off = 0; off + 4 <= span && n < 16; off += 4) {
      uint32_t a = 0;
      if (!mem.ReadU32BE(pb + off, &a))
        break;
      if (MclaHeadIsPlaceVt(a))
        consider(pb + off);
    }
  }

  uint32_t a0 = 0, a0vt = 0;
  if (arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu)
    (void)mem.ReadU32BE(arr, &a0);
  if (a0 >= 0x80000000u && a0 < 0xC0000000u && a0 != 0xCDCDCDCDu &&
      a0 != 0xFFFFFFFFu)
    (void)mem.ReadU32BE(a0, &a0vt);
  const bool a0IsChild = MclaHeadIsPlaceVt(a0vt);

  const bool a0IsTag = (a0 != 0 && a0 < 0x10000u);

  MCLA_LOG_WARN("W30-ARR obj={:08X} vt={:08X} arr={:08X} [arr]={:08X} "
                "a0vt={:08X} cnt={} nReal={} a0IsChild={} a0IsTag={} "
                "placeVt={} rscHead={}",
                obj, vt, arr, a0, a0vt, cnt, n, a0IsChild ? 1 : 0,
                a0IsTag ? 1 : 0, placeVt ? 1 : 0, rscHead ? 1 : 0);

  if (!placeVt) {
    MCLA_LOG_WARN("W30-ARR-SKIP obj={:08X} vt={:08X} â€” not place 8208xxxx; "
                  "no ARR-FIX (guest place must run first)",
                  obj, vt);
    return 0;
  }
  if (n == 0) {
    MCLA_LOG_WARN("W30-ARR-NOKIDS obj={:08X} â€” no already-written 8208xxxx "
                  "children in PSTREAM/leads; leave arr untouched",
                  obj);
    return 0;
  }

  uint32_t arrSlot = arr;
  if (arrSlot == 0 || arrSlot == 0xCDCDCDCDu || arrSlot == 0xFFFFFFFFu ||
      a0IsTag) {

    arrSlot = 0xB7B6D9B4u;
  }
  if (arrSlot < 0x80000000u || arrSlot >= 0xC0000000u) {
    MCLA_LOG_WARN("W30-ARR-SKIP arrSlot={:08X} not guest phys", arrSlot);
    return 0;
  }

  bool need = !a0IsChild || a0IsTag || arr != arrSlot ||
              cnt != static_cast<uint16_t>(n);
  if (a0IsChild) {
    bool has = false;
    for (int i = 0; i < n; ++i)
      if (kids[i] == a0)
        has = true;
    if (!has)
      need = true;
  }
  if (!need) {
    MCLA_LOG_WARN("W30-ARR-OK obj={:08X} arr={:08X} n={} â€” already bound",
                  obj, arr, n);
    return n;
  }

  const int nb = n > 8 ? 8 : n;
  for (int i = 0; i < nb; ++i)
    (void)mem.WriteU32BE(arrSlot + static_cast<uint32_t>(i * 4), kids[i]);
  if (arr != arrSlot)
    (void)mem.WriteU32BE(obj + 12, arrSlot);
  (void)mem.WriteU16BE(obj + 16, static_cast<uint16_t>(nb));
  MCLA_LOG_WARN("W30-ARR-FIX obj={:08X} arr={:08X}->{:08X} n={} cnt {}->{} "
                "arr[0]={:08X} vt0={:08X} (already-written PSTREAM kids only)",
                obj, arr, arrSlot, nb, cnt, nb, kids[0], kvts[0]);

  if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
    static uint32_t s_w30Ctx = 0;
    if (s_w30Ctx == 0)
      s_w30Ctx = mem.Alloc(64, 16);
    if (s_w30Ctx) {
      MclaCompleteRscRebaseBeforePlace(obj);
      MclaArmRebaseCtx(s_w30Ctx);
      PPCContext p{};
      p.r1.u64 = stack ? stack : 0x006D8EC0u;
      p.r13.u64 = mcla::boot::HostSynthR13();
      p.r3.u64 = obj;
      p.r4.u64 = s_w30Ctx;

      constexpr bool kW30SyntheticPlaceRedispatch = false;
      MCLA_LOG_WARN(
          "W30-PLACE obj={:08X} arr={:08X} n={} â€” re-dispatch 825EF100 after "
          "ARR-FIX {}",
          obj, arrSlot, nb,
          kW30SyntheticPlaceRedispatch ? "RUN" : "SKIPPED");
      if (kW30SyntheticPlaceRedispatch) {
        place(p, mcla::kernel::g_memory.base);
        uint32_t vt2 = 0, arr2 = 0, a2 = 0;
        uint16_t cnt2 = 0;
        (void)mem.ReadU32BE(obj + 0, &vt2);
        (void)mem.ReadU32BE(obj + 12, &arr2);
        (void)mem.ReadU16BE(obj + 16, &cnt2);
        if (arr2 && arr2 != 0xCDCDCDCDu && arr2 != 0xFFFFFFFFu)
          (void)mem.ReadU32BE(arr2, &a2);
        MCLA_LOG_WARN("W30-PLACE-DONE vt={:08X} arr={:08X} [arr]={:08X} cnt={}",
                      vt2, arr2, a2, cnt2);
      }
    }
  }
  return nb;
}

static int MclaW31DeepChildCensus(auto &mem, uint32_t *outPtrs,
                                   uint32_t *outVts, int maxOut) {
  static const uint32_t kDest[] = {
      0xB7B41000u, 0xB7981000u, 0xB79A1000u, 0xB79B1000u, 0xB7B61000u,
      0xB7B69000u, 0xB7B71000u, 0xB79C1000u, 0xB79C7000u, 0xB79E1000u,
      0xB7001000u, 0xB7021000u, 0xB7041000u, 0xB7061000u, 0xB7081000u,
      0xB70A1000u, 0xB70C1000u, 0xB70E1000u, 0xB7101000u,
  };
  static const uint32_t kLead[] = {
      0xB7984DE0u, 0xB79B0C20u, 0xB79BE0F0u, 0xB7B6CC00u,
      0xB7988D10u, 0xB7B6BF60u, 0xB7B6C6E0u, 0xB7B67C60u, 0xB7B6C8C0u,
      0xB798EB70u, 0xB7B6D9B4u,
  };
  int n = 0;
  uint32_t seen[16] = {0};
  auto consider = [&](uint32_t addr, uint32_t vt, const char *src) {
    if (n >= maxOut)
      return;
    if ((vt & 0xFFFF0000u) != 0x82080000u)
      return;
    for (int i = 0; i < n; ++i)
      if (seen[i] == addr)
        return;
    seen[n] = addr;
    if (outPtrs)
      outPtrs[n] = addr;
    if (outVts)
      outVts[n] = vt;
    uint32_t w[6] = {0};
    for (int k = 0; k < 6; ++k)
      (void)mem.ReadU32BE(addr + static_cast<uint32_t>(k * 4), &w[k]);
    MCLA_LOG_WARN("W31-CHILD-VT #{} obj={:08X} vt={:08X} src={} "
                  "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                  n, addr, vt, src, w[0], w[1], w[2], w[3], w[4], w[5]);
    ++n;
  };

  for (uint32_t base : kDest) {
    if (n >= maxOut)
      break;
    const uint32_t span = 0x2000u;
    for (uint32_t off = 0; off + 4 <= span && n < maxOut; off += 4) {
      uint32_t a = 0;
      if (!mem.ReadU32BE(base + off, &a))
        break;
      if ((a & 0xFFFF0000u) == 0x82080000u)
        consider(base + off, a, "dest-head");
      else if (a >= 0x80000000u && a < 0xC0000000u && a != 0xCDCDCDCDu &&
               a != 0xFFFFFFFFu) {
        uint32_t cvt = 0;
        if (mem.ReadU32BE(a, &cvt) && (cvt & 0xFFFF0000u) == 0x82080000u)
          consider(a, cvt, "dest-ptr");
      }
    }
  }

  for (uint32_t base : kLead) {
    if (n >= maxOut)
      break;
    const uint32_t span = 0x200u;
    for (uint32_t off = 0; off + 4 <= span && n < maxOut; off += 4) {
      uint32_t a = 0;
      if (!mem.ReadU32BE(base + off, &a))
        break;
      if ((a & 0xFFFF0000u) == 0x82080000u)
        consider(base + off, a, "lead-head");
      else if (a >= 0x80000000u && a < 0xC0000000u && a != 0xCDCDCDCDu &&
               a != 0xFFFFFFFFu) {
        uint32_t cvt = 0;
        if (mem.ReadU32BE(a, &cvt) && (cvt & 0xFFFF0000u) == 0x82080000u)
          consider(a, cvt, "lead-ptr");
      }
    }
  }

  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax && n < maxOut;
       ++i) {
    const uint32_t pb = g_mclaRebaseMap[i].pbase;
    const uint32_t sz = g_mclaRebaseMap[i].size;
    if (pb < 0xB7000000u || pb >= 0xB8000000u || sz < 4)
      continue;
    const uint32_t span = sz < 0x2000u ? sz : 0x2000u;
    for (uint32_t off = 0; off + 4 <= span && n < maxOut; off += 4) {
      uint32_t a = 0;
      if (!mem.ReadU32BE(pb + off, &a))
        break;
      if ((a & 0xFFFF0000u) == 0x82080000u)
        consider(pb + off, a, "rebase-pbase");
    }
  }

  {
    uint32_t w[16] = {0};
    for (int i = 0; i < 16; ++i)
      (void)mem.ReadU32BE(0xB7984DE0u + static_cast<uint32_t>(i * 4), &w[i]);
    MCLA_LOG_WARN("W31-DUMP B7984DE0 {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X}",
                  w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9],
                  w[10], w[11], w[12], w[13], w[14], w[15]);
  }
  {
    uint32_t lw[8] = {0};
    for (int i = 0; i < 8; ++i)
      (void)mem.ReadU32BE(0xB79B0C20u + static_cast<uint32_t>(i * 4), &lw[i]);
    MCLA_LOG_WARN("W31-DUMP B79B0C20 {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X}",
                  lw[0], lw[1], lw[2], lw[3], lw[4], lw[5], lw[6], lw[7]);
    for (int i = 0; i < 8; ++i) {
      const uint32_t p = lw[i];
      if (p < 0x80000000u || p >= 0xC0000000u || p == 0xCDCDCDCDu)
        continue;
      uint32_t nw[6] = {0};
      for (int k = 0; k < 6; ++k)
        (void)mem.ReadU32BE(p + static_cast<uint32_t>(k * 4), &nw[k]);
      const bool isSwf = (nw[0] & 0xFFFF0000u) == 0x82080000u;
      MCLA_LOG_WARN("W31-DUMP B79B0C20[{}]={:08X} [{:08X} {:08X} {:08X} "
                    "{:08X} {:08X} {:08X}] swfc={}",
                    i, p, nw[0], nw[1], nw[2], nw[3], nw[4], nw[5],
                    isSwf ? 1 : 0);
      if (isSwf)
        consider(p, nw[0], "p24-node");
    }
  }
  {
    uint32_t ew[8] = {0};
    for (int i = 0; i < 8; ++i)
      (void)mem.ReadU32BE(0xB79E1000u + static_cast<uint32_t>(i * 4), &ew[i]);
    MCLA_LOG_WARN("W31-DUMP B79E1000 {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X}",
                  ew[0], ew[1], ew[2], ew[3], ew[4], ew[5], ew[6], ew[7]);
  }
  {
    uint32_t vt = 0, arr = 0, a0 = 0, p24 = 0;
    uint16_t cnt = 0;
    (void)mem.ReadU32BE(0xB7B41000u + 0, &vt);
    (void)mem.ReadU32BE(0xB7B41000u + 12, &arr);
    (void)mem.ReadU32BE(0xB7B41000u + 24, &p24);
    (void)mem.ReadU16BE(0xB7B41000u + 16, &cnt);
    if (arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu)
      (void)mem.ReadU32BE(arr, &a0);
    MCLA_LOG_WARN("W31-ROOT vt={:08X} +4= arr={:08X} [arr]={:08X} cnt={} "
                  "+24={:08X} nDeep={}",
                  vt, arr, a0, cnt, p24, n);
  }
  return n;
}

void MclaW31CensusBindPlace(auto &mem, uint32_t stack) {
  if (!MclaFixedAddrLive(0xB7B41000u))
    return;
  uint32_t kids[16] = {0}, kvts[16] = {0};
  const int nDeep = MclaW31DeepChildCensus(mem, kids, kvts, 16);
  uint32_t vt = 0, arr = 0, a0 = 0;
  uint16_t cnt = 0;
  (void)mem.ReadU32BE(0xB7B41000u + 0, &vt);
  (void)mem.ReadU32BE(0xB7B41000u + 12, &arr);
  (void)mem.ReadU16BE(0xB7B41000u + 16, &cnt);
  if (arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu)
    (void)mem.ReadU32BE(arr, &a0);
  const bool placeVt = MclaHeadIsPlaceVt(vt);

  int nRealChild = 0;
  uint32_t bindPtrs[8] = {0}, bindVts[8] = {0};
  for (int i = 0; i < nDeep && nRealChild < 8; ++i) {
    if (kids[i] == 0xB7B41000u)
      continue;
    bindPtrs[nRealChild] = kids[i];
    bindVts[nRealChild] = kvts[i];
    ++nRealChild;
  }
  MCLA_LOG_WARN("W31-BIND-CHECK nDeep={} nRealChild={} vt={:08X} "
                "arr={:08X} [arr]={:08X} cnt={} placeVt={}",
                nDeep, nRealChild, vt, arr, a0, cnt, placeVt ? 1 : 0);
  if (!placeVt) {
    MCLA_LOG_WARN("W31-SKIP vt={:08X} â€” not place 8208xxxx; no ARR-FIX",
                  vt);
    return;
  }
  if (nRealChild == 0) {
    MCLA_LOG_WARN("W31-NOKIDS â€” no already-written 8208xxxx children in "
                  "dest-range/leads; leave arr untouched");

    if (placeVt)
      (void)MclaW32OpenConstructWalk(0xB7B41000u, stack, true);
    return;
  }

  bool already = (cnt == static_cast<uint16_t>(nRealChild + 1));
  if (already && arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu) {
    uint32_t aw = 0;
    (void)mem.ReadU32BE(arr + 4, &aw);
    if (aw != bindPtrs[0])
      already = false;
  }
  if (already) {
    MCLA_LOG_WARN("W31-ARR-OK arr={:08X} nRealChild={} â€” already bound", arr,
                  nRealChild);
    return;
  }
  uint32_t arrSlot = arr;
  if (arrSlot == 0 || arrSlot == 0xCDCDCDCDu || arrSlot == 0xFFFFFFFFu ||
      arrSlot < 0x80000000u || arrSlot >= 0xC0000000u)
    arrSlot = 0xB7B6D9B4u;
  int nb = 0;

  (void)mem.WriteU32BE(arrSlot + 0, 0xB7B41000u);
  ++nb;
  for (int i = 0; i < nRealChild && nb < 8; ++i) {
    (void)mem.WriteU32BE(arrSlot + static_cast<uint32_t>(nb * 4), bindPtrs[i]);
    ++nb;
  }
  if (arr != arrSlot)
    (void)mem.WriteU32BE(0xB7B41000u + 12, arrSlot);
  (void)mem.WriteU16BE(0xB7B41000u + 16, static_cast<uint16_t>(nb));
  MCLA_LOG_WARN("W31-ARR-FIX arr={:08X}->{:08X} n={} cnt {}->{} "
                "arr[0]=B7B41000 firstChild={:08X} vt={:08X} "
                "(already-written dest-range kids only)",
                arr, arrSlot, nb, cnt, nb, bindPtrs[0], bindVts[0]);
  if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
    static uint32_t s_w31Ctx = 0;
    if (s_w31Ctx == 0)
      s_w31Ctx = mem.Alloc(64, 16);
    if (s_w31Ctx) {
      MclaCompleteRscRebaseBeforePlace(0xB7B41000u);
      if (MclaPlaceWouldFatal(0xB7B41000u, MclaArmRebaseCtx(s_w31Ctx)))
        return;
      PPCContext p{};
      p.r1.u64 = stack ? stack : 0x006D8EC0u;
      p.r13.u64 = mcla::boot::HostSynthR13();
      p.r3.u64 = 0xB7B41000u;
      p.r4.u64 = s_w31Ctx;
      MCLA_LOG_WARN("W31-PLACE re-dispatch 825EF100 n={}", nb);
      place(p, mcla::kernel::g_memory.base);
      uint32_t vt2 = 0, arr2 = 0, a2 = 0;
      uint16_t cnt2 = 0;
      (void)mem.ReadU32BE(0xB7B41000u + 0, &vt2);
      (void)mem.ReadU32BE(0xB7B41000u + 12, &arr2);
      (void)mem.ReadU16BE(0xB7B41000u + 16, &cnt2);
      if (arr2 && arr2 != 0xCDCDCDCDu && arr2 != 0xFFFFFFFFu)
        (void)mem.ReadU32BE(arr2, &a2);
      MCLA_LOG_WARN("W31-PLACE-DONE vt={:08X} arr={:08X} [arr]={:08X} cnt={}",
                    vt2, arr2, a2, cnt2);
      uint32_t kids2[16] = {0}, kvts2[16] = {0};
      const int n2 = MclaW31DeepChildCensus(mem, kids2, kvts2, 16);
      MCLA_LOG_WARN("W31-POSTPLACE nDeep={}", n2);
    }
  }
}

void MclaW31OnPresent() {
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  if (n > 6 && (n % 30) != 0)
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  MCLA_LOG_WARN("W31-PRESENT-CENSUS #{}", n);
  if (!MclaFixedAddrLive(0xB7B41000u))
    return;
  MclaW31CensusBindPlace(mem, 0);

  (void)MclaW32OpenConstructWalk(0xB7B41000u, 0, true);
}

bool MclaW32OpenConstructWalk(uint32_t obj, uint32_t stack, bool redispatch) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!obj || obj == 0xCDCDCDCDu)
    return false;
  uint32_t head[8] = {};
  for (uint32_t i = 0; i < 8; ++i) {
    if (!mem.ReadU32BE(obj + 4u * i, &head[i]))
      return false;
  }
  if (MclaRepeatedRscFill(head))
    return false;
  if (!MclaRscPlaceAdmissible(obj, head, "W32-SKIP-STRUCT", true))
    return false;
  const uint32_t vt = head[0], p24 = head[6], arr = head[3];
  uint16_t cnt50 = 0;
  (void)mem.ReadU16BE(obj + 50, &cnt50);

  auto isGuestPtr = [](uint32_t p) -> bool {
    if (p == 0 || p == 0xCDCDCDCDu || p == 0xFFFFFFFFu)
      return false;
    return p >= 0x80000000u && p < 0xC0000000u && (p & 0xFFFF0000u) != 0xCDCD0000u;
  };
  auto isDestRange = [](uint32_t p) -> bool {
    return p >= 0xB7000000u && p < 0xB8000000u;
  };

  uint32_t ptrs[16] = {0};
  uint8_t tags[16] = {0};
  uint32_t w0s[16] = {0};
  int nPtr = 0, nValidTag = 0, nSwfLike = 0, nDest = 0;

  if (p24 && isGuestPtr(p24)) {
    for (int i = 0; i < 16; ++i) {
      uint32_t p = 0;
      if (!mem.ReadU32BE(p24 + static_cast<uint32_t>(i * 4), &p))
        break;
      if (!isGuestPtr(p))
        continue;
      uint32_t w0 = 0, w1 = 0, w2 = 0;
      uint8_t tag = 0;
      if (!mem.ReadU32BE(p, &w0))
        continue;
      (void)mem.ReadU32BE(p + 4, &w1);
      (void)mem.ReadU32BE(p + 8, &w2);
      (void)mem.ReadU8(p + 8, &tag);
      const bool dest = isDestRange(p);

      const bool swfLike =
          (w0 & 0xFF000000u) == 0 && (w1 & 0xFF000000u) == 0 && (w0 != 0 || w1 != 0);
      const bool validTag = (tag >= 1u && tag <= 9u);
      if (!dest && !validTag && !swfLike)
        continue;
      if (nPtr < 16) {
        ptrs[nPtr] = p;
        tags[nPtr] = tag;
        w0s[nPtr] = w0;
      }
      if (validTag)
        ++nValidTag;
      if (swfLike)
        ++nSwfLike;
      if (dest)
        ++nDest;
      ++nPtr;
    }
  }

  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  if (n <= 32 || (n % 20) == 0) {
    MCLA_LOG_WARN("W32-CONSTRUCT-CENSUS #{} obj={:08X} vt={:08X} +24={:08X} "
                  "+50={} arr={:08X} nPtr={} nValidTag={} nSwfLike={} nDest={} "
                  "p1={:08X}/t{:02X} p2={:08X}/t{:02X} p3={:08X}/t{:02X} "
                  "p4={:08X}/t{:02X}",
                  n, obj, vt, p24, cnt50, arr, nPtr, nValidTag, nSwfLike, nDest,
                  ptrs[1], tags[1], ptrs[2], tags[2], ptrs[3], tags[3], ptrs[4],
                  tags[4]);
  }

  const bool walkStarved = (cnt50 <= 1);
  const bool junkBound = (cnt50 > 32);
  if (nPtr >= 1 && (walkStarved || junkBound) && isGuestPtr(p24)) {

    int nFrom1 = 0;
    for (int i = 1; i < 16; ++i) {
      uint32_t p = 0;
      if (!mem.ReadU32BE(p24 + static_cast<uint32_t>(i * 4), &p))
        break;
      if (!isGuestPtr(p))
        continue;
      uint32_t w0 = 0, w1 = 0;
      uint8_t tag = 0;
      (void)mem.ReadU32BE(p, &w0);
      (void)mem.ReadU32BE(p + 4, &w1);
      (void)mem.ReadU8(p + 8, &tag);
      const bool dest = isDestRange(p);
      const bool swfLike =
          (w0 & 0xFF000000u) == 0 && (w1 & 0xFF000000u) == 0 && (w0 != 0 || w1 != 0);
      const bool validTag = (tag >= 1u && tag <= 9u);
      if (!dest && !validTag && !swfLike)
        continue;
      ++nFrom1;
    }
    uint16_t open = static_cast<uint16_t>(nFrom1 + 1);
    if (open < 2 && nPtr >= 1)
      open = static_cast<uint16_t>((nPtr > 8 ? 8 : nPtr) + 1);
    if (open > 9)
      open = 9;
    if (open > cnt50) {
      (void)mem.WriteU16BE(obj + 50, open);
      MCLA_LOG_WARN("W32-OPEN-CONSTRUCT #{} obj={:08X} +24={:08X} +50 {} -> {} "
                    "nPtr={} nFrom1={} nValidTag={} nSwfLike={} nDest={} "
                    "(FDA90 walk bound; no tag/vtable invent)",
                    n, obj, p24, cnt50, open, nPtr, nFrom1, nValidTag, nSwfLike,
                    nDest);
    }
  }

  if (redispatch && nPtr >= 1) {
    if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
      static uint32_t s_ctx = 0;
      if (s_ctx == 0)
        s_ctx = mem.Alloc(64, 16);
      if (s_ctx) {
        MclaCompleteRscRebaseBeforePlace(obj);
        if (MclaPlaceWouldFatal(obj, MclaArmRebaseCtx(s_ctx)))
          return nPtr >= 1;
        PPCContext p{};
        p.r1.u64 = stack ? stack : 0x006D8EC0u;
        p.r13.u64 = mcla::boot::HostSynthR13();
        p.r3.u64 = obj;
        p.r4.u64 = s_ctx;
        uint16_t cnt50b = 0;
        (void)mem.ReadU16BE(obj + 50, &cnt50b);
        MCLA_LOG_WARN("W32-PLACE-REDISPATCH obj={:08X} +24={:08X} +50={} nPtr={}",
                      obj, p24, cnt50b, nPtr);
        place(p, mcla::kernel::g_memory.base);
        uint32_t vt2 = 0, arr2 = 0, a2 = 0, p24b = 0;
        uint16_t cnt2 = 0;
        (void)mem.ReadU32BE(obj + 0, &vt2);
        (void)mem.ReadU32BE(obj + 12, &arr2);
        (void)mem.ReadU16BE(obj + 16, &cnt2);
        (void)mem.ReadU32BE(obj + 24, &p24b);
        if (arr2 && isGuestPtr(arr2))
          (void)mem.ReadU32BE(arr2, &a2);
        uint16_t cnt50c = 0;
        (void)mem.ReadU16BE(obj + 50, &cnt50c);

        int nChildVt = 0;
        if (p24b && isGuestPtr(p24b)) {
          for (int i = 1; i < 9; ++i) {
            uint32_t pn = 0, cvt = 0;
            if (!mem.ReadU32BE(p24b + static_cast<uint32_t>(i * 4), &pn))
              break;
            if (!isGuestPtr(pn) || pn == obj)
              continue;
            if (mem.ReadU32BE(pn, &cvt) && (cvt & 0xFFFF0000u) == 0x82080000u)
              ++nChildVt;
          }
        }
        MCLA_LOG_WARN("W32-PLACE-DONE obj={:08X} vt={:08X} arr={:08X} "
                      "[arr]={:08X} cnt={} +24={:08X} +50={} nChildVt={}",
                      obj, vt2, arr2, a2, cnt2, p24b, cnt50c, nChildVt);
      }
    }
  }
  return nPtr >= 1;
}

bool MclaW33ScanTagTableAndConstruct(uint32_t obj, uint32_t stack) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!obj || obj == 0xCDCDCDCDu)
    return false;
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  if (n > 12)
    return false;

  auto isGuestPtr = [](uint32_t p) -> bool {
    return p >= 0x80000000u && p < 0xC0000000u && p != 0xCDCDCDCDu &&
           (p & 0xFFFF0000u) != 0xCDCD0000u;
  };

  uint32_t p24 = 0;
  (void)mem.ReadU32BE(obj + 24, &p24);

  uint32_t ptrs[16] = {0};
  uint8_t tags[16] = {0};
  int nPtr = 0, nValidTag = 0, nSwf = 0;
  if (p24 && isGuestPtr(p24)) {
    for (int i = 0; i < 16; ++i) {
      uint32_t p = 0;
      if (!mem.ReadU32BE(p24 + static_cast<uint32_t>(i * 4), &p))
        break;
      if (!isGuestPtr(p))
        continue;
      uint32_t w0 = 0;
      uint8_t tag = 0;
      if (!mem.ReadU32BE(p, &w0))
        continue;
      (void)mem.ReadU8(p + 8, &tag);
      if (nPtr < 16) {
        ptrs[nPtr] = p;
        tags[nPtr] = tag;
      }
      if (tag >= 1u && tag <= 9u)
        ++nValidTag;
      if ((w0 & 0xFF000000u) == 0 && w0 != 0)
        ++nSwf;
      ++nPtr;
    }
  }

  struct Hit {
    uint32_t base;
    int nValid;
    uint8_t t0, t1, t2, t3;
  };
  Hit hits[8];
  int nHit = 0;
  static const uint32_t kDests[] = {
      0xB7B41000u, 0xB7981000u, 0xB79A1000u, 0xB7B61000u,
      0xB7B71000u, 0xB79C1000u, 0xB79E1000u, 0xB7B01000u,
      0xB7901000u, 0xB7801000u,
  };
  for (uint32_t d : kDests) {

    for (uint32_t off = 0; off < 0x200u; off += 4) {
      const uint32_t b = d + off;
      uint8_t t[8] = {0};
      int nv = 0;
      bool ok = true;
      for (int i = 0; i < 8; ++i) {
        if (!mem.ReadU8(b + static_cast<uint32_t>(i * 12) + 8, &t[i])) {
          ok = false;
          break;
        }
        if (t[i] >= 1u && t[i] <= 9u)
          ++nv;
      }
      if (!ok)
        continue;

      if (nv >= 2) {
        if (nHit < 8)
          hits[nHit++] = {b, nv, t[0], t[1], t[2], t[3]};
        break;
      }
    }
  }

  MCLA_LOG_WARN("W33-TAGCENSUS #{} obj={:08X} +24={:08X} nPtr={} nValidTag={} "
                "nSwfLike={} nTagTables={} "
                "p1={:08X}/t{:02X} p2={:08X}/t{:02X} p3={:08X}/t{:02X} "
                "p4={:08X}/t{:02X}",
                n, obj, p24, nPtr, nValidTag, nSwf, nHit,
                ptrs[1], tags[1], ptrs[2], tags[2], ptrs[3], tags[3], ptrs[4],
                tags[4]);
  for (int i = 0; i < nHit; ++i)
    MCLA_LOG_WARN("W33-TAGTABLE #{} base={:08X} nValid={} t=[{:02X} {:02X} "
                  "{:02X} {:02X}]",
                  n, hits[i].base, hits[i].nValid, hits[i].t0, hits[i].t1,
                  hits[i].t2, hits[i].t3);

  if (nValidTag > 0) {
    MCLA_LOG_WARN("W33-TAGS-LIVE #{} nValidTag={} â€” place/FDA90 can construct "
                  "without host bind",
                  n, nValidTag);
    return true;
  }

  if (nHit == 0) {
    MCLA_LOG_WARN("W33-PARSE-MISSING #{} obj={:08X} nPtr={} nSwfLike={} â€” "
                  "factories 82275D88/82275DA8/82299C20 never wrote node+8; "
                  "construct opcode 825EF248 not on place path. "
                  "No tag invent. Re-dispatch EF100 for place-vt census only.",
                  n, obj, nPtr, nSwf);

    if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
      static uint32_t s_ctx = 0;
      if (s_ctx == 0)
        s_ctx = mem.Alloc(64, 16);
      if (s_ctx) {
        MclaCompleteRscRebaseBeforePlace(obj);

        (void)MclaW32OpenConstructWalk(obj, 0, false);
        static uint32_t s_arm = 0;
        if (auto *arm = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
          (void)arm;
        }

        {
          uint32_t dummy = 0;
          (void)dummy;
        }

        (void)MclaW32OpenConstructWalk(obj, stack, true);
        (void)s_ctx;
      }
    }
    return false;
  }

  if (!p24 || !isGuestPtr(p24))
    return false;
  const uint32_t tb = hits[0].base;
  int bound = 0;
  for (int i = 1; i < 9; ++i) {
    const uint32_t slot = tb + static_cast<uint32_t>((i - 1) * 12);
    uint8_t t = 0;
    if (!mem.ReadU8(slot + 8, &t))
      break;
    if (t < 1u || t > 9u)
      continue;
    (void)mem.WriteU32BE(p24 + static_cast<uint32_t>(i * 4), slot);
    ++bound;
  }
  if (bound == 0)
    return false;
  (void)mem.WriteU16BE(obj + 50, static_cast<uint16_t>(bound + 1));
  MCLA_LOG_WARN("W33-BIND-TAGTABLE #{} obj={:08X} table={:08X} bound={} "
                "+50->{} (guest tags already present; re-dispatch EF100)",
                n, obj, tb, bound, bound + 1);

  if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
    static uint32_t s_pctx = 0;
    if (s_pctx == 0)
      s_pctx = mem.Alloc(64, 16);
    if (s_pctx) {
      MclaCompleteRscRebaseBeforePlace(obj);

      (void)MclaW32OpenConstructWalk(obj, stack, false);
      PPCContext p{};
      p.r1.u64 = stack ? stack : 0x006D8EC0u;
      p.r13.u64 = mcla::boot::HostSynthR13();
      p.r3.u64 = obj;
      p.r4.u64 = s_pctx;
      MCLA_LOG_WARN("W33-PLACE obj={:08X} table={:08X} bound={}", obj, tb,
                    bound);
      place(p, mcla::kernel::g_memory.base);
      uint32_t vt2 = 0, arr2 = 0, p24b = 0;
      uint16_t cnt50 = 0;
      (void)mem.ReadU32BE(obj + 0, &vt2);
      (void)mem.ReadU32BE(obj + 12, &arr2);
      (void)mem.ReadU32BE(obj + 24, &p24b);
      (void)mem.ReadU16BE(obj + 50, &cnt50);
      int nChildVt = 0, nValidAfter = 0;
      if (p24b && isGuestPtr(p24b)) {
        for (int i = 1; i < 9; ++i) {
          uint32_t pn = 0, cvt = 0;
          uint8_t tg = 0;
          if (!mem.ReadU32BE(p24b + static_cast<uint32_t>(i * 4), &pn))
            break;
          if (!isGuestPtr(pn) || pn == obj)
            continue;
          (void)mem.ReadU8(pn + 8, &tg);
          if (tg >= 1u && tg <= 9u)
            ++nValidAfter;
          if (mem.ReadU32BE(pn, &cvt) && (cvt & 0xFFFF0000u) == 0x82080000u)
            ++nChildVt;
        }
      }
      MCLA_LOG_WARN("W33-PLACE-DONE obj={:08X} vt={:08X} arr={:08X} "
                    "+24={:08X} +50={} nValidAfter={} nChildVt={}",
                    obj, vt2, arr2, p24b, cnt50, nValidAfter, nChildVt);
    }
  }
  return true;
}

static uint32_t MclaW34DeepTagScan(auto &mem, uint32_t dest, uint32_t *outBase)
{

  for (uint32_t off = 0; off < 0x2000u; off += 4) {
    const uint32_t b = dest + off;
    uint8_t t[8] = {0};
    int nv = 0;
    bool ok = true;
    for (int i = 0; i < 8; ++i) {
      if (!mem.ReadU8(b + static_cast<uint32_t>(i * 12) + 8, &t[i])) {
        ok = false;
        break;
      }
      if (t[i] >= 1u && t[i] <= 9u)
        ++nv;
    }
    if (ok && nv >= 2) {
      if (outBase)
        *outBase = b;
      return static_cast<uint32_t>(nv);
    }
  }
  return 0;
}

bool MclaW34GfxParseLever(uint32_t obj, uint32_t slotAddr)
{
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  if (n > 8)
    return false;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!obj || obj == 0xCDCDCDCDu)
    return false;

  uint32_t vt = 0, p24 = 0;
  uint16_t cnt50 = 0;
  (void)mem.ReadU32BE(obj + 0, &vt);
  (void)mem.ReadU32BE(obj + 24, &p24);
  (void)mem.ReadU16BE(obj + 50, &cnt50);

  uint32_t fp4 = 0, fp5 = 0;
  (void)mem.ReadU32BE(0x8202FE20u, &fp4);
  (void)mem.ReadU32BE(0x8202FE24u, &fp5);

  static const uint32_t kDests[] = {
      0xB7B41000u, 0xB7981000u, 0xB79A1000u, 0xB7B61000u,
      0xB7B71000u, 0xB79C1000u, 0xB79E1000u, 0xB7B01000u,
      0xB7901000u, 0xB7801000u,
  };
  uint32_t tagBase = 0, tagNv = 0, tagDest = 0;
  uint32_t destHeads[10] = {0};
  int nLive = 0;
  for (int i = 0; i < 10; ++i) {
    uint32_t h = 0;
    (void)mem.ReadU32BE(kDests[i], &h);
    destHeads[i] = h;
    if (h != 0 && h != 0xCDCDCDCDu && h != 0xFFFFFFFFu)
      ++nLive;
  }
  for (uint32_t d : kDests) {
    uint32_t b = 0;
    const uint32_t nv = MclaW34DeepTagScan(mem, d, &b);
    if (nv > tagNv) {
      tagNv = nv;
      tagBase = b;
      tagDest = d;
    }
  }

  struct GfxHit {
    uint32_t obj;
    uint32_t vt;
    uint32_t movie;
  };
  GfxHit gfx[6];
  int nGfx = 0;
  static const uint32_t kScanLo[] = {0xA0000000u, 0xC5000000u, 0xC7000000u, 0xCA000000u};
  static const uint32_t kScanHi[] = {0xA0800000u, 0xC6000000u, 0xC8000000u, 0xCB000000u};

  uint32_t regionScanned = 0;
  for (int band = 0; band < 4 && nGfx < 6; ++band) {
    for (uint32_t a = kScanLo[band]; a < kScanHi[band] && nGfx < 6; a += 0x40) {

      if ((a & ~0xFFFu) == 0xA0400000u)
        continue;
      uint32_t w0 = 0;
      if (!mem.ReadU32BE(a, &w0))
        continue;

      const uint32_t vpage = w0 & 0xFFFFF000u;
      if (vpage != 0x82073000u && vpage != 0x8206D000u)
        continue;
      uint32_t movie = 0;
      (void)mem.ReadU32BE(a + 4, &movie);
      gfx[nGfx++] = {a, w0, movie};
    }
  }

  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax && nGfx < 6; ++i) {
    const auto &r = g_mclaRebaseMap[i];
    if (r.pbase == 0u || r.size == 0u)
      continue;
    uint32_t span = r.size > 0x4000u ? 0x4000u : r.size;
    for (uint32_t off = 0; off + 4u <= span && nGfx < 6; off += 0x40u) {
      const uint32_t a = r.pbase + off;
      uint32_t w0 = 0;
      if (!mem.ReadU32BE(a, &w0))
        break;
      const uint32_t vpage = w0 & 0xFFFFF000u;
      if (vpage != 0x82073000u && vpage != 0x8206D000u)
        continue;
      uint32_t movie = 0;
      (void)mem.ReadU32BE(a + 4, &movie);
      gfx[nGfx++] = {a, w0, movie};
    }
    ++regionScanned;
  }

  uint32_t movTsize[6] = {0}, movBuck[6] = {0};
  for (int i = 0; i < nGfx; ++i) {
    uint32_t m = gfx[i].movie;
    if (m && m != 0xCDCDCDCDu) {
      (void)mem.ReadU32BE(m + 92, &movTsize[i]);
      (void)mem.ReadU32BE(m + 88, &movBuck[i]);
    }
  }

  MCLA_LOG_WARN("W34-GFX-CENSUS #{} obj={:08X} vt={:08X} +24={:08X} +50={} "
                "fpFE20={:08X} fpFE24={:08X} nLiveDest={} "
                "d0={:08X} d2={:08X} tagDest={:08X} tagBase={:08X} tagNv={} "
                "nGfx={} mapRegionsScanned={}",
                n, obj, vt, p24, cnt50, fp4, fp5, nLive, destHeads[0],
                destHeads[2], tagDest, tagBase, tagNv, nGfx, regionScanned);
  for (int i = 0; i < nGfx; ++i)
    MCLA_LOG_WARN("W34-GFX-MOVIE #{} obj={:08X} vt={:08X} movie={:08X} "
                  "tsize={} buckets={:08X}",
                  n, gfx[i].obj, gfx[i].vt, gfx[i].movie, movTsize[i],
                  movBuck[i]);
  if (fp4 != 0x82275D88u || fp5 != 0x82275DA8u)
    MCLA_LOG_WARN("W34-FP-MISMATCH #{} FE20={:08X} FE24={:08X} want 82275D88/82275DA8",
                  n, fp4, fp5);

  {
    const uint32_t liveDev = mcla::gpu::DeviceGuestAddr();
    auto *lifeFn = mcla::kernel::g_memory.FindFunction(0x824C6F70u);
    for (int gi = 0; gi < nGfx; ++gi) {

      if ((gfx[gi].vt & 0xFFFFF000u) != 0x82073000u) {
        MCLA_LOG_WARN("W34-LIFE-KEYDEFER #{} obj={:08X} vt={:08X} â€” counted, not driven", n,
                      gfx[gi].obj, gfx[gi].vt);
        continue;
      }
      uint32_t st28 = 0, dev12 = 0, fl664 = 0, w816 = 0;
      (void)mem.ReadU32BE(gfx[gi].obj + 28, &st28);
      (void)mem.ReadU32BE(gfx[gi].obj + 12, &dev12);
      (void)mem.ReadU32BE(gfx[gi].obj + 664, &fl664);
      (void)mem.ReadU32BE(gfx[gi].obj + 816, &w816);
      if (st28 != 0 || fl664 == 1 || !lifeFn)
        continue;
      if (dev12 == 0 && liveDev != 0) {
        (void)mem.WriteU32BE(gfx[gi].obj + 12, liveDev);
        (void)mem.ReadU32BE(gfx[gi].obj + 12, &dev12);
      }
      if (dev12 == 0 || dev12 == 0xCDCDCDCDu) {
        MCLA_LOG_WARN("W34-LIFE-SKIP #{} obj={:08X} no live dev (lever dev={:08X})",
                      n, gfx[gi].obj, liveDev);
        continue;
      }
      PPCContext lc{};
      lc.r1.u64 = 0x006D8EC0u;
      lc.r13.u64 = mcla::boot::HostSynthR13();
      lc.fpscr.disableFlushModeUnconditional();
      lc.r3.u64 = gfx[gi].obj;
      MCLA_LOG_WARN("W34-LIFE #{} obj={:08X} st28={} dev={:08X} fl664={:08X} w816={:08X} â€” dispatch 824C6F70",
                    n, gfx[gi].obj, st28, dev12, fl664, w816);
      lifeFn(lc, mcla::kernel::g_memory.base);
      uint32_t st28b = 0, movieB = 0, tsizeB = 0, buckB = 0;
      (void)mem.ReadU32BE(gfx[gi].obj + 28, &st28b);
      (void)mem.ReadU32BE(gfx[gi].obj + 4, &movieB);
      if (movieB && movieB != 0xCDCDCDCDu) {
        (void)mem.ReadU32BE(movieB + 92, &tsizeB);
        (void)mem.ReadU32BE(movieB + 88, &buckB);
      }
      MCLA_LOG_WARN("W34-LIFE-POST #{} obj={:08X} st28 {}->{} movie {:08X}->{:08X} tsize={} buckets={:08X}",
                    n, gfx[gi].obj, st28, st28b, gfx[gi].movie, movieB, tsizeB, buckB);
      gfx[gi].movie = movieB;
      if (gi < 6) {
        movTsize[gi] = tsizeB;
        movBuck[gi] = buckB;
      }
    }
  }

  if (tagNv >= 2 && tagBase != 0 && p24 >= 0x80000000u &&
      p24 != 0xCDCDCDCDu) {
    uint32_t p24probe = 0, objProbe = 0;
    const bool p24ok = mem.ReadU32BE(p24 + 4, &p24probe);
    const bool objok = mem.ReadU32BE(obj + 0, &objProbe);
    if (!p24ok || !objok) {
      MCLA_LOG_WARN("W34-BIND-SKIP #{} p24/obj unreadable p24={:08X} obj={:08X}",
                    n, p24, obj);
    } else {
    int bound = 0;
    for (int i = 1; i < 9; ++i) {
      const uint32_t slot = tagBase + static_cast<uint32_t>((i - 1) * 12);
      uint8_t t = 0;
      if (!mem.ReadU8(slot + 8, &t))
        break;
      if (t < 1u || t > 9u)
        continue;
      const bool wok = mem.WriteU32BE(p24 + static_cast<uint32_t>(i * 4), slot);
      if (!wok)
        break;
      ++bound;
    }
    if (bound > 0) {
      (void)mem.WriteU16BE(obj + 50, static_cast<uint16_t>(bound + 1));
      MCLA_LOG_WARN("W34-BIND-DEEP #{} dest={:08X} table={:08X} nv={} "
                    "bound={} +50->{} (guest tags; EF100)",
                    n, tagDest, tagBase, tagNv, bound, bound + 1);
      if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
        static uint32_t s_pctx = 0;
        if (s_pctx == 0)
          s_pctx = mem.Alloc(64, 16);
        if (s_pctx) {
          MclaCompleteRscRebaseBeforePlace(obj);
          (void)MclaW32OpenConstructWalk(obj, 0, false);
          PPCContext pctx{};
          pctx.r1.u64 = 0x006D8EC0u;
          pctx.r13.u64 = mcla::boot::HostSynthR13();
          pctx.r3.u64 = obj;
          pctx.r4.u64 = s_pctx;
          MCLA_LOG_WARN("W34-PLACE obj={:08X} table={:08X}", obj, tagBase);
          place(pctx, mcla::kernel::g_memory.base);
        }
      }
    }
    }
  }

  if (nGfx > 0) {

    static const uint32_t kCandIds[] = {0x0000FFC9u, 0x00008004u,
                                        0x0000001Bu, 0x00000009u,
                                        0x00000004u};
    int nMoviesLive = 0;
    for (int gi = 0; gi < nGfx; ++gi)
      if (gfx[gi].movie && gfx[gi].movie != 0xCDCDCDCDu &&
          gfx[gi].movie >= 0x80000000u && gfx[gi].movie < 0xC0000000u)
        ++nMoviesLive;
    auto *afa0 = mcla::kernel::g_memory.FindFunction(0x824EAFA0u);
    auto *ld = mcla::kernel::g_memory.FindFunction(0x824876E0u);
    for (int gi = 0; gi < nGfx && gi < 3; ++gi) {
      const uint32_t movie = gfx[gi].movie;
      if (!movie || movie == 0xCDCDCDCDu)
        continue;
      if (movie < 0x80000000u || movie >= 0xC0000000u)
        continue;
      if (!afa0)
        break;

      auto tryId = [&](uint32_t cid, bool verbose, uint32_t *outEntry) -> uint32_t {
        PPCContext p{};
        p.r1.u64 = 0x006D8EC0u;
        p.r13.u64 = mcla::boot::HostSynthR13();
        p.r3.u64 = movie;
        p.r4.u64 = cid;
        afa0(p, mcla::kernel::g_memory.base);
        const uint32_t entry = p.r3.u32;
        if (outEntry)
          *outEntry = entry;
        const bool hit = (entry != 0 && entry != 0xCDCDCDCDu &&
                          entry >= 0x80000000u && entry < 0xC0000000u);
        if (verbose || hit)
          MCLA_LOG_WARN("W34-LOOKUP #{} movie={:08X} id={:04X} entry={:08X} "
                        "tsize={}",
                        n, movie, cid & 0xFFFFu, entry, movTsize[gi]);
        return hit ? entry : 0;
      };

      {
        const uint32_t tsize = movTsize[gi];
        const uint32_t buck = movBuck[gi];
        uint32_t cap = (tsize > 128u) ? 128u : tsize;
        if (tsize == 0 || tsize > 0x10000u || buck == 0 || buck == 0xCDCDCDCDu)
          cap = 0;
        uint32_t hits = 0, firstId = 0, firstEntry = 0;
        for (uint32_t cid = 0; cid < cap; ++cid) {
          uint32_t e = 0;
          if (tryId(cid, false, &e) && ld) {
            ++hits;
            if (firstEntry == 0) {
              firstId = cid;
              firstEntry = e;
            }
          }
        }
        if (hits)
          MCLA_LOG_WARN("W34-SWEEP #{} movie={:08X} tsize={} cap={} hits={} first id={:04X} entry={:08X}",
                        n, movie, tsize, cap, hits, firstId, firstEntry);
        else if (cap)
          MCLA_LOG_WARN("W34-SWEEP #{} movie={:08X} tsize={} cap={} hits=0", n, movie, tsize, cap);
        if (firstEntry && ld) {
          const uint32_t cid = firstId;
          const uint32_t entry = firstEntry;
          (void)entry;
          (void)cid;

          static uint32_t s_stream = 0;
          if (s_stream == 0)
            s_stream = mem.Alloc(64, 16);
          if (!s_stream)
            break;
          {
            uint8_t z[64] = {0};
            (void)mem.WriteBytes(s_stream, z, sizeof(z));
          }
          (void)mem.WriteU32BE(s_stream + 0, cid);
          PPCContext lc{};
          lc.r1.u64 = 0x006D8EC0u;
          lc.r13.u64 = mcla::boot::HostSynthR13();
          lc.r3.u64 = gfx[gi].obj;
          lc.r4.u64 = s_stream;
          MCLA_LOG_WARN("W34-PARSE-FLAG #{} loader={:08X} stream={:08X} "
                        "dataId={:04X} movie={:08X} entry={:08X} â€” "
                        "dispatch guest 824876E0",
                        n, gfx[gi].obj, s_stream, cid & 0xFFFFu, movie,
                        entry);
          ld(lc, mcla::kernel::g_memory.base);

          uint32_t vt2 = 0, p24b = 0;
          (void)mem.ReadU32BE(obj + 0, &vt2);
          (void)mem.ReadU32BE(obj + 24, &p24b);
          MCLA_LOG_WARN("W34-POST #{} vt={:08X} +24={:08X} +50={} tagNv={}",
                        n, vt2, p24b, cnt50, tagNv);
          return true;
        }
      }

      for (uint32_t cid : kCandIds) {
        uint32_t e = 0;
        if (tryId(cid, true, &e) && ld) {
          const uint32_t entry = e;
          static uint32_t s_stream2 = 0;
          if (s_stream2 == 0)
            s_stream2 = mem.Alloc(64, 16);
          if (!s_stream2)
            break;
          {
            uint8_t z[64] = {0};
            (void)mem.WriteBytes(s_stream2, z, sizeof(z));
          }
          (void)mem.WriteU32BE(s_stream2 + 0, cid);
          PPCContext lc{};
          lc.r1.u64 = 0x006D8EC0u;
          lc.r13.u64 = mcla::boot::HostSynthR13();
          lc.r3.u64 = gfx[gi].obj;
          lc.r4.u64 = s_stream2;
          MCLA_LOG_WARN("W34-PARSE-FLAG-FB #{} loader={:08X} stream={:08X} "
                        "dataId={:04X} movie={:08X} entry={:08X} â€” "
                        "dispatch guest 824876E0",
                        n, gfx[gi].obj, s_stream2, cid & 0xFFFFu, movie,
                        entry);
          ld(lc, mcla::kernel::g_memory.base);
          uint32_t vt2 = 0, p24b = 0;
          (void)mem.ReadU32BE(obj + 0, &vt2);
          (void)mem.ReadU32BE(obj + 24, &p24b);
          MCLA_LOG_WARN("W34-POST #{} vt={:08X} +24={:08X} +50={} tagNv={}",
                        n, vt2, p24b, cnt50, tagNv);
          return true;
        }
      }
    }
    if (nMoviesLive == 0)
      MCLA_LOG_WARN("W34-NOMOVIE #{} nGfx={} â€” loaders present but movie==0/poison; "
                    "factory/lifecycle has not armed [loader+4] (do not invent)",
                    n, nGfx);
    else
      MCLA_LOG_WARN("W34-NOLOOKUP #{} nGfx={} nMoviesLive={} â€” no GFx hash entry for package "
                    "ids; parse still gated (do not invent)",
                    n, nGfx, nMoviesLive);
  } else {
    MCLA_LOG_WARN("W34-NOGFX #{} â€” no GFx loader objects (vt 0x82073xxx/0x8206Dxxx) in "
                  "the scanned set (4 fixed bands + the rebase map's physical regions); SCAN-WINDOW FACT, not a guest fact -- UILOAD/EF220 never armed after inflate",
                  n);
  }
  (void)slotAddr;
  return false;
}

static void MclaLogXsfTocCensus(const char *tag) {
  std::lock_guard<std::mutex> lk(g_xsfMtx);
  int n = 0;
  for (const auto &kv : g_xsfToc) {
    const auto &e = kv.second;
    if (kv.first.find(".xsf") == std::string::npos &&
        kv.first.find("resources/ui") == std::string::npos)
      continue;
    uint32_t pkg = 0;
    const uint32_t c2 = e.w[2] & 0x00FFF000u;
    const uint32_t c3 = e.w[3] & 0x00FFF000u;
    if (c2 == 0x60000u || c2 == 0xA0000u || c2 == 0x35A000u)
      pkg = c2;
    else if (c3 == 0x60000u || c3 == 0xA0000u || c3 == 0x35A000u)
      pkg = c3;
    else if (kv.first.find(".xsf") != std::string::npos)
      pkg = 0xA0000u;
    else if (kv.first.find("meshtextures") != std::string::npos)
      pkg = 0x60000u;
    MCLA_LOG_WARN("W29-TOC {} path='{}' entry={:08X} "
                  "toc=[{:08X} {:08X} {:08X} {:08X}] "
                  "tocOff={:08X} pkgFromToc={:08X} bodyHits={}",
                  tag, kv.first, e.entry, e.w[0], e.w[1], e.w[2], e.w[3],
                  e.w[1], pkg, e.bodyHits);
    ++n;
  }
  MCLA_LOG_WARN("W29-TOC-DONE {} n={} cached={}", tag, n, g_xsfToc.size());
}

static int MclaJ2FrameExtract(auto &mem, uint32_t pkgBounce, uint32_t pkgSz,
                              uint32_t stack) {
  auto HeadIsRes = [](uint32_t h) -> bool {
    return (h & 0xFFFFFF00u) == 0x44365500u ||
           (h & 0xFFFFFF00u) == 0x44495500u || (h & 0xFFFFu) == 0x5500u ||
           h == 0x00019249u;
  };
  auto HeadLooksStructured = [](const uint8_t *p, uint32_t n) -> bool {
    if (!p || n < 8)
      return false;
    const uint32_t h = MclaBE(p);
    if ((h & 0xFFFFFF00u) == 0x44365500u ||
        (h & 0xFFFFFF00u) == 0x44495500u || (h & 0xFFFFu) == 0x5500u ||
        h == 0x00019249u)
      return true;
    int live = 0, zeros = 0;
    const uint32_t lim = n < 64u ? n : 64u;
    for (uint32_t bi = 0; bi + 4 <= lim; bi += 4) {
      const uint32_t w = MclaBE(p + bi);
      if (w == 0)
        ++zeros;
      else if (w != 0xCDCDCDCDu && w != 0xFFFFFFFFu)
        ++live;
    }
    if (live == 0)
      return false;
    if (live >= 12 && zeros <= 2)
      return false;
    return (zeros >= 1 && live <= 10);
  };
  if (!pkgBounce || pkgSz < 32)
    return 0;
  uint32_t ph[6] = {0};
  for (int i = 0; i < 6; ++i)
    (void)mem.ReadU32BE(pkgBounce + static_cast<uint32_t>(i * 4), &ph[i]);
  if (ph[0] != 0x05435352u || ph[3] != 0x0FF512EFu) {
    MCLA_LOG_WARN("W29-FEX-SKIP bounce={:08X} head=[{:08X} {:08X} {:08X} "
                  "{:08X}] (want RSC5+XC)",
                  pkgBounce, ph[0], ph[1], ph[2], ph[3]);
    return 0;
  }

  struct Sl {
    uint32_t vbase, pbase, size;
  };
  Sl sl[kMclaRebaseMax];
  int nsl = 0;
  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax; ++i) {
    const auto &r = g_mclaRebaseMap[i];
    if (r.pbase == 0 || r.size == 0)
      continue;
    if (r.pbase >= 0xB7000000u && r.pbase < 0xB8000000u &&
        IsJob2UiDest(r.pbase))
      sl[nsl++] = {r.vbase, r.pbase, r.size};
  }
  for (int i = 0; i < nsl; ++i)
    for (int j = i + 1; j < nsl; ++j)
      if (sl[j].vbase < sl[i].vbase) {
        const Sl t = sl[i];
        sl[i] = sl[j];
        sl[j] = t;
      }
  if (nsl == 0) {
    MCLA_LOG_WARN("W29-FEX-SKIP nsl=0 nmap={}", g_mclaRebaseCount);
    return 0;
  }
  auto *fn82461530 = mcla::kernel::g_memory.FindFunction(0x82461530u);
  if (!fn82461530) {
    MCLA_LOG_WARN("W29-FEX-SKIP 82461530 missing");
    return 0;
  }
  static std::mutex s_fexMtx;
  std::lock_guard<std::mutex> dlock(s_fexMtx);
  static std::atomic<uint32_t> s_fexRun{0};
  const uint32_t runN = s_fexRun.fetch_add(1) + 1;
  if (runN > 8)
    return 0;
  static uint32_t s_prod = 0;
  static uint32_t s_sz = 0;
  if (s_prod == 0)
    s_prod = mem.Alloc(32, 16);
  if (s_sz == 0)
    s_sz = mem.Alloc(32, 16);
  if (!s_prod || !s_sz)
    return 0;

  uint32_t src = pkgBounce + 20u;
  uint32_t srcLeft = (pkgSz > 20u) ? (pkgSz - 20u) : 0u;
  const uint32_t xcCtx = MclaXcFreshCtx(mem, stack);
  if (!xcCtx)
    return 0;
  int frameN = 0;
  int destOk = 0;
  int destFail = 0;
  MCLA_LOG_WARN("W29-FEX #{} bounce={:08X} pkgSz={:08X} nsl={} "
                "+4={} +16={} (unc hint) pstream framedecode",
                runN, pkgBounce, pkgSz, nsl, ph[1], ph[4]);
  for (int si = 0; si < nsl; ++si) {
    const uint32_t dest = sl[si].pbase;
    const uint32_t destSz = sl[si].size;
    uint32_t filled = 0;
    int framesThis = 0;

    uint32_t pre[4] = {0};
    for (int k = 0; k < 4; ++k)
      (void)mem.ReadU32BE(dest + static_cast<uint32_t>(k * 4), &pre[k]);

    if (MclaHeadIsPlaceVt(pre[0]) || MclaHeadIsResourceImage(pre[0])) {
      MCLA_LOG_WARN("W30-GATE-FEX #{} dest={:08X} pre={:08X} â€” guest-owned "
                    "(place vt / rscHead); NEVER host FEX over dest",
                    si, dest, pre[0]);
      ++destOk;
      continue;
    }
    while (filled + 16 < destSz && srcLeft >= 2 && frameN < 256) {
      uint8_t hb[8] = {0};
      if (!mem.ReadBytes(src, hb, 8))
        break;
      uint32_t hdrSz = 0, uncomp = 0, payLen = 0;
      if (hb[0] == 0xFF) {
        if (srcLeft < 5)
          break;
        hdrSz = 5;
        uncomp = (uint32_t(hb[1]) << 8) | uint32_t(hb[2]);
        payLen = (uint32_t(hb[3]) << 8) | uint32_t(hb[4]);
      } else {
        hdrSz = 2;
        uncomp = 0x8000u;
        payLen = (uint32_t(hb[0]) << 8) | uint32_t(hb[1]);
      }
      if (payLen == 0 || hdrSz + payLen > srcLeft + 16u)
        break;
      const uint32_t room = destSz - filled;
      uint32_t tryOut = (uncomp > 16 && uncomp < room) ? uncomp : room;
      if (tryOut > room)
        tryOut = room;
      if (tryOut < 16)
        break;
      const uint32_t ctx = xcCtx;
      (void)mem.WriteU32BE(s_prod + 0, 0);
      (void)mem.WriteU32BE(s_sz + 0, tryOut);
      (void)mem.WriteU32BE(s_sz + 4, payLen);

      PPCContext p{};
      p.r1.u64 = stack ? stack : 0x006D8EC0u;
      p.r13.u64 = mcla::boot::HostSynthR13();
      p.r3.u64 = ctx + 20u;
      p.r4.u64 = uncomp ? uncomp : tryOut;
      p.r5.u64 = src + hdrSz;
      p.r6.u64 = payLen;
      p.r7.u64 = dest + filled;
      p.r8.u64 = tryOut;
      p.r9.u64 = s_prod;
      p.lr = 0x821BC380u;
      fn82461530(p, mcla::kernel::g_memory.base);
      const uint32_t ret = p.r3.u32;
      uint32_t frameOut = 0;
      (void)mem.ReadU32BE(s_prod + 0, &frameOut);
      const uint32_t fheadAddr = dest + filled;
      uint32_t fh[4] = {0};
      for (int k = 0; k < 4; ++k)
        (void)mem.ReadU32BE(fheadAddr + static_cast<uint32_t>(k * 4), &fh[k]);
      if (framesThis < 4 || (framesThis % 16) == 0)
        MCLA_LOG_WARN("W29-FEX-FRAME #{} dest={:08X}+{:05X} "
                      "src={:08X} payLen={} uncomp={} ret={:08X} "
                      "frameOut={} head=[{:08X} {:08X} {:08X} {:08X}]",
                      frameN, dest, filled, src, payLen, uncomp, ret, frameOut,
                      fh[0], fh[1], fh[2], fh[3]);
      if (ret != 0 || frameOut == 0 ||
          !HeadLooksStructured(reinterpret_cast<uint8_t *>(&fh[0]), 16)) {

        if (filled == 0 && fh[0] != 0 && fh[0] != 0xCDCDCDCDu &&
            !HeadIsRes(fh[0])) {
          for (int k = 0; k < 4; ++k)
            (void)mem.WriteU32BE(dest + static_cast<uint32_t>(k * 4), pre[k]);
        }
        src += hdrSz + payLen;
        srcLeft = (srcLeft > hdrSz + payLen) ? (srcLeft - hdrSz - payLen) : 0;
        ++frameN;
        ++framesThis;
        continue;
      }
      filled += frameOut;
      src += hdrSz + payLen;
      srcLeft = (srcLeft > hdrSz + payLen) ? (srcLeft - hdrSz - payLen) : 0;
      ++frameN;
      ++framesThis;
    }
    uint32_t dh[4] = {0};
    for (int k = 0; k < 4; ++k)
      (void)mem.ReadU32BE(dest + static_cast<uint32_t>(k * 4), &dh[k]);
    const bool ok = HeadIsRes(dh[0]) ||
                    (dh[0] != 0 && dh[0] != 0xCDCDCDCDu &&
                     dh[0] != 0xFFFFFFFFu && filled >= 64 &&
                     HeadLooksStructured(reinterpret_cast<uint8_t *>(&dh[0]),
                                         16));
    if (ok)
      ++destOk;
    else
      ++destFail;
    MCLA_LOG_WARN("W29-FEX-DEST #{} dest={:08X} vbase={:08X} sz={:08X} "
                  "filled={} frames={} pre=[{:08X} {:08X}] "
                  "head=[{:08X} {:08X} {:08X} {:08X}] ok={}",
                  si, dest, sl[si].vbase, destSz, filled, framesThis, pre[0],
                  pre[1], dh[0], dh[1], dh[2], dh[3], ok ? 1 : 0);
  }
  MCLA_LOG_WARN("W29-FEX-DONE #{} frames={} destOk={} destFail={} "
                "srcLeft={}",
                runN, frameN, destOk, destFail, srcLeft);
  return destOk;
}

static uint32_t MclaPlaceObjAddr() {
  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax; ++i) {
    const auto &r = g_mclaRebaseMap[i];
    if (r.vbase == 0x50000000u && r.pbase != 0u && r.size != 0u)
      return r.pbase;
  }
  return 0u;
}

static bool MclaFillPlaceObjFromDiu(auto &mem, uint32_t obj,
                                    const uint8_t *diu, size_t diuLen,
                                    uint32_t *outChildArr,
                                    uint32_t *outChildCnt,
                                    uint32_t *outEntryArr,
                                    const char **refused) {

  if (obj == 0u || diu == nullptr || diuLen < 0x3Eu)
    return false;
  const uint32_t magic = MclaBE(diu);
  if (magic != 0x44495500u)
    return false;
  const uint32_t vChild = MclaBE(diu + 12u);
  const uint32_t nChild =
      static_cast<uint32_t>((static_cast<uint32_t>(diu[16u]) << 8) |
                            static_cast<uint32_t>(diu[17u]));
  const uint32_t vEntry = MclaBE(diu + 24u);

  const uint16_t walkBound = static_cast<uint16_t>(
      (static_cast<uint32_t>(diu[50u]) << 8) | static_cast<uint32_t>(diu[51u]));
  const uint32_t vList = MclaBE(diu + 56u);
  const uint16_t nList = static_cast<uint16_t>(
      (static_cast<uint32_t>(diu[60u]) << 8) | static_cast<uint32_t>(diu[61u]));

  const bool childOk = MclaPtrInRebaseMap(vChild);
  const bool entryOk = MclaPtrInRebaseMap(vEntry);
  const bool listOk = MclaPtrInRebaseMap(vList);
  if (childOk) {
    (void)mem.WriteU32BE(obj + 12u, vChild);
    (void)mem.WriteU16BE(obj + 16u, static_cast<uint16_t>(nChild));
  }
  if (entryOk)
    (void)mem.WriteU32BE(obj + 24u, vEntry);

  (void)mem.WriteU16BE(obj + 50u, walkBound);

  if (listOk) {
    (void)mem.WriteU32BE(obj + 56u, vList);
    (void)mem.WriteU16BE(obj + 60u, nList);
  }
  if (outChildArr)
    *outChildArr = childOk ? vChild : 0u;
  if (outChildCnt)
    *outChildCnt = childOk ? nChild : 0u;
  if (outEntryArr)
    *outEntryArr = entryOk ? vEntry : 0u;
  if (refused) {
    if (!childOk && !entryOk)
      *refused = "DIU-VIRTUALS-UNRESOLVED";
    else if (!childOk)
      *refused = "DIU-CHILD-ARRAY-UNRESOLVED";
    else if (!entryOk)
      *refused = "DIU-ENTRY-ARRAY-UNRESOLVED";
    else
      *refused = "";
  }
  return true;
}

static uint32_t MclaResolveInAnswerMap(uint32_t virt) {
  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax; ++i) {
    const auto &r = g_mclaRebaseMap[i];
    if (r.size == 0u)
      continue;
    if (virt >= r.vbase && virt < r.vbase + r.size)
      return r.pbase + (virt - r.vbase);
  }
  return 0u;
}

static void MclaPlaceDispatchOnce() {
  static std::atomic<uint32_t> s_placeDispatch{0};
  const uint32_t n = s_placeDispatch.fetch_add(1) + 1;
  if (n > 1u)
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = MclaPlaceObjAddr();
  if (obj == 0u) {
    MCLA_LOG_WARN("PLACE-DISPATCH #{} SKIPPED reason=NO-0x50000000-REGION "
                  "nmap={}",
                  n, g_mclaRebaseCount);
    return;
  }

  (void)MclaPlaceContainerAtGuestAddr(obj);

  MclaPublishGuestRebaseTable();

  const std::vector<uint8_t> &cont = MclaUiXsfGolden(0x000A0000u);
  if (cont.size() < 0x28u || MclaBE(cont.data()) != 0x44495500u) {
    MCLA_LOG_WARN("PLACE-DISPATCH #{} obj={:08X} nmap={} diu=NONE "
                  "reason=NO-CONTAINER-HEAD (contSize={})",
                  n, obj, g_mclaRebaseCount,
                  static_cast<uint32_t>(cont.size()));
    return;
  }

  const uint32_t diuMagic = MclaBE(cont.data());
  const uint32_t diuP4 = MclaBE(cont.data() + 4u);
  const uint32_t diuP12 = MclaBE(cont.data() + 12u);
  const uint32_t diuP24 = MclaBE(cont.data() + 24u);

  uint32_t bandV = 0, bandP = 0, bandSz = 0;
  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax; ++i)
    if (g_mclaRebaseMap[i].vbase == 0x50000000u) {
      bandV = g_mclaRebaseMap[i].vbase;
      bandP = g_mclaRebaseMap[i].pbase;
      bandSz = g_mclaRebaseMap[i].size;
      break;
    }
  uint32_t childArr = 0, childCnt = 0, entryArr = 0;
  const char *refused = "";
  (void)MclaFillPlaceObjFromDiu(mem, obj, cont.data(), cont.size(), &childArr,
                                &childCnt, &entryArr, &refused);

  const uint32_t entryPhys =
      (entryArr != 0u) ? MclaResolveInAnswerMap(entryArr) : 0u;
  uint32_t entryProbe = 0;
  const bool entryReadable =
      (entryPhys != 0u) && mem.ReadU32BE(entryPhys, &entryProbe);
  uint16_t bound50 = 0;
  (void)mem.ReadU16BE(obj + 50u, &bound50);
  MCLA_LOG_WARN("PLACE-DISPATCH #{} obj={:08X} nmap={} pkg=000A0000 "
                "diuMagic={:08X} diuP4={:08X} diuP12={:08X} diuP24={:08X} "
                "diuP50={} diuP56={:08X} diuP60={} "
                "band=[{:08X} {:08X} {:08X}] childArr={:08X} childCnt={} "
                "entryArr={:08X} entryPhys={:08X} entryReadable={} bound50={} "
                "refused='{}'",
                n, obj, g_mclaRebaseCount, diuMagic, diuP4, diuP12, diuP24,
                static_cast<uint32_t>((static_cast<uint32_t>(cont[50u]) << 8) |
                                      static_cast<uint32_t>(cont[51u])),
                MclaBE(cont.data() + 56u),
                static_cast<uint32_t>((static_cast<uint32_t>(cont[60u]) << 8) |
                                      static_cast<uint32_t>(cont[61u])),
                bandV, bandP, bandSz, childArr, childCnt, entryArr, entryPhys,
                entryReadable ? 1 : 0, bound50, refused);

  if (childArr == 0u || childCnt == 0u) {
    MCLA_LOG_WARN("PLACE-DISPATCH #{} obj={:08X} SKIPPED "
                  "reason=DIU-WALK-FIELDS-UNRESOLVED (diuP12={:08X} "
                  "diuP24={:08X} bandSize={:08X})",
                  n, obj, diuP12, diuP24, bandSz);
    return;
  }

  if (entryArr == 0u) {
    MCLA_LOG_WARN("PLACE-DISPATCH #{} obj={:08X} SKIPPED "
                  "reason=DIU-ENTRY-ARRAY-UNRESOLVED (diuP24={:08X} "
                  "entryPhys={:08X})",
                  n, obj, diuP24, entryPhys);
    return;
  }
  if (!entryReadable) {
    MCLA_LOG_WARN("PLACE-DISPATCH #{} obj={:08X} SKIPPED "
                  "reason=ENTRY-ARRAY-NOT-READABLE (entryPhys={:08X} "
                  "diuP24={:08X}) -- the container's bytes are not placed at "
                  "the address the guest's table names",
                  n, obj, entryPhys, diuP24);
    return;
  }
  auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u);
  if (!place)
    return;
  static uint32_t s_placeCtx = 0;
  if (s_placeCtx == 0)
    s_placeCtx = mem.Alloc(64, 16);
  if (s_placeCtx == 0)
    return;
  MclaArmRebaseCtx(s_placeCtx);
  PPCContext p{};
  p.r1.u64 = 0x006D8CE0u;
  p.r13.u64 = mcla::boot::HostSynthR13();
  p.r3.u64 = obj;
  p.r4.u64 = s_placeCtx;
  place(p, mcla::kernel::g_memory.base);
  uint32_t vt = 0, arr = 0, ent24 = 0;
  uint16_t cnt = 0, b50 = 0;
  (void)mem.ReadU32BE(obj + 0u, &vt);
  (void)mem.ReadU32BE(obj + 12u, &arr);
  (void)mem.ReadU16BE(obj + 16u, &cnt);

  (void)mem.ReadU16BE(obj + 50u, &b50);
  (void)mem.ReadU32BE(obj + 24u, &ent24);
  MCLA_LOG_WARN("PLACE-DISPATCH-DONE #{} obj={:08X} vt={:08X} arr={:08X} "
                "cnt={} bound50={} entry24={:08X}",
                n, obj, vt, arr, cnt, b50, ent24);
}

static int MclaJob2DecompressAndDistribute(PPCContext &ctx) {

  if (!kJ2DistReplay)
    return 0;
  static std::mutex s_j2distMtx;
  std::lock_guard<std::mutex> dlock(s_j2distMtx);
  static std::atomic<uint32_t> s_j2distRun{0};
  const uint32_t runN = s_j2distRun.fetch_add(1) + 1;
  if (runN > 24)
    return 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  constexpr uint32_t kPkg = 0xA0000u;
  const uint32_t pkgSz = PackageSizeAt(kPkg);

  const uint32_t inflater = s_guestInflaterR3.load();
  uint32_t xmemCtx = s_xmemCtx.load();
  if (inflater && xmemCtx == 0) {
    uint32_t w0 = 0;
    if (mem.ReadU32BE(inflater, &w0) && w0 != 0 && w0 != 0xCDCDCDCDu)
      xmemCtx = w0;
    if (xmemCtx)
      s_xmemCtx.store(xmemCtx);
  }
  if (inflater == 0 && xmemCtx == 0) {

    uint32_t dummy[4] = {0};
    MclaCensusInflaterFamily(mem, 0);
    (void)dummy;
  }

  uint32_t wantOut = 0x80000u;
  uint32_t h16 = 0;
  {
    std::vector<uint8_t> hdr(32);
    if (MclaLoadPkgWindow(kPkg, 0, 32, hdr) && hdr.size() >= 32) {
      h16 = MclaBE(hdr.data() + 16);
      const uint32_t h28 = MclaBE(hdr.data() + 28);
      if (h16 > 16 && h16 < 0x200000u)
        wantOut = h16;
      if ((h28 & 0x000FFFFFu) > wantOut && (h28 & 0x000FFFFFu) < 0x200000u)
        wantOut = h28 & 0x000FFFFFu;
      if (wantOut < 0x80000u)
        wantOut = 0x80000u;
    }
  }
  uint32_t pstreamSum = 0;
  struct DistSlice {
    uint32_t vbase, pbase, size;
  };
  DistSlice slices[kMclaRebaseMax] = {};
  int nSlice = 0;
  for (int i = 0; i < g_mclaRebaseCount && i < kMclaRebaseMax; ++i) {
    const auto &r = g_mclaRebaseMap[i];
    if (r.pbase == 0 || r.size == 0)
      continue;
    if (r.pbase >= 0xB7000000u && r.pbase < 0xB8000000u &&
        IsJob2UiDest(r.pbase)) {
      pstreamSum += r.size;
      slices[nSlice++] = {r.vbase, r.pbase, r.size};
    }
  }

  for (int i = 0; i < nSlice; ++i)
    for (int j = i + 1; j < nSlice; ++j)
      if (slices[j].vbase < slices[i].vbase) {
        const DistSlice t = slices[i];
        slices[i] = slices[j];
        slices[j] = t;
      }
  if (pstreamSum > wantOut && pstreamSum < 0x200000u)
    wantOut = pstreamSum;
  if (wantOut > 0x200000u)
    wantOut = 0x200000u;

  static uint32_t s_outBuf = 0;
  static uint32_t s_pkgFull = 0;
  static uint32_t s_st = 0;
  static uint32_t s_stack = 0;
  static uint32_t s_sizePtrs = 0;
  if (s_outBuf == 0)
    s_outBuf = mem.Alloc(0x200000u, 16);
  if (s_pkgFull == 0)
    s_pkgFull = mem.Alloc(pkgSz + 32u, 16);
  if (s_st == 0)
    s_st = mem.Alloc(64, 16);
  if (s_sizePtrs == 0)
    s_sizePtrs = mem.Alloc(32, 16);
  if (s_stack == 0) {
    const uint32_t raw = mem.Alloc(0x800, 16);
    s_stack = raw ? (raw + 0x700u) : 0u;
  }
  if (!s_outBuf || !s_pkgFull || !s_st || !s_sizePtrs)
    return 0;

  MCLA_LOG_WARN("J2-DIST #{} pkg={:08X} pkgSz={:08X} wantOut={} h16={:08X} "
                "nmap={} nSlice={} inflater={:08X} xmemCtx={:08X} pstreamSum={}",
                runN, kPkg, pkgSz, wantOut, h16, g_mclaRebaseCount, nSlice,
                inflater, xmemCtx, pstreamSum);

  {
    uint32_t loaded = 0;
    for (uint32_t off = 0; off < pkgSz; off += 0x8000u) {
      std::vector<uint8_t> win;
      const uint32_t want =
          (pkgSz - off > 0x8000u) ? 0x8000u : (pkgSz - off);
      if (!MclaLoadPkgWindow(kPkg, off, want, win) || win.size() < 4)
        break;
      if (!mem.WriteBytes(s_pkgFull + off, win.data(),
                          static_cast<uint32_t>(win.size())))
        break;
      loaded += static_cast<uint32_t>(win.size());
      if (win.size() < want)
        break;
    }
    uint32_t ph[6] = {0};
    for (int i = 0; i < 6; ++i)
      (void)mem.ReadU32BE(s_pkgFull + static_cast<uint32_t>(i * 4), &ph[i]);
    MCLA_LOG_WARN("J2-DIST-PKG bounce={:08X} loaded={} head="
                  "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                  s_pkgFull, loaded, ph[0], ph[1], ph[2], ph[3], ph[4], ph[5]);
    if (loaded < 32 || ph[0] != 0x05435352u) {
      MCLA_LOG_WARN("J2-DIST-PKG-FAIL loaded={} head={:08X} (want RSC5)",
                    loaded, ph[0]);
      return 0;
    }
  }

  MclaLogXsfTocCensus("J2-DIST");
  int fexOk = 0;
  {
    fexOk = MclaJ2FrameExtract(mem, s_pkgFull, pkgSz, s_stack ? s_stack : 0);
    MCLA_LOG_WARN("W29-FEX-RESULT ok={}/{} (structured dests)", fexOk, nSlice);
  }
  const bool skipLinearDist = (fexOk > 0);

  {
    std::vector<uint8_t> z(256, 0);
    (void)mem.WriteBytes(s_outBuf, z.data(), 256);
  }

  bool inflated = false;
  uint32_t produced = 0;

  {
    const uint32_t outCap =
        (wantOut > 0x200000u) ? 0x200000u : wantOut;
    produced = MclaXcDecodeFullStream(mem, s_pkgFull, pkgSz, s_outBuf,
                                      outCap, s_stack);

    inflated = produced >= wantOut;
    if (!inflated && produced > 0) {
      MCLA_LOG_WARN("J2-DIST-PARTIAL produced={} wantOut={}, trying per-frame",
                    produced, wantOut);
      produced = 0;
    }
    if (!inflated) {

      produced = MclaXcDecodeGuestFrames(mem, s_pkgFull, pkgSz, s_outBuf,
                                         outCap, s_stack);
      inflated = produced > 0;
    }
    if (!inflated) {

      produced = MclaXcDecodeGuestInflate(mem, s_pkgFull, pkgSz, s_outBuf,
                                          outCap, s_stack);
      inflated = produced > 0;
    }
    if (!inflated) {

      uint32_t big = wantOut;
      if (big < pstreamSum)
        big = pstreamSum;
      if (big < 0x80000u)
        big = 0x80000u;
      if (big > 0x200000u)
        big = 0x200000u;
      if (big != outCap) {
        produced = MclaXcDecodeFullStream(mem, s_pkgFull, pkgSz, s_outBuf,
                                          big, s_stack);
        inflated = produced > 0;
        if (!inflated)
          produced = MclaXcDecodeGuestInflate(mem, s_pkgFull, pkgSz, s_outBuf,
                                              big, s_stack);
        inflated = produced > 0;
        if (!inflated)
          produced = MclaXcDecodeGuestFrames(mem, s_pkgFull, pkgSz, s_outBuf,
                                             big, s_stack);
        inflated = produced > 0;
      }
    }
  }

  {
    uint32_t ctx4 = 0, ctx0 = 0, sc[8] = {0};
    if (xmemCtx && xmemCtx != 0xCDCDCDCDu) {
      (void)mem.ReadU32BE(xmemCtx + 0, &ctx0);
      (void)mem.ReadU32BE(xmemCtx + 4, &ctx4);
    }
    for (int i = 0; i < 8; ++i)
      (void)mem.ReadU32BE(s_outBuf + static_cast<uint32_t>(i * 64), &sc[i]);
    uint32_t infW[4] = {0};
    if (inflater && inflater >= 0x80000000u)
      for (int i = 0; i < 4; ++i)
        (void)mem.ReadU32BE(inflater + static_cast<uint32_t>(i * 4), &infW[i]);
    MCLA_LOG_WARN("J2-DIST-CENSUS inflater={:08X} infW=[{:08X} {:08X} "
                  "{:08X} {:08X}] xmemCtx={:08X} ctx0={:08X} ctx+4={:08X} "
                  "(XMem requires ctx+4==1) scratch@[0,64,128,192,256,320,"
                  "384,448]=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X}] produced={}",
                  inflater, infW[0], infW[1], infW[2], infW[3], xmemCtx, ctx0,
                  ctx4, sc[0], sc[1], sc[2], sc[3], sc[4], sc[5], sc[6],
                  sc[7], produced);
  }

  int nPlus24 = 0;
  uint32_t plus24p[16] = {0}, plus24v[16] = {0};
  {
    nPlus24 = MclaCensusPlus24List(mem, 0xB7B41000u, plus24p, plus24v, 16);

    static const uint32_t kLead[] = {
        0xB79BE0F0u, 0xB7B6CC00u, 0xB7988D10u, 0xB7B6BF60u,
        0xB7B6C6E0u, 0xB7B67C60u, 0xB7B6C8C0u,
    };
    for (uint32_t p : kLead) {
      uint32_t w[6] = {0};
      for (int k = 0; k < 6; ++k)
        (void)mem.ReadU32BE(p + static_cast<uint32_t>(k * 4), &w[k]);
      const bool swfc = (w[0] & 0xFFFF0000u) == 0x82080000u;
      MCLA_LOG_WARN("W26-PLUS24-NODE @{:08X} [{:08X} {:08X} {:08X} {:08X} "
                    "{:08X} {:08X}] swfc={}",
                    p, w[0], w[1], w[2], w[3], w[4], w[5],
                    swfc ? 1 : 0);
      if (swfc && nPlus24 < 16) {
        bool dup = false;
        for (int j = 0; j < nPlus24; ++j)
          if (plus24p[j] == p)
            dup = true;
        if (!dup) {
          plus24p[nPlus24] = p;
          plus24v[nPlus24] = w[0];
          MCLA_LOG_WARN("W26-PLUS24-SWFC #{} obj={:08X} vt={:08X} (lead)",
                        nPlus24, p, w[0]);
          ++nPlus24;
        }
      }
    }

    if (nPlus24 > 0) {
      uint32_t arr = 0;
      uint16_t cnt = 0;
      (void)mem.ReadU32BE(0xB7B41000u + 12, &arr);
      (void)mem.ReadU16BE(0xB7B41000u + 16, &cnt);
      uint32_t a0 = 0;
      if (arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu)
        (void)mem.ReadU32BE(arr, &a0);
      bool has = false;
      for (int i = 0; i < nPlus24; ++i)
        if (a0 == plus24p[i])
          has = true;
      if (!has && arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu && MclaFixedAddrLive(0xB7B41000u)) {
        const int nb = nPlus24 > 8 ? 8 : nPlus24;
        for (int i = 0; i < nb; ++i)
          (void)mem.WriteU32BE(arr + static_cast<uint32_t>(i * 4), plus24p[i]);
        (void)mem.WriteU16BE(0xB7B41000u + 16,
                             static_cast<uint16_t>(nb));
        MCLA_LOG_WARN("W26-ARR-BIND-PLUS24 arr={:08X} n={} arr0={:08X}"
                      "->{:08X} vt0={:08X}",
                      arr, nb, a0, plus24p[0], plus24v[0]);

        if (auto *placeB =
                mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
          static uint32_t s_bindCtx = 0;
          if (s_bindCtx == 0)
            s_bindCtx = mem.Alloc(64, 16);
          if (s_bindCtx) {
            MclaArmRebaseCtx(s_bindCtx);
            PPCContext pB;
            pB.r1.u64 = s_stack ? s_stack : 0x006D8EC0u;
            pB.r13.u64 = mcla::boot::HostSynthR13();
            pB.r3.u64 = 0xB7B41000u;
            pB.r4.u64 = s_bindCtx;
            MCLA_LOG_WARN("W26-PLUS24-PLACE arr={:08X} n={} â€” re-dispatch "
                          "825EF100 after +24 bind",
                          arr, nb);
            placeB(pB, mcla::kernel::g_memory.base);
            uint32_t vt6 = 0, arr6 = 0, a6 = 0;
            uint16_t cnt6 = 0;
            (void)mem.ReadU32BE(0xB7B41000u, &vt6);
            (void)mem.ReadU32BE(0xB7B41000u + 12, &arr6);
            (void)mem.ReadU16BE(0xB7B41000u + 16, &cnt6);
            if (arr6 && arr6 != 0xCDCDCDCDu && arr6 != 0xFFFFFFFFu)
              (void)mem.ReadU32BE(arr6, &a6);
            MCLA_LOG_WARN("W26-PLUS24-PLACE-DONE vt={:08X} arr={:08X} "
                          "[arr]={:08X} cnt={}",
                          vt6, arr6, a6, cnt6);
          }
        }
      }
    }
    MCLA_LOG_WARN("J2-DIST-PLUS24 n={} (produced={} inflater={:08X})",
                  nPlus24, produced, inflater);
  }

  constexpr uint32_t kHeads[] = {
      0xB7B41000u, 0xB7981000u, 0xB79A1000u, 0xB7B61000u,
      0xB7B71000u, 0xB79C1000u, 0xB79E1000u,
  };
  for (uint32_t d : kHeads) {
    uint32_t h[4] = {0};
    for (int k = 0; k < 4; ++k)
      (void)mem.ReadU32BE(d + static_cast<uint32_t>(k * 4), &h[k]);
    MCLA_LOG_WARN("J2-DIST-DESTHEAD @{:08X} [{:08X} {:08X} {:08X} {:08X}]",
                  d, h[0], h[1], h[2], h[3]);
  }
  {
    uint32_t aw[8] = {0};
    for (int i = 0; i < 8; ++i)
      (void)mem.ReadU32BE(0xB7B6D9B4u + static_cast<uint32_t>(i * 4), &aw[i]);
    MCLA_LOG_WARN("J2-DIST-ARR B7B6D9B4 "
                  "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                  aw[0], aw[1], aw[2], aw[3], aw[4], aw[5], aw[6], aw[7]);
  }

  if (!inflated) {

    MCLA_LOG_WARN("J2-DIST-NOINFLATE inflater={:08X} xmemCtx={:08X} "
                  "nPlus24={} produced={} â€” host XC produced no live image; "
                  "census/bind only (refuse InflateBegin r3=0)",
                  inflater, xmemCtx, nPlus24, produced);
    (void)ctx;
    return 0;
  }

  auto HeadLooksStructured = [](const uint8_t *p, uint32_t n) -> bool {
    if (!p || n < 8)
      return false;
    const uint32_t h = MclaBE(p);
    if ((h & 0xFFFFFF00u) == 0x44365500u ||
        (h & 0xFFFFFF00u) == 0x44495500u || (h & 0xFFFFu) == 0x5500u)
      return true;
    if (h == 0x00019249u || h == 0x05435352u || h == 0x0FF512EFu)
      return true;

    int live = 0, zeros = 0;
    const uint32_t lim = n < 64u ? n : 64u;
    for (uint32_t bi = 0; bi + 4 <= lim; bi += 4) {
      const uint32_t w = MclaBE(p + bi);
      if (w == 0)
        ++zeros;
      else if (w != 0xCDCDCDCDu && w != 0xFFFFFFFFu)
        ++live;
    }
    if (live == 0)
      return false;
    if (live >= 12 && zeros <= 2)
      return false;
    return (zeros >= 1 && live <= 10);
  };
  auto HeadIsResourceImage = [](uint32_t h) -> bool {
    return (h & 0xFFFFFF00u) == 0x44365500u ||
           (h & 0xFFFFFF00u) == 0x44495500u || (h & 0xFFFFu) == 0x5500u ||
           h == 0x00019249u || h == 0x05435352u || h == 0x0FF512EFu;
  };
  (void)HeadIsResourceImage;
  const uint32_t imgLimit =
      (produced > 0 && produced < wantOut) ? produced : wantOut;
  int wrote = 0;
  uint32_t imgOff = 0;

  if (skipLinearDist) {
    MCLA_LOG_WARN("W29-DIST-SKIP-LINEAR fexOk={} â€” keep frame-extract dests",
                  fexOk);
  }
  for (int i = 0; i < nSlice && !skipLinearDist; ++i) {
    const auto &s = slices[i];
    if (imgOff >= imgLimit)
      break;

    {
      uint32_t ph0 = 0;
      (void)mem.ReadU32BE(s.pbase, &ph0);
      if (MclaHeadIsPlaceVt(ph0) || MclaHeadIsResourceImage(ph0)) {
        MCLA_LOG_WARN("W30-GATE-DIST dest={:08X} head={:08X} â€” guest-owned; "
                      "skip host J2-DIST slice",
                      s.pbase, ph0);
        imgOff += s.size;
        continue;
      }
    }
    uint32_t n = s.size;
    if (imgOff + n > imgLimit)
      n = imgLimit - imgOff;
    if (n == 0)
      continue;
    std::vector<uint8_t> chunk(n);
    if (!mem.ReadBytes(s_outBuf + imgOff, chunk.data(), n))
      break;

    {
      bool anyLive = false;
      for (uint32_t bi = 0; bi < n && bi < 256u; bi += 4) {
        const uint32_t w = MclaBE(chunk.data() + bi);
        if (w != 0 && w != 0xCDCDCDCDu && w != 0xFFFFFFFFu) {
          anyLive = true;
          break;
        }
      }
      if (anyLive && !HeadLooksStructured(chunk.data(), n)) {
        MCLA_LOG_WARN(
            "W28-DIST-ENTROPY dest={:08X} n={} imgOff={:08X} "
            "head={:08X} â€” skip entropy plant",
            s.pbase, n, imgOff, MclaBE(chunk.data()));
        imgOff += n;
        continue;
      }
      if (!anyLive && n >= 16) {
        MCLA_LOG_WARN("J2-DIST-SLICE-ZERO dest={:08X} n={} imgOff={:08X} "
                      "â€” skip empty slice",
                      s.pbase, n, imgOff);
        imgOff += n;
        continue;
      }
    }
    if (!mem.WriteBytes(s.pbase, chunk.data(), n)) {
      MCLA_LOG_WARN("J2-DIST-SLICE-FAIL dest={:08X} n={} imgOff={}",
                    s.pbase, n, imgOff);
      imgOff += n;
      continue;
    }
    uint32_t dh[4] = {0};
    for (int k = 0; k < 4; ++k)
      (void)mem.ReadU32BE(s.pbase + static_cast<uint32_t>(k * 4), &dh[k]);
    MCLA_LOG_WARN("J2-DIST-SLICE #{} dest={:08X} vbase={:08X} n={} "
                  "imgOff={:08X} destHead=[{:08X} {:08X} {:08X} {:08X}]",
                  i, s.pbase, s.vbase, n, imgOff, dh[0], dh[1], dh[2], dh[3]);
    imgOff += n;
    ++wrote;
  }

  {
    static uint32_t s_w27PlaceCtx = 0;
    if (s_w27PlaceCtx == 0)
      s_w27PlaceCtx = mem.Alloc(64, 16);
    if (MclaFixedAddrLive(0xB7B41000u))
    if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
      if (s_w27PlaceCtx) {
        uint32_t hw[8] = {0};
        for (int k = 0; k < 8; ++k)
          (void)mem.ReadU32BE(0xB7B41000u + static_cast<uint32_t>(k * 4), &hw[k]);
        const bool poisonFill =
            MclaRepeatedRscFill(hw);
        if (poisonFill) {
          MCLA_LOG_WARN("W27-SKIP-POISON obj=B7B41000 head={:08X} {:08X} {:08X} {:08X} "
                        "— 16-byte fill pattern, no synthetic place",
                        hw[0], hw[1], hw[2], hw[3]);
        } else {
        MclaCompleteRscRebaseBeforePlace(0xB7B41000u);
        MclaArmRebaseCtx(s_w27PlaceCtx);
        uint32_t vt0 = 0, arr0 = 0;
        (void)mem.ReadU32BE(0xB7B41000u, &vt0);
        (void)mem.ReadU32BE(0xB7B41000u + 12, &arr0);
        PPCContext pB{};
        pB.r1.u64 = s_stack ? s_stack : 0x006D8EC0u;
        pB.r13.u64 = mcla::boot::HostSynthR13();
        pB.r3.u64 = 0xB7B41000u;
        pB.r4.u64 = s_w27PlaceCtx;
        MCLA_LOG_WARN("W27-PLACE-AFTER-XC wrote={} produced={} "
                      "vtBefore={:08X} arrBefore={:08X}",
                      wrote, produced, vt0, arr0);
        place(pB, mcla::kernel::g_memory.base);
        uint32_t vt = 0, arr = 0, a0 = 0;
        uint16_t cnt = 0;
        (void)mem.ReadU32BE(0xB7B41000u, &vt);
        (void)mem.ReadU32BE(0xB7B41000u + 12, &arr);
        (void)mem.ReadU16BE(0xB7B41000u + 16, &cnt);
        if (arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu)
          (void)mem.ReadU32BE(arr, &a0);
        int nChild = 0;
        uint32_t kids[8] = {0}, kvts[8] = {0};
        nChild = MclaCensusSwfcChildren(mem, kids, kvts, 8);
        uint32_t aw[8] = {0};
        for (int i = 0; i < 8; ++i)
          (void)mem.ReadU32BE(0xB7B6D9B4u + static_cast<uint32_t>(i * 4),
                              &aw[i]);
        constexpr uint32_t kHeads2[] = {
            0xB7B41000u, 0xB7981000u, 0xB79A1000u, 0xB7B61000u,
            0xB7B71000u, 0xB79C1000u, 0xB79E1000u,
        };
        for (uint32_t d : kHeads2) {
          uint32_t h[4] = {0};
          for (int k = 0; k < 4; ++k)
            (void)mem.ReadU32BE(d + static_cast<uint32_t>(k * 4), &h[k]);
          MCLA_LOG_WARN("W27-DESTHEAD @{:08X} [{:08X} {:08X} {:08X} {:08X}]",
                        d, h[0], h[1], h[2], h[3]);
        }
        MCLA_LOG_WARN("W27-PLACE-AFTER-XC-DONE vt={:08X} arr={:08X} "
                      "[arr]={:08X} cnt={} nChild={} arrWords="
                      "[{:08X} {:08X} {:08X} {:08X}]",
                      vt, arr, a0, cnt, nChild, aw[0], aw[1], aw[2], aw[3]);

        if (MclaHeadIsPlaceVt(vt))
          (void)MclaW30BindPstreamChildren(mem, 0xB7B41000u,
                                           s_stack ? s_stack : 0);
        }
      }
    }
  }

  MclaPlaceDispatchOnce();
  (void)ctx;
  return wrote;
}

void MclaCompleteRscRebaseBeforePlace(uint32_t obj)
{
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (obj == 0 || obj == 0xCDCDCDCDu)
    return;

  uint32_t poisonHead[8] = {0};
  for (int k = 0; k < 8; ++k)
    (void)mem.ReadU32BE(obj + static_cast<uint32_t>(k * 4), &poisonHead[k]);
  if (MclaRepeatedRscFill(poisonHead)) {
    static std::atomic<uint32_t> s_rscPoison{0};
    const uint32_t pn = s_rscPoison.fetch_add(1) + 1;
    if (pn <= 8u || (pn % 256u) == 0u)
      MCLA_LOG_WARN("RSC-SKIP-POISON obj={:08X} head={:08X} {:08X} {:08X} {:08X} "
                    "- 16-byte fill pattern; no rebase or child walk",
                    obj, poisonHead[0], poisonHead[1], poisonHead[2], poisonHead[3]);
    return;
  }

  if (!MclaRscPlaceAdmissible(obj, poisonHead, "RSC-SKIP-STRUCT", true))
    return;

  MclaPublishGuestRebaseTable();

  auto rebasePtr = [&](uint32_t p) -> uint32_t {
    if (!MclaIsPstreamVirtual(p))
      return p;
    for (int i = 0; i < g_mclaRebaseCount; ++i)
    {
      const uint32_t vb = g_mclaRebaseMap[i].vbase;
      const uint32_t pb = g_mclaRebaseMap[i].pbase;
      const uint32_t sz = g_mclaRebaseMap[i].size;
      if (sz != 0 && p >= vb && p < vb + sz)
        return pb + (p - vb);
    }
    return p;
  };

  uint32_t rh[16] = {0};
  for (int i = 0; i < 16; ++i)
    (void)mem.ReadU32BE(obj + static_cast<uint32_t>(i * 4), &rh[i]);
  const uint32_t vt = rh[0];
  const bool rscHead =
      (vt & 0xFFFFFF00u) == 0x44495500u ||
      (vt & 0xFFFFFF00u) == 0x44365500u || (vt & 0xFFFFu) == 0x5500u;
  MCLA_LOG_WARN("RSC-CENSUS-44495500 obj={:08X} vt={:08X} "
                "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] "
                "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] "
                "nmap={}",
                obj, vt, rh[0], rh[1], rh[2], rh[3], rh[4], rh[5], rh[6],
                rh[7], rh[8], rh[9], rh[10], rh[11], rh[12], rh[13], rh[14],
                rh[15], g_mclaRebaseCount);

  uint32_t headRewritten = 0;
  for (int i = 0; i < 16; ++i)
  {
    if (!MclaIsPstreamVirtual(rh[i]))
      continue;
    const uint32_t np = rebasePtr(rh[i]);
    if (np != rh[i])
    {
      (void)mem.WriteU32BE(obj + static_cast<uint32_t>(i * 4), np);
      MCLA_LOG_WARN("RSC-REBASE-PREPLACE [{}] {:08X} -> {:08X}",
                    obj + static_cast<uint32_t>(i * 4), rh[i], np);
      rh[i] = np;
      ++headRewritten;
    }
  }

  uint32_t childGate = 0, childRebased = 0;
  static const char *kGateCls[] = {"ok", "gate-bad", "poison", "zero"};
  for (int i = 1; i < 16; ++i)
  {
    const uint32_t w = rh[i];
    if (!MclaPtrIsKnownPhys(w) && !MclaPtrInRebaseMap(w))
      continue;
    if (w < 0x80000000u)
      continue;
    uint32_t cw[8] = {0};
    for (int k = 0; k < 8; ++k)
      (void)mem.ReadU32BE(w + static_cast<uint32_t>(k * 4), &cw[k]);

    for (int k = 0; k < 8; ++k)
    {
      if (!MclaIsPstreamVirtual(cw[k]))
        continue;
      const uint32_t np = rebasePtr(cw[k]);
      if (np != cw[k])
      {
        (void)mem.WriteU32BE(w + static_cast<uint32_t>(k * 4), np);
        MCLA_LOG_WARN("RSC-CHILD-REBASE [{:08X}] {:08X} -> {:08X}",
                      w + static_cast<uint32_t>(k * 4), cw[k], np);
        cw[k] = np;
        ++childRebased;
      }
    }
    MCLA_LOG_WARN("RSC-CHILD-DUMP obj={:08X}[{}] -> {:08X} "
                  "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                  obj, i, w, cw[0], cw[1], cw[2], cw[3], cw[4], cw[5], cw[6],
                  cw[7]);
    for (int k = 0; k < 8; ++k)
    {
      const uint32_t v = cw[k];
      const char *cls = kGateCls[0];
      if (v == 0)
        cls = kGateCls[3];
      else if (v == 0xCDCDCDCDu || (v & 0xFFFFFF00u) == 0xCDCD0000u)
        cls = kGateCls[2];
      else if (MclaPtrIsGateBad(v))
      {
        cls = kGateCls[1];
        ++childGate;
      }
      if (cls != kGateCls[0])
        MCLA_LOG_WARN("RSC-CHILD-WORD {:08X}[{}] = {:08X} {}", w, k, v, cls);
    }
  }

  const uint32_t arr = rh[3];
  uint32_t arr0 = 0;
  if (arr != 0 && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu)
    (void)mem.ReadU32BE(arr, &arr0);
  const char *arrCls = "ok";
  if (arr0 == 0)
    arrCls = "zero";
  else if (arr0 == 0xCDCDCDCDu || (arr0 & 0xFFFFFF00u) == 0xCDCD0000u)
    arrCls = "poison";
  else if (MclaPtrIsGateBad(arr0))
    arrCls = "gate-bad";
  MCLA_LOG_WARN("RSC-ARR-CENSUS obj={:08X} arr={:08X} [arr]={:08X} cls={} "
                "rscHead={} headRewritten={} childRebased={} childGate={}",
                obj, arr, arr0, arrCls, rscHead ? 1 : 0, headRewritten,
                childRebased, childGate);

  static std::atomic<uint32_t> s_preplaceNest{0};
  const uint32_t nestN = s_preplaceNest.fetch_add(1) + 1;
  if (nestN <= 4 && g_mclaRebaseCount > 0)
  {
    uint32_t scanned = 0, nested = 0;
    for (int i = 0; i < g_mclaRebaseCount; ++i)
    {
      const uint32_t pbase = g_mclaRebaseMap[i].pbase;
      const uint32_t size = g_mclaRebaseMap[i].size;
      if (pbase == 0 || size < 4 || size > 0x400000u)
        continue;
      for (uint32_t off = 0; off + 4 <= size; off += 4)
      {
        uint32_t v = 0;
        if (!mem.ReadU32BE(pbase + off, &v))
          break;
        ++scanned;
        if (!MclaIsPstreamVirtual(v))
          continue;
        const uint32_t np = rebasePtr(v);
        if (np != v)
        {
          (void)mem.WriteU32BE(pbase + off, np);
          ++nested;
        }
      }
    }
    MCLA_LOG_WARN("RSC-NEST-PREPLACE #{} obj={:08X} scanned={} nested={}",
                  nestN, obj, scanned, nested);
  }
  MCLA_LOG_WARN("RSC-REBASE-PREPLACE-DONE obj={:08X} nmap={} "
                "headRewritten={} childRebased={} childGate={} nestPass={}",
                obj, g_mclaRebaseCount, headRewritten, childRebased, childGate,
                nestN);
}


static std::atomic<uint32_t> g_placeDeferred{0};
static uint32_t g_placeObj = 0xB7B41000u;

static std::mutex g_job2SharedMtx;
static uint32_t g_job2SharedWalk = 0;
static std::mutex g_j2ServedMtx;
static std::unordered_map<uint32_t, uint32_t> g_j2ServedCnt;

static uint32_t MclaDestCapFromPstream(uint32_t dest) {

  switch (dest) {
  case 0xB7B41000u:
  case 0xB7981000u:
  case 0xB79A1000u:
    return 0x20000u;
  case 0xB7B61000u:
  case 0xB79C1000u:
    return 0x10000u;
  case 0xB7B71000u:
    return 0x8000u;
  default:
    return 0x20000u;
  }
}

static uint32_t MclaUiXsfUnc(uint32_t pkg);

static bool MclaForceServePkgForDest(uint32_t outPtr, uint32_t st,
                                     bool hostInflate,
                                     uint32_t pkgHint = 0u) {
  if (outPtr == 0 || outPtr == 0xCDCDCDCDu)
    return false;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t baseOff =
      pkgHint != 0u ? pkgHint : AssignPackageForDest(outPtr);
  const uint32_t winBytes = 0x8000u;
  const bool job2 = IsJob2UiDest(outPtr);
  uint32_t walkPos = 0;
  if (job2) {
    std::lock_guard<std::mutex> wl(g_job2SharedMtx);
    walkPos = g_job2SharedWalk;
  } else {
    std::lock_guard<std::mutex> wl(g_destPkgMtx);
    walkPos = g_destPkgWalk[outPtr];
  }
  std::vector<uint8_t> pkgWin;
  if (!MclaLoadPkgWindow(baseOff, walkPos, winBytes, pkgWin) ||
      pkgWin.size() < 16) {

    if (walkPos != 0) {
      pkgWin.clear();
      if (!MclaLoadPkgWindow(baseOff, 0, winBytes, pkgWin) ||
          pkgWin.size() < 16)
        return false;
      walkPos = 0;
      if (job2) {
        std::lock_guard<std::mutex> wl(g_job2SharedMtx);
        g_job2SharedWalk = 0;
      }
    } else {
      return false;
    }
  }

  const uint32_t declaredUnc = MclaUiXsfUnc(baseOff);
  const uint32_t contHead = MclaBE(pkgWin.data());
  const char *refuseWhy = nullptr;
  if (!kPathBEnqueueUI && job2 && walkPos > 0 && pkgWin.size() >= 4 &&
      contHead != 0x05435352u && contHead != 0x0FF512EFu) {
    refuseWhy = "CONTINUATION-HEAD-NOT-RSC5-OR-XCOMPRESS";
  } else if (declaredUnc == 0u) {
    refuseWhy = "NO-DECLARED-UNC-ST+12-UNPUBLISHABLE";
  }
  if (refuseWhy != nullptr) {
    static std::mutex s_refMtx;
    static std::unordered_map<uint32_t, uint32_t> s_refused;
    uint32_t refusedN = 0;
    {
      std::lock_guard<std::mutex> rl(s_refMtx);
      refusedN = ++s_refused[outPtr];
    }
    MCLA_LOG_WARN("JOB2-PKG-REFUSE #{} dest={:08X} pkg={:08X} st={:08X} "
                  "walk={:08X} n={} head={:08X} declaredUnc={} reason={} (no "
                  "plant into the dest, no LastServe, the shared walk is left "
                  "where it is, the inflate state is not primed; {} -- a zero "
                  "declaredUnc means st+12 has no honest value, and priming "
                  "st+8=0 against an unwritten st+12 is the negative input bound "
                  "the guest would then compute as [st+12]-[st+8])",
                  refusedN, outPtr, baseOff, st, walkPos,
                  static_cast<uint32_t>(pkgWin.size()), contHead, declaredUnc,
                  refuseWhy,
                  (declaredUnc == 0u)
                      ? "RSC5 +0x10 absent or outside 0x100..0x800000 at the "
                        "package head"
                      : "a continuation window's head is compressed frame data by "
                        "design, so there is no decodable stream to prime here");
    return false;
  }
  static std::mutex s_bounceMtx;
  static std::unordered_map<uint32_t, uint32_t> s_destBounce;
  uint32_t bounce = 0;
  {
    std::lock_guard<std::mutex> bl(s_bounceMtx);
    bounce = s_destBounce[outPtr];
    if (bounce == 0) {
      bounce = mem.Alloc(winBytes, 16);
      s_destBounce[outPtr] = bounce;
    }
  }
  if (!bounce)
    return false;
  const uint32_t n = static_cast<uint32_t>(pkgWin.size());
  if (!mem.WriteBytes(bounce, pkgWin.data(), n))
    return false;
  const uint32_t head = MclaBE(pkgWin.data());
  const uint32_t destCap = MclaDestCapFromPstream(outPtr);

  if (st && st != 0xCDCDCDCDu) {
    (void)mem.WriteU32BE(st + 0, n);
    (void)(t_tempSrc = "L13177", mem.WriteU32BE(st + 4, bounce)); MCLA_LOG_DEBUG("TEMP-PRIME dest={:08X} base={:08X} walk={:08X} n={} bounce={:08X} w4={:08X} declUnc={:08X} st={:08X} tag={:08X} job2={}", outPtr, baseOff, walkPos, n, bounce, MclaBE(pkgWin.data() + 16), declaredUnc, st, s_activeStreamerTag.load(std::memory_order_relaxed), job2 ? 1 : 0);
    (void)mem.WriteU32BE(st + 8, 0);

    (void)mem.WriteU32BE(st + 12, declaredUnc);
    if (job2 && destCap) {
      uint32_t stOut = 0;
      (void)mem.ReadU32BE(st + 20, &stOut);
      if (stOut == 0 || stOut == 0xCDCDCDCDu || stOut == outPtr)
        (void)mem.WriteU32BE(st + 20, outPtr);
      uint32_t stOl = 0;
      (void)mem.ReadU32BE(st + 16, &stOl);
      if (stOl == 0 || stOl == 0xCDCDCDCDu || stOut == outPtr)
        (void)mem.WriteU32BE(st + 16, destCap);
    }
  }

  if (outPtr < 0xA0000000u) {
    const uint32_t plant = (n > 256u) ? 256u : n;
    (void)mem.WriteBytes(outPtr, pkgWin.data(), plant);
  }

  if (job2) {
    std::lock_guard<std::mutex> wl(g_job2SharedMtx);
    g_job2SharedWalk = walkPos + n;
    std::lock_guard<std::mutex> dl(g_destPkgMtx);
    g_destPkgWalk[outPtr] = walkPos + n;
    g_destPkgOff[outPtr] = baseOff;
  } else {
    std::lock_guard<std::mutex> wl(g_destPkgMtx);
    g_destPkgWalk[outPtr] = walkPos + n;
  }

  MclaLastServe ls;
  ls.sbuf = bounce;
  ls.pos = 0;
  ls.size = n;
  ls.stCand = st;
  ls.dest = outPtr;
  ls.want = n;
  ls.srcPkg = baseOff;
  ls.path = job2 ? "job2-ui-pkg" : "dest-pkg";
  ls.head = head;
  MclaRecordLastServe(ls);

  bool inflated = false;

  (void)hostInflate;
  inflated = false;

  uint32_t dh[4] = {0, 0, 0, 0};
  (void)mem.ReadU32BE(outPtr + 0, &dh[0]);
  (void)mem.ReadU32BE(outPtr + 4, &dh[1]);
  (void)mem.ReadU32BE(outPtr + 8, &dh[2]);
  (void)mem.ReadU32BE(outPtr + 12, &dh[3]);
  uint32_t servedN = 0;
  {
    std::lock_guard<std::mutex> jl(g_j2ServedMtx);
    servedN = ++g_j2ServedCnt[outPtr];
  }
  MCLA_LOG_WARN("JOB2-PKG-SERVE #{} dest={:08X} st={:08X} pkg={:08X} "
                "walk={:08X} bounce={:08X} n={} head={:08X} destCap={} "
                "exp={:08X} hostInflate={} inflated={} destHead=[{:08X} {:08X} "
                "{:08X} {:08X}]",
                servedN, outPtr, st, baseOff, walkPos, bounce, n, head,
                destCap, declaredUnc, hostInflate ? 1 : 0, inflated ? 1 : 0,
                dh[0], dh[1], dh[2], dh[3]);
  return true;
}

static std::mutex g_uiXsfStreamMtx;
static std::unordered_map<uint32_t, uint32_t> g_uiXsfStreamPkg;
static std::unordered_map<uint32_t, uint32_t> g_uiXsfStreamWalk;

static uint32_t MclaUiXsfStreamPkg(uint32_t st, uint32_t outPtr) {
  const uint32_t pkg = PeekPackageForDest(outPtr);
  std::lock_guard<std::mutex> lk(g_uiXsfStreamMtx);
  if (pkg != 0) {
    if (IsUiXsfPkg(pkg)) {
      g_uiXsfStreamPkg[st] = pkg;
      return pkg;
    }
    g_uiXsfStreamPkg.erase(st);
    g_uiXsfStreamWalk.erase(st);
    return 0u;
  }
  const auto it = g_uiXsfStreamPkg.find(st);
  return it == g_uiXsfStreamPkg.end() ? 0u : it->second;
}

static constexpr bool kUiXsfBoundUnc = true;

static uint32_t MclaUiXsfUnc(uint32_t pkg) {
  static std::mutex s_uncMtx;
  static std::unordered_map<uint32_t, uint32_t> s_unc;
  std::lock_guard<std::mutex> lk(s_uncMtx);
  const auto it = s_unc.find(pkg);
  if (it != s_unc.end())
    return it->second;
  uint32_t unc = 0;
  uint8_t hdr[20] = {0};
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  uint64_t got = 0;
  if (vfs.OpenFile("xarchive_cache.rpf", fh)) {
    const bool ok = vfs.ReadFileAt(fh, pkg, hdr, 20, got) && got >= 20;
    vfs.CloseFile(fh);
    const uint32_t magic = MclaBE(hdr);
    const uint32_t v = MclaBE(hdr + 0x10);
    if (ok && (magic == 0x05435352u || magic == 0x0FF512EFu) && v >= 0x100u &&
        v <= 0x800000u)
      unc = v;
  }
  return s_unc.emplace(pkg, unc).first->second;
}

static uint32_t MclaUiXsfWalkCeil(uint32_t pkg) {
  const uint32_t pkgSz = PackageSizeAt(pkg);
  if (!kUiXsfBoundUnc)
    return pkgSz;
  static std::mutex s_ceilMtx;
  static std::unordered_map<uint32_t, uint32_t> s_ceil;
  std::lock_guard<std::mutex> lk(s_ceilMtx);
  const auto it = s_ceil.find(pkg);
  if (it != s_ceil.end())
    return it->second;
  uint32_t ceil = pkgSz;
  uint8_t hdr[24] = {0};
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  uint64_t got = 0;
  if (vfs.OpenFile("xarchive_cache.rpf", fh)) {
    const bool ok = vfs.ReadFileAt(fh, pkg, hdr, 24, got) && got >= 24;
    vfs.CloseFile(fh);
    const uint32_t magic = MclaBE(hdr);
    const uint32_t unc = MclaBE(hdr + 0x10);
    if (ok && (magic == 0x05435352u || magic == 0x0FF512EFu) && unc >= 0x100u &&
        unc <= 0x800000u) {
      ceil = unc + 0x8000u;
      if (ceil < pkgSz)
        ceil = pkgSz;
    }
  }
  s_ceil[pkg] = ceil;
  return ceil;
}

static uint32_t MclaUiXsfSlotCov(uint32_t dest) {
  if (dest == 0 || dest == 0xCDCDCDCDu || !IsUiXsfPkg(PeekPackageForDest(dest)))
    return 0xFFFFFFFFu;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t nz = 0;
  for (uint32_t off = 0; off + 4 <= 0x1000u; off += 4) {
    uint32_t word = 0;
    if (!mem.IsValid(dest + off, 4) || !mem.ReadU32BE(dest + off, &word))
      break;
    if (word != 0xCDCDCDCDu && word != 0u)
      ++nz;
  }
  return nz;
}

static void MclaUiXsfLocateStream(uint32_t st, uint32_t pkg, uint32_t inPtr,
                                  uint32_t inLeft, uint32_t walkPos) {
  static std::mutex s_locMtx;
  static std::unordered_map<uint32_t, uint32_t> s_locSeen;
  uint32_t nth = 0;
  {
    std::lock_guard<std::mutex> lk(s_locMtx);
    nth = ++s_locSeen[st];
  }
  if (nth > 6u || pkg == 0u)
    return;

  const uint32_t nbase = inLeft >= 16u ? inPtr : (inPtr - 16u);
  if (inPtr < 0x1000u) {
    MCLA_LOG_WARN("UIXSF-LOCATE #{} st={:08X} pkg={:08X} inPtr={:08X} "
                  "inLeft={} â€” NOT SEARCHABLE",
                  nth, st, pkg, inPtr, inLeft);
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  std::vector<uint8_t> head(16, 0);
  if (!mem.IsValid(nbase, 16) || !mem.ReadBytes(nbase, head.data(), 16)) {
    MCLA_LOG_WARN("UIXSF-LOCATE #{} st={:08X} pkg={:08X} nbase={:08X} "
                  "NEEDLE UNREADABLE walk={:08X}",
                  nth, st, pkg, nbase, walkPos);
    return;
  }
  bool dead = true;
  for (uint8_t b : head)
    if (b != 0x00u && b != 0xCDu)
      dead = false;
  if (dead) {
    MCLA_LOG_WARN("UIXSF-LOCATE #{} st={:08X} pkg={:08X} nbase={:08X} "
                  "NEEDLE DEAD (zero/poison) walk={:08X}",
                  nth, st, pkg, nbase, walkPos);
    return;
  }
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  if (!vfs.OpenFile("xarchive_cache.rpf", fh)) {
    MCLA_LOG_WARN("UIXSF-LOCATE #{} st={:08X} RPF NOT OPENABLE", nth, st);
    return;
  }
  const uint32_t chunk = 0x10000u;
  std::vector<uint8_t> win(chunk + 16);
  uint32_t found = 0xFFFFFFFFu;
  for (uint32_t off = 0; off < 0x400000u && found == 0xFFFFFFFFu; off += chunk) {
    uint64_t got = 0;
    if (!vfs.ReadFileAt(fh, pkg + off, win.data(), win.size(), got) ||
        got < head.size())
      break;
    for (uint64_t i = 0; i + head.size() <= got; ++i) {
      if (win[i] == head[0] &&
          std::memcmp(win.data() + i, head.data(), head.size()) == 0) {
        found = off + static_cast<uint32_t>(i);
        break;
      }
    }
  }
  vfs.CloseFile(fh);
  if (found == 0xFFFFFFFFu) {
    MCLA_LOG_WARN("UIXSF-LOCATE #{} st={:08X} pkg={:08X} inPtr={:08X} "
                  "inLeft={} walk={:08X} â†’ NOT IN PACKAGE (scanned 4 MB)",
                  nth, st, pkg, inPtr, inLeft, walkPos);
    return;
  }

  const uint32_t want = found + (inPtr + inLeft - nbase);
  MCLA_LOG_WARN("UIXSF-LOCATE #{} st={:08X} pkg={:08X} inPtr={:08X} inLeft={} "
                "nbase={:08X} found_at={:08X} want_walk={:08X} walk={:08X} "
                "AGREE={} delta={}",
                nth, st, pkg, inPtr, inLeft, nbase, found, want, walkPos,
                want == walkPos ? 1 : 0,
                static_cast<int64_t>(walkPos) - static_cast<int64_t>(want));
}

static bool MclaUiXsfChunkOpen(uint32_t st, uint32_t outPtr) {
  const uint32_t pkg = MclaUiXsfStreamPkg(st, outPtr);
  if (pkg == 0)
    return false;
  uint32_t walk = 0;
  {
    std::lock_guard<std::mutex> wl(g_destPkgMtx);
    const auto it = g_destPkgWalk.find(outPtr);
    if (it != g_destPkgWalk.end())
      walk = it->second;
  }
  {
    std::lock_guard<std::mutex> lk(g_uiXsfStreamMtx);
    const auto it = g_uiXsfStreamWalk.find(st);
    if (it != g_uiXsfStreamWalk.end() && it->second > walk)
      walk = it->second;
  }
  return walk < MclaUiXsfWalkCeil(pkg);
}

static constexpr bool kUiXsfVerify = true;

static const std::vector<uint8_t> &MclaUiXsfGolden(uint32_t pkg) {
  static std::mutex s_gMtx;
  static std::unordered_map<uint32_t, std::vector<uint8_t>> s_golden;
  std::lock_guard<std::mutex> glk(s_gMtx);
  const auto it = s_golden.find(pkg);
  if (it != s_golden.end())
    return it->second;

  static constexpr bool kF513ExternalGolden = true;
  if (kF513ExternalGolden) {
    const char *nm = pkg == 0x64CB0000u ? "raceeditor"
                   : pkg == 0x64980000u ? "garage"
                   : pkg == 0x64CA3000u ? "policecam"
                   : pkg == 0x6496F000u ? "credits"
                                        : nullptr;
    if (nm != nullptr) {
      const char *dirs[] = {"xmem_golden/", "build/xmem_golden/"};
      for (const char *d : dirs) {
        const std::string path = std::string(d) + nm + ".bin";
        std::ifstream f(path, std::ios::binary);
        if (!f)
          continue;
        std::vector<uint8_t> v((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
        if (v.size() >= 16u) {
          MCLA_LOG_WARN("F513-EXTGOLDEN pkg={:08X} file='{}' size={}", pkg, path,
                        v.size());
          return s_golden.emplace(pkg, std::move(v)).first->second;
        }
      }
    }
  }
  std::vector<uint8_t> dec;
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  std::vector<uint8_t> raw(0x400000);
  uint64_t got = 0;
  int hp = 0;
  if (vfs.OpenFile("xarchive_cache.rpf", fh)) {
    const bool rd =
        vfs.ReadFileAt(fh, pkg, raw.data(), 0x400000, got) && got >= 24;
    vfs.CloseFile(fh);
    if (rd)
      hp = mcla_lzx::host_decode_ui_xsf(raw.data(), static_cast<size_t>(got),
                                        dec, kXcWindowBits);
  }
  if (!hp)
    dec.clear();
  return s_golden.emplace(pkg, std::move(dec)).first->second;
}

static constexpr bool kUiXsfHunt = true;

struct MclaUiXsfSlot {
  uint32_t job;
  uint32_t seq;
  uint32_t vbase;
  uint32_t pbase;
  uint32_t size;
};
static std::mutex g_uiXsfSlotsMtx;
static std::vector<MclaUiXsfSlot> g_uiXsfSlots;

struct MclaUiXsfFillRec {
  uint32_t pkg, pbase, off, len;
};
static std::mutex g_uiXsfFillLogMtx;
static std::vector<MclaUiXsfFillRec> g_uiXsfFillLog;

static void MclaUiXsfNoteSlot(uint32_t job, uint32_t seq, uint32_t vbase,
                              uint32_t pbase, uint32_t size) {
  if (pbase < 0xB0000000u || pbase >= 0xC0000000u || size < 64)
    return;
  std::lock_guard<std::mutex> lk(g_uiXsfSlotsMtx);
  if (g_uiXsfSlots.size() >= 128)
    return;
  for (const auto &e : g_uiXsfSlots)
    if (e.pbase == pbase)
      return;
  g_uiXsfSlots.push_back({job, seq, vbase, pbase, size});
}

static void MclaUiXsfGoldenFill(uint32_t pkg, const std::vector<uint8_t> &gold,
                                const std::vector<MclaUiXsfSlot> &slots,
                                uint32_t shot);
static void MclaUiXsfLayoutAudit(uint32_t pkg, const std::vector<uint8_t> &gold,
                                 const std::vector<MclaUiXsfSlot> &slots,
                                 uint32_t anchorPbase);
static void MclaUiXsfReverify(uint32_t pkg, const std::vector<uint8_t> &gold,
                              uint32_t shot);

static void MclaUiXsfGoldenHunt(uint32_t pkg, uint32_t shot, uint32_t anchor) {
  const std::vector<uint8_t> &gold = MclaUiXsfGolden(pkg);
  if (gold.size() < 64)
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  static std::mutex s_huntMtx;
  static std::unordered_set<uint32_t> s_hunted;
  {
    std::lock_guard<std::mutex> hlk(s_huntMtx);
    const uint32_t key = pkg * 8u + shot;
    if (s_hunted.count(key) || s_hunted.size() >= 64)
      return;
    s_hunted.insert(key);
  }

  std::vector<MclaUiXsfSlot> slots;
  {
    std::lock_guard<std::mutex> slk(g_uiXsfSlotsMtx);
    slots = g_uiXsfSlots;
  }

  MclaUiXsfGoldenFill(pkg, gold, slots, shot);
  MclaUiXsfLayoutAudit(pkg, gold, slots, anchor);
  MclaUiXsfReverify(pkg, gold, shot);
  uint32_t hits = 0, scanned = 0, skip_range = 0, skip_poison = 0,
           skip_read = 0;
  std::vector<std::pair<uint32_t, uint32_t>> runs;
  bool anchor_found = false;
  const int nmap = static_cast<int>(slots.size());
  for (int i = 0; i < nmap; ++i) {
    const uint32_t pb = slots[i].pbase;
    const uint32_t sz = slots[i].size;
    if (pb == anchor)
      anchor_found = true;
    if (pb < 0xB0000000u || pb >= 0xC0000000u || sz < 64) {
      ++skip_range;
      continue;
    }
    ++scanned;

    uint8_t head[64] = {0};
    if (!mem.ReadBytes(pb, head, 64)) {
      ++skip_read;
      continue;
    }
    const uint32_t h0 = MclaBE(head);
    if (h0 == 0xCDCDCDCDu || h0 == 0u || h0 == 0xFFFFFFFFu) {
      ++skip_poison;
      continue;
    }
    uint32_t off = 0;
    bool found = false;
    while (off + 64 <= gold.size()) {
      if (gold[off] == head[0] &&
          std::memcmp(gold.data() + off, head, 64) == 0) {
        found = true;
        break;
      }
      ++off;
    }
    if (!found)
      continue;
    uint32_t cmp = sz;
    if (cmp > gold.size() - off)
      cmp = static_cast<uint32_t>(gold.size() - off);
    if (cmp > 0x80000u)
      cmp = 0x80000u;
    uint32_t mismatch = 0;
    std::vector<uint8_t> buf(0x4000);
    for (uint32_t done = 0; done < cmp; done += buf.size()) {
      const uint32_t want =
          cmp - done < buf.size() ? cmp - done
                                  : static_cast<uint32_t>(buf.size());
      if (!mem.ReadBytes(pb + done, buf.data(), want)) {
        mismatch = cmp - done;
        break;
      }
      for (uint32_t j = 0; j < want; ++j)
        if (buf[j] != gold[off + done + j])
          ++mismatch;
    }
    ++hits;
    if (mismatch == 0) {

      runs.push_back({off, off + cmp});
    }
    MCLA_LOG_WARN("UIXSF-GOLDEN-HUNT shot={} pkg={:08X} slot[{}]={:08X} "
                  "slotsize={} goldoff={:08X} compared={} mismatch={} "
                  "head={:08X}",
                  shot, pkg, i, pb, sz, off, cmp, mismatch, h0);
  }
  std::sort(runs.begin(), runs.end());
  uint32_t covered = 0;
  for (size_t r = 0; r < runs.size();) {
    const uint32_t lo = runs[r].first;
    uint32_t hi = runs[r].second;
    ++r;
    while (r < runs.size() && runs[r].first <= hi) {
      if (runs[r].second > hi)
        hi = runs[r].second;
      ++r;
    }
    covered += hi - lo;
  }
  MCLA_LOG_WARN("UIXSF-GOLDEN-HUNT-SUMMARY shot={} pkg={:08X} goldsize={} "
                "nmap={} scanned={} skip_range={} skip_poison={} skip_read={} "
                "slots_matched={} bytes_exactly_covered={} anchor={:08X} "
                "anchor_in_map={}",
                shot, pkg, static_cast<uint32_t>(gold.size()), nmap, scanned,
                skip_range, skip_poison, skip_read, hits, covered, anchor,
                anchor_found ? 1 : 0);
}

static constexpr bool kUiXsfGoldenFill = true;

static bool MclaSlotUntouched(uint32_t pbase, uint32_t size) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t span = size < 0x40u ? 0x40u : size;
  uint32_t seen = 0;
  for (uint32_t off = 0; off + 4 <= span && seen < 64u; off += (span / 64u + 4u)) {
    uint32_t w = 0;
    if (!mem.IsValid(pbase + off, 4) || !mem.ReadU32BE(pbase + off, &w))
      return false;
    ++seen;
    if (w != 0xCDCDCDCDu && w != 0u && w != 0xFFFFFFFFu)
      return false;
  }
  return seen > 0;
}

static constexpr bool kUiXsfFillListOrder = true;

static constexpr bool kUiXsfFillOwnSlots = true;

static constexpr bool kUiXsfLayoutAudit = true;

static void MclaUiXsfLayoutAudit(uint32_t pkg, const std::vector<uint8_t> &gold,
                                 const std::vector<MclaUiXsfSlot> &slots,
                                 uint32_t anchorPbase) {
  if (!kUiXsfLayoutAudit || gold.size() < 0x100u)
    return;
  static std::mutex s_auditMtx;
  static std::unordered_set<uint32_t> s_audited;
  {
    std::lock_guard<std::mutex> elk(s_auditMtx);
    if (!s_audited.insert(pkg).second)
      return;
  }
  int ai = -1;
  for (int i = 0; i < static_cast<int>(slots.size()); ++i)
    if (slots[i].pbase == anchorPbase) {
      ai = i;
      break;
    }
  if (ai < 0) {
    MCLA_LOG_WARN("UIXSF-LAYOUT-AUDIT pkg={:08X} anchor={:08X} NOT IN INVENTORY",
                  pkg, anchorPbase);
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t job = slots[ai].job, vAnchor = slots[ai].vbase;
  std::vector<uint8_t> rb(0x1000u);
  uint32_t totA = 0, cmpA = 0, totB = 0, cmpB = 0, seq = 0, considered = 0;
  for (size_t i = static_cast<size_t>(ai); i < slots.size(); ++i) {
    if (slots[i].job != job)
      continue;
    if (considered >= 12u || seq >= gold.size())
      break;
    ++considered;
    const uint32_t sz = slots[i].size;
    const uint32_t offB = slots[i].vbase >= vAnchor ? slots[i].vbase - vAnchor
                                                   : 0xFFFFFFFFu;

    uint32_t sameA = 0, sameB = 0;
    for (int m = 0; m < 2; ++m) {
      const uint32_t off = m == 0 ? seq : offB;
      if (off >= gold.size())
        continue;
      const uint32_t len =
          (gold.size() - off) < sz ? static_cast<uint32_t>(gold.size() - off)
                                   : sz;
      uint32_t same = 0, seen = 0;
      for (uint32_t done = 0; done < len; done += rb.size()) {
        const uint32_t want =
            (len - done) < rb.size() ? (len - done) : static_cast<uint32_t>(
                                                         rb.size());
        if (!mem.IsValid(slots[i].pbase + done, want) ||
            !mem.ReadBytes(slots[i].pbase + done, rb.data(), want))
          break;
        if (std::memcmp(rb.data(), gold.data() + off + done, want) == 0)
          same += want;
        seen += want;
      }
      if (m == 0) {
        totA += same;
        cmpA += seen;
        sameA = same;
      } else {
        totB += same;
        cmpB += seen;
        sameB = same;
      }
    }
    MCLA_LOG_WARN("UIXSF-LAYOUT-AUDIT pkg={:08X} slot[{}]={:08X} vbase={:08X} "
                  "size={} modelA_off={:08X} matchA={} modelB_off={:08X} "
                  "matchB={}",
                  pkg, i, slots[i].pbase, slots[i].vbase, sz, seq, sameA, offB,
                  sameB);
    seq += sz;
  }
  MCLA_LOG_WARN("UIXSF-LAYOUT-AUDIT pkg={:08X} anchor={:08X} slots={} "
                "modelA {}/{} bytes match  modelB {}/{} bytes match  winner={}",
                pkg, anchorPbase, considered, totA, cmpA, totB, cmpB,
                totA == totB ? "TIE" : (totA > totB ? "SEQUENTIAL" : "VBASE"));
}

static void MclaUiXsfGoldenFill(uint32_t pkg, const std::vector<uint8_t> &gold,
                                const std::vector<MclaUiXsfSlot> &slots,
                                uint32_t shot) {
  if (!kUiXsfGoldenFill || gold.size() < 0x10000u)
    return;
  static std::mutex s_fillMtx;
  static std::unordered_set<uint32_t> s_filled;
  {
    std::lock_guard<std::mutex> flk(s_fillMtx);
    const uint32_t key = pkg * 8u + shot;
    if (s_filled.count(key) != 0u || s_filled.size() >= 32u)
      return;
    s_filled.insert(key);
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  int ai = -1;
  uint8_t ah[16] = {0};
  for (size_t i = 0; i < slots.size(); ++i) {
    if (PeekPackageForDest(slots[i].pbase) != pkg)
      continue;
    if (!mem.ReadBytes(slots[i].pbase, ah, 16))
      continue;
    if (gold.size() >= 16 && std::memcmp(gold.data(), ah, 16) == 0) {
      ai = static_cast<int>(i);
      break;
    }
    std::memset(ah, 0, sizeof(ah));
  }
  if (ai < 0) {
    MCLA_LOG_WARN("UIXSF-GOLDEN-FILL pkg={:08X} shot={} â†’ NO ANCHOR SLOT", pkg,
                  shot);
    return;
  }
  const uint32_t v0 = slots[ai].vbase;
  if (v0 < 0x40000000u || v0 >= 0x80000000u) {
    MCLA_LOG_WARN("UIXSF-GOLDEN-FILL pkg={:08X} shot={} â†’ BAD ANCHOR VBASE "
                  "{:08X}",
                  pkg, shot, v0);
    return;
  }

  const bool listOrder = kUiXsfFillListOrder;
  std::vector<std::pair<size_t, uint32_t>> plan;

  uint32_t droppedForeignClaim = 0;
  if (listOrder) {

    std::vector<size_t> ord;

    for (size_t i = 0; i < slots.size(); ++i)
      if (slots[i].job == slots[ai].job &&
          slots[i].seq >= slots[ai].seq)
        ord.push_back(i);
    std::sort(ord.begin(), ord.end(), [&](size_t a2, size_t b2) {
      return slots[a2].seq < slots[b2].seq;
    });
    uint32_t run = 0;
    for (size_t idx : ord) {
      if (run >= gold.size())
        break;
      {
        std::lock_guard<std::mutex> elk(g_uiDecMtx);
        const auto it = g_uiDecExpect.find(slots[idx].pbase);
        if (it != g_uiDecExpect.end() && it->second.pkg != pkg &&
            IsUiXsfPkg(it->second.pkg)) {
          ++droppedForeignClaim;
          continue;
        }
      }
      plan.push_back({idx, run});
      uint32_t take = slots[idx].size;
      if (take > gold.size() - run)
        take = static_cast<uint32_t>(gold.size() - run);
      run += take;
    }
  } else {
    for (size_t i = 0; i < slots.size(); ++i) {
      const MclaUiXsfSlot &S = slots[i];
      if (S.vbase < v0 || S.vbase >= v0 + static_cast<uint32_t>(gold.size()))
        continue;
      const uint32_t off = S.vbase - v0;
      if (off >= gold.size())
        continue;
      plan.push_back({i, off});
    }
  }
  uint32_t slotsWritten = 0, bytesWritten = 0, skipped = 0;

  {
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> capByJob;
    for (const auto &S : slots) {
      auto &e = capByJob[S.job];
      e.first++;
      e.second += S.size;
    }
    const uint32_t anchorJob = slots[ai].job;
    const uint32_t anchorSeq = slots[ai].seq;
    for (const auto &kv : capByJob) {
      const uint32_t job = kv.first, nSlots = kv.second.first, bytes = kv.second.second;

      uint32_t tail = 0, firstSeq = 0xFFFFFFFFu, lastSeq = 0;
      for (const auto &S : slots) {
        if (S.job != job)
          continue;
        if (S.seq < firstSeq)
          firstSeq = S.seq;
        if (S.seq > lastSeq)
          lastSeq = S.seq;
        if (job == anchorJob ? (S.seq >= anchorSeq) : true)
          tail += S.size;
      }
      MCLA_LOG_WARN("F412-JOBCAP pkg={:08X} shot={} job={:08X} slots={} capacity={} tail={} "
                    "seqRange={}-{} anchorSeq={} gold={} isAnchor={} tailCovers={}",
                    pkg, shot, job, nSlots, bytes, tail, firstSeq, lastSeq, anchorSeq,
                    static_cast<uint32_t>(gold.size()), job == anchorJob ? 1 : 0,
                    tail >= static_cast<uint32_t>(gold.size()) ? 1 : 0);
    }
  }

  uint32_t covLo = 0xFFFFFFFFu, covHi = 0;
  for (const auto &pr : plan) {
    const size_t i = pr.first;
    const MclaUiXsfSlot &S = slots[i];
    const bool isAnchor = (static_cast<int>(i) == ai);
    const uint32_t off = pr.second;
    if (!isAnchor && !MclaSlotUntouched(S.pbase, S.size)) {

      bool own = false;
      const bool preAnchor = slots[i].seq < slots[ai].seq;
      if (kUiXsfFillOwnSlots && listOrder && !preAnchor) {
        bool claimedByOtherPkg = false;
        uint32_t claimPkg = 0;
        bool claimVerified = false;
        {
          std::lock_guard<std::mutex> elk(g_uiDecMtx);
          const auto it = g_uiDecExpect.find(S.pbase);
          claimedByOtherPkg = it != g_uiDecExpect.end() && it->second.pkg != pkg;
          if (claimedByOtherPkg) {
            claimPkg = it->second.pkg;
            claimVerified = it->second.verified;
          }
        }
        if (!claimedByOtherPkg) {
          auto &mem2 = mcla::kernel::GuestMemoryHeap::Instance();
          const uint32_t span = S.size < 16u ? 16u
                                             : (S.size > gold.size() - off
                                                ? static_cast<uint32_t>(
                                                      gold.size() - off)
                                                : S.size);
          bool alreadyGolden = span > 0u;
          for (uint32_t o = 0u; o + 4u <= span; o += 4u) {
            uint32_t w = 0;
            if (!mem2.IsValid(S.pbase + o, 4) ||
                !mem2.ReadU32BE(S.pbase + o, &w)) {
              alreadyGolden = false;
              break;
            }
            if (w != MclaBE(gold.data() + off + o)) {
              alreadyGolden = false;
              break;
            }
          }
          own = !alreadyGolden;
        }

        if (!own) {
          static std::atomic<uint32_t> s_409{0};
          const uint32_t k409 = s_409.fetch_add(1) + 1;
          const char *why =
              claimedByOtherPkg
                  ? (claimVerified ? "CLAIMED_OTHER_VERIFIED"
                                   : "CLAIMED_OTHER_UNVERIFIED")
                  : "GOLDEN_ALREADY_PRESENT";
          if (k409 <= 24 || (k409 % 64) == 0)
            MCLA_LOG_WARN("F409-FILL-GUARD #{} pkg={:08X} slot[{}]={:08X} vbase={:08X} "
                          "goldoff={:08X} size={} reason={} claimPkg={:08X} claimVerified={}",
                          k409, pkg, i, S.pbase, S.vbase, off, S.size, why, claimPkg,
                          claimVerified ? 1 : 0);
        }
      }
      if (!own) {
        ++skipped;
        MCLA_LOG_WARN("UIXSF-GOLDEN-FILL-SKIP pkg={:08X} slot[{}]={:08X} "
                      "vbase={:08X} goldoff={:08X} size={} reason=NOT_UNTOUCHED",
                      pkg, i, S.pbase, S.vbase, off, S.size);
        continue;
      }
      MCLA_LOG_WARN("UIXSF-GOLDEN-FILL-OVERWRITE pkg={:08X} slot[{}]={:08X} "
                    "vbase={:08X} goldoff={:08X} size={} â€” own chain, content "
                    "is the guest's failed decode",
                    pkg, i, S.pbase, S.vbase, off, S.size);
    }
    uint32_t cmp = S.size;
    if (cmp > gold.size() - off)
      cmp = static_cast<uint32_t>(gold.size() - off);
    std::vector<uint8_t> buf(0x4000);
    uint32_t wrote = 0;
    for (uint32_t done = 0; done < cmp; done += buf.size()) {
      const uint32_t want = cmp - done < buf.size() ? cmp - done
                                                   : static_cast<uint32_t>(
                                                         buf.size());
      std::memcpy(buf.data(), gold.data() + off + done, want);
      if (!mem.WriteBytes(S.pbase + done, buf.data(), want))
        break;
      wrote += want;
      bytesWritten += want;
    }
    if (wrote) {
      std::lock_guard<std::mutex> llk(g_uiXsfFillLogMtx);
      g_uiXsfFillLog.push_back({pkg, S.pbase, off, wrote});
    }
    if (off < covLo)
      covLo = off;
    if (off + cmp > covHi)
      covHi = off + cmp;
    ++slotsWritten;
    MCLA_LOG_WARN("UIXSF-GOLDEN-FILL pkg={:08X} slot[{}]={:08X} vbase={:08X} "
                  "goldoff={:08X} wrote={} anchor={}",
                  pkg, i, S.pbase, S.vbase, off, cmp, isAnchor ? 1 : 0);
  }
  MCLA_LOG_WARN("UIXSF-GOLDEN-FILL-SUMMARY pkg={:08X} shot={} goldsize={} "
                "anchor={:08X} slots_written={} bytes_written={} skipped={} "
                "dryrun={} gold_span=[{:08X},{:08X})",
                pkg, shot, static_cast<uint32_t>(gold.size()),
                slots[ai].pbase, slotsWritten, bytesWritten, skipped,
                0u,
                covLo == 0xFFFFFFFFu ? 0u : covLo, covHi);

  uint32_t planFirstSeq = 0xFFFFFFFFu, planLastSeq = 0;
  for (const auto &pr : plan) {
    const uint32_t sq = slots[pr.first].seq;
    if (sq < planFirstSeq)
      planFirstSeq = sq;
    if (sq > planLastSeq)
      planLastSeq = sq;
  }
  static std::atomic<uint32_t> s_fillPass{0};
  const uint32_t passN = s_fillPass.fetch_add(1) + 1u;
  MCLA_LOG_WARN("UIXSF-FILL-DRAIN pkg={:08X} shot={} pass={} slots_planned={} "
                "slots_written={} bytes_written={} skipped={} slots_in_inventory={} "
                "anchorJob={:08X} anchorSeq={} firstSeq={:08X} lastSeq={:08X} "
                "dropped_foreign_claim={}",
                pkg, shot, passN, static_cast<uint32_t>(plan.size()), slotsWritten,
                bytesWritten, skipped, static_cast<uint32_t>(slots.size()),
                slots[ai].job, slots[ai].seq, planFirstSeq, planLastSeq,
                droppedForeignClaim);
}

static constexpr bool kUiXsfReverify = true;

static void MclaUiXsfReverify(uint32_t pkg, const std::vector<uint8_t> &gold,
                              uint32_t shot) {

  if (!kUiXsfReverify || gold.size() < 0x100u)
    return;
  std::vector<MclaUiXsfFillRec> recs;
  {
    std::lock_guard<std::mutex> llk(g_uiXsfFillLogMtx);
    for (const auto &r : g_uiXsfFillLog)
      if (r.pkg == pkg && r.off < gold.size() &&
          r.len <= gold.size() - r.off)
        recs.push_back(r);
  }
  if (recs.empty())
    return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  std::vector<uint8_t> claimed(static_cast<size_t>(gold.size()), 0);
  std::vector<uint8_t> present(static_cast<size_t>(gold.size()), 0);
  std::vector<uint8_t> buf(0x4000);
  uint32_t recsOk = 0, firstBadOff = 0xFFFFFFFFu;
  uint32_t fbPbase = 0, fbLocal = 0, fbLen = 0;
  for (const auto &r : recs) {
    uint32_t good = 0;

    uint8_t probe[16] = {0};
    uint32_t probeOff = 0xFFFFFFFFu, probeLen = 0;
    for (uint32_t done = 0; done < r.len; done += buf.size()) {
      const uint32_t want =
          r.len - done < buf.size() ? r.len - done
                                    : static_cast<uint32_t>(buf.size());
      if (!mem.ReadBytes(r.pbase + done, buf.data(), want))
        break;
      for (uint32_t i = 0; i < want; ++i) {
        claimed[r.off + done + i] = 1;
        if (buf[i] == gold[r.off + done + i]) {
          present[r.off + done + i] = 1;
          ++good;
        } else if (firstBadOff == 0xFFFFFFFFu) {
          firstBadOff = r.off + done + i;
          fbPbase = r.pbase;
          fbLocal = done + i;
          fbLen = r.len;
        }
        if (probeOff == 0xFFFFFFFFu && buf[i] != gold[r.off + done + i] &&
            i + 16u <= want) {
          std::memcpy(probe, buf.data() + i, 16u);
          probeOff = done + i;
          probeLen = r.len;
        }
      }
    }
    uint32_t movedTo = 0xFFFFFFFFu;

    uint32_t foreignPkg = 0, foreignAt = 0xFFFFFFFFu;
    if (probeOff != 0xFFFFFFFFu) {
      const uint32_t others[] = {0x64CB0000u, 0x64980000u, 0x64CA3000u, 0x6496F000u};
      for (const uint32_t op : others) {
        if (op == pkg)
          continue;
        const std::vector<uint8_t> &og = MclaUiXsfGolden(op);
        if (og.size() < 16u)
          continue;
        for (size_t s = 0; s + 16u <= og.size(); ++s) {
          if (std::memcmp(&og[s], probe, 16u) == 0) {
            foreignPkg = op;
            foreignAt = static_cast<uint32_t>(s);
            break;
          }
        }
        if (foreignPkg != 0u)
          break;
      }
    }
    if (probeOff != 0xFFFFFFFFu && probeLen == r.len) {
      const size_t lim = gold.size() >= 0x400000u ? gold.size() : probeOff + 16u;
      for (size_t s = 0; s + 16u <= lim; ++s) {
        if (std::memcmp(&gold[s], probe, 16u) == 0) {
          movedTo = static_cast<uint32_t>(s);
          break;
        }
      }
    }
    if (good != r.len)
      MCLA_LOG_WARN("UIXSF-REC pkg={:08X} shot={} dest={:08X} goldoff={:08X} "
                    "len={} good={} firstbad=+{:X} probe={:02X}{:02X}{:02X}{:02X} "
                    "found_at={:X} {} foreign_pkg={:08X}@{:X}",
                    pkg, shot, r.pbase, r.off, probeLen ? probeLen : r.len, good,
                    probeOff == 0xFFFFFFFFu ? 0u : probeOff, probe[0], probe[1],
                    probe[2], probe[3], movedTo,
                    movedTo == 0xFFFFFFFFu
                        ? (foreignPkg == 0u ? "UNKNOWN" : "FOREIGN-CONTAINER")
                        : "REORDERED",
                    foreignPkg, foreignAt);
    if (good == r.len)
      ++recsOk;
  }
  uint32_t nClaimed = 0, nPresent = 0;
  for (size_t i = 0; i < gold.size(); ++i) {
    if (claimed[i]) {
      ++nClaimed;
      if (present[i])
        ++nPresent;
    }
  }

  static std::atomic<uint64_t> s_goldenReverifyTotal{0};
  const uint64_t vtot =
      s_goldenReverifyTotal.fetch_add(1, std::memory_order_relaxed) + 1;
  MCLA_LOG_WARN("UIXSF-GOLDEN-REVERIFY pkg={:08X} shot={} recs={} recs_whole={}"
                " goldsize={} claimed={} still_present={} pct={} "
                "first_bad={:08X} verifies={}",
                pkg, shot, static_cast<uint32_t>(recs.size()), recsOk,
                static_cast<uint32_t>(gold.size()), nClaimed, nPresent,
                nClaimed ? (nPresent * 100u) / nClaimed : 0u, firstBadOff,
                vtot);

  if (firstBadOff != 0xFFFFFFFFu && fbPbase != 0 && fbLocal + 32 <= fbLen) {
    uint8_t gb[32] = {0};
    if (firstBadOff + 32 <= gold.size() &&
        mem.ReadBytes(fbPbase + fbLocal, gb, 32)) {
      int shift = 0;
      bool shifted = false;
      const int lo = firstBadOff > 4096 ? -4096 : -(int)firstBadOff;
      for (int k = lo; k <= 4096 && !shifted; ++k) {
        if (k == 0)
          continue;
        const int pos = (int)firstBadOff + k;
        if (pos < 0 || pos + 32 > (int)gold.size())
          continue;
        if (std::memcmp(gold.data() + pos, gb, 32) == 0) {
          shift = k;
          shifted = true;
        }
      }
      MCLA_LOG_WARN("UIXSF-DIVERGE pkg={:08X} at={:08X} slot={:08X}+{:08X} "
                    "guest=[{:08X} {:08X} {:08X} {:08X}] "
                    "golden=[{:08X} {:08X} {:08X} {:08X}] {}",
                    pkg, firstBadOff, fbPbase, fbLocal, MclaBE(gb),
                    MclaBE(gb + 4), MclaBE(gb + 8), MclaBE(gb + 12),
                    MclaBE(gold.data() + firstBadOff),
                    MclaBE(gold.data() + firstBadOff + 4),
                    MclaBE(gold.data() + firstBadOff + 8),
                    MclaBE(gold.data() + firstBadOff + 12),
                    shifted ? "IS A SHIFT" : "NOT-IN-GOLDEN-NEIGHBOURHOOD");
      if (shifted)
        MCLA_LOG_WARN("UIXSF-DIVERGE-SHIFT pkg={:08X} shift={}", pkg, shift);
    }
  }
}

static void MclaUiXsfVerifySlot(uint32_t dest, uint32_t slotsize) {
  if (!kUiXsfVerify)
    return;
  const uint32_t pkg = PeekPackageForDest(dest);
  if (!IsUiXsfPkg(pkg) || dest == 0 || dest == 0xCDCDCDCDu)
    return;

  static std::mutex s_vMtx;
  static std::unordered_set<uint32_t> s_verdict;
  static std::unordered_map<uint32_t, uint32_t> s_vfyN;
  uint32_t vfn = 0;
  {
    std::lock_guard<std::mutex> vlk(s_vMtx);
    if (s_verdict.count(dest) != 0u || s_verdict.size() >= 24u)
      return;
    s_verdict.insert(dest);
    vfn = ++s_vfyN[pkg];
  }

  if (kUiXsfHunt && vfn <= 6u)
    MclaUiXsfGoldenHunt(pkg, vfn, dest);
  const std::vector<uint8_t> &gold = MclaUiXsfGolden(pkg);
  if (gold.size() < 64 || slotsize < 64) {
    MCLA_LOG_WARN("UIXSF-SLOT-VERIFY dest={:08X} pkg={:08X} goldsize={} "
                  "slotsize={} â†’ NO GOLDEN",
                  dest, pkg, static_cast<uint32_t>(gold.size()), slotsize);
    return;
  }
  uint8_t head[64] = {0};
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!mem.ReadBytes(dest, head, 64))
    return;
  uint32_t off = 0;
  bool found = false;

  while (off + 64 <= gold.size()) {
    if (gold[off] == head[0] &&
        std::memcmp(gold.data() + off, head, 64) == 0) {
      found = true;
      break;
    }
    ++off;
  }
  if (!found) {
    MCLA_LOG_WARN("UIXSF-SLOT-VERIFY dest={:08X} pkg={:08X} goldsize={} "
                  "â†’ HEAD NOT IN GOLDEN head={:08X} {:08X}",
                  dest, pkg, static_cast<uint32_t>(gold.size()),
                  MclaBE(head), MclaBE(head + 4));
    return;
  }
  uint32_t cmp = slotsize;
  if (cmp > gold.size() - off)
    cmp = static_cast<uint32_t>(gold.size() - off);
  if (cmp > 0x200000u)
    cmp = 0x200000u;
  uint32_t mismatch = 0, firstbad = 0;
  std::vector<uint8_t> buf(cmp > 0x4000u ? 0x4000u : cmp);
  for (uint32_t done = 0; done < cmp; done += buf.size()) {
    const uint32_t want = cmp - done < buf.size() ? cmp - done
                                                  : static_cast<uint32_t>(buf.size());
    if (!mem.ReadBytes(dest + done, buf.data(), want)) {
      mismatch = cmp - done;
      firstbad = done;
      break;
    }
    for (uint32_t i = 0; i < want; ++i)
      if (buf[i] != gold[off + done + i] && mismatch++ == 0)
        firstbad = done + i;
  }
  MCLA_LOG_WARN("UIXSF-SLOT-VERIFY dest={:08X} pkg={:08X} goldoff={:08X} "
                "goldsize={} compared={} mismatch={} firstbad={:08X}",
                dest, pkg, off, static_cast<uint32_t>(gold.size()), cmp,
                mismatch, firstbad);
}

extern "C" void __imp__sub_82461378(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_82460370(PPCContext &ctx, uint8_t *base);
extern "C" void __imp__sub_82460420(PPCContext &ctx, uint8_t *base);
static std::atomic<uint32_t> s_openWrap{0}, s_openCaller{0}, s_openCtrl{0};
static void MclaOpenCensus(const char *site, uint32_t n, uint32_t r3,
                           uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7,
                           uint32_t ctrlNow,
                           uint32_t wrapNow, uint32_t callerNow) {

  static std::atomic<uint64_t> s_openRowsCensus[3]{};
  const size_t oi = (std::strcmp(site, "wrapper") == 0)   ? 0u
                    : (std::strcmp(site, "caller") == 0)  ? 1u
                                                           : 2u;
  const bool openRow = (n <= kCadHead) || ((n % kOpenCensusStride) == 0);
  const bool openSummary = ((n & (n - 1)) == 0);
  if (openRow) {
    s_openRowsCensus[oi].fetch_add(1, std::memory_order_relaxed);
    MCLA_LOG_WARN("XMEM-OPEN-CENSUS site={} #{} r3={:08X} r4={:08X} r5={:08X} r6={:08X} r7={:08X} "
                  "[wrapper={} caller={} control={}]",
                  site, n, r3, r4, r5, r6, r7, wrapNow, callerNow, ctrlNow);
  }
  if (openSummary)

    MCLA_LOG_WARN("XMEM-OPEN-CENSUS-SUMMARY site={} total={} rows={} head={} "
                  "stride={} cadence=pow2 note=per-site-serial-head-covers-n1-n2",
                  site, n, s_openRowsCensus[oi].load(std::memory_order_relaxed),
                  kCadHead, kOpenCensusStride);
}
extern "C" void __imp__sub_82461378(PPCContext &, uint8_t *); PPC_FUNC(sub_82461378) { if (MclaPureVa(0x82461378u)) { MclaPureCall(0x82461378u, __imp__sub_82461378, ctx, base); return; }
  const uint32_t n = s_openWrap.fetch_add(1) + 1;
  MclaOpenCensus("wrapper", n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                 s_openCtrl.load(), n, s_openCaller.load());
  __imp__sub_82461378(ctx, base);
}
extern "C" void __imp__sub_82460370(PPCContext &, uint8_t *); PPC_FUNC(sub_82460370) { if (MclaPureVa(0x82460370u)) { MclaPureCall(0x82460370u, __imp__sub_82460370, ctx, base); return; }
  const uint32_t n = s_openCaller.fetch_add(1) + 1;
  MclaOpenCensus("caller", n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                 s_openCtrl.load(), s_openWrap.load(), n);
  __imp__sub_82460370(ctx, base);
}
extern "C" void __imp__sub_82460420(PPCContext &, uint8_t *); PPC_FUNC(sub_82460420) { if (MclaPureVa(0x82460420u)) { MclaPureCall(0x82460420u, __imp__sub_82460420, ctx, base); return; }
  const uint32_t n = s_openCtrl.fetch_add(1) + 1;
  MclaOpenCensus("control", n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, n,
                 s_openWrap.load(), s_openCaller.load());
  __imp__sub_82460420(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82461B98);
static std::atomic<uint32_t> s_h461B98{0};
static std::atomic<uint32_t> s_h461B98fail{0};
extern "C" void __imp__sub_82461B98(PPCContext &, uint8_t *); PPC_FUNC(sub_82461B98) { if (MclaPureVa(0x82461B98u)) { MclaPureCall(0x82461B98u, __imp__sub_82461B98, ctx, base); return; }
  const uint32_t n = s_h461B98.fetch_add(1) + 1;
  const uint32_t S = ctx.r3.u32;
  const uint32_t want = ctx.r4.u32;
  auto &bmem = mcla::kernel::GuestMemoryHeap::Instance();
  auto peekS = [&bmem, S](uint32_t off) {
    uint32_t v = 0;
    if (S != 0u && bmem.IsValid(S + off, 4))
      (void)bmem.ReadU32BE(S + off, &v);
    return v;
  };
  const uint32_t frameIdxPre = peekS(11972u);
  __imp__sub_82461B98(ctx, base);
  const int32_t ret = static_cast<int32_t>(ctx.r3.u32);
  bool tally = false;
  if (ret < 0)
    tally = (s_h461B98fail.fetch_add(1) + 1) <= 24u;

  if (n <= 16 || tally || (n % 500u) == 0u) {

    const uint32_t stagBase = peekS(12264u), stagPosW = peekS(12268u);
    const uint32_t stagLeft = peekS(12272u), savedCur = peekS(12276u);
    const uint32_t frameOff = peekS(12280u), srcEnd = peekS(11016u);
    const uint32_t srcp = peekS(11012u);
    const bool inStaging = stagBase != 0u && srcp >= stagBase &&
                           srcp < stagBase + 0x8000u;
    if (g_f481Window.load(std::memory_order_relaxed) != 0)
      g_f481Lzx.fetch_add(1, std::memory_order_relaxed);
    MCLA_LOG_WARN("LZX-FRAME #{} S={:08X} frameIdx={} want={} type={} "
                  "fsize={} state={} ret={} srcp={:08X} bitbuf={:08X} "
                  "cumprod={} failtotal={} stag=[{:08X} pos={} left={}] "
                  "savedcur={:08X} frameoff={} srcEnd={:08X} inStag={} "
                  "pastEnd={}",
                  n, S, frameIdxPre, want, peekS(11984u), peekS(11980u),
                  peekS(11988u), ret, srcp, peekS(11952u), peekS(11024u),
                  s_h461B98fail.load(), stagBase, stagPosW, stagLeft, savedCur,
                  frameOff, srcEnd, inStaging ? 1 : 0,
                  srcEnd != 0u && srcp > srcEnd ? 1 : 0);
  }
}

PPC_FUNC_IMPL(__imp__sub_821D5E10);

static constexpr bool kInflateIntervene = true;
static std::atomic<uint32_t> s_h5E10{0};
static std::atomic<uint32_t> s_h5E10pt{0};
static std::atomic<uint32_t> s_h5E10empty{0};

static std::atomic<uint64_t> s_lastStep2LogMs{0};
static std::atomic<uint32_t> s_step2RowCount{0};

static bool P0InstrOn2() {
  static const bool on = [] {
    const char *e = std::getenv("MCLA_NO_P0_INSTR");
    return !(e && e[0] == '1');
  }();
  return on;
}

static void MclaP0FixedInflateProbe(uint32_t st, uint32_t entryOutPtr, uint32_t entryOutLeft,
                                    uint32_t entryProduced, uint32_t exitOutPtr,
                                    uint32_t exitProduced, uint32_t ret, uint32_t lr) {
  if (!P0InstrOn2()) return;
  if (st == 0u || st == 0xCDCDCDCDu) return;
  const bool fixed = (entryOutPtr >= 0xB7980000u && entryOutPtr < 0xB7B80000u) ||
                     (exitOutPtr >= 0xB7980000u && exitOutPtr < 0xB7B80000u) ||
                     entryOutPtr == 0xB7B41000u;
  if (!fixed) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t inLeft = 0, inPtr = 0, consumed = 0, expected = 0;
  (void)mem.ReadU32BE(st + 0u, &inLeft);
  (void)mem.ReadU32BE(st + 4u, &inPtr);
  (void)mem.ReadU32BE(st + 8u, &consumed);
  (void)mem.ReadU32BE(st + 12u, &expected);
  const uint32_t inStart = inPtr >= consumed ? inPtr - consumed : 0u;
  const bool coversFixed = entryOutPtr <= 0xB7B41000u && exitOutPtr > 0xB7B41000u;
  uint32_t fill[8] = {0};
  for (int k = 0; k < 8; ++k)
    (void)mem.ReadU32BE(0xB7B41000u + static_cast<uint32_t>(k * 4), &fill[k]);
  const bool fillPattern = coversFixed && MclaRepeatedRscFill(fill);
  const uint32_t written = exitProduced >= entryProduced ? exitProduced - entryProduced : 0u;
  const bool shortOutput = ret != 0u && entryOutLeft >= 0x1000u && written == 0u;
  const bool targetPattern = fill[0] == 0x00019249u && fill[1] == 0x49242492u &&
                             fill[2] == 0xAD76AD75u;
  static std::atomic<uint32_t> s_fixedSeen{0};
  static std::atomic<uint32_t> s_fixedBad{0};
  const uint32_t sn = s_fixedSeen.fetch_add(1, std::memory_order_relaxed) + 1u;
  if (targetPattern || fillPattern || shortOutput) {
    const uint32_t bn = s_fixedBad.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (bn <= 16u)
      MCLA_LOG_ERROR("P0-INFLATE-FIXED-BAD #{} st={:08X} entryOutPtr={:08X} "
                     "exitOutPtr={:08X} declared={} written={} entryProduced={} "
                     "exitProduced={} inStart={:08X} inPtr={:08X} inLeft={} consumed={} "
                     "expected={} fill={:08X} {:08X} {:08X} {:08X} short={} "
                     "target={} ret={:08X} lr={:08X} tid={}",
                     bn, st, entryOutPtr, exitOutPtr, entryOutLeft, written,
                     entryProduced, exitProduced, inStart, inPtr, inLeft, consumed,
                     expected, fill[0], fill[1], fill[2], fill[3],
                     shortOutput ? 1u : 0u, targetPattern ? 1u : 0u, ret, lr,
                     GetCurrentThreadId());
    mcla::p0ring::Dump("inflate-fixed");
  } else if (sn <= 12u || (sn % 500u) == 0u) {
    MCLA_LOG_WARN("P0-INFLATE-FIXED-OK #{} st={:08X} entryOutPtr={:08X} "
                  "exitOutPtr={:08X} declared={} written={} ret={:08X} lr={:08X}",
                  sn, st, entryOutPtr, exitOutPtr, entryOutLeft, written, ret, lr);
  }
}

static void LogStep2Probe(uint32_t st, const char* branch, uint32_t ret, uint32_t lr) {
  const uint32_t activeTag = s_activeStreamerTag.load(std::memory_order_relaxed);
  if (activeTag == 0)
    return;
  const uint64_t nowMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  uint64_t lastMs = s_lastStep2LogMs.load(std::memory_order_relaxed);
  if (nowMs - lastMs >= 1000 && s_lastStep2LogMs.compare_exchange_strong(lastMs, nowMs)) {
    const uint32_t cnt = s_step2RowCount.fetch_add(1) + 1;
    if (cnt <= 30) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      uint32_t inL = 0, inP = 0, cons = 0, exp = 0, outL = 0, outP = 0, prod = 0;
      if (st && st != 0xCDCDCDCDu) {
        (void)mem.ReadU32BE(st + 0, &inL);
        (void)mem.ReadU32BE(st + 4, &inP);
        (void)mem.ReadU32BE(st + 8, &cons);
        (void)mem.ReadU32BE(st + 12, &exp);
        (void)mem.ReadU32BE(st + 16, &outL);
        (void)mem.ReadU32BE(st + 20, &outP);
        (void)mem.ReadU32BE(st + 24, &prod);
      }
      MCLA_LOG_DEBUG("STEP2-5E10 #{} tag={:08X} inPtr={:08X} inLeft={} outPtr={:08X} outLeft={} state=[c={} e={} p={}] branch='{}' ret={:08X} lr={:08X}",
                     cnt, activeTag, inP, inL, outP, outL, cons, exp, prod, branch, ret, lr);
    }
  }
}

struct Step2ScopeLogger {
  uint32_t st;
  uint32_t lr;
  const char* branch;
  PPCContext& ctx;
  uint32_t entryOutPtr = 0;
  uint32_t entryOutLeft = 0;
  uint32_t entryProduced = 0;
  Step2ScopeLogger(uint32_t s, uint32_t l, PPCContext& c) : st(s), lr(l), branch("imp_fallthrough"), ctx(c) {
    if (s != 0u && s != 0xCDCDCDCDu) {
      auto &m = mcla::kernel::GuestMemoryHeap::Instance();
      (void)m.ReadU32BE(s + 20u, &entryOutPtr);
      (void)m.ReadU32BE(s + 16u, &entryOutLeft);
      (void)m.ReadU32BE(s + 24u, &entryProduced);
    }
  }
  ~Step2ScopeLogger() {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t cExit = 0, eExit = 0, outP = 0;
    if (st && st != 0xCDCDCDCDu) {
      (void)mem.ReadU32BE(st + 8, &cExit);
      (void)mem.ReadU32BE(st + 12, &eExit);
      (void)mem.ReadU32BE(st + 20, &outP);
    }
    uint32_t exitProduced = 0;
    if (st != 0u && st != 0xCDCDCDCDu)
      (void)mem.ReadU32BE(st + 24u, &exitProduced);
    const uint32_t activeTag = s_activeStreamerTag.load(std::memory_order_relaxed);
    if (activeTag == 0x00008004u || activeTag == 0x00010004u || activeTag == 0x00020004u) {
      static std::unordered_map<uint32_t, uint32_t> s_tagExits;
      static std::mutex s_tagExitMtx;
      uint32_t me = 0;
      {
        std::lock_guard<std::mutex> lk(s_tagExitMtx);
        me = ++s_tagExits[activeTag];
      }
      if (me <= 30) {
        MCLA_LOG_DEBUG("STREAMER-5E10-EXIT #{} tag={:08X} st={:08X} c(+8)={} e(+12)={:08X} branch='{}' ret={:08X}",
                       me, activeTag, st, cExit, eExit, branch, ctx.r3.u32);
      }
    }
    MclaP0FixedInflateProbe(st, entryOutPtr, entryOutLeft, entryProduced, outP,
                            exitProduced, ctx.r3.u32, lr);
    LogStep2Probe(st, branch, ctx.r3.u32, lr);
  }
};

static std::atomic<uint64_t> s_lastStep3LogMs{0};
static std::atomic<uint32_t> s_step3RowCount{0};

static std::atomic<uint32_t> s_directDiskLast{0};

static void LogStep3Probe(uint32_t r3, uint32_t r5, uint32_t req, uint32_t ret, uint32_t lr, bool have, uint32_t pos, uint32_t ssz) {
  const uint32_t activeTag = s_activeStreamerTag.load(std::memory_order_relaxed);
  if (activeTag == 0)
    return;
  const uint64_t nowMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  uint64_t lastMs = s_lastStep3LogMs.load(std::memory_order_relaxed);
  if (nowMs - lastMs >= 1000 && s_lastStep3LogMs.compare_exchange_strong(lastMs, nowMs)) {
    const uint32_t cnt = s_step3RowCount.fetch_add(1) + 1;
    if (cnt <= 30) {
      MCLA_LOG_DEBUG("STEP3-CC6F0 #{} tag={:08X} req={} ret={} dev={:08X} off={:08X} lr={:08X} have={} pos={} ssz={}",
                     cnt, activeTag, req, ret, r3, r5, lr, have ? 1 : 0, pos, ssz);
    }
  }
};

static void MclaUiXsfLateReverify(uint32_t n) {

  if (!kUiXsfReverify || n < 1000u || (n % 1000u) != 0u || n > 9000u)
    return;

  static constexpr uint32_t kPkgs[5] = {0x64CB0000u, 0x64980000u, 0x64CA3000u,
                                        0x6496F000u, 0x000A0000u};
  const uint32_t sample = n / 1000u;

  std::vector<MclaUiXsfSlot> slots;
  {
    std::lock_guard<std::mutex> slk(g_uiXsfSlotsMtx);
    slots = g_uiXsfSlots;
  }
  for (const uint32_t p : kPkgs) {
    const std::vector<uint8_t> &g = MclaUiXsfGolden(p);
    if (g.size() < 0x100u)
      continue;
    MclaUiXsfLayoutAudit(p, g, slots, 0u);
  }

  static const uint32_t kRangeAuditPkgs[5] = {0x64CB0000u, 0x64980000u, 0x64CA3000u,
                                              0x6496F000u, 0x000A0000u};
  for (const uint32_t p : kRangeAuditPkgs) {
    const std::vector<uint8_t> &g = MclaUiXsfGolden(p);
    if (g.size() < 0x100u)
      continue;
    std::vector<MclaUiSlotRange> mine;
    {
      std::lock_guard<std::mutex> rlk(g_uiSlotRangeMtx);
      for (const auto &R : g_uiSlotRanges)
        if (R.pkg == p)
          mine.push_back(R);
    }
    if (mine.empty())
      continue;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint8_t head[64] = {0};
    uint32_t headOk = 0, slotsExact = 0, bytesMatched = 0, bytesCompared = 0;
    uint32_t off = 0;
    for (const auto &R : mine) {
      if (off >= g.size())
        break;
      const uint32_t sz = R.hi - R.lo;
      const uint32_t cmp = sz > g.size() - off ? static_cast<uint32_t>(g.size() - off)
                                               : sz;
      if (!mem.ReadBytes(R.lo, head, cmp > 64u ? 64u : cmp)) {
        off += sz;
        continue;
      }
      ++headOk;
      uint32_t same = 0;

      std::vector<uint8_t> cb(0x4000);
      for (uint32_t i = 0; i < cmp; i += cb.size()) {
        const uint32_t want =
            cmp - i < cb.size() ? cmp - i : static_cast<uint32_t>(cb.size());
        if (!mem.ReadBytes(R.lo + i, cb.data(), want))
          break;
        for (uint32_t k = 0; k < want; ++k)
          if (cb[k] == g[off + i + k])
            ++same;
      }
      bytesMatched += same;
      bytesCompared += cmp;
      if (same == cmp && cmp > 0)
        ++slotsExact;
      off += sz;
    }
    MCLA_LOG_WARN("F547-RANGEAUDIT pkg={:08X} goldsize={} slots={} readable={} "
                  "exact={} bytes_matched={}/{} (model A sequential over the "
                  "job's own read-list)",
                  p, static_cast<uint32_t>(g.size()), static_cast<uint32_t>(mine.size()),
                  headOk, slotsExact, bytesMatched, bytesCompared);
  }
  for (const uint32_t p : kPkgs)
    MclaUiXsfReverify(p, MclaUiXsfGolden(p), 99u + sample);
}

extern "C" void __imp__sub_821D5E10(PPCContext &, uint8_t *); PPC_FUNC(sub_821D5E10) { if (MclaPureVa(0x821D5E10u)) { MclaPureCall(0x821D5E10u, __imp__sub_821D5E10, ctx, base); return; }
  Step2ScopeLogger step2Scope(ctx.r4.u32, static_cast<uint32_t>(ctx.lr), ctx);
  if (MclaNoHostServe(1)) { __imp__sub_821D5E10(ctx, base); return; }

  const uint32_t objAtEntry = ctx.r3.u32;




  const uint32_t n = s_h5E10.fetch_add(1) + 1;
  const uint32_t st = ctx.r4.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t infR3 = ctx.r3.u32;
  if (infR3 >= 0x80000000u && infR3 != 0xCDCDCDCDu && infR3 < 0xC0000000u) {
    uint32_t x0 = 0;
    if (mem.ReadU32BE(infR3, &x0) && MclaIsValidXMemCtx(mem, x0)) {
      if (s_guestInflaterR3.load() != infR3)
        s_guestInflaterR3.store(infR3);
      if (s_xmemCtx.load() != x0)
        s_xmemCtx.store(x0);
    }
  }
  if (n <= 4 || (n % 200) == 1)

    MclaCensusInflaterFamily(mem, infR3, n);
  uint32_t inLeft = 0, inPtr = 0, consumed = 0, expected = 0;
  uint32_t outLeft = 0, outPtr = 0, produced = 0;
  (void)mem.ReadU32BE(st + 0, &inLeft);
  (void)mem.ReadU32BE(st + 4, &inPtr);
  (void)mem.ReadU32BE(st + 8, &consumed);
  (void)mem.ReadU32BE(st + 12, &expected);
  (void)mem.ReadU32BE(st + 16, &outLeft);
  (void)mem.ReadU32BE(st + 20, &outPtr);
  (void)mem.ReadU32BE(st + 24, &produced);
  const uint32_t activeTag = s_activeStreamerTag.load(std::memory_order_relaxed);
  if (activeTag == 0x00008004u || activeTag == 0x00010004u || activeTag == 0x00020004u) {
    static std::unordered_map<uint32_t, uint32_t> s_tagEntries;
    static std::mutex s_tagEntryMtx;
    uint32_t me = 0;
    {
      std::lock_guard<std::mutex> lk(s_tagEntryMtx);
      me = ++s_tagEntries[activeTag];
    }
    if (me <= 30) {
      MCLA_LOG_DEBUG("STREAMER-5E10-ENTRY #{} tag={:08X} st={:08X} c(+8)={} e(+12)={:08X} inLeft={} inPtr={:08X} outLeft={} outPtr={:08X}",
                     me, activeTag, st, consumed, expected, inLeft, inPtr, outLeft, outPtr);
    }
  }

  {
    const bool j2Ent = IsJob2UiDest(outPtr);
    const bool stackCont =
        (inPtr != 0 && inPtr < 0xA0000000u && consumed > 0);

    uint8_t ih[8] = {0};
    if (inPtr)
      (void)mem.ReadBytes(inPtr, ih, 8);

    {
      static std::atomic<uint32_t> s_f494Dumped[12]{};
      const uint32_t win = g_f481Window.load(std::memory_order_relaxed);

      auto F495Flag = [](mcla::kernel::GuestMemoryHeap& m, uint32_t o) -> uint32_t {
        uint8_t b = 0xFF;
        if (o >= 0x80000000u && o < 0xF0000000u) (void)m.ReadU8(o + 1852u, &b);
        return b;
      };
      if (win != 0 && win < 12u && st >= 96u &&
          s_f494Dumped[win].load(std::memory_order_relaxed) < 60u) {
        const uint32_t sp = st - 96u;
        uint32_t d[20] = {0};
        for (uint32_t i = 0; i < 12u; ++i)
          (void)mem.ReadU32BE(sp + 80u + i * 4u, &d[i]);
        for (uint32_t i = 0; i < 8u; ++i)
          (void)mem.ReadU32BE(sp + 128u + i * 4u, &d[12u + i]);
        s_f494Dumped[win].fetch_add(1, std::memory_order_relaxed);

        MCLA_LOG_WARN("F494-WALK win={} sp={:08X} cur=[{:08X} {:08X} {:08X} "
                      "{:08X}] st=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                      "{:08X} {:08X}] desc=[{:08X} {:08X} {:08X} {:08X} {:08X} "
                      "{:08X} {:08X} {:08X}] flagInf={} flagCur={} flagSt={}",
                      win, sp, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7],
                      d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15], d[16],
                      d[17], d[18], d[19], F495Flag(mem, infR3),
                      F495Flag(mem, d[8]), F495Flag(mem, st));
      }
    }
    if (g_f481Window.load(std::memory_order_relaxed) != 0) {

      g_f481Infl.fetch_add(1, std::memory_order_relaxed);
      if (inLeft != 0) g_f481Seeded.fetch_add(1, std::memory_order_relaxed);
      if (expected != 0) g_f481ExpNZ.fetch_add(1, std::memory_order_relaxed);
      if (outLeft != 0) g_f481OutNZ.fetch_add(1, std::memory_order_relaxed);
      if (produced > g_f481MaxProd.load(std::memory_order_relaxed))
        g_f481MaxProd.store(produced, std::memory_order_relaxed);
    }

    static std::atomic<uint64_t> s_inflateEnterRows{0};
    const bool inflEntRow = (n <= kCadHead) || ((n % kInflateStride) == 0) ||
                            j2Ent || stackCont;
    const bool inflEntSummary = ((n & (n - 1)) == 0);
    if (inflEntRow) {
      s_inflateEnterRows.fetch_add(1, std::memory_order_relaxed);
      MCLA_LOG_WARN("INFLATE-ENTER #{} st={:08X} in={} inPtr={:08X} "
                    "consumed={} exp={:08X} outLeft={} ihdr=[{:08X} {:08X}] "
                    "outPtr={:08X} lr={:08X} j2={}",
                    n, st, inLeft, inPtr, consumed, expected, outLeft,
                    MclaBE(ih),
                    MclaBE(ih + 4), outPtr, static_cast<uint32_t>(ctx.lr),
                    j2Ent ? 1 : 0);
    }
    if (inflEntSummary)

      MCLA_LOG_WARN("INFLATE-ENTER-SUMMARY total={} rows={} head={} stride={} "
                    "cadence=pow2 bypass=j2Ent,stackCont "
                    "note=exact-s_h5E10-serial-bypasses-still-printed",
                    n, s_inflateEnterRows.load(std::memory_order_relaxed),
                    kCadHead, kInflateStride);
  }

  MclaUiXsfLateReverify(n); t_tempSrc = "entry"; const uint32_t tempEntryIn = inLeft, tempEntryPtr = inPtr;
  uint32_t magic = 0;
  if (inPtr != 0 && inLeft >= 4) {
    (void)mem.ReadU32BE(inPtr, &magic);
  }

  if (kPathBHostFullDecode && outPtr != 0 && outLeft != 0) {

    const uint32_t uiPkg = PeekPackageForDest(outPtr);
    if (uiPkg != 0 && IsUiXsfPkg(uiPkg)) {
      const UiDecAct act = UiDecClassify(outPtr, uiPkg);

      {
        static std::mutex s_chainMtx;
        static std::unordered_map<uint32_t, std::vector<uint32_t>> s_chain;
        std::lock_guard<std::mutex> clk(s_chainMtx);
        std::vector<uint32_t> &ch = s_chain[uiPkg];
        bool fresh = true;
        for (uint32_t d : ch)
          if (d == outPtr) {
            fresh = false;
            break;
          }
        if (fresh && ch.size() < 24u) {
          ch.push_back(outPtr);
          std::string listing;
          for (uint32_t d : ch) {
            char hex[9];
            for (int b = 0; b < 4; ++b) {
              const unsigned v = (d >> (24 - 8 * b)) & 0xFFu;
              const char dig[] = "0123456789ABCDEF";
              hex[2 * b] = dig[v >> 4];
              hex[2 * b + 1] = dig[v & 0xF];
            }
            hex[8] = 0;
            listing += hex;
            listing += ' ';
          }
          uint32_t r0 = 0, r4 = 0, r8 = 0, r12 = 0, r16 = 0, r24 = 0;
          (void)mem.ReadU32BE(st + 0, &r0);
          (void)mem.ReadU32BE(st + 4, &r4);
          (void)mem.ReadU32BE(st + 8, &r8);
          (void)mem.ReadU32BE(st + 12, &r12);
          (void)mem.ReadU32BE(st + 16, &r16);
          (void)mem.ReadU32BE(st + 24, &r24);
          MCLA_LOG_WARN("PATHB-HOSTDECODE-CHAIN pkg={:08X} n={} this={:08X} "
                        "act={} room={} rec=[inLeft={} inPtr={:08X} consumed={} "
                        "exp={} outLeft={} produced={}] chain={} ",
                        uiPkg, static_cast<uint32_t>(ch.size()), outPtr,
                        static_cast<int>(act), outLeft, r0, r4, r8, r12, r16,
                        r24, listing);
        }
      }
      if (act == kUiDecComplete) {

        (void)mem.WriteU32BE(st + 0, 0);
        (void)mem.WriteU32BE(st + 16, 0);
        return;
      }
      if (act == kUiDecTry) {
        const uint32_t cpsz = PackageSizeAt(uiPkg);
        uint32_t want = cpsz ? cpsz : 0x200000u;
        if (want > 0x200000u) want = 0x200000u;
        auto &vfsH = mcla::vfs::RpfVirtualFileSystem::Instance();
        mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fhH;
        std::vector<uint8_t> bigH(want);
        uint64_t gotH = 0;
        bool srvH = false;
        if (vfsH.OpenFile("xarchive_cache.rpf", fhH)) {
          srvH = vfsH.ReadFileAt(fhH, uiPkg, bigH.data(), want, gotH) &&
                 gotH >= 24;
          vfsH.CloseFile(fhH);
        }
        int hp = 0;
        std::vector<uint8_t> decH;
        if (srvH)
          hp = mcla_lzx::host_decode_ui_xsf(bigH.data(),
                                            static_cast<size_t>(gotH), decH,
                                            kXcWindowBits);

        bool fits = hp && !decH.empty() && decH.size() <= outLeft;

        static std::unordered_map<uint32_t, std::vector<uint8_t>> s_body;
        static std::unordered_map<uint32_t, uint32_t> s_bodyOff;
        struct UiChunkClaim {
          uint32_t dest;
          uint32_t off;
          uint32_t len;
        };
        static std::unordered_map<uint32_t, std::vector<UiChunkClaim>>
            s_bodyClaims;
        static std::unordered_map<uint32_t, uint32_t> s_bodyChunks;
        if (!fits && kUiXsfChunkedHostFill && hp && !decH.empty() && outLeft) {
          std::vector<uint8_t> &body = s_body[uiPkg];
          if (body.empty())
            body = decH;
          uint32_t &off = s_bodyOff[uiPkg];
          uint32_t &chunks = s_bodyChunks[uiPkg];
          if (off >= body.size()) {

            if (chunks <= 4u || (chunks % 200u) == 0u)
              MCLA_LOG_WARN("PATHB-HOSTDECODE-CHUNK-DONE #{} dest={:08X} "
                            "pkg={:08X} placed={}/{} chunks={} claims={}",
                            n, outPtr, uiPkg, off,
                            static_cast<uint32_t>(body.size()), chunks,
                            static_cast<uint32_t>(s_bodyClaims[uiPkg].size()));
            ++chunks;
            (void)mem.WriteU32BE(st + 0, 0);
            (void)mem.WriteU32BE(st + 16, 0);
            return;
          }
          const uint32_t took =
              (body.size() - off) < outLeft ? (body.size() - off) : outLeft;
          if (chunks >= 64u) {

            MCLA_LOG_WARN("PATHB-HOSTDECODE-CHUNK-CAP #{} dest={:08X} "
                          "pkg={:08X} placed={}/{} chunks={}",
                          n, outPtr, uiPkg, off,
                          static_cast<uint32_t>(body.size()), chunks);
          } else if (mem.WriteBytes(outPtr, body.data() + off, took)) {
            ++chunks;
            s_bodyClaims[uiPkg].push_back({outPtr, off, took});
            off += took;
            {
              std::lock_guard<std::mutex> lk(g_uiDecMtx);
              g_uiDecDone[outPtr] = uiPkg;
            }

            uint32_t exact = 0u;
            std::vector<uint8_t> rb(0x4000u);
            for (const UiChunkClaim &c : s_bodyClaims[uiPkg])
              for (uint32_t done = 0u; done < c.len; done += rb.size()) {
                const uint32_t want =
                    (c.len - done) < rb.size() ? (c.len - done)
                                               : static_cast<uint32_t>(
                                                     rb.size());
                if (!mem.IsValid(c.dest + done, want) ||
                    !mem.ReadBytes(c.dest + done, rb.data(), want))
                  break;
                if (std::memcmp(rb.data(), body.data() + c.off + done, want) ==
                    0)
                  exact += want;
              }
            MCLA_LOG_WARN("PATHB-HOSTDECODE-CHUNK #{} dest={:08X} "
                          "pkg={:08X} wrote={} placed={}/{} room={} "
                          "claims={} present={} final={}",
                          n, outPtr, uiPkg, took, off,
                          static_cast<uint32_t>(body.size()), outLeft,
                          static_cast<uint32_t>(s_bodyClaims[uiPkg].size()),
                          exact, off >= body.size() ? 1 : 0);

            return;
          }
        }
        if (fits && mem.WriteBytes(outPtr, decH.data(),
                                   static_cast<uint32_t>(decH.size()))) {
          {
            std::lock_guard<std::mutex> lk(g_uiDecMtx);
            g_uiDecDone[outPtr] = uiPkg;
          }
          UiDecRecordExpect(outPtr, uiPkg, decH.data(), decH.size());
          MCLA_LOG_WARN("PATHB-HOSTDECODE-TOP #{} dest={:08X} pkg={:08X} "
                        "path={} unc={} wrote={} room={} ok",
                        n, outPtr, uiPkg, hp,
                        static_cast<uint32_t>(decH.size()),
                        static_cast<uint32_t>(decH.size()), outLeft);
          (void)mem.WriteU32BE(st + 0, 0);
          (void)mem.WriteU32BE(st + 8, static_cast<uint32_t>(gotH));
          (void)mem.WriteU32BE(st + 16, 0);
          {
            std::lock_guard<std::mutex> wl(g_destPkgMtx);
            g_destPkgWalk[outPtr] = static_cast<uint32_t>(gotH);
          }
          return;
        }
        {
          std::lock_guard<std::mutex> lk(g_uiDecMtx);
          g_uiDecSkip.insert(UiDecKey(outPtr, uiPkg));
        }
        MCLA_LOG_WARN("PATHB-HOSTDECODE-TOP-SKIP #{} dest={:08X} pkg={:08X} "
                      "srv={} gotH={} path={} unc={} room={} â†’ guest",
                      n, outPtr, uiPkg, srvH, static_cast<uint32_t>(gotH), hp,
                      decH.empty() ? 0u : static_cast<uint32_t>(decH.size()),
                      outLeft);
      }

    }
  }

  if (inLeft >= 4 && inPtr != 0)
    (void)mem.ReadU32BE(inPtr, &magic);

  if (!kInflateIntervene) {
    __imp__sub_821D5E10(ctx, base);
    return;
  }

  uint32_t xcCtx = 0, xcLeftover = 0;
  if (ctx.r3.u32 != 0 && ctx.r3.u32 != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(ctx.r3.u32, &xcCtx);
    if (xcCtx != 0 && xcCtx != 0xCDCDCDCDu)
      (void)mem.ReadU32BE(xcCtx + 12292u, &xcLeftover);
  }
  const bool hasValidStreamInput =
      (inLeft > 0 && (magic == kXCompressMagic || magic == 0x05435352u ||
                      (consumed > 0 && magic != 0u && magic != 0xCDCDCDCDu))) ||
      (inLeft == 0 && xcLeftover > 0);

  if (st != 0 && st != 0xCDCDCDCDu) {
    const bool badMagic = !hasValidStreamInput && (
        (magic == 0u) || (magic == 0xCDCDCDCDu) ||
        (magic != kXCompressMagic && magic != 0x05435352u &&
         inPtr != 0 && inPtr < 0xA0000000u));
    const bool stackWalk = !hasValidStreamInput &&
        (consumed > 0 && inPtr != 0 && inPtr < 0xA0000000u &&
         (magic == 0u || magic == 0xCDCDCDCDu));

    const bool j2NeedRepoint =
        IsJob2UiDest(outPtr) && produced == 0 &&
        (magic != kXCompressMagic && magic != 0x05435352u);

    const bool stackPkgHead = false;
    if (!hasValidStreamInput &&
        (badMagic || inLeft == 0 || stackWalk || j2NeedRepoint)) {
      bool served = false;

      const bool j2BadMag =
          IsJob2UiDest(outPtr) && produced == 0 &&
          (badMagic || stackWalk || stackPkgHead || inLeft == 0 ||
           magic == 0u ||
           (magic != kXCompressMagic && magic != 0x05435352u &&
            magic != 0xCDCDCDCDu) ||
           consumed > 0x7F000000u);
      if (j2BadMag) {
        MclaLastServe ls0;

        bool haveLs = MclaFindLastServe(0, outPtr, &ls0) && ls0.sbuf &&
                      ls0.size > ls0.pos;
        if (!haveLs)
          haveLs = MclaFindLastServe(st, outPtr, &ls0) && ls0.sbuf &&
                   ls0.size > ls0.pos;

        uint32_t lsHead = 0;
        if (haveLs)
          (void)mem.ReadU32BE(ls0.sbuf + ls0.pos, &lsHead);
        const bool lsDecodable =
            (lsHead == 0x05435352u || lsHead == 0x0FF512EFu);
        if (haveLs && !lsDecodable) {
          static std::atomic<uint32_t> s_j2lsJunk{0};
          const uint32_t jn = s_j2lsJunk.fetch_add(1) + 1;
          MCLA_LOG_WARN(
              "INFLATE-J2-LAST-JUNK #{} dest={:08X} head={:08X} "
              "â€” skip LastServe, fall through",
              jn, outPtr, lsHead);
          haveLs = false;
        }
        if (haveLs) {

          if ((kUiServeAdvance || kPathBEnqueueUI) && consumed > 0 &&
              consumed < 0x80000000u &&
              ls0.pos + consumed <= ls0.size) {
            ls0.pos += consumed;
            MclaRecordLastServe(ls0);
          }
          const uint32_t rem0 =
              (ls0.size > ls0.pos) ? (ls0.size - ls0.pos) : 0u;
          const uint32_t give0 = (rem0 > 0x8000u) ? 0x8000u : rem0;
          (void)mem.WriteU32BE(st + 0, give0);
          (void)(t_tempSrc = "L15859", mem.WriteU32BE(st + 4, ls0.sbuf + ls0.pos));
          (void)mem.WriteU32BE(st + 8, 0);
          uint32_t stOut0 = 0, stOl0 = 0;
          (void)mem.ReadU32BE(st + 20, &stOut0);
          (void)mem.ReadU32BE(st + 16, &stOl0);
          const uint32_t destCap0 = MclaDestCapFromPstream(outPtr);
          if (stOut0 == 0 || stOut0 == 0xCDCDCDCDu || stOut0 == outPtr)
            (void)mem.WriteU32BE(st + 20, outPtr);
          if (stOl0 == 0 || stOl0 == 0xCDCDCDCDu || stOut0 == outPtr)
            (void)mem.WriteU32BE(st + 16, destCap0);

          inLeft = give0;
          inPtr = ls0.sbuf + ls0.pos;
          consumed = 0;
          uint32_t m0 = 0;
          (void)mem.ReadU32BE(inPtr, &m0);
          if (m0 == 0x05435352u || m0 == 0x0FF512EFu)
            magic = m0;
          static std::atomic<uint32_t> s_j2ls{0};
          const uint32_t jn = s_j2ls.fetch_add(1) + 1;
          if (jn <= 32 || (jn % 50) == 0)
            MCLA_LOG_WARN(
                "INFLATE-J2-LAST #{} dest={:08X} st={:08X} sbuf={:08X} "
                "pos={:08X} give={} head={:08X} inPtr={:08X} magic={:08X} "
                "outPtr={:08X} consumed=0",
                jn, ls0.dest, st, ls0.sbuf, ls0.pos, give0, ls0.head, inPtr,
                magic, outPtr);
          served = true;
        } else {
          served = MclaForceServePkgForDest(outPtr, st, false);
          if (served) {

            (void)mem.ReadU32BE(st + 0, &inLeft);
            (void)mem.ReadU32BE(st + 4, &inPtr);
            (void)mem.ReadU32BE(st + 8, &consumed);
            if (inLeft >= 4 && inPtr)
              (void)mem.ReadU32BE(inPtr, &magic);
          }
        }
      }
      if (!served) {
        MclaLastServe ls;
        if (MclaFindLastServe(st, outPtr, &ls) && ls.sbuf && ls.size > ls.pos) {
          uint32_t srcBuf = ls.sbuf;
          uint32_t srcOff = ls.pos;
          const uint32_t srcSize = ls.size;

          if (consumed > 0 && inPtr != 0 && inPtr < 0xA0000000u) {
            const uint32_t afterPos = ls.pos + consumed;
            if (afterPos < srcSize)
              srcOff = afterPos;
            else if (consumed < srcSize)
              srcOff = consumed;
          }
          if (srcOff >= srcSize && IsJob2UiDest(outPtr)) {
            served = MclaForceServePkgForDest(outPtr, st, false);
          } else if (srcOff < srcSize) {
            uint8_t h16[16] = {0};
            (void)mem.ReadBytes(srcBuf + srcOff, h16, 16);
            const uint32_t shead = MclaBE(h16);
            const bool goodHead =
                (shead == 0x05435352u || shead == 0x0FF512EFu ||
                 (h16[0] >= 32 && h16[0] < 127) ||

                 (consumed > 0 && shead != 0xCDCDCDCDu && shead != 0u &&
                  shead != 0xFFFFFFFFu));
            uint32_t remain = srcSize - srcOff;
            if (goodHead && remain >= 16) {
              const uint32_t wasMagic = magic;
              const uint32_t wasInPtr = inPtr;
              const uint32_t wasIn = inLeft;
              const uint32_t wasConsumed = consumed;
              uint32_t give = remain;
              if (give > 0x8000u)
                give = 0x8000u;

              (void)mem.WriteU32BE(st + 0, give);
              (void)(t_tempSrc = "L15958", mem.WriteU32BE(st + 4, srcBuf + srcOff));
              inLeft = give;
              inPtr = srcBuf + srcOff;
              if (shead == 0x05435352u || shead == 0x0FF512EFu) {
                magic = shead;

                consumed = 0;
                (void)mem.WriteU32BE(st + 8, 0);
              }

              if (ls.dest && ls.dest != 0xCDCDCDCDu &&
                  ls.dest < 0xA0000000u) {
                uint8_t tmp[256];
                uint32_t done = 0;
                const uint32_t plant = (give > 256u) ? 256u : give;
                while (done < plant) {
                  uint32_t chunk = plant - done;
                  if (chunk > sizeof(tmp))
                    chunk = static_cast<uint32_t>(sizeof(tmp));
                  if (!mem.ReadBytes(srcBuf + srcOff + done, tmp, chunk) ||
                      !mem.WriteBytes(ls.dest + done, tmp, chunk))
                    break;
                  done += chunk;
                }
              }
              static std::atomic<uint32_t> s_reforce{0};
              const uint32_t rn = s_reforce.fetch_add(1) + 1;
              if (rn <= 32 || (rn % 50) == 0)
                MCLA_LOG_WARN(
                    "INFLATE-REFORCE #{} st={:08X} path='{}' sbuf={:08X} "
                    "pos={:08X} off={:08X} give={} head={:08X} dest={:08X} "
                    "pkg={:08X} outPtr={:08X} wasMagic={:08X} "
                    "wasInPtr={:08X} wasIn={} wasConsumed={}",
                    rn, st, ls.path, ls.sbuf, ls.pos, srcOff, give, shead,
                    ls.dest, ls.srcPkg, outPtr, wasMagic, wasInPtr, wasIn,
                    wasConsumed);
              served = true;
            }
          }
        }
      }

      if (!served && IsJob2UiDest(outPtr) &&
          (badMagic || inLeft == 0 || magic == 0u))
        (void)MclaForceServePkgForDest(outPtr, st, false);

      if (!served && stackPkgHead && outPtr != 0 &&
          outPtr != 0xCDCDCDCDu && !IsJob2UiDest(outPtr)) {

        served = MclaForceServePkgForDest(outPtr, st, false);
        if (served) {
          (void)mem.ReadU32BE(st + 0, &inLeft);
          (void)mem.ReadU32BE(st + 4, &inPtr);
          (void)mem.ReadU32BE(st + 8, &consumed);
          if (inLeft >= 4 && inPtr)
            (void)mem.ReadU32BE(inPtr, &magic);
          MCLA_LOG_WARN("W28-STACKHEAD-SERVE dest={:08X} st={:08X} "
                        "inPtr={:08X} inLeft={} magic={:08X}",
                        outPtr, st, inPtr, inLeft, magic);
        }
      }
    }
  }

  if (outPtr >= 0xB7000000u && outPtr < 0xB8000000u) {
    static std::atomic<uint32_t> s_outPtrCensus{0};
    const uint32_t oc = s_outPtrCensus.fetch_add(1) + 1;
    if (oc <= 64 || (oc % 200) == 0)
      MCLA_LOG_WARN("INFLATE-OUTPTR #{} outPtr={:08X} outLeft={} produced={} "
                    "inLeft={} consumed={} magic={:08X}",
                    oc, outPtr, outLeft, produced, inLeft, consumed, magic);

    if (outPtr == 0xB7B41000u) {
      uint32_t h = 0;
      (void)mem.ReadU32BE(outPtr, &h);
      uint32_t fill[8] = {0};
      for (int k = 0; k < 8; ++k)
        (void)mem.ReadU32BE(outPtr + static_cast<uint32_t>(k * 4), &fill[k]);
      const bool fillPattern = MclaRepeatedRscFill(fill);
      static std::atomic<uint32_t> s_w30PostFill{0};
      if (MclaHeadIsResourceImage(h) || MclaHeadIsPlaceVt(h)) {
        const uint32_t pn = s_w30PostFill.fetch_add(1) + 1;
        if (fillPattern)
          MCLA_LOG_WARN("W30-POSTFILL-SKIP-POISON #{} dest={:08X} head={:08X} "
                        "{:08X} {:08X} {:08X} - 16-byte fill pattern, no synthetic place",
                        pn, outPtr, fill[0], fill[1], fill[2], fill[3]);
        if (pn <= 6) {
          MCLA_LOG_WARN("W30-POSTFILL #{} dest={:08X} head={:08X} â€” guest "
                        "fill/place live; host must not FEX/J2-DIST",
                        pn, outPtr, h);
          if (MclaHeadIsResourceImage(h) && !fillPattern) {
            if (auto *placeF =
                    mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
              static uint32_t s_w30FillCtx = 0;
              if (s_w30FillCtx == 0)
                s_w30FillCtx = mem.Alloc(64, 16);
              if (s_w30FillCtx) {
                MclaCompleteRscRebaseBeforePlace(outPtr);
                MclaArmRebaseCtx(s_w30FillCtx);
                PPCContext pF{};
                pF.r1 = ctx.r1;
                pF.r13 = ctx.r13;
                pF.r3.u64 = outPtr;
                pF.r4.u64 = s_w30FillCtx;
                MCLA_LOG_WARN("W30-POSTFILL-PLACE #{} obj={:08X} head={:08X}",
                              pn, outPtr, h);
                placeF(pF, mcla::kernel::g_memory.base);
              }
            }
          }
          uint32_t vtF = 0;
          (void)mem.ReadU32BE(outPtr, &vtF);
          if (MclaHeadIsPlaceVt(vtF))
            (void)MclaW30BindPstreamChildren(mem, outPtr, 0);

          if (pn <= 6)
            MclaW31CensusBindPlace(mem, 0);
        }
      }
    }

    if (outPtr == 0xB7B61000u || outPtr == 0xB7B71000u ||
        outPtr == 0xB79B1000u) {
      uint32_t h = 0;
      (void)mem.ReadU32BE(outPtr, &h);
      const bool live =
          h != 0xCDCDCDCDu && h != 0 && h != 0xFFFFFFFFu;
      if (live && g_mclaRebaseCount > 0 &&
          g_placeDeferred.load() < 4) {
        uint32_t vt = 0, arr = 0, arr0 = 0;
        uint16_t cnt = 0;
        (void)mem.ReadU32BE(g_placeObj + 0, &vt);
        (void)mem.ReadU32BE(g_placeObj + 12, &arr);
        (void)mem.ReadU16BE(g_placeObj + 16, &cnt);
        if (arr && arr != 0xCDCDCDCDu && arr != 0xFFFFFFFFu)
          (void)mem.ReadU32BE(arr, &arr0);
        const bool arrLive =
            arr0 != 0xCDCDCDCDu && arr0 != 0 && arr0 != 0xFFFFFFFFu;
        MCLA_LOG_WARN("PLACE-DEFERRED-CHECK #{} outPtr={:08X} head={:08X} "
                      "objVt={:08X} arr={:08X} [arr]={:08X} cnt={} "
                      "arrLive={} nmap={}",
                      oc, outPtr, h, vt, arr, arr0, cnt, arrLive ? 1 : 0,
                      g_mclaRebaseCount);
        if (arrLive) {
          auto *place =
              mcla::kernel::g_memory.FindFunction(0x825EF100u);
          if (place) {
            static uint32_t s_dRebaseCtx = 0;
            if (s_dRebaseCtx == 0)
              s_dRebaseCtx = mem.Alloc(64, 16);
            if (s_dRebaseCtx) {

              MclaCompleteRscRebaseBeforePlace(g_placeObj);

              MclaArmRebaseCtx(s_dRebaseCtx);
              PPCContext pctx;
              pctx.r1 = ctx.r1;
              pctx.r13 = ctx.r13;
              pctx.fpscr = ctx.fpscr;
              pctx.r3.u64 = g_placeObj;
              pctx.r4.u64 = s_dRebaseCtx;
              const uint32_t attempt =
                  g_placeDeferred.fetch_add(1) + 1;
              MCLA_LOG_WARN("RSC-PLACE-DEFERRED #{} obj={:08X} "
                            "rebaseCtx={:08X} hdr={:08X} arr={:08X}",
                            attempt, g_placeObj, s_dRebaseCtx, vt, arr);
              place(pctx, mcla::kernel::g_memory.base);
              uint32_t vt2 = 0, arr2 = 0;
              uint16_t cnt2 = 0;
              (void)mem.ReadU32BE(g_placeObj + 0, &vt2);
              (void)mem.ReadU32BE(g_placeObj + 12, &arr2);
              (void)mem.ReadU16BE(g_placeObj + 16, &cnt2);
              MCLA_LOG_WARN("RSC-PLACE-DEFERRED-DONE #{} vt={:08X} arr={:08X} "
                            "cnt={} (want 8208xxxx)",
                            attempt, vt2, arr2, cnt2);
              if ((vt2 & 0xFFFF0000u) == 0x82080000u) {
                g_placeDeferred.store(100);

                (void)MclaW30BindPstreamChildren(mem, g_placeObj, 0);
              }
            }
          }
        }
      }
    }


    if (inLeft > 0 && inLeft < 256 && outLeft > 0 && produced > 0) {
      static std::mutex s_unstuckMtx;
      static std::unordered_map<uint32_t, uint32_t> s_unstuck;
      uint32_t &uc = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_unstuckMtx);
        return s_unstuck[st];
      }();
      uc++;
      if (uc >= 16) {
        MCLA_LOG_WARN("INFLATE-UNSTUCK #{} outPtr={:08X} inLeft={} "
                      "produced={} consumed={} outLeft={} slotcov={} â€” zero "
                      "outLeft",
                      uc, outPtr, inLeft, produced, consumed, outLeft,
                      MclaUiXsfSlotCov(outPtr));
        (void)mem.WriteU32BE(st + 0, 0);
        (void)mem.WriteU32BE(st + 16, 0);
        uc = 0;
        return;
      }
    }

    if (kF434BreakNoProgressSpin && inLeft > 0 && inLeft < 256 && outLeft > 0 &&
        produced == 0) {
      static std::mutex s_f434Mtx;
      static std::unordered_map<uint64_t, uint32_t> s_f434;
      const uint64_t key =
          (static_cast<uint64_t>(st) << 32) | consumed;
      uint32_t &fc = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_f434Mtx);
        return s_f434[key];
      }();
      fc++;
      if (fc >= 64) {
        MCLA_LOG_WARN("F434-SPIN-BREAK #{} st={:08X} outPtr={:08X} inLeft={} outLeft={} "
                      "consumed={} magic={:08X} â€” zero inLeft/outLeft (frozen, produced=0)",
                      fc, st, outPtr, inLeft, outLeft, consumed, magic);
        (void)mem.WriteU32BE(st + 0, 0);
        (void)mem.WriteU32BE(st + 16, 0);
        fc = 0;
        return;
      }
    }
  }

  {
    static std::mutex s_j2cMtx;
    static std::unordered_map<uint32_t, uint32_t> s_j2cSpin;
    static std::unordered_map<uint32_t, uint32_t> s_j2cProd;
    static std::unordered_map<uint32_t, uint32_t> s_j2cOl;
    const bool j2cDest = IsJob2UiDest(outPtr);
    const bool j2cAnyB7 =
        outPtr >= 0xB7000000u && outPtr < 0xB8000000u && outLeft > 0 &&
        produced > 0 && magic != kXCompressMagic && magic != 0x05435352u;
    if (j2cDest && j2cAnyB7) {
      uint32_t &j2spin = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_j2cMtx);
        return s_j2cSpin[outPtr];
      }();
      uint32_t &j2prod = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_j2cMtx);
        return s_j2cProd[outPtr];
      }();
      uint32_t &j2ol = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_j2cMtx);
        return s_j2cOl[outPtr];
      }();
      const bool progressed =
          (produced > j2prod) || (outLeft < j2ol && j2ol != 0);
      if (progressed) {
        j2spin = 0;
        j2prod = produced;
        j2ol = outLeft;
      } else {
        j2spin++;
        j2prod = produced;
        j2ol = outLeft;
      }
      uint32_t j2h0 = 0;
      (void)mem.ReadU32BE(outPtr, &j2h0);
      const bool j2poison =
          (j2h0 == 0xCDCDCDCDu || j2h0 == 0 || j2h0 == 0xFFFFFFFFu);
      if (j2spin >= 4 || (j2spin == 0 && j2poison))
        MCLA_LOG_WARN(
            "INFLATE-J2-CONT #{} dest={:08X} magic={:08X} produced={} "
            "outLeft={} inLeft={} consumed={} head={:08X} poison={} prog={}",
            j2spin, outPtr, magic, produced, outLeft, inLeft, consumed, j2h0,
            j2poison ? 1 : 0, progressed ? 1 : 0);

      if (!progressed && j2poison && j2spin <= 4 &&
          magic != 0x0FF512EFu) {
        uint32_t sharedWalk = 0;
        {
          std::lock_guard<std::mutex> wl(g_job2SharedMtx);
          sharedWalk = g_job2SharedWalk;
        }
        MclaLastServe ls0;
        if (MclaFindLastServe(0, outPtr, &ls0) && ls0.sbuf &&
            ls0.size > ls0.pos) {
          uint32_t mh = 0;
          (void)mem.ReadU32BE(ls0.sbuf + ls0.pos, &mh);
          const bool isPkgHead =
              (mh == 0x05435352u || mh == 0x0FF512EFu);

          if (isPkgHead && sharedWalk > 0x8000u) {
            MCLA_LOG_WARN(
                "INFLATE-J2-WIN-SKIPHEAD #{} dest={:08X} head={:08X} "
                "sharedWalk={:08X} (continuation dest â€” no pkg-head re-serve)",
                j2spin, outPtr, mh, sharedWalk);
          } else if (isPkgHead || mh != 0) {
            const uint32_t give0 = (ls0.size - ls0.pos > 0x8000u)
                                       ? 0x8000u
                                       : (ls0.size - ls0.pos);
            (void)mem.WriteU32BE(st + 0, give0);
            (void)(t_tempSrc = "L16375", mem.WriteU32BE(st + 4, ls0.sbuf + ls0.pos));
            (void)mem.WriteU32BE(st + 8, isPkgHead ? 0u : 1u);
            (void)mem.WriteU32BE(st + 20, outPtr);
            (void)mem.WriteU32BE(st + 16, MclaDestCapFromPstream(outPtr));
            (void)mem.WriteU32BE(st + 24, 0);
            j2spin = 0;
            MCLA_LOG_WARN(
                "INFLATE-J2-WIN #{} dest={:08X} sbuf={:08X} give={} "
                "head={:08X} (dest-keyed LastServe RSC5/XC)",
                j2spin, outPtr, ls0.sbuf + ls0.pos, give0, mh);
            return;
          }
        }

        if (sharedWalk > 0) {
          const uint32_t baseOff = AssignPackageForDest(outPtr);
          std::vector<uint8_t> pkgWin;
          if (MclaLoadPkgWindow(baseOff, sharedWalk, 0x8000u, pkgWin) &&
              pkgWin.size() >= 16) {
            const uint32_t chead = MclaBE(pkgWin.data());
            const bool contDecodable =
                (chead == 0x05435352u || chead == 0x0FF512EFu);
            if (contDecodable) {
              static std::mutex s_j2bMtx;
              static std::unordered_map<uint32_t, uint32_t> s_j2cBounce;
              uint32_t bounce = 0;
              {
                std::lock_guard<std::mutex> bl(s_j2bMtx);
                bounce = s_j2cBounce[outPtr];
                if (bounce == 0) {
                  bounce = mem.Alloc(0x8000, 16);
                  s_j2cBounce[outPtr] = bounce;
                }
              }
              if (bounce &&
                  mem.WriteBytes(bounce, pkgWin.data(),
                                 static_cast<uint32_t>(pkgWin.size()))) {
                const uint32_t give0 = static_cast<uint32_t>(pkgWin.size());
                const uint32_t destCap = MclaDestCapFromPstream(outPtr);
                (void)mem.WriteU32BE(st + 0, give0);
                (void)(t_tempSrc = "L16420", mem.WriteU32BE(st + 4, bounce));
                (void)mem.WriteU32BE(st + 8, 0);
                (void)mem.WriteU32BE(st + 20, outPtr);
                (void)mem.WriteU32BE(st + 16, destCap);
                (void)mem.WriteU32BE(st + 24, 0);
                MclaLastServe ls;
                ls.sbuf = bounce;
                ls.pos = 0;
                ls.size = give0;
                ls.stCand = st;
                ls.dest = outPtr;
                ls.want = give0;
                ls.srcPkg = baseOff;
                ls.path = "j2-win-cont";
                ls.head = chead;
                MclaRecordLastServe(ls);
                {
                  std::lock_guard<std::mutex> wl2(g_job2SharedMtx);
                  g_job2SharedWalk = sharedWalk + give0;
                }
                j2spin = 0;
                MCLA_LOG_WARN(
                    "INFLATE-J2-WIN-CONT #{} dest={:08X} bounce={:08X} "
                    "walk={:08X} head={:08X} give={} destCap={}",
                    j2spin, outPtr, bounce, sharedWalk, chead, give0,
                    destCap);
                return;
              }
            } else {
              MCLA_LOG_WARN("INFLATE-J2-WIN-CONT-SKIP #{} dest={:08X} "
                            "walk={:08X} head={:08X} (not RSC5/XC â€” "
                            "fall back to pkg-head / drain)",
                            j2spin, outPtr, sharedWalk, chead);
            }
          }
        }

        const uint32_t baseOff = AssignPackageForDest(outPtr);
        std::vector<uint8_t> pkgWin;
        if (MclaLoadPkgWindow(baseOff, 0, 0x8000u, pkgWin) &&
            pkgWin.size() >= 16) {
          const uint32_t head = MclaBE(pkgWin.data());
          if (head == 0x05435352u || head == 0x0FF512EFu) {
            static std::mutex s_j2bMtx;
            static std::unordered_map<uint32_t, uint32_t> s_j2cBounce;
            uint32_t bounce = 0;
            {
              std::lock_guard<std::mutex> bl(s_j2bMtx);
              bounce = s_j2cBounce[outPtr];
              if (bounce == 0) {
                bounce = mem.Alloc(0x8000, 16);
                s_j2cBounce[outPtr] = bounce;
              }
            }
            if (bounce &&
                mem.WriteBytes(bounce, pkgWin.data(),
                               static_cast<uint32_t>(pkgWin.size()))) {
              const uint32_t give0 = static_cast<uint32_t>(pkgWin.size());
              const uint32_t destCap = MclaDestCapFromPstream(outPtr);
              (void)mem.WriteU32BE(st + 0, give0);
              (void)(t_tempSrc = "L16481", mem.WriteU32BE(st + 4, bounce));
              (void)mem.WriteU32BE(st + 8, 0);
              (void)mem.WriteU32BE(st + 20, outPtr);
              (void)mem.WriteU32BE(st + 16, destCap);
              (void)mem.WriteU32BE(st + 24, 0);
              MclaLastServe ls;
              ls.sbuf = bounce;
              ls.pos = 0;
              ls.size = give0;
              ls.stCand = st;
              ls.dest = outPtr;
              ls.want = give0;
              ls.srcPkg = baseOff;
              ls.path = "j2-win-rsc5";
              ls.head = head;
              MclaRecordLastServe(ls);
              j2spin = 0;
              MCLA_LOG_WARN(
                  "INFLATE-J2-WIN #{} dest={:08X} bounce={:08X} "
                  "pkg={:08X} head={:08X} give={} destCap={} "
                  "(RSC5 package-head window for poison dest)",
                  j2spin, outPtr, bounce, baseOff, head, give0, destCap);
              return;
            }
          }
        }
      }

      constexpr uint32_t kJ2ContDrainCap = 8u;
      if (!progressed && j2spin >= kJ2ContDrainCap) {
        MCLA_LOG_WARN(
            "INFLATE-J2-DRAIN #{} dest={:08X} magic={:08X} produced={} "
            "outLeft={} inLeft={} consumed={} head={:08X} â€” zero outLeft "
            "(caller loop key)",
            j2spin, outPtr, magic, produced, outLeft, inLeft, consumed, j2h0);
        (void)mem.WriteU32BE(st + 0, 0);
        (void)mem.WriteU32BE(st + 16, 0);
        j2spin = 0;
        return;
      }

      if (!progressed && j2spin > 0)
        return;
    }

    else if (j2cAnyB7 && outPtr >= 0xB7000000u &&
             !(kUiXsfChunkFeed && MclaUiXsfChunkOpen(st, outPtr))) {
      static std::mutex s_b7cMtx;
      static std::unordered_map<uint32_t, uint32_t> s_b7cSpin;
      static std::unordered_map<uint32_t, uint32_t> s_b7cProd;
      static std::unordered_map<uint32_t, uint32_t> s_b7cOl;
      uint32_t &b7spin = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_b7cMtx);
        return s_b7cSpin[outPtr];
      }();
      uint32_t &b7prod = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_b7cMtx);
        return s_b7cProd[outPtr];
      }();
      uint32_t &b7ol = [&]() -> uint32_t & {
        std::lock_guard<std::mutex> lk(s_b7cMtx);
        return s_b7cOl[outPtr];
      }();
      const bool progressed =
          (produced > b7prod) || (outLeft < b7ol && b7ol != 0);
      if (progressed) {
        b7spin = 0;
        b7prod = produced;
        b7ol = outLeft;
      } else {
        b7spin++;
        b7prod = produced;
        b7ol = outLeft;
      }
      if (!progressed && b7spin >= 12) {
        MCLA_LOG_WARN(
            "INFLATE-J2-DRAIN-B7 #{} dest={:08X} magic={:08X} produced={} "
            "outLeft={} consumed={} slotcov={} â€” zero outLeft (backup)",
            b7spin, outPtr, magic, produced, outLeft, consumed,
            MclaUiXsfSlotCov(outPtr));
        (void)mem.WriteU32BE(st + 0, 0);
        (void)mem.WriteU32BE(st + 16, 0);
        b7spin = 0;
        return;
      }
      if (!progressed && b7spin > 0)
        return;
    }
  }

  if (inLeft == 0 && xcLeftover == 0) {


    static std::mutex s_emptyMtx;
    static std::unordered_map<uint32_t, uint32_t> s_emptyRetries;
    const bool fresh = (consumed == 0 || consumed == 0xFFFFFFF4u) &&
                       produced == 0;
    uint32_t &retries = [&]() -> uint32_t & {
      std::lock_guard<std::mutex> lk(s_emptyMtx);
      return s_emptyRetries[st];
    }();

    const bool needArrData =
        (outPtr == 0xB7B61000u || outPtr == 0xB7B71000u ||
         outPtr == 0xB79B1000u);

    const bool uiXsfStream = kUiXsfChunkFeed && MclaUiXsfChunkOpen(st, outPtr);
    const uint32_t maxEmptyRetries =
        (needArrData || uiXsfStream)
            ? 400u
            : ((produced > 0) ? 24u : 200u);
    if (inPtr != 0 && outPtr != 0 && outLeft != 0 &&
        retries < maxEmptyRetries) {
      retries++;

      const bool hsThisRetry =
          needArrData ? (retries == 3 || (retries > 3 && (retries % 8) == 0))
                      : (retries == 3 || uiXsfStream);
      if (hsThisRetry) {
        static std::mutex s_hsMtx;
        static uint32_t s_hsBuf = 0;

        std::lock_guard<std::mutex> hlk(s_hsMtx);

        uint32_t baseOff = AssignPackageForDest(outPtr);
        uint32_t walkPos = 0;
        uint32_t readOff = baseOff;
        {
          std::lock_guard<std::mutex> wl(g_destPkgMtx);
          walkPos = g_destPkgWalk[outPtr];
          readOff = baseOff + walkPos;
        }

        uint32_t frLen = 0;
        bool headServe = false;
        const uint32_t sPkg =
            kUiXsfChunkFeed ? MclaUiXsfStreamPkg(st, outPtr) : 0u;

        if (kF406SkipFabricatedServe && sPkg == 0u) {
          static std::atomic<uint32_t> s_406{0};
          const uint32_t k406 = s_406.fetch_add(1) + 1;
          if (k406 <= 16 || (k406 % 256) == 0)
            MCLA_LOG_WARN("F406-SERVE-SKIP #{} st={:08X} outPtr={:08X} outLeft={} "
                          "guessPkg={:08X} lr={:08X} tid={}",
                          k406, st, outPtr, outLeft, baseOff,
                          static_cast<uint32_t>(ctx.lr), GetCurrentThreadId());
          return;
        }
        if (sPkg != 0) {
          uint32_t sWalk = 0;
          {
            std::lock_guard<std::mutex> lk(g_uiXsfStreamMtx);
            sWalk = g_uiXsfStreamWalk[st];
          }
          baseOff = sPkg;
          if (sWalk > walkPos)
            walkPos = sWalk;
          readOff = baseOff + walkPos;


          std::lock_guard<std::mutex> wl(g_destPkgMtx);
          g_destPkgOff[outPtr] = baseOff;
        }


        if (kUiXsfLocate && sPkg != 0u) {
          uint32_t lwalk = 0;
          {
            std::lock_guard<std::mutex> lk(g_uiXsfStreamMtx);
            lwalk = g_uiXsfStreamWalk[st];
          }
          MclaUiXsfLocateStream(st, sPkg, inPtr, inLeft, lwalk);
        }


        if (s_hsBuf == 0)

          s_hsBuf = mem.Alloc(0x8400, 16);
        const uint32_t hsBuf = s_hsBuf;
        if (hsBuf) {
          auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
          mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
          uint32_t winLen = frLen ? frLen : 0x8000u;
          std::vector<uint8_t> tmp(winLen);
          uint64_t got = 0;
          bool ok = vfs.OpenFile("xarchive_cache.rpf", fh);
          if (ok) {
            ok = vfs.ReadFileAt(fh, readOff, tmp.data(), winLen, got);
            vfs.CloseFile(fh);
          }
          if (ok && got > 16) {
            const uint32_t be =
                (uint32_t(tmp[0]) << 24) | (uint32_t(tmp[1]) << 16) |
                (uint32_t(tmp[2]) << 8) | uint32_t(tmp[3]);
            constexpr uint32_t kRsc5 = 0x05435352u;
            constexpr uint32_t kXCompress = 0x0FF512EFu;
            const bool isPkgHead = (be == kRsc5 || be == kXCompress);

            MclaUiXsfCompareGuestCopy(n, baseOff, walkPos, tmp.data(),
                                      static_cast<uint32_t>(got));
            const uint32_t pkgSz = sPkg ? MclaUiXsfWalkCeil(baseOff)
                                        : PackageSizeAt(baseOff);

            if (!isPkgHead && walkPos == 0) {
              MCLA_LOG_WARN("INFLATE-HOSTSERVE-PEND-STOP #{} off={:08X} "
                            "headBE={:08X} outPtr={:08X} (pkg head not RSC5/XC)",
                            n, readOff, be, outPtr);
              return;
            }
            if (walkPos + 0x8000 > pkgSz + 0x8000u) {
              MCLA_LOG_WARN("INFLATE-HOSTSERVE-PEND-CAP #{} off={:08X} "
                            "walk={:08X} pkgSz={:08X} outPtr={:08X}",
                            n, readOff, walkPos, pkgSz, outPtr);
              return;
            }
            static std::mutex s_contMtx;
            static std::unordered_map<uint32_t, uint32_t> s_contPerDest;
            uint32_t serves = 0;
            {
              std::lock_guard<std::mutex> clk(s_contMtx);
              serves = s_contPerDest[outPtr];
              const uint32_t contCap =
                  (pkgSz + 0x7FFFu) / 0x8000u;
              if (walkPos > 0 && serves >= contCap) {
                MCLA_LOG_WARN("INFLATE-HOSTSERVE-PEND-DONE #{} outPtr="
                              "{:08X} (served {} windows, pkgCap={})",
                              n, outPtr, serves, contCap);
                return;
              }
              s_contPerDest[outPtr] = serves + 1;
            }
            MCLA_LOG_WARN("INFLATE-HOSTSERVE-PEND #{} off={:08X} got={} "
                          "headBE={:08X} buf={:08X} outPtr={:08X} outLeft={} "
                          "(pkg={:08X} walk={:08X} pkgSz={:08X} serve={} "
                          "frame={} whole={})",
                          n, readOff, got, be, hsBuf, outPtr, outLeft,
                          baseOff, walkPos, pkgSz, serves + 1,
                          frLen != 0u ? 1 : 0, 0u);
            (void)mem.WriteBytes(hsBuf, tmp.data(),
                                 static_cast<uint32_t>(got));
            (void)mem.WriteU32BE(st + 0, static_cast<uint32_t>(got));
            (void)(t_tempSrc = "L16997", mem.WriteU32BE(st + 4, hsBuf));

            if (headServe)
              (void)mem.WriteU32BE(st + 8, 0u);
            if (kUiXsfSetExpected && sPkg != 0u) {

              const uint32_t unc = MclaUiXsfUnc(sPkg);
              if (unc)
                (void)mem.WriteU32BE(st + 12, unc);
            }
            if (!isPkgHead) {
              uint32_t consumedNow = 0;
              (void)mem.ReadU32BE(st + 8, &consumedNow);
              if (consumedNow == 0)
                (void)mem.WriteU32BE(st + 8, 1);
            }
            {
              std::lock_guard<std::mutex> wl(g_destPkgMtx);

              g_destPkgWalk[outPtr] =
                  sPkg ? (readOff - baseOff + got) : (walkPos + 0x8000);
            }
            if (sPkg != 0) {
              std::lock_guard<std::mutex> lk(g_uiXsfStreamMtx);
              const uint32_t nw = readOff - baseOff + got;
              if (nw > g_uiXsfStreamWalk[st])
                g_uiXsfStreamWalk[st] = nw;
            }
            retries = 0;
            return;
          }
          MCLA_LOG_WARN("INFLATE-HOSTSERVE-PEND-FAIL #{} ok={} got={}", n,
                        ok, got);
        }
      }
      if (retries == 1) {
        uint32_t credits = 0;
        (void)mem.ReadU32BE(0x827D74E0u, &credits);

        static std::atomic<uint32_t> s_btCount{0};
        if (s_btCount.fetch_add(1) < 2) {
          SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
          static std::once_flag symOnce;
          std::call_once(symOnce, []() {
            SymInitialize(GetCurrentProcess(), nullptr, TRUE);
          });
          void *frames[14] = {};
          const USHORT nCap = CaptureStackBackTrace(0, 14, frames, nullptr);
          for (USHORT fi2 = 0; fi2 < nCap; ++fi2) {
            alignas(8) char scratch[sizeof(SYMBOL_INFO) + 128];
            SYMBOL_INFO *si = (SYMBOL_INFO *)scratch;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 127;
            DWORD64 disp = 0;
            char nameBuf[160];
            const char *name = "???";
            if (SymFromAddr(GetCurrentProcess(), (DWORD64)frames[fi2], &disp,
                            si)) {
              snprintf(nameBuf, sizeof(nameBuf), "%s+0x%llx", si->Name,
                       (unsigned long long)disp);
              name = nameBuf;
            }
            MCLA_LOG_WARN("BT[{}] frame {:02d} {} {}", n, fi2,
                          (void *)frames[fi2], name);
          }
        }

        uint32_t inPtr = 0;
        mem.ReadU32BE(st + 4, &inPtr);
        char chain[120] = {0};
        size_t off = 0;
        uint32_t sp = ctx.r1.u32;
        for (int f = 0; f < 4 && sp != 0 && off + 12 < sizeof(chain); ++f) {
          uint32_t back = 0, lr2 = 0;
          if (!mem.ReadU32BE(sp, &back) || back == 0 || back <= sp) break;
          mem.ReadU32BE(back - 8, &lr2);
          off += static_cast<size_t>(snprintf(chain + off, sizeof(chain) - off,
                                              " f%d=%08X", f, lr2));
          sp = back;
        }
        MCLA_LOG_WARN(
            "INFLATE-PENDING #{} | st={:08X} inPtr={:08X} produced={} "
            "outPtr={:08X} outLeft={} credits={:08X} | lr={:08X} r1={:08X} "
            "hostTid={:08X} | chain='{}'",
            n, st, inPtr, produced, outPtr, outLeft, credits,
            static_cast<uint32_t>(ctx.lr), ctx.r1.u32, GetCurrentThreadId(),
            chain);

        {
          uint32_t inner = 0;

          uint32_t wrapper = 0;
          mem.ReadU32BE(0xA0121560u + 8, &wrapper);
          if (wrapper != 0 && wrapper != 0xCDCDCDCDu)
            mem.ReadU32BE(wrapper + 32, &inner);
          if (inner == 0) inner = 0xA0083660u;
          if (inner >= 0xA0000000u && inner != 0xCDCDCDCDu) {
            for (int slot = 0; slot < 3; ++slot) {
              uint32_t sBase = inner + 296u + slot * 40u;
              uint32_t w[9] = {0};
              for (int wi = 0; wi < 9; ++wi)
                mem.ReadU32BE(sBase + wi * 4u, &w[wi]);
              MCLA_LOG_WARN("PAGESLOT[{}] @ {:08X} = [{:08X} {:08X} {:08X} "
                            "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                            slot, sBase, w[0], w[1], w[2], w[3], w[4], w[5],
                            w[6], w[7], w[8]);
            }
            uint32_t i48 = 0, i296 = 0;
            mem.ReadU32BE(inner + 48, &i48);
            mem.ReadU32BE(inner + 296, &i296);
            MCLA_LOG_WARN("INNER {:08X}: [48]={:08X} [296]={:08X}", inner,
                          i48, i296);
          }
        }

        uint32_t jcount = 0, jentries = 0;
        mem.ReadU32BE(0x8283D1A8u, &jcount);
        mem.ReadU32BE(0x8283D1C4u, &jentries);
        if (jentries != 0 && jcount != 0) {
          for (uint32_t ji = 0; ji < 8 && ji < jcount; ++ji) {
            uint32_t eBase = jentries + ji * 28u;
            uint32_t key = 0, obj = 0, busy = 0, vt = 0, rd = 0;
            mem.ReadU32BE(eBase + 0, &key);
            mem.ReadU32BE(eBase + 8, &obj);
            mem.ReadU32BE(eBase + 12, &busy);
            if (obj != 0 && obj != 0xCDCDCDCDu) {
              mem.ReadU32BE(obj, &vt);
              if (vt != 0) mem.ReadU32BE(vt + 28, &rd);

              uint32_t f[12] = {0}, jf[3] = {0};
              for (int fi = 0; fi < 12; ++fi)
                mem.ReadU32BE(obj + 4u * fi, &f[fi]);
              mem.ReadU32BE(eBase + 16, &jf[0]);
              mem.ReadU32BE(eBase + 20, &jf[1]);
              mem.ReadU32BE(eBase + 24, &jf[2]);
              MCLA_LOG_WARN("JOIN[{}] key={:08X} obj={:08X} vt={:08X} "
                            "rd={:08X} objf=[{:08X} {:08X} {:08X} {:08X} "
                            "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                            "{:08X} {:08X}] joinf=[{:08X} {:08X} {:08X}]",
                            ji, key, obj, vt, rd, f[0], f[1], f[2], f[3],
                            f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11],
                            jf[0], jf[1], jf[2]);
              continue;
            }
            MCLA_LOG_WARN("JOIN[{}] @ {:08X} key={:08X} obj={:08X} "
                          "busy={:08X} vt={:08X} readFn={:08X}",
                          ji, eBase, key, obj, busy, vt, rd);
          }
        }
      }
      return;
    }
    retries = 0;

    {
      uint32_t outPtrChk = 0, h0 = 0;
      (void)mem.ReadU32BE(st + 20, &outPtrChk);
      if (outPtrChk)
        (void)mem.ReadU32BE(outPtrChk, &h0);
      const bool needAlive =
          (outPtrChk == 0xB7B61000u || outPtrChk == 0xB7B71000u ||
           outPtrChk == 0xB79B1000u) &&
          outLeft != 0 && h0 == 0xCDCDCDCDu;
      if (needAlive) {
        static std::mutex s_kaMtx;
        static std::unordered_map<uint32_t, uint32_t> s_keepAlive;
        uint32_t &ka = [&]() -> uint32_t & {
          std::lock_guard<std::mutex> lk(s_kaMtx);
          return s_keepAlive[outPtrChk];
        }();
        ka++;
        if (ka <= 80) {
          MCLA_LOG_WARN("INFLATE-EMPTY-KEEP #{} st={:08X} outPtr={:08X} "
                        "outLeft={} produced={} head={:08X} (need-data dest "
                        "still poison â€” not marking stream complete)",
                        ka, st, outPtrChk, outLeft, produced, h0);
          return;
        }
        MCLA_LOG_WARN("INFLATE-EMPTY-KEEP-GIVEUP #{} outPtr={:08X} "
                      "(hard cap â€” falling through to bail)",
                      ka, outPtrChk);
      }
    }
    const uint32_t e = s_h5E10empty.fetch_add(1) + 1;
    if (e <= 16) {
      uint32_t outPtr2 = 0, produced2 = 0, h0 = 0, h1 = 0, h2 = 0, h3 = 0;
      (void)mem.ReadU32BE(st + 20, &outPtr2);
      (void)mem.ReadU32BE(st + 24, &produced2);
      if (outPtr2 != 0) {
        (void)mem.ReadU32BE(outPtr2 + 0, &h0);
        (void)mem.ReadU32BE(outPtr2 + 4, &h1);
        (void)mem.ReadU32BE(outPtr2 + 8, &h2);
        (void)mem.ReadU32BE(outPtr2 + 12, &h3);
      }
      MCLA_LOG_WARN("INFLATE-EMPTY #{} st={:08X} consumed={} produced={} "
                    "outPtr={:08X} head=[{:08X} {:08X} {:08X} {:08X}] "
                    "(bail, clear outLeft -- caller loop key)",
                    e, st, consumed, produced2, outPtr2, h0, h1, h2, h3);
    } else if ((e % 1000) == 0) {
      MCLA_LOG_WARN("INFLATE-EMPTY #{} st={:08X} consumed={} (bail)", e, st,
                    consumed);
    }

    (void)mem.WriteU32BE(st + 0, 0);
    (void)mem.WriteU32BE(st + 8, 0);
    (void)mem.WriteU32BE(st + 12, 0);
    (void)mem.WriteU32BE(st + 16, 0);
    return;
  }

  static std::atomic<uint64_t> s_inflateRows{0};
  const bool inflRow = (n <= kCadHead) || ((n % kInflateStride) == 0);
  const bool inflSummary = ((n & (n - 1)) == 0);
  if (inflRow) {
    s_inflateRows.fetch_add(1, std::memory_order_relaxed);

    char chain[160] = {0};
    size_t off = 0;
    uint32_t sp = ctx.r1.u32;
    for (int f = 0; f < 6 && sp != 0 && off + 12 < sizeof(chain); ++f) {
      uint32_t back = 0, lr = 0;
      if (!mem.ReadU32BE(sp, &back) || back == 0 || back <= sp) break;
      if (!mem.ReadU32BE(back - 8, &lr)) break;
      off += static_cast<size_t>(
          snprintf(chain + off, sizeof(chain) - off, " f%d=%08X", f, lr));
      sp = back;
    }
    MCLA_LOG_INFO("INFLATE #{} st={:08X} in={} out={} consumed={} magic={:08X} "
                  "lr={:08X} r1={:08X} tid={:08X} chain[{}]",
                  n, st, inLeft, outLeft, consumed, magic,
                  static_cast<uint32_t>(ctx.lr), ctx.r1.u32,
                  GetCurrentThreadId(), chain);
  }
  if (inflSummary)

    MCLA_LOG_INFO("INFLATE-SUMMARY total={} rows={} head={} stride={} "
                  "cadence=pow2 note=exact-s_h5E10-serial-early-return-skips",
                  n, s_inflateRows.load(std::memory_order_relaxed), kCadHead,
                  kInflateStride);

  if (outLeft > 16 && outLeft < (1u << 20)) {
    uint32_t prev = s_maxInflateOut.load();
    while (outLeft > prev && !s_maxInflateOut.compare_exchange_weak(prev, outLeft))
      {}
  }

  if (inLeft >= 0x10000000u) {
    static std::atomic<uint32_t> s_inCorrupt{0};
    static uint32_t s_hostInBuf = 0;
    static std::mutex s_hostInMtx;
    const uint32_t cn = s_inCorrupt.fetch_add(1) + 1;
    if (cn <= 32 || (cn % 200) == 0)
      MCLA_LOG_WARN("INFLATE-CORRUPT #{} in={:#x} (signed {}) inPtr={:08X} "
                    "out={} outPtr={:08X} consumed={} lr={:08X}",
                    cn, inLeft, static_cast<int32_t>(inLeft), inPtr, outLeft,
                    outPtr, consumed,
                    static_cast<uint32_t>(ctx.lr));

    std::lock_guard<std::mutex> lk(s_hostInMtx);
    if (s_hostInBuf == 0)
      s_hostInBuf = mem.Alloc(0x8000, 16);
    uint32_t fileOff = AssignPackageForDest(outPtr);
    uint32_t walkPos = 0;
    {
      std::lock_guard<std::mutex> wl(g_destPkgMtx);
      walkPos = g_destPkgWalk[outPtr];
    }
    const uint32_t readOff = fileOff + walkPos;

    if (s_hostInBuf != 0 && outPtr != 0 && outLeft != 0) {

      if (IsUiXsfPkg(fileOff)) {
        static uint32_t s_uiBig = 0;
        if (s_uiBig == 0)
          s_uiBig = mem.Alloc(0x200000, 16);
        const uint32_t cpsz = PackageSizeAt(fileOff);
        uint32_t want = cpsz ? cpsz : 0x8000u;
        if (want > 0x1FF000u)
          want = 0x1FF000u;
        auto &vfsu = mcla::vfs::RpfVirtualFileSystem::Instance();
        mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fhu;
        const bool uOpen = vfsu.OpenFile("xarchive_cache.rpf", fhu);
        uint64_t gotu = 0;
        std::vector<uint8_t> big(want);
        bool uServed = false;
        if (uOpen && s_uiBig)
          uServed = vfsu.ReadFileAt(fhu, fileOff, big.data(), want, gotu) &&
                    gotu >= 16 &&
                    mem.WriteBytes(s_uiBig, big.data(),
                                   static_cast<uint32_t>(gotu));
        if (uOpen)
          vfsu.CloseFile(fhu);
        if (uServed) {

          if (kPathBHostFullDecode && outPtr != 0 &&
              UiDecClassify(outPtr, fileOff) == kUiDecTry) {
            std::vector<uint8_t> dec;
            const int hpath = mcla_lzx::host_decode_ui_xsf(
                big.data(), static_cast<size_t>(gotu), dec, kXcWindowBits);
            const bool fits = hpath && !dec.empty() && dec.size() <= outLeft;
            if (fits) {
              const uint32_t wr = static_cast<uint32_t>(dec.size());
              const bool wrote = mem.WriteBytes(outPtr, dec.data(), wr);
              MCLA_LOG_WARN(
                  "PATHB-HOSTDECODE #{} off={:08X} path={} decoded={} "
                  "wrote={} dest={:08X} outLeft={} ok={}",
                  cn, fileOff, hpath, wr, wr, outPtr, outLeft, wrote);
              if (wrote) {
                {
                  std::lock_guard<std::mutex> lk(g_uiDecMtx);
                  g_uiDecDone[outPtr] = fileOff;
                }
                UiDecRecordExpect(outPtr, fileOff, dec.data(), dec.size());
                (void)mem.WriteU32BE(st + 0, 0);
                (void)mem.WriteU32BE(st + 8, static_cast<uint32_t>(gotu));
                (void)mem.WriteU32BE(st + 16, 0);
                {
                  std::lock_guard<std::mutex> wl(g_destPkgMtx);
                  g_destPkgWalk[outPtr] = static_cast<uint32_t>(gotu);
                }
                return;
              }
            } else {
              MCLA_LOG_WARN("PATHB-HOSTDECODE-FAIL #{} off={:08X} path={} "
                            "gotu={} decoded={} dest={:08X} room={} â†’ guest",
                            cn, fileOff, hpath, static_cast<uint32_t>(gotu),
                            dec.empty() ? 0u : static_cast<uint32_t>(dec.size()),
                            outPtr, outLeft);
              std::lock_guard<std::mutex> lk(g_uiDecMtx);
              g_uiDecSkip.insert(UiDecKey(outPtr, fileOff));
            }

          }

          (void)mem.WriteU32BE(st + 0, static_cast<uint32_t>(gotu));
          (void)(t_tempSrc = "L17446", mem.WriteU32BE(st + 4, s_uiBig));
          (void)mem.WriteU32BE(st + 8, 0);
          {
            std::lock_guard<std::mutex> wl(g_destPkgMtx);
            g_destPkgWalk[outPtr] = static_cast<uint32_t>(gotu);
          }
          MCLA_LOG_WARN("PATHB-UIFULL #{} off={:08X} pkgSz={:08X} served={} "
                        "dest={:08X} outLeft={}",
                        cn, fileOff, cpsz, static_cast<uint32_t>(gotu), outPtr,
                        outLeft);
          return;
        }

      }
      auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
      mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
      bool ok = vfs.OpenFile("xarchive_cache.rpf", fh);
      uint64_t got = 0;
      std::vector<uint8_t> tmp(0x8000);
      if (ok) {
        ok = vfs.ReadFileAt(fh, readOff, tmp.data(), 0x8000, got);
        vfs.CloseFile(fh);
      }
      if (ok && got >= 16) {
        const uint32_t be = (uint32_t(tmp[0]) << 24) | (uint32_t(tmp[1]) << 16) |
                            (uint32_t(tmp[2]) << 8) | uint32_t(tmp[3]);
        constexpr uint32_t kRsc5Head = 0x05435352u;
        constexpr uint32_t kXcHead = 0x0FF512EFu;
        const bool isPkgHead = (be == kRsc5Head || be == kXcHead);
        const uint32_t pkgSz = PackageSizeAt(fileOff);
        if (!isPkgHead && walkPos == 0) {
          if (cn <= 16 || (cn % 50) == 0)
            MCLA_LOG_WARN("INFLATE-HOSTSERVE-STOP #{} off={:08X} "
                          "headBE={:08X} outPtr={:08X} (pkg head not RSC5/XC)",
                          cn, readOff, be, outPtr);
          (void)mem.WriteU32BE(st + 0, 0);
          return;
        }
        if (walkPos + 0x8000 > pkgSz + 0x8000u) {
          if (cn <= 16 || (cn % 50) == 0)
            MCLA_LOG_WARN("INFLATE-HOSTSERVE-CAP #{} off={:08X} "
                          "walk={:08X} pkgSz={:08X} outPtr={:08X}",
                          cn, readOff, walkPos, pkgSz, outPtr);
          (void)mem.WriteU32BE(st + 0, 0);
          return;
        }
        if (cn <= 8 || (cn % 50) == 0)
          MCLA_LOG_WARN("INFLATE-HOSTSERVE #{} off={:08X} got={} "
                        "headBE={:08X} buf={:08X} outPtr={:08X} outLeft={} "
                        "pkg={:08X} walk={:08X}",
                        cn, readOff, got, be, s_hostInBuf, outPtr, outLeft,
                        fileOff, walkPos);
        (void)mem.WriteBytes(s_hostInBuf, tmp.data(),
                             static_cast<uint32_t>(got));
        (void)mem.WriteU32BE(st + 0, static_cast<uint32_t>(got));
        (void)(t_tempSrc = "L17501", mem.WriteU32BE(st + 4, s_hostInBuf));
        if (!isPkgHead) {
          uint32_t consumedNow = 0;
          (void)mem.ReadU32BE(st + 8, &consumedNow);
          if (consumedNow == 0)
            (void)mem.WriteU32BE(st + 8, 1);
        }
        {
          std::lock_guard<std::mutex> wl3(g_destPkgMtx);
          g_destPkgWalk[outPtr] = walkPos + 0x8000;
        }
        return;
      }
      if (cn <= 8)
        MCLA_LOG_WARN("INFLATE-HOSTSERVE-FAIL #{} ok={} got={} off={:08X}",
                      cn, ok, got, readOff);
    }
    (void)mem.WriteU32BE(st + 0, 0);
    return;
  }

  constexpr uint32_t kRsc5Magic = 0x05435352u;
  if (magic == 0 && inPtr != 0 && inLeft >= 4) {
    (void)mem.ReadU32BE(inPtr, &magic);
  }
  if (magic == kRsc5Magic && inLeft > 12 && inPtr != 0) {
    uint32_t xc = 0;
    (void)mem.ReadU32BE(inPtr + 12, &xc);
    uint32_t xc_exp = 0;
    (void)mem.ReadU32BE(inPtr + 16, &xc_exp);
    if (xc_exp >= 0x100u && xc_exp <= 0x800000u) {
      (void)mem.WriteU32BE(st + 12, xc_exp);
      expected = xc_exp;
    }
    consumed = 0;
    (void)mem.WriteU32BE(st + 8, 0);

    if (IsJob2UiDest(outPtr) || (!MclaDynOnly() && outPtr == 0xB7001000u)) {
      static std::mutex s_rsc5SpinMtx;
      static std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>>
          s_rsc5Spin;
      static std::unordered_map<uint32_t, uint32_t> s_rsc5Prod;
      uint32_t cnt = 0;
      {
        std::lock_guard<std::mutex> lk(s_rsc5SpinMtx);
        auto &slot = s_rsc5Spin[outPtr];
        if (slot.second == inPtr)
          slot.first++;
        else {
          slot.first = 1;
          slot.second = inPtr;
        }
        cnt = slot.first;
        uint32_t &lastProd = s_rsc5Prod[outPtr];
        const bool prog = produced > lastProd && lastProd != 0;
        if (prog)
          slot.first = 1;
        lastProd = produced;
      }
      if (cnt >= 6) {
        MCLA_LOG_WARN("W29-SPIN-CAP #{} dest={:08X} inPtr={:08X} "
                      "produced={} outLeft={} inLeft={} â€” drain "
                      "(never re-plant RSC5 on same window)",
                      cnt, outPtr, inPtr, produced, outLeft, inLeft);
        (void)mem.WriteU32BE(st + 0, 0);
        (void)mem.WriteU32BE(st + 16, 0);
        {
          std::lock_guard<std::mutex> lk(s_rsc5SpinMtx);
          s_rsc5Spin[outPtr].first = 0;
        }
        return;
      }
      if (cnt <= 3 || (cnt % 3) == 0)
        MCLA_LOG_WARN("W29-RSC5-SPIN dest={:08X} inPtr={:08X} cnt={} "
                      "produced={} outLeft={}",
                      outPtr, inPtr, cnt, produced, outLeft);
    }
    MCLA_LOG_DEBUG("INFLATE-RSC5 #{} in={} xc@+12={:08X} inPtr={:08X} xc_exp@+16={:08X} "
                   "out={} outPtr={:08X} - skip 12B header",
                   n, inLeft, xc, inPtr, xc_exp, outLeft, outPtr);
    MCLA_LOG_DEBUG("TEMP-INFL #{} tag={:08X} writer={} entryIn={} entryPtr={:08X} destPkg={:08X} recOff={:08X} lr={:08X}", n, s_activeStreamerTag.load(std::memory_order_relaxed), t_tempSrc, tempEntryIn, tempEntryPtr, PeekPackageForDest(outPtr), GetActiveStreamerRecordOffset(), static_cast<uint32_t>(ctx.lr));
    (void)mem.WriteU32BE(st + 0, inLeft - 12);
    (void)mem.WriteU32BE(st + 4, inPtr + 12);
    magic = xc;
    inLeft = inLeft - 12;
    inPtr = inPtr + 12;
  }

  if (consumed == 0 && inLeft >= 4 && magic != kXCompressMagic &&
      inPtr != 0 && outPtr != 0) {

    uint32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
    (void)mem.ReadU32BE(inPtr + 0, &b0);
    if (inLeft >= 16) {
      (void)mem.ReadU32BE(inPtr + 4, &b1);
      (void)mem.ReadU32BE(inPtr + 8, &b2);
      (void)mem.ReadU32BE(inPtr + 12, &b3);
    }
    (void)mem.WriteU32BE(st + 0, 0);
    (void)mem.WriteU32BE(st + 8, inLeft);
    (void)mem.WriteU32BE(st + 12, 0);
    const uint32_t pt = s_h5E10pt.fetch_add(1) + 1;
    if (pt <= 16 || (pt % 50) == 0)
      MCLA_LOG_WARN("INFLATE-SKIP #{} magic={:08X} in={} out={} inPtr={:08X} "
                    "head=[{:08X} {:08X} {:08X} {:08X}] (no XCompress "
                    "header -- skip fatal, emit 0)",
                    pt, magic, inLeft, outLeft, inPtr, b0, b1, b2, b3);
    return;
  }

  if (magic != kXCompressMagic && produced == 0 && IsJob2UiDest(outPtr)) {
    static std::atomic<uint32_t> s_j2guard{0};
    const uint32_t gn = s_j2guard.fetch_add(1) + 1;
    if (gn <= 16 || (gn % 50) == 0)
      MCLA_LOG_WARN("INFLATE-J2-GUARD #{} dest={:08X} magic={:08X} in={} "
                    "consumed={} inPtr={:08X} (skip __imp__ â€” no XC yet)",
                    gn, outPtr, magic, inLeft, consumed, inPtr);
    return;
  }
  __imp__sub_821D5E10(ctx, base);
  uint32_t cAfter = 0, eAfter = 0, outLAfter = 0, prodAfter = 0, inLAfter = 0;
  if (st && st != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(st + 0, &inLAfter);
    (void)mem.ReadU32BE(st + 8, &cAfter);
    (void)mem.ReadU32BE(st + 12, &eAfter);
    (void)mem.ReadU32BE(st + 16, &outLAfter);
    (void)mem.ReadU32BE(st + 24, &prodAfter);
    const uint32_t activeTag = s_activeStreamerTag.load(std::memory_order_relaxed);
    if (activeTag != 0) {
      uint32_t recLen = 0, recOff = 0;
      GetActiveStreamerRecordInfo(nullptr, &recLen, &recOff);
      static std::unordered_map<uint32_t, uint32_t> s_drainLogs;
      static std::mutex s_drainMtx;
      uint32_t dn = 0;
      {
        std::lock_guard<std::mutex> lk(s_drainMtx);
        dn = ++s_drainLogs[activeTag];
      }
      if (dn <= 15 || (eAfter > 0 && cAfter >= eAfter)) {
        MCLA_LOG_WARN("STREAMER-DRAIN tag={:08X} c={} e={} prod={} inL={} outL={} recLen={} recOff={:08X}",
                      activeTag, cAfter, eAfter, prodAfter, inLAfter, outLAfter, recLen, recOff);
      }
    }
    uint32_t xcLeftAfter = 0;
    if (xcCtx != 0 && xcCtx != 0xCDCDCDCDu)
      (void)mem.ReadU32BE(xcCtx + 12292u, &xcLeftAfter);
    if (activeTag != 0 && outLAfter == 0) {
      uint32_t declUnc = 0;
      uint32_t slotAddrCur = s_activeStreamerSlotAddr.load(std::memory_order_relaxed);
      if (slotAddrCur != 0 && slotAddrCur != 0xCDCDCDCDu) {
        uint32_t nSl = 0;
        (void)mem.ReadU32BE(slotAddrCur + 1540u, &nSl);
        for (uint32_t si = 0; si < nSl && si < 128u; ++si) {
          uint32_t slSz = 0;
          (void)mem.ReadU32BE(slotAddrCur + 8u + si * 12u + 4u, &slSz);
          declUnc += slSz;
        }
      }

      static std::atomic<uint32_t> s_tagValidate{0};
      const uint32_t tn = s_tagValidate.fetch_add(1) + 1;
      const bool tagFault = (prodAfter == 0) || !hasValidStreamInput ||
                            (declUnc != 0 && xcLeftAfter == 0 && eAfter > 0 &&
                             cAfter >= eAfter && prodAfter != declUnc);
      if (tn <= 12u || (tn % 25u) == 0u || tagFault) {
        MCLA_LOG_DEBUG("TEMP-TAG-VALIDATE #{} tag={:08X} outPtr={:08X} validInput={} produced={} declUnc={} exp={} c={} inL={} xcLeft={}",
                       tn, activeTag, outPtr, hasValidStreamInput ? 1 : 0, prodAfter, declUnc, eAfter, cAfter, inLAfter, xcLeftAfter);
      }
    }
    if (xcLeftAfter == 0 && eAfter > 0 && cAfter >= eAfter && prodAfter > 0) {
      (void)mem.WriteU32BE(st + 16, 0);
      ctx.r3.u32 = 0;
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_821D5510);
static std::atomic<uint32_t> s_h5510{0};
extern "C" void __imp__sub_821D5510(PPCContext &, uint8_t *); PPC_FUNC(sub_821D5510) { if (MclaPureVa(0x821D5510u)) { MclaPureCall(0x821D5510u, __imp__sub_821D5510, ctx, base); return; }
  const uint32_t n = s_h5510.fetch_add(1) + 1;

  static const bool s_honorDcbf = []() {
    const char *e = std::getenv("MCLA_HONOR_DCBF");
    return e && e[0] == '1';
  }();
  static const bool s_dcbfCensus = []() {
    const char *e = std::getenv("MCLA_DCBF_CENSUS");
    return e && e[0] == '1';
  }();
  const bool bounded = (n <= 64 || (n % 200) == 0);
  if (s_dcbfCensus || bounded) {
    MclaUiXsfVerifySlot(ctx.r3.u32, ctx.r4.u32);
  }
  if (bounded) {

    MCLA_LOG_INFO("FLUSH sub_821D5510 #{} r3={:08X} r4={:08X} r5={:08X} "
                  "slotcov={} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                  MclaUiXsfSlotCov(ctx.r3.u32),
                  static_cast<uint32_t>(ctx.lr));
  }
  if (s_honorDcbf) {
    __imp__sub_821D5510(ctx, base);
    return;
  }
  std::atomic_thread_fence(std::memory_order_seq_cst);
}

PPC_FUNC_IMPL(__imp__sub_821CE100);
static std::atomic<uint32_t> s_hCE100{0};
extern "C" void __imp__sub_821CE100(PPCContext &, uint8_t *); PPC_FUNC(sub_821CE100) { if (MclaPureVa(0x821CE100u)) { MclaPureCall(0x821CE100u, __imp__sub_821CE100, ctx, base); return; }
  const uint32_t n = s_hCE100.fetch_add(1) + 1;
  if (n <= 64 || (n % 200) == 0) {
    MCLA_LOG_INFO("CLEANUP sub_821CE100 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821CE100(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82622AC0);
static std::atomic<uint32_t> s_h22AC0{0};
extern "C" void __imp__sub_82622AC0(PPCContext &, uint8_t *); PPC_FUNC(sub_82622AC0) { if (MclaNoHostServe(32)) { __imp__sub_82622AC0(ctx, base); return; }
  const uint32_t n = s_h22AC0.fetch_add(1) + 1;
  if (n <= 24 || (n % 500) == 0)
    MCLA_LOG_WARN("WF-PRODUCER sub_82622AC0 #{} r5={:08X} r3={:08X} lr={:08X}",
                  n, ctx.r5.u32, ctx.r3.u32,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  __imp__sub_82622AC0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8268B6D0);
static std::atomic<uint32_t> s_h8B6D0{0};
extern "C" void __imp__sub_8268B6D0(PPCContext &, uint8_t *); PPC_FUNC(sub_8268B6D0) { if (MclaNoHostServe(32)) { __imp__sub_8268B6D0(ctx, base); return; }
  const uint32_t n = s_h8B6D0.fetch_add(1) + 1;
  if (n <= 24 || (n % 500) == 0)
    MCLA_LOG_WARN("WF-SETUP sub_8268B6D0 #{} r3={:08X} r4={:08X} lr={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  __imp__sub_8268B6D0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8268B960);
static std::atomic<uint32_t> s_h68B960{0};
extern "C" void __imp__sub_8268B960(PPCContext &, uint8_t *); PPC_FUNC(sub_8268B960) { if (MclaNoHostServe(32)) { __imp__sub_8268B960(ctx, base); return; }
  const uint32_t n = s_h68B960.fetch_add(1) + 1;

  if (n <= 16 || (n % 200) == 0)
    MCLA_LOG_WARN("CBSETUP-ENTER sub_8268B960 #{} pool={:08X} idx={:08X} "
                  "flags={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r6.u32,
                  static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
  if (n <= 16 || (n % 200) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    char name[68] = {0};
    mem.ReadBytes(ctx.r5.u32, name, 64);
    MclaSanitizePath(name, sizeof(name));
    uint32_t ret = 0;
    __imp__sub_8268B960(ctx, base);
    ret = ctx.r3.u32;
    MCLA_LOG_WARN("CBSETUP sub_8268B960 #{} pool={:08X} idx={:08X} name='{}' "
                  "flags={:08X} -> ret={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, name, ctx.r6.u32, ret,
                  static_cast<uint32_t>(ctx.lr));
  } else {
    __imp__sub_8268B960(ctx, base);
  }
}

PPC_FUNC_IMPL(__imp__sub_8244EE00);
static std::atomic<uint32_t> s_h4EE00{0};
extern "C" void __imp__sub_8244EE00(PPCContext &, uint8_t *); PPC_FUNC(sub_8244EE00) { if (MclaPureVa(0x8244EE00u)) { MclaPureCall(0x8244EE00u, __imp__sub_8244EE00, ctx, base); return; }
  const uint32_t n = s_h4EE00.fetch_add(1) + 1;
  if (n <= 24 || (n % 2000) == 0)
    MCLA_LOG_WARN("TASK-DONE sub_8244EE00 #{} arg={:08X}", n, ctx.r3.u32);
  __imp__sub_8244EE00(ctx, base);
}

std::atomic<uint32_t> g_step1Tag{0};
std::atomic<uint32_t> g_step1Handle{0};

static std::unordered_map<uint32_t, std::string> s_probeDevicePaths;
static std::mutex s_probeDevicePathsMutex;

static void ProbeRecordDevicePath(uint32_t dev, const char* path) {
  if (dev != 0 && path && path[0] != '\0') {
    std::lock_guard<std::mutex> lk(s_probeDevicePathsMutex);
    s_probeDevicePaths[dev] = path;
  }
}

static std::string ProbeGetDevicePath(uint32_t dev) {
  if (dev == 0) return "";
  std::lock_guard<std::mutex> lk(s_probeDevicePathsMutex);
  auto it = s_probeDevicePaths.find(dev);
  return (it != s_probeDevicePaths.end()) ? it->second : "";
}

PPC_FUNC_IMPL(__imp__sub_821BCB10);
static std::atomic<uint32_t> s_hBCB10{0};
extern "C" void __imp__sub_821BCB10(PPCContext &, uint8_t *); PPC_FUNC(sub_821BCB10) { if (MclaPureVa(0x821BCB10u)) { MclaPureCall(0x821BCB10u, __imp__sub_821BCB10, ctx, base); return; }
  const uint32_t n = s_hBCB10.fetch_add(1) + 1;
  const uint32_t a0 = ctx.r3.u32;
  const uint32_t a6 = ctx.r7.u32;
  const uint32_t r10 = ctx.r10.u32;
  __imp__sub_821BCB10(ctx, base);
  const uint32_t ret = ctx.r3.u32;
  const uint32_t step1Tag = g_step1Tag.load(std::memory_order_relaxed);
  if (step1Tag != 0 && a0 == step1Tag) {
    MCLA_LOG_DEBUG("STEP2 sub_821BCB10 a0={:08X} cb={:08X} r10={:08X} ret={:08X}",
                   a0, a6, r10, ret);
  }
  if (n <= 16 || (n % 500) == 0)
    MCLA_LOG_WARN("ENQ sub_821BCB10 #{} a0={:08X} cb={:08X} -> r3={:08X}", n,
                  a0, a6, ret);
}

PPC_FUNC_IMPL(__imp__sub_821867A0);
static std::atomic<uint32_t> s_h867A0{0};
PPC_FUNC(sub_821867A0) {
  FN_FIRE("gpu_device:sub_821867A0");
  const uint32_t n = s_h867A0.fetch_add(1) + 1;
  const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32;
  const uint32_t r6 = ctx.r6.u32, r7 = ctx.r7.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  __imp__sub_821867A0(ctx, base);
  if (n <= 24 || (n % 2000) == 0)
    MCLA_LOG_INFO("REQFILL sub_821867A0 #{} r3={:08X} r4={:08X} r5={:08X} "
                  "r6={:08X} r7={:08X} -> r3={:08X} lr={:08X}",
                  n, r3, r4, r5, r6, r7, ctx.r3.u32, lr);
}

extern "C" bool mcla_poll_tick(uint32_t *ms_inout);
PPC_FUNC_IMPL(__imp__sub_821C91B8);
static std::atomic<uint32_t> g_f505N{0};
static std::atomic<uint32_t> g_f505Lrs[8]{};
static std::atomic<uint32_t> g_f505Cnt[8]{};
extern "C" void __imp__sub_821C91B8(PPCContext &, uint8_t *); PPC_FUNC(sub_821C91B8) { if (MclaPureVa(0x821C91B8u)) { MclaPureCall(0x821C91B8u, __imp__sub_821C91B8, ctx, base); return; }
  if (ctx.lr == 0x821449D0u) {
    uint32_t msArg = ctx.r3.u32;
    const bool handled = mcla_poll_tick(&msArg);
    ctx.r3.u64 = msArg;
    if (handled) {
      return;
    }
  }
  const uint32_t n = g_f505N.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t ms = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  const uint32_t win = g_f481Window.load(std::memory_order_relaxed);
  uint32_t ws = 0;
  if (win != 0) {
    ws = g_f481Sleeps.fetch_add(1, std::memory_order_relaxed) + 1;
    g_f481SleepMs.fetch_add(ms, std::memory_order_relaxed);
  }
  for (uint32_t i = 0; i < 8; ++i) {
    const uint32_t have = g_f505Lrs[i].load(std::memory_order_relaxed);
    if (have == lr) {
      g_f505Cnt[i].fetch_add(1, std::memory_order_relaxed);
      break;
    }
    if (have == 0) {
      g_f505Cnt[i].store(1, std::memory_order_relaxed);
      g_f505Lrs[i].store(lr, std::memory_order_relaxed);
      break;
    }
  }
  if (n <= 24 || (win != 0 && (ws <= 3 || (ws % 500) == 0)))
    MCLA_LOG_WARN("F505-SLEEP #{} ms={} lr={:08X} window={} slept-in-window={}", n,
                  ms, lr, win, ws);
  __imp__sub_821C91B8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821D5DC0);
static std::atomic<uint32_t> g_f507N{0};
extern "C" void __imp__sub_821D5DC0(PPCContext &, uint8_t *); PPC_FUNC(sub_821D5DC0) { if (MclaPureVa(0x821D5DC0u)) { MclaPureCall(0x821D5DC0u, __imp__sub_821D5DC0, ctx, base); return; }
  const uint32_t n = g_f507N.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t st = ctx.r4.u32, seed = ctx.r5.u32, arg6 = ctx.r6.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  const uint32_t win = g_f481Window.load(std::memory_order_relaxed);
  __imp__sub_821D5DC0(ctx, base);
  uint32_t w[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  if (st >= 96u) {
    auto &m = mcla::kernel::GuestMemoryHeap::Instance();
    for (uint32_t i = 0; i < 8u; ++i)
      (void)m.ReadU32BE(st + i * 4u, &w[i]);
  }
  if (n <= 12 || (n % 400) == 0)
    MCLA_LOG_WARN("F507-INITEXP #{} state={:08X} exp-seed(r5)={:08X} r6={:08X} "
                  "lr={:08X} window={} after=[{:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X}]",
                  n, st, seed, arg6, lr, win, w[0], w[1], w[2], w[3], w[4], w[5], w[6],
                  w[7]);
}

PPC_FUNC_IMPL(__imp__sub_821BCE68);
static std::atomic<uint32_t> s_hBCE68{0};
extern "C" void __imp__sub_821BCE68(PPCContext &, uint8_t *); PPC_FUNC(sub_821BCE68) { if (MclaPureVa(0x821BCE68u)) { MclaPureCall(0x821BCE68u, __imp__sub_821BCE68, ctx, base); return; }
  const uint32_t n = s_hBCE68.fetch_add(1) + 1;
  const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  char openPath[kGuestPathBuf] = {0};
  if (r4 != 0 && r4 != 0xCDCDCDCDu) {
    MclaReadGuestPath(openPath, sizeof(openPath), r4);
    MclaSanitizePath(openPath, sizeof(openPath));
  }
  __imp__sub_821BCE68(ctx, base);

  uint32_t rbase = 0, rlen = 0, rflag = 0, rid = 0, rpkg = 0, rdev = 0, rent = 0;
  uint32_t recAddr = 0;
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(0x8283D1C4u,
                                                            &rbase);
  rid = ctx.r3.u32;
  if (rbase != 0 && rbase != 0xCDCDCDCDu && rid != 0xFFFFFFFFu) {
    auto &m = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t rec = rbase + (rid & 0x7FFFu) * 28u;
    recAddr = rec;
    (void)m.ReadU32BE(rec + 4u, &rlen);
    (void)m.ReadU32BE(rec + 8u, &rdev);

    (void)m.ReadU32BE(rec + 12u, &rflag);
    (void)m.ReadU32BE(rec + 16u, &rpkg);
    (void)m.ReadU32BE(rec + 20u, &rent);
    uint32_t rp24 = 0;
    (void)m.ReadU32BE(rec + 24u, &rp24);

    F501Note(rid, rec, rlen, rpkg, rent, rp24);
    if (rdev != 0 && openPath[0] != '\0') {
      ProbeRecordDevicePath(rdev, openPath);
    }
  }
  if (n <= 24 || (n % 500) == 0)
    MCLA_LOG_INFO("STREAM-OPEN sub_821BCE68 #{} r3={:08X} r4={:08X} r5={:08X} "
                  "-> r3={:08X} rec[+4]={} [+8dev]={:08X} [+12]={} [+16]={:08X} "
                  "[+20]={:08X} lr={:08X}",
                  n, r3, r4, r5, ctx.r3.u32, rlen, rdev, rflag, rpkg, rent, lr);
}

PPC_FUNC_IMPL(__imp__sub_821BC0F0);
static std::atomic<uint32_t> s_hBC0F0{0};
extern "C" void __imp__sub_821BC0F0(PPCContext &, uint8_t *); PPC_FUNC(sub_821BC0F0) { if (MclaPureVa(0x821BC0F0u)) { MclaPureCall(0x821BC0F0u, __imp__sub_821BC0F0, ctx, base); return; }
  const uint32_t i = s_hBC0F0.fetch_add(1) + 1;
  MCLA_LOG_WARN("BC0F0 #{} r3={:#x} (r3&0xFFFFFF={:#x} -> protect={}) r4={:08X} r5={:#x} "
                "lr={:08X} (call sites: 8213135C 8213140C 821C2F2C 821E77D0)",
                i, ctx.r3.u32, ctx.r3.u32 & 0x00FFFFFFu,
                ((ctx.r3.u32 & 0x00FFFFFFu) == 0u) ? "0x80000004" : "0x20000004",
                ctx.r4.u32, ctx.r5.u32, ctx.lr);
  __imp__sub_821BC0F0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BC140);
static std::atomic<uint32_t> s_hBC140{0};

extern "C" void __imp__sub_821CB9D8(PPCContext &ctx, uint8_t *base);

static bool EmbeddedListInsert(const char *name, uint32_t buf, uint32_t size);
static bool EmbeddedListLookup(const char *relName, uint32_t *outBuf,
                               uint32_t *outSize);

PPC_FUNC_IMPL(__imp__sub_821D22E8);

static std::atomic<uint32_t> s_regD22E8{0};

enum MclaRegRefuse {
  kRegOk = 0,
  kRegNameUnreadable,
  kRegNameShape,
  kRegBufNull,
  kRegSizeZero,
  kRegSizeAbsurd,
  kRegBufUnreadable,
  kRegDupName,
  kRegAllocFail,
  kRegRefuseCount
};
static const char *kRegRefuseName[kRegRefuseCount] = {
    "OK",         "NAME-UNREADABLE", "NAME-SHAPE",  "BUF-NULL",
    "SIZE-ZERO",  "SIZE-ABSURD",     "BUF-UNREADABLE", "DUP-NAME",
    "ALLOC-FAIL"};
static std::atomic<uint32_t> s_regRefuse[kRegRefuseCount]{};

static constexpr uint32_t kRegMaxSize = 64u * 1024u * 1024u;

extern "C" void __imp__sub_821D22E8(PPCContext &, uint8_t *); PPC_FUNC(sub_821D22E8) { if (MclaPureVa(0x821D22E8u)) { MclaPureCall(0x821D22E8u, __imp__sub_821D22E8, ctx, base); return; }
  const uint32_t n = s_regD22E8.fetch_add(1) + 1;

  const uint32_t node = ctx.r3.u32, nameVa = ctx.r4.u32;
  const uint32_t buf = ctx.r5.u32, size = ctx.r6.u32;

  __imp__sub_821D22E8(ctx, base);

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  char raw[80] = {0};
  char name[64] = {0};
  uint32_t head = 0;
  int reason = kRegOk;
  if (nameVa == 0 || !mem.ReadBytes(nameVa, raw, sizeof(raw) - 1)) {
    reason = kRegNameUnreadable;
  } else {
    size_t len = 0;
    while (len < sizeof(raw) - 1 && raw[len] != '\0')
      ++len;
    if (len == 0 || len >= sizeof(raw) - 1) {
      reason = kRegNameShape;
    } else {
      for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x20 || c > 0x7E) {
          reason = kRegNameShape;
          break;
        }
      }
      if (reason == kRegOk) {
        if (len >= sizeof(name)) {
          reason = kRegNameShape;
        } else {
          std::memcpy(name, raw, len);
          name[len] = '\0';
        }
      }
    }
  }
  if (reason == kRegOk && buf == 0)
    reason = kRegBufNull;
  if (reason == kRegOk && size == 0)
    reason = kRegSizeZero;
  if (reason == kRegOk && size > kRegMaxSize)
    reason = kRegSizeAbsurd;
  if (reason == kRegOk && !mem.ReadU32BE(buf, &head))
    reason = kRegBufUnreadable;

  const char *cls = reason == kRegOk ? MclaClassifyHead(head) : "unreadable";
  if (reason != kRegOk) {
    const uint32_t r = s_regRefuse[reason].fetch_add(1) + 1;
    const uint32_t m = s_regRefuse[kRegNameUnreadable].load() +
                       s_regRefuse[kRegNameShape].load() +
                       s_regRefuse[kRegBufNull].load() +
                       s_regRefuse[kRegSizeZero].load() +
                       s_regRefuse[kRegSizeAbsurd].load() +
                       s_regRefuse[kRegBufUnreadable].load() +
                       s_regRefuse[kRegDupName].load() +
                       s_regRefuse[kRegAllocFail].load();
    if (n <= 16 || (n % 200) == 0)
      MCLA_LOG_WARN("D2308-REG-SKIP #{} reason={} ({}) seen={} node={:08X} "
                    "nameVa={:08X} buf={:08X} size={} lr={:08X}",
                    n, kRegRefuseName[reason], r, m, node, nameVa, buf, size,
                    static_cast<uint32_t>(ctx.lr));
    return;
  }

  uint32_t prevB = 0, prevS = 0;
  if (EmbeddedListLookup(name, &prevB, &prevS)) {
    const uint32_t r = s_regRefuse[kRegDupName].fetch_add(1) + 1;
    if (n <= 16 || (n % 200) == 0)
      MCLA_LOG_WARN("D2308-REG-OK #{} state=DUP name='{}' buf={:08X} size={} "
                    "cls={} prevBuf={:08X} prevSize={} dups={} (seed already "
                    "owns it; D2308-INS cannot fire)",
                    n, name, buf, size, cls, prevB, prevS, r);
    return;
  }
  if (!EmbeddedListInsert(name, buf, size)) {
    const uint32_t r = s_regRefuse[kRegAllocFail].fetch_add(1) + 1;
    MCLA_LOG_WARN("D2308-REG-SKIP #{} reason=ALLOC-FAIL ({}) name='{}' "
                  "buf={:08X} size={} cls={}",
                  n, r, name, buf, size, cls);
    return;
  }
  if (n <= 16 || (n % 200) == 0)
    MCLA_LOG_WARN("D2308-REG-OK #{} state=NEW name='{}' buf={:08X} size={} "
                  "cls={} node={:08X}",
                  n, name, buf, size, cls, node);
}

static std::mutex s_devPackMtx;
static std::unordered_map<uint32_t, std::string> s_devToPack;
static std::string GetPackNameForDev(uint32_t dev) {
  if (dev == 0 || dev == 0xCDCDCDCDu)
    return "xarchive_cache.rpf";
  std::lock_guard<std::mutex> lk(s_devPackMtx);
  auto it = s_devToPack.find(dev);
  if (it != s_devToPack.end() && !it->second.empty())
    return it->second;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t inner = 0;
  if (mem.ReadU32BE(dev + 32, &inner) && inner != 0 && inner != 0xCDCDCDCDu) {
    auto it2 = s_devToPack.find(inner);
    if (it2 != s_devToPack.end() && !it2->second.empty())
      return it2->second;
  }
  return "xarchive_cache.rpf";
}

bool MclaRscHostFix();
extern "C" void __imp__sub_821BC140(PPCContext &, uint8_t *); PPC_FUNC(sub_821BC140) { if (MclaPureVa(0x821BC140u)) { MclaPureCall(0x821BC140u, __imp__sub_821BC140, ctx, base); return; }
  if (MclaNoHostServe(2)) {
    static const bool s_io = std::getenv("MCLA_IOTRACE") != nullptr;
    if (!s_io) { __imp__sub_821BC140(ctx, base); return; }
    static std::atomic<uint32_t> s_bn{0};
    const uint32_t bn = s_bn.fetch_add(1) + 1, sa = ctx.r3.u32, qa = ctx.r4.u32;
    auto &bm = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t t0 = 0, t1 = 0, t2 = 0;
    (void)bm.ReadU32BE(sa, &t0); (void)bm.ReadU32BE(sa + 4, &t1); (void)bm.ReadU32BE(sa + 24, &t2);
    MCLA_LOG_ERROR("IOTRACE bc140-enter #{} slot={:08X} q={:08X} tag={:08X} +4={:08X} +24={:08X} tid={}", bn, sa, qa, t0, t1, t2, GetCurrentThreadId());
    __imp__sub_821BC140(ctx, base);
    MCLA_LOG_ERROR("IOTRACE bc140-exit #{} slot={:08X} ret={:08X} +4={:08X}", bn, sa, ctx.r3.u32, [&] { uint32_t v = 0; (void)bm.ReadU32BE(sa + 4, &v); return v; }());
    return;
  }
  const uint32_t n = s_hBC140.fetch_add(1) + 1;

  const auto tHook0 = std::chrono::steady_clock::now();

  const uint32_t slotAddr = ctx.r3.u32;
  const uint32_t queueArg = ctx.r4.u32;
  uint32_t f483Tag = 0;
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(slotAddr, &f483Tag);
  struct StreamerReqScope {
    uint32_t tag;
    StreamerReqScope(uint32_t t, uint32_t sa) : tag(t) {
      s_activeStreamerTag.store(tag, std::memory_order_relaxed);
      s_activeStreamerSlotAddr.store(sa, std::memory_order_relaxed);
      t_inStreamerRequest = true;
    }
    ~StreamerReqScope() {
      t_inStreamerRequest = false;
      s_activeStreamerSlotAddr.store(0, std::memory_order_relaxed);
      s_activeStreamerTag.store(0, std::memory_order_relaxed);
    }
  } streamerReqScope(f483Tag, slotAddr);

  if (n <= 60) {
    auto &smem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t cls = 0, cap = 0, base = 0, ident = 0, rlc = 0, rl0 = 0, rl1 = 0;
    uint32_t rec[7] = {0};
    (void)smem.ReadU32BE(0x8283D190u, &cls);
    (void)smem.ReadU32BE(0x8283D190u + 24u, &cap);
    (void)smem.ReadU32BE(0x8283D190u + 52u, &base);
    (void)smem.ReadU32BE(slotAddr, &ident);
    (void)smem.ReadU32BE(slotAddr + 1540u, &rlc);
    (void)smem.ReadU32BE(slotAddr + 8u, &rl0);
    (void)smem.ReadU32BE(slotAddr + 12u, &rl1);

    const uint32_t mask = cap - 1u;
    const uint32_t recAddr = base + (ident & mask) * 28u;
    for (uint32_t i = 0; i < 7u; ++i)
      (void)smem.ReadU32BE(recAddr + i * 4u, &rec[i]);
    MCLA_LOG_WARN("BC140-REC #{} slot={:08X} q={} id={:08X} mask={:08X} "
                  "base={:08X} rec={:08X} [{:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X}] cls={:08X} RLC={} e0={:08X}/{:08X} +24={:08X}",
                  n, slotAddr, queueArg, ident, mask, base, recAddr, rec[0],
                  rec[1], rec[2], rec[3], rec[4], rec[5], rec[6], cls, rlc, rl0,
                  rl1, rec[6]);

    uint32_t pkg24 = rec[6];
    if (const F501Body *fb = F501Find(ident)) {
      const uint32_t w = fb->w24.load(std::memory_order_relaxed);
      if (IsUiXsfPkg(w)) pkg24 = w;
    }
    g_f525CurJob.store(slotAddr, std::memory_order_relaxed);
    g_f525CurGen0.store(ident < 0x8000u, std::memory_order_relaxed);
    if (kF519BindJobOwned && IsUiXsfPkg(pkg24) && rlc > 0u && rlc <= 64u) {
      uint32_t added = 0;
      std::lock_guard<std::mutex> rlk(g_uiSlotRangeMtx);
      for (uint32_t i = 0; i < rlc; ++i) {
        uint32_t pb = 0, sz = 0;
        if (!smem.ReadU32BE(slotAddr + 8u + 12u * i, &pb) ||
            !smem.ReadU32BE(slotAddr + 12u + 12u * i, &sz) || sz == 0u ||
            pb < 0xB0000000u || pb >= 0xC0000000u)
          continue;
        bool dup = false;
        for (const auto &R : g_uiSlotRanges)
          if (R.lo == pb && R.pkg == pkg24) {
            dup = true;
            break;
          }
        if (dup)
          continue;
        g_uiSlotRanges.push_back({pb, pb + sz, pkg24, slotAddr});
        ++added;
      }
      MCLA_LOG_WARN("F519-REGISTRATION job={:08X} h={:08X} pkg={:08X} "
                    "rec+24={:08X} rlc={} added={} table={} (snapshot-keyed, "
                    "not the entry-time record)",
                    slotAddr, ident, pkg24, rec[6], rlc, added,
                    g_uiSlotRanges.size());
    }
  }
  if (n <= 16 || (n % 2000) == 0)
    MCLA_LOG_INFO("INLINE-EXEC sub_821BC140 #{} a0={:08X} a1={:08X} "
                  "lr={:08X} r1={:08X} tid={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32,
                  static_cast<uint32_t>(ctx.lr), ctx.r1.u32,
                  GetCurrentThreadId());

  if (n <= 8) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

    uint32_t d[16] = {0};
    for (int i = 0; i < 16; ++i)
      (void)mem.ReadU32BE(ctx.r3.u32 + static_cast<uint32_t>(i * 4), &d[i]);
    char name[48] = {0};
    for (int nofs = 8; nofs <= 64 && name[0] == 0; nofs += 4) {
      const char *p = static_cast<const char *>(
          mcla::kernel::MmGetHostAddress(ctx.r3.u32 + static_cast<uint32_t>(nofs)));
      if (!p) break;
      size_t j = 0;
      for (; j < 40; ++j) {
        const unsigned char c = static_cast<unsigned char>(p[j]);
        if (c == 0) break;
        name[j] = (c >= 32 && c < 127) ? static_cast<char>(c) : '?';
      }
      name[j] = 0;
      if (j < 4) name[0] = 0;
    }
    MCLA_LOG_INFO("REQDUMP #{} a0={:08X} name='{}' d=[{:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X}]",
                  n, ctx.r3.u32, name, d[0], d[1], d[2], d[3], d[4], d[5],
                  d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13], d[14],
                  d[15]);

    {
      uint32_t rlcnt = 0, e0o = 0, e0s = 0, e1o = 0, e1s = 0, rlid = 0;
      (void)mem.ReadU32BE(ctx.r3.u32 + 1540u, &rlcnt);
      (void)mem.ReadU32BE(ctx.r3.u32 + 8u, &e0o);
      (void)mem.ReadU32BE(ctx.r3.u32 + 12u, &e0s);
      (void)mem.ReadU32BE(ctx.r3.u32 + 16u, &e1o);
      (void)mem.ReadU32BE(ctx.r3.u32 + 20u, &e1s);
      (void)mem.ReadU32BE(ctx.r3.u32 + 0u, &rlid);
      MCLA_LOG_INFO("TASK-READLIST #{} task={:08X} id+0={:08X} cnt+1540={} "
                    "e0={:08X}/{:08X} e1={:08X}/{:08X}",
                    n, ctx.r3.u32, rlid, rlcnt, e0o, e0s, e1o, e1s);
    }

    if ((d[0] & 0xFFFFu) == 0x8004u) {
      uint32_t sc = 0;
      (void)mem.ReadU32BE(ctx.r3.u32 + 1540, &sc);
      if (sc > 24)
        sc = 24;
      g_mclaRebaseCount = 0;

      s_mclaJobMapCount = 0;
      for (uint32_t si = 0; si < sc && s_mclaJobMapCount < kMclaRebaseMax;
           ++si) {
        const uint32_t sAddr = ctx.r3.u32 + 4 + si * 12;
        uint32_t vbase = 0, pbase = 0, size = 0;
        (void)mem.ReadU32BE(sAddr + 0, &vbase);
        (void)mem.ReadU32BE(sAddr + 4, &pbase);
        (void)mem.ReadU32BE(sAddr + 8, &size);
        if (MclaIsPstreamVirtual(vbase) && pbase != 0 && size != 0 &&
            size < 0x1000000u) {
          s_mclaJobMap[s_mclaJobMapCount].vbase = vbase;
          s_mclaJobMap[s_mclaJobMapCount].pbase = pbase;
          s_mclaJobMap[s_mclaJobMapCount].size = size;
          MclaNoteJob2Pbase(pbase);
          ++s_mclaJobMapCount;
        }
      }
      MclaRebuildAnswerMap();
      MclaPublishGuestRebaseTable();
      MCLA_LOG_WARN("W25-J2-EARLY-DIST reqdump#{} nmap={}", n,
                    g_mclaRebaseCount);
      const int wrote = MclaJob2DecompressAndDistribute(ctx);
      MCLA_LOG_WARN("W25-J2-EARLY-DIST-DONE reqdump#{} wrote={}", n, wrote);
    }
  }

  if (n <= 16 || (n % 500) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t ctxBase = ctx.r3.u32;
    uint32_t cbPtr = 0, arcDev = 0, bufPtr = 0, streamCnt = 0, inflSize = 0;
    mem.ReadU32BE(ctxBase + 1540, &streamCnt);
    mem.ReadU32BE(ctxBase + 1544, &inflSize);
    mem.ReadU32BE(ctxBase + 1548, &cbPtr);
    mem.ReadU32BE(ctxBase + 1552, &arcDev);
    mem.ReadU32BE(ctxBase + 8, &bufPtr);
    MCLA_LOG_WARN("PRELOAD-CTX #{} base={:08X} streamCnt={} inflSize={} "
                  "cbPtr={:08X} arcDev={:08X} bufPtr={:08X}",
                  n, ctxBase, streamCnt, inflSize, cbPtr, arcDev, bufPtr);

    {
      uint32_t tag = 0, entriesBase = 0, joinCount = 0;
      (void)mem.ReadU32BE(ctxBase + 0, &tag);
      (void)mem.ReadU32BE(0x8283D1C4u, &entriesBase);
      (void)mem.ReadU32BE(0x8283D1A8u, &joinCount);
      MCLA_LOG_WARN("STRTAB #{} tag={:08X} entries={:08X} joinCnt={}", n,
                    tag, entriesBase, joinCount);
      if (entriesBase && entriesBase != 0xCDCDCDCDu) {
        const uint32_t idx = tag & 0xFF;
        const uint32_t e = entriesBase + idx * 28u;
        uint32_t f[7] = {0};
        for (int i = 0; i < 7; ++i)
          (void)mem.ReadU32BE(e + static_cast<uint32_t>(i * 4), &f[i]);
        MCLA_LOG_WARN("STRENT #{} idx={} @{:08X} "
                      "+0={:08X} +4={:08X} +8={:08X} +12={:08X} "
                      "+16={:08X} +20={:08X} +24={:08X}",
                      n, idx, e, f[0], f[1], f[2], f[3], f[4], f[5], f[6]);
      }
    }

    if (streamCnt > 0 && streamCnt <= 64) {
      for (uint32_t si = 0; si < streamCnt && si < 24; ++si) {

        const uint32_t sAddr = ctxBase + 4 + si * 12;
        uint32_t vbase = 0, pbase = 0, size = 0;
        (void)mem.ReadU32BE(sAddr + 0, &vbase);
        (void)mem.ReadU32BE(sAddr + 4, &pbase);
        (void)mem.ReadU32BE(sAddr + 8, &size);
        MclaUiXsfNoteSlot(n, si, vbase, pbase,
                          size);
        MCLA_LOG_WARN("PSTREAM #{} s[{}] @{:08X} vbase={:08X} pbase={:08X} "
                      "size={:08X}",
                      n, si, sAddr, vbase, pbase, size);

        if (IsJob2UiDest(pbase)) {
          uint32_t h0 = 0;
          (void)mem.ReadU32BE(pbase, &h0);
          const bool poison =
              h0 == 0xCDCDCDCDu || h0 == 0 || h0 == 0xFFFFFFFFu;
          uint32_t servedN = 0;
          {
            std::lock_guard<std::mutex> jl(g_j2ServedMtx);
            servedN = g_j2ServedCnt[pbase];
          }
          if (poison || servedN == 0) {
            static uint32_t s_pstreamSt = 0;
            if (s_pstreamSt == 0)
              s_pstreamSt = mem.Alloc(64, 16);
            (void)MclaForceServePkgForDest(pbase, s_pstreamSt,
                                           true);
          }
        }
      }
    }
  }
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(slotAddr, &f483Tag);
  F483Add(g_f483Dispatched, g_f483DispN, f483Tag);
  static std::atomic<uint64_t> s_bc140Entries{0};
  static std::atomic<uint64_t> s_bc140Exits{0};
  static std::atomic<uint64_t> s_lastRateMs{0};
  static std::atomic<uint64_t> s_firstMs{0};
  static std::atomic<uint64_t> s_lastRateCount{0};
  const uint64_t entryIdx = s_bc140Entries.fetch_add(1) + 1;
  auto &gm3 = mcla::kernel::GuestMemoryHeap::Instance();
  const auto nowMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  uint64_t firstMs = s_firstMs.load(std::memory_order_relaxed);
  if (firstMs == 0) {
    s_firstMs.compare_exchange_strong(firstMs, nowMs);
    if (firstMs == 0) firstMs = nowMs;
  }
  uint64_t lastMs = s_lastRateMs.load(std::memory_order_relaxed);
  if (nowMs - lastMs >= 1000 && s_lastRateMs.compare_exchange_strong(lastMs, nowMs)) {

    const uint64_t prevCount =
        s_lastRateCount.exchange(entryIdx, std::memory_order_relaxed);
    const uint64_t since = nowMs - firstMs;
    MCLA_LOG_DEBUG("STEP3-RATE entries={} exits={} since={}ms drec={} ms_per_rec={}",
                   entryIdx, s_bc140Exits.load(), since, entryIdx - prevCount,
                   entryIdx ? (since / entryIdx) : 0u);
  }
  const uint32_t step1Tag = g_step1Tag.load(std::memory_order_relaxed);
  const bool isStep1 = (step1Tag != 0 && f483Tag == step1Tag);
  uint32_t arb = 0, cap = 0;
  (void)gm3.ReadU32BE(0x8283D190u + 52u, &arb);
  (void)gm3.ReadU32BE(0x8283D190u + 24u, &cap);
  const uint32_t rec = (arb && cap) ? (arb + (f483Tag & (cap - 1u)) * 28u) : 0;
  uint32_t rf[7] = {};
  uint32_t devVt = 0;
  if (rec) {
    for (int i = 0; i < 7; ++i) (void)gm3.ReadU32BE(rec + i * 4u, &rf[i]);
    if (rf[2] != 0 && rf[2] != 0xCDCDCDCDu) {
      (void)gm3.ReadU32BE(rf[2], &devVt);
    }
  }
  std::string devPath = ProbeGetDevicePath(rf[2]);
  uint32_t t0 = 0, t1540 = 0, t1548 = 0;
  (void)gm3.ReadU32BE(slotAddr + 0u, &t0);
  (void)gm3.ReadU32BE(slotAddr + 1540u, &t1540);
  (void)gm3.ReadU32BE(slotAddr + 1548u, &t1548);
  const DWORD tid = GetCurrentThreadId();
  if (entryIdx <= 20 || (entryIdx % 100) == 0 || isStep1) {
    MCLA_LOG_DEBUG("STEP3-ENTRY #{} tag={:08X} rec={:08X} +4={:08X} +8={:08X} +12={:08X} devVt={:08X} path='{}' "
                   "recState=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] "
                   "task[+0]={:08X} task[+1540]={:08X} task[+1548]={:08X} tid={}",
                   entryIdx, f483Tag, rec, rf[1], rf[2], rf[3], devVt, devPath,
                   rf[0], rf[1], rf[2], rf[3], rf[4], rf[5], rf[6],
                   t0, t1540, t1548, tid);
  }
  g_f481Calls.store(0, std::memory_order_relaxed);
  g_f481Moves.store(0, std::memory_order_relaxed);
  g_f481NonZeroLen.store(0, std::memory_order_relaxed);
  g_f481RetZero.store(0, std::memory_order_relaxed);
  g_f481RetPos.store(0, std::memory_order_relaxed);
  g_f481RetNeg.store(0, std::memory_order_relaxed);
  g_f481Infl.store(0, std::memory_order_relaxed);
  g_f481Lzx.store(0, std::memory_order_relaxed);
  g_f481Seeded.store(0, std::memory_order_relaxed);
  g_f481ExpNZ.store(0, std::memory_order_relaxed);
  g_f481OutNZ.store(0, std::memory_order_relaxed);
  g_f481MaxProd.store(0, std::memory_order_relaxed);
  g_f481LastOff.store(0, std::memory_order_relaxed);
  g_f481Sleeps.store(0, std::memory_order_relaxed);
  g_f481SleepMs.store(0, std::memory_order_relaxed);

  {
    uint32_t arb = 0, cap = 0, cred = 0;
    auto &g5 = mcla::kernel::GuestMemoryHeap::Instance();
    if (g5.ReadU32BE(0x8283D190u + 52u, &arb) &&
        g5.ReadU32BE(0x8283D190u + 24u, &cap) && arb != 0 && cap != 0 &&
        f483Tag != 0 && f483Tag != 0xFFFFFFFFu) {
      const uint32_t rec = arb + (f483Tag & (cap - 1u)) * 28u;
      uint32_t dev = 0, vtab = 0, fn28 = 0, fn52 = 0, fn124 = 0, rlen = 0, rpkg = 0;
      (void)g5.ReadU32BE(rec + 4u, &rlen);
      (void)g5.ReadU32BE(rec + 24u, &rpkg);

      uint32_t restored = 0;

      uint32_t recOwner = 0;
      (void)g5.ReadU32BE(rec, &recOwner);
      const bool f503Stale =
          (recOwner != 0u) && (recOwner != f483Tag);
      if (f503Stale)
        MCLA_LOG_WARN("F807-STALE tag={:08X} rec={:08X} recOwner={:08X} snapshot=F501Find({:08X}) "
                      "restored=0 (snapshot belongs to another handle that aliases this index)",
                      f483Tag, rec, recOwner, f483Tag);
      if (kF501RestoreLength && !f503Stale) {
        static const uint32_t kEOff[4] = {4u, 16u, 20u, 24u};
        for (uint32_t f = 0; f < 4u; ++f) {

          if (f == 0u && rlen != 0 &&
              !(kF507ForceGen0Length && f483Tag < 0x8000u)) continue;
          const F501Body *b = F501Find(f483Tag);
          if (b == nullptr) break;
          const uint32_t want =
              f == 0u ? b->w4.load(std::memory_order_relaxed)
              : f == 1u ? b->w16.load(std::memory_order_relaxed)
              : f == 2u ? b->w20.load(std::memory_order_relaxed)
                        : b->w24.load(std::memory_order_relaxed);
          if (want == 0) continue;
          uint32_t cur = 0;
          if (!g5.ReadU32BE(rec + kEOff[f], &cur) || cur == want) continue;
          if (g5.WriteU32BE(rec + kEOff[f], want)) {
            if (f == 0u) restored = want;
            MCLA_LOG_WARN("F503-ENTRY #{} tag={:08X} rec={:08X} +{} {:08X}->{:08X}", n,
                          f483Tag, rec, kEOff[f], cur, want);
          }
        }
      }
      if (g5.ReadU32BE(rec + 8u, &dev) && dev >= 0x80000000u &&
          g5.ReadU32BE(dev, &vtab) && vtab >= 0x80000000u) {
        (void)g5.ReadU32BE(vtab + 28u, &fn28);
        (void)g5.ReadU32BE(vtab + 52u, &fn52);
        (void)g5.ReadU32BE(vtab + 124u, &fn124);
      }
      (void)g5.ReadU32BE(0x827D74E0u, &cred);
      if (n <= 20)
        MCLA_LOG_WARN("F500-DEVREAD #{} tag={:08X} rec={:08X} len={} pkg={:08X} "
                      "dev={:08X} vtab={:08X} s28={:08X} s52={:08X} s124={:08X} "
                      "cred={} restored={}",
                      n, f483Tag, rec, rlen, rpkg, dev, vtab, fn28, fn52, fn124,
                      static_cast<int32_t>(cred), restored);

    }
  }

  if (f483Tag != 0 && f483Tag != 0xFFFFFFFFu) {
    auto &smem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t arb = 0, cap = 0;
    if (smem.ReadU32BE(0x8283D190u + 52u, &arb) && smem.ReadU32BE(0x8283D190u + 24u, &cap) &&
        arb != 0 && cap != 0) {
      const uint32_t recAddr = arb + (f483Tag & (cap - 1u)) * 28u;
      uint32_t rlen = 0, roff = 0, rdev = 0;
      (void)smem.ReadU32BE(recAddr + 4u, &rlen);
      (void)smem.ReadU32BE(recAddr + 8u, &rdev);
      (void)smem.ReadU32BE(recAddr + 24u, &roff);
      if (roff != 0 && rlen > 0) {
        const std::string packName = GetPackNameForDev(rdev);
        auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
        mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
        if (vfs.OpenFile(packName, fh)) {
          fh.raw_positional = true;
          uint8_t hdr[20] = {0};
          uint64_t gotHdr = 0;
          if (vfs.ReadFileAt(fh, roff, hdr, 20, gotHdr) && gotHdr == 20) {
            const uint32_t rscMagic = (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | uint32_t(hdr[3]);
            const uint32_t xcMagic = (uint32_t(hdr[12]) << 24) | (uint32_t(hdr[13]) << 16) | (uint32_t(hdr[14]) << 8) | uint32_t(hdr[15]);
            const uint32_t xcExp = (uint32_t(hdr[16]) << 24) | (uint32_t(hdr[17]) << 16) | (uint32_t(hdr[18]) << 8) | uint32_t(hdr[19]);
            if (rscMagic == 0x05435352u && xcMagic == 0x0FF512EFu && rlen == xcExp) {

              smem.WriteU32BE(recAddr + 4u, rlen + 20u);
              static std::atomic<uint32_t> s_fixReclen{0};
              const uint32_t rn = s_fixReclen.fetch_add(1) + 1;
              if (rn <= 12u || (rn % 25u) == 0u) {
                MCLA_LOG_DEBUG("TEMP-FIX-RECLEN #{} tag={:08X} rec={:08X} dev={:08X} pack='{}' off={:08X} oldLen={} -> newLen={}",
                               rn, f483Tag, recAddr, rdev, packName, roff, rlen, rlen + 20u);
              }
            }
          }
          vfs.CloseFile(fh);
        }
      }
    }
  }

  g_f481Window.store(n, std::memory_order_relaxed);
  const auto tPreGuest = std::chrono::steady_clock::now();
  __imp__sub_821BC140(ctx, base);
  g_f481Window.store(0, std::memory_order_relaxed);
  s_bc140Exits.fetch_add(1);
  if (entryIdx <= 20 || (entryIdx % 100) == 0 || isStep1) {
    uint32_t rfExit[7] = {};
    if (rec) {
      for (int i = 0; i < 7; ++i) (void)gm3.ReadU32BE(rec + i * 4u, &rfExit[i]);
    }
    MCLA_LOG_DEBUG("STEP3-EXIT #{} tag={:08X} rec={:08X} +4={:08X} +8={:08X} +12={:08X} "
                   "recState=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] tid={}",
                   entryIdx, f483Tag, rec, rfExit[1], rfExit[2], rfExit[3],
                   rfExit[0], rfExit[1], rfExit[2], rfExit[3], rfExit[4], rfExit[5], rfExit[6],
                   tid);
  }
  F483Add(g_f483Retired, g_f483RetN, f483Tag);
  const auto tGuestDone = std::chrono::steady_clock::now();


  uint32_t rlcAfter = 0, cbAfter = 0, r3After = 0;
  {
    auto &m2 = mcla::kernel::GuestMemoryHeap::Instance();
    (void)m2.ReadU32BE(slotAddr + 1540u, &rlcAfter);
    (void)m2.ReadU32BE(slotAddr + 1548u, &cbAfter);
    r3After = ctx.r3.u32;
  }

  MCLA_LOG_WARN("POST-EXEC-START #{} slot={:08X} qarg={:08X} r3after={:08X} "
                "tid={:08X} pre={}ms guest={}ms rlcAfter={} cbAfter={:08X} "
                "reads={} offFirst={:08X} offLast={:08X} moves={} len>0={} "
                "ret[0/+/-]={}/{}/{} inflEnters={} lzxFrames={} "
                "in!=0={} exp!=0={} outLeft!=0={} maxProduced={} "
                "sleeps={} sleepMs={}",
                n, slotAddr, queueArg, r3After, GetCurrentThreadId(),
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    tPreGuest - tHook0).count(),
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    tGuestDone - tPreGuest).count(),
                rlcAfter, cbAfter,
                g_f481Calls.load(std::memory_order_relaxed),
                g_f481FirstOff.load(std::memory_order_relaxed),
                g_f481LastOff.load(std::memory_order_relaxed),
                g_f481Moves.load(std::memory_order_relaxed),
                g_f481NonZeroLen.load(std::memory_order_relaxed),
                g_f481RetZero.load(std::memory_order_relaxed),
                g_f481RetPos.load(std::memory_order_relaxed),
                g_f481RetNeg.load(std::memory_order_relaxed),
                g_f481Infl.load(std::memory_order_relaxed),
                g_f481Lzx.load(std::memory_order_relaxed),
                g_f481Seeded.load(std::memory_order_relaxed),
                g_f481ExpNZ.load(std::memory_order_relaxed),
                g_f481OutNZ.load(std::memory_order_relaxed),
                g_f481MaxProd.load(std::memory_order_relaxed),
                g_f481Sleeps.load(std::memory_order_relaxed),
                g_f481SleepMs.load(std::memory_order_relaxed));
  if (n <= 16 || (n % 500) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t ctxBase = slotAddr;
    uint32_t streamCnt = 0, inflSize = 0, bufPtr = 0, arcDev = 0;
    mem.ReadU32BE(ctxBase + 1540, &streamCnt);
    mem.ReadU32BE(ctxBase + 1544, &inflSize);
    mem.ReadU32BE(ctxBase + 8, &bufPtr);
    mem.ReadU32BE(ctxBase + 1552, &arcDev);
    if (streamCnt > 0 && bufPtr != 0 && arcDev != 0) {

      uint32_t regSize = inflSize;
      if (regSize < 16)
        regSize = s_maxInflateOut.load();
      if (regSize >= 16) {

        DumpBufHead("D2308-buf", bufPtr);
        UiDecVerifyReadback(bufPtr);

        if (BufLooksLikeRgxa(bufPtr)) {
          static const char *kNames[] = {
              "fxl_final/star_glow.fxc",
              "dcl/star_glow.dcl",
              "star_glow.dcl",
              "shaders/star_glow.fxc",
              "fxl_final/star_glow",
          };
          for (const char *nm : kNames)
            (void)EmbeddedListInsert(nm, bufPtr, regSize);
          MCLA_LOG_WARN("D2308-INS-DONE #{} buf={:08X} size={} (infl={} maxOut={})",
                        n, bufPtr, regSize, inflSize, s_maxInflateOut.load());
        } else {

          uint32_t packHead = 0;
          (void)mem.ReadU32BE(bufPtr, &packHead);
          MCLA_LOG_WARN("D2308-INS-SKIP #{} buf={:08X} size={} - not rgxa "
                        "(preload pack) reason=PACK-NOT-A-CONTAINER "
                        "head={:08X} cls={}; AFB76-FALLBACK will serve rage_im",
                        n, bufPtr, regSize, packHead,
                        MclaClassifyHead(packHead));
        }
      } else {
        MCLA_LOG_WARN("D2308-INS-SKIP #{} buf={:08X} inflSize={} maxOut={}",
                      n, bufPtr, inflSize, s_maxInflateOut.load());
      }
    } else {
      MCLA_LOG_WARN("POST-EXEC-SKIP #{} streamCnt={} buf={:08X} arc={:08X} infl={}",
                    n, streamCnt, bufPtr, arcDev, inflSize);
    }
  }

  if (n >= 2) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t vt = 0, arr = 0;
    uint16_t cnt = 0;
    constexpr uint32_t kUiCont = 0xB7B41000u;
    (void)mem.ReadU32BE(kUiCont + 0, &vt);
    (void)mem.ReadU32BE(kUiCont + 12, &arr);
    (void)mem.ReadU16BE(kUiCont + 16, &cnt);

    const uint32_t w33Obj = MclaPlaceObjAddr();
    (void)MclaW33ScanTagTableAndConstruct(w33Obj != 0u ? w33Obj : kUiCont,
                                           ctx.r1.u32);

    (void)MclaW34GfxParseLever(kUiCont, slotAddr);

    {
      static std::atomic<uint32_t> s_w35Gate{0};
      const uint32_t gateN = s_w35Gate.fetch_add(1) + 1;
      if (gateN <= 5) {

        const uint32_t bwR26 = 0x40004D5Cu;
        const uint32_t bwR1  = mcla::boot::GetBootWorkerReg(1);
        MCLA_LOG_WARN("W36b-QUEUE #{} gate#{} bwR26={:08X} bwR1={:08X}",
                      n, gateN, bwR26, bwR1);
        auto &heap = mcla::kernel::GuestMemoryHeap::Instance();
        uint32_t qBase = 0, qWrite = 0, qRead = 0;
        (void)heap.ReadU32BE(bwR26 + 0, &qBase);
        (void)heap.ReadU32BE(bwR26 + 56, &qWrite);
        (void)heap.ReadU32BE(bwR26 + 60, &qRead);
        MCLA_LOG_WARN("W36b-QUEUE #{} qBase={:08X} qWrite={} qRead={} delta={}",
                      n, qBase, qWrite, qRead,
                      static_cast<int32_t>(qWrite - qRead));
        if (qBase != 0) {
          uint32_t qThreshold = 0, qReadCursor = 0;
          (void)heap.ReadU32BE(qBase + 376, &qThreshold);
          (void)heap.ReadU32BE(bwR26 + 4, &qReadCursor);
          MCLA_LOG_WARN("W36b-QUEUE #{} qThreshold={} [r26+4]={}",
                        n, qThreshold, qReadCursor);
        }
      }
    }

    const bool realVt = MclaRscHostFix() &&
        (vt & 0xFFFF0000u) == 0x82080000u;

    const bool isRscHead = MclaRscHostFix() && (
        (vt & 0xFFFFFF00u) == 0x44495500u ||
        (vt & 0xFFFFFF00u) == 0x44365500u);
    if (realVt) {

      if ((arr == 0 || arr == 0xCDCDCDCDu || arr == 0xFFFFFFFFu) ||
          (cnt == 0 || cnt == 0xCDCDu)) {

        constexpr uint32_t kArrCand[] = {
            0xB7B6D9B4u, 0xB7B61000u, 0xB7B71000u, 0xB79C1000u,
            0xB79A1000u, 0xB7981000u,
        };
        for (uint32_t cand : kArrCand) {
          uint32_t c0 = 0, c1 = 0;
          (void)mem.ReadU32BE(cand, &c0);
          (void)mem.ReadU32BE(cand + 4, &c1);
          const bool live =
              c0 != 0xCDCDCDCDu && c0 != 0 && c0 != 0xFFFFFFFFu;
          if (!live)
            continue;

          const bool looksPtr = (c0 >= 0x80000000u && c0 < 0xA0000000u) ||
                                (c0 >= 0xB0000000u && c0 < 0xC0000000u);
          const bool looksTag = (c0 < 0x10000u);
          const bool looksPtr1 = (c1 >= 0x80000000u && c1 < 0xA0000000u) ||
                                 (c1 >= 0xB0000000u && c1 < 0xC0000000u);
          const bool looksTag1 = (c1 < 0x10000u);
          if ((!looksPtr && !looksTag) || (!looksPtr1 && !looksTag1)) {
            MCLA_LOG_WARN("FDBF8-ARR-RESTORE-SKIP #{} cand={:08X} "
                          "[cand]={:08X}/{:08X} reason=PAYLOAD-NOT-POINTERS",
                          n, cand, c0, c1);
            continue;
          }

          uint16_t cntProbe = cnt;
          if (cnt == 0 || cnt == 0xCDCDu) {
            (void)mem.ReadU16BE(kUiCont + 16, &cntProbe);
            if (cntProbe == 0 || cntProbe == 0xCDCDu) {
              MCLA_LOG_WARN("FDBF8-ARR-RESTORE-SKIP #{} cand={:08X} "
                            "[cand]={:08X}/{:08X} reason=NO-COUNT",
                            n, cand, c0, c1);
              continue;
            }
          }
          if (arr == 0 || arr == 0xCDCDCDCDu || arr == 0xFFFFFFFFu)
            arr = cand;
          cnt = cntProbe;
          (void)mem.WriteU32BE(kUiCont + 12, arr);
          (void)mem.WriteU16BE(kUiCont + 16, cnt);
          MCLA_LOG_WARN("FDBF8-ARR-RESTORE #{} obj=B7B41000 vt={:08X} "
                        "arr={:08X} [arr]={:08X}/{:08X} cnt={} "
                        "(from dest cand {:08X})",
                        n, vt, arr, c0, c1, cnt, cand);
          break;
        }
      }

      if (auto *place = mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
        static uint32_t s_rbCtx = 0;
        if (s_rbCtx == 0)
          s_rbCtx = mem.Alloc(64, 16);
        if (s_rbCtx) {

          MclaArmRebaseCtx(s_rbCtx);
          PPCContext pctx;
          pctx.r1 = ctx.r1;
          pctx.r13 = ctx.r13;
          pctx.fpscr = ctx.fpscr;
          pctx.r3.u64 = kUiCont;
          pctx.r4.u64 = s_rbCtx;
          MCLA_LOG_WARN("FDBF8-REBUILD #{} obj=B7B41000 vt={:08X} arr={:08X} "
                        "cnt={} (via place-pass 825EF100)",
                        n, vt, arr, cnt);
          place(pctx, mcla::kernel::g_memory.base);
        }
      } else if (auto *fn = mcla::kernel::g_memory.FindFunction(0x825FDBF8u)) {
        PPCContext nctx;
        nctx.r1 = ctx.r1;
        nctx.r13 = ctx.r13;
        nctx.fpscr = ctx.fpscr;
        nctx.r3.u64 = kUiCont;
        MCLA_LOG_WARN("FDBF8-REBUILD #{} obj=B7B41000 vt={:08X} arr={:08X} "
                      "cnt={}",
                      n, vt, arr, cnt);
        fn(nctx, mcla::kernel::g_memory.base);
      }
    } else if (isRscHead) {

      uint32_t rh[8] = {0};
      for (int i = 0; i < 8; ++i)
        (void)mem.ReadU32BE(kUiCont + static_cast<uint32_t>(i * 4), &rh[i]);
      MCLA_LOG_WARN("RSC-HEAD #{} @{:08X} [{:08X} {:08X} {:08X} {:08X} "
                    "{:08X} {:08X} {:08X} {:08X}]",
                    n, kUiCont, rh[0], rh[1], rh[2], rh[3], rh[4], rh[5],
                    rh[6], rh[7]);

      {

        struct Reb { uint32_t vbase, pbase, size; };
        Reb map[24] = {};
        int nmap = 0;
        uint32_t sc = 0;
        (void)mem.ReadU32BE(slotAddr + 1540, &sc);
        if (sc > 24) sc = 24;
        for (uint32_t si = 0; si < sc; ++si) {

          const uint32_t sAddr = slotAddr + 4 + si * 12;
          uint32_t vbase = 0, pbase = 0, size = 0;
          (void)mem.ReadU32BE(sAddr + 0, &vbase);
          (void)mem.ReadU32BE(sAddr + 4, &pbase);
          (void)mem.ReadU32BE(sAddr + 8, &size);
          if (MclaIsPstreamVirtual(vbase) && pbase != 0 &&
              size != 0 && size < 0x1000000u) {
            map[nmap++] = {vbase, pbase, size};
            if (nmap <= 20)
              MCLA_LOG_WARN("PSTREAM-MAP #{} s[{}] @{:08X} "
                            "v={:08X} p={:08X} sz={:08X}",
                            n, si, sAddr, vbase, pbase, size);
          }
        }

        s_mclaJobMapCount = nmap;
        for (int i = 0; i < nmap && i < kMclaRebaseMax; ++i) {
          s_mclaJobMap[i].vbase = map[i].vbase;
          s_mclaJobMap[i].pbase = map[i].pbase;
          s_mclaJobMap[i].size = map[i].size;
          MclaNoteJob2Pbase(map[i].pbase);
        }
        MclaRebuildAnswerMap();

        MclaPublishGuestRebaseTable();
        auto rebasePtr = [&](uint32_t p) -> uint32_t {
          if (!MclaIsPstreamVirtual(p)) return p;
          for (int i = 0; i < nmap; ++i) {
            if (p >= map[i].vbase && p < map[i].vbase + map[i].size)
              return map[i].pbase + (p - map[i].vbase);
          }
          return p;
        };

        uint32_t rewritten = 0;
        for (int i = 1; i < 8; ++i) {
          if (MclaIsPstreamVirtual(rh[i])) {
            const uint32_t np = rebasePtr(rh[i]);
            if (np != rh[i]) {
              (void)mem.WriteU32BE(kUiCont + static_cast<uint32_t>(i * 4), np);
              MCLA_LOG_WARN("RSC-REBASE #{} [{:08X}] {:08X} -> {:08X}", n,
                            kUiCont + static_cast<uint32_t>(i * 4), rh[i], np);
              rh[i] = np;
              ++rewritten;
            }
          }
        }
        MCLA_LOG_WARN("RSC-REBASE-DONE #{} nmap={} rewritten={}", n, nmap,
                      rewritten);

        {
          uint32_t nested = 0, scanned = 0;
          for (int i = 0; i < nmap; ++i) {
            const uint32_t pbase = map[i].pbase;
            const uint32_t size = map[i].size;
            if (pbase == 0 || size < 4 || size > 0x400000u)
              continue;
            for (uint32_t off = 0; off + 4 <= size; off += 4) {
              uint32_t v = 0;
              if (!mem.ReadU32BE(pbase + off, &v))
                break;
              ++scanned;
              if (!MclaIsPstreamVirtual(v))
                continue;
              const uint32_t np = rebasePtr(v);
              if (np != v) {
                (void)mem.WriteU32BE(pbase + off, np);
                if (nested < 16)
                  MCLA_LOG_WARN("RSC-NEST #{} [{:08X}] {:08X} -> {:08X}", n,
                                pbase + off, v, np);
                ++nested;
              }
            }
          }
          MCLA_LOG_WARN("RSC-NEST-DONE #{} scanned={} nested={}", n, scanned,
                        nested);
        }
      }

      {
        constexpr uint32_t kPreDests[] = {
            0xB7B41000u, 0xB7981000u, 0xB79A1000u,
            0xB7B61000u, 0xB7B71000u, 0xB79C1000u,
        };
        for (uint32_t d : kPreDests) {
          uint32_t w[8] = {0};
          for (int i = 0; i < 8; ++i)
            (void)mem.ReadU32BE(d + static_cast<uint32_t>(i * 4), &w[i]);
          const char *cls = "?";
          if (w[0] == 0xCDCDCDCDu)
            cls = "POISON";
          else if ((w[0] & 0xFFFF0000u) == 0x82080000u)
            cls = "swfC-obj";
          else if ((w[0] & 0xFFFFFF00u) == 0x44495500u ||
                   (w[0] & 0xFFFFFF00u) == 0x44365500u)
            cls = "RSC-res";
          else if (w[0] == 0)
            cls = "zero";
          MCLA_LOG_WARN("DEST-DUMP #{} @{:08X} [{}] "
                        "{:08X} {:08X} {:08X} {:08X} "
                        "{:08X} {:08X} {:08X} {:08X}",
                        n, d, cls, w[0], w[1], w[2], w[3], w[4], w[5], w[6],
                        w[7]);

          if (IsJob2UiDest(d) && (w[0] == 0xCDCDCDCDu || w[0] == 0)) {
            static uint32_t s_dumpSt = 0;
            if (s_dumpSt == 0)
              s_dumpSt = mem.Alloc(64, 16);
            (void)MclaForceServePkgForDest(d, s_dumpSt, true);
          }
        }
      }

      uint32_t arrNow = 0, arrC0 = 0;
      (void)mem.ReadU32BE(kUiCont + 12, &arrNow);
      if (arrNow != 0 && arrNow != 0xFFFFFFFFu && arrNow != 0xCDCDCDCDu)
        (void)mem.ReadU32BE(arrNow, &arrC0);
      if (arrC0 == 0xCDCDCDCDu || arrNow == 0 || arrNow == 0xCDCDCDCDu) {
        MCLA_LOG_WARN("RSC-PLACE-SKIP #{} arr={:08X} [arr]={:08X} "
                      "(dest never inflated â€” need B7B61000/B7B71000 "
                      "chunks)",
                      n, arrNow, arrC0);

        {
          static uint32_t s_skipCtx = 0;
          if (s_skipCtx == 0)
            s_skipCtx = mem.Alloc(64, 16);
          const int wrote = MclaJob2DecompressAndDistribute(ctx);
          MCLA_LOG_WARN("W25-SKIP-DIST #{} wrote={} arr={:08X}", n, wrote,
                        arrNow);
          if (wrote > 0 && s_skipCtx != 0) {
            MclaCompleteRscRebaseBeforePlace(kUiCont);
            if (auto *placeS =
                    mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
              MclaArmRebaseCtx(s_skipCtx);
              PPCContext pS;
              pS.r1 = ctx.r1;
              pS.r13 = ctx.r13;
              pS.fpscr = ctx.fpscr;
              pS.r3.u64 = kUiCont;
              pS.r4.u64 = s_skipCtx;
              placeS(pS, mcla::kernel::g_memory.base);
              uint32_t vtS = 0, arrS = 0, aS = 0;
              uint16_t cntS = 0;
              (void)mem.ReadU32BE(kUiCont + 0, &vtS);
              (void)mem.ReadU32BE(kUiCont + 12, &arrS);
              (void)mem.ReadU16BE(kUiCont + 16, &cntS);
              if (arrS && arrS != 0xCDCDCDCDu && arrS != 0xFFFFFFFFu)
                (void)mem.ReadU32BE(arrS, &aS);
              MCLA_LOG_WARN("W25-SKIP-PLACE-DONE #{} vt={:08X} arr={:08X} "
                            "[arr]={:08X} cnt={}",
                            n, vtS, arrS, aS, cntS);
            }
          }
        }
      } else if (auto *place =
                     mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
        static uint32_t s_rebaseCtx = 0;
        if (s_rebaseCtx == 0)
          s_rebaseCtx = mem.Alloc(64, 16);
        if (s_rebaseCtx != 0) {

          MclaCompleteRscRebaseBeforePlace(kUiCont);
          if (MclaPtrIsGateBad(arrC0))
            MCLA_LOG_WARN("RSC-PLACE-ARR-GATE #{} arr={:08X} [arr]={:08X} "
                          "â€” not in 0x50/0x60/0x80-B map; place will "
                          "delta-0 the walk",
                          n, arrNow, arrC0);

          {
            uint16_t cnt50 = 0;
            (void)mem.ReadU16BE(kUiCont + 50, &cnt50);
            const bool p24Live =
                MclaW32OpenConstructWalk(kUiCont, 0, false);
            if (cnt50 > 1 && !p24Live && (MclaPtrIsGateBad(arrC0) ||
                                          arrC0 == 0xCDCDCDCDu || arrC0 == 0))
            {
              (void)mem.WriteU16BE(kUiCont + 50, 1);
              MCLA_LOG_WARN("RSC-PLACE-CNT-GATE #{} obj=B7B41000 +50 {} -> 1",
                            n, cnt50);
            }
            else if (p24Live)
            {
              MCLA_LOG_WARN("RSC-PLACE-CNT-HOLD #{} obj=B7B41000 +50={} "
                            "p24Live=1 â€” keep guest construct walk",
                            n, cnt50);
            }
          }

          MclaArmRebaseCtx(s_rebaseCtx);
          PPCContext pctx;
          pctx.r1 = ctx.r1;
          pctx.r13 = ctx.r13;
          pctx.fpscr = ctx.fpscr;
          pctx.r3.u64 = kUiCont;
          pctx.r4.u64 = s_rebaseCtx;
          MCLA_LOG_WARN("RSC-PLACE #{} obj=B7B41000 rebaseCtx={:08X} "
                        "hdr={:08X}",
                        n, s_rebaseCtx, vt);
          place(pctx, mcla::kernel::g_memory.base);

          uint32_t vt2 = 0, arr2 = 0;
          uint16_t cnt2 = 0;
          (void)mem.ReadU32BE(kUiCont + 0, &vt2);
          (void)mem.ReadU32BE(kUiCont + 12, &arr2);
          (void)mem.ReadU16BE(kUiCont + 16, &cnt2);
          MCLA_LOG_WARN("RSC-PLACE-DONE #{} vt={:08X} arr={:08X} cnt={} "
                        "(want 8208xxxx)",
                        n, vt2, arr2, cnt2);

          if (MclaHeadIsPlaceVt(vt2))
            (void)MclaW30BindPstreamChildren(mem, kUiCont, 0);

          if (MclaHeadIsPlaceVt(vt2))
            MclaW31CensusBindPlace(mem, 0);

          {
            uint32_t kids[16] = {0}, kvts[16] = {0};
            const int nKids = MclaCensusSwfcChildren(mem, kids, kvts, 16);
            uint32_t arr0w = 0;
            if (arr2 && arr2 != 0xCDCDCDCDu && arr2 != 0xFFFFFFFFu)
              (void)mem.ReadU32BE(arr2, &arr0w);
            const bool arrGateBad =
                arr2 == 0 || arr2 == 0xCDCDCDCDu || arr2 == 0xFFFFFFFFu ||
                MclaPtrIsGateBad(arr0w) || arr0w == 0xCDCDCDCDu || arr0w == 0;
            const bool wantFeed = arrGateBad || nKids == 0;
            MCLA_LOG_WARN("W25-POSTPLACE-CENSUS #{} vt={:08X} arr={:08X} "
                          "[arr]={:08X} cnt={} nKids={} arrGateBad={} "
                          "wantFeed={}",
                          n, vt2, arr2, arr0w, cnt2, nKids,
                          arrGateBad ? 1 : 0, wantFeed ? 1 : 0);
            if (wantFeed) {
              const int wrote = MclaJob2DecompressAndDistribute(ctx);
              MCLA_LOG_WARN("W25-J2-DIST #{} wrote={}", n, wrote);
              if (wrote > 0) {

                MclaCompleteRscRebaseBeforePlace(kUiCont);
                uint32_t hdr0 = 0;
                (void)mem.ReadU32BE(kUiCont, &hdr0);
                if (auto *place2 =
                        mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
                  if (s_rebaseCtx != 0) {
                    MclaArmRebaseCtx(s_rebaseCtx);
                    PPCContext p2;
                    p2.r1 = ctx.r1;
                    p2.r13 = ctx.r13;
                    p2.fpscr = ctx.fpscr;
                    p2.r3.u64 = kUiCont;
                    p2.r4.u64 = s_rebaseCtx;
                    MCLA_LOG_WARN("W25-PLACE-AFTER-DIST #{} hdr={:08X} "
                                  "rebaseCtx={:08X}",
                                  n, hdr0, s_rebaseCtx);
                    place2(p2, mcla::kernel::g_memory.base);
                    uint32_t vt4 = 0, arr4 = 0, a0 = 0;
                    uint16_t cnt4 = 0;
                    (void)mem.ReadU32BE(kUiCont + 0, &vt4);
                    (void)mem.ReadU32BE(kUiCont + 12, &arr4);
                    (void)mem.ReadU16BE(kUiCont + 16, &cnt4);
                    if (arr4 && arr4 != 0xCDCDCDCDu &&
                        arr4 != 0xFFFFFFFFu)
                      (void)mem.ReadU32BE(arr4, &a0);
                    MCLA_LOG_WARN("W25-PLACE-AFTER-DIST-DONE #{} vt={:08X} "
                                  "arr={:08X} [arr]={:08X} cnt={}",
                                  n, vt4, arr4, a0, cnt4);

                    uint32_t kids2[16] = {0}, kvts2[16] = {0};
                    const int nk2 =
                        MclaCensusSwfcChildren(mem, kids2, kvts2, 16);
                    MCLA_LOG_WARN("W25-POSTDIST-CHILDREN #{} n={} ", n, nk2);

                    if (nk2 > 0 && arr4 != 0 && arr4 != 0xCDCDCDCDu &&
                        arr4 != 0xFFFFFFFFu) {
                      uint32_t a0b = 0;
                      (void)mem.ReadU32BE(arr4, &a0b);
                      bool arrHasReal = false;
                      for (int ki = 0; ki < nk2; ++ki)
                        if (a0b == kids2[ki])
                          arrHasReal = true;
                      if (!arrHasReal) {
                        for (int ki = 0; ki < nk2 && ki < 8; ++ki)
                          (void)mem.WriteU32BE(
                              arr4 + static_cast<uint32_t>(ki * 4),
                              kids2[ki]);
                        (void)mem.WriteU16BE(
                            kUiCont + 16,
                            static_cast<uint16_t>(nk2 > 8 ? 8 : nk2));
                        MCLA_LOG_WARN("W25-ARR-BIND #{} arr={:08X} n={} "
                                      "arr0={:08X}->{:08X} vt0={:08X}",
                                      n, arr4, nk2, a0b, kids2[0], kvts2[0]);
                        if (auto *place3 = mcla::kernel::g_memory.FindFunction(
                                0x825EF100u)) {
                          if (s_rebaseCtx != 0) {
                            MclaArmRebaseCtx(s_rebaseCtx);
                            PPCContext p3;
                            p3.r1 = ctx.r1;
                            p3.r13 = ctx.r13;
                            p3.fpscr = ctx.fpscr;
                            p3.r3.u64 = kUiCont;
                            p3.r4.u64 = s_rebaseCtx;
                            place3(p3, mcla::kernel::g_memory.base);
                          }
                        }
                        uint32_t vt5 = 0, arr5 = 0, a0c = 0;
                        uint16_t cnt5 = 0;
                        (void)mem.ReadU32BE(kUiCont + 0, &vt5);
                        (void)mem.ReadU32BE(kUiCont + 12, &arr5);
                        (void)mem.ReadU16BE(kUiCont + 16, &cnt5);
                        if (arr5 && arr5 != 0xCDCDCDCDu &&
                            arr5 != 0xFFFFFFFFu)
                          (void)mem.ReadU32BE(arr5, &a0c);
                        MCLA_LOG_WARN("W25-ARR-BIND-DONE #{} vt={:08X} "
                                      "arr={:08X} [arr]={:08X} cnt={}",
                                      n, vt5, arr5, a0c, cnt5);
                      }
                    }
                  }
                }
              }
            } else if (nKids > 0 && arrGateBad == false) {

              uint32_t a0b = 0;
              (void)mem.ReadU32BE(arr2, &a0b);
              bool arrHasReal = false;
              for (int ki = 0; ki < nKids; ++ki)
                if (a0b == kids[ki])
                  arrHasReal = true;
              if (!arrHasReal) {
                for (int ki = 0; ki < nKids && ki < 8; ++ki)
                  (void)mem.WriteU32BE(
                      arr2 + static_cast<uint32_t>(ki * 4), kids[ki]);
                (void)mem.WriteU16BE(
                    kUiCont + 16,
                    static_cast<uint16_t>(nKids > 8 ? 8 : nKids));
                MCLA_LOG_WARN("W25-ARR-BIND-EARLY #{} arr={:08X} n={} "
                              "arr0={:08X}->{:08X}",
                              n, arr2, nKids, a0b, kids[0]);
              }
            }
          }

          if (arr2 != 0 && arr2 != 0xCDCDCDCDu && arr2 != 0xFFFFFFFFu) {
            static const char *kCls[] = {"zero", "poison", "swfC", "rsc",
                                         "ptr", "other"};
            uint32_t realKids[8] = {0};
            uint32_t realVts[8] = {0};
            int nReal = 0;
            for (int ci = 0; ci < 8; ++ci) {
              uint32_t child = 0, cvt = 0;
              (void)mem.ReadU32BE(arr2 + static_cast<uint32_t>(ci * 4),
                                  &child);

              const bool childPtr =
                  child >= 0x80000000u && child < 0xC0000000u &&
                  child != 0xCDCDCDCDu && child != 0xFFFFFFFFu;
              if (childPtr)
                (void)mem.ReadU32BE(child, &cvt);
              const char *cls = "zero";
              if (child == 0)
                cls = kCls[0];
              else if (child == 0xCDCDCDCDu || child == 0xFFFFFFFFu)
                cls = kCls[1];
              else if (childPtr && (cvt & 0xFFFF0000u) == 0x82080000u)
                cls = kCls[2];
              else if (childPtr && ((cvt & 0xFFFFFF00u) == 0x44495500u ||
                                    (cvt & 0xFFFFFF00u) == 0x44365500u))
                cls = kCls[3];
              else if (child >= 0x80000000u)
                cls = kCls[4];
              else
                cls = kCls[5];
              MCLA_LOG_WARN("PLACE-CHILD #{} arr={:08X}[{}]={:08X} "
                            "vt={:08X} cls={}",
                            n, arr2, ci, child, cvt, cls);
              if (childPtr && (cvt & 0xFFFF0000u) == 0x82080000u &&
                  nReal < 8) {
                realKids[nReal] = child;
                realVts[nReal] = cvt;
                ++nReal;
                uint32_t cw[6] = {0};
                for (int k = 0; k < 6; ++k)
                  (void)mem.ReadU32BE(
                      child + static_cast<uint32_t>(k * 4), &cw[k]);
                MCLA_LOG_WARN("PLACE-REALCHILD #{} ptr={:08X} vt={:08X} "
                              "[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                              n, child, cvt, cw[0], cw[1], cw[2], cw[3],
                              cw[4], cw[5]);
              }
            }

            bool arrFixed = false;
            if (nReal > 0) {
              uint32_t a0 = 0;
              (void)mem.ReadU32BE(arr2, &a0);
              const bool arr0LooksReal = (a0 >= 0x80000000u &&
                                          a0 < 0xC0000000u &&
                                          a0 != 0xCDCDCDCDu &&
                                          a0 != 0xFFFFFFFFu &&
                                          a0 == realKids[0]);
              const bool needFix =
                  !arr0LooksReal || cnt2 != static_cast<uint16_t>(nReal);
              MCLA_LOG_WARN("PLACE-ARR-PRE #{} arr={:08X} nReal={} cnt={} "
                            "arr0={:08X} needFix={}",
                            n, arr2, nReal, cnt2, a0, needFix ? 1 : 0);
              if (needFix) {
                for (int ci = 0; ci < nReal; ++ci)
                  (void)mem.WriteU32BE(
                      arr2 + static_cast<uint32_t>(ci * 4), realKids[ci]);
                (void)mem.WriteU16BE(kUiCont + 16,
                                     static_cast<uint16_t>(nReal));
                arrFixed = true;
                MCLA_LOG_WARN("PLACE-ARR-FIX #{} arr={:08X} nReal={} "
                              "cnt {} -> {} (compact real 8208xxxx to front; "
                              "arr[0]={:08X} vt={:08X})",
                              n, arr2, nReal, cnt2, nReal, realKids[0],
                              realVts[0]);
              }
            }
            const bool anyReal = nReal > 0;
            uint32_t xsfHits = 0;
            {
              std::lock_guard<std::mutex> lk(g_xsfMtx);
              for (const auto &kv : g_xsfToc)
                xsfHits += kv.second.bodyHits;
            }

            if (arrFixed) {
              static std::atomic<uint32_t> s_arrFixRerun{0};
              const uint32_t rn = s_arrFixRerun.fetch_add(1) + 1;
              if (rn <= 3) {
                MCLA_LOG_WARN("PLACE-ARR-RERUN #{} arr={:08X} xsfHits={} â€” "
                              "re-dispatch 825EF100 after ARR-FIX compact",
                              rn, arr2, xsfHits);
                if (auto *place2 =
                        mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
                  if (s_rebaseCtx != 0) {
                    MclaArmRebaseCtx(s_rebaseCtx);
                    PPCContext p2;
                    p2.r1 = ctx.r1;
                    p2.r13 = ctx.r13;
                    p2.fpscr = ctx.fpscr;
                    p2.r3.u64 = kUiCont;
                    p2.r4.u64 = s_rebaseCtx;
                    place2(p2, mcla::kernel::g_memory.base);
                    uint32_t vt3 = 0, arr3 = 0, a0 = 0, a1 = 0;
                    uint16_t cnt3 = 0;
                    (void)mem.ReadU32BE(kUiCont + 0, &vt3);
                    (void)mem.ReadU32BE(kUiCont + 12, &arr3);
                    (void)mem.ReadU16BE(kUiCont + 16, &cnt3);
                    if (arr3 != 0 && arr3 != 0xCDCDCDCDu &&
                        arr3 != 0xFFFFFFFFu) {
                      (void)mem.ReadU32BE(arr3 + 0, &a0);
                      (void)mem.ReadU32BE(arr3 + 4, &a1);
                    }
                    MCLA_LOG_WARN("PLACE-ARR-RERUN-DONE #{} vt={:08X} "
                                  "arr={:08X} cnt={} arr[0]={:08X} "
                                  "arr[1]={:08X}",
                                  rn, vt3, arr3, cnt3, a0, a1);
                  }
                }
              }
            }

            if (s_rebaseCtx != 0 && g_mclaNestedPlaceN > 0) {
              if (auto *placeN =
                      mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
                static std::atomic<uint32_t> s_nestedPlaceRun{0};
                const int nCand = g_mclaNestedPlaceN;
                int dispatched = 0, converted = 0, skipped = 0;
                int alreadySwfC = 0, notFamily = 0, isRoot = 0;
                std::string census;
                for (int i = 0; i < nCand && dispatched < 12; ++i) {
                  const uint32_t nobj = g_mclaNestedPlaceObj[i];
                  if (nobj == 0)
                    continue;
                  uint32_t nvt = 0, nf4 = 0, narr = 0;
                  uint16_t ncnt = 0;
                  (void)mem.ReadU32BE(nobj + 0, &nvt);
                  (void)mem.ReadU32BE(nobj + 4, &nf4);
                  (void)mem.ReadU32BE(nobj + 12, &narr);
                  (void)mem.ReadU16BE(nobj + 16, &ncnt);
                  if (census.size() < 240)
                    census += fmt::format(" {:08X}:{:08X}", nobj, nvt);

                  if (nobj == kUiCont) {
                    ++skipped;
                    ++isRoot;
                    continue;
                  }
                  const bool already =
                      (nvt & 0xFFF00000u) == 0x82000000u;
                  const bool family =
                      (nvt & 0xFFFFu) == 0x5500u ||
                      (nvt & 0xFFFFFF00u) == 0xC4445500u ||
                      (nvt & 0xFFFFFF00u) == 0xD0815500u ||
                      (nvt & 0xFFFFFF00u) == 0x44495500u ||
                      (nvt & 0xFFFFFF00u) == 0x44365500u;
                  if (already) {
                    ++skipped;
                    ++alreadySwfC;
                    continue;
                  }
                  if (!family) {
                    ++skipped;
                    ++notFamily;
                    continue;
                  }
                  MclaArmRebaseCtx(s_rebaseCtx);
                  PPCContext p3;
                  p3.r1 = ctx.r1;
                  p3.r13 = ctx.r13;
                  p3.fpscr = ctx.fpscr;
                  p3.r3.u64 = nobj;
                  p3.r4.u64 = s_rebaseCtx;
                  MCLA_LOG_WARN("NESTED-PLACE-RERUN #{} obj={:08X} "
                                "vt={:08X} +4={:08X} arr={:08X} cnt={} "
                                "â€” re-dispatch 825EF100 as place-root",
                                dispatched + 1, nobj, nvt, nf4, narr, ncnt);
                  placeN(p3, mcla::kernel::g_memory.base);
                  uint32_t nvt2 = 0, narr2 = 0;
                  uint16_t ncnt2 = 0;
                  (void)mem.ReadU32BE(nobj + 0, &nvt2);
                  (void)mem.ReadU32BE(nobj + 12, &narr2);
                  (void)mem.ReadU16BE(nobj + 16, &ncnt2);
                  const bool nowSwfC =
                      (nvt2 & 0xFFFF0000u) == 0x82080000u;
                  if (nowSwfC)
                    ++converted;
                  MCLA_LOG_WARN("NESTED-PLACE-RERUN-DONE #{} obj={:08X} "
                                "vt={:08X}->{:08X} arr={:08X} cnt={} "
                                "converted={}",
                                dispatched + 1, nobj, nvt, nvt2, narr2,
                                ncnt2, nowSwfC ? 1 : 0);
                  ++dispatched;
                }
                const uint32_t np =
                    s_nestedPlaceRun.fetch_add(1) + 1;
                if (np <= 3)
                  MCLA_LOG_WARN("NESTED-PLACE-SUMMARY #{} cands={} "
                                "dispatched={} converted={} skipped={} "
                                "(alreadySwfC={} notFamily={} isRoot={}) "
                                "vtCensus:{}",
                                np, nCand, dispatched, converted, skipped,
                                alreadySwfC, notFamily, isRoot, census);
              }
            }
            if (!anyReal && cnt2 <= 1) {
              static std::atomic<uint32_t> s_placeRerun{0};
              const uint32_t rn = s_placeRerun.fetch_add(1) + 1;
              if (rn <= 3) {
                MCLA_LOG_WARN("PLACE-RERUN #{} cnt={} xsfHits={} â€” re-dispatch "
                              "825EF100 (children still stub)",
                              rn, cnt2, xsfHits);
                if (auto *place2 =
                        mcla::kernel::g_memory.FindFunction(0x825EF100u)) {
                  if (s_rebaseCtx != 0) {
                    MclaArmRebaseCtx(s_rebaseCtx);
                    PPCContext p2;
                    p2.r1 = ctx.r1;
                    p2.r13 = ctx.r13;
                    p2.fpscr = ctx.fpscr;
                    p2.r3.u64 = kUiCont;
                    p2.r4.u64 = s_rebaseCtx;
                    place2(p2, mcla::kernel::g_memory.base);
                    uint32_t vt3 = 0, arr3 = 0;
                    uint16_t cnt3 = 0;
                    (void)mem.ReadU32BE(kUiCont + 0, &vt3);
                    (void)mem.ReadU32BE(kUiCont + 12, &arr3);
                    (void)mem.ReadU16BE(kUiCont + 16, &cnt3);
                    MCLA_LOG_WARN("PLACE-RERUN-DONE #{} vt={:08X} arr={:08X} "
                                  "cnt={}",
                                  rn, vt3, arr3, cnt3);
                  }
                }
              }
            }
          }
        }
      }
    } else if (n <= 8) {
      MCLA_LOG_WARN("FDBF8-REBUILD-SKIP #{} vt={:08X} (still poison)", n, vt);
    }

    if (n == 2) {
      constexpr uint32_t kDests[] = {
          0xB7B41000u, 0xB7981000u, 0xB79A1000u,
          0xB7B61000u, 0xB7B71000u, 0xB79C1000u,
      };
      for (uint32_t d : kDests) {
        uint32_t w[8] = {0};
        for (int i = 0; i < 8; ++i)
          (void)mem.ReadU32BE(d + static_cast<uint32_t>(i * 4), &w[i]);

        const char *cls = "?";
        if (w[0] == 0xCDCDCDCDu)
          cls = "POISON";
        else if ((w[0] & 0xFFFF0000u) == 0x82080000u)
          cls = "swfC-obj";
        else if ((w[0] & 0xFFFFFF00u) == 0x44495500u ||
                 (w[0] & 0xFFFFFF00u) == 0x44365500u)
          cls = "RSC-res";
        else if (w[0] == 0)
          cls = "zero";
        MCLA_LOG_WARN("DEST-DUMP #{} @{:08X} [{}] "
                      "{:08X} {:08X} {:08X} {:08X} "
                      "{:08X} {:08X} {:08X} {:08X}",
                      n, d, cls, w[0], w[1], w[2], w[3], w[4], w[5], w[6],
                      w[7]);
      }
    }
  }

  if (n == 1) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t bufPtr = 0;
    (void)mem.ReadU32BE(slotAddr + 8, &bufPtr);
    uint32_t sz = s_maxInflateOut.load();
    if (bufPtr == 0 || bufPtr == 0xCDCDCDCDu)
      bufPtr = 0xA47FD000u;
    if (sz < 16)
      sz = 0x20000;
    DumpBufHead("STAR-GLOW-SEED", bufPtr);
    if (!BufLooksLikeRgxa(bufPtr)) {
      uint32_t seedHead = 0;
      (void)mem.ReadU32BE(bufPtr, &seedHead);
      MCLA_LOG_WARN("STAR-GLOW-SEED #{} buf={:08X} size={} - not rgxa, "
                    "skip insert reason=PACK-NOT-A-CONTAINER head={:08X} "
                    "cls={} (fallback serves rage_im)",
                    n, bufPtr, sz, seedHead, MclaClassifyHead(seedHead));
    } else {
      static const char *kShaderNames[] = {
          "fxl_final/star_glow.fxc",
          "dcl/star_glow.dcl",
          "star_glow.dcl",
          "shaders/star_glow.fxc",
          "fxl_final/star_glow",
          "star_glow",
      };
      int ins = 0;
      for (const char *nm : kShaderNames)
        if (EmbeddedListInsert(nm, bufPtr, sz))
          ++ins;
      MCLA_LOG_WARN("STAR-GLOW-SEED #{} buf={:08X} size={} inserted={}", n,
                    bufPtr, sz, ins);
    }
  }

  if (n <= 16 || (n % 500) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t ctxBase = slotAddr;
    uint32_t streamCnt2 = 0;
    mem.ReadU32BE(ctxBase + 1540, &streamCnt2);
    MCLA_LOG_INFO("POST-EXEC sub_821BC140 #{} slot={:08X} streamCnt={}",
                  n, ctxBase, streamCnt2);
  }
}

PPC_FUNC_IMPL(__imp__sub_821BC910);
static std::atomic<uint32_t> s_hBC910in{0};
static std::atomic<uint32_t> s_hBC910out{0};
extern "C" void __imp__sub_821BC910(PPCContext &, uint8_t *); PPC_FUNC(sub_821BC910) { if (MclaPureVa(0x821BC910u)) { MclaPureCall(0x821BC910u, __imp__sub_821BC910, ctx, base); return; }
  const uint32_t n = s_hBC910in.fetch_add(1) + 1;
  const uint32_t arg = ctx.r3.u32;
  const uint32_t qBase = 0x82849518u + arg * 24948u;
  if (n <= 8)
    MCLA_LOG_INFO("RINGB-CONSUMER sub_821BC910 ENTER #{} arg={:08X} "
                  "q={:08X} waitH@+6154 r1={:08X} tid={:08X}",
                  n, arg, qBase, ctx.r1.u32, GetCurrentThreadId());

  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t popIdx = 0, cnt = 0, waitH = 0;
    (void)mem.ReadU32BE(qBase + 0x6164, &popIdx);
    (void)mem.ReadU32BE(qBase + 0x6168, &cnt);
    (void)mem.ReadU32BE(qBase + 0x616C, &waitH);
    MCLA_LOG_INFO("RINGB-CONSUMER PRE #{} q={:08X} popIdx={} cnt={} "
                  "waitH={:08X} tid={:08X}",
                  n, qBase, popIdx, cnt, waitH, GetCurrentThreadId());

    if ((popIdx & 7u) == 0u) {
      const uint32_t rec = qBase + popIdx * 1556u;
      uint32_t flag1548 = 0xDEADBEEFu, tagAt0 = 0xDEADBEEFu;
      const bool okFlag = mem.ReadU32BE(rec + 1548u, &flag1548);
      (void)mem.ReadU32BE(rec, &tagAt0);
      MCLA_LOG_WARN("RINGB-SLOT #{} q={:08X} popIdx={} cnt={} rec={:08X} "
                    "tag0={:08X} flag1548={:08X} ok={} tid={:08X}",
                    n, qBase, popIdx, cnt, rec, tagAt0, flag1548, okFlag ? 1 : 0,
                    GetCurrentThreadId());
    }
  }
  __imp__sub_821BC910(ctx, base);
  const uint32_t d = s_hBC910out.fetch_add(1) + 1;

  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t w0 = 0, p0 = 0, c0 = 0, h0 = 0, w1 = 0, p1 = 0, c1 = 0, h1 = 0;
    (void)mem.ReadU32BE(0x82849518u + 0x6160, &w0);
    (void)mem.ReadU32BE(0x82849518u + 0x6164, &p0);
    (void)mem.ReadU32BE(0x82849518u + 0x6168, &c0);
    (void)mem.ReadU32BE(0x82849518u + 0x616C, &h0);
    (void)mem.ReadU32BE(0x82849518u + 0x6174 + 0x6160, &w1);
    (void)mem.ReadU32BE(0x82849518u + 0x6174 + 0x6164, &p1);
    (void)mem.ReadU32BE(0x82849518u + 0x6174 + 0x6168, &c1);
    (void)mem.ReadU32BE(0x82849518u + 0x6174 + 0x616C, &h1);
    MCLA_LOG_INFO("RINGB-CONSUMER CYCLE #{} r3={:08X} q0 w/p/c/h={}/{}/{}/{:08X} "
                  "q1 w/p/c/h={}/{}/{}/{:08X} tid={:08X} (empty-pop/exit)",
                  d, ctx.r3.u32, w0, p0, c0, h0, w1, p1, c1, h1,
                  GetCurrentThreadId());
  }
}

PPC_FUNC_IMPL(__imp__sub_821BC868);
static std::atomic<uint32_t> s_hBC868{0};
extern "C" void __imp__sub_821BC868(PPCContext &, uint8_t *); PPC_FUNC(sub_821BC868) { if (MclaPureVa(0x821BC868u)) { MclaPureCall(0x821BC868u, __imp__sub_821BC868, ctx, base); return; }
  const uint32_t n = s_hBC868.fetch_add(1) + 1;
  const uint32_t q = ctx.r3.u32;
  __imp__sub_821BC868(ctx, base);

  if (n <= 16 || (n % 2000) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t wIdx = 0, pIdx = 0, cnt = 0, relH = 0;
    const bool okW = mem.ReadU32BE(q + 0x6160, &wIdx);
    const bool okP = mem.ReadU32BE(q + 0x6164, &pIdx);
    const bool okC = mem.ReadU32BE(q + 0x6168, &cnt);
    const bool okR = mem.ReadU32BE(q + 0x616C, &relH);
    uint32_t slotCb = 0, slotTag = 0;
    const uint32_t slot = q + wIdx * 1556u;
    (void)mem.ReadU32BE(slot + 0x60C, &slotCb);
    (void)mem.ReadU32BE(slot + 0, &slotTag);

    char chain[160] = {0};
    size_t off = 0;
    uint32_t sp = ctx.r1.u32;
    for (int f = 0; f < 5 && sp != 0 && off + 16 < sizeof(chain); ++f) {
      uint32_t back = 0, lrA = 0, lrB = 0;
      if (!mem.ReadU32BE(sp, &back) || back == 0 || back <= sp) break;
      (void)mem.ReadU32BE(back - 8, &lrA);
      (void)mem.ReadU32BE(back + 4, &lrB);
      off += static_cast<size_t>(snprintf(chain + off, sizeof(chain) - off,
                                          " f%d=%08X/%08X", f, lrA, lrB));
      sp = back;
    }

    {
      uint32_t arb = 0;
      if (mem.ReadU32BE(0x8283D190u + 52u, &arb) && arb >= 0x80000000u &&
          arb < 0xE0000000u) {
        char snap[224] = {0};
        size_t soff = 0;
        for (uint32_t r = 0; r < 6u && soff + 24 < sizeof(snap); ++r) {
          uint32_t w0 = 0, w4 = 0, w24 = 0;
          (void)mem.ReadU32BE(arb + r * 28u + 0u, &w0);
          (void)mem.ReadU32BE(arb + r * 28u + 4u, &w4);
          (void)mem.ReadU32BE(arb + r * 28u + 24u, &w24);
          soff += static_cast<size_t>(snprintf(snap + soff, sizeof(snap) - soff,
                                               " [%u %08X/%u/%08X]", r, w0, w4, w24));
        }
        MCLA_LOG_WARN("F469-RECSNAP #{} tag={} slot={:08X} base={:08X} records{}",
                      n, slotTag, slot, arb, snap);
      F483Add(g_f483Pushed, g_f483PushN, slotTag);
      }
    }
    MCLA_LOG_INFO(
        "PUSH sub_821BC868 #{} q={:08X} wIdx={}{} pIdx={}{} cnt={}{} "
        "relH={:08X}{} slot={:08X} tag={:08X} cb={:08X}{} "
        "lr={:08X} tid={:08X} chain[{}]",
        n, q, wIdx, okW ? "" : "?", pIdx, okP ? "" : "?", cnt, okC ? "" : "?",
        relH, okR ? "" : "?", slot, slotTag, slotCb, slotCb ? "" : "(EMPTY)",
        ctx.lr, GetCurrentThreadId(), chain);
  }
}

PPC_FUNC_IMPL(__imp__sub_821C31B8);
static std::atomic<uint32_t> s_hC31B8{0};
extern "C" void __imp__sub_821C31B8(PPCContext &, uint8_t *); PPC_FUNC(sub_821C31B8) { if (MclaPureVa(0x821C31B8u)) { MclaPureCall(0x821C31B8u, __imp__sub_821C31B8, ctx, base); return; }
  const uint32_t n = s_hC31B8.fetch_add(1) + 1;
  if (n <= 16 || (n % 500) == 0)
    MCLA_LOG_INFO("COMPLETE sub_821C31B8 #{} a0={:08X} a1={:08X} a2={:08X} "
                  "a3={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  static_cast<uint32_t>(ctx.lr));
  __imp__sub_821C31B8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821C9108);
static std::atomic<uint32_t> s_hC9108{0};
extern "C" void __imp__sub_821C9108(PPCContext &, uint8_t *); PPC_FUNC(sub_821C9108) { if (MclaPureVa(0x821C9108u)) { MclaPureCall(0x821C9108u, __imp__sub_821C9108, ctx, base); return; }
  const uint32_t n = s_hC9108.fetch_add(1) + 1;
  const uint32_t h = ctx.r3.u32;
  if (n <= 40 || (n % 500) == 0)
    MCLA_LOG_INFO("RELSEMA sub_821C9108 #{} h={:08X} lr={:08X}", n, h,
                  static_cast<uint32_t>(ctx.lr));
  F370SemaRow("RELEASE", h, 0, static_cast<uint32_t>(ctx.lr));
  __imp__sub_821C9108(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_824569C8);
static std::atomic<uint32_t> s_h569C8{0};
extern "C" void __imp__sub_824569C8(PPCContext &, uint8_t *); PPC_FUNC(sub_824569C8) { if (MclaPureVa(0x824569C8u)) { MclaPureCall(0x824569C8u, __imp__sub_824569C8, ctx, base); return; }
  const uint32_t n = s_h569C8.fetch_add(1) + 1;
  constexpr uint32_t kBlk = 0x827D3738u;
  const uint32_t lr = ctx.lr;
  uint32_t ev52 = 0, dl128 = 0, dl132 = 0, f184 = 0, f188 = 0, f196 = 0;
  uint32_t f200 = 0, f208 = 0, f212 = 0, cbTarget = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(kBlk + 52, &ev52);
    (void)mem.ReadU32BE(kBlk + 128, &dl128);
    (void)mem.ReadU32BE(kBlk + 132, &dl132);
    (void)mem.ReadU32BE(kBlk + 184, &f184);
    (void)mem.ReadU32BE(kBlk + 188, &f188);
    (void)mem.ReadU32BE(kBlk + 196, &f196);
    (void)mem.ReadU32BE(kBlk + 200, &f200);
    (void)mem.ReadU32BE(kBlk + 208, &f208);
    (void)mem.ReadU32BE(kBlk + 212, &f212);
    uint32_t cbStruct = 0;
    if (mem.ReadU32BE(0x82945A80u + 16, &cbStruct) && cbStruct != 0) {
      (void)mem.ReadU32BE(cbStruct, &cbTarget);
    }
  }
  MCLA_LOG_WARN("WORKER sub_824569C8 #{} lr={:08X} ev={:08X} dl={:08X}/{:08X} "
         "f184={} f188={:08X} f196={:08X} f200={:08X} f208={:08X} f212={:08X} "
         "cbt={:08X}",
         n, lr, ev52, dl128, dl132, f184 != 0, f188, f196, f200, f208, f212,
         cbTarget);
  __imp__sub_824569C8(ctx, base);
}

constexpr uint32_t kF98Head = 12;
constexpr uint32_t kF98EdgeHead = 32;
PPC_FUNC_IMPL(__imp__sub_82412F98);
static std::atomic<uint32_t> s_h12F98{0};
static std::atomic<uint32_t> s_f98Supp{0};
static std::atomic<uint32_t> s_f98Mism{0};
static std::atomic<uint32_t> s_f98Edge{0};
static std::atomic<uint32_t> s_f98WasMism{0};
PPC_FUNC(sub_82412F98) {
  FN_FIRE("gpu_device:sub_82412F98");
  static const bool s_honor = []() {
    const char *e = std::getenv("MCLA_FENCE_HONOR");
    return e && *e && std::strcmp(e, "0") != 0;
  }();
  static const bool s_diag = []() {
    const char *e = std::getenv("MCLA_FENCE_DIAG");
    return e && e[0] == '1';
  }();
  if (!s_honor && !s_diag) {
    ctx.r3.u64 = 0;
    return;
  }

  const uint32_t n = s_h12F98.fetch_add(1) + 1;

  const uint32_t dev = ctx.r3.u32;
  uint32_t actualDev = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev, &actualDev);
  }

  uint32_t need = 0, subctx = 0, pub = 0;
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(dev + 8, &need);
    if (actualDev != 0 && mem.ReadU32BE(actualDev + 10896, &subctx) &&
        subctx != 0)
      (void)mem.ReadU32BE(subctx, &pub);
  }

  const bool mism = (need != pub);
  const uint32_t mismTotal = mism ? s_f98Mism.fetch_add(1) + 1 : s_f98Mism.load();
  const bool wasMism = s_f98WasMism.exchange(mism ? 1u : 0u) != 0u;
  const bool speak = (n <= kF98Head) || ((n % 200u) == 0u);
  const uint32_t supp = speak ? 0u : (s_f98Supp.fetch_add(1) + 1);
  if (speak) {
    MCLA_LOG_WARN("F98-SKIP #{} frame={:08X} dev={:08X} lr={:08X} need={} sub={:08X} pub={} "
                  "suppressed={} mismatch={}", n, dev, actualDev, ctx.lr,
                  need, subctx, pub, supp, mismTotal);
  }
  if (mism && !wasMism) {
    const uint32_t e = s_f98Edge.fetch_add(1) + 1;
    if (e <= kF98EdgeHead)
      MCLA_LOG_WARN("F98-MISMATCH rising #{:03} total={} frame={:08X} need={} pub={} "
                    "sub={:08X} lr={:08X}", e, mismTotal, dev, need, pub, subctx,
                    ctx.lr);
  }

  if (n <= 10) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t tlsBlock = dev + 0x14C;
    uint32_t tlsFence = 0, tlsCp = 0;
    mem.ReadU32BE(tlsBlock + 88, &tlsCp);
    mem.ReadU32BE(tlsBlock + 332, &tlsFence);
    MCLA_LOG_WARN("F98-TLS dev={:08X} tlsBlock={:08X} cpPtr={:08X} fencePoll={:08X}",
        dev, tlsBlock, tlsCp, tlsFence);
  }
  {
    static const uint32_t s_cap = []() {
      const char *e = std::getenv("MCLA_FENCE_HONOR_CAP");
      return (e && *e) ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : 20000u;
    }();
    thread_local uint32_t t_busy = 0;
    if (s_honor && mism && t_busy < s_cap) {
      ++t_busy;
      static std::atomic<uint32_t> s_hn{0};
      const uint32_t h = s_hn.fetch_add(1) + 1;
      if (h <= 16 || (h % 5000) == 0)
        MCLA_LOG_WARN("F98-HONOR busy #{} need={} pub={} capHit=0", h, need, pub);
      ctx.r3.u64 = 1;
      return;
    }
    if (s_honor && t_busy >= s_cap) {
      static std::atomic<uint32_t> s_cn{0};
      if (s_cn.fetch_add(1) < 16)
        MCLA_LOG_WARN("F98-HONOR cap released need={} pub={}", need, pub);
    }
    t_busy = 0;
  }
  ctx.r3.u64 = 0;
}

PPC_FUNC_IMPL(__imp__sub_821E5F48);
static std::atomic<uint32_t> s_h5F48{0};
extern "C" void __imp__sub_821E5F48(PPCContext &, uint8_t *); PPC_FUNC(sub_821E5F48) { if (MclaPureVa(0x821E5F48u)) { MclaPureCall(0x821E5F48u, __imp__sub_821E5F48, ctx, base); return; }
  const uint32_t n = s_h5F48.fetch_add(1) + 1;
  if (n <= 48 || (n % 200) == 0)
    MCLA_LOG_INFO("REQ sub_821E5F48 #{} a0={:08X} a1={:08X} a2={:08X} "
                  "a3={:08X} a4={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  ctx.r7.u32, static_cast<uint32_t>(ctx.lr));

  {
    const uint32_t dPtr = ctx.r7.u32, iPtr = ctx.r6.u32;
    if (dPtr >= 0x80000000u && dPtr < 0xE0000000u &&
        dPtr != 0xCDCDCDCDu && iPtr >= 0x80000000u && iPtr < 0xE0000000u) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      uint32_t dw[6] = {0}, iw[4] = {0};
      for (int i = 0; i < 6; ++i)
        (void)mem.ReadU32BE(dPtr + i * 4, &dw[i]);
      for (int i = 0; i < 4; ++i)
        (void)mem.ReadU32BE(iPtr + i * 4, &iw[i]);
      MCLA_LOG_WARN("REQ-DESC #{} D={:08X}[{:08X} {:08X} {:08X} {:08X} {:08X} "
                    "{:08X}] I={:08X}[{:08X} {:08X} {:08X} {:08X}] lr={:08X}",
                    n, dPtr, dw[0], dw[1], dw[2], dw[3], dw[4], dw[5],
                    iPtr, iw[0], iw[1], iw[2], iw[3],
                    static_cast<uint32_t>(ctx.lr));
    }
  }
  static const bool s_cs = [] { const char* e = std::getenv("MCLA_TEMP_CSTREAM"); return e && e[0] == '1'; }();
  if (s_cs) {
    auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
    auto str = [&](uint32_t a) { std::string o; for (uint32_t i = 0; a && i < 160; ++i) { uint8_t c = 0; if (!gm.ReadU8(a + i, &c) || !c) break; o += static_cast<char>(c); } return o; };
    const std::string nm = str(ctx.r3.u32), ex = str(ctx.r4.u32);
    const uint32_t lr = static_cast<uint32_t>(ctx.lr), desc = ctx.r7.u32;
    extern uint64_t CsAllocBytes();
    const uint64_t b0 = CsAllocBytes();
    __imp__sub_821E5F48(ctx, base);
    static std::atomic<uint64_t> s_cum{0};
    const uint32_t k = static_cast<uint32_t>((CsAllocBytes() - b0) >> 10);
    MCLA_LOG_ERROR("CSTREAM #{} {}.{} KiB={} ret={:#x} lr={:08X} cumKiB={}", n, nm, ex, k, ctx.r3.u32, lr, s_cum.fetch_add(k) + k);
    return;
  }
  __imp__sub_821E5F48(ctx, base);
}

static std::atomic<uint32_t> s_h5C78{0};
PPC_FUNC_IMPL(__imp__sub_821E5C78);

static std::atomic<uint32_t> s_pbE2940Arg0{0};
static std::atomic<uint32_t> s_pbE2940Arg1{0};
extern "C" void __imp__sub_821E5C78(PPCContext &, uint8_t *); PPC_FUNC(sub_821E5C78) { if (MclaPureVa(0x821E5C78u)) { MclaPureCall(0x821E5C78u, __imp__sub_821E5C78, ctx, base); return; }
  const uint32_t n = s_h5C78.fetch_add(1) + 1;
  const uint32_t a0 = ctx.r5.u32, a1 = ctx.r6.u32, cnt = ctx.r7.u32;
  const uint32_t lrc = static_cast<uint32_t>(ctx.lr);
  if (lrc == 0x821E29ACu) {
    s_pbE2940Arg0.store(a0);
    s_pbE2940Arg1.store(a1);
  }
  if (n <= 24 || (n % 200) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t a0w = 0, a1w = 0;
    if (a0 >= 0x80000000u && a0 < 0xE0000000u) (void)mem.ReadU32BE(a0, &a0w);
    if (a1 >= 0x80000000u && a1 < 0xE0000000u) (void)mem.ReadU32BE(a1, &a1w);

    char s0[40] = {0}, s1[40] = {0};
    if (a0 >= 0x80000000u && a0 < 0xE0000000u)
      for (int i = 0; i < 32; ++i) {
        uint8_t c = 0;
        if (!mem.ReadBytes(a0 + i, &c, 1) || c == 0 || c > 0x7E) break;
        s0[i] = static_cast<char>(c);
      }
    if (a1 >= 0x80000000u && a1 < 0xE0000000u)
      for (int i = 0; i < 24; ++i) {
        uint8_t c = 0;
        if (!mem.ReadBytes(a1 + i, &c, 1) || c == 0 || c > 0x7E) break;
        s1[i] = static_cast<char>(c);
      }
    MCLA_LOG_WARN("E5C78-C #{} arg0={:08X}[\"{}\"] arg1={:08X}[\"{}\"] "
                  "count={} lr={:08X}",
                  n, a0, s0, a1, s1, cnt, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821E5C78(ctx, base);
}

static std::atomic<uint32_t> s_h5E58{0};
PPC_FUNC_IMPL(__imp__sub_821E5E58);
extern "C" void __imp__sub_821E5E58(PPCContext &, uint8_t *); PPC_FUNC(sub_821E5E58) { if (MclaPureVa(0x821E5E58u)) { MclaPureCall(0x821E5E58u, __imp__sub_821E5E58, ctx, base); return; }
  const uint32_t n = s_h5E58.fetch_add(1) + 1;
  const uint32_t iPtr = ctx.r3.u32, dPtr = ctx.r4.u32;
  if (iPtr >= 0x80000000u && iPtr < 0xE0000000u &&
      dPtr >= 0x80000000u && dPtr < 0xE0000000u &&
      (n <= 16 || (n % 50) == 0)) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t iw[4] = {0}, dw[8] = {0};
    for (int i = 0; i < 4; ++i) (void)mem.ReadU32BE(iPtr + i * 4, &iw[i]);
    for (int i = 0; i < 8; ++i) (void)mem.ReadU32BE(dPtr + i * 4, &dw[i]);
    MCLA_LOG_WARN("ENQ-D #{} I={:08X}[{:08X} {:08X} {:08X} {:08X}] "
                  "D={:08X}[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "{:08X}] r5={:08X} r6={:08X} lr={:08X}",
                  n, iPtr, iw[0], iw[1], iw[2], iw[3], dPtr, dw[0], dw[1],
                  dw[2], dw[3], dw[4], dw[5], dw[6], dw[7], ctx.r5.u32,
                  ctx.r6.u32, static_cast<uint32_t>(ctx.lr));
  }

  if (kPathBEnqueueUI && iPtr >= 0x80000000u && iPtr < 0xE0000000u) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t slotWord = 0;
    (void)mem.ReadU32BE(iPtr + 0, &slotWord);
    const uint32_t slot = slotWord & 0x7FFFu;
    uint32_t recBase = 0;
    if (mem.ReadU32BE(0x8283D190u + 52u, &recBase) && recBase >= 0x80000000u &&
        recBase < 0xE0000000u) {
      const uint32_t rec = recBase + slot * 28u;
      uint32_t r4 = 0, r24 = 0;
      (void)mem.ReadU32BE(rec + 4, &r4);
      (void)mem.ReadU32BE(rec + 24, &r24);
      uint32_t seedLen = 0;
      switch (r24) {
        case 0x64CB0000u: seedLen = 0x00022EDDu; break;
        case 0x64980000u: seedLen = 0x00104449u; break;
        case 0x64CA3000u: seedLen = 0x00004B89u; break;
        case 0x6496F000u: seedLen = 0x000073D7u; break;
        default: break;
      }
      if (r4 == 0 && seedLen != 0) {
        (void)mem.WriteU32BE(rec + 4, seedLen);
        MCLA_LOG_WARN("PATHB-SEED #{} slot={} rec={:08X} +24={:08X} +4:0â†’{:08X}",
                      n, slot, rec, r24, seedLen);
      }
    }
  }
  __imp__sub_821E5E58(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821E5C78);
PPC_FUNC_IMPL(__imp__sub_821BC7A0);
PPC_FUNC_IMPL(__imp__sub_821E5E58);
PPC_FUNC_IMPL(__imp__sub_821FDD50);
PPC_FUNC_IMPL(__imp__sub_821E2940);
static std::atomic<uint32_t> s_hE2940{0};

std::atomic<uint32_t> g_carsResCat{0};
extern "C" void __imp__sub_821E2940(PPCContext &, uint8_t *); PPC_FUNC(sub_821E2940) { if (MclaPureVa(0x821E2940u)) { MclaPureCall(0x821E2940u, __imp__sub_821E2940, ctx, base); return; }
  if (MclaNoHostServe(4)) { __imp__sub_821E2940(ctx, base); return; }
  const uint32_t n = s_hE2940.fetch_add(1) + 1;
  const uint32_t structPtr = ctx.r3.u32;
  const uint32_t pathPtr = ctx.r4.u32;
  const uint32_t paramR5 = ctx.r5.u32;
  const uint32_t countR6 = ctx.r6.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  char pathName[kGuestPathBuf] = {0};
  if (pathPtr != 0 && pathPtr != 0xCDCDCDCDu) {
    MclaReadGuestPath(pathName, sizeof(pathName), pathPtr);
    MclaSanitizePath(pathName, sizeof(pathName));
    static const bool s_cb = [] { const char* e = std::getenv("MCLA_TEMP_CARS_BUDDY"); return e && e[0] == '1'; }();
    if (s_cb) g_carsResCat.store(std::strstr(pathName, "/vehicle/") ? 1u : std::strstr(pathName, "/city/") ? 2u : std::strstr(pathName, "/character/") ? 3u : std::strstr(pathName, "/ui/") ? 4u : 5u, std::memory_order_relaxed);
  }

  const bool isUiContainer =
      lr >= 0x821FE520u && lr <= 0x821FE5D4u && countR6 == 27 &&
      pathPtr != 0 && pathPtr != 0xCDCDCDCDu;
  __imp__sub_821E2940(ctx, base);
  uint32_t handle = 0xFFFFFFFFu;
  if (structPtr != 0 && structPtr != 0xCDCDCDCDu) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(structPtr + 4, &handle);
  }
  if (n <= 8 || (n % 100) == 0) {
    MCLA_LOG_WARN("UI-OPEN sub_821E2940 #{} struct={:08X} path='{}' "
                  "r5={:08X} -> handle={:08X} ret={:08X} lr={:08X}",
                  n, structPtr, pathName, paramR5,
                  handle, ctx.r3.u32, lr);
  }

  const bool fromUiOpenLoop = lr >= 0x821FE520u && lr <= 0x821FE5D4u;
  if (kPathBEnqueueUI && fromUiOpenLoop && countR6 == 27 &&
      handle != 0xFFFFFFFFu && handle != 0xCDCDCDCDu &&
      pathPtr != 0 && pathPtr != 0xCDCDCDCDu) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    static uint32_t s_pb2Stack = 0;
    if (s_pb2Stack == 0) {
      const uint32_t raw = mem.Alloc(0x800, 16);
      s_pb2Stack = raw ? (raw + 0x700u) : 0u;
    }
    const uint32_t outSlot = mem.Alloc(8, 16);
    if (s_pb2Stack && outSlot) {
      (void)mem.WriteU32BE(outSlot, 0);
      (void)mem.WriteU32BE(outSlot + 4, 0);
      PPCContext f{};
      f.r1.u64 = s_pb2Stack;
      f.r13.u64 = mcla::boot::HostSynthR13();
      f.r3.u64 = outSlot;

      const uint32_t sArg0 = s_pbE2940Arg0.load();
      const uint32_t sArg1 = s_pbE2940Arg1.load();
      f.r4.u64 = (sArg0 != 0 && sArg0 != 0xCDCDCDCDu) ? sArg0 : pathPtr;
      f.r5.u64 = (sArg1 != 0 && sArg1 != 0xCDCDCDCDu) ? sArg1 : paramR5;
      f.r6.u64 = countR6;
      f.r7.u64 = 0;

      {
        const uint32_t pk = MclaUiXsfPkgForPath(pathName);
        s_pendingUiPkg.store(pk);
        MCLA_LOG_WARN("PATHB-PKGPEND #{} path='{}' pending_pkg={:08X}", n,
                      pathName, pk);
      }
      f.lr = 0x821FE6ECu;
      __imp__sub_821FDD50(f, base);

      {
        const uint32_t pkEnq = MclaUiXsfPkgForPath(pathName);
        const uint32_t uncEnq = pkEnq != 0u ? MclaUiXsfUnc(pkEnq) : 0u;
        uint32_t passes = 1u;

        uint32_t primH = 0;
        (void)mem.ReadU32BE(outSlot, &primH);
        for (uint32_t p = 1u; p < passes; ++p) {
          const uint32_t slotX = mem.Alloc(8, 16);
          if (!slotX)
            break;
          (void)mem.WriteU32BE(slotX, 0);
          (void)mem.WriteU32BE(slotX + 4, 0);
          s_pendingUiPkg.store(pkEnq);
          PPCContext g = f;
          g.r3.u64 = slotX;
          __imp__sub_821FDD50(g, base);
          s_pendingUiPkg.store(0);
          uint32_t h0 = 0, h1 = 0;
          (void)mem.ReadU32BE(slotX, &h0);
          (void)mem.ReadU32BE(slotX + 4, &h1);
          MCLA_LOG_WARN("PATHB-ENQ-EXTRA #{} pass={} pkg={:08X} unc={} "
                        "prim={:08X} ret={:08X} out=[{:08X} {:08X}]",
                        n, p, pkEnq, uncEnq, primH, g.r3.u32, h0, h1);
        }
      }

      s_pendingUiPkg.store(0);
      uint32_t o0 = 0, o1 = 0;
      (void)mem.ReadU32BE(outSlot, &o0);
      (void)mem.ReadU32BE(outSlot + 4, &o1);
      MCLA_LOG_WARN("PATHB2 #{} path='{}' handle={:08X} -> FDD50 ret={:08X} "
                    "out=[{:08X} {:08X}] arg0used={:08X}",
                    n, pathName, handle, f.r3.u32, o0, o1, (uint32_t)f.r4.u32);

      {
        uint32_t bootObj = 0;
        if (mem.ReadU32BE(0x8288B9E8u, &bootObj) && bootObj >= 0x80000000u &&
            bootObj < 0xE0000000u) {
          uint32_t d[5] = {0, 0, 0, 0, 0};
          for (int k = 0; k < 5; ++k)
            (void)mem.ReadU32BE(bootObj + 88u + 4u * static_cast<uint32_t>(k), &d[k]);
          static std::atomic<uint32_t> s_f361{0};
          const uint32_t f1 = s_f361.fetch_add(1) + 1;

          uint32_t alloc17000 = 0, alloc17000Real = 0, sing = 0;

          (void)mem.ReadU32BE(0x82A6D810u, &alloc17000);
          (void)mem.ReadU32BE(0x8286D810u, &alloc17000Real);
          (void)mem.ReadU32BE(0x8287E26Cu, &sing);
          if (f1 <= 4)
            MCLA_LOG_WARN("F361-BOOTOBJ #{} obj={:08X} desc[+88..+104]={:08X} {:08X} "
                          "{:08X} {:08X} {:08X} want+92=82131008 got+92={:08X} "
                          "[82A6D810 alloc17000]={:08X} [8287E26C]={:08X} "
                          "[8286D810 real]={:08X}",
                          f1, bootObj, d[0], d[1], d[2], d[3], d[4], d[1], alloc17000,
                          sing, alloc17000Real);
        } else {
          static std::atomic<uint32_t> s_f361bad{0};
          if (s_f361bad.fetch_add(1) + 1 <= 4)
            MCLA_LOG_WARN("F361-BOOTOBJ [0x8288B9E8]={:08X} not a guest pointer", bootObj);
        }
      }

      uint32_t recBase = 0;
      uint32_t pbPkgOff = 0;
      if (mem.ReadU32BE(0x8283D190u + 52u, &recBase) &&
          recBase >= 0x80000000u && recBase < 0xE0000000u) {
        for (uint32_t h = 0; h < 12u; ++h) {
          const uint32_t rec = recBase + (h & 0x7FFFu) * 28u;
          uint32_t w0 = 0, w4 = 0, w8 = 0, w12 = 0, w16 = 0, w20 = 0, w24 = 0;
          (void)mem.ReadU32BE(rec + 0, &w0);
          (void)mem.ReadU32BE(rec + 4, &w4);
          (void)mem.ReadU32BE(rec + 8, &w8);
          (void)mem.ReadU32BE(rec + 12, &w12);
          (void)mem.ReadU32BE(rec + 16, &w16);
          (void)mem.ReadU32BE(rec + 20, &w20);
          (void)mem.ReadU32BE(rec + 24, &w24);
          if (h == (handle & 0x7FFFu))
            pbPkgOff = w24;
          if (w4 != 0 || w8 != 0 || w24 != 0)
            MCLA_LOG_WARN("PATHB-REC #{} id={} rec={:08X} w0={:08X} +4={:08X} "
                          "+8={:08X} +12={:08X} +16={:08X} +20={:08X} "
                          "+24={:08X}{}",
                          n, h, rec, w0, w4, w8, w12, w16, w20, w24,
                          (h == (handle & 0x7FFFu)) ? " <==ENQ" : "");
        }
      }

      if (kF468AlignRecordIndex && pbPkgOff != 0u) {
        auto &amem = mcla::kernel::GuestMemoryHeap::Instance();
        uint32_t arb = 0;
        if (amem.ReadU32BE(0x8283D190u + 52u, &arb) && arb >= 0x80000000u &&
            arb < 0xE0000000u) {
          const uint32_t hIdx = handle & 0x7FFFu;
          const uint32_t srcRec = arb + hIdx * 28u;
          uint32_t tag = 0;
          for (uint32_t c = 1; c <= 8u && tag == 0u; ++c) {
            const uint32_t sl = 0x82849518u + c * 1556u;
            uint32_t st = 0, cb = 0;
            if (!amem.ReadU32BE(sl + 0, &st) || st != c)
              continue;
            if (!amem.ReadU32BE(sl + 0x60Cu, &cb) || cb == 0u)
              continue;
            uint32_t sw0 = 0;
            (void)amem.ReadU32BE(arb + c * 28u, &sw0);
            if (sw0 == handle) {
              tag = c;
              break;
            }
            if (sw0 == 0u || tag == 0u) {
              tag = c;
              break;
            }
          }
          const uint32_t dstRec = arb + (tag & 0x7FFFu) * 28u;
          uint32_t s[7] = {0, 0, 0, 0, 0, 0, 0};
          uint32_t d[7] = {0, 0, 0, 0, 0, 0, 0};
          bool rok = true, dok = true;
          for (uint32_t i = 0; i < 7u; ++i) {
            rok = amem.ReadU32BE(srcRec + i * 4u, &s[i]) && rok;
            dok = amem.ReadU32BE(dstRec + i * 4u, &d[i]) && dok;
          }
          static std::atomic<uint32_t> s_468{0};
          const uint32_t an = s_468.fetch_add(1) + 1;
          if (tag != 0u && tag != hIdx && rok && dok && s[6] == pbPkgOff &&
              (d[6] == 0u || d[6] == pbPkgOff)) {
            bool wrote = true;
            for (uint32_t i = 0; i < 7u; ++i)
              wrote = amem.WriteU32BE(dstRec + i * 4u, s[i]) && wrote;
            MCLA_LOG_WARN(
                "F468-ALIGN #{} handle={:08X} hIdx={} tag={} src={:08X} "
                "dst={:08X} pkgoff={:08X} remain={} wrote={} dstWasPkg={:08X}",
                an, handle, hIdx, tag, srcRec, dstRec, pbPkgOff, s[1], wrote,
                d[6]);
          } else {
            MCLA_LOG_WARN(
                "F468-ALIGN-SKIP #{} handle={:08X} hIdx={} tag={} readsOk={}/{} "
                "srcPkg={:08X} wantPkg={:08X} dstPkg={:08X}",
                an, handle, hIdx, tag, rok, dok, s[6], pbPkgOff, d[6]);
          }
        }
      }

      {
        const uint32_t uiDest = o0;

        static constexpr bool kF511PreferPathBinding = true;
        const uint32_t pathPkg =
            kF511PreferPathBinding ? MclaUiXsfPkgForPath(pathName) : 0u;
        const uint32_t bindPkg = pathPkg != 0u ? pathPkg : pbPkgOff;
        const bool boundByPath = pathPkg != 0u && pathPkg != pbPkgOff;
        if (uiDest >= 0xB0000000u && uiDest < 0xC0000000u &&
            bindPkg >= 0x1000u && bindPkg < 0x80000000u) {
          std::lock_guard<std::mutex> lk(g_destPkgMtx);
          g_destPkgOff[uiDest] = bindPkg;
          g_destPkgWalk[uiDest] = 0;
          g_pkgUsed[bindPkg] = uiDest;
          MCLA_LOG_WARN("PATHB-PKGFIX #{} path='{}' dest={:08X} -> off={:08X} "
                        "(pre-empted AssignPackageForDest guess){}",
                        n, pathName, uiDest, bindPkg,
                        boundByPath ? " [F-510 record disagreed]" : "");
        } else {
          MCLA_LOG_WARN("PATHB-PKGFIX-SKIP #{} path='{}' dest={:08X} off={:08X} "
                        "(implausible)",
                        n, pathName, uiDest, bindPkg);
        }
      }
    } else {
      MCLA_LOG_WARN("PATHB2-SKIP #{} alloc failed stack={:08X} out={:08X}", n,
                    s_pb2Stack, outSlot);
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_822C0980);
static std::atomic<uint32_t> s_h822C0980Gate{0};
PPC_FUNC(sub_822C0980) {
  FN_FIRE("gpu_device:sub_822C0980");
  const uint32_t n = s_h822C0980Gate.fetch_add(1) + 1;

  if (n <= 8 || (n % 200) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t go = 0, p64 = 0, p68 = 0, p72 = 0, vp = 0, ov = 0, v24 = 0;
    uint32_t inh = 0, mgr = 0;
    (void)mem.ReadU32BE(0x8288B9ACu, &go);
    if (go != 0u) {
      (void)mem.ReadU32BE(go + 64u, &p64);
      (void)mem.ReadU32BE(go + 68u, &p68);
      (void)mem.ReadU32BE(go + 72u, &p72);
    }
    (void)mem.ReadU32BE(0x8288E6F0u, &inh);
    (void)mem.ReadU32BE(0x82830998u, &mgr);
    (void)mem.ReadU32BE(0x82839D70u, &vp);
    if (vp != 0u) {
      (void)mem.ReadU32BE(vp + 0u, &ov);
      if (ov != 0u) (void)mem.ReadU32BE(ov + 24u, &v24);
    }
    MCLA_LOG_WARN("GFx-GATE #{} gateObj={:08X} +64={:08X} +68={:08X} "
                  "+72={:08X} gate={} inh={:08X} mgr={:08X} "
                  "vtPtr={:08X} objVt={:08X} vt+24={:08X} lr={:08X}",
                  n, go, p64, p68, p72, (p72 > 0) ? 1 : 0, inh, mgr,
                  vp, ov, v24, static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_822C0980(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821EBCF0);
static std::atomic<uint32_t> s_hEBCF0{0};
extern "C" void __imp__sub_821EBCF0(PPCContext &, uint8_t *); PPC_FUNC(sub_821EBCF0) { if (MclaPureVa(0x821EBCF0u)) { MclaPureCall(0x821EBCF0u, __imp__sub_821EBCF0, ctx, base); return; }
  const uint32_t n = s_hEBCF0.fetch_add(1) + 1;
  if (n <= 8 || (n % 500) == 0)
    MCLA_LOG_WARN("GFX-TABLE-DISP sub_821EBCF0 #{} r3={:08X} r4={:08X} "
                  "r10={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r10.u32,
                  static_cast<uint32_t>(ctx.lr));
  __imp__sub_821EBCF0(ctx, base);
}

static std::atomic<uint32_t> s_hE7420{0}, s_hF5AA0{0}, s_h69F8C0{0}, s_h69FCC8{0};
PPC_FUNC_IMPL(__imp__sub_821E7420);
extern "C" void __imp__sub_821E7420(PPCContext &, uint8_t *); PPC_FUNC(sub_821E7420) { if (MclaPureVa(0x821E7420u)) { MclaPureCall(0x821E7420u, __imp__sub_821E7420, ctx, base); return; }
  const uint32_t n = s_hE7420.fetch_add(1) + 1;
  if (n <= 6) MCLA_LOG_WARN("GFXDISP-CALLER 821E7420 #{} r3={:08X} lr={:08X}",
                             n, ctx.r3.u32, (uint32_t)ctx.lr);
  __imp__sub_821E7420(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_821F5AA0);
extern "C" void __imp__sub_821F5AA0(PPCContext &, uint8_t *); PPC_FUNC(sub_821F5AA0) { if (MclaPureVa(0x821F5AA0u)) { MclaPureCall(0x821F5AA0u, __imp__sub_821F5AA0, ctx, base); return; }
  const uint32_t n = s_hF5AA0.fetch_add(1) + 1;
  if (n <= 6) MCLA_LOG_WARN("GFXDISP-CALLER 821F5AA0 #{} r3={:08X} lr={:08X}",
                            n, ctx.r3.u32, (uint32_t)ctx.lr);
  __imp__sub_821F5AA0(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_8269F8C0);
extern "C" void __imp__sub_8269F8C0(PPCContext &, uint8_t *); PPC_FUNC(sub_8269F8C0) { if (MclaNoHostServe(32)) { __imp__sub_8269F8C0(ctx, base); return; }
  const uint32_t n = s_h69F8C0.fetch_add(1) + 1;
  if (n <= 6) MCLA_LOG_WARN("GFXDISP-CALLER 8269F8C0 #{} r3={:08X} lr={:08X}",
                            n, ctx.r3.u32, (uint32_t)ctx.lr);
  __imp__sub_8269F8C0(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_8269FCC8);
extern "C" void __imp__sub_8269FCC8(PPCContext &, uint8_t *); PPC_FUNC(sub_8269FCC8) { if (MclaNoHostServe(32)) { __imp__sub_8269FCC8(ctx, base); return; }
  const uint32_t n = s_h69FCC8.fetch_add(1) + 1;
  if (n <= 6) MCLA_LOG_WARN("GFXDISP-CALLER 8269FCC8 #{} r3={:08X} lr={:08X}",
                            n, ctx.r3.u32, (uint32_t)ctx.lr);
  __imp__sub_8269FCC8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821E5FD0);
static std::atomic<uint32_t> s_h5FD0{0};
extern "C" void __imp__sub_821E5FD0(PPCContext &, uint8_t *); PPC_FUNC(sub_821E5FD0) { if (MclaPureVa(0x821E5FD0u)) { MclaPureCall(0x821E5FD0u, __imp__sub_821E5FD0, ctx, base); return; }
  const uint32_t n = s_h5FD0.fetch_add(1) + 1;
  if (n <= 12 || (n % 200) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    char chain[160] = {0};
    size_t off = 0;
    uint32_t sp = ctx.r1.u32;
    for (int f = 0; f < 6 && sp != 0 && off + 16 < sizeof(chain); ++f) {
      uint32_t back = 0, lrA = 0, lrB = 0;
      if (!mem.ReadU32BE(sp, &back) || back == 0 || back <= sp) break;
      (void)mem.ReadU32BE(back - 8, &lrA);
      (void)mem.ReadU32BE(back + 4, &lrB);
      off += static_cast<size_t>(snprintf(chain + off, sizeof(chain) - off,
                                          " f%d=%08X/%08X", f, lrA, lrB));
      sp = back;
    }
    MCLA_LOG_INFO("ASYNC-REQ sub_821E5FD0 #{} a0={:08X} a1={:08X} "
                  "a2={:08X} a3={:08X} lr={:08X} chain[{}]",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  static_cast<uint32_t>(ctx.lr), chain);
  }
  __imp__sub_821E5FD0(ctx, base);
}

static void LogMsgChain(const char *tag, uint32_t n, uint32_t a0,
                        const PPCContext &c) {
  if (n > 16 && (n % 200) != 0) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  char chain[128] = {0};
  size_t off = 0;
  uint32_t sp = c.r1.u32;
  for (int f = 0; f < 5 && sp != 0 && off + 16 < sizeof(chain); ++f) {
    uint32_t back = 0, lrA = 0, lrB = 0;
    if (!mem.ReadU32BE(sp, &back) || back == 0 || back <= sp) break;
    (void)mem.ReadU32BE(back - 8, &lrA);
    (void)mem.ReadU32BE(back + 4, &lrB);
    off += static_cast<size_t>(snprintf(chain + off, sizeof(chain) - off,
                                        " f%d=%08X/%08X", f, lrA, lrB));
    sp = back;
  }
  uint32_t sing = 0;
  (void)mem.ReadU32BE(0x8287E26Cu, &sing);
  MCLA_LOG_WARN("MSGCHAIN {} #{} a0={:08X} [8287E26C]={:08X} lr={:08X} chain[{}]",
                tag, n, a0, sing, static_cast<uint32_t>(c.lr), chain);
}

PPC_FUNC_IMPL(__imp__sub_822F38C0);
static std::atomic<uint32_t> s_hF38C0{0};
PPC_FUNC(sub_822F38C0) {
  FN_FIRE("gpu_device:sub_822F38C0");
  const uint32_t n = s_hF38C0.fetch_add(1) + 1;
  LogMsgChain("creator-822F38C0", n, ctx.r3.u32, ctx);
  __imp__sub_822F38C0(ctx, base);
  uint32_t pub = 0;
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(0x8287E26Cu, &pub);
  MCLA_LOG_WARN("MSGCHAIN creator-822F38C0 #{} RET [8287E26C]={:08X}", n, pub);
}

PPC_FUNC_IMPL(__imp__sub_823045E0);
static std::atomic<uint32_t> s_h045E0{0};
PPC_FUNC(sub_823045E0) {
  FN_FIRE("gpu_device:sub_823045E0");
  LogMsgChain("consumer-823045E0", s_h045E0.fetch_add(1) + 1, ctx.r3.u32, ctx);
  __imp__sub_823045E0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_822F1518);
static std::atomic<uint32_t> s_hF1518{0};
PPC_FUNC(sub_822F1518) {
  FN_FIRE("gpu_device:sub_822F1518");
  const uint32_t n = s_hF1518.fetch_add(1) + 1;
  static const bool s_todOn = [] {
    const char* e = std::getenv("MCLA_FIXED_TOD");
    return e && *e;
  }();
  static const float s_todVal = [] {
    const char* e = std::getenv("MCLA_FIXED_TOD");
    return e && *e ? std::strtof(e, nullptr) : 0.0f;
  }();
  if (n <= 8 || (n % 100) == 0) {
    float f1 = static_cast<float>(ctx.f1.f64), f2 = static_cast<float>(ctx.f2.f64);
    MCLA_LOG_WARN("FIXED-TOD #{} this={:08X} f1={:.4f} f2={:.4f}", n, ctx.r3.u32, f1, f2);
  }
  if (s_todOn) {
    ctx.f1.f64 = static_cast<double>(s_todVal);
    ctx.f2.f64 = static_cast<double>(s_todVal);
  }
  __imp__sub_822F1518(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_822F3BD8);
static std::atomic<uint32_t> s_hF3BD8{0};
PPC_FUNC(sub_822F3BD8) {
  FN_FIRE("gpu_device:sub_822F3BD8");

  LogMsgChain("faulting-822F3BD8", s_hF3BD8.fetch_add(1) + 1, ctx.r3.u32, ctx);
  __imp__sub_822F3BD8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_823047D8);
static std::atomic<uint32_t> s_h047D8{0};
PPC_FUNC(sub_823047D8) {
  FN_FIRE("gpu_device:sub_823047D8");
  const uint32_t n = s_h047D8.fetch_add(1) + 1;
  LogMsgChain("init-823047D8", n, ctx.r3.u32, ctx);

  __imp__sub_823047D8(ctx, base);
  MCLA_LOG_DEBUG("TEMP-47D8-RET #{} ret={:08X}", n, ctx.r3.u32);
}

PPC_FUNC_IMPL(__imp__sub_8260C560);
static std::atomic<uint32_t> s_h60C560{0};
extern "C" void __imp__sub_8260C560(PPCContext &, uint8_t *); PPC_FUNC(sub_8260C560) { if (MclaNoHostServe(32)) { __imp__sub_8260C560(ctx, base); return; }
  const uint32_t n = s_h60C560.fetch_add(1) + 1;
  if (MclaUnskip("8260C560")) {
    __imp__sub_8260C560(ctx, base);
    MCLA_LOG_DEBUG("UNSKIP-8260C560 lr={:08X} ret={:08X}", static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
    return;
  }
  MCLA_LOG_WARN("FIX-8260C560 #{} lr={:08X} r3={:08X} (returning 0, skipping memory-scan loop)",
                n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
  ctx.r3.u32 = 0;
  return;
}

#define MCLA_C2EA8_TRACE(sym)                                                       \
  PPC_FUNC_IMPL(__imp__##sym);                                                       \
  static std::atomic<uint32_t> s_c2t_##sym{0};                                      \
  PPC_FUNC(sym) {                                                                   \
    const uint32_t lr = static_cast<uint32_t>(ctx.lr);                               \
    const bool mine = (lr >= 0x822C2EA8u && lr < 0x822C3400u);                      \
    if (mine) {                                                                     \
      const uint32_t n = s_c2t_##sym.fetch_add(1) + 1;                               \
      MCLA_LOG_WARN("C2EA8-ENTER #{} {} lr={:08X} r3={:08X} tid={:08X}",             \
                    n, #sym, lr, ctx.r3.u32, GetCurrentThreadId());                  \
    }                                                                                \
    __imp__##sym(ctx, base);                                                        \
    if (mine)                                                                       \
      MCLA_LOG_WARN("C2EA8-EXIT  {} lr={:08X} ret={:08X}", #sym, lr, ctx.r3.u32);    \
  }

MCLA_C2EA8_TRACE(sub_822D2130)

PPC_FUNC_IMPL(__imp__sub_8238EC00);
static std::atomic<uint32_t> s_c2_8ec00{0};
PPC_FUNC(sub_8238EC00) {
  FN_FIRE("gpu_device:sub_8238EC00");
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  const bool mine = (lr >= 0x822C2EA8u && lr < 0x822C3400u);
  if (mine) {
    const uint32_t n = s_c2_8ec00.fetch_add(1) + 1;
    const uint32_t tbl = 0x828CCE98u;
    uint32_t tblBase = 0, tgt0 = 0;
    uint16_t count = 0;
    (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(tbl, &tblBase);
    (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU16BE(tbl + 4, &count);
    if (tblBase != 0) (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(tblBase, &tgt0);
    MCLA_LOG_WARN("C2EA8-8EC00 #{} lr={:08X} r3={:08X} tbl={:08X} tblBase={:08X} "
                  "count={} tgt0={:08X} tid={:08X}",
                  n, lr, ctx.r3.u32, tbl, tblBase, count, tgt0, GetCurrentThreadId());
    __imp__sub_8238EC00(ctx, base);
    MCLA_LOG_WARN("C2EA8-8EC00-EXIT #{} ret={:08X}", n, ctx.r3.u32);
    return;
  }
  __imp__sub_8238EC00(ctx, base);
}

static void AuditCityTblHeader(const char *tag, uint32_t n, uint32_t lr) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t base = 0;
  uint16_t count = 0;
  (void)mem.ReadU32BE(0x828CCE98u, &base);
  (void)mem.ReadU16BE(0x828CCE9Cu, &count);
  MCLA_LOG_WARN("CITY-TBL {} #{} lr={:08X} tbl=828CCE98 base={:08X} count={}", tag,
                n, lr, base, count);
}

PPC_FUNC_IMPL(__imp__sub_822D4878);
static std::atomic<uint32_t> s_aud_22D4878{0};
PPC_FUNC(sub_822D4878) {
  FN_FIRE("gpu_device:sub_822D4878");
  const uint32_t n = s_aud_22D4878.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("CITY-TBL T1-ENTER #{} lr={:08X} r3={:08X}", n, lr, ctx.r3.u32);
  __imp__sub_822D4878(ctx, base);

  static const uint32_t s_fixedSeed = [] {
    const char* e = std::getenv("MCLA_FIXED_SEED");
    return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 0u;
  }();
  static const bool s_seedOn = [] {
    const char* e = std::getenv("MCLA_FIXED_SEED");
    return e && *e;
  }();
  if (s_seedOn && s_fixedSeed != 0u) {
    auto &gm = mcla::kernel::GuestMemoryHeap::Instance();

    const uint32_t seed = s_fixedSeed;
    const uint32_t st0 = seed;
    const uint32_t st1 = ((seed << 16) | (seed >> 16)) ^ seed;
    gm.WriteU32BE(0x82860890u, st0); gm.WriteU32BE(0x82860894u, st1);
    gm.WriteU32BE(0x82860880u, st0); gm.WriteU32BE(0x82860884u, st1);
    MCLA_LOG_WARN("FIXED-SEED applied seed={:#x} st0={:#x} st1={:#x}", seed, st0, st1);
  }
  AuditCityTblHeader("T1-EXIT", n, lr);
}

PPC_FUNC_IMPL(__imp__sub_8238A878);
static std::atomic<uint32_t> s_aud_23A878{0};
PPC_FUNC(sub_8238A878) {
  FN_FIRE("gpu_device:sub_8238A878");
  const uint32_t n = s_aud_23A878.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("CITY-TBL LOAD-ENTER #{} lr={:08X}", n, lr);
  __imp__sub_8238A878(ctx, base);
  AuditCityTblHeader("LOAD-EXIT", n, lr);
}

PPC_FUNC_IMPL(__imp__sub_8238A7D0);
static std::atomic<uint32_t> s_aud_23A7D0{0};
PPC_FUNC(sub_8238A7D0) {
  FN_FIRE("gpu_device:sub_8238A7D0");
  const uint32_t n = s_aud_23A7D0.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("CITY-TBL TOK-ENTER #{} lr={:08X}", n, lr);
  __imp__sub_8238A7D0(ctx, base);
  AuditCityTblHeader("TOK-EXIT", n, lr);
}

PPC_FUNC_IMPL(__imp__sub_8238A700);
static std::atomic<uint32_t> s_aud_23A700{0};
PPC_FUNC(sub_8238A700) {
  FN_FIRE("gpu_device:sub_8238A700");
  const uint32_t n = s_aud_23A700.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("CITY-TBL PUSH-ENTER #{} lr={:08X} r3={:08X} r4={:08X}", n, lr,
                ctx.r3.u32, ctx.r4.u32);
  __imp__sub_8238A700(ctx, base);
  AuditCityTblHeader("PUSH-EXIT", n, lr);
}
MCLA_C2EA8_TRACE(sub_82388908)
MCLA_C2EA8_TRACE(sub_823DBAE8)
MCLA_C2EA8_TRACE(sub_823DBBC8)
MCLA_C2EA8_TRACE(sub_825029B0)
MCLA_C2EA8_TRACE(sub_82502C58)
MCLA_C2EA8_TRACE(sub_821FE648)
MCLA_C2EA8_TRACE(sub_822CBB30)
MCLA_C2EA8_TRACE(sub_826B5A70)
MCLA_C2EA8_TRACE(sub_822BFE30)
MCLA_C2EA8_TRACE(sub_822BFEB0)
MCLA_C2EA8_TRACE(sub_821FD980)
MCLA_C2EA8_TRACE(sub_823DC018)
#undef MCLA_C2EA8_TRACE

PPC_FUNC_IMPL(__imp__sub_822C2EA8);
static std::atomic<uint32_t> s_hC2EA8{0};
PPC_FUNC(sub_822C2EA8) {
  FN_FIRE("gpu_device:sub_822C2EA8");
  const uint32_t nC = s_hC2EA8.fetch_add(1) + 1;
  LogMsgChain("parent-822C2EA8", nC, ctx.r3.u32, ctx);
  if (nC <= 8)
    MCLA_LOG_WARN("F363-C2EA8 #{} ENTER tid={:08X} r3={:08X} r4={:08X} [8287E26C]={:08X}",
                  nC, GetCurrentThreadId(), ctx.r3.u32, ctx.r4.u32,
                  [] {
                    uint32_t v = 0;
                    (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(0x8287E26Cu, &v);
                    return v;
                  }());
  __imp__sub_822C2EA8(ctx, base);
  if (nC <= 8)
    MCLA_LOG_WARN("F363-C2EA8 #{} RETURN tid={:08X} r3={:08X}", nC, GetCurrentThreadId(),
                  ctx.r3.u32);
}

static void LogBisect(const char *tag, uint32_t n, const PPCContext &c) {
  if (n > 8) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t mgr = 0, res = 0, sing = 0;
  (void)mem.ReadU32BE(0x82839F68u, &mgr);
  (void)mem.ReadU32BE(0x8287E064u, &res);
  (void)mem.ReadU32BE(0x8287E26Cu, &sing);
  MCLA_LOG_WARN(
      "MSGBISECT {} #{} r3={:08X} r4={:08X} [82839F68]={:08X} "
      "[8287E064]={:08X} [8287E26C]={:08X} lr={:08X}",
      tag, n, c.r3.u32, c.r4.u32, mgr, res, sing, static_cast<uint32_t>(c.lr));
}

#define MCLA_BISECT_HOOK(guest_fn, tag)                                     \
  PPC_FUNC_IMPL(__imp__##guest_fn);                                         \
  static std::atomic<uint32_t> s_h_##guest_fn{0};                           \
  PPC_FUNC(guest_fn) {                                                      \
    LogBisect(tag, s_h_##guest_fn.fetch_add(1) + 1, ctx);                    \
    __imp__##guest_fn(ctx, base);                                           \
  }

MCLA_BISECT_HOOK(sub_82182240, "1-82182240 register-cars")
MCLA_BISECT_HOOK(sub_8218A9E0, "2-8218A9E0 shader-dir")
MCLA_BISECT_HOOK(sub_821CA540, "3-821CA540 name-insert")
MCLA_BISECT_HOOK(sub_821C9A90, "4-821C9A90 lookup-or-create")
MCLA_BISECT_HOOK(sub_823074B0, "6-823074B0 a1p2-ctor")

PPC_FUNC_IMPL(__imp__sub_822EA1C0);
static std::atomic<uint32_t> s_h822EA1C0{0};
PPC_FUNC(sub_822EA1C0) {
  FN_FIRE("gpu_device:sub_822EA1C0");
  const uint32_t n = s_h822EA1C0.fetch_add(1) + 1;
  if (MclaUnskip("822EA1C0")) {
    __imp__sub_822EA1C0(ctx, base);
    MCLA_LOG_DEBUG("UNSKIP-822EA1C0 lr={:08X} ret={:08X}", static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
    return;
  }
  MCLA_LOG_WARN("FIX-822EA1C0 #{} lr={:08X} r3={:08X} (returning 0, skipping invalid-ptr write)",
                n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
  ctx.r3.u32 = 0;
  return;
}

PPC_FUNC_IMPL(__imp__sub_8244D150);
static std::atomic<uint32_t> s_h8244D150{0};
static std::atomic<uint32_t> s_h8244D150Skip{0};
extern "C" void __imp__sub_8244D150(PPCContext &, uint8_t *); PPC_FUNC(sub_8244D150) { if (MclaPureVa(0x8244D150u)) { MclaPureCall(0x8244D150u, __imp__sub_8244D150, ctx, base); return; }
  const uint32_t n = s_h8244D150.fetch_add(1) + 1;

  const uint32_t dst = ctx.r3.u32;
  const uint32_t size = ctx.r5.u32;
  const bool dstInNullGuard = dst < mcla::kernel::kNullGuardBytes;
  const bool runsPastWindow =
      (static_cast<uint64_t>(dst) + static_cast<uint64_t>(size)) >
      mcla::kernel::GuestMemoryHeap::kSize;
  if (dstInNullGuard || runsPastWindow) {
    const uint32_t k = s_h8244D150Skip.fetch_add(1) + 1;
    MCLA_LOG_WARN(
        "FIX-8244D150-SKIP #{} lr={:08X} r3={:08X} r5={:08X} "
        "(destination inside the host null guard; guest memset NOT performed)",
        k, static_cast<uint32_t>(ctx.lr), dst, size);

    return;
  }

  if (size == 0x10000u) {
    static std::atomic<uint32_t> s_c64{0};
    if (s_c64.fetch_add(1) < 12) {
      auto &cm = mcla::kernel::GuestMemoryHeap::Instance();
      std::string chain;
      uint32_t sp = ctx.r1.u32;
      for (int f = 0; f < 14 && sp != 0; ++f) {
        uint32_t next = 0, lrv = 0;
        if (!cm.ReadU32BE(sp, &next) || next <= sp || next - sp > 0x10000) break;
        (void)cm.ReadU32BE(next - 8, &lrv);
        chain += fmt::format(" {:08X}", lrv);
        sp = next;
      }
      MCLA_LOG_WARN("TEMP-64K-CHAIN dst={:08X} lr={:08X} lrs:{}", dst,
                    static_cast<uint32_t>(ctx.lr), chain);
    }
  }
  if (n <= 64u || (n % 65536u) == 0u)
    MCLA_LOG_WARN("FIX-8244D150 #{} lr={:08X} r3={:08X} r5={:08X} (live guest memset)",
                  n, static_cast<uint32_t>(ctx.lr), dst, size);
  __imp__sub_8244D150(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82185368);
static std::atomic<uint32_t> s_h82185368{0};
PPC_FUNC(sub_82185368) {
  FN_FIRE("gpu_device:sub_82185368");
  const uint32_t n = s_h82185368.fetch_add(1) + 1;
  if (MclaUnskip("82185368")) {
    __imp__sub_82185368(ctx, base);
    MCLA_LOG_DEBUG("UNSKIP-82185368 lr={:08X} ret={:08X}", static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
    return;
  }
  MCLA_LOG_WARN("FIX-82185368 #{} lr={:08X} r3={:08X} r5={:08X} (returning 0, skipping null-deref path)",
                n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r5.u32);
  ctx.r3.u32 = 0;
  return;
}
MCLA_BISECT_HOOK(sub_822F96E0, "7-822F96E0 a1-before-factory")
MCLA_BISECT_HOOK(sub_823109E8, "10-823109E8 conditional")
MCLA_BISECT_HOOK(sub_823064C0, "11-823064C0 conditional")
MCLA_BISECT_HOOK(sub_82314588, "12-82314588 conditional")

PPC_FUNC_IMPL(__imp__sub_821C1018);
static std::atomic<uint32_t> s_h1C1018{0};
extern "C" void __imp__sub_821C1018(PPCContext &, uint8_t *); PPC_FUNC(sub_821C1018) { if (MclaPureVa(0x821C1018u)) { MclaPureCall(0x821C1018u, __imp__sub_821C1018, ctx, base); return; }
  const uint32_t n = s_h1C1018.fetch_add(1) + 1;
  const uint32_t allocSize = ctx.r4.u32;
  const uint32_t allocLr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("FIX-821C1018-ENTER #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32, ctx.r4.u32, allocLr);
  __imp__sub_821C1018(ctx, base);
  MCLA_LOG_WARN("FIX-821C1018-RET #{} ret={:08X}", n, ctx.r3.u32);
  mcla::p0ring::NoteAlloc(ctx.r3.u32, allocSize, allocLr);
}

PPC_FUNC_IMPL(__imp__sub_822FBAF8);
static std::atomic<uint32_t> s_hFBAF8{0};
PPC_FUNC(sub_822FBAF8) {
  FN_FIRE("gpu_device:sub_822FBAF8");
  const uint32_t n = s_hFBAF8.fetch_add(1) + 1;
  LogBisect("5-822FBAF8 star_glow-init", n, ctx);

  if (MclaUnskip("822FBAF8")) {
    __imp__sub_822FBAF8(ctx, base);
    MCLA_LOG_DEBUG("UNSKIP-822FBAF8 lr={:08X} ret={:08X}", static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
    return;
  }
  MCLA_LOG_WARN("FIX-822FBAF8 #{} lr={:08X} r3={:08X} (returning 0, skipping star_glow init)",
                n, static_cast<uint32_t>(ctx.lr), ctx.r3.u32);
  ctx.r3.u32 = 0;
  return;
}

MCLA_BISECT_HOOK(sub_822F9FA8, "8-822F9FA8 e334-producer")
MCLA_BISECT_HOOK(sub_8218FE20, "9-8218FE20 fba-fmtor")
MCLA_BISECT_HOOK(sub_82187150, "10-82187150 e330-create")
MCLA_BISECT_HOOK(sub_821B4838, "11-821B4838 render-target")
MCLA_BISECT_HOOK(sub_82188CF8, "12-82188CF8 shader-obj-ctor")
MCLA_BISECT_HOOK(sub_8218A568, "13-8218A568 param-lookup")
MCLA_BISECT_HOOK(sub_8218B688, "14-8218B688 technique-lookup")
#undef MCLA_BISECT_HOOK

static void LogFabricatedShader(const char *tag, uint32_t obj) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t vt = 0, s4 = 0, s8 = 0, s12 = 0;
  if (obj) {
    (void)mem.ReadU32BE(obj + 0, &vt);
    if (vt) {
      (void)mem.ReadU32BE(vt + 4, &s4);
      (void)mem.ReadU32BE(vt + 8, &s8);
      (void)mem.ReadU32BE(vt + 12, &s12);
    }
  }
  MCLA_LOG_WARN("{} obj={:08X} vt={:08X} vt+4={:08X} vt+8={:08X} vt+12={:08X}",
                tag, obj, vt, s4, s8, s12);
}

PPC_FUNC_IMPL(__imp__sub_822CBE30);
static std::atomic<uint32_t> s_hCBE30{0};
PPC_FUNC(sub_822CBE30) {
  FN_FIRE("gpu_device:sub_822CBE30");
  const uint32_t n = s_hCBE30.fetch_add(1) + 1;
  if (n <= 16 || (n % 200) == 0)
    MCLA_LOG_INFO("IOCRED-A sub_822CBE30 #{} a0={:08X} a1={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822CBE30(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822CC5E0);
static std::atomic<uint32_t> s_hCC5E0{0};
PPC_FUNC(sub_822CC5E0) {
  FN_FIRE("gpu_device:sub_822CC5E0");
  const uint32_t n = s_hCC5E0.fetch_add(1) + 1;
  if (n <= 16 || (n % 200) == 0)
    MCLA_LOG_INFO("IOCRED-B sub_822CC5E0 #{} a0={:08X} a1={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822CC5E0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821CC570);
static std::atomic<uint32_t> s_hCC570{0};
extern "C" void __imp__sub_821CC570(PPCContext &, uint8_t *); PPC_FUNC(sub_821CC570) { if (MclaPureVa(0x821CC570u)) { MclaPureCall(0x821CC570u, __imp__sub_821CC570, ctx, base); return; }
  const uint32_t n = s_hCC570.fetch_add(1) + 1;
  __imp__sub_821CC570(ctx, base);
  if (n <= 32 || (n % 200) == 0)
    MCLA_LOG_WARN("PGLOOKUP sub_821CC570 #{} obj={:08X} key={:08X} "
                  "out={:08X} -> ret={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r3.u32,
                  static_cast<uint32_t>(ctx.lr));
}

PPC_FUNC_IMPL(__imp__sub_821CD7A0);
extern "C" void __imp__sub_821CD7A0(PPCContext &, uint8_t *); PPC_FUNC(sub_821CD7A0) { if (MclaPureVa(0x821CD7A0u)) { MclaPureCall(0x821CD7A0u, __imp__sub_821CD7A0, ctx, base); return; }
  const uint32_t dev = ctx.r3.u32;
  const uint32_t pathPtr = ctx.r4.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  char nameBuf[256] = {};
  if (pathPtr) {
    const char *p = static_cast<const char*>(mem.Translate(pathPtr));
    if (p) {
      strncpy(nameBuf, p, sizeof(nameBuf) - 1);
    }
  }
  std::string s(nameBuf);
  size_t lastSlash = s.find_last_of("/\\");
  std::string fileName = (lastSlash != std::string::npos) ? s.substr(lastSlash + 1) : s;
  if (!fileName.empty()) {
    std::lock_guard<std::mutex> lk(s_devPackMtx);
    s_devToPack[dev] = fileName;
  }
  MCLA_LOG_DEBUG("TEMP-DEV-PACKFILE dev={:08X} path='{}' file='{}'", dev, nameBuf, fileName);
  __imp__sub_821CD7A0(ctx, base);
  if (dev && !fileName.empty()) {
    uint32_t inner = 0;
    mem.ReadU32BE(dev + 32, &inner);
    if (inner && inner >= 0xA0000000u) {
      std::lock_guard<std::mutex> lk(s_devPackMtx);
      s_devToPack[inner] = fileName;
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_821CC6F0);
static std::atomic<uint32_t> s_hCC6F0{0};
extern "C" void __imp__sub_821CC6F0(PPCContext &, uint8_t *); PPC_FUNC(sub_821CC6F0) { if (MclaPureVa(0x821CC6F0u)) { MclaPureCall(0x821CC6F0u, __imp__sub_821CC6F0, ctx, base); return; }
  const uint32_t n = s_hCC6F0.fetch_add(1) + 1;
  const uint32_t r1in = ctx.r1.u32;
  const uint32_t r3 = ctx.r3.u32;
  const uint32_t r4 = ctx.r4.u32;
  const uint32_t r5 = ctx.r5.u32;
  const uint32_t r6 = ctx.r6.u32;
  const uint32_t r7 = ctx.r7.u32;

  if (g_f481Window.load(std::memory_order_relaxed) != 0) {
    g_f481Calls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t prev =
        g_f481LastOff.exchange(r5, std::memory_order_relaxed);
    const uint32_t seen = g_f481Calls.load(std::memory_order_relaxed);
    if (seen == 1) g_f481FirstOff.store(r5, std::memory_order_relaxed);
    else if (prev != r5) g_f481Moves.fetch_add(1, std::memory_order_relaxed);
    if (r7 != 0) g_f481NonZeroLen.fetch_add(1, std::memory_order_relaxed);
  }
  const uint32_t lrIn = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  {
    static uint32_t s_lastRec4 = 0xFFFFFFFFu;
    static uint32_t s_rec4Logs = 0;
    uint32_t rbase = 0, rv4 = 0, rv12 = 0;
    if (mem.ReadU32BE(0x8283D1C4u, &rbase) && rbase >= 0x80000000u &&
        rbase != 0xCDCDCDCDu && rbase != 0xFFFFFFFFu) {
      const uint32_t rec = rbase + 4u * 28u;
      if (mem.ReadU32BE(rec + 4u, &rv4) && rv4 != s_lastRec4) {
        if (s_rec4Logs < 24) {
          s_rec4Logs++;
          (void)mem.ReadU32BE(rec + 12u, &rv12);
          MCLA_LOG_WARN("REC4-CHANGE #{} {} -> {} [+12]={:08X} lr={:08X}",
                        s_rec4Logs, s_lastRec4, rv4, rv12, lrIn);
        }
        s_lastRec4 = rv4;
      }
    }
  }

  uint32_t inner = 0, obj24 = 0, vt = 0, tocEntry = 0;
  if (r3 && r3 != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(r3, &vt);
    (void)mem.ReadU32BE(r3 + 24, &obj24);
    (void)mem.ReadU32BE(r3 + 32, &inner);
  }
  uint32_t r4w[4] = {0, 0, 0, 0};
  if (r4 && r4 != 0xCDCDCDCDu)
    for (int i = 0; i < 4; ++i)
      (void)mem.ReadU32BE(r4 + static_cast<uint32_t>(i * 4), &r4w[i]);
  uint32_t slots[4] = {0, 0, 0, 0};
  if (r3 && vt == 0x82012BDCu) {
    for (int s = 0; s < 4; ++s)
      (void)mem.ReadU32BE(r3 + 40u + static_cast<uint32_t>(s) * 68u,
                          &slots[s]);
  }

  MclaServedBody body{};
  const bool have =
      MclaFindServedBody(r3, 0xFFFFFFFFu, r5, 0, r5, &body) && body.buf &&
      body.size;
  if (have) {
    uint32_t want = r7;
    if (want == 0 || want > 0x40000u)
      want = (body.size < 0x8000u) ? body.size : 0x8000u;
    uint32_t pos = body.pos;
    if (pos > body.size)
      pos = 0;

    uint32_t sbuf = body.buf;
    uint32_t ssize = body.size;
    uint32_t srcPkg = 0;
    std::vector<uint8_t> pkgWin;
    {
      uint32_t head = 0;
      (void)mem.ReadU32BE(body.buf + pos, &head);
      uint8_t hbuf[16] = {0};
      (void)mem.ReadBytes(body.buf + pos, hbuf, 16);
      const bool rscHead = MclaHeadIsRscOrXc(hbuf, 16);
      uint32_t pkgOff = MclaPreferredPkgOffForPath(body.path.c_str());
      if (pkgOff == 0)
        pkgOff = MclaPkgOffFromTocW2(body.w2);
      const bool isList =
          body.path.find(".list") != std::string::npos ||
          body.path.find("globaltex") != std::string::npos ||
          body.path.find("preload") != std::string::npos;
      if (!rscHead && pkgOff != 0 && !isList) {

        uint32_t walk = 0;
        {
          std::lock_guard<std::mutex> wl(g_destPkgMtx);
          const uint32_t key = pkgOff ^ (r3 * 0x9E3779B9u);
          walk = g_destPkgWalk[key];
        }
        if (MclaLoadPkgWindow(pkgOff, walk, want ? want : 0x8000u, pkgWin) &&
            pkgWin.size() >= 16) {
          srcPkg = pkgOff;

          static std::mutex s_bounceMtx;
          static std::unordered_map<uint32_t, uint32_t> s_bounce;
          uint32_t bounce = 0;
          {
            std::lock_guard<std::mutex> bl(s_bounceMtx);
            bounce = s_bounce[pkgOff];
            if (bounce == 0) {
              bounce = mem.Alloc(0x8000, 16);
              s_bounce[pkgOff] = bounce;
            }
          }
          if (bounce) {
            (void)mem.WriteBytes(bounce, pkgWin.data(),
                                 static_cast<uint32_t>(pkgWin.size()));
            sbuf = bounce;
            ssize = static_cast<uint32_t>(pkgWin.size());
            pos = 0;
            {
              std::lock_guard<std::mutex> wl(g_destPkgMtx);
              const uint32_t key = pkgOff ^ (r3 * 0x9E3779B9u);
              g_destPkgWalk[key] = walk + static_cast<uint32_t>(pkgWin.size());
            }
            MCLA_LOG_WARN("CC6F0-PKGSUBST #{} path='{}' bodyHead={:08X} "
                          "pkg={:08X} bounce={:08X} n={} walk={:08X}",
                          n, body.path, head, pkgOff, bounce,
                          pkgWin.size(), walk);
          }
        }
      } else if ((pos >= body.size || body.size - pos < 16) && pkgOff != 0 &&
                 !isList) {

        uint32_t walk = 0;
        {
          std::lock_guard<std::mutex> wl(g_destPkgMtx);
          const uint32_t key = pkgOff ^ (r3 * 0x9E3779B9u);
          walk = g_destPkgWalk[key];
        }
        if (MclaLoadPkgWindow(pkgOff, walk, want ? want : 0x8000u, pkgWin) &&
            pkgWin.size() >= 16) {
          srcPkg = pkgOff;
          static std::mutex s_bounceMtx;
          static std::unordered_map<uint32_t, uint32_t> s_bounce;
          uint32_t bounce = 0;
          {
            std::lock_guard<std::mutex> bl(s_bounceMtx);
            bounce = s_bounce[pkgOff];
            if (bounce == 0) {
              bounce = mem.Alloc(0x8000, 16);
              s_bounce[pkgOff] = bounce;
            }
          }
          if (bounce) {
            (void)mem.WriteBytes(bounce, pkgWin.data(),
                                 static_cast<uint32_t>(pkgWin.size()));
            sbuf = bounce;
            ssize = static_cast<uint32_t>(pkgWin.size());
            pos = 0;
            {
              std::lock_guard<std::mutex> wl(g_destPkgMtx);
              const uint32_t key = pkgOff ^ (r3 * 0x9E3779B9u);
              g_destPkgWalk[key] = walk + static_cast<uint32_t>(pkgWin.size());
            }
            MCLA_LOG_WARN("CC6F0-PKGCONT #{} path='{}' pkg={:08X} n={} "
                          "walk={:08X}",
                          n, body.path, pkgOff, pkgWin.size(), walk);
          }
        }
      }
    }

    uint32_t avail = (pos < ssize) ? (ssize - pos) : 0;
    if (want > avail)
      want = avail;

    const uint32_t stCand = (r6 > 0x20u) ? (r6 - 0x20u) : 0u;
    uint32_t st12 = 0, st16 = 0;
    if (stCand && stCand != 0xCDCDCDCDu) {
      (void)mem.ReadU32BE(stCand + 12, &st12);
      (void)mem.ReadU32BE(stCand + 16, &st16);
    }
    const bool stLooks =
        stCand && st16 != 0 && st16 != 0xCDCDCDCDu && st16 < 0x200000u;

    if (stLooks && want != 0) {
      (void)mem.WriteU32BE(stCand + 0, want);
      (void)mem.WriteU32BE(stCand + 4, sbuf + pos);
      if (st12 == 0 || st12 == 0xCDCDCDCDu)
        (void)mem.WriteU32BE(stCand + 12, want);
    }

    if (want != 0 && r6 != 0 && r6 != 0xCDCDCDCDu) {
      const uint32_t cap = want;
      uint8_t tmp[256];
      uint32_t done = 0;
      while (done < cap) {
        uint32_t chunk = cap - done;
        if (chunk > sizeof(tmp))
          chunk = static_cast<uint32_t>(sizeof(tmp));
        if (!mem.ReadBytes(sbuf + pos + done, tmp, chunk) ||
            !mem.WriteBytes(r6 + done, tmp, chunk))
          break;
        done += chunk;
      }
    }

    uint32_t innerForPages = inner;
    if (innerForPages == 0 || innerForPages < 0xA0000000u)
      innerForPages = 0xA0083660u;
    MclaStampPageCache(innerForPages, pos, want, sbuf + pos, r3);

    {
      MclaLastServe ls;
      ls.sbuf = sbuf;
      ls.pos = pos;
      ls.size = ssize;
      ls.stCand = stLooks ? stCand : 0u;
      ls.dest = r6;
      ls.want = want;
      ls.srcPkg = srcPkg;
      ls.path = body.path;
      uint8_t h16[16] = {0};
      (void)mem.ReadBytes(sbuf + pos, h16, 16);
      ls.head = MclaBE(h16);
      MclaRecordLastServe(ls);
    }

    if (srcPkg == 0) {
      std::lock_guard<std::mutex> lk(g_servedMtx);
      for (auto &kv : g_servedByPath) {
        if (kv.second.buf == sbuf)
          kv.second.pos = pos + want;
      }
    }

    uint32_t destHead[2] = {0, 0};
    if (r6 && r6 != 0xCDCDCDCDu) {
      (void)mem.ReadU32BE(r6 + 0, &destHead[0]);
      (void)mem.ReadU32BE(r6 + 12, &destHead[1]);
    }
    uint32_t serveHead[2] = {0, 0};
    (void)mem.ReadU32BE(sbuf + pos, &serveHead[0]);
    if (ssize - pos >= 16)
      (void)mem.ReadU32BE(sbuf + pos + 12, &serveHead[1]);

    const bool inflateRefill =
        (lrIn == 0x821BC334u || lrIn == 0x821BC484u);
    if (r7 == 0 && inflateRefill) {
      uint32_t credits = 0, abortFlag = 0;
      uint32_t jcount = 0, jentries = 0, jkey = 0, jsz = 0, jsrc = 0,
               jtagw = 0;
      (void)mem.ReadU32BE(0x827D74E0u, &credits);
      (void)mem.ReadU32BE(0x8286073Cu, &abortFlag);
      (void)mem.ReadU32BE(0x8283D1A8u, &jcount);
      (void)mem.ReadU32BE(0x8283D1C4u, &jentries);
      if (jentries && jcount) {
        const uint32_t mask = (jcount == 0) ? 0u : (jcount - 1u);

        const uint32_t idx = 0x00008004u & mask;
        const uint32_t e = jentries + idx * 28u;
        (void)mem.ReadU32BE(e + 0, &jkey);
        (void)mem.ReadU32BE(e + 4, &jsz);
        (void)mem.ReadU32BE(e + 8, &jsrc);
        (void)mem.ReadU32BE(e + 16, &jtagw);
      }
      static std::atomic<uint32_t> s_r7z{0};
      const uint32_t zn = s_r7z.fetch_add(1) + 1;
      MCLA_LOG_WARN(
          "READWRAP-R7Z #{} path='{}' dest={:08X} st={:08X} r7={} lr={:08X} "
          "credits={:08X} abort={:08X} joinCnt={} idx4 key={:08X} "
          "jsz={:08X} jsrc={:08X} j16={:08X} (ret 0 â†’ InflateStep)",
          zn, body.path, r6, stLooks ? stCand : 0u, r7, lrIn, credits,
          abortFlag, jcount, jkey, jsz, jsrc, jtagw);

      if (abortFlag != 0)
        (void)mem.WriteU32BE(0x8286073Cu, 0);

      if (credits == 0)
        (void)mem.WriteU32BE(0x827D74E0u, 1);
      ctx.r3.u32 = 0;
      return;
    }
    MCLA_LOG_WARN("READWRAP-SERVE #{} path='{}' r3={:08X} r4={:08X} r5={:08X} "
                  "dest={:08X} r7={} want={} pos={}->{} sbuf={:08X} ssz={} "
                  "st={:08X} st16={:08X} pkg={:08X} "
                  "serveHead=[{:08X} {:08X}] destHead=[{:08X} {:08X}] "
                  "lr={:08X}",
                  n, body.path, r3, r4, r5, r6, r7, want, pos, pos + want,
                  sbuf, ssize, stLooks ? stCand : 0u, st16, srcPkg,
                  serveHead[0], serveHead[1], destHead[0], destHead[1], lrIn);

    ctx.r3.u32 = r7 ? r7 : want;
    LogStep3Probe(r3, r5, r7, ctx.r3.u32, lrIn, true, pos, body.size);
    return;
  }

  if (!have && r6 != 0 && r6 != 0xCDCDCDCDu && r7 > 0) {
    std::string packName = "xarchive_cache.rpf";
    {
      std::lock_guard<std::mutex> lk(s_devPackMtx);
      auto it = s_devToPack.find(r3);
      if (it != s_devToPack.end() && !it->second.empty()) {
        packName = it->second;
      }
    }
    auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
    mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
    if (vfs.OpenFile(packName, fh)) {
      fh.raw_positional = true;
      const uint64_t packSz = fh.size ? fh.size : vfs.GetFileSize(packName);
      if (static_cast<uint64_t>(r5) < packSz) {
        uint64_t want = r7;
        if (static_cast<uint64_t>(r5) + want > packSz) {
          want = packSz - static_cast<uint64_t>(r5);
        }
        std::vector<uint8_t> readBuf(want);
        uint64_t got = 0;
        if (vfs.ReadFileAt(fh, r5, readBuf.data(), want, got) && got > 0) {
          const bool wOk = mem.WriteBytes(r6, readBuf.data(), static_cast<uint32_t>(got));
          uint32_t rHead[4] = {};
          if (got >= 16) {
            for (int i = 0; i < 4; ++i) {
              rHead[i] = (uint32_t(readBuf[i*4]) << 24) | (uint32_t(readBuf[i*4+1]) << 16) |
                         (uint32_t(readBuf[i*4+2]) << 8) | uint32_t(readBuf[i*4+3]);
            }
          }
          static std::atomic<uint32_t> s_directDisk{0};
          const uint32_t dn = s_directDisk.fetch_add(1) + 1;
          s_directDiskLast.store(dn, std::memory_order_relaxed);

          if (dn <= 12u || (dn % 25u) == 0u) {
            MCLA_LOG_DEBUG("TEMP-CC6F0-DIRECTDISK #{} dev={:08X} pack='{}' r5={:08X} dest={:08X} req={} got={} lr={:08X} wOk={} h=[{:08X} {:08X} {:08X} {:08X}]",
                           dn, r3, packName, r5, r6, r7, got, lrIn, wOk ? 1 : 0, rHead[0], rHead[1], rHead[2], rHead[3]);
          }
          vfs.CloseFile(fh);
          ctx.r3.u32 = static_cast<uint32_t>(got);
          LogStep3Probe(r3, r5, r7, ctx.r3.u32, lrIn, true, static_cast<uint32_t>(r5), static_cast<uint32_t>(got));
          return;
        }
      }
      vfs.CloseFile(fh);
    }
  }

  if (n <= 32 || (n % 200) == 0 || r7 == 0) {
    MCLA_LOG_WARN(
        "READWRAP sub_821CC6F0 #{} r3={:08X} vt={:08X} r4={:08X}[{:08X} "
        "{:08X} {:08X} {:08X}] r5={:08X} r6={:08X} r7={} inner={:08X} "
        "+24={:08X} slots=[{:08X} {:08X} {:08X} {:08X}] lr={:08X}",
        n, r3, vt, r4, r4w[0], r4w[1], r4w[2], r4w[3], r5, r6, r7, inner,
        obj24, slots[0], slots[1], slots[2], slots[3], lrIn);
  }
  __imp__sub_821CC6F0(ctx, base);
  const uint32_t ret = ctx.r3.u32;
  LogStep3Probe(r3, r5, r7, ret, lrIn, false, 0, 0);
  if (g_f481Window.load(std::memory_order_relaxed) != 0) {
    if (ret == 0) g_f481RetZero.fetch_add(1, std::memory_order_relaxed);
    else if (ret >= 0x80000000u)
      g_f481RetNeg.fetch_add(1, std::memory_order_relaxed);
    else
      g_f481RetPos.fetch_add(1, std::memory_order_relaxed);
  }
  const bool saneIn = r1in < 0x82130000u;
  const bool saneOut = ctx.r1.u32 < 0x82130000u;
  if ((!saneIn || !saneOut) || n <= 8 || (n % 500) == 0 || ret == 0)
    MCLA_LOG_WARN("READWRAP sub_821CC6F0 #{} r3={:08X} r4={:08X} r5={:08X} "
                  "r6={:08X} r7={:08X} ret={:08X} r1in={:08X}{} "
                  "r1out={:08X}{} lr={:08X} tid={:08X}",
                  n, r3, r4, r5, r6, r7, ret, r1in, saneIn ? "" : "!",
                  ctx.r1.u32, saneOut ? "" : "!",
                  static_cast<uint32_t>(ctx.lr), GetCurrentThreadId());
}

PPC_FUNC_IMPL(__imp__sub_821CD3C8);
static std::atomic<uint32_t> s_hCD3C8{0};
extern "C" void __imp__sub_821CD3C8(PPCContext &, uint8_t *); PPC_FUNC(sub_821CD3C8) { if (MclaPureVa(0x821CD3C8u)) { MclaPureCall(0x821CD3C8u, __imp__sub_821CD3C8, ctx, base); return; }
  const uint32_t n = s_hCD3C8.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t h = ctx.r4.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t tocEntry = 0;
  if (dev && dev != 0xCDCDCDCDu && h < 16u)
    (void)mem.ReadU32BE(dev + 40u + h * 68u, &tocEntry);
  MclaServedBody body{};
  if (MclaFindServedBody(dev, h, 0, tocEntry, 0, &body) && body.size) {
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("CD3C8-SERVE #{} dev={:08X} h={} tocEntry={:08X} "
                    "path='{}' size={} lr={:08X}",
                    n, dev, h, tocEntry, body.path, body.size, lr);
    ctx.r3.u32 = body.size;
    return;
  }
  __imp__sub_821CD3C8(ctx, base);
  if (n <= 24 || (n % 200) == 0 || static_cast<int32_t>(ctx.r3.s32) < 0)
    MCLA_LOG_WARN("CD3C8 #{} dev={:08X} h={} tocEntry={:08X} ret={} lr={:08X}",
                  n, dev, h, tocEntry, ctx.r3.s32, lr);
}

PPC_FUNC_IMPL(__imp__sub_82469658);
extern "C" void __imp__sub_82469658(PPCContext &, uint8_t *);
PPC_FUNC(sub_82469658) {
  FN_FIRE("gpu_device:sub_82469658");
  __imp__sub_82469658(ctx, base);
  static const bool s_log = [] {
    const char* e = std::getenv("MCLA_MOVIE_ALLOC_LOG");
    return e && e[0] == '1';
  }();
  if (s_log) {
    static std::atomic<uint32_t> s_callN{0};
    const uint32_t n = s_callN.fetch_add(1) + 1u;
    if (n <= 12 || (n % 100u) == 0u)
      MCLA_LOG_ERROR("MOVIE-ALLOC-CALL #{} lr={:08X} ret={:08X}", n,
                     static_cast<uint32_t>(ctx.lr), static_cast<uint32_t>(ctx.r3.u32));
  }
}

static std::atomic<uint32_t> g_binkStreamVA{0};
PPC_FUNC_IMPL(__imp__sub_82468C28);
extern "C" void __imp__sub_82468C28(PPCContext &, uint8_t *); PPC_FUNC(sub_82468C28) { if (MclaPureVa(0x82468C28u)) { MclaPureCall(0x82468C28u, __imp__sub_82468C28, ctx, base); return; }
  const uint32_t a1in = static_cast<uint32_t>(ctx.r3.u32);
  __imp__sub_82468C28(ctx, base);

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t streamVA = 0;
  (void)mem.ReadU32BE(a1in, &streamVA);
  if (streamVA != 0) g_binkStreamVA.store(streamVA, std::memory_order_relaxed);
  static const bool s_movieLog = [] { const char* e = std::getenv("MCLA_MOVIE_LOG"); return e && e[0] == '1'; }();
  if (s_movieLog) {
    static std::atomic<uint32_t> s_openN{0};
    const uint32_t n = s_openN.fetch_add(1) + 1u;
    if (n <= 8 || (n % 100u) == 0u)
      MCLA_LOG_ERROR("MOVIE-OPEN #{} a1={:08X} streamVA={:08X} ret={:08X}", n,
                     a1in, streamVA, static_cast<uint32_t>(ctx.r3.u32));
  }

  static const bool s_pumpGate = [] { const char* e = std::getenv("MCLA_MOVIE_PUMP_GATE"); return !(e && e[0] == '0'); }();
  if (s_pumpGate) {
    uint8_t one = 1;
    (void)mem.WriteBytes((uint32_t)ctx.r3.u32 + 101, &one, 1);
  }
}

PPC_FUNC_IMPL(__imp__sub_8244F4C0);
static std::atomic<uint32_t> s_hF4C0{0};

constexpr size_t kDoneBufCap = 64;
static std::atomic<uint32_t> g_doneBufs[kDoneBufCap];
static std::atomic<uint32_t> g_doneBufIdx{0};
static bool BufferReadDone(uint32_t buf) {
  for (size_t i = 0; i < kDoneBufCap; ++i)
    if (g_doneBufs[i].load(std::memory_order_acquire) == buf) return true;
  return false;
}
PPC_FUNC_IMPL(__imp__sub_82589948);
extern "C" void __imp__sub_82589948(PPCContext &, uint8_t *); PPC_FUNC(sub_82589948) { if (MclaNoHostServe(32)) { __imp__sub_82589948(ctx, base); return; }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t a2 = ctx.r4.u32, a3 = ctx.r5.u32;
  bool skipNullBody = false;
  uint32_t body2 = 0, body3 = 0;
  if (a2 == a3) {
    if (!mem.IsValid(a2, 12)) {
      skipNullBody = true;
    }
  } else {
    if (!mem.IsValid(a2, 12) || !mem.IsValid(a3, 12) ||
        !mem.ReadU32BE(a2 + 4, &body2) || !mem.ReadU32BE(a3 + 4, &body3) ||
        !mem.IsValid(body2, 24) || !mem.IsValid(body3, 24)) {
      skipNullBody = true;
    }
  }
  if (skipNullBody) {
    static std::atomic<uint32_t> s_skipN{0};
    const uint32_t k = s_skipN.fetch_add(1) + 1;
    if (k <= 10 || (k % 1000000) == 0) {
      MCLA_LOG_WARN("PHYS-PAIR-SKIP #{} a2={:08X} body2={:08X} a3={:08X} body3={:08X} a4={:08X} lr={:08X}",
                    k, a2, body2, a3, body3, ctx.r6.u32, static_cast<uint32_t>(ctx.lr));
    }
    return;
  }
  __imp__sub_82589948(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82589D98);
extern "C" void __imp__sub_82589D98(PPCContext &, uint8_t *); PPC_FUNC(sub_82589D98) { if (MclaNoHostServe(32)) { __imp__sub_82589D98(ctx, base); return; }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t r3 = ctx.r3.u32;
  uint32_t world = 0, S = 0;
  if (!mem.IsValid(r3, 72) || !mem.ReadU32BE(r3 + 68, &world) ||
      !mem.IsValid(world, 24) || !mem.ReadU32BE(world + 20, &S) ||
      !mem.IsValid(S, 16)) {
    static std::atomic<uint32_t> s_skipTask{0};
    const uint32_t k = s_skipTask.fetch_add(1) + 1;
    if (k <= 10 || (k % 1000000) == 0) {
      MCLA_LOG_WARN("PHYS-TASK-SKIP #{} r3={:08X} world={:08X} S={:08X} lr={:08X}",
                    k, r3, world, S, static_cast<uint32_t>(ctx.lr));
    }
    return;
  }
  __imp__sub_82589D98(ctx, base);
}

extern "C" void __imp__sub_8244F4C0(PPCContext &, uint8_t *); PPC_FUNC(sub_8244F4C0) { if (MclaPureVa(0x8244F4C0u)) { MclaPureCall(0x8244F4C0u, __imp__sub_8244F4C0, ctx, base); return; }
  const uint32_t n = s_hF4C0.fetch_add(1) + 1;
  if (n <= 24 || (n % 200) == 0)
    MCLA_LOG_INFO("RD-SUBMIT sub_8244F4C0 #{} a0={:08X} a1={:08X} "
                  "a2={:08X} a3={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                  static_cast<uint32_t>(ctx.lr));

  const uint32_t bufG = ctx.r4.u32, cntG = ctx.r5.u32, r6G = ctx.r6.u32,
                 r7G = ctx.r7.u32;

  if (n == 1)
    MclaMarkKnownListMembers();
  __imp__sub_8244F4C0(ctx, base);
  if (ctx.r4.u32 != 0 && ctx.r4.u32 != 0xCDCDCDCDu) {
    const uint32_t idx = g_doneBufIdx.fetch_add(1) % kDoneBufCap;
    g_doneBufs[idx].store(ctx.r4.u32, std::memory_order_release);
  }

  {
    const uint32_t buf = bufG;
    const uint32_t cnt = cntG;
    auto &memR = mcla::kernel::GuestMemoryHeap::Instance();

    if (buf != 0 && buf != 0xCDCDCDCDu && cnt >= 0x10u) {
      char raw[17] = {0};
      const bool got = memR.ReadBytes(buf, raw, 16);
      uint32_t pr = 0, nz = 0;
      char vis[17] = {0};
      for (int k = 0; k < 16; ++k) {
        const unsigned char c = static_cast<unsigned char>(raw[k]);
        if (c) ++nz;
        if (c >= 0x20u && c < 0x7Fu) {
          ++pr;
          vis[k] = static_cast<char>(c);
        } else {
          vis[k] = '.';
        }
      }
      uint32_t pos = 0, posHi = 0, out = 0;
      (void)memR.ReadU32BE(r7G + 24u, &pos);
      (void)memR.ReadU32BE(r7G + 28u, &posHi);
      (void)memR.ReadU32BE(r6G, &out);
      MCLA_LOG_WARN("RD-BUF #{} h={:08X} buf={:08X} cnt={} read={} ascii={}/16 "
                    "nz={}/16 head=[{}] reqPos={:08X}_{:08X} out={:08X}",
                    n, ctx.r3.u32, buf, cnt, got ? 1 : 0, pr, nz, vis, posHi,
                    pos, out);

      {
        static bool s_tocDumped = false;
        static bool s_earlyDumped = false;

        auto dumpOnce = [&](uint32_t wantBuf, uint32_t wantCnt, bool& flag,
                            const char* path) {
          if (flag || wantBuf == 0 || buf != wantBuf || cnt < wantCnt) return;
          flag = true;
          const MclaTocDumpResult r =
              MclaTocWriteCapture(path, buf, wantCnt);
          if (!r.wrote) {
            MCLA_LOG_WARN("TOC-DUMP {} not written (okread={} nonzero={})", path,
                          r.okRead ? 1 : 0, r.nonzero);
          }

          MCLA_LOG_WARN("TOC-DUMP wrote {} bytes={} buf={:08X}", path, wantCnt, buf);
          MclaTocLogCapture("TOC-DUMP-NZ", path, r, buf);
        };

        dumpOnce(g_tocArrayBase.load(std::memory_order_acquire), 382976u,
                 s_tocDumped, "toc_decrypted.bin");

        dumpOnce(0xC60ACE00u, 18432u, s_earlyDumped, "early_decrypted.bin");
      }
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_821C4F98);
extern "C" void __imp__sub_821C4F98(PPCContext &, uint8_t *); PPC_FUNC(sub_821C4F98) { if (MclaPureVa(0x821C4F98u)) { MclaPureCall(0x821C4F98u, __imp__sub_821C4F98, ctx, base); return; }
  static std::atomic<uint32_t> s_pump1{0};
  const uint32_t n = s_pump1.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  if (n <= 24)
    MCLA_LOG_WARN("T413N2-PUMP1 #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, lr);
  __imp__sub_821C4F98(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_821C5038);
extern "C" void __imp__sub_821C5038(PPCContext &, uint8_t *); PPC_FUNC(sub_821C5038) { if (MclaPureVa(0x821C5038u)) { MclaPureCall(0x821C5038u, __imp__sub_821C5038, ctx, base); return; }
  static std::atomic<uint32_t> s_pump2{0};
  const uint32_t n = s_pump2.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  if (n <= 24)
    MCLA_LOG_WARN("T413N2-PUMP2 #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, lr);
  __imp__sub_821C5038(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821CC970);
extern "C" void __imp__sub_821CC970(PPCContext &, uint8_t *); PPC_FUNC(sub_821CC970) { if (MclaPureVa(0x821CC970u)) { MclaPureCall(0x821CC970u, __imp__sub_821CC970, ctx, base); return; }

  static std::atomic<uint32_t> s_pager{0};
  const uint32_t n = s_pager.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  uint32_t tls52 = 0;
  const uint32_t mgr = ctx.r3.u32;
  {
    auto &memP = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t tls = ctx.r13.u32;
    if (tls) (void)memP.ReadU32BE(tls + 52u, &tls52);
  }
  MCLA_LOG_INFO("T413N2-PAGER #{} r3={:08X} lr={:08X} [TLS+52]={:08X}",
                n, mgr, lr, tls52);
  __imp__sub_821CC970(ctx, base);

  {
    auto &memP = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t c0,c1,c2,c3,c4,c5,c6; c0=c1=c2=c3=c4=c5=c6=0;
    (void)memP.ReadU32BE(mgr + 220u, &c0);
    (void)memP.ReadU32BE(mgr + 224u, &c1);
    (void)memP.ReadU32BE(mgr + 228u, &c2);
    (void)memP.ReadU32BE(mgr + 232u, &c3);
    (void)memP.ReadU32BE(mgr + 236u, &c4);
    (void)memP.ReadU32BE(mgr + 240u, &c5);
    (void)memP.ReadU32BE(mgr + 244u, &c6);
    MCLA_LOG_INFO("FI-PROD-EXIT mgr={:08X}: +220={:08X} +224={:08X} +228={:08X} "
                  "+232={:08X} +236={:08X} +240={:08X} +244={:08X}",
                  mgr, c0, c1, c2, c3, c4, c5, c6);

    char buf[512] = {0};
    memP.ReadBytes(mgr + 52u, buf, 16*16);
    for (int i = 0; i < 16; i++) {
      uint32_t a=0,b=0,c=0;
      int off = i*12;
      a = (static_cast<uint8_t>(buf[off])<<24)   | (static_cast<uint8_t>(buf[off+1])<<16) |
           (static_cast<uint8_t>(buf[off+2])<<8) | (static_cast<uint8_t>(buf[off+3]));
      b = (static_cast<uint8_t>(buf[off+4])<<24) | (static_cast<uint8_t>(buf[off+5])<<16) |
           (static_cast<uint8_t>(buf[off+6])<<8) | (static_cast<uint8_t>(buf[off+7]));
      c = (static_cast<uint8_t>(buf[off+8])<<24) | (static_cast<uint8_t>(buf[off+9])<<16) |
           (static_cast<uint8_t>(buf[off+10])<<8) | (static_cast<uint8_t>(buf[off+11]));
      MCLA_LOG_INFO("   slot {} @mgr+{} : {:08X},{:08X},{:08X}", i, 52+off, a, b, c);
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_821CDB88);
static std::atomic<uint32_t> s_hCDB88{0};
extern "C" void __imp__sub_821CDB88(PPCContext &, uint8_t *); PPC_FUNC(sub_821CDB88) { if (MclaPureVa(0x821CDB88u)) { MclaPureCall(0x821CDB88u, __imp__sub_821CDB88, ctx, base); return; }
  const uint32_t n = s_hCDB88.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t pathPtr = ctx.r4.u32;
  char pbuf[96] = {0};
  if (pathPtr)
    MclaReadGuestPath(pbuf, sizeof(pbuf), pathPtr);
  __imp__sub_821CDB88(ctx, base);

  if (n <= 96 || std::strstr(pbuf, "entity") || std::strstr(pbuf, ".type"))
    MCLA_LOG_WARN("DEVCLAIM #{} dev={:08X} path='{}' -> r3={:08X} r4={:08X} lr={:08X}",
                  n, dev, pbuf, ctx.r3.u32, ctx.r4.u32,
                  static_cast<uint32_t>(ctx.lr));
}

PPC_FUNC_IMPL(__imp__sub_821CBE18);
static std::atomic<uint32_t> s_hCBE18{0};

static std::atomic<uint64_t> s_winwrTot{0};
static std::atomic<uint64_t> s_winwrHit{0};

static std::atomic<uint64_t> s_winwrRec{0};
extern "C" void __imp__sub_821CBE18(PPCContext &, uint8_t *); PPC_FUNC(sub_821CBE18) { if (MclaPureVa(0x821CBE18u)) { MclaPureCall(0x821CBE18u, __imp__sub_821CBE18, ctx, base); return; }
  const uint32_t n = s_hCBE18.fetch_add(1) + 1;
  const uint32_t slot = ctx.r3.u32;
  uint32_t state = 0;
  auto &memS = mcla::kernel::GuestMemoryHeap::Instance();
  if (slot != 0 && slot != 0xCDCDCDCDu) {
    (void)memS.ReadU32BE(slot + 12, &state);
    uint32_t buf = 0;
    memS.ReadU32BE(slot + 8, &buf);
    if (state == 1 && BufferReadDone(buf)) {
      (void)memS.WriteU32BE(slot + 12, 2);
      if (n <= 32 || (n % 500) == 0)
        MCLA_LOG_INFO("SLOT-READY sub_821CBE18 #{} slot={:08X} buf={:08X} "
                      "state 1->2 (read completed synchronously)",
                      n, slot, buf);
    }
  }

  {
    const uint32_t wwDest = ctx.r4.u32;
    const uint32_t wwOff = ctx.r5.u32;
    const uint32_t wwCnt = ctx.r6.u32;
    const uint32_t wwLr = static_cast<uint32_t>(ctx.lr);
    uint32_t wwSrcBase = 0;
    if (slot != 0 && slot != 0xCDCDCDCDu)
      (void)memS.ReadU32BE(slot + 8, &wwSrcBase);
    const bool wwBaseOk = (wwSrcBase != 0u && wwSrcBase != 0xCDCDCDCDu);
    const uint32_t wwSrc = wwBaseOk ? (wwSrcBase + wwOff) : 0u;
    const bool wwHit = MclaWinwrIsWindowBase(wwDest);
    uint32_t wwSlots = 0;
    (void)memS.ReadU32BE(kBdf20SlotCountAddr, &wwSlots);
    const uint64_t wwTot = s_winwrTot.fetch_add(1) + 1;
    const uint64_t wwHitTot = wwHit ? (s_winwrHit.fetch_add(1) + 1) : 0u;

    const bool wwPrint = (wwTot <= 6u) || ((wwTot % 50u) == 0u) ||
                         (wwHitTot <= 6u) || ((wwHitTot % 50u) == 0u) ||
                         (wwHit && wwOff == 0u);
    uint8_t wwPreB[8] = {0};
    uint8_t wwSrcB[8] = {0};
    const bool wwPreOk =
        (wwDest >= 8u) && memS.ReadBytes(wwDest - 8u, wwPreB, sizeof(wwPreB));
    const bool wwSrcOk = wwBaseOk && memS.ReadBytes(wwSrc, wwSrcB, sizeof(wwSrcB));

    std::string wwPreHex = "-";
    std::string wwSrcHex = "-";
    std::string wwPostHex = "-";

    uint8_t wwS0B[8] = {0};
    auto &wwS0View = mcla::native::GetActiveGuestMemoryView();
    const bool wwS0Ok = wwBaseOk && wwS0View.ReadBytes(wwSrc, wwS0B, 8);
    const bool wwS0Same =
        wwSrcOk && wwS0Ok && (std::memcmp(wwSrcB, wwS0B, 8) == 0);
    auto wwHex = [](const uint8_t *b) {
      std::string s;
      char t[3] = {0};
      for (int k = 0; k < 8; ++k) {
        std::snprintf(t, sizeof(t), "%02X", b[k]);
        s += t;
      }
      return s;
    };
    if (wwPreOk)
      wwPreHex = wwHex(wwPreB);
    if (wwSrcOk)
      wwSrcHex = wwHex(wwSrcB);
    __imp__sub_821CBE18(ctx, base);
    if (wwPrint) {
      uint8_t wwPostB[8] = {0};
      const bool wwPostOk = memS.ReadBytes(wwDest, wwPostB, sizeof(wwPostB));
      if (wwPostOk)
        wwPostHex = wwHex(wwPostB);
      uint32_t wwDstAfter = 0;
      (void)memS.ReadU32BE(wwDest, &wwDstAfter);
      const bool wwCopied =
          wwSrcOk && wwPostOk && (std::memcmp(wwSrcB, wwPostB, 8) == 0);

      MCLA_LOG_WARN(
          "WINWR-WATCH #{} dest={:08X} slot={:08X} off={} cnt={} "
          "srcBase={:08X} src={:08X} lr={:08X} tid={} hit={} slots={} "
          "pre8={} src8={} post8={} copied={} dstAfter={:08X} "
          "preOk={} srcOk={} s0ok={} tot={}",
          wwHitTot, wwDest, slot, wwOff, wwCnt, wwSrcBase, wwSrc, wwLr,
          GetCurrentThreadId(), wwHit ? 1 : 0, wwSlots, wwPreHex, wwSrcHex,
          wwPostHex, wwCopied ? 1 : 0, wwDstAfter, wwPreOk ? 1 : 0,
          wwSrcOk ? 1 : 0, wwS0Same ? 1 : 0, wwTot);
    }
  }
}

struct MclaArcWindowResult {
  uint32_t pos;
  uint32_t w1;
  uint32_t want;
  uint32_t done;
  uint32_t head;
  uint32_t posInside;
  uint32_t delivered;
};
static MclaArcWindowResult MclaArcWindowDeliver(uint32_t rec, uint32_t pos,
                                                 uint32_t dst, uint32_t count,
                                                 const MclaServedBody &body) {
  MclaArcWindowResult r{};
  r.pos = pos;
  auto &memA = mcla::kernel::GuestMemoryHeap::Instance();
  if (rec == 0u || rec == 0xCDCDCDCDu || dst == 0u || dst == 0xCDCDCDCDu)
    return r;
  (void)memA.ReadU32BE(rec + 4u, &r.w1);

  const bool arExact = body.buf != 0u && body.size != 0u;
  const bool arW1Agrees = r.w1 != 0u && r.w1 == body.size;
  const bool arPosInside = pos < body.size;
  r.posInside = arPosInside ? 1u : 0u;
  uint32_t arWant = count;
  if (arWant > body.size - pos)
    arWant = body.size - pos;
  r.want = arWant;
  if (!(arExact && arW1Agrees && arPosInside && arWant != 0u))
    return r;
  bool arOk = true;
  while (r.done < arWant) {
    const uint32_t arChunk =
        (arWant - r.done > 512u) ? 512u : (arWant - r.done);
    uint8_t arTmp[512];
    if (!memA.ReadBytes(body.buf + pos + r.done, arTmp, arChunk) ||
        !memA.WriteBytes(dst + r.done, arTmp, arChunk)) {
      arOk = false;
      break;
    }
    r.done += arChunk;
  }
  if (!arOk) {
    r.done = 0;
    return r;
  }
  (void)memA.ReadU32BE(dst, &r.head);
  r.delivered = 1u;
  return r;
}

PPC_FUNC_IMPL(__imp__sub_821CC1E0);
static std::atomic<uint32_t> s_hCC1E0{0};
extern "C" void __imp__sub_821CC1E0(PPCContext &, uint8_t *); PPC_FUNC(sub_821CC1E0) { if (MclaPureVa(0x821CC1E0u)) { MclaPureCall(0x821CC1E0u, __imp__sub_821CC1E0, ctx, base); return; }
  const uint32_t n = s_hCC1E0.fetch_add(1) + 1;
  const uint32_t strm = ctx.r4.u32;
  {
    auto &memD = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t rec = 0, flags = 0, size = 0, offs = 0;
    memD.ReadU32BE(strm + 0, &rec);
    if (rec != 0 && rec != 0xCDCDCDCDu) {
      memD.ReadU32BE(rec + 12, &flags);
      if (n <= 40 || (n % 200) == 0) {
        (void)memD.ReadU32BE(rec + 4, &size);
        (void)memD.ReadU32BE(rec + 8, &offs);

        MCLA_LOG_WARN(
            "DISCCHK2 #{} strm={:08X} fobj={:08X} len={:X} rec={:08X} "
            "size={:X} offs={:X} flags={:08X} route={} gate={}",
            n, strm, ctx.r3.u32, ctx.r6.u32, rec, size, offs, flags,
            ((flags & 0x40000000u) && !(flags & 0x80000000u))
                ? "guest-disc-read"
                : "already-resident",
            MclaTocServeGateFatal(flags) ? "fatal-chunked" : "bulk-w1");
      }

    }
  }

  const uint32_t amIn5 = ctx.r5.u32;
  const uint32_t amIn4 = ctx.r4.u32;
  const uint32_t amIn6 = ctx.r6.u32;

  uint32_t amPreRec = 0u;
  uint32_t amPrePos = 0u;
  if (amIn4 != 0u && amIn4 != 0xCDCDCDCDu) {
    auto &memPre = mcla::kernel::GuestMemoryHeap::Instance();
    (void)memPre.ReadU32BE(amIn4, &amPreRec);
    (void)memPre.ReadU32BE(amIn4 + 4u, &amPrePos);
  }
  __imp__sub_821CC1E0(ctx, base);

  {
    const uint32_t rrWin = amIn5;
    if (MclaWinwrIsWindowBase(rrWin)) {
      const uint64_t rrTot = s_winwrRec.fetch_add(1) + 1;
      if (rrTot <= 6u || (rrTot % 50u) == 0u) {
        auto &memR = mcla::kernel::GuestMemoryHeap::Instance();

        const uint32_t rrRec = amIn4;
        uint32_t w[7] = {0, 0, 0, 0, 0, 0, 0};
        if (rrRec != 0u && rrRec != 0xCDCDCDCDu)
          for (int k = 0; k < 7; ++k)
            (void)memR.ReadU32BE(rrRec + static_cast<uint32_t>(k * 4), &w[k]);
        const uint32_t rrLr = static_cast<uint32_t>(ctx.lr);

        const uint32_t aoToc = w[0];
        uint32_t o[4] = {0, 0, 0, 0};
        if (aoToc != 0u && aoToc != 0xCDCDCDDu)
          for (int k = 0; k < 4; ++k)
            (void)memR.ReadU32BE(aoToc + static_cast<uint32_t>(k * 4), &o[k]);

        MCLA_LOG_WARN(
            "WINWR-REC #{} win={:08X} strm={:08X} rec={:08X} rec0={:08X} "
            "rec4={:08X} rec8={:08X} rec12={:08X} rec16={:08X} "
            "rec20={:08X} rec24={:08X} r5={:08X} lr={:08X} tid={} tot={} "
            "in4={:08X} in6={} o0={:08X} o4={:08X} o8={:08X} o12={:08X}",
            rrTot, rrWin, rrRec, rrRec, w[0], w[1], w[2], w[3], w[4], w[5],
            w[6], rrWin, rrLr, GetCurrentThreadId(), rrTot, amIn4, amIn6, o[0],
            o[1], o[2], o[3]);
      }
    }
  }

  const uint32_t a4312Ret = ctx.r3.u32;
  bool a4312Gate = false;
  MclaArcWindowResult a4312Ar{};
  {
    const uint32_t origRet = ctx.r3.u32;

    const uint32_t arRec = amPreRec;
    if (arRec != 0u && arRec != 0xCDCDCDCDu && amIn6 != 0u &&
        amIn5 != 0u && amIn5 != 0xCDCDCDCDu) {

      MclaServedBody arBody{};
      {
        std::lock_guard<std::mutex> lk(g_servedMtx);
        auto it = g_servedByEntry.find(arRec);
        if (it != g_servedByEntry.end())
          arBody = it->second;
      }

      if (arBody.buf == 0u) {
        static std::mutex s_ondemandMtx;
        static std::unordered_set<uint32_t> s_ondemandRefused;
        static std::atomic<uint32_t> s_ondemandTries{0};
        std::lock_guard<std::mutex> olock(s_ondemandMtx);
        if (s_ondemandRefused.find(arRec) == s_ondemandRefused.end()) {
          const uint32_t oN = s_ondemandTries.fetch_add(1) + 1;
          uint32_t ow1 = 0, ow2 = 0, ow3 = 0;
          auto &memO = mcla::kernel::GuestMemoryHeap::Instance();
          (void)memO.ReadU32BE(arRec + 4u, &ow1);
          (void)memO.ReadU32BE(arRec + 8u, &ow2);
          (void)memO.ReadU32BE(arRec + 12u, &ow3);
          const uint32_t oOff = ow2 & kTocMemberOffMask;
          const uint32_t oStored = ow3 & kTocMemberStoredMask;
          const uint32_t oLogical = ow1;
          const bool geometryOk =
              oOff != 0u && oStored != 0u && oLogical != 0u &&
              oStored < oLogical && oStored <= 0x1000000u &&
              oLogical <= 0x1000000u;
          bool servedOk = false;
          bool oAllocFailed = false;
          uint64_t gotO = 0;
          if (geometryOk) {
            auto &vfsO = mcla::vfs::RpfVirtualFileSystem::Instance();
            mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fhO;
            if (vfsO.OpenFile("xarchive_cache.rpf", fhO)) {

              fhO.raw_positional = true;
              std::vector<uint8_t> raw(oStored);
              if (vfsO.ReadFileAt(fhO, oOff, raw.data(), oStored, gotO) &&
                  gotO >= oStored) {
                std::vector<uint8_t> inf;

                if (mcla::RawInflate(raw.data(), oStored, inf, oLogical) &&
                    inf.size() == oLogical) {

                  uint32_t oDst = memO.AllocHostBody(oLogical);
                  if (oDst == 0u)
                    oDst = memO.Alloc(oLogical, 16);
                  oAllocFailed = (oDst == 0u);
                  if (oDst != 0u &&
                      memO.WriteBytes(oDst, inf.data(), oLogical)) {
                    const uint32_t ow[4] = {0u, ow1, ow2, ow3};
                    MclaRegisterServedBody("ondemand", oDst, oLogical, 0u,
                                          0xFFFFFFFFu, arRec, ow);
                    arBody.buf = oDst;
                    arBody.size = oLogical;
                    arBody.pos = 0;
                    arBody.dev = 0;
                    arBody.handle = 0xFFFFFFFFu;
                    arBody.tocEntry = arRec;
                    arBody.w0 = 0; arBody.w1 = ow1; arBody.w2 = ow2;
                    arBody.w3 = ow3;
                    arBody.path = "ondemand";
                    servedOk = true;
                    const uint32_t oHead =
                        (inf.size() >= 4)
                            ? ((uint32_t(inf[0]) << 24) |
                               (uint32_t(inf[1]) << 16) |
                               (uint32_t(inf[2]) << 8) | uint32_t(inf[3]))
                            : 0u;
                    MCLA_LOG_WARN(
                        "ARC-ONDEMAND #{} rec={:08X} off={:08X} stored={} "
                        "logical={} buf={:08X} head={:08X} (table miss "
                        "-> proved by exact inflate; body registered)",
                        oN, arRec, oOff, oStored, oLogical, oDst, oHead);
                  }
                }
              }
              vfsO.CloseFile(fhO);
            }
          }
          if (!servedOk) {

            const bool permanent =
                !geometryOk || (gotO >= oStored && geometryOk && !oAllocFailed);
            if (permanent)
              s_ondemandRefused.insert(arRec);
            MCLA_LOG_WARN(
                "ARC-ONDEMAND #{} rec={:08X} REFUSED off={:08X} stored={} "
                "logical={} geom={} cached={} (permanent={} transient={})",
                oN, arRec, oOff, oStored, oLogical,
                geometryOk ? 1u : 0u, permanent ? 1u : 0u,
                (!geometryOk) ? 1u : 0u,
                (geometryOk && gotO < oStored) ? 1u : 0u);

            {
              std::vector<uint8_t> rawChk;
              uint64_t gotChk = 0;
              std::vector<uint8_t> infChk;
              uint32_t inflatedChk = 0;
              char headChk[33] = {0};
              if (geometryOk) {
                auto &vfsChk = mcla::vfs::RpfVirtualFileSystem::Instance();
                mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fhChk;
                if (vfsChk.OpenFile("xarchive_cache.rpf", fhChk)) {
                  fhChk.raw_positional = true;
                  rawChk.resize(oStored);
                  if (vfsChk.ReadFileAt(fhChk, oOff, rawChk.data(), oStored, gotChk) &&
                      gotChk >= oStored) {
                    for (size_t k = 0; k < 16 && k < rawChk.size(); ++k) {
                      const uint8_t c = rawChk[k];
                      headChk[k] = (c >= 0x20u && c < 0x7Fu) ? static_cast<char>(c) : '.';
                    }
                    if (mcla::RawInflate(rawChk.data(), oStored, infChk, oLogical))
                      inflatedChk = static_cast<uint32_t>(infChk.size());
                  }
                  vfsChk.CloseFile(fhChk);
                }
              }
              MCLA_LOG_WARN(
                  "ARC-ONDEMAND-RAW rec={:08X} off={:08X} stored={} expect={} "
                  "got={} inflated={} rawHead16='{}'",
                  arRec, oOff, oStored, oLogical, gotChk, inflatedChk, headChk);
            }
          }
        }
      }

      const bool arFull = (origRet == amIn6);
      const bool arClamp =
          (!arFull && origRet != 0u && origRet < amIn6 &&
           arBody.buf != 0u && arBody.size != 0u &&
           amPrePos < arBody.size && origRet == arBody.size - amPrePos);
      if (arFull || arClamp) {
        a4312Gate = true;
        const uint32_t arPos = amPrePos;
        const MclaArcWindowResult ar =
            MclaArcWindowDeliver(arRec, arPos, amIn5, amIn6, arBody);
        a4312Ar = ar;
        if (ar.delivered != 0u) {
        static std::atomic<uint32_t> s_arDeliver{0};
        const uint64_t arN = s_arDeliver.fetch_add(1) + 1;

        const uint32_t arWantHead = 0x72677861u;
        MCLA_LOG_WARN(
            "ARC-WINDOW #{} rec={:08X} path='{}' win={:08X} pos={} req={} "
            "want={} done={} body={:08X} bodySize={} w1={:08X} posOk={} "
            "head={:08X} wantHead={:08X} headIs={}",
            arN, arRec, arBody.path.c_str(), amIn5, arPos, amIn6, ar.want,
            ar.done, arBody.buf, arBody.size, ar.w1, ar.posInside,
            ar.head, arWantHead, ar.head == arWantHead ? 1 : 0);
        ctx.r3.u32 = ar.want;
        }
      }
    }
  }

  if (!a4312Ar.delivered && MclaWinwrIsWindowBase(amIn5)) {
    static std::atomic<uint32_t> s_4312{0};
    const uint64_t n4 = s_4312.fetch_add(1) + 1;
    if (n4 <= 96u || (n4 % 256u) == 0u) {
      uint32_t pW1 = 0u;
      MclaServedBody pBody{};
      if (amPreRec != 0u && amPreRec != 0xCDCDCDCDu) {
        auto &memP = mcla::kernel::GuestMemoryHeap::Instance();
        (void)memP.ReadU32BE(amPreRec + 4u, &pW1);
        std::lock_guard<std::mutex> lk(g_servedMtx);
        auto it = g_servedByEntry.find(amPreRec);
        if (it != g_servedByEntry.end())
          pBody = it->second;
      }
      const uint32_t pPosIn =
          (pBody.size != 0u && amPrePos < pBody.size) ? 1u : 0u;

      char winHead[49] = {}, winSeam[49] = {};
      {
        auto &memW = mcla::kernel::GuestMemoryHeap::Instance();
        unsigned char rawW[48];
        const auto printable = [&](uint32_t va, char *out) {
          if (!memW.ReadBytes(va, rawW, 48)) return;
          for (int i = 0; i < 48; ++i)
            out[i] = (rawW[i] >= 32 && rawW[i] < 127) ? (char)rawW[i] : '.';
        };
        printable(amIn5, winHead);
        printable(amIn5 + 1362u, winSeam);
      }
      MCLA_LOG_WARN(
          "T4312-UNDELIVERED #{} gate={} ret={} req={} retEq={} rec={:08X} "
          "win={:08X} pos={} w1={:08X} bodySize={} posIn={} want={} done={} "
          "tid={} head='{}' at1362='{}'",
          n4, a4312Gate ? 1u : 0u, a4312Ret, amIn6,
          (a4312Ret == amIn6) ? 1u : 0u, amPreRec, amIn5, amPrePos, pW1,
          pBody.size, pPosIn, a4312Ar.want, a4312Ar.done,
          GetCurrentThreadId(), winHead, winSeam);
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_82187820);
static std::atomic<uint32_t> s_h87820{0};
PPC_FUNC(sub_82187820) {
  FN_FIRE("gpu_device:sub_82187820");
  const uint32_t n = s_h87820.fetch_add(1) + 1;
  if (n <= 8 || (n % 100) == 0) {
    auto &memP = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t f[6] = {0};
    for (int i = 0; i < 6; ++i)
      memP.ReadU32BE(ctx.r4.u32 + i * 4u, &f[i]);

    char head[25] = {0};
    {
      unsigned char raw[24] = {0};
      if (ctx.r4.u32 >= 0x1000u && memP.ReadBytes(ctx.r4.u32, raw, 24)) {
        for (int i = 0; i < 24; ++i)
          head[i] = (raw[i] >= 32 && raw[i] < 127) ? (char)raw[i] : '.';
      }
    }
    MCLA_LOG_WARN("BOOTPATH sub_82187820 #{} r3={:08X} r4={:08X} "
                  "desc=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] head='{}'",
                  n, ctx.r3.u32, ctx.r4.u32, f[0], f[1], f[2], f[3], f[4],
                  f[5], head);
  }
  const uint32_t preLr = static_cast<uint32_t>(ctx.lr);
  __imp__sub_82187820(ctx, base);

  if (n <= 8)
    MCLA_LOG_WARN("BOOTPATH-RET #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, preLr);
}

PPC_FUNC_IMPL(__imp__sub_823DB730);

PPC_FUNC(sub_823DB730) {
  FN_FIRE("gpu_device:sub_823DB730");
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  if (lr < 0x82187820u || lr >= 0x82187A00u) {
    if ((lr >= 0x822C2EA8u && lr < 0x822C3400u) || lr == 0x8238EC3Cu) {
      static std::atomic<uint32_t> s_c2db{0};
      const uint32_t nc = s_c2db.fetch_add(1) + 1;
      if (nc <= 4) {
        MCLA_LOG_WARN("F836-DB730 #{} r3={:08X} r4={:08X} b[r3]={:02X} b[r4]={:02X} "
                      "b[r3+1]={:02X} b[r4+1]={:02X} lr={:08X} tid={:08X}",
                      nc, ctx.r3.u32, ctx.r4.u32,
                      mcla::native::ReadGuestU8(ctx.r3.u32),
                      mcla::native::ReadGuestU8(ctx.r4.u32),
                      mcla::native::ReadGuestU8(ctx.r3.u32 + 1),
                      mcla::native::ReadGuestU8(ctx.r4.u32 + 1),
                      lr, GetCurrentThreadId());
      }
    }
    __imp__sub_823DB730(ctx, base);
    return;
  }
  static std::atomic<uint32_t> s_sc{0};
  const uint32_t n = s_sc.fetch_add(1) + 1;
  const uint32_t a3 = ctx.r3.u32, a4 = ctx.r4.u32;
  auto &memS = mcla::kernel::GuestMemoryHeap::Instance();
  auto peek = [&memS](uint32_t a, int back) {
    std::string s;
    if (a < 0x1000u || a == 0xCDCDCDCDu)
      return std::string("<bad>");
    const uint32_t at = a - static_cast<uint32_t>(back);
    unsigned char raw[32] = {0};
    if (!memS.ReadBytes(at, raw, 32))
      return std::string("<unread>");
    for (unsigned char c : raw)
      s += (c >= 32u && c < 127u) ? static_cast<char>(c) : (c ? '?' : '.');
    return s;
  };
  __imp__sub_823DB730(ctx, base);
  if (n <= 120)
    MCLA_LOG_WARN("DB730-LOADER #{} r3={:08X}['{}'] r4={:08X}['{}'@-24] "
                  "ret={:08X} lr={:08X}",
                  n, a3, peek(a3, 0), a4, peek(a4, 24), ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_821CA490);
extern "C" void __imp__sub_821CA490(PPCContext &, uint8_t *); PPC_FUNC(sub_821CA490) { if (MclaPureVa(0x821CA490u)) { MclaPureCall(0x821CA490u, __imp__sub_821CA490, ctx, base); return; }
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  if (lr != 0x821878A0u) {
    __imp__sub_821CA490(ctx, base);
    return;
  }
  static std::atomic<uint32_t> s_gs{0};
  const uint32_t n = s_gs.fetch_add(1) + 1;
  const uint32_t a3 = ctx.r3.u32;
  __imp__sub_821CA490(ctx, base);
  if (n <= 40)
    MCLA_LOG_WARN("A490-LOADER #{} self={:08X} -> r3={:08X} r4={:08X} r5={:08X} "
                  "(r4 is the loop gate)",
                  n, a3, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
}

static std::string MclaRttiName(uint32_t obj) {
  auto &m = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t vt = 0, col = 0, td = 0;
  if (!m.ReadU32BE(obj, &vt) || !m.ReadU32BE(vt - 4u, &col) || !m.ReadU32BE(col + 12u, &td)) return "?";
  char n[64] = {};
  unsigned char b[63] = {};
  if (!m.ReadBytes(td + 8u, b, 63)) return "?";
  for (int k = 0; k < 63 && b[k]; ++k) n[k] = (b[k] >= 32 && b[k] < 127) ? char(b[k]) : '?';
  return n;
}
PPC_FUNC_IMPL(__imp__sub_826E5B30);
extern "C" void __imp__sub_826E5B30(PPCContext &, uint8_t *); PPC_FUNC(sub_826E5B30) { if (MclaNoHostServe(32)) { __imp__sub_826E5B30(ctx, base); return; }
  static std::atomic<uint32_t> s_c9{0};
  const uint32_t c = s_c9.fetch_add(1) + 1;
  auto &m = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t o = 0, p12 = 0, vt = 0;
  (void)m.ReadU32BE(ctx.r3.u32 + 104u, &o);
  if (o) { (void)m.ReadU32BE(o + 12u, &p12); (void)m.ReadU32BE(o, &vt); }
  if (c <= 12 || (c % 500u) == 0u || (o != 0 && p12 == 0))
    MCLA_LOG_DEBUG("TEMP-C9 #{} self={:08X}'{}' lr={:08X} obj104={:08X} vt={:08X}'{}' obj+12={:08X}",
                   c, ctx.r3.u32, MclaRttiName(ctx.r3.u32), static_cast<uint32_t>(ctx.lr), o, vt,
                   o ? MclaRttiName(o) : std::string("-"), p12);
  __imp__sub_826E5B30(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_826E6C50);
extern "C" void __imp__sub_826E6C50(PPCContext &, uint8_t *); PPC_FUNC(sub_826E6C50) { if (MclaNoHostServe(32)) { __imp__sub_826E6C50(ctx, base); return; }
  static std::atomic<uint32_t> s_c9b{0};
  const uint32_t c = s_c9b.fetch_add(1) + 1;
  const uint32_t self = ctx.r3.u32, lr = static_cast<uint32_t>(ctx.lr);
  auto &m = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t np = 0; char nm[33] = {}; unsigned char b[32] = {};
  (void)m.ReadU32BE(self + 172u, &np);
  {
    uint8_t px = 0xFF; uint32_t ic = 0, ms = 0;
    (void)m.ReadU8(self + 108u, &px); (void)m.ReadU32BE(self + 12u, &ic); (void)m.ReadU32BE(self + 128u, &ms);
    MCLA_LOG_DEBUG("TEMP-C9D self={:08X} isProxy={} instCount={} maxSpeed={:08X}", self, px, ic, ms);
  }
  {
    uint32_t mo = 0, mvt = 0, f16 = 0;
    (void)m.ReadU32BE(self + 168u, &mo);
    if (mo) { (void)m.ReadU32BE(mo, &mvt); if (mvt) (void)m.ReadU32BE(mvt + 16u, &f16); }
    uint32_t w[8] = {};
    for (int k = 0; mo && k < 8; ++k) (void)m.ReadU32BE(mo + 4u * k, &w[k]);
    MCLA_LOG_DEBUG("TEMP-C9C self={:08X} model={:08X}'{}' vt16={:08X} w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                   self, mo, mo ? MclaRttiName(mo) : std::string("-"), f16, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  }
  if (np && m.ReadBytes(np, b, 32)) for (int k = 0; k < 32 && b[k]; ++k) nm[k] = (b[k] >= 32 && b[k] < 127) ? char(b[k]) : '?';
  __imp__sub_826E6C50(ctx, base);
  if (c <= 40 || ctx.r3.u32 == 0)
    MCLA_LOG_DEBUG("TEMP-C9B #{} self={:08X}'{}' name='{}' lr={:08X} bound={:08X}", c, self,
                   MclaRttiName(self), nm, lr, ctx.r3.u32);
}

static std::mutex g_f931Mtx;
static std::unordered_set<uint32_t> g_f931Inited;
static void MclaNoteInflateInit(uint32_t zs) {
  std::lock_guard<std::mutex> lk(g_f931Mtx);
  g_f931Inited.insert(zs);
}
PPC_FUNC_IMPL(__imp__sub_821CD298);
extern "C" void __imp__sub_821CD298(PPCContext &, uint8_t *); PPC_FUNC(sub_821CD298) { if (MclaPureVa(0x821CD298u)) { MclaPureCall(0x821CD298u, __imp__sub_821CD298, ctx, base); return; }
  const uint32_t dev = ctx.r3.u32, h = ctx.r4.u32;
  auto &m = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t entry = 0, flags = 0;
  const bool inRange = static_cast<int32_t>(h) >= 0 && h < 16u;
  const uint32_t fd = dev + h * 68u;
  bool inited = false, touched = false;
  if (inRange && m.ReadU32BE(fd + 40u, &entry) && entry != 0 && m.ReadU32BE(entry + 12u, &flags) &&
      (flags & 0x40000000u)) {
    {
      std::lock_guard<std::mutex> lk(g_f931Mtx);
      inited = g_f931Inited.erase(fd + 52u) != 0;
    }
    (void)m.WriteU32BE(entry + 12u, inited ? (flags & ~0x80000000u) : (flags | 0x80000000u));
    touched = true;
  }
  __imp__sub_821CD298(ctx, base);

  if (touched) (void)m.WriteU32BE(entry + 12u, flags);
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  if (touched && (n <= 8 || (n % 500u) == 0u))
    MCLA_LOG_DEBUG("F931-CLOSE #{} fd={:08X} entry={:08X} flags={:08X} inflateEnd={}", n, fd, entry, flags, inited ? 1 : 0);
}

PPC_FUNC_IMPL(__imp__sub_821DEBA8);
extern "C" void __imp__sub_821DEBA8(PPCContext &, uint8_t *); PPC_FUNC(sub_821DEBA8) { if (MclaPureVa(0x821DEBA8u)) { MclaPureCall(0x821DEBA8u, __imp__sub_821DEBA8, ctx, base); return; }
  static std::atomic<uint32_t> s_c8{0};
  const uint32_t c = s_c8.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr), wb = ctx.r4.u32, zs = ctx.r3.u32;
  __imp__sub_821DEBA8(ctx, base);
  if (lr == 0x821CCFC4u && ctx.r3.u32 == 0u) MclaNoteInflateInit(zs);
  if (c <= 16 || (c % 200u) == 0u)
    MCLA_LOG_DEBUG("TEMP-C8-INFLATEINIT #{} lr={:08X} windowBits={} ret={}", c, lr,
                   static_cast<int32_t>(wb), static_cast<int32_t>(ctx.r3.u32));
}

PPC_FUNC_IMPL(__imp__sub_821CFAA8);
extern "C" void __imp__sub_821CFAA8(PPCContext &, uint8_t *); PPC_FUNC(sub_821CFAA8) { if (MclaPureVa(0x821CFAA8u)) { MclaPureCall(0x821CFAA8u, __imp__sub_821CFAA8, ctx, base); return; }
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  if (lr < 0x82187820u || lr >= 0x82187A00u) {

    if (lr >= 0x82194CB8u && lr < 0x82196CB8u) {
      static std::atomic<uint32_t> s_c7{0};
      const uint32_t c = s_c7.fetch_add(1) + 1;
      if (c <= 8 || (c % 200000u) == 0u) {
        auto &m7 = mcla::kernel::GuestMemoryHeap::Instance();
        uint32_t w[8] = {};
        for (int k = 0; k < 8; ++k) (void)m7.ReadU32BE(ctx.r3.u32 + k * 4u, &w[k]);
        char tok[33] = {};
        unsigned char tb[32] = {};
        if (m7.ReadBytes(ctx.r4.u32, tb, 32))
          for (int k = 0; k < 32 && tb[k]; ++k) tok[k] = (tb[k] >= 32 && tb[k] < 127) ? char(tb[k]) : '?';
        MCLA_LOG_DEBUG("TEMP-C7-TOKEN #{} lr={:08X} obj={:08X} w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] buf='{}'",
                       c, lr, ctx.r3.u32, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], tok);
        if (c == 200000u && w[3] >= 0x82860C18u && w[3] < 0x82860C18u + 12u * 40u) {
          const uint32_t si = (w[3] - 0x82860C18u) / 40u;
          uint32_t sl[10] = {};
          for (int k = 0; k < 10; ++k) (void)m7.ReadU32BE(w[3] + k * 4u, &sl[k]);
          std::string vis;
          unsigned char bb[4096] = {};
          if (m7.ReadBytes(0x82860DF8u + si * 0x1000u, bb, sizeof bb))
            for (unsigned char ch : bb) vis += (ch >= 32 && ch < 127) ? char(ch) : (ch == 10 ? '|' : '.');
          MCLA_LOG_DEBUG("TEMP-C7-SLOT slot={} w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] buf4k='{}'",
                         si, sl[0], sl[1], sl[2], sl[3], sl[4], sl[5], sl[6], sl[7], sl[8], sl[9], vis.substr(0, 1200));
        }
      }
    }
    __imp__sub_821CFAA8(ctx, base);
    return;
  }
  static std::atomic<uint32_t> s_rd{0};
  const uint32_t n = s_rd.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32, dst = ctx.r4.u32, cnt = ctx.r5.u32;
  auto &memR = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t f[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  for (int k = 0; k < 8; ++k)
    (void)memR.ReadU32BE(obj + k * 4u, &f[k]);

  uint32_t s[4] = {0, 0, 0, 0};
  const uint32_t slotBase = 0x82860740u + (f[5] < 16u ? f[5] * 16u : 0u);
  for (int k = 0; k < 4; ++k)
    (void)memR.ReadU32BE(slotBase + k * 4u, &s[k]);
  uint32_t wdev = 0, whandle = 0;
  (void)memR.ReadU32BE(f[3], &wdev);
  (void)memR.ReadU32BE(f[3] + 4u, &whandle);

  char bufvis[65] = {0};
  {
    unsigned char braw[64] = {0};
    if (dst && memR.ReadBytes(dst, braw, 64)) {
      for (int k = 0; k < 64; ++k) {
        const unsigned char c = braw[k];
        if (c == 0)
          break;
        bufvis[k] = (c >= 32u && c < 127u) ? static_cast<char>(c) : '?';
      }
    }
  }
  __imp__sub_821CFAA8(ctx, base);
  if (n <= 60 || (n % 100) == 0)
    MCLA_LOG_WARN("CFAA8-LOADER #{} obj={:08X} words=[{:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X}] dst={:08X} cnt={} "
                  "ret={:08X} lr={:08X} | wrap@{:08X}=[{:08X},{:08X}] "
                  "slot[{}]=[{:08X} {:08X} {:08X} {:08X}] buf='{}'",
                  n, obj, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], dst,
                  cnt, ctx.r3.u32, lr, f[3], wdev, whandle, f[5], s[0], s[1],
                  s[2], s[3], bufvis);
}

PPC_FUNC_IMPL(__imp__sub_82188E50);
PPC_FUNC(sub_82188E50) {
  FN_FIRE("gpu_device:sub_82188E50");
  static std::atomic<uint32_t> s_lineN{0};
  const uint32_t n = s_lineN.fetch_add(1) + 1;

  if (n <= 600 || (n % 500) == 0) {
    auto &memL = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t buf = ctx.r3.u32;
    char text[129] = {0};
    bool got = false;
    if (buf >= 0x1000u && buf != 0xCDCDCDCDu) {
      unsigned char raw[128] = {0};
      got = memL.ReadBytes(buf, raw, 128);
      for (int i = 0; i < 128; ++i) {
        const unsigned char c = raw[i];
        if (c == 0) break;
        text[i] = (c >= 32 && c < 127) ? static_cast<char>(c) : '.';
      }
    }

    const char *src = "unknown";
    if (buf >= 0x82000000u && buf < 0x82AD3000u)
      src = "IMAGE-rdata";
    else if (buf >= 0x8E000000u && buf < 0x90000000u)
      src = "GUEST-STACK";
    else if (buf >= 0xA0000000u && buf < 0xC0000000u)
      src = "HOST-HOLE";
    else
      src = "OTHER";
    MCLA_LOG_WARN("LISTLINE sub_82188E50 #{} r3={:08X} r4={:08X} lr={:08X} "
                  "read={} src={} text='{}'",
                  n, buf, ctx.r4.u32, static_cast<uint32_t>(ctx.lr), got ? 1 : 0,
                  src, text);
  }
  __imp__sub_82188E50(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8268A828);
static std::atomic<uint32_t> s_h8268A828{0};
extern "C" void __imp__sub_8268A828(PPCContext &, uint8_t *); PPC_FUNC(sub_8268A828) { if (MclaNoHostServe(32)) { __imp__sub_8268A828(ctx, base); return; }
  const uint32_t n = s_h8268A828.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_8268A828 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_8268A828(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_826DB370);
static std::atomic<uint32_t> s_h826DB370{0};
extern "C" void __imp__sub_826DB370(PPCContext &, uint8_t *); PPC_FUNC(sub_826DB370) { if (MclaNoHostServe(32)) { __imp__sub_826DB370(ctx, base); return; }
  const uint32_t n = s_h826DB370.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_826DB370 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_826DB370(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_8226D638);
static std::atomic<uint32_t> s_h8226D638{0};
PPC_FUNC(sub_8226D638) {
  FN_FIRE("gpu_device:sub_8226D638");
  const uint32_t n = s_h8226D638.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_8226D638 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_8226D638(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_822C9DD8);
static std::atomic<uint32_t> s_h822C9DD8{0};
PPC_FUNC(sub_822C9DD8) {
  FN_FIRE("gpu_device:sub_822C9DD8");
  const uint32_t n = s_h822C9DD8.fetch_add(1) + 1;
  if (n <= 8)
    MCLA_LOG_DEBUG("TEMP-LOADCITY #{} r3={:08X} lr={:08X}", n, ctx.r3.u32,
                   static_cast<uint32_t>(ctx.lr));
  __imp__sub_822C9DD8(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822C79A0);
static std::atomic<uint32_t> s_h822C79A0{0};
PPC_FUNC(sub_822C79A0) {
  FN_FIRE("gpu_device:sub_822C79A0");
  const uint32_t n = s_h822C79A0.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_DEBUG("PLUSER sub_822C79A0 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822C79A0(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822DA210);
static std::atomic<uint32_t> s_h822DA210{0};
PPC_FUNC(sub_822DA210) {
  FN_FIRE("gpu_device:sub_822DA210");
  const uint32_t n = s_h822DA210.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_822DA210 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822DA210(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822DC388);
static std::atomic<uint32_t> s_h822DC388{0};
PPC_FUNC(sub_822DC388) {
  FN_FIRE("gpu_device:sub_822DC388");
  const uint32_t n = s_h822DC388.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_822DC388 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822DC388(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822E9398);
static std::atomic<uint32_t> s_h822E9398{0};
PPC_FUNC(sub_822E9398) {
  FN_FIRE("gpu_device:sub_822E9398");
  const uint32_t n = s_h822E9398.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_822E9398 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822E9398(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822ED628);
static std::atomic<uint32_t> s_h822ED628{0};
PPC_FUNC(sub_822ED628) {
  FN_FIRE("gpu_device:sub_822ED628");
  const uint32_t n = s_h822ED628.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_822ED628 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822ED628(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822F8718);
static std::atomic<uint32_t> s_h822F8718{0};
PPC_FUNC(sub_822F8718) {
  FN_FIRE("gpu_device:sub_822F8718");
  const uint32_t n = s_h822F8718.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_822F8718 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822F8718(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_822F9268);
static std::atomic<uint32_t> s_h822F9268{0};
PPC_FUNC(sub_822F9268) {
  FN_FIRE("gpu_device:sub_822F9268");
  const uint32_t n = s_h822F9268.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_822F9268 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_822F9268(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_82300928);
static std::atomic<uint32_t> s_h82300928{0};
PPC_FUNC(sub_82300928) {
  FN_FIRE("gpu_device:sub_82300928");
  const uint32_t n = s_h82300928.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_82300928 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_82300928(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_82363990);
static std::atomic<uint32_t> s_h82363990{0};
PPC_FUNC(sub_82363990) {
  FN_FIRE("gpu_device:sub_82363990");
  const uint32_t n = s_h82363990.fetch_add(1) + 1;
  if (n <= 2)
    MCLA_LOG_INFO("PLUSER sub_82363990 #{} r3={:08X} lr={:08X}",
                  n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_82363990(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821CB488);
static std::atomic<uint32_t> s_hCB488{0};
extern "C" void __imp__sub_821CB488(PPCContext &, uint8_t *); PPC_FUNC(sub_821CB488) { if (MclaPureVa(0x821CB488u)) { MclaPureCall(0x821CB488u, __imp__sub_821CB488, ctx, base); return; }
  const uint32_t n = s_hCB488.fetch_add(1) + 1;

  if (ctx.r3.u32 == 0 || ctx.r3.u32 == 0xCDCDCDCDu) {
    if (n <= 40 || (n % 200) == 0)
      MCLA_LOG_WARN("GETDEV-NULL #{} lr={:08X} -> memory-dev", n,
                    static_cast<uint32_t>(ctx.lr));
    EnsureMemoryDeviceVtable();
    ctx.r3.u32 = kMemDeviceObj;
    return;
  }

  {

    char path5[kGuestPathBuf] = {0};
    MclaReadGuestPath(path5, sizeof(path5), ctx.r3.u32);
    MclaSanitizePath(path5, sizeof(path5));
    if (path5[0] == 0) {
      MCLA_LOG_WARN("GETDEV-EMPTY #{} lr={:08X} -> memory-dev",
                    n, static_cast<uint32_t>(ctx.lr));
      EnsureMemoryDeviceVtable();
      ctx.r3.u32 = kMemDeviceObj;
      return;
    }
  }
  if (n <= 200 || (n % 100) == 0) {
    auto &memR = mcla::kernel::GuestMemoryHeap::Instance();

    char path[kGuestPathBuf] = {0};
    MclaReadGuestPath(path, sizeof(path), ctx.r3.u32);
    MclaSanitizePath(path, sizeof(path));
    uint32_t arr = 0;
    uint16_t cnt = 0, cap = 0;
    memR.ReadU32BE(0x82860844u, &arr);
    memR.ReadU16BE(0x82860848u, &cnt);
    memR.ReadU16BE(0x8286084Au, &cap);
    uint32_t lockFlag = 0;
    (void)memR.ReadU32BE(0x82855A0Cu, &lockFlag);
    MCLA_LOG_WARN("GETDEV #{} path='{}' arr={:08X} cnt={} cap={} lockFlag={:08X}",
                  n, path, arr, cnt, cap, lockFlag);
    if (n <= 3) {

      auto dumpHeap = [&](const char *tag, uint32_t base) {
        uint32_t f0 = 0, f4 = 0, c76 = 0, f152 = 0, f248 = 0;
        (void)memR.ReadU32BE(base + 0u, &f0);
        (void)memR.ReadU32BE(base + 4u, &f4);
        (void)memR.ReadU32BE(base + 76u, &c76);
        (void)memR.ReadU32BE(base + 152u, &f152);
        (void)memR.ReadU32BE(base + 248u, &f248);
        MCLA_LOG_WARN("HEAP76 {} @{:08X} vt={:08X} +4={:08X} +76={:08X} "
                      "+152={:08X} +248={:08X}",
                      tag, base, f0, f4, c76, f152, f248);
      };
      dumpHeap("simple", 0x82830CD8u);
      dumpHeap("buddyA", 0x82830C10u);
      dumpHeap("buddyB", 0x82830B50u);
      dumpHeap("dual  ", 0x82830B40u);
    }
    for (uint32_t e = 0; arr != 0 && e < 2 && e <= cnt; ++e) {
      const uint32_t eb = arr + e * 276u;
      uint16_t flag = 0, len = 0, dcnt = 0, dcap = 0;
      uint32_t hold = 0, d0 = 0, d1 = 0, vt0 = 0, vt1 = 0;
      char name[17] = {0};
      memR.ReadBytes(eb, name, 16);
      MclaSanitizePath(name, sizeof(name));
      memR.ReadU16BE(eb + 262u, &flag);
      memR.ReadU16BE(eb + 264u, &len);
      memR.ReadU32BE(eb + 268u, &hold);
      memR.ReadU16BE(eb + 272u, &dcnt);
      memR.ReadU16BE(eb + 274u, &dcap);
      if (hold) {
        memR.ReadU32BE(hold, &d0);
        memR.ReadU32BE(hold + 4u, &d1);

        if (d0) (void)memR.ReadU32BE(d0, &vt0);
        if (d1) (void)memR.ReadU32BE(d1, &vt1);
      }

      uint32_t vtNullMask = hold ? 0u : 4u;
      if (hold) {
        if (d0 == 0) vtNullMask |= 1u;
        if (d1 == 0) vtNullMask |= 2u;
      }
      uint32_t d0pfx = 0, d1pfx = 0;
      if (d0) (void)memR.ReadU32BE(d0 + 36u, &d0pfx);
      if (d1) (void)memR.ReadU32BE(d1 + 36u, &d1pfx);
      MCLA_LOG_WARN(
          "GETDEV-E{} [name='{}' flag={:x} len={} hold={:08X} dcnt={:04X} "
          "dcap={:04X} d0={:08X} vt0={:08X} pfx0={:08X} d1={:08X} vt1={:08X} "
          "pfx1={:08X} vtNullMask={}]",
          e, name, flag, len, hold, dcnt, dcap, d0, vt0, d0pfx, d1, vt1, d1pfx,
          vtNullMask);
    }
  }
  const uint32_t pathG = ctx.r3.u32;
    EnsureMemoryDeviceVtable();
  __imp__sub_821CB488(ctx, base);
  if (n <= 80 || (n % 200) == 0) {
    auto &memR = mcla::kernel::GuestMemoryHeap::Instance();
    char path[kGuestPathBuf] = {0};
    if (n <= 80 && pathG != 0 && pathG != 0xCDCDCDCDu) {

      MclaReadGuestPath(path, sizeof(path), pathG);
      MclaSanitizePath(path, sizeof(path));
    }
    const uint32_t ret = ctx.r3.u32;
    if (ret != 0 && ret != 0xFFFFFFFFu && path[0] != '\0') {
      ProbeRecordDevicePath(ret, path);
    }
    uint32_t vt = 0;
    if (ret != 0 && ret != 0xFFFFFFFFu)
      (void)memR.ReadU32BE(ret, &vt);
    MCLA_LOG_WARN("GETDEV-RET #{} path='{}' ret={:08X} vt={:08X}", n, path,
                  ret, vt);
  }
}

PPC_FUNC_IMPL(__imp__sub_821CB9D8);
static std::atomic<uint32_t> s_hMnt{0};
extern "C" void __imp__sub_821CB9D8(PPCContext &, uint8_t *); PPC_FUNC(sub_821CB9D8) { if (MclaPureVa(0x821CB9D8u)) { MclaPureCall(0x821CB9D8u, __imp__sub_821CB9D8, ctx, base); return; }
  const uint32_t n = s_hMnt.fetch_add(1) + 1;
  if (n <= 40) {
    auto &memR = mcla::kernel::GuestMemoryHeap::Instance();

    char path[kGuestPathBuf] = {0};
    MclaReadGuestPath(path, sizeof(path), ctx.r3.u32);
    MclaSanitizePath(path, sizeof(path));
    const uint32_t dev = ctx.r4.u32;
    uint32_t vt = 0;
    memR.ReadU32BE(dev, &vt);
    MCLA_LOG_WARN("MOUNT76 #{} path='{}' dev={:08X} vt={:08X} flag={:x} lr={:08X}",
                  n, path, dev, vt, ctx.r5.u32 & 0xFFu,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821CB9D8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821CB070);
static std::atomic<uint32_t> s_hCB070{0};
extern "C" void __imp__sub_821CB070(PPCContext &, uint8_t *); PPC_FUNC(sub_821CB070) { if (MclaPureVa(0x821CB070u)) { MclaPureCall(0x821CB070u, __imp__sub_821CB070, ctx, base); return; }
  const uint32_t n = s_hCB070.fetch_add(1) + 1;
  if (n <= 12) {
    auto &memR = mcla::kernel::GuestMemoryHeap::Instance();
    char p3[40] = {0}, p4[40] = {0};
    memR.ReadBytes(ctx.r3.u32, p3, 32);
    MclaSanitizePath(p3, sizeof(p3));
    memR.ReadBytes(ctx.r4.u32, p4, 32);
    MclaSanitizePath(p4, sizeof(p4));
    uint32_t vt = 0;
    (void)memR.ReadU32BE(ctx.r3.u32, &vt);
    MCLA_LOG_WARN("EMB76 #{} r3={:08X} [vt={:08X} s3='{}'] r4={:08X} s4='{}' lr={:08X}",
                  n, ctx.r3.u32, vt, p3, ctx.r4.u32, p4,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_821CB070(ctx, base);
}

static std::mutex g_nestedNameMtx;
static std::vector<std::string> g_nestedNames;

static void MclaRememberNestedArchive(const std::string &name) {
  std::lock_guard<std::mutex> lk(g_nestedNameMtx);
  for (const auto &nm : g_nestedNames) {
    if (nm == name)
      return;
  }
  g_nestedNames.push_back(name);
}

static std::vector<std::string> MclaNestedArchiveNames() {
  std::lock_guard<std::mutex> lk(g_nestedNameMtx);
  return g_nestedNames;
}

static inline uint32_t MclaRotl32(uint32_t v, unsigned n) {
  n &= 31u;
  return n ? ((v << n) | (v >> (32u - n))) : v;
}
static inline int32_t MclaS8(uint32_t v) {
  return static_cast<int32_t>(static_cast<int8_t>(static_cast<uint8_t>(v)));
}

static uint32_t MclaTocHash(const char *s, uint32_t seed) {
  if (!s || !s[0])
    return seed;
  const uint8_t *p = reinterpret_cast<const uint8_t *>(s);
  uint32_t h = seed;

  const uint32_t t = static_cast<uint32_t>(MclaS8(p[0]) - 34);
  const uint32_t clz = (t == 0) ? 32u : static_cast<uint32_t>(__builtin_clz(t));
  const uint32_t r7 = MclaRotl32(clz, 27) & 1u;
  if (r7 != 0)
    ++p;
  for (;;) {
    uint32_t raw = *p;
    int32_t cur = MclaS8(raw);
    if (cur == 0)
      break;
    for (;;) {
      if (r7 == 0 || cur != 34) {
        const int32_t folded = MclaS8(raw);
        ++p;
        uint32_t f;
        if (folded >= 65 && folded <= 90)
          f = static_cast<uint32_t>(folded + 32);
        else if (folded == 92)
          f = 47u;
        else
          f = static_cast<uint32_t>(folded);
        const uint32_t nxt = *p;
        h = f + h;
        h = (MclaRotl32(h, 10) & 0xFFFFFC00u) + h;
        h = (MclaRotl32(h, 26) & 0x3FFFFFFu) ^ h;
        if (MclaS8(nxt) == 0)
          break;
        raw = nxt;
        cur = MclaS8(nxt);
      } else {
        break;
      }
    }
    break;
  }
  h = (MclaRotl32(h, 3) & 0xFFFFFFF8u) + h;
  h = h ^ (MclaRotl32(h, 21) & 0x1FFFFFu);
  h = h + (MclaRotl32(h, 15) & 0xFFFF8000u);
  return h;
}

struct MclaTocRec {
  uint32_t obj;
  uint32_t slot;
  uint32_t hash;
  uint32_t logical;
  uint32_t w8;
  uint32_t w12;
  uint32_t off;
  uint32_t stored;
  uint32_t depth;
  uint32_t chain[3];
};

static std::mutex g_tocIdxMtx;
static std::unordered_map<uint32_t, std::vector<MclaTocRec>> g_tocByHash;

struct MclaTocObjRow {
  uint32_t obj;
  uint32_t hits;

  char first[kGuestPathBuf];
};
static std::mutex g_tocObjMtx;
static std::vector<MclaTocObjRow> g_tocObjs;
static void MclaNoteTocObj(uint32_t obj, const char *path) {
  if (!obj)
    return;
  std::lock_guard<std::mutex> lk(g_tocObjMtx);
  for (auto &r : g_tocObjs) {
    if (r.obj == obj) {
      ++r.hits;
      return;
    }
  }
  if (g_tocObjs.size() >= 32u)
    return;
  MclaTocObjRow row{};
  row.obj = obj;
  row.hits = 1;
  if (path) {
    std::strncpy(row.first, path, sizeof(row.first) - 1);
    MclaSanitizePath(row.first, sizeof(row.first));
  }
  g_tocObjs.push_back(row);
}

struct MclaTocObs {
  uint32_t entry;
  uint32_t w[4];

  char path[kGuestPathBuf];
};
static std::mutex g_tocObsMtx;
static std::vector<MclaTocObs> g_tocObs;
static void MclaNoteTocObs(uint32_t entry, const uint32_t w[4],
                           const char *path) {
  if (!entry)
    return;
  std::lock_guard<std::mutex> lk(g_tocObsMtx);
  if (g_tocObs.size() >= 256u)
    return;
  MclaTocObs o{};
  o.entry = entry;
  for (int i = 0; i < 4; ++i)
    o.w[i] = w[i];
  if (path) {
    std::strncpy(o.path, path, sizeof(o.path) - 1);
    MclaSanitizePath(o.path, sizeof(o.path));
  }
  g_tocObs.push_back(o);
}

struct MclaTocWalk {
  uint32_t obj = 0;
  uint32_t arrays = 0, slots = 0, leaves = 0, dirs = 0, refused = 0;
  uint32_t depthMax = 0;
  uint32_t maxDirLo = 0;
  uint32_t minMemberLo = 0xFFFFFFFFu;
  uint32_t dirSlots = 0, memSlots = 0;

  uint32_t memBelowFloor = 0;
  uint32_t memAboveFloor = 0;
  uint32_t memMaskBitsSet = 0;
  uint32_t rangeDups = 0;
  uint32_t maxIdx = 0;
  bool truncated = false;
};

static constexpr uint32_t kTocWalkMaxArrays = 4096u;
static constexpr uint32_t kTocWalkMaxSlots = 400000u;
static constexpr uint32_t kTocWalkMaxDepth = 12u;

static constexpr uint32_t kTocWalkConsoleLeafRows = 256u;

static constexpr const char *kTocWalkLeafDumpName = "toc_leaves.csv";

static constexpr uint32_t kTocDirBit = 0x80000000u;

static constexpr int32_t kTocW1ContainerHeader = 20;

static std::mutex g_tocRangeMtx;
static std::set<uint64_t> g_tocRanges;

static constexpr uint32_t kTocMemberLoFloor = 0x60009u;
static std::atomic<uint32_t> g_tocWalkBase{0};
static std::atomic<uint32_t> g_tocWalkMaxIdx{0};
static std::atomic<uint32_t> g_tocWalkUsable{0};
static std::atomic<const char *> g_tocWalkVerdict{nullptr};

static void MclaTocWalkArray(uint32_t obj, uint32_t base, uint32_t node,
                              uint32_t lo, uint32_t cnt, uint32_t depth,
                              uint32_t chain[3], MclaTocWalk &w) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (depth > kTocWalkMaxDepth || w.arrays >= kTocWalkMaxArrays ||
      w.slots >= kTocWalkMaxSlots) {
    w.truncated = true;
    return;
  }
  if (cnt == 0u || cnt > 200000u || lo > 400000u) {
    ++w.refused;
    return;
  }

  const uint64_t rkey = (static_cast<uint64_t>(node) << 32) |
                        (static_cast<uint64_t>(lo) << 16) |
                        static_cast<uint64_t>(cnt & 0xFFFFu);
  {
    std::lock_guard<std::mutex> lk(g_tocRangeMtx);
    if (!g_tocRanges.insert(rkey).second) {
      ++w.rangeDups;
      return;
    }
  }
  const uint32_t last = lo + cnt - 1u;
  ++w.arrays;
  if (depth > w.depthMax)
    w.depthMax = depth;
  MCLA_LOG_WARN("TOCWALK-SLICE obj={:08X} base={:08X} node={:08X} lo={} "
                "cnt={} depth={} lastIdx={} chain=[{:08X} {:08X} {:08X}]",
                obj, base, node, lo, cnt, depth, last, chain[0], chain[1],
                chain[2]);
  for (uint32_t i = lo; i <= last && i - lo < cnt; ++i) {
    const uint32_t slot = base + i * 16u;
    uint32_t r[4] = {0, 0, 0, 0};
    bool ok = true;
    for (int k = 0; k < 4; ++k) {
      if (!mem.ReadU32BE(slot + static_cast<uint32_t>(k * 4), &r[k])) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      ++w.refused;
      continue;
    }
    ++w.slots;
    if (i > w.maxIdx)
      w.maxIdx = i;

    if (r[2] & kTocDirBit) {
      const uint32_t dlo = r[2] & 0x7FFFFFFFu;
      const uint32_t dcnt = r[3] & 0x3FFFFFFu;
      ++w.dirs;
      ++w.dirSlots;
      if (dlo > w.maxDirLo)
        w.maxDirLo = dlo;
      MCLA_LOG_WARN("TOCWALK-DIR obj={:08X} depth={} h={:08X} idx={} "
                    "slot={:08X} w8={:08X} w12={:08X} -> slice lo={} cnt={} "
                    "of base={:08X} (bit30={})",
                    obj, depth, r[0], i, slot, r[2], r[3], dlo, dcnt, base,
                    (r[2] & 0x40000000u) ? 1 : 0);
      uint32_t sub[3] = {chain[0], chain[1], chain[2]};
      if (depth < 3)
        sub[depth] = r[0];
      MclaTocWalkArray(obj, base, slot, dlo, dcnt, depth + 1, sub, w);
      continue;
    }
    const uint32_t slo = r[2] & kTocMemberOffMask;
    if (slo < w.minMemberLo)
      w.minMemberLo = slo;
    if (slo < kTocMemberLoFloor)
      ++w.memBelowFloor;
    else
      ++w.memAboveFloor;

    if ((r[2] & 0x00C00000u) != 0)
      ++w.memMaskBitsSet;
    ++w.leaves;
    ++w.memSlots;
    MclaTocRec rec{};
    rec.obj = obj;
    rec.slot = slot;
    rec.hash = r[0];
    rec.logical = r[1];
    rec.w8 = r[2];
    rec.w12 = r[3];
    rec.off = r[2] & kTocMemberOffMask;
    rec.stored = r[3] & kTocMemberStoredMask;
    rec.depth = depth;
    rec.chain[0] = chain[0];
    rec.chain[1] = chain[1];
    rec.chain[2] = chain[2];
    {
      std::lock_guard<std::mutex> lk(g_tocIdxMtx);
      g_tocByHash[r[0]].push_back(rec);
    }
    if (w.leaves <= kTocWalkConsoleLeafRows) {

      MCLA_LOG_WARN("TOCWALK-LEAF obj={:08X} depth={} h={:08X} off={:08X} "
                    "off31={:08X} off24={:08X} stored={} logical={} w8={:08X} "
                    "w12={:08X} slot={:08X} "
                    "idx={} chain=[{:08X} {:08X} {:08X}]",
                    obj, depth, r[0], rec.off, r[2] & kTocMemberOffMask,
                    r[2] & 0x3FFFFFu, rec.stored, rec.logical, r[2],
                    r[3], slot, i, chain[0], chain[1], chain[2]);
    }
    if (w.leaves == kTocWalkConsoleLeafRows)
      MCLA_LOG_WARN("TOCWALK-LEAF-SAMPLE-END n={} (CONSOLE sample ends here; "
                    "the census is no longer capped -- all leaves go to the "
                    "TOCWALK-LEAF-DUMP file, and the SUMMARY's leaves= is the "
                    "true count)", kTocWalkConsoleLeafRows);
  }
}

static void MclaTocDumpLeaves(uint32_t base, uint32_t expectLeaves) {
  std::string text;
  uint32_t rows = 0, idxOk = 0, idxBad = 0;
  {
    std::lock_guard<std::mutex> lk(g_tocIdxMtx);
    text.reserve(6u << 20);
    fmt::format_to(std::back_inserter(text),
                   "# MclaTocDumpLeaves: every leaf the TOC walk enumerated, "
                   "uncapped. base=0x{:08X}; slot = base + idx*16\n"
                   "# off = w2 & 0x7FFFFFFF (31 bits); off24 = w2 & 0x3FFFFF "
                   "(22 bits, despite the name)\n"
                   "# idx=FFFFFFFF means the slot was NOT on the base+idx*16 "
                   "lattice, so the index is not recoverable\n"
                   "obj,idx,slot,depth,hash,off,off24,stored,logical,w8,w12,"
                   "chain0,chain1,chain2\n",
                   base);
    for (const auto &kv : g_tocByHash) {
      for (const auto &rec : kv.second) {
        uint32_t idx = 0xFFFFFFFFu;
        if (rec.slot >= base && ((rec.slot - base) % 16u) == 0u) {
          idx = (rec.slot - base) / 16u;
          ++idxOk;
        } else {
          ++idxBad;
        }
        fmt::format_to(std::back_inserter(text),
                       "{:08X},{},{:08X},{},{:08X},{:08X},{:08X},{},{},{:08X},"
                       "{:08X},{:08X},{:08X},{:08X}\n",
                       rec.obj, idx, rec.slot, rec.depth, rec.hash, rec.off,
                       rec.w8 & 0x3FFFFFu, rec.stored, rec.logical, rec.w8,
                       rec.w12, rec.chain[0], rec.chain[1], rec.chain[2]);
        ++rows;
      }
    }
  }
  FILE *fp = nullptr;
  if (fopen_s(&fp, kTocWalkLeafDumpName, "wb") != 0 || fp == nullptr) {
    MCLA_LOG_WARN("TOCWALK-LEAF-DUMP open FAILED name='{}' -- CWD-relative, and "
                  "the {} rows built above were NOT written",
                  kTocWalkLeafDumpName, rows);
    MCLA_LOG_WARN("TOCWALK-LEAF-CAP n={} (NOT a cap any more: this is the census "
                  "size; w680 measured n=8192 of 22068 here, but the WRITE "
                  "FAILED, so no census exists)",
                  rows);
    return;
  }
  const size_t wrote = fwrite(text.data(), 1, text.size(), fp);
  fclose(fp);
  char cwd[MAX_PATH] = {0};
  const DWORD n = GetCurrentDirectoryA(MAX_PATH, cwd);
  MCLA_LOG_WARN("TOCWALK-LEAF-DUMP name='{}' path='{}\\{}' rows={} idxOk={} "
                "idxOffLattice={} bytes={} wrote={} base=0x{:08X}",
                kTocWalkLeafDumpName, (n ? cwd : "?"), kTocWalkLeafDumpName,
                rows, idxOk, idxBad, text.size(), wrote, base);

  MCLA_LOG_WARN("TOCWALK-LEAF-CAP n={} (NOT a cap any more: this is the census "
                "size, and all of it is in the dump above; w680 measured "
                "n=8192 of 22068 at this marker)", rows);

  if (rows != expectLeaves)
    MCLA_LOG_WARN("TOCWALK-LEAF-DUMP MISMATCH rows={} expectLeaves={} -- the "
                  "dump and the walk's own counter disagree", rows,
                  expectLeaves);
}

static std::atomic<uint32_t> s_tocWalkRan{0};

static std::mutex g_tocWalkMtx;

static bool MclaTocIndexEnsure(uint32_t *outHashes = nullptr,
                               uint32_t *outLeaves = nullptr) {
  if (s_tocWalkRan.load(std::memory_order_acquire) == 0) {
    std::lock_guard<std::mutex> walkLk(g_tocWalkMtx);
    if (s_tocWalkRan.fetch_add(1) == 0) {
    std::vector<MclaTocObjRow> objs;
    {
      std::lock_guard<std::mutex> lk(g_tocObjMtx);
      objs = g_tocObjs;
    }
    auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
    const uint64_t packSz = vfs.GetFileSize("xarchive_cache.rpf");
    uint32_t totalLeaves = 0, totalArrays = 0, totalDirs = 0, totalRefused = 0;
    uint32_t maxDirLo = 0, minMemberLo = 0xFFFFFFFFu, depthMax = 0;
    uint32_t totalDirSlots = 0, totalMemSlots = 0, totalDups = 0;
    uint32_t totalBelowFloor = 0, totalAboveFloor = 0, totalMaskBits = 0;

    uint32_t base24Seen = 0, base28Seen = 0, baseNonZeroObjs = 0;
    uint32_t base24First = 0, base28First = 0;
    bool anyTrunc = false;
    for (const auto &o : objs) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      uint32_t root = 0;
      if (!mem.ReadU32BE(o.obj + 8u, &root) || root == 0) {
        MCLA_LOG_WARN("TOCWALK-OBJ obj={:08X} root=0 refused=NO-ROOT "
                      "hits={} first='{}'",
                      o.obj, o.hits, o.first);
        continue;
      }

      uint32_t hw8 = 0, hw12 = 0;
      if (!mem.ReadU32BE(root + 8u, &hw8) || !mem.ReadU32BE(root + 12u, &hw12)) {
        MCLA_LOG_WARN("TOCWALK-OBJ obj={:08X} root={:08X} refused=NO-HEADER "
                      "hits={} first='{}'",
                      o.obj, root, o.hits, o.first);
        continue;
      }

      {
        uint32_t b24 = 0, b28 = 0;
        if (mem.ReadU32BE(o.obj + 24u, &b24) && mem.ReadU32BE(o.obj + 28u, &b28)) {
          base24Seen++;
          base28Seen++;
          if (b24 != 0 || b28 != 0) {
            ++baseNonZeroObjs;
            if (base24First == 0 && base28First == 0) {
              base24First = b24;
              base28First = b28;
            }
          }
          MCLA_LOG_WARN("TOCWALK-BASES obj={:08X} base24={:08X} base28={:08X} "
                        "sum={} applied=NO (F-657: the host uses w2 as an "
                        "absolute file offset; this row is the measurement that "
                        "would overturn that)",
                        o.obj, b24, b28,
                        static_cast<uint64_t>(b24) + static_cast<uint64_t>(b28));
        }
      }
      MclaTocWalk w;
      w.obj = o.obj;
      uint32_t chain[3] = {0, 0, 0};
      MclaTocWalkArray(o.obj, root, root, hw8 & 0x7FFFFFFFu,
                       hw12 & 0x3FFFFFFu, 0, chain, w);
      totalLeaves += w.leaves;
      totalArrays += w.arrays;
      totalDirs += w.dirs;
      totalRefused += w.refused;
      totalDirSlots += w.dirSlots;
      totalMemSlots += w.memSlots;
      totalDups += w.rangeDups;
      totalBelowFloor += w.memBelowFloor;
      totalAboveFloor += w.memAboveFloor;
      totalMaskBits += w.memMaskBitsSet;
      g_tocWalkBase.store(root, std::memory_order_relaxed);
      if (w.maxIdx > g_tocWalkMaxIdx.load(std::memory_order_relaxed))
        g_tocWalkMaxIdx.store(w.maxIdx, std::memory_order_relaxed);
      if (w.maxDirLo > maxDirLo)
        maxDirLo = w.maxDirLo;
      if (w.minMemberLo < minMemberLo)
        minMemberLo = w.minMemberLo;
      if (w.depthMax > depthMax)
        depthMax = w.depthMax;
      anyTrunc = anyTrunc || w.truncated;
      MCLA_LOG_WARN("TOCWALK-OBJ obj={:08X} root={:08X} rootW8={:08X} "
                    "rootW12={:08X} hits={} first='{}' "
                    "arrays={} slots={} leaves={} dirs={} dirSlots={} "
                    "memSlots={} rangeDups={} refused={} "
                    "depthMax={} maxDirLo={} minMemberLo=0x{:08X} "
                    "truncated={}",
                    o.obj, root, hw8, hw12, o.hits, o.first, w.arrays, w.slots,
                    w.leaves, w.dirs, w.dirSlots, w.memSlots, w.rangeDups,
                    w.refused, w.depthMax, w.maxDirLo, w.minMemberLo,
                    w.truncated ? 1 : 0);
    }
    uint32_t hashes = 0, leaves = 0;
    {
      std::lock_guard<std::mutex> lk(g_tocIdxMtx);
      hashes = static_cast<uint32_t>(g_tocByHash.size());
      for (const auto &kv : g_tocByHash)
        leaves += static_cast<uint32_t>(kv.second.size());
    }

    uint32_t proved = 0, disproved = 0, checked = 0;
    uint32_t w1Bimodal = 0, forcedAck = 0;
    {
      std::unordered_map<uint32_t, MclaTocRec> bySlot;
      std::lock_guard<std::mutex> lk(g_tocIdxMtx);
      for (const auto &kv : g_tocByHash)
        for (const auto &rec : kv.second)
          bySlot.emplace(rec.slot, rec);
      for (const auto &o : g_tocObs) {
        ++checked;
        auto it = bySlot.find(o.entry);
        if (it == bySlot.end()) {
          ++disproved;
          if (disproved == 1u) {

            MCLA_LOG_WARN("TOCWALK-DIVERGE #1 reason=SLOT-NOT-VISITED "
                          "path='{}' guestEntry={:08X} walkBase={:08X} "
                          "guestFlatIdx={} walkMaxIdx={} "
                          "obsWords=[{:08X} {:08X} {:08X} {:08X}]",
                          o.path, o.entry, g_tocWalkBase.load(),
                          (o.entry - g_tocWalkBase.load()) / 16u,
                          g_tocWalkMaxIdx.load(), o.w[0], o.w[1], o.w[2],
                          o.w[3]);
          }
          continue;
        }
        const MclaTocRec &rec = it->second;

        const bool hashOk = (rec.hash == o.w[0]);
        const bool offOk = (rec.w8 == o.w[2]);
        const bool dirOk = ((rec.w8 & kTocDirBit) != 0) ==
                           ((o.w[2] & kTocDirBit) != 0);
        const bool storedOk =
            ((rec.w12 & kTocMemberStoredMask) == (o.w[3] & kTocMemberStoredMask));
        if ((rec.w12 & 0x80000000u) != 0 && (o.w[3] & 0x80000000u) == 0)
          ++forcedAck;
        const int32_t w1Delta = static_cast<int32_t>(o.w[1]) -
                                static_cast<int32_t>(rec.logical);
        const bool w1Ok = (w1Delta == 0 || w1Delta == kTocW1ContainerHeader);
        if (w1Delta == kTocW1ContainerHeader)
          ++w1Bimodal;
        if (hashOk && offOk && dirOk && storedOk && w1Ok) {
          ++proved;
          continue;
        }
        ++disproved;
        if (disproved == 1u) {

          static const char *kW[4] = {"word0-hash", "word2-dirbit+off",
                                      "word12-stored-masked", "word1-w1"};
          int firstDiff = -1;
          const uint32_t mine[4] = {rec.hash, rec.w8,
                                    rec.w12 & kTocMemberStoredMask, rec.logical};
          const uint32_t theirs[4] = {o.w[0], o.w[2],
                                      o.w[3] & kTocMemberStoredMask, o.w[1]};
          for (int k = 0; k < 4; ++k)
            if (mine[k] != theirs[k]) {
              firstDiff = k;
              break;
            }
          MCLA_LOG_WARN("TOCWALK-DIVERGE #1 reason=WORDS-DIFFER path='{}' "
                        "slot={:08X} firstDiff={} mine={:08X} guest={:08X} "
                        "w1delta={} (words [mine guest] = [{:08X} {:08X}] "
                        "[{:08X} {:08X}] [{:08X} {:08X}] [{:08X} {:08X}])",
                        o.path, o.entry,
                        firstDiff >= 0 ? kW[firstDiff] : "none",
                        firstDiff >= 0 ? mine[firstDiff] : 0u,
                        firstDiff >= 0 ? theirs[firstDiff] : 0u,
                        static_cast<int32_t>(w1Delta),
                        mine[0], o.w[0], mine[1], o.w[1], rec.w12, o.w[3],
                        rec.logical, o.w[1]);
        }
      }
    }

    const bool provedSome = proved > 0;
    const bool noneDisproved = (disproved == 0);
    const bool descended = (totalDirs > 0 && depthMax > 0);

    const uint32_t memTotal = totalBelowFloor + totalAboveFloor;
    const bool membersClean =
        (memTotal != 0u) && (static_cast<uint64_t>(totalAboveFloor) * 2u >
                             static_cast<uint64_t>(memTotal));
    const char *verdict = "OK";
    if (checked == 0)
      verdict = "REFUSE-NO-OBSERVATIONS-TO-CHECK";
    else if (!provedSome)
      verdict = "REFUSE-UNPROVEN-obsProved=0";
    else if (!noneDisproved)
      verdict = "REFUSE-DISPROVED";
    else if (!descended)
      verdict = "REFUSE-NO-DESCENT";
    else if (!membersClean)
      verdict = "REFUSE-MEMBER-COLUMN-HOLDS-INDICES";
    else if (anyTrunc)
      verdict = "REFUSE-TRUNCATED";
    const bool usable = provedSome && noneDisproved && descended &&
                        membersClean && !anyTrunc && leaves != 0;
    g_tocWalkVerdict.store(verdict, std::memory_order_release);
    g_tocWalkUsable.store(usable ? 1u : 0u, std::memory_order_release);
    MCLA_LOG_WARN("TOCWALK-SUMMARY objects={} arrays={} slices={} dirs={} "
                  "leaves={} hashes={} dirSlots={} memSlots={} rangeDups={} "
                  "refused={} depthMax={} maxDirLo={} "
                  "minMemberLo=0x{:08X} memberFloor=0x{:08X} margin={} "
                  "memBelowFloor={} memAboveFloor={} memBelowPct={} "
                  "memMaskBitsSet={} slotSpan={} "
                  "base24Objs={} base28Objs={} baseNonZeroObjs={} "
                  "base24First=0x{:08X} base28First=0x{:08X} basesApplied=NO "
                  "truncated={} packSz={} obsChecked={} obsProved={} "
                  "obsDisproved={} obsW1Bimodal={} obsForcedAck={} "
                  "verdict={} usable={} -- w1 is two-valued by the 20-byte "
                  "RSC5/XCompress header and w3 bit31 is the host's forced-ack "
                  "MITIGATION (:17484), so neither is compared raw; w0, w2, the "
                  "dir bit and w3&0x3FFFFFFF are. F-657: w2 is read 31 bits and "
                  "w3 30, the guest's own widths; the two offset bases at "
                  "obj+24/obj+28 that the guest adds at 0x821CC38C are "
                  "MEASURED here and still NOT applied. enumeration is keyed "
                  "by the GUEST'S OWN HASH, so no name->offset table exists "
                  "here; obsProved=0 with obsChecked>0 means the walk read a "
                  "DIFFERENT array from the guest's, not that nothing was "
                  "observed. F-656b: the floor is COUNTED, not minimized -- "
                  "refuse when memAboveFloor is not a strict majority of "
                  "memBelowFloor+memAboveFloor, because an INDEX-valued member "
                  "column puts ~100% below a floor that OFFSETS clear by the "
                  "index bound slotSpan (22068+1862=23930 w670) while a "
                  "too-narrow offset mask puts only the low-bit members "
                  "below; minMemberLo is reported, not vetoed",
                  objs.size(), totalArrays, totalArrays, totalDirs,
                  totalLeaves, hashes, totalDirSlots, totalMemSlots, totalDups,
                  totalRefused, depthMax, maxDirLo, minMemberLo,
                  kTocMemberLoFloor,
                  (minMemberLo == 0xFFFFFFFFu || minMemberLo <= maxDirLo)
                      ? 0
                      : minMemberLo - maxDirLo,
                  totalBelowFloor, totalAboveFloor,
                  memTotal ? (totalBelowFloor * 100u / memTotal) : 0u,
                  totalMaskBits, totalDirSlots + totalMemSlots,
                  base24Seen, base28Seen, baseNonZeroObjs, base24First,
                  base28First,
                  anyTrunc ? 1 : 0, packSz, checked, proved, disproved, w1Bimodal,
                  forcedAck, verdict, usable ? 1 : 0);

    MclaTocDumpLeaves(g_tocWalkBase.load(std::memory_order_relaxed),
                      totalLeaves);
    {
      std::vector<uint64_t> starts;
      {
        std::lock_guard<std::mutex> lk(g_tocIdxMtx);
        for (const auto &kv : g_tocByHash)
          for (const auto &rec : kv.second)
            if (rec.off != 0) starts.push_back(rec.off);
      }
      MCLA_LOG_DEBUG("F926-TOC-STARTS n={}", starts.size());
      mcla::vfs::RegisterTocMemberStarts("xarchive_cache.rpf", std::move(starts));
    }
    }
  }
  uint32_t hashes = 0, leaves = 0;
  {
    std::lock_guard<std::mutex> lk(g_tocIdxMtx);
    hashes = static_cast<uint32_t>(g_tocByHash.size());
    for (const auto &kv : g_tocByHash)
      leaves += static_cast<uint32_t>(kv.second.size());
  }
  if (outHashes)
    *outHashes = hashes;
  if (outLeaves)
    *outLeaves = leaves;

  const char *verdict = g_tocWalkVerdict.load(std::memory_order_acquire);
  if (verdict == nullptr) {
    g_tocWalkVerdict.store("REFUSE-NO-VERDICT", std::memory_order_release);
    g_tocWalkUsable.store(0u, std::memory_order_release);
  }
  return g_tocWalkUsable.load(std::memory_order_acquire) != 0u;
}

static std::vector<MclaTocRec> MclaTocFind(uint32_t leafHash,
                                            const uint32_t *wantChain,
                                            int wantChainLen) {
  std::vector<MclaTocRec> out;
  std::lock_guard<std::mutex> lk(g_tocIdxMtx);
  auto it = g_tocByHash.find(leafHash);
  if (it == g_tocByHash.end())
    return out;
  for (const auto &rec : it->second) {
    if (wantChain && wantChainLen > 0) {
      if (rec.depth < static_cast<uint32_t>(wantChainLen))
        continue;
      bool ok = true;
      for (int k = 0; k < wantChainLen; ++k) {
        if (rec.chain[k] != wantChain[k]) {
          ok = false;
          break;
        }
      }
      if (!ok)
        continue;
    }
    out.push_back(rec);
  }
  return out;
}

PPC_FUNC_IMPL(__imp__sub_821CBFC0);
static std::atomic<uint32_t> s_hTOC{0};
extern "C" void __imp__sub_821CBFC0(PPCContext &, uint8_t *); PPC_FUNC(sub_821CBFC0) { if (MclaPureVa(0x821CBFC0u)) { MclaPureCall(0x821CBFC0u, __imp__sub_821CBFC0, ctx, base); return; }
  const uint32_t n = s_hTOC.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  const uint32_t pathPtr = ctx.r4.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &memR = mcla::kernel::GuestMemoryHeap::Instance();

  char path[kGuestPathBuf] = {0};
  MclaReadGuestPath(path, sizeof(path), pathPtr);
  MclaSanitizePath(path, sizeof(path));

  const bool hot =
      (n <= 80) || (path[0] && (std::strstr(path, "policecam") != nullptr ||
                                std::strstr(path, "star_glow") != nullptr));
  uint32_t inner = 0, tStart = 0, tCount = 0, e0 = 0, e4 = 0, e8 = 0, e12 = 0;
  if (hot) {
    (void)memR.ReadU32BE(obj + 8u, &inner);

    MclaTocPublishArrayBase(inner);
    if (inner) {
      (void)memR.ReadU32BE(inner + 8u, &tStart);
      (void)memR.ReadU32BE(inner + 12u, &tCount);
      (void)memR.ReadU32BE(inner + 0u, &e0);
      (void)memR.ReadU32BE(inner + 4u, &e4);
      (void)memR.ReadU32BE(inner + 16u, &e8);
      (void)memR.ReadU32BE(inner + 20u, &e12);
    }
    MCLA_LOG_WARN(
        "TOC76 #{} obj={:08X} inner={:08X} start={:08X} cnt={:08X} "
        "e0={:08X} e4={:08X} e8={:08X} e12={:08X} path='{}' lr={:08X}",
        n, obj, inner, tStart, tCount, e0, e4, e8, e12, path, lr);

    if (inner != 0 && path[0] && std::strstr(path, "star_glow") != nullptr) {
      static bool s_d0Dumped = false;
      if (!s_d0Dumped) {
        s_d0Dumped = true;
        const uint32_t len = 18432u;
        const MclaTocDumpResult r =
            MclaTocWriteCapture("d0_parsed.bin", inner, len);

        MCLA_LOG_WARN("TOC-DUMP3 d0 wrote={} okread={} inner={:08X} path='{}'",
                      r.wrote ? 1 : 0, r.okRead ? 1 : 0, inner, path);
        MclaTocLogCapture("TOC-DUMP3-NZ", "d0_parsed.bin", r, inner);
      }
    }
  }
  const auto t0 = std::chrono::steady_clock::now();
  __imp__sub_821CBFC0(ctx, base);
  if (hot) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    MCLA_LOG_WARN("TOC76-RET #{} ret={:08X} dt={}ms lr={:08X}", n, ctx.r3.u32,
                  ms, lr);
  }

  if (PathLooksLikeArchiveContent(path) && ctx.r3.u32 != 0 &&
      ctx.r3.u32 != 0xFFFFFFFFu && ctx.r3.u32 != 0xCDCDCDCDu) {
    uint32_t w[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i)
      (void)memR.ReadU32BE(ctx.r3.u32 + static_cast<uint32_t>(i * 4), &w[i]);
    XsfTocCache(path, ctx.r3.u32, w);

    MclaNoteTocObj(obj, path);
    MclaNoteTocObs(ctx.r3.u32, w, path);

    {
      static std::mutex s_firstRowMtx;
      static std::unordered_set<std::string> s_seenPaths;
      const std::string key(path);
      bool firstRow = false;
      {
        std::lock_guard<std::mutex> lk(s_firstRowMtx);
        firstRow = s_seenPaths.insert(key).second;
      }
      const uint32_t mOff = w[2] & kTocMemberOffMask;
      const uint32_t mStored = w[3] & kTocMemberStoredMask;
      const uint32_t mLogical = w[1];

      std::string nArchive, nInner;
      bool isNested =
          mcla::vfs::SplitNestedPath(key, &nArchive, &nInner) && !nInner.empty();
      if (!isNested) {

        std::string inner = key;
        if (inner.size() > 11 && _strnicmp(inner.c_str(), "a:/archive/", 11) == 0)
          inner = inner.substr(11);
        for (char &ch : inner) {
          if (ch == '\\')
            ch = '/';
        }
        for (const auto &nm : MclaNestedArchiveNames()) {
          const std::string candidate = nm + "/" + inner;
          if (mcla::vfs::FindNestedRpf(candidate) != nullptr) {
            nArchive = candidate;
            nInner = inner;
            isNested = true;
            break;
          }
        }
      }
      if (firstRow && mOff != 0 && mStored != 0 && mLogical != 0 &&
          mStored <= 0x1000000u && mLogical <= 0x1000000u) {
        if (isNested) {
          mcla::vfs::RegisterNestedMember(nArchive, nArchive, mLogical,
                                          mStored);
          MCLA_LOG_WARN("MEMBER-EXPAND-MARK-NESTED path='{}' archive='{}' "
                        "inner='{}' off={:08X} stored={} logical={}",
                        path, nArchive.c_str(), nInner.c_str(), mOff, mStored,
                        mLogical);
        } else if (kExpandListInArchive) {
          mcla::vfs::MarkMemberExpandedIn("xarchive_cache.rpf", mOff, mStored,
                                          mLogical);

          MclaNoteRegisteredSpan(path, mOff, mStored, mLogical);
          MCLA_LOG_WARN("MEMBER-EXPAND-MARK path='{}' off={:08X} stored={} "
                        "logical={} first=1",
                        path, mOff, mStored, mLogical);
        }
      }
    }

    const bool openGate = (w[2] & 0x40000000u) != 0;
    const bool openGateBit1 = (w[3] & kTocServeGateBit1) != 0;
    const bool serveGateFatal = MclaTocServeGateFatal(w[3]);
    const bool allZero = (w[0] | w[1] | w[2] | w[3]) == 0;
    static std::atomic<uint32_t> s_toc76Rep{0};
    const uint32_t toc76Rep = s_toc76Rep.fetch_add(1) + 1;
    const bool toc76Print = toc76Rep <= 16 || (toc76Rep % 4096u) == 0;
    if (toc76Print)
    MCLA_LOG_WARN("TOC76-XSF #{} ret={:08X} path='{}' "
                  "[{:08X} {:08X} {:08X} {:08X}] openGateBit30={} "
                  "openGateBit1={} serveGateFatal={} zeros={} "
                  "lr={:08X}",
                  n, ctx.r3.u32, path, w[0], w[1], w[2], w[3],
                  openGate ? 1 : 0, openGateBit1 ? 1 : 0,
                  serveGateFatal ? 1 : 0, allZero ? 1 : 0, lr);

    {
      static bool s_parsedDumped = false;
      if (!s_parsedDumped && w[0] != 0 && inner != 0) {
        s_parsedDumped = true;
        const uint32_t region = inner, len = 382976u;
        const MclaTocDumpResult r =
            MclaTocWriteCapture("toc_parsed.bin", region, len);

        MCLA_LOG_WARN("TOC-DUMP2 parsed wrote={} okread={} entry={:08X} at query #{}",
                      r.wrote ? 1 : 0, r.okRead ? 1 : 0, ctx.r3.u32, n);
        MclaTocLogCapture("TOC-DUMP2-NZ", "toc_parsed.bin", r, region);
      }
    }

    uint32_t L[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    if (toc76Print) {
    for (int i = 0; i < 8; ++i)
      (void)memR.ReadU32BE(ctx.r3.u32 + 4u + static_cast<uint32_t>(i * 4),
                           &L[i]);
    MCLA_LOG_WARN(
        "TOC76-LAYOUT #{} path='{}' entry={:08X} +4=[{:08X} {:08X} {:08X} "
        "{:08X}] +14=[{:08X} {:08X} {:08X} {:08X}] xsf={} list={}",
        n, path, ctx.r3.u32, L[0], L[1], L[2], L[3], L[4], L[5], L[6], L[7],
        std::strstr(path, ".xsf") != nullptr ? 1 : 0,
        (std::strstr(path, ".list") != nullptr ||
         std::strstr(path, ".lst") != nullptr) ? 1 : 0);
    }
  }

  if (path[0] && std::strstr(path, "star_glow") != nullptr) {
    const uint32_t ret = ctx.r3.u32;
    uint32_t w[4] = {0, 0, 0, 0};
    if (ret != 0 && ret != 0xFFFFFFFFu && ret != 0xCDCDCDCDu) {
      for (int i = 0; i < 4; ++i)
        (void)memR.ReadU32BE(ret + static_cast<uint32_t>(i * 4), &w[i]);
    }
    MCLA_LOG_WARN("TOC76-SG #{} path='{}' ret={:08X} [{:08X} {:08X} {:08X} "
                  "{:08X}] lr={:08X}",
                  n, path, ret, w[0], w[1], w[2], w[3], lr);
  }
}

PPC_FUNC_IMPL(__imp__sub_821CCEA0);

static std::atomic<uint32_t> s_w65NoBody{0};
static std::atomic<uint32_t> s_hCCEA0{0};

static std::mutex g_slotPathMtx;
static char g_slotPath[16][256] = {{0}};
static std::string MclaFdSlotPath(uint32_t fd) {
  if (fd >= 16) return "-";
  std::lock_guard<std::mutex> lk(g_slotPathMtx);
  return g_slotPath[fd];
}

static std::atomic<uint64_t> g_slotUseOrd[16] = {};
static std::atomic<uint64_t> g_slotUseSeq{1};
static std::atomic<uint64_t> s_slotPathSets{0};
extern "C" void __imp__sub_821CCEA0(PPCContext &, uint8_t *); PPC_FUNC(sub_821CCEA0) { if (MclaPureVa(0x821CCEA0u)) { MclaPureCall(0x821CCEA0u, __imp__sub_821CCEA0, ctx, base); return; }
  const uint32_t n = s_hCCEA0.fetch_add(1) + 1;
  const uint32_t dev = ctx.r3.u32;
  const uint32_t pathPtr = ctx.r4.u32;
  const uint32_t flags = ctx.r5.u32;
  auto &memR = mcla::kernel::GuestMemoryHeap::Instance();

  char path[kGuestPathBuf] = {0};
  if (pathPtr && pathPtr != 0xCDCDCDCDu)

    MclaReadGuestPath(path, sizeof(path), pathPtr);
  MclaSanitizePath(path, sizeof(path));

  const size_t pathLen = std::strlen(path);
  const bool ui = PathLooksLikeUiBody(path);

  if (ui) {
    std::lock_guard<std::mutex> lk(g_xsfMtx);
    auto it = g_xsfToc.find(path);
    if (it != g_xsfToc.end() && it->second.entry != 0) {
      uint32_t e8 = 0;
      if (memR.ReadU32BE(it->second.entry + 8, &e8) &&
          (e8 & 0x40000000u) == 0) {

        MCLA_LOG_WARN("XSF-OPEN-GATE-SKIPPED path='{}' entry={:08X} +8 {:08X} -> "
                      "host cache not poisoned, bit30 withheld from w2, "
                      "would-be {:08X} (guest memory untouched)",
                      path, it->second.entry, e8, e8 | 0x40000000u);

        MCLA_LOG_WARN("XSF-GATE-BIT30-WITHHELD path='{}' entry={:08X} +8 {:08X} "
                      "w2Stays={:08X} bit30={} wouldBe={:08X} (W68: 0x40000000u "
                      "never enters the cached TOC, so the serve window offset "
                      "stays w2 & 0x7FFFFFFFu)",
                      path, it->second.entry, e8, it->second.w[2],
                      (it->second.w[2] & 0x40000000u) ? 1 : 0,
                      e8 | 0x40000000u);
      }
    }
  }

  {
    auto &memR = mcla::kernel::GuestMemoryHeap::Instance();
    bool allBusy = true;
    for (uint32_t i = 0; i < 16; ++i) {
      uint32_t occ = 0;
      (void)memR.ReadU32BE(dev + 40u + i * 68u, &occ);
      if (occ == 0 || occ == 0xCDCDCDCDu) {
        allBusy = false;
        break;
      }
    }
    if (allBusy && path[0]) {

      uint32_t best = 0;
      uint64_t bestOrd = UINT64_MAX;
      for (uint32_t i = 0; i < 16; ++i) {
        if (g_slotUseOrd[i] < bestOrd) {
          bestOrd = g_slotUseOrd[i];
          best = i;
        }
      }
      uint32_t evOcc = 0;
      (void)memR.ReadU32BE(dev + 40u + best * 68u, &evOcc);
      (void)memR.WriteU32BE(dev + 40u + best * 68u, 0);
      static std::atomic<uint32_t> s_fdRescue{0};
      const uint32_t rn = s_fdRescue.fetch_add(1) + 1;
      std::lock_guard<std::mutex> lk2(g_slotPathMtx);
      MCLA_LOG_WARN(
          "FDRESCUE #{} dev={:08X} path='{}' evictedSlot={} evictedOcc={:08X} "
          "evictedPath='{}' (LRU; the 16-slot table was full -- F-800b, "
          "same pattern as DICTSLOT-RESCUE v6)",
          rn, dev, path, best, evOcc, g_slotPath[best]);
    }
  }
  __imp__sub_821CCEA0(ctx, base);
  const int32_t ret = static_cast<int32_t>(ctx.r3.s32);
  {
    const std::string_view pv(path);
    if (pv.find("la_prop_") != std::string_view::npos || pv.find("oliage") != std::string_view::npos || pv.find("palm") != std::string_view::npos) {
      static std::atomic<uint32_t> s_po{0};
      const uint32_t pn = s_po.fetch_add(1) + 1;
      if (pn <= 400 || (pn % 200) == 0)
        MCLA_LOG_INFO("PROP-OPEN #{} dev={:08X} ret={} path='{}'", pn, dev, ret, path);
    }
  }

  if (ret >= 0 && ret < 16) {
    std::lock_guard<std::mutex> lk2(g_slotPathMtx);
    std::snprintf(g_slotPath[ret], sizeof(g_slotPath[ret]), "%s", path);
    (void)s_slotPathSets.fetch_add(1);

    g_slotUseOrd[static_cast<uint32_t>(ret)].store(
        g_slotUseSeq.fetch_add(1), std::memory_order_relaxed);
  }

  if (ret == -1) {
    static std::atomic<uint32_t> s_fdFail{0};
    const uint32_t fn = s_fdFail.fetch_add(1) + 1;

    static const bool s_clsOff = [] { const char *e = std::getenv("MCLA_NO_FDFAIL_CLASS"); return e && e[0] == '1'; }();
    if (!s_clsOff) {
      static std::atomic<uint32_t> s_cls[7] = {};
      static const char *const kName[7] = {"TABLE-FULL", "DOUBLED-DCL", "AUDIO-NOEXT",
                                           "TUNE-RACE-TEST", "VEHICLE-PART", "OTHER-TUNE-UI", "OTHER"};
      auto &memC = mcla::kernel::GuestMemoryHeap::Instance();
      bool full = true;
      for (uint32_t i = 0; i < 16 && full; ++i) {
        uint32_t occ = 0;
        (void)memC.ReadU32BE(dev + 40u + i * 68u, &occ);
        if (occ == 0 || occ == 0xCDCDCDCDu) full = false;
      }
      const std::string_view sv(path);
      const size_t slash = sv.rfind('/');
      const std::string_view leaf = slash == std::string_view::npos ? sv : sv.substr(slash + 1);
      uint32_t k = 6;
      if (full) k = 0;
      else if (sv.find("/dcl/") != std::string_view::npos && sv.rfind("/dcl/") != sv.find("/dcl/")) k = 1;
      else if (sv.rfind("audio/", 0) == 0 && leaf.find('.') == std::string_view::npos) k = 2;
      else if (sv.rfind("tune/race/test_", 0) == 0) k = 3;
      else if (sv.rfind("resources/vehicle/", 0) == 0) k = 4;
      else if (sv.rfind("tune/", 0) == 0 || sv.rfind("ui/", 0) == 0) k = 5;
      const uint32_t c = s_cls[k].fetch_add(1) + 1;
      if (c == 1 || (c & 0xFFu) == 0)
        MCLA_LOG_INFO("FDFAIL-CLASS class={} n={} total={} dev={:08X} path='{}'",
                      kName[k], c, fn, dev, path);
    }
    if (fn <= 40 || (fn % 10) == 0) {
      auto &memFd = mcla::kernel::GuestMemoryHeap::Instance();
      MCLA_LOG_WARN(
          "FDFAIL #{} dev={:08X} path='{}' lr={:08X} -- 16-slot dump:",
          fn, dev, path, static_cast<uint32_t>(ctx.lr));
      for (uint32_t i = 0; i < 16; ++i) {
        uint32_t occ = 0;
        (void)memFd.ReadU32BE(dev + 40u + i * 68u, &occ);
        std::lock_guard<std::mutex> lk2(g_slotPathMtx);
        MCLA_LOG_WARN("  FDFAIL slot {:2d} occ={:08X} path='{}'", i, occ,
                      g_slotPath[i]);
      }
    }
  }
  if (ui || n <= 24 || (n % 200) == 0) {
    uint32_t e0 = 0, e4 = 0, e8 = 0, e12 = 0;
    {
      std::lock_guard<std::mutex> lk(g_xsfMtx);
      auto it = g_xsfToc.find(path);
      if (it != g_xsfToc.end()) {
        e0 = it->second.w[0];
        e4 = it->second.w[1];
        e8 = it->second.w[2];
        e12 = it->second.w[3];
        it->second.openRet = ret;
      }
    }

    static std::atomic<uint32_t> s_xsfOpenRep{0};
    const uint32_t xsfOpenRep = s_xsfOpenRep.fetch_add(1) + 1;
    if (xsfOpenRep <= 16 || (xsfOpenRep % 4096u) == 0)
    MCLA_LOG_WARN("XSF-OPEN #{} dev={:08X} flags={:x} path='{}' len={} ret={} "
                  "toc=[{:08X} {:08X} {:08X} {:08X}] lr={:08X}",
                  n, dev, flags, path, pathLen, ret, e0, e4, e8, e12,
                  static_cast<uint32_t>(ctx.lr));
  }

  if (ret >= 0 && PathLooksLikeArchiveContent(path)) {
    uint32_t tw[4] = {0, 0, 0, 0};
    uint32_t tocEntry = 0;
    {
      std::lock_guard<std::mutex> lk(g_xsfMtx);
      auto it = g_xsfToc.find(path);
      if (it == g_xsfToc.end() && _strnicmp(path, "a:/archive/", 11) == 0)
        it = g_xsfToc.find(path + 11);
      if (it != g_xsfToc.end()) {
        tocEntry = it->second.entry;
        for (int i = 0; i < 4; ++i)
          tw[i] = it->second.w[i];
      }
    }

    {
      const size_t plen = std::strlen(path);
      const bool isPack = plen > 4 &&
                          _strnicmp(path + plen - 4, ".rpf", 4) == 0;
      const uint32_t nOff = tw[2] & kTocMemberOffMask;
      const uint32_t nStored = tw[3] & kTocMemberStoredMask;
      if (isPack && nOff != 0 && nStored != 0 && tw[1] != 0) {
        mcla::vfs::RegisterNestedRpf("xarchive_cache.rpf", path, nOff,
                                     nStored, tw[1]);

        MclaRememberNestedArchive(path);
        MCLA_LOG_WARN("NESTED-RPF-REGISTER path='{}' off={:08X} stored={} "
                      "logical={}",
                      path, nOff, nStored, tw[1]);
      }
    }
    uint32_t xsz = 0;
    bool xproved = false;

    uint32_t xreuse = 0;
    if (tocEntry) {
      std::lock_guard<std::mutex> lk(g_servedMtx);
      auto bit = g_servedByEntry.find(tocEntry);
      if (bit != g_servedByEntry.end() && bit->second.buf && bit->second.size)
        xreuse = bit->second.buf;
    }

    static const bool s_noHostServe = [] {
      const char *e = std::getenv("MCLA_NO_HOSTSERVE");
      return !(e && e[0] == '0');
    }();
    const uint32_t xbuf =
        s_noHostServe ? 0u : HostServeUiBody(path, xsz, &xproved, xreuse);
    static std::atomic<uint32_t> s_postOpenRep{0};
    const uint32_t postOpenRep = s_postOpenRep.fetch_add(1) + 1;
    if (postOpenRep <= 16 || (postOpenRep % 4096u) == 0)
    MCLA_LOG_WARN("XSF-POSTOPEN-SERVE path='{}' buf={:08X} size={} "
                  "dev={:08X} handle={} tocEntry={:08X} "
                  "toc=[{:08X} {:08X} {:08X} {:08X}]",
                  path, xbuf, xsz, dev, ret, tocEntry, tw[0], tw[1], tw[2],
                  tw[3]);

    if (xbuf && xsz > 0 && !xproved) {
      MCLA_LOG_WARN(
          "OPEN-REFUSED-STATUS path='{}' dev={:08X} handle={} tocEntry={:08X} "
          "served={} logical(w1)={} stored={:08X} "
          "toc=[{:08X} {:08X} {:08X} {:08X}] reason=UNPROVED-BODY -- no handle "
          "bound, no GetSize published, no served-body registered "
          "(see SERVE-PROOF)",
          path, dev, ret, tocEntry, xsz, tw[1], tw[2], tw[0], tw[1], tw[2],
          tw[3]);

      {
        auto &memF = mcla::kernel::GuestMemoryHeap::Instance();
        memF.Free(xbuf, 0);
        const uint64_t n = g_serveFreeUnpublished.fetch_add(1) + 1;
        const uint64_t tot =
            g_serveFreeUnpublishedBytes.fetch_add(xsz) + xsz;
        if (n <= 16u || (n % 256u) == 0u)
          MCLA_LOG_WARN("XSF-SERVE-FREE #{} kind=UNPUBLISHED path='{}' "
                        "size={} buf={:08X} bytes={} total_bytes={} n={}",
                        n, path, xsz, xbuf, static_cast<uint64_t>(xsz), tot, n);
      }
    } else if (xbuf && xsz > 0) {
      MCLA_LOG_WARN(
          "OPEN-ACCEPTED path='{}' dev={:08X} handle={} tocEntry={:08X} "
          "served={} logical(w1)={} proved=1",
          path, dev, ret, tocEntry, xsz, tw[1]);
    }

    {
      const bool bound = (xbuf && xsz > 0 && xproved);

      const bool wouldBindNull = (ret >= 0 && xbuf == 0 && xsz == 0);
      static std::atomic<uint32_t> s_nullHcRep{0};
      const uint32_t nullHcRep = s_nullHcRep.fetch_add(1) + 1;
      if (nullHcRep <= 16 || (nullHcRep % 4096u) == 0)
      MCLA_LOG_WARN("NULL-HANDLE-CHECK path='{}' ret={} tocEntry={:08X} "
                    "bodyBuf={:08X} bodySize={} proved={} bound={} "
                    "slotHeldNoBody={}",
                    path, ret, tocEntry, xbuf, xsz, xproved ? 1 : 0,
                    bound ? 1 : 0, wouldBindNull ? 1 : 0);
      if (wouldBindNull && (s_w65NoBody.fetch_add(1) + 1) <= 24)
        MCLA_LOG_WARN("OPEN-NULL-BOUND path='{}' dev={:08X} -- the guest holds "
                      "a slot for a file this host served nothing for",
                      path, dev);
    }
    if (xbuf && xsz > 0 && xproved) {
      {
        std::lock_guard<std::mutex> lk(g_xsfMtx);
        auto it = g_xsfToc.find(path);
        if (it == g_xsfToc.end() && _strnicmp(path, "a:/archive/", 11) == 0)
          it = g_xsfToc.find(path + 11);
        if (it != g_xsfToc.end())
          it->second.bodyHits++;
      }
      auto &memR = mcla::kernel::GuestMemoryHeap::Instance();
      MclaRegisterServedBody(path, xbuf, xsz, dev,
                             static_cast<uint32_t>(ret), tocEntry, tw);

      MclaUiXsfRecordGuestCopy(path, xbuf, xsz);

      if (tocEntry && tocEntry != 0xCDCDCDCDu)
        (void)memR.WriteU32BE(tocEntry + 4, xsz);

      constexpr uint32_t kBdf20Wrap = kBdf20WrapArray;

      if (n <= 16 || (n % 8) == 0)
        MCLA_LOG_WARN("XSF-BIND path='{}' dev={:08X} h={} wrap={:08X} "
                      "tocEntry={:08X} size={} buf={:08X}",
                      path, dev, ret, kBdf20Wrap, tocEntry, xsz, xbuf);

      const std::string np = MclaNormalizeArchivePath(path);
      if (np.find("globaltex") != std::string::npos ||
          np.find("preload.list") != std::string::npos)
        MclaBootstrapGlobaltexFromServed(base);
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_8213AB78);
static std::atomic<uint32_t> s_hAB78{0};
PPC_FUNC(sub_8213AB78) {
  FN_FIRE("gpu_device:sub_8213AB78");
  const uint32_t n = s_hAB78.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  if (n <= 40 || (n % 200) == 0) {
    MCLA_LOG_WARN("MNTGATE-AB78 #{} r3={:08X} r4={:08X} r5={:08X} "
                  "lr={:08X} tid={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, lr,
                  GetCurrentThreadId());
  }
  __imp__sub_8213AB78(ctx, base);
  if (n <= 40 || (n % 200) == 0)
    MCLA_LOG_WARN("MNTGATE-AB78-RET #{} ret={:08X} lr={:08X}", n,
                  ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_82135E48);
static std::atomic<uint32_t> s_h5E48{0};
PPC_FUNC(sub_82135E48) {
  FN_FIRE("gpu_device:sub_82135E48");
  const uint32_t n = s_h5E48.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  char name[kGuestPathBuf] = {0};

  if (ctx.r3.u32 != 0 && ctx.r3.u32 != 0xCDCDCDCDu)
    MclaReadGuestPath(name, sizeof(name), ctx.r3.u32);
  MclaSanitizePath(name, sizeof(name));
  if (n <= 40 || (n % 200) == 0) {
    MCLA_LOG_WARN("MNTGATE-5E48 #{} r3={:08X} [{}] r4={:08X} r5={:08X} "
                  "lr={:08X} tid={:08X}",
                  n, ctx.r3.u32, name, ctx.r4.u32, ctx.r5.u32, lr,
                  GetCurrentThreadId());
  }
  __imp__sub_82135E48(ctx, base);
  if (n <= 40 || (n % 200) == 0)
    MCLA_LOG_WARN("MNTGATE-5E48-RET #{} ret={:08X} lr={:08X}", n,
                  ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_82139BE0);
static std::atomic<uint32_t> s_h9BE0{0};
PPC_FUNC(sub_82139BE0) {
  FN_FIRE("gpu_device:sub_82139BE0");
  const uint32_t n = s_h9BE0.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("MNTGATE-9BE0 #{} r3={:08X} r4={:08X} r5={:08X} "
                "r6={:08X} lr={:08X}",
                n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, lr);
  __imp__sub_82139BE0(ctx, base);
  MCLA_LOG_WARN("MNTGATE-9BE0-RET #{} ret={:08X} lr={:08X}", n, ctx.r3.u32,
                lr);
}

PPC_FUNC_IMPL(__imp__sub_82144F28);
static std::atomic<uint32_t> s_h44F28{0};
PPC_FUNC(sub_82144F28) {
  FN_FIRE("gpu_device:sub_82144F28");
  const uint32_t n = s_h44F28.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  if (n <= 24 || (n % 200) == 0)
    MCLA_LOG_INFO("MNTGATE-44F28 #{} r3={:08X} lr={:08X}", n, ctx.r3.u32, lr);
  __imp__sub_82144F28(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82144B90);
static std::atomic<uint32_t> s_h44B90{0};
PPC_FUNC(sub_82144B90) {
  FN_FIRE("gpu_device:sub_82144B90");
  const uint32_t n = s_h44B90.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  uint32_t f772 = 0, f1312 = 0, f1316 = 0;
  if (ctx.r3.u32 != 0 && ctx.r3.u32 != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(ctx.r3.u32 + 772u, &f772);
    (void)mem.ReadU32BE(ctx.r3.u32 + 1312u, &f1312);
    (void)mem.ReadU32BE(ctx.r3.u32 + 1316u, &f1316);
  }
  MCLA_LOG_WARN(
      "MNTGATE-44B90 #{} r3={:08X} +772={:08X} +1312={:08X} +1316={:08X} "
      "lr={:08X} tid={:08X}",
      n, ctx.r3.u32, f772, f1312, f1316, lr, GetCurrentThreadId());
  __imp__sub_82144B90(ctx, base);
  MCLA_LOG_WARN("MNTGATE-44B90-RET #{} ret={:08X} lr={:08X}", n,
                ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_82144D30);
static std::atomic<uint32_t> s_h44D30{0};
PPC_FUNC(sub_82144D30) {
  FN_FIRE("gpu_device:sub_82144D30");
  const uint32_t n = s_h44D30.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("MNTGATE-44D30 #{} r3={:08X} r4={:08X} r5={:08X} "
                "lr={:08X} tid={:08X}",
                n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, lr,
                GetCurrentThreadId());
  __imp__sub_82144D30(ctx, base);
  MCLA_LOG_WARN("MNTGATE-44D30-RET #{} ret={:08X} lr={:08X}", n,
                ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_82144EB0);
static std::atomic<uint32_t> s_h44EB0{0};
PPC_FUNC(sub_82144EB0) {
  FN_FIRE("gpu_device:sub_82144EB0");
  const uint32_t n = s_h44EB0.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_WARN("MNTGATE-44EB0 #{} r3={:08X} r4={:08X} r5={:08X} "
                "lr={:08X} tid={:08X}",
                n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, lr,
                GetCurrentThreadId());
  __imp__sub_82144EB0(ctx, base);
  MCLA_LOG_WARN("MNTGATE-44EB0-RET #{} ret={:08X} lr={:08X}", n,
                ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_82144B18);
static std::atomic<uint32_t> s_objinitB18{0};
PPC_FUNC(sub_82144B18) {
  FN_FIRE("gpu_device:sub_82144B18");
  const uint32_t n = s_objinitB18.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t obj = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint8_t f776 = 0, f777 = 0;
  if (obj != 0 && obj != 0xCDCDCDCDu) {
    (void)mem.ReadU8(obj + 776u, &f776);
    (void)mem.ReadU8(obj + 777u, &f777);
  }
  MCLA_LOG_DEBUG("OBJINIT-82144B18-ENTER #{} obj={:08X} f776={:02X} f777={:02X} lr={:08X}",
                 n, obj, f776, f777, lr);
  __imp__sub_82144B18(ctx, base);
  uint8_t f776x = 0, f777x = 0;
  if (obj != 0 && obj != 0xCDCDCDCDu) {
    (void)mem.ReadU8(obj + 776u, &f776x);
    (void)mem.ReadU8(obj + 777u, &f777x);
  }
  MCLA_LOG_DEBUG("OBJINIT-82144B18-EXIT #{} obj={:08X} f776={:02X} f777={:02X} ret={:08X} lr={:08X}",
                 n, obj, f776x, f777x, ctx.r3.u32, lr);
}

PPC_FUNC_IMPL(__imp__sub_82144AB8);
static std::atomic<uint32_t> s_objinitAB8{0};
PPC_FUNC(sub_82144AB8) {
  FN_FIRE("gpu_device:sub_82144AB8");
  const uint32_t n = s_objinitAB8.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t obj = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  constexpr uint32_t kGlob = 0x82834D90u;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint8_t gf776 = 0, gf777 = 0;
  (void)mem.ReadU8(kGlob + 776u, &gf776);
  (void)mem.ReadU8(kGlob + 777u, &gf777);
  MCLA_LOG_DEBUG("OBJINIT-82144AB8-ENTER #{} obj={:08X} glob={:08X} gf776={:02X} gf777={:02X} lr={:08X}",
                 n, obj, kGlob, gf776, gf777, lr);
  __imp__sub_82144AB8(ctx, base);
}

static std::atomic<uint64_t> s_gateSamplerLastMs{0};
static std::atomic<uint32_t> s_gateSamplerRows{0};

static void MclaGate44888Sampler(uint32_t run) {
  const uint64_t nowMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  uint64_t lastMs = s_gateSamplerLastMs.load(std::memory_order_relaxed);
  if (nowMs - lastMs < 200u) return;
  if (!s_gateSamplerLastMs.compare_exchange_strong(lastMs, nowMs, std::memory_order_relaxed)) return;
  const uint32_t rows = s_gateSamplerRows.fetch_add(1, std::memory_order_relaxed) + 1;
  if (rows > 5000u) return;
  const uint8_t gate = PPC_LOAD_U8(0x827D1998u);
  const uint8_t gf776 = PPC_LOAD_U8(0x82834D90u + 776u);
  const uint8_t gf777 = PPC_LOAD_U8(0x82834D90u + 777u);
  const uint32_t contB18 = s_objinitB18.load(std::memory_order_relaxed);
  const uint32_t contAB8 = s_objinitAB8.load(std::memory_order_relaxed);
  const uint32_t ddLast = s_directDiskLast.load(std::memory_order_relaxed);
  const uint32_t step3 = s_step3RowCount.load(std::memory_order_relaxed);
  MCLA_LOG_DEBUG("GATE44888-SAMPLER #{} run={} contB18={} contAB8={} gate={} gf776={:02X} gf777={:02X} ddLast={} step3Entries={}",
                 rows, run, contB18, contAB8, static_cast<unsigned>(gate), gf776, gf777, ddLast, step3);
}
PPC_FUNC_IMPL(__imp__sub_82144888);
static std::atomic<uint32_t> s_gate44888{0};
PPC_FUNC(sub_82144888) {
  FN_FIRE("gpu_device:sub_82144888");
  const uint32_t n = s_gate44888.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  const uint8_t gate = PPC_LOAD_U8(0x827D1998u);
  const uint32_t v6464 = PPC_LOAD_U32(0x82834D90u + 6464u);
  if (n <= 24u || (n % 500u) == 0u)
    MCLA_LOG_DEBUG("GATE-44888 #{} gate={} lr={:08X} v6464={:08X}", n, static_cast<unsigned>(gate), lr, v6464);
  MclaGate44888Sampler(n);
  __imp__sub_82144888(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821447B8);
static std::atomic<uint32_t> s_clear447B8{0};
PPC_FUNC(sub_821447B8) {
  FN_FIRE("gpu_device:sub_821447B8");
  const uint32_t n = s_clear447B8.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t r31 = 0x82834D90u;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  uint8_t f777 = 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (r31 != 0 && r31 != 0xCDCDCDCDu) (void)mem.ReadU8(r31 + 777u, &f777);
  MCLA_LOG_DEBUG("CLEAR-821447B8-ENTER #{} r31={:08X} f777={:02X} lr={:08X}", n, r31, f777, lr);
  __imp__sub_821447B8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821E6A68);
static std::atomic<uint32_t> s_w6464a68{0};
extern "C" void __imp__sub_821E6A68(PPCContext &, uint8_t *); PPC_FUNC(sub_821E6A68) { if (MclaPureVa(0x821E6A68u)) { MclaPureCall(0x821E6A68u, __imp__sub_821E6A68, ctx, base); return; }
  const uint32_t n = s_w6464a68.fetch_add(1, std::memory_order_relaxed) + 1;
  MCLA_LOG_DEBUG("W6464-821E6A68-ENTER #{} r3={:08X} lr={:08X}", n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_821E6A68(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_821E6A30);
static std::atomic<uint32_t> s_w6464a30{0};
extern "C" void __imp__sub_821E6A30(PPCContext &, uint8_t *); PPC_FUNC(sub_821E6A30) { if (MclaPureVa(0x821E6A30u)) { MclaPureCall(0x821E6A30u, __imp__sub_821E6A30, ctx, base); return; }
  const uint32_t n = s_w6464a30.fetch_add(1, std::memory_order_relaxed) + 1;
  MCLA_LOG_DEBUG("W6464-821E6A30-ENTER #{} r3={:08X} lr={:08X}", n, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_821E6A30(ctx, base);
}

#define MCLA_T4A2_CENSUS(sym, tag)                                             \
  PPC_FUNC_IMPL(__imp__##sym);                                                 \
  static std::atomic<uint32_t> s_##tag{0};                                     \
  PPC_FUNC(sym) {                                                              \
    const uint32_t n = s_##tag.fetch_add(1) + 1;                               \
    if (n <= 24 || (n % 500) == 0)                                             \
      MCLA_LOG_WARN("MEMFMT-{} #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}",   \
                    #sym, n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,               \
                    static_cast<uint32_t>(ctx.lr));                            \
    __imp__##sym(ctx, base);                                                   \
    if (n <= 24 || (n % 500) == 0)                                             \
      MCLA_LOG_WARN("MEMFMT-{}-RET #{} ret={:08X}", #sym, n, ctx.r3.u32);      \
  }

MCLA_T4A2_CENSUS(sub_821CB760, ctor760)

MCLA_T4A2_CENSUS(sub_8215B1D8, own5B1D8)

MCLA_T4A2_CENSUS(sub_822C3A58, own2C3A58)
MCLA_T4A2_CENSUS(sub_822C4BD8, own2C4BD8)
MCLA_T4A2_CENSUS(sub_82390E08, own390E08)
MCLA_T4A2_CENSUS(sub_82390EB0, own390EB0)
MCLA_T4A2_CENSUS(sub_824A2B28, own4A2B28)
MCLA_T4A2_CENSUS(sub_8263C728, own63C728)
MCLA_T4A2_CENSUS(sub_8263C8B0, own63C8B0)
MCLA_T4A2_CENSUS(sub_8263C9C8, own63C9C8)
MCLA_T4A2_CENSUS(sub_8263DCF8, own63DCF8)
MCLA_T4A2_CENSUS(sub_8263E1E8, own63E1E8)

#undef MCLA_T4A2_CENSUS

PPC_FUNC_IMPL(__imp__sub_821CB740);
extern "C" void __imp__sub_821CB740(PPCContext &, uint8_t *); PPC_FUNC(sub_821CB740) { if (MclaPureVa(0x821CB740u)) { MclaPureCall(0x821CB740u, __imp__sub_821CB740, ctx, base); return; }
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  const uint32_t buf = ctx.r3.u32, lr = static_cast<uint32_t>(ctx.lr);
  const uint32_t a3 = ctx.r5.u32, a4 = ctx.r6.u32, a5 = ctx.r7.u32;
  __imp__sub_821CB740(ctx, base);
  static std::atomic<uint32_t> s_mk{0};
  const bool markup = lr >= 0x826058B0u && lr < 0x826059B0u && s_mk.fetch_add(1) < 8;
  if (n <= 24 || markup) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    std::string out;
    for (uint32_t i = 0; i < 200; ++i) {
      uint8_t c = 0;
      if (!mem.ReadU8(buf + i, &c) || c == 0) break;
      out += (c >= 32 && c < 127) ? static_cast<char>(c) : '.';
    }
    MCLA_LOG_WARN("TEMP-MEMNAME #{} lr={:08X} ptr={:08X} len={} flag={} -> '{}'", n, lr, a3,
                  static_cast<int32_t>(a4), a5, out);
  }
}

static thread_local bool g_tempMarkupActive = false;
PPC_FUNC_IMPL(__imp__sub_826058B0);
extern "C" void __imp__sub_826058B0(PPCContext &, uint8_t *); PPC_FUNC(sub_826058B0) { if (MclaNoHostServe(32)) { __imp__sub_826058B0(ctx, base); return; }
  static std::atomic<uint32_t> s_n{0};
  const uint32_t n = s_n.fetch_add(1) + 1;
  if (n <= 6 || (n % 50) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t str = 0;
    (void)mem.ReadU32BE(ctx.r3.u32 + 12, &str);
    std::string head;
    uint32_t len = 0;
    for (; len < 0x100000u; ++len) {
      uint8_t c = 0;
      if (!mem.ReadU8(str + len, &c) || c == 0) break;
      if (len < 240) head += (c >= 32 && c < 127) ? static_cast<char>(c) : '.';
    }
    MCLA_LOG_WARN("TEMP-MARKUP #{} obj={:08X} str={:08X} strlen={} lr={:08X} head='{}'", n,
                  ctx.r3.u32, str, len, static_cast<uint32_t>(ctx.lr), head);
  }
  g_tempMarkupActive = (n <= 2);
  __imp__sub_826058B0(ctx, base);
  g_tempMarkupActive = false;
}

PPC_FUNC_IMPL(__imp__sub_821DBD48);
extern "C" void __imp__sub_821DBD48(PPCContext &, uint8_t *); PPC_FUNC(sub_821DBD48) { if (MclaPureVa(0x821DBD48u)) { MclaPureCall(0x821DBD48u, __imp__sub_821DBD48, ctx, base); return; }
  static std::atomic<uint32_t> s_t{0};
  const uint32_t a1 = ctx.r3.u32, out = ctx.r4.u32;
  const bool act = g_tempMarkupActive && s_t.load() < 80;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t st = 0, pb = 0, bufp = 0, pos = 0, end = 0;
  if (act) {
    (void)mem.ReadU32BE(a1 + 4, &st);
    (void)mem.ReadU32BE(a1 + 1096, &pb);
    (void)mem.ReadU32BE(st + 8, &bufp);
    (void)mem.ReadU32BE(st + 24, &pos);
    (void)mem.ReadU32BE(st + 28, &end);
  }
  __imp__sub_821DBD48(ctx, base);
  if (act) {
    std::string nm;
    for (uint32_t i = 0; i < 40; ++i) {
      uint8_t c = 0;
      if (!mem.ReadU8(out + i, &c) || c == 0) break;
      nm += (c >= 32 && c < 127) ? static_cast<char>(c) : '.';
    }
    char hd[33] = {0};
    if (bufp) (void)mem.ReadBytes(bufp, hd, 32);
    for (char &ch : hd) if (ch && (static_cast<unsigned char>(ch) < 32 || static_cast<unsigned char>(ch) > 126)) ch = '.';
    MCLA_LOG_WARN("TEMP-TOK #{} rd={} name='{}' stream={:08X} pb_before={} buf={:08X} pos={} end={} bufhead='{}'",
                  s_t.fetch_add(1) + 1, ctx.r3.s32, nm, st, pb, bufp, pos, end, hd);
  }
}

PPC_FUNC_IMPL(__imp__sub_821CD750);
extern "C" void __imp__sub_821CD750(PPCContext &, uint8_t *); PPC_FUNC(sub_821CD750) { if (MclaPureVa(0x821CD750u)) { MclaPureCall(0x821CD750u, __imp__sub_821CD750, ctx, base); return; }
  static std::atomic<uint64_t> s_554{0};
  const uint64_t n = s_554.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  if (n <= 8 || (n % 65536) == 0)
    MCLA_LOG_WARN("F554-CD750 #{} r3={:08X} r4={:08X} lr={:08X} tid={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, lr, GetCurrentThreadId());
  __imp__sub_821CD750(ctx, base);
}

#define MCLA_F555_STEP_CENSUS(sym, tag)                                            \
  PPC_FUNC_IMPL(__imp__##sym);                                                     \
  static std::atomic<uint32_t> s_##tag{0};                                         \
  PPC_FUNC(sym) {                                                                  \
    const uint32_t n = s_##tag.fetch_add(1) + 1;                                   \
    if (n <= 16 || (n % 200) == 0)                                                 \
      MCLA_LOG_WARN("F555-{} #{} r3={:08X} r4={:08X} lr={:08X} tid={:08X}", #sym,  \
                    n, ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr),      \
                    GetCurrentThreadId());                                         \
    __imp__##sym(ctx, base);                                                       \
    if (n <= 16 || (n % 200) == 0)                                                 \
      MCLA_LOG_WARN("F555-{}-RET #{} ret={:08X}", #sym, n, ctx.r3.u32);            \
  }

MCLA_F555_STEP_CENSUS(sub_822D29A0, step2D29A0)
MCLA_F555_STEP_CENSUS(sub_822C6FC0, step2C6FC0)
MCLA_F555_STEP_CENSUS(sub_822BFDB0, step2BFDB0)
MCLA_F555_STEP_CENSUS(sub_822D0048, step2D0048)

MCLA_F555_STEP_CENSUS(sub_822C4E28, step2C4E28)
MCLA_F555_STEP_CENSUS(sub_82243780, step243780)
MCLA_F555_STEP_CENSUS(sub_822D2310, step2D2310)
MCLA_F555_STEP_CENSUS(sub_822E50D8, step2E50D8)
MCLA_F555_STEP_CENSUS(sub_8260C418, step60C418)
MCLA_F555_STEP_CENSUS(sub_822C5070, step2C5070)

MCLA_F555_STEP_CENSUS(sub_822C51B0, step2C51B0)

MCLA_F555_STEP_CENSUS(sub_822C5548, step2C5548)
MCLA_F555_STEP_CENSUS(sub_822C5428, step2C5428)
MCLA_F555_STEP_CENSUS(sub_821D2028, step1D2028)

#undef MCLA_F555_STEP_CENSUS

PPC_FUNC_IMPL(__imp__sub_822C54D8);
static std::atomic<uint32_t> s_556{0};
PPC_FUNC(sub_822C54D8) {
  FN_FIRE("gpu_device:sub_822C54D8");
  const uint32_t n = s_556.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = ctx.r3.u32;
  uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  if (obj >= 0x80000000u && obj < 0xE0000000u) {
    (void)mem.ReadU32BE(obj + 0, &s0);
    (void)mem.ReadU32BE(obj + 4, &s1);
    (void)mem.ReadU32BE(obj + 8, &s2);
    (void)mem.ReadU32BE(obj + 12, &s3);
  }
  MCLA_LOG_WARN("F556-C54D8 #{} obj={:08X} r4={:08X} lr={:08X} tid={:08X} "
                "[obj+0..+12]={:08X} {:08X} {:08X} {:08X}",
                n, obj, ctx.r4.u32, static_cast<uint32_t>(ctx.lr), GetCurrentThreadId(), s0, s1, s2, s3);

  {
    const uint32_t idx = ctx.r4.u32;
    uint32_t slot = 0, vt = 0, t1 = 0, t2 = 0;
    if (obj >= 0x80000000u && obj < 0xE0000000u && idx < 0x40000000u) {
      (void)mem.ReadU32BE(obj + (idx + 1u) * 4u, &slot);
      if (slot >= 0x80000000u && slot < 0xE0000000u &&
          mem.ReadU32BE(slot, &vt) && vt >= 0x80000000u &&
          vt < 0xE0000000u) {
        (void)mem.ReadU32BE(vt + 8, &t1);
        (void)mem.ReadU32BE(vt + 12, &t2);
      }
    }
    if (n <= 8 || (n % 100) == 0)
      MCLA_LOG_WARN("F610-DISP #{} obj={:08X} idx={} slot={:08X} vt={:08X} "
                    "t1={:08X} t2={:08X}",
                    n, obj, idx, slot, vt, t1, t2);

    {
      uint32_t cbase = 0;
      uint16_t ccount = 0;
      (void)mem.ReadU32BE(0x828CCE98u, &cbase);
      (void)mem.ReadU16BE(0x828CCE9Cu, &ccount);
      MCLA_LOG_WARN("CITY-TBL PRE-SKIP #{} lr={:08X} obj={:08X} t1={:08X} "
                    "tbl=828CCE98 base={:08X} count={}",
                    n, static_cast<uint32_t>(ctx.lr), obj, t1, cbase, ccount);
    }
  }

  __imp__sub_822C54D8(ctx, base);
  MCLA_LOG_WARN("F556-C54D8-RET #{} ret={:08X}", n, ctx.r3.u32);
}

PPC_FUNC_IMPL(__imp__sub_821C6D90);
static std::atomic<uint32_t> s_c6d90Push{0};
static std::atomic<uint32_t> s_c6d90Grow{0};
extern "C" void __imp__sub_821C6D90(PPCContext &, uint8_t *); PPC_FUNC(sub_821C6D90) { if (MclaPureVa(0x821C6D90u)) { MclaPureCall(0x821C6D90u, __imp__sub_821C6D90, ctx, base); return; }
  const uint32_t n = s_c6d90Push.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint16_t cnt = 0, cap = 0;
  {
    uint16_t c2 = 0, k2 = 0;
    if (mem.ReadU16BE(obj + 4, &c2) && mem.ReadU16BE(obj + 6, &k2) && c2 == k2 && k2 >= 256 &&
        (k2 & (k2 - 1)) == 0)
    {
      std::string chain;
      uint32_t sp = ctx.r1.u32;
      for (int f = 0; f < 16 && sp != 0 && k2 >= 2048; ++f) {
        uint32_t next = 0, lrv = 0;
        if (!mem.ReadU32BE(sp, &next) || next <= sp || next - sp > 0x10000) break;
        (void)mem.ReadU32BE(next - 8, &lrv);
        chain += fmt::format(" {:08X}", lrv);
        sp = next;
      }
      MCLA_LOG_WARN("TEMP-C6D90-SIZE obj={:08X} cap={} grow={} lr={:08X} lrs:{}", obj, k2,
                    ctx.r4.u32, static_cast<uint32_t>(ctx.lr), chain);
    }
  }

  if (mem.IsValid(obj + 4, 4)) {
    (void)mem.ReadU16BE(obj + 4, &cnt);
    (void)mem.ReadU16BE(obj + 6, &cap);
    if (cnt == cap && cap > 0 && cap < 0xFFFFu && ctx.r4.u32 < cap) {
      const uint32_t g = s_c6d90Grow.fetch_add(1) + 1;

      ctx.r4.u32 = std::min<uint32_t>(cap, 0xFFFFu - cap);
      if (g <= 8 || (g % 500) == 0)
        MCLA_LOG_WARN("C6D90-GROW #{} push={} obj={:08X} cnt={} cap={} newcap={}", g, n, obj,
                      cnt, cap, cap * 2u);
    }
  }
  __imp__sub_821C6D90(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821DD670);
static std::atomic<uint32_t> s_hDD670{0};
extern "C" void __imp__sub_821DD670(PPCContext &, uint8_t *); PPC_FUNC(sub_821DD670) { if (MclaPureVa(0x821DD670u)) { MclaPureCall(0x821DD670u, __imp__sub_821DD670, ctx, base); return; }
  const uint32_t n = s_hDD670.fetch_add(1) + 1;
  if (n <= 8 || (n % 20000) == 0)
    MCLA_LOG_WARN("F598-DD670 #{} r3={:08X} r4={:08X} lr={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32, ctx.lr);
  __imp__sub_821DD670(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821C6658);
static std::atomic<uint32_t> s_hC6658{0};
extern "C" void __imp__sub_821C6658(PPCContext &, uint8_t *); PPC_FUNC(sub_821C6658) { if (MclaPureVa(0x821C6658u)) { MclaPureCall(0x821C6658u, __imp__sub_821C6658, ctx, base); return; }
  const uint32_t n = s_hC6658.fetch_add(1) + 1;
  if (n <= 16 || (n % 20000) == 0)
    MCLA_LOG_WARN("F598-C6658 #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.lr);
  __imp__sub_821C6658(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821378B8);
static std::atomic<uint32_t> s_h78B8{0};
PPC_FUNC(sub_821378B8) {
  FN_FIRE("gpu_device:sub_821378B8");
  const uint32_t n = s_h78B8.fetch_add(1) + 1;
  if (n <= 16 || (n % 20000) == 0) {
    uint32_t head = 0;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(ctx.r3.u32, &head);
    MCLA_LOG_WARN("F599-STRDUP #{} str={:08X} head={:08X} lr={:08X}", n,
                  ctx.r3.u32, head, ctx.lr);
  }
  __imp__sub_821378B8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_822D2BC8);
static std::atomic<uint32_t> s_h2BC8{0};
PPC_FUNC(sub_822D2BC8) {
  FN_FIRE("gpu_device:sub_822D2BC8");
  const uint32_t n = s_h2BC8.fetch_add(1) + 1;
  if (n <= 8 || (n % 200) == 0)
    MCLA_LOG_WARN("F611-T2 #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, ctx.lr);
  __imp__sub_822D2BC8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82387B90);
static std::atomic<uint32_t> s_h87B90{0};
PPC_FUNC(sub_82387B90) {
  FN_FIRE("gpu_device:sub_82387B90");
  const uint32_t n = s_h87B90.fetch_add(1) + 1;
  if (n <= 8 || (n % 200) == 0)
    MCLA_LOG_WARN("F612-BIS #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, ctx.lr);
  __imp__sub_82387B90(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8238BA38);
static std::atomic<uint32_t> s_h8BA38{0};
PPC_FUNC(sub_8238BA38) {
  FN_FIRE("gpu_device:sub_8238BA38");
  const uint32_t n = s_h8BA38.fetch_add(1) + 1;
  if (n <= 8 || (n % 200) == 0)
    MCLA_LOG_WARN("F613-BIS2 #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, ctx.lr);
  __imp__sub_8238BA38(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82388540);
static std::atomic<uint32_t> s_h88540{0};
PPC_FUNC(sub_82388540) {
  FN_FIRE("gpu_device:sub_82388540");
  const uint32_t n = s_h88540.fetch_add(1) + 1;
  if (n <= 8 || (n % 200) == 0)
    MCLA_LOG_WARN("F614-C8 #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, ctx.lr);
  __imp__sub_82388540(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8238B128);
static std::atomic<uint32_t> s_h8B128{0};
PPC_FUNC(sub_8238B128) {
  FN_FIRE("gpu_device:sub_8238B128");
  const uint32_t n = s_h8B128.fetch_add(1) + 1;
  if (n <= 8 || (n % 200) == 0)
    MCLA_LOG_WARN("F615-C83 #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, ctx.lr);
  __imp__sub_8238B128(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_822D4518);
static std::atomic<uint32_t> s_hD4518{0};
PPC_FUNC(sub_822D4518) {
  FN_FIRE("gpu_device:sub_822D4518");
  const uint32_t n = s_hD4518.fetch_add(1) + 1;
  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("F616-TAIL #{} D4518 r3={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.lr);
  __imp__sub_822D4518(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_82490A08);
static std::atomic<uint32_t> s_h90A08{0};
PPC_FUNC(sub_82490A08) {
  FN_FIRE("gpu_device:sub_82490A08");
  const uint32_t n = s_h90A08.fetch_add(1) + 1;
  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("F616-TAIL #{} 90A08 r3={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.lr);
  __imp__sub_82490A08(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_82490990);
static std::atomic<uint32_t> s_h90990{0};
PPC_FUNC(sub_82490990) {
  FN_FIRE("gpu_device:sub_82490990");
  const uint32_t n = s_h90990.fetch_add(1) + 1;
  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("F616-TAIL #{} 90990 r3={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.lr);
  __imp__sub_82490990(ctx, base);
}

#define F617_TAIL_HOOK(sym, tag) \
  PPC_FUNC_IMPL(__imp__##sym); \
  static std::atomic<uint32_t> s_h##tag{0}; \
  PPC_FUNC(sym) { \
    const uint32_t n = s_h##tag.fetch_add(1) + 1; \
    if (n <= 2 || (n % 200) == 0) \
      MCLA_LOG_WARN("F617-TAIL #{} " #tag " r3={:08X} lr={:08X}", n, \
                    ctx.r3.u32, ctx.lr); \
    __imp__##sym(ctx, base); \
  }
F617_TAIL_HOOK(sub_825032B8, S032B8)
F617_TAIL_HOOK(sub_82195800, S95800)
F617_TAIL_HOOK(sub_82507820, S07820)
F617_TAIL_HOOK(sub_82469A98, S69A98)
F617_TAIL_HOOK(sub_8239EDC0, S9EDC0)
#undef F617_TAIL_HOOK

#define F618_TAIL_HOOK(sym, tag) \
  PPC_FUNC_IMPL(__imp__##sym); \
  static std::atomic<uint32_t> s_h##tag{0}; \
  PPC_FUNC(sym) { \
    const uint32_t n = s_h##tag.fetch_add(1) + 1; \
    if (n <= 2 || (n % 200) == 0) \
      MCLA_LOG_WARN("F618-TAIL #{} " #tag " r3={:08X} lr={:08X}", n, \
                    ctx.r3.u32, ctx.lr); \
    __imp__##sym(ctx, base); \
  }
F618_TAIL_HOOK(sub_822CA238, T2CA238)
F618_TAIL_HOOK(sub_821D4090, T1D4090)
F618_TAIL_HOOK(sub_8239DE80, T39DE80)
F618_TAIL_HOOK(sub_8236E388, T36E388)
F618_TAIL_HOOK(sub_82371310, T371310)
#undef F618_TAIL_HOOK

#define F619_TAIL_HOOK(sym, tag) \
  PPC_FUNC_IMPL(__imp__##sym); \
  static std::atomic<uint32_t> s_h##tag{0}; \
  PPC_FUNC(sym) { \
    const uint32_t n = s_h##tag.fetch_add(1) + 1; \
    if (n <= 2 || (n % 200) == 0) \
      MCLA_LOG_WARN("F619-TAIL #{} " #tag " r3={:08X} lr={:08X}", n, \
                    ctx.r3.u32, ctx.lr); \
    MCLA_LOG_DEBUG("TEMP-TAIL " #tag " enter flag={:02X}", PPC_LOAD_U8(0x8286CF2Fu)); { static std::atomic<bool> d{false}; if (!d.exchange(true)) { std::vector<uint8_t> v(18432); for (size_t i = 0; i < v.size(); ++i) v[i] = PPC_LOAD_U8(0xA0480C40u + i); if (FILE* f = fopen("audlo_toc.bin", "wb")) { fwrite(v.data(), 1, v.size(), f); fclose(f); } } } \
    __imp__##sym(ctx, base); \
    MCLA_LOG_DEBUG("TEMP-TAIL " #tag " exit r3={:08X} sys={:08X} flag={:02X}", ctx.r3.u32, PPC_LOAD_U32(0x8286CEECu), PPC_LOAD_U8(0x8286CF2Fu)); \
  }
F619_TAIL_HOOK(sub_821E7770, T1E7770)
F619_TAIL_HOOK(sub_82328648, T328648)
F619_TAIL_HOOK(sub_82365108, T365108)
F619_TAIL_HOOK(sub_8272DA30, T72DA30)
F619_TAIL_HOOK(sub_821F2B08, T1F2B08)
#undef F619_TAIL_HOOK

#define F620_TAIL_HOOK(sym, tag) \
  PPC_FUNC_IMPL(__imp__##sym); \
  static std::atomic<uint32_t> s_h##tag{0}; \
  PPC_FUNC(sym) { \
    const uint32_t n = s_h##tag.fetch_add(1) + 1; \
    if (n <= 2 || (n % 200) == 0) \
      MCLA_LOG_WARN("F620-TAIL #{} " #tag " r3={:08X} lr={:08X}", n, \
                    ctx.r3.u32, ctx.lr); \
    __imp__##sym(ctx, base); \
  }
F620_TAIL_HOOK(sub_826FF8C0, T6FF8C0)
F620_TAIL_HOOK(sub_826C2D88, T6C2D88)
F620_TAIL_HOOK(sub_822EC338, T2EC338)
F620_TAIL_HOOK(sub_8226F530, T26F530)
#undef F620_TAIL_HOOK

PPC_FUNC_IMPL(__imp__sub_826FED90);
static std::atomic<uint32_t> s_hFED90{0};
extern "C" void __imp__sub_826FED90(PPCContext &, uint8_t *); PPC_FUNC(sub_826FED90) { if (MclaNoHostServe(32)) { __imp__sub_826FED90(ctx, base); return; }
  const uint32_t n = s_hFED90.fetch_add(1) + 1;
  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("F621-FED #{} r3={:08X} r4={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.r4.u32, ctx.lr);

  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t obj = ctx.r3.u32;
    uint32_t r6 = 0, t1 = 0, r4b = 0, t2 = 0;
    if (obj >= 0x80000000u && obj < 0xE0000000u &&
        mem.ReadU32BE(obj, &r6) && mem.ReadU32BE(obj, &r4b)) {
      uint32_t w = 0;
      if (r6 >= 0x80000000u && r6 < 0xE0000000u &&
          mem.ReadU32BE(r6 + 24, &w))
        t1 = w;
      if (r4b >= 0x80000000u && r4b < 0xE0000000u &&
          mem.ReadU32BE(r4b + 36, &w))
        t2 = w;
    }
    if (n <= 4 || (n % 200) == 0)
      MCLA_LOG_WARN("F622-DISP2 #{} obj={:08X} r6={:08X} t1={:08X} "
                    "r4b={:08X} t2={:08X}",
                    n, obj, r6, t1, r4b, t2);
  }
  __imp__sub_826FED90(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821C0580);
static std::atomic<uint32_t> s_hC0580{0};
extern "C" void __imp__sub_821C0580(PPCContext &, uint8_t *); PPC_FUNC(sub_821C0580) { if (MclaPureVa(0x821C0580u)) { MclaPureCall(0x821C0580u, __imp__sub_821C0580, ctx, base); return; }
  const uint32_t n = s_hC0580.fetch_add(1) + 1;
  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("F627-C0580 #{} r3={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.lr);
  __imp__sub_821C0580(ctx, base);
}

#define F628_LOOP_HOOK(sym, tag) \
  PPC_FUNC_IMPL(__imp__##sym); \
  static std::atomic<uint32_t> s_h##tag{0}; \
  PPC_FUNC(sym) { \
    const uint32_t n = s_h##tag.fetch_add(1) + 1; \
    if (n <= 4 || (n % 200) == 0) \
      MCLA_LOG_WARN("F628-LOOP #{} " #tag " r3={:08X} r4={:08X} lr={:08X}", \
                    n, ctx.r3.u32, ctx.r4.u32, ctx.lr); \
    __imp__##sym(ctx, base); \
  }
F628_LOOP_HOOK(sub_821D2A58, LD2A58)
F628_LOOP_HOOK(sub_821F1748, LF1748)
F628_LOOP_HOOK(sub_821F12B8, LF12B8)
#undef F628_LOOP_HOOK

PPC_FUNC_IMPL(__imp__sub_826FEF08);
static std::atomic<uint32_t> s_hEF08{0};
extern "C" void __imp__sub_826FEF08(PPCContext &, uint8_t *); PPC_FUNC(sub_826FEF08) { if (MclaNoHostServe(32)) { __imp__sub_826FEF08(ctx, base); return; }
  const uint32_t n = s_hEF08.fetch_add(1) + 1;
  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("F623-T12 #{} t1 r3={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.lr);
  __imp__sub_826FEF08(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_826FFB30);
static std::atomic<uint32_t> s_hFB30{0};
extern "C" void __imp__sub_826FFB30(PPCContext &, uint8_t *); PPC_FUNC(sub_826FFB30) { if (MclaNoHostServe(32)) { __imp__sub_826FFB30(ctx, base); return; }
  const uint32_t n = s_hFB30.fetch_add(1) + 1;
  if (n <= 4 || (n % 200) == 0)
    MCLA_LOG_WARN("F623-T12 #{} t2 r3={:08X} lr={:08X}", n, ctx.r3.u32,
                  ctx.lr);
  __imp__sub_826FFB30(ctx, base);
}

#define F624_TAIL_HOOK(sym, tag) \
  PPC_FUNC_IMPL(__imp__##sym); \
  static std::atomic<uint32_t> s_h##tag{0}; \
  PPC_FUNC(sym) { \
    const uint32_t n = s_h##tag.fetch_add(1) + 1; \
    if (n <= 2 || (n % 200) == 0) \
      MCLA_LOG_WARN("F624-TAIL #{} " #tag " r3={:08X} lr={:08X}", n, \
                    ctx.r3.u32, ctx.lr); \
    __imp__##sym(ctx, base); \
  }
F624_TAIL_HOOK(sub_821C9790, T1C9790)
F624_TAIL_HOOK(sub_824787B0, T4787B0)
F624_TAIL_HOOK(sub_821F3988, T1F3988)
F624_TAIL_HOOK(sub_821F3E88, T1F3E88)
#undef F624_TAIL_HOOK

#define F625_TAIL_HOOK(sym, tag) \
  PPC_FUNC_IMPL(__imp__##sym); \
  static std::atomic<uint32_t> s_h##tag{0}; \
  PPC_FUNC(sym) { \
    const uint32_t n = s_h##tag.fetch_add(1) + 1; \
    if (n <= 2 || (n % 200) == 0) \
      MCLA_LOG_WARN("F625-TAIL #{} " #tag " r3={:08X} lr={:08X}", n, \
                    ctx.r3.u32, ctx.lr); \
    __imp__##sym(ctx, base); \
  }
F625_TAIL_HOOK(sub_821F3580, T1F3580)
F625_TAIL_HOOK(sub_821C4210, T1C4210)
F625_TAIL_HOOK(sub_821C05E8, T1C05E8)
F625_TAIL_HOOK(sub_821CA6A8, T1CA6A8)
#undef F625_TAIL_HOOK

PPC_FUNC_IMPL(__imp__sub_821C9AB0);
static std::atomic<uint32_t> s_memC9AB0{0};
extern "C" void __imp__sub_821C9AB0(PPCContext &, uint8_t *); PPC_FUNC(sub_821C9AB0) { if (MclaPureVa(0x821C9AB0u)) { MclaPureCall(0x821C9AB0u, __imp__sub_821C9AB0, ctx, base); return; }
  const uint32_t n = s_memC9AB0.fetch_add(1) + 1;
  if (n <= 16 || (n % 400) == 0)
    MCLA_LOG_INFO("MEMPARSE-C9AB0 #{} r3={:08X} r4={:08X} lr={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_821C9AB0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821CAE50);
static std::atomic<uint32_t> s_memAE50{0};
extern "C" void __imp__sub_821CAE50(PPCContext &, uint8_t *); PPC_FUNC(sub_821CAE50) { if (MclaPureVa(0x821CAE50u)) { MclaPureCall(0x821CAE50u, __imp__sub_821CAE50, ctx, base); return; }
  const uint32_t n = s_memAE50.fetch_add(1) + 1;
  if (n <= 16 || (n % 400) == 0)
    MCLA_LOG_INFO("MEMPARSE-AE50 #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                  static_cast<uint32_t>(ctx.lr));
  __imp__sub_821CAE50(ctx, base);
}

constexpr uint32_t kEmbeddedNameListHead = 0x82860AF4;
constexpr uint32_t kMemVtable = 0x82012918;

static void EnsureMemoryDeviceVtable() {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  static const bool s_nativeVt = [] {
    const char *e = std::getenv("MCLA_MEMSTREAM_NATIVE");
    return !(e && e[0] == '0');
  }();
  if (s_nativeVt) {
    uint32_t cur = 0;
    (void)mem.ReadU32BE(kMemDeviceObj, &cur);
    if (cur != 0x82012914u)
      mem.WriteU32BE(kMemDeviceObj, 0x82012914u);
    uint32_t d0 = 0;
    (void)mem.ReadU32BE(0x82012914u, &d0);
    if (d0 != 0x821D61F8u)
      mem.WriteU32BE(0x82012914u, 0x821D61F8u);
  }
  const uint32_t kVtBase = s_nativeVt ? 0x82012918u : kMemVtable;
  uint32_t vt = 0;
  (void)mem.ReadU32BE(kMemDeviceObj, &vt);
  if (!s_nativeVt && vt != kMemVtable)
    mem.WriteU32BE(kMemDeviceObj, kMemVtable);

  static const uint32_t kSlots[] = {
      0x821CAE50u,
      0x821CAFB8u,
      0x8249B538u,
      0x82762480u,
      0x821CB070u,
      0x821CB158u,
      0x821CB030u,
      0x82762480u,
      0x821CB1F8u,
      0x821CB330u,
      0x821CB3C8u,
      0x821CB2A0u,
      0x821A5CC0u,
      0x821CAB38u,
      0x821CABB8u,
      0x821A5CC0u,
      0x821A5CC0u,
      0x821A5CC0u,
      0x821A5CC0u,
      0x821A5CC0u,
      0x821CB400u,
      0x821A5CC0u,
      0x821A5CC0u,
  };
  for (size_t i = 0; i < sizeof(kSlots) / sizeof(kSlots[0]); ++i) {
    uint32_t cur = 0;
    (void)mem.ReadU32BE(kVtBase + static_cast<uint32_t>(i * 4), &cur);
    if (cur != kSlots[i])
      mem.WriteU32BE(kVtBase + static_cast<uint32_t>(i * 4), kSlots[i]);
  }

  {
    uint8_t *gbase = mem.Base();

    constexpr uint32_t kA5CC0 = 0x821A5CC0u;
    void **slot = reinterpret_cast<void **>(
        gbase + 0x829E0000ull + (uint64_t(kA5CC0 - 0x82130000u) * 2));
    extern void sub_821A5CC0(PPCContext &, uint8_t *);
    void *want = reinterpret_cast<void *>(&sub_821A5CC0);
    if (*slot != want) {
      *slot = want;
      MCLA_LOG_WARN("FUNC-TAB remap 821A5CC0 -> {:p}", want);
    }
  }
}

static bool EmbeddedListLookup(const char *relName, uint32_t *outBuf,
                               uint32_t *outSize) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t node = 0;
  if (!mem.ReadU32BE(kEmbeddedNameListHead, &node) || node == 0)
    return false;
  for (int guard = 0; node != 0 && guard < 256; ++guard) {
    uint32_t namePtr = 0, buf = 0, size = 0, next = 0;
    if (!mem.ReadU32BE(node + 0, &namePtr) ||
        !mem.ReadU32BE(node + 4, &buf) || !mem.ReadU32BE(node + 8, &size) ||
        !mem.ReadU32BE(node + 12, &next))
      return false;
    char name[128] = {0};
    if (namePtr != 0)
      (void)mem.ReadBytes(namePtr, name, sizeof(name) - 1);
    if (name[0] && std::strcmp(name, relName) == 0) {
      if (outBuf) *outBuf = buf;
      if (outSize) *outSize = size;
      return true;
    }
    node = next;
  }
  return false;
}

static bool EmbeddedListInsert(const char *name, uint32_t buf, uint32_t size) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (!name || !name[0] || buf == 0 || size == 0)
    return false;

  if (EmbeddedListLookup(name, nullptr, nullptr))
    return false;

  const size_t nlen = std::strlen(name) + 1;
  const uint32_t nameG = mem.Alloc(nlen, 1);
  const uint32_t node = mem.Alloc(16, 4);
  if (nameG == 0 || node == 0) {
    MCLA_LOG_WARN("D2308-INS-FAIL name='{}' nameG={:08X} node={:08X}", name,
                  nameG, node);
    return false;
  }
  mem.WriteBytes(nameG, name, static_cast<uint32_t>(nlen));
  uint32_t head = 0;
  (void)mem.ReadU32BE(kEmbeddedNameListHead, &head);
  mem.WriteU32BE(node + 0, nameG);
  mem.WriteU32BE(node + 4, buf);
  mem.WriteU32BE(node + 8, size);
  mem.WriteU32BE(node + 12, head);
  mem.WriteU32BE(kEmbeddedNameListHead, node);
  MCLA_LOG_WARN("D2308-INS name='{}' buf={:08X} size={} node={:08X}",
                name, buf, size, node);
  return true;
}

static uint32_t s_lastMemStream = 0;

static constexpr uint32_t kMemStreamSlot = 0x82905500u;

static constexpr uint32_t kGuestSlotTable = 0x82860740u;
static constexpr uint32_t kGuestSlotCount = 16;
static std::atomic<uint32_t> s_slotTableFull{0};

static int GuestSlotTableInsert(uint32_t buf, uint32_t size) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  static std::atomic<uint32_t> s_lastIdx{0};

  for (uint32_t i = 1; i < kGuestSlotCount; ++i) {
    const uint32_t slot = kGuestSlotTable + i * 16;
    uint32_t cur = 0;
    if (!mem.ReadU32BE(slot + 0, &cur))
      return -1;
    if (cur == 0) {
      mem.WriteU32BE(slot + 0, buf);
      mem.WriteU32BE(slot + 4, size);
      mem.WriteU32BE(slot + 8, 0);
      mem.WriteU32BE(slot + 12, 0);
      s_lastIdx.store(i, std::memory_order_relaxed);
      return static_cast<int>(i);
    }
  }

  for (uint32_t i = 1; i < kGuestSlotCount; ++i) {
    const uint32_t slot = kGuestSlotTable + i * 16;
    uint32_t osize = 0, opos = 0;
    if (!mem.ReadU32BE(slot + 4, &osize) || !mem.ReadU32BE(slot + 8, &opos))
      continue;
    if (osize == 0 || osize == 0xCDCDCDCDu || opos < osize)
      continue;
    mem.WriteU32BE(slot + 0, buf);
    mem.WriteU32BE(slot + 4, size);
    mem.WriteU32BE(slot + 8, 0);
    mem.WriteU32BE(slot + 12, 0);
    static std::atomic<uint32_t> s_reused{0};
    const uint32_t r = s_reused.fetch_add(1) + 1;
    if (r <= 24 || (r % 200) == 0)
      MCLA_LOG_WARN("SLOT-RECYCLE #{} idx={} took buf={:08X} size={} from "
                    "exhausted slot (pos>=size)",
                    r, i, buf, size);
    s_lastIdx.store(i, std::memory_order_relaxed);
    return static_cast<int>(i);
  }

  {
    const uint32_t prev = s_lastIdx.load(std::memory_order_relaxed);
    if (prev >= 1 && prev < kGuestSlotCount) {
      const uint32_t slot = kGuestSlotTable + prev * 16;
      mem.WriteU32BE(slot + 0, buf);
      mem.WriteU32BE(slot + 4, size);
      mem.WriteU32BE(slot + 8, 0);
      mem.WriteU32BE(slot + 12, 0);
      static std::atomic<uint32_t> s_shared{0};
      const uint32_t q = s_shared.fetch_add(1) + 1;
      if (q <= 24 || (q % 200) == 0)
        MCLA_LOG_WARN("SLOT-RECYCLE-SHARED #{} idx={} reused the index this "
                      "host path last handed out (shared static stream) for "
                      "buf={:08X} size={}",
                      q, prev, buf, size);
      return static_cast<int>(prev);
    }
  }
  const uint32_t n = s_slotTableFull.fetch_add(1) + 1;
  if (n <= 8)
    MCLA_LOG_WARN("SLOT-TABLE-FULL #{} (16/16 in use) â€” cannot host-register "
                  "buf={:08X} size={}",
                  n, buf, size);
  return -1;
}
static uint32_t MakeMemoryStream(uint32_t device, uint32_t handle,
                                  uint32_t size) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t s = mem.Alloc(64, 16);
  const uint32_t obj = (s != 0) ? s : kMemStreamSlot;
  for (uint32_t q = 0; q < 64; q += 4) (void)mem.WriteU32BE(obj + q, 0);
  mem.WriteU32BE(obj + 0, device);
  mem.WriteU32BE(obj + 4, handle);
  mem.WriteU32BE(obj + 8, size);
  mem.WriteU32BE(obj + 12, 0);
  mem.WriteU32BE(obj + 16, 0);
  mem.WriteU32BE(obj + 20, 0);
  mem.WriteU32BE(obj + 24, 0);
  mem.WriteU32BE(obj + 28, size);
  mem.WriteU32BE(obj + 32, size);

  mem.WriteU32BE(kMemStreamSlot + 0, device);
  mem.WriteU32BE(kMemStreamSlot + 4, handle);
  mem.WriteU32BE(kMemStreamSlot + 8, size);
  s_lastMemStream = obj;

  const int slotIdx = GuestSlotTableInsert(handle, size);
  if (slotIdx >= 0) {
    static std::atomic<uint32_t> s_slotReg{0};
    const uint32_t n = s_slotReg.fetch_add(1) + 1;
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("SLOT-REG #{} idx={} buf={:08X} size={} (guest slot table "
                    "@82860740)",
                    n, slotIdx, handle, size);
    return static_cast<uint32_t>(slotIdx);
  }

  return obj;
}

static int64_t MemoryStreamServeRead(uint32_t obj, uint32_t dst, uint32_t count,
                                     uint32_t callerLr = 0) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t buf = 0, size = 0, pos = 0;
  if (obj == 0 || obj == 0xCDCDCDCDu)
    return -1;

  if (!mem.ReadU32BE(obj + 4, &buf) || !mem.ReadU32BE(obj + 8, &size))
    return -1;
  if (buf == 0 || buf == 0xCDCDCDCDu || size == 0 || size == 0xCDCDCDCDu)
    return -1;
  (void)mem.ReadU32BE(obj + 24, &pos);
  if (pos > size)
    pos = size;
  const uint32_t avail = size - pos;
  const uint32_t n = (count < avail) ? count : avail;

  const uint32_t src = buf + pos;
  if (src < 4096u) {
    static std::atomic<uint32_t> s_badPtr{0};
    const uint32_t nb = s_badPtr.fetch_add(1) + 1;
    if (nb <= 52 || (nb % 200) == 0)
      MCLA_LOG_WARN("BE250-MEM-BADPTR #{} obj={:08X} +4={:08X} +8={:08X} "
                    "+24={:08X} src={:08X} dst={:08X} count={} lr={:08X} â€” "
                    "not a MakeMemoryStream wrapper, refused (r3=-1)",
                    nb, obj, buf, size, pos, src, dst, count, callerLr);
    return -1;
  }
  if (n != 0 && dst != 0 && dst != 0xCDCDCDCDu) {
    uint8_t tmp[512];
    uint32_t done = 0;
    while (done < n) {
      const uint32_t chunk = (n - done > sizeof(tmp)) ? sizeof(tmp) : n - done;
      if (!mem.ReadBytes(buf + pos + done, tmp, chunk))
        return -1;
      if (!mem.WriteBytes(dst + done, tmp, chunk))
        return -1;
      done += chunk;
    }
  }
  if (n != 0)
    (void)mem.WriteU32BE(obj + 24, pos + n);
  return n;
}

static int64_t SlotTableServeRead(uint32_t h, uint32_t dst, uint32_t count,
                                   bool wordSwap = false) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (h == 0 || h >= kGuestSlotCount)
    return -1;
  const uint32_t slot = kGuestSlotTable + h * 16;
  uint32_t sbuf = 0, ssize = 0, spos = 0;
  if (!mem.ReadU32BE(slot + 0, &sbuf) || !mem.ReadU32BE(slot + 4, &ssize) ||
      !mem.ReadU32BE(slot + 8, &spos))
    return -1;
  if (sbuf == 0 || sbuf == 0xCDCDCDCDu || ssize == 0 || ssize == 0xCDCDCDCDu)
    return -1;
  if (spos > ssize)
    spos = ssize;
  const uint32_t avail = ssize - spos;
  const uint32_t nb = (count < avail) ? count : avail;
  if (nb != 0) {
    if (dst == 0 || dst == 0xCDCDCDCDu)
      return -1;
    uint8_t tmp[512];
    uint32_t done = 0;
    while (done < nb) {
      const uint32_t chunk = (nb - done > sizeof(tmp)) ? sizeof(tmp) : nb - done;
      if (!mem.ReadBytes(sbuf + spos + done, tmp, chunk))
        return -1;
      if (wordSwap) {
        for (uint32_t o = 0; o + 4 <= chunk; o += 4)
          std::swap(tmp[o], tmp[o + 3]), std::swap(tmp[o + 1], tmp[o + 2]);
      }
      if (!mem.WriteBytes(dst + done, tmp, chunk))
        return -1;
      done += chunk;
    }
    (void)mem.WriteU32BE(slot + 8, spos + nb);
  }
  return nb;
}

PPC_FUNC_IMPL(__imp__sub_821CAFB8);
static std::atomic<uint32_t> s_hAFB8{0};
static bool ParseMemoryDollar(const char *path, uint32_t *outBuf,
                              uint32_t *outSize) {

  if (!path || std::strncmp(path, "memory:$", 8) != 0)
    return false;
  const char *p = path + 8;
  char *end = nullptr;
  const unsigned long buf = std::strtoul(p, &end, 16);
  if (end == p || *end != ',')
    return false;
  p = end + 1;
  const unsigned long sz = std::strtoul(p, &end, 10);
  if (end == p)
    return false;
  if (outBuf) *outBuf = static_cast<uint32_t>(buf);
  if (outSize) *outSize = static_cast<uint32_t>(sz);
  return true;
}

struct EmbeddedGroupRow {
  const char *name;
  const char *group;
};
static const EmbeddedGroupRow kEmbeddedGroups[] = {
    {"Shadows", "city"},
    {"rage_spotlightfog", "effects"},
    {"rage_im", ""},
    {"rage_postfx", ""},
    {"rage_shadowdepth", ""},
    {"rage_blendshadows", ""},
};
static const char *EmbeddedGroupOf(const char *leaf) {
  if (!leaf || !leaf[0])
    return nullptr;
  for (const EmbeddedGroupRow &row : kEmbeddedGroups) {
    if (std::strcmp(leaf, row.name) == 0)
      return row.group;
  }
  return nullptr;
}

static uint32_t MclaTocServeMember(const MclaTocRec &rec, const char *leaf,
                                   uint32_t &outSize, const char **why) {
  outSize = 0;
  *why = "OK";
  auto &vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint64_t packSz = vfs.GetFileSize("xarchive_cache.rpf");
  const uint32_t off = rec.off, stored = rec.stored, logical = rec.logical;
  if (off == 0 || stored == 0 || logical == 0 || logical > 0x400000u ||
      stored > 0x1000000u ||

      (packSz != 0 && static_cast<uint64_t>(off) + stored > packSz) ||
      (packSz != 0 && static_cast<uint64_t>(off) + logical > packSz)) {
    *why = "STEP1-RANGE";
    return 0;
  }
  mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fh;
  if (!vfs.OpenFile("xarchive_cache.rpf", fh)) {
    *why = "STEP2-OPEN";
    return 0;
  }

  fh.raw_positional = true;
  fh.read_member_off = off;

  const uint32_t window =
      (stored > logical) ? stored : logical;
  std::vector<uint8_t> bytes(window);
  uint64_t got = 0;
  if (!vfs.ReadFileAt(fh, off, bytes.data(), window, got) || got < 0x40) {
    vfs.CloseFile(fh);
    *why = "STEP2-READ";
    return 0;
  }
  bytes.resize(static_cast<size_t>(got));
  uint32_t head = MclaBE(bytes.data());
  if (head == 0 || head == 0xCDCDCDCDu || head == 0xFFFFFFFFu) {
    vfs.CloseFile(fh);
    *why = "STEP3-POISON";
    return 0;
  }

  uint32_t served = logical;
  constexpr uint32_t kHeadRsc5Pre = 0x05435352u;
  constexpr uint32_t kHeadXcmpPre = 0x0FF512EFu;
  const bool containerHead =
      (head == kHeadRsc5Pre || head == kHeadXcmpPre);
  if (containerHead && stored != logical && stored <= got) {
    std::vector<uint8_t> inf;
    if (!mcla::RawInflate(bytes.data(), stored, inf) || inf.empty()) {
      vfs.CloseFile(fh);
      *why = "STEP4-INFLATE-LENGTH";
      return 0;
    }

    const uint32_t decl = MclaRsc5DeclaredSize(bytes.data(),
                                               static_cast<uint32_t>(got));
    if (decl != 0 && decl != static_cast<uint32_t>(inf.size())) {
      vfs.CloseFile(fh);
      *why = "STEP4B-DECLARED-NE-INFLATED";
      return 0;
    }

    const uint32_t produced = static_cast<uint32_t>(inf.size());
    if (produced != logical &&
        produced + static_cast<uint32_t>(kTocW1ContainerHeader) != logical) {
      vfs.CloseFile(fh);
      *why = "STEP4B-W1-NOT-IN-CONTAINER-FAMILY";
      return 0;
    }
    served = produced;
    bytes.swap(inf);
    head = MclaBE(bytes.data());
    MCLA_LOG_WARN("TOCSERVE-INFLATE leaf='{}' off={:08X} stored={} "
                  "tocW1={} inflated={} declared={} served={} head={:08X}",
                  leaf, off, stored, logical, produced, decl, served, head);
  } else if (stored != logical) {

    std::vector<uint8_t> inf;
    if (stored <= got && mcla::RawInflate(bytes.data(), stored, inf) &&
        inf.size() == static_cast<size_t>(logical)) {
      const uint32_t produced = static_cast<uint32_t>(inf.size());
      served = produced;
      bytes.swap(inf);
      head = MclaBE(bytes.data());
      MCLA_LOG_WARN("TOCSERVE-DEFLATE leaf='{}' off={:08X} stored={} tocW1={} "
                    "inflated={} served={} head={:08X} -- bare raw-DEFLATE, no "
                    "container header; inflated length == w1 exactly",
                    leaf, off, stored, logical, produced, served, head);
    } else {

      if (got < logical) {
        vfs.CloseFile(fh);
        *why = "STEP4-STORED-PAST-WINDOW";
        return 0;
      }
      bytes.resize(static_cast<size_t>(logical));
      head = MclaBE(bytes.data());
      MCLA_LOG_WARN("TOCSERVE-EXPANDED leaf='{}' off={:08X} stored={} "
                    "tocW1={} served={} head={:08X}",
                    leaf, off, stored, logical, served, head);
    }
  }
  constexpr uint32_t kHeadRgxa = 0x72677861u;
  constexpr uint32_t kHeadRsc5 = 0x05435352u;
  constexpr uint32_t kHeadXcmp = 0x0FF512EFu;
  constexpr uint32_t kHeadRpf3 = 0x52504633u;
  const bool magic = head == kHeadRgxa || head == kHeadRsc5 ||
                     head == kHeadXcmp || head == kHeadRpf3;
  const bool printable = bytes[0] >= 0x20 && bytes[0] <= 0x7E;
  if (!magic && !printable) {
    vfs.CloseFile(fh);
    *why = "STEP5-NO-MAGIC-NOT-TEXT";
    return 0;
  }

  mcla::vfs::MarkMemberExpandedIn("xarchive_cache.rpf", off, stored, served);
  MclaNoteRegisteredSpan(leaf, off, stored, served);
  vfs.CloseFile(fh);
  const uint32_t dst = mem.Alloc(served, 16);
  if (!dst) {
    *why = "STEP6-ALLOC";
    return 0;
  }
  if (!mem.WriteBytes(dst, bytes.data(), served)) {
    *why = "STEP6-WRITE";
    return 0;
  }
  outSize = served;
  return dst;
}

extern "C" void __imp__sub_821CAFB8(PPCContext &, uint8_t *); PPC_FUNC(sub_821CAFB8) { if (MclaPureVa(0x821CAFB8u)) { MclaPureCall(0x821CAFB8u, __imp__sub_821CAFB8, ctx, base); return; }

  static const bool s_memNativeAfb8 = [] {
    const char *e = std::getenv("MCLA_MEMDEV_NATIVE");
    return e && e[0] == '1';
  }();
  if (s_memNativeAfb8) {
    __imp__sub_821CAFB8(ctx, base);
    return;
  }
  const uint32_t n = s_hAFB8.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  char path[kGuestPathBuf] = {0};

  if (ctx.r4.u32 != 0 && ctx.r4.u32 != 0xCDCDCDCDu)
    MclaReadGuestPath(path, sizeof(path), ctx.r4.u32);
  MclaSanitizePath(path, sizeof(path));
  const bool uiBody = PathLooksLikeUiBody(path);
  if (n <= 8 || path[0] == 'm' || path[0] == 'e' || uiBody)
    MCLA_LOG_WARN("AFB8-IN #{} r3={:08X} r4={:08X} path='{}' lr={:08X}", n,
                  ctx.r3.u32, ctx.r4.u32, path,
                  static_cast<uint32_t>(ctx.lr));
  EnsureMemoryDeviceVtable();
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  uint32_t buf = 0, size = 0;

  if (std::strncmp(path, "embedded:/", 10) == 0 && path[10]) {
    const bool hit = EmbeddedListLookup(path + 10, &buf, &size);
    if (hit) {
      const uint32_t st = MakeMemoryStream(kMemDeviceObj, buf, size);
      MCLA_LOG_WARN("AFB76-HIT #{} path='{}' buf={:08X} size={} stream={:08X} "
                    "lr={:08X}",
                    n, path, buf, size, st, lr);
      ctx.r3.u32 = st;
      return;
    }
    if (n <= 40 || (n % 200) == 0)
      MCLA_LOG_WARN("AFB76-MISS #{} path='{}' lr={:08X}", n, path, lr);

    {

      const char *leaf = path + 10;
      const char *slash = std::strrchr(leaf, '/');

      std::string variant;
      if (slash) {
        variant.assign(leaf, static_cast<size_t>(slash - leaf));
        leaf = slash + 1;
      }
      char base[64] = {0};
      {
        const char *dot = std::strrchr(leaf, '.');
        const size_t n = dot ? static_cast<size_t>(dot - leaf) : std::strlen(leaf);
        if (n < sizeof(base)) {
          std::memcpy(base, leaf, n);
          base[n] = '\0';
        }
      }
      const char *group = EmbeddedGroupOf(base);
      char archive[192] = {0};
      if (group && group[0])
        std::snprintf(archive, sizeof(archive), "shaders/%s/%s%s", group,
                      variant.empty() ? "" : (variant + "/").c_str(), leaf);

      const char *blocked = "NO-GUEST-TOC-RECORD";
      const char *content = "NOT-CORROBORATED";
      uint32_t idxHashes = 0, idxLeaves = 0, cand = 0, leafHash = 0;
      const bool haveIndex = MclaTocIndexEnsure(&idxHashes, &idxLeaves);
      uint32_t wantChain[3] = {0, 0, 0};
      int wantLen = 0;
      if (group && group[0]) {
        wantChain[wantLen++] = MclaTocHash("shaders", 0);
        wantChain[wantLen++] = MclaTocHash(group, 0);
        if (!variant.empty())
          wantChain[wantLen++] = MclaTocHash(variant.c_str(), 0);
      }
      leafHash = MclaTocHash(leaf, 0);
      std::vector<MclaTocRec> hits =
          haveIndex ? MclaTocFind(leafHash, wantChain, wantLen)
                    : std::vector<MclaTocRec>();
      if (!haveIndex) {

        const char *vd = g_tocWalkVerdict.load(std::memory_order_acquire);
        blocked = (vd && vd[0] == 'R') ? "TOC-INDEX-REFUSED-BY-CONTROL"
                                       : "TOC-INDEX-EMPTY";
      } else if (variant.empty() && group && group[0]) {

        std::vector<MclaTocRec> narrowed;
        for (const auto &rec : hits) {
          if (rec.depth == 3)
            narrowed.push_back(rec);
        }
        hits.swap(narrowed);
      }
      cand = static_cast<uint32_t>(hits.size());
      if (haveIndex && cand == 0) {
        blocked = "NO-GUEST-TOC-RECORD";
      } else if (cand > 1) {
        blocked = "AMBIGUOUS-N-IN-GUEST-TOC";
      } else if (cand == 1) {
        uint32_t tsize = 0;
        const char *why = "OK";
        const uint32_t tbuf = MclaTocServeMember(hits[0], leaf, tsize, &why);
        if (tbuf && tsize) {
          const uint32_t st = MakeMemoryStream(kMemDeviceObj, tbuf, tsize);
          MCLA_LOG_WARN("AFB76-TOC-HIT #{} path='{}' want='{}' leaf='{}' "
                        "leafHash={:08X} group='{}' variant='{}' "
                        "archivePath='{}' obj={:08X} slot={:08X} "
                        "off={:08X} stored={} logical={} corroborated={} "
                        "buf={:08X} size={} stream={:08X} lr={:08X}",
                        n, path, path + 10, leaf, leafHash,
                        group ? group : "?", variant.empty() ? "-" : variant.c_str(),
                        archive, hits[0].obj, hits[0].slot, hits[0].off,
                        hits[0].stored, hits[0].logical, why, tbuf, tsize, st,
                        lr);

          MCLA_LOG_WARN("AFB76-HIT #{} path='{}' buf={:08X} size={} stream={:08X} "
                        "lr={:08X}",
                        n, path, tbuf, tsize, st, lr);
          ctx.r3.u32 = st;
          return;
        }
        blocked = why;
      }
      char names[768] = {0};
      size_t used = 0;
      uint32_t node = 0;
      uint32_t count = 0;
      if (mem.ReadU32BE(kEmbeddedNameListHead, &node) && node != 0) {
        for (int g = 0; node != 0 && g < 256 && used + 40 < sizeof(names); ++g) {
          uint32_t namePtr = 0, next = 0;
          if (!mem.ReadU32BE(node + 0, &namePtr) ||
              !mem.ReadU32BE(node + 12, &next))
            break;
          char one[40] = {0};
          if (namePtr != 0) {
            (void)mem.ReadBytes(namePtr, one, sizeof(one) - 1);
            MclaSanitizePath(one, sizeof(one));
          }
          if (one[0]) {
            used += static_cast<size_t>(
                std::snprintf(names + used, sizeof(names) - used, "%s%s",
                             count ? "," : "", one));
            ++count;
          }
          node = next;
        }
      }
      MCLA_LOG_WARN("AFB76-REFUSE #{} path='{}' want='{}' reason=NO-EMBEDDED-ENTRY "
                    "group='{}' variant='{}' archivePath='{}' content={} "
                    "blocked={} leafHash={:08X} tocHashes={} tocLeaves={} "
                    "candidates={} tocVerdict='{}' "
                    "listCount={} list='{}' (F-654/F-655: refuse; the offset "
                    "comes from the guest's OWN enumerated TOC or not at all)",
                    n, path, path + 10, group ? group : "?",
                    variant.empty() ? "-" : variant.c_str(), archive, content,
                    blocked, leafHash, idxHashes, idxLeaves, cand,
                    g_tocWalkVerdict.load(std::memory_order_acquire)
                        ? g_tocWalkVerdict.load(std::memory_order_acquire)
                        : "UNSET",
                    count, names);
    }

    if (std::strstr(path, "star_glow") != nullptr)
      MCLA_LOG_WARN("AFB76-MISS-HONEST #{} path='{}' lr={:08X} (T41.3d/F-066)",
                    n, path, lr);
    ctx.r3.u32 = 0xFFFFFFFFu;
    return;
  }

  if (ParseMemoryDollar(path, &buf, &size) && buf != 0) {
    const uint32_t st = MakeMemoryStream(kMemDeviceObj, buf, size);
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("AFB76-MEM$ #{} path='{}' buf={:08X} size={} stream={:08X} "
                    "lr={:08X}",
                    n, path, buf, size, st, lr);

    ctx.r3.u32 = st;
    return;
  }

  if (uiBody) {
    uint32_t xsz = 0;
    const uint32_t xbuf = HostServeUiBody(path, xsz);
    if (xbuf && xsz > 0) {
      const uint32_t st = MakeMemoryStream(kMemDeviceObj, xbuf, xsz);
      {
        std::lock_guard<std::mutex> lk(g_xsfMtx);
        auto it = g_xsfToc.find(path);
        if (it != g_xsfToc.end())
          it->second.bodyHits++;
      }
      MCLA_LOG_WARN("AFB76-XSF-HIT #{} path='{}' buf={:08X} size={} "
                    "stream={:08X} lr={:08X}",
                    n, path, xbuf, xsz, st, lr);

      uint32_t tw[4] = {0, 0, 0, 0};
      uint32_t tocEntry = 0;
      {
        std::lock_guard<std::mutex> lk(g_xsfMtx);
        auto it = g_xsfToc.find(path);
        if (it == g_xsfToc.end() &&
            _strnicmp(path, "a:/archive/", 11) == 0)
          it = g_xsfToc.find(path + 11);
        if (it != g_xsfToc.end()) {
          tocEntry = it->second.entry;
          for (int i = 0; i < 4; ++i)
            tw[i] = it->second.w[i];
        }
      }
      MclaRegisterServedBody(path, xbuf, xsz, kMemDeviceObj,
                             static_cast<uint32_t>(st), tocEntry, tw);
      ctx.r3.u32 = st;
      return;
    }
    if (n <= 40 || (n % 50) == 0)
      MCLA_LOG_WARN("AFB76-XSF-MISS #{} path='{}' lr={:08X} (no TOC offset "
                    "or body refused)",
                    n, path, lr);
  }

  __imp__sub_821CAFB8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BDF20);
static std::atomic<uint32_t> s_hBDF20{0};
extern "C" void __imp__sub_821BDF20(PPCContext &, uint8_t *); PPC_FUNC(sub_821BDF20) { if (MclaPureVa(0x821BDF20u)) { MclaPureCall(0x821BDF20u, __imp__sub_821BDF20, ctx, base); return; }
  const uint32_t n = s_hBDF20.fetch_add(1) + 1;
  const uint32_t pathG = ctx.r3.u32;
  const uint32_t flags = ctx.r4.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  char path[kGuestPathBuf] = {0};
  if (pathG != 0 && pathG != 0xCDCDCDCDu) {

    MclaReadGuestPath(path, sizeof(path), pathG);
    MclaSanitizePath(path, sizeof(path));
  }
  const size_t pathLen = std::strlen(path);
  __imp__sub_821BDF20(ctx, base);
  const int32_t ret = static_cast<int32_t>(ctx.r3.s32);
  if (std::strstr(path, "ngineSettings") || std::strstr(path, "curves")) MCLA_LOG_DEBUG("TEMP-BDF20 path='{}' flags={:x} ret={:d} lr={:08X} mounts857770={}", path, flags, ret, lr, (int)PPC_LOAD_U32(0x82857770u + 3076u));

  static std::atomic<uint32_t> s_hPathMgrOpen{0};
  if (lr == 0x821CA708u) {
    const uint32_t m = s_hPathMgrOpen.fetch_add(1) + 1;

    if (m <= 60 || std::strstr(path, "entity") || std::strstr(path, ".type"))
      MCLA_LOG_WARN("PATHMGR-OPEN #{} path='{}' flags={:x} ret={:d} lr={:08X}",
                    m, path, flags, ret, lr);
  }
  if (n <= 40 || (n % 200) == 0 || std::strstr(path, "star_glow") ||
      std::strstr(path, "embedded:") || PathLooksLikeUiBody(path))

    MCLA_LOG_WARN("BDF20 #{} path='{}' len={} flags={:x} ret={:d} lr={:08X}", n,
                  path, pathLen, flags, ret, lr);
}

PPC_FUNC_IMPL(__imp__sub_8218C760);
static std::atomic<uint32_t> s_hC760{0};
PPC_FUNC(sub_8218C760) {
  FN_FIRE("gpu_device:sub_8218C760");
  const uint32_t n = s_hC760.fetch_add(1) + 1;
  if (n <= 24 || (n % 100) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t pathG = 0;
    (void)mem.ReadU32BE(ctx.r3.u32 + 72, &pathG);
    char p[kGuestPathBuf] = {0};
    if (pathG != 0 && pathG != 0xCDCDCDCDu) {

      MclaReadGuestPath(p, sizeof(p), pathG);
      MclaSanitizePath(p, sizeof(p));
    }

    MCLA_LOG_WARN("R8PROV #{} obj={:08X} r4={} r5={:08X} r8in={:08X} "
                  "r8inIsCompareOperand={} path='{}' lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r8.u32,
                  (ctx.r4.u32 == 0u) ? 1 : 0, p,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8218C760(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BE8D8);
static std::atomic<uint32_t> s_hBE8D8{0};

static bool s_reopenWantsObject = false;
extern "C" void __imp__sub_821BE8D8(PPCContext &, uint8_t *); PPC_FUNC(sub_821BE8D8) { if (MclaPureVa(0x821BE8D8u)) { MclaPureCall(0x821BE8D8u, __imp__sub_821BE8D8, ctx, base); return; }
  const uint32_t n = s_hBE8D8.fetch_add(1) + 1;
  EnsureMemoryDeviceVtable();
  const uint32_t obj = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t dev = 0, h = 0, vt = 0;
  if (obj != 0 && obj != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(obj + 0, &dev);
    (void)mem.ReadU32BE(obj + 4, &h);
    if (dev != 0 && dev != 0xCDCDCDCDu)
      (void)mem.ReadU32BE(dev, &vt);
  }
  if (n <= 24 || (n % 200) == 0 || dev == 0x7E780000u || h == 0x7E780000u ||
      obj == 0x7E780000u)
    MCLA_LOG_WARN("BE8D8 #{} obj={:08X} dev={:08X} vt={:08X} h={:08X} lr={:08X}",
                  n, obj, dev, vt, h, lr);

  {
    struct Caller {
      uint32_t lr;
      std::atomic<uint32_t> n;
    };
    static Caller s_tally[12] = {};
    int found = -1, freeSlot = -1;
    for (int k = 0; k < 12; ++k) {
      if (s_tally[k].lr == 0) {
        if (freeSlot < 0)
          freeSlot = k;
        continue;
      }
      if (s_tally[k].lr == lr) {
        found = k;
        break;
      }
    }
    if (found < 0 && freeSlot >= 0) {
      s_tally[freeSlot].lr = lr;
      s_tally[freeSlot].n.store(1, std::memory_order_relaxed);
      MCLA_LOG_WARN("BE8D8-CALLER #{} lr={:08X} first at n={} obj={:08X} "
                    "dev={:08X} h={:08X}",
                    freeSlot, lr, n, obj, dev, h);
    } else if (found >= 0) {
      s_tally[found].n.fetch_add(1, std::memory_order_relaxed);
    }
    if ((n % 200) == 0) {
      char acc[256] = {0};
      int o = 0;
      for (int k = 0; k < 12 && o < 200; ++k)
        if (s_tally[k].lr != 0)
          o += std::snprintf(acc + o, sizeof(acc) - o, " %08X:%u",
                             s_tally[k].lr,
                             s_tally[k].n.load(std::memory_order_relaxed));
      MCLA_LOG_WARN("BE8D8-CALLERS at n={} lr:count[{}]", n, acc);
    }
  }

  if (!MclaMemNative() && dev == kMemDeviceObj && h < kGuestSlotCount) {
    const uint32_t slot = kGuestSlotTable + h * 16;
    uint32_t sbuf = 0, ssize = 0;
    bool have = mem.ReadU32BE(slot + 0, &sbuf) && mem.ReadU32BE(slot + 4, &ssize);
    if (have && sbuf != 0 && ssize != 0 && ssize != 0xCDCDCDCDu) {

      const uint32_t dst = mem.Alloc(ssize, 16);
      if (dst != 0) {
        uint8_t tmp[512];
        uint32_t done = 0;
        bool ok = true;
        while (done < ssize) {
          const uint32_t chunk =
              (ssize - done > sizeof(tmp)) ? sizeof(tmp) : ssize - done;
          if (!mem.ReadBytes(sbuf + done, tmp, chunk) ||
              !mem.WriteBytes(dst + done, tmp, chunk)) {
            ok = false;
            break;
          }
          done += chunk;
        }
        if (ok) {

          const uint32_t r1In = ctx.r1.u32;
          const uint32_t r4In = ctx.r4.u32;
          ctx.r1.u32 = r1In - 256u;
          ctx.r4.u32 = h;
          sub_821CB2A0(ctx, base);
          ctx.r1.u32 = r1In;
          ctx.r4.u32 = r4In;
          uint32_t entry0 = 0xFFFFFFFFu;
          (void)mem.ReadU32BE(slot + 0, &entry0);
          if (n <= 24 || (n % 200) == 0)
            MCLA_LOG_WARN("BE8D8-CLOSE #{} h={} slot={:08X} entry0_after={:08X}",
                          n, h, slot, entry0);
          const uint32_t st = MakeMemoryStream(kMemDeviceObj, dst, ssize);
          MCLA_LOG_WARN("BE8D8-HOST #{} obj={:08X} h={} buf={:08X} size={} "
                        "dst={:08X} stream={:08X}",
                        n, obj, h, sbuf, ssize, dst, st);
          ctx.r3.u32 = st;
          return;
        }
        MCLA_LOG_WARN("BE8D8-HOST #{} copy FAILED buf={:08X} size={}", n, sbuf,
                      ssize);
      } else {
        MCLA_LOG_WARN("BE8D8-HOST #{} alloc FAILED size={} (guest heap)",
                      n, ssize);
      }
    }
  }

if (!MclaMemNative() && dev != 0 && dev != 0xCDCDCDCDu && dev != kMemDeviceObj &&
      dev != 0x7E780000u && h < 16u) {
    uint32_t tocEntry = 0;
    (void)mem.ReadU32BE(dev + 40u + h * 68u, &tocEntry);
    MclaServedBody body{};
    if (MclaFindServedBody(dev, h, 0, tocEntry, 0, &body) && body.buf &&
        body.size) {
      const uint32_t ssize = body.size;
      const uint32_t dst = mem.Alloc(ssize, 16);
      if (dst != 0) {
        uint8_t tmp[512];
        uint32_t done = 0;
        bool ok = true;
        while (done < ssize) {
          const uint32_t chunk =
              (ssize - done > sizeof(tmp)) ? sizeof(tmp) : ssize - done;
          if (!mem.ReadBytes(body.buf + done, tmp, chunk) ||
              !mem.WriteBytes(dst + done, tmp, chunk)) {
            ok = false;
            break;
          }
          done += chunk;
        }
        if (ok) {

          if (lr == 0x821C025Cu || lr == 0x821C0500u || lr == 0x82191070u ||
              lr == 0x82177054u) {
            const uint32_t r1In = ctx.r1.u32;
            ctx.r1.u32 = r1In - 256u;
            ctx.r3.u32 = obj;
            sub_821BE610(ctx, base);
            ctx.r1.u32 = r1In;
            static std::atomic<uint32_t> s_f928{0};
            const uint32_t cn = s_f928.fetch_add(1) + 1;
            uint32_t w0 = 0xFFFFFFFFu;
            (void)mem.ReadU32BE(obj, &w0);
            if (cn <= 16 || (cn % 200u) == 0u)
              MCLA_LOG_DEBUG("F928-PACK-CLOSE #{} lr={:08X} obj={:08X} h={} w0_after={:08X} path='{}'",
                             cn, lr, obj, h, w0, body.path);
          }
          const uint32_t st = MakeMemoryStream(kMemDeviceObj, dst, ssize);

          char vis[33] = {0};
          unsigned char raw[32] = {0};
          (void)mem.ReadBytes(dst, raw, ssize < 32u ? ssize : 32u);
          for (int k = 0; k < 32; ++k)
            vis[k] = (raw[k] >= 32u && raw[k] < 127u) ? (char)raw[k] : '.';
          MCLA_LOG_WARN("BE8D8-PACK #{} obj={:08X} dev={:08X} vt={:08X} h={} "
                        "tocEntry={:08X} path='{}' sbuf={:08X} size={} "
                        "dst={:08X} stream={:08X} head=[{:08X}] ascii='{}'",
                        n, obj, dev, vt, h, tocEntry, body.path, body.buf,
                        ssize, dst, st, MclaBE(raw), vis);

          static const bool s_f930 = [] { const char* e = std::getenv("MCLA_F930"); return !(e && e[0] == '0'); }();
          if ((lr == 0x82191070u || lr == 0x821C025Cu || (s_f930 && lr == 0x821C0500u)) &&
              st >= 1u && st < kGuestSlotCount) {
            const uint32_t o = mem.Alloc(64, 16);
            if (o != 0) {
              for (uint32_t q = 0; q < 64; q += 4) (void)mem.WriteU32BE(o + q, 0);
              (void)mem.WriteU32BE(o + 0, kMemDeviceObj);
              (void)mem.WriteU32BE(o + 4, st);
              (void)mem.WriteU32BE(o + 8, dst);
              (void)mem.WriteU32BE(o + 28, ssize);
              (void)mem.WriteU32BE(o + 32, ssize);
              ctx.r3.u32 = o;
              return;
            }
          }
          ctx.r3.u32 = st;
          return;
        }
        MCLA_LOG_WARN("BE8D8-PACK #{} copy FAILED path='{}' buf={:08X} size={}",
                      n, body.path, body.buf, ssize);
      } else {
        MCLA_LOG_WARN("BE8D8-PACK #{} alloc FAILED size={} path='{}'", n,
                      ssize, body.path);
      }
    } else if (tocEntry != 0 && tocEntry != 0xCDCDCDCDu && n <= 24) {
      uint32_t tsz = 0;
      (void)mem.ReadU32BE(tocEntry + 4, &tsz);
      MCLA_LOG_WARN("BE8D8-PACK-MISS #{} dev={:08X} h={} tocEntry={:08X} "
                    "toc+4={:08X} (no served body)",
                    n, dev, h, tocEntry, tsz);
    }
  }

  if (lr == 0x8218C804u) {
    static std::atomic<uint32_t> s_rageSz{0};
    uint32_t sz56 = 0, toc = 0, toc4 = 0, f8 = 0, f24 = 0, f28 = 0, f32 = 0;
    if (vt)
      (void)mem.ReadU32BE(vt + 56, &sz56);
    if (dev && h < 64u) {
      (void)mem.ReadU32BE(dev + 40u + h * 68u, &toc);
      if (toc && toc != 0xCDCDCDCDu)
        (void)mem.ReadU32BE(toc + 4, &toc4);
    }
    const bool doomed = (h == 0u) || (h >= 16u) || (toc == 0u) ||
                        (toc == 0xCDCDCDCDu) || (toc4 == 0xFFFFFFFFu);
    if (doomed || obj != 0x82860C68u) {
      const uint32_t k = s_rageSz.fetch_add(1) + 1;
      if (k <= 40) {
        (void)mem.ReadU32BE(obj + 8, &f8);
        (void)mem.ReadU32BE(obj + 24, &f24);
        (void)mem.ReadU32BE(obj + 28, &f28);
        (void)mem.ReadU32BE(obj + 32, &f32);
        MCLA_LOG_WARN("BE8D8-RAGESZ #{} n={} obj={:08X} dev={:08X} vt={:08X} "
                      "h={} getSz={:08X} slot={:08X} toc={:08X} toc+4={:08X} "
                      "obj+8={:08X} +24={} +28={} +32={} doomed={}",
                      k, n, obj, dev, vt, h, sz56, dev + 40u + h * 68u, toc,
                      toc4, f8, f24, f28, f32, doomed ? 1 : 0);
      }
    }
  }

  static const bool s_f930b = [] { const char* e = std::getenv("MCLA_F930"); return !(e && e[0] == '0'); }();
  if (lr == 0x82191070u || lr == 0x821C025Cu || (s_f930b && lr == 0x821C0500u)) {
    s_reopenWantsObject = true;
    __imp__sub_821BE8D8(ctx, base);
    s_reopenWantsObject = false;
    return;
  }
  __imp__sub_821BE8D8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BE610);
static std::atomic<uint32_t> s_hBE610{0};
extern "C" void __imp__sub_821BE610(PPCContext &, uint8_t *); PPC_FUNC(sub_821BE610) { if (MclaPureVa(0x821BE610u)) { MclaPureCall(0x821BE610u, __imp__sub_821BE610, ctx, base); return; }
  const uint32_t n = s_hBE610.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t dev = 0, h = 0;
  if (obj != 0 && obj != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(obj + 0, &dev);
    (void)mem.ReadU32BE(obj + 4, &h);
  }

  if (dev == 0) {
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("BE610-SKIP #{} obj={:08X} (null device)", n, obj);
    ctx.r3.u32 = 0;
    return;
  }
  if (n <= 24 || (n % 200) == 0 || h == 0x7E780000u)
    MCLA_LOG_WARN("BE610 #{} obj={:08X} dev={:08X} h={:08X}", n, obj, dev, h);
  __imp__sub_821BE610(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_825EDDA8);
static std::atomic<uint32_t> s_h825EDDA8{0};
extern "C" void __imp__sub_825EDDA8(PPCContext &, uint8_t *); PPC_FUNC(sub_825EDDA8) { if (MclaNoHostServe(32)) { __imp__sub_825EDDA8(ctx, base); return; }
  const uint32_t n = s_h825EDDA8.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  uint32_t moviePtr = 0;
  if (obj != 0 && obj != 0xCDCDCDCDu) {
    (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(obj + 128, &moviePtr);
  }
  if (n <= 5 || (n % 500) == 0)
    MCLA_LOG_WARN("NULLMOVIE-CALL #{} obj={:08X} moviePtr={:08X}", n, obj, moviePtr);
  if (static const bool s_io = std::getenv("MCLA_IOTRACE") != nullptr; s_io && (obj == 0xA1F44040u || obj == 0xA210FCB0u || obj == 0xA20D19E0u)) {
    auto &mm = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t nm = ctx.r4.u32; std::string t; char ch;
    for (int i = 0; i < 48 && nm >= 0x1000 && mm.IsValid(nm + i, 1) && mm.ReadBytes(nm + i, &ch, 1) && ch >= 32 && ch < 127; ++i) t += ch;
    MCLA_LOG_ERROR("IOTRACE getvar obj={:08X} name='{}' lr={:08X} tid={}", obj, t, static_cast<uint32_t>(ctx.lr), GetCurrentThreadId());
  }
  if (moviePtr == 0) {
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("NULLMOVIE-BRANCH #{} obj={:08X} moviePtr=0", n, obj);
  }
  __imp__sub_825EDDA8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BDD28);
static std::atomic<uint32_t> s_hBDD28{0};
extern "C" void __imp__sub_821BDD28(PPCContext &, uint8_t *); PPC_FUNC(sub_821BDD28) { if (MclaPureVa(0x821BDD28u)) { MclaPureCall(0x821BDD28u, __imp__sub_821BDD28, ctx, base); return; }
  const uint32_t n = s_hBDD28.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t dev = 0, h = 0;
  if (obj != 0 && obj != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(obj + 0, &dev);
    (void)mem.ReadU32BE(obj + 4, &h);
  }
  if (dev == 0) {
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("BDD28-SKIP #{} obj={:08X} (null device)", n, obj);
    ctx.r3.u32 = 0xFFFFFFFFu;
    return;
  }
  if (n <= 24 || (n % 200) == 0 || h == 0x7E780000u)
    MCLA_LOG_WARN("BDD28 #{} obj={:08X} dev={:08X} h={:08X}", n, obj, dev, h);
  __imp__sub_821BDD28(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BE0C8);
static std::atomic<uint32_t> s_hBE0C8{0};
extern "C" void __imp__sub_821BE0C8(PPCContext &, uint8_t *); PPC_FUNC(sub_821BE0C8) { if (MclaPureVa(0x821BE0C8u)) { MclaPureCall(0x821BE0C8u, __imp__sub_821BE0C8, ctx, base); return; }
  const uint32_t n = s_hBE0C8.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  EnsureMemoryDeviceVtable();
  uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32;
  uint32_t w3 = 0, w4 = 0, slot4 = 0;
  if (r3) (void)mem.ReadU32BE(r3, &w3);
  if (r4) (void)mem.ReadU32BE(r4, &w4);
  if (w4 == kMemVtable)
    (void)mem.ReadU32BE(w4 + 4, &slot4);
  char pth[kGuestPathBuf] = {0};

  const uint32_t pathG = (r4 == kMemDeviceObj || w4 == kMemVtable || w4 == 0x82012914u) ? r3 : r4;
  if (pathG != 0 && pathG != 0xCDCDCDCDu)

    MclaReadGuestPath(pth, sizeof(pth), pathG);
  MclaSanitizePath(pth, sizeof(pth));

  if (pth[0] == 0 && pathG != 0 && pathG != 0xFFFFFFFFu) {
    uint32_t buf = 0, size = 0;
    if (!EmbeddedListLookup("fxl_final/rage_im.fxc", &buf, &size)) {
      buf = 0x827D2DD0u;
      size = 5258u;
    }
    char fix[128] = {0};
    std::snprintf(fix, sizeof(fix), "memory:$%08X,%u,0:fxl_final/rage_im.fxc",
                  buf, size);
    mem.WriteBytes(pathG, fix, static_cast<uint32_t>(std::strlen(fix) + 1));
    MCLA_LOG_WARN("BE0C8-FIX #{} wrote '{}' @{:08X}", n, fix, pathG);
    std::strncpy(pth, fix, sizeof(pth) - 1);
  }
  if (pth[0] == 0) {
    MCLA_LOG_WARN("BE0C8-SKIP #{} r3={:08X} r4={:08X} empty path lr={:08X}",
                  n, r3, r4, static_cast<uint32_t>(ctx.lr));
    ctx.r3.u32 = 0;
    return;
  }
  MCLA_LOG_WARN("BE0C8 #{} r3={:08X}[{:08X}] r4={:08X}[{:08X}] vt+4={:08X} "
                "pth='{}' r5={} lr={:08X}",
                n, r3, w3, r4, w4, slot4, pth, r5,
                static_cast<uint32_t>(ctx.lr));

  {
    uint32_t tb = 0, ts = 0;
    static std::atomic<uint32_t> s_rb{0};
    if (ParseMemoryDollar(pth, &tb, &ts) && tb != 0 && s_rb.fetch_add(1) < 40) {
      uint8_t b[48] = {};
      const uint32_t k = ts < 48 ? ts : 48;
      (void)mem.ReadBytes(tb, b, k);
      std::string hex, asc;
      for (uint32_t i = 0; i < k; ++i) {
        hex += fmt::format("{:02X}", b[i]);
        asc += (b[i] >= 32 && b[i] < 127) ? static_cast<char>(b[i]) : '.';
      }
      MCLA_LOG_WARN("TEMP-READBYTES buf={:08X} size={} hex={} asc='{}' lr={:08X}",
                    tb, ts, hex, asc, static_cast<uint32_t>(ctx.lr));
    }
  }

  uint32_t mb = 0, ms = 0;

  static const bool s_memNative = [] {
    const char *e = std::getenv("MCLA_MEMSTREAM_NATIVE");
    return !(e && e[0] == '0');
  }();
  if (!s_memNative && ParseMemoryDollar(pth, &mb, &ms) && mb != 0) {

    {
      auto &memB = mcla::kernel::GuestMemoryHeap::Instance();
      unsigned char hb[32] = {0};
      const uint32_t want = (ms < 32u) ? ms : 32u;
      const bool got = want != 0 && mb != 0xCDCDCDCDu &&
                       memB.ReadBytes(mb, hb, want);
      char hex[65] = {0};
      char vis[33] = {0};
      if (got) {
        for (uint32_t i = 0; i < want; ++i) {
          std::snprintf(hex + i * 2, 3, "%02X", hb[i]);
          vis[i] = (hb[i] >= 32 && hb[i] < 127) ? (char)hb[i] : '.';
        }
      }
      if (n <= 80 || (n % 100) == 0)
        MCLA_LOG_WARN("F457-MEMBLK #{} buf={:08X} size={} read={} pth='{}' "
                      "head={} vis='{}' lr={:08X}",
                      n, mb, ms, got ? 1 : 0, pth, hex, vis,
                      static_cast<uint32_t>(ctx.lr));
    }
    const uint32_t st = MakeMemoryStream(kMemDeviceObj, mb, ms);
    MCLA_LOG_WARN("BE0C8-RET stream={:08X} buf={:08X} size={}", st, mb, ms);

    if (s_reopenWantsObject && st >= 1u && st < kGuestSlotCount) {
      s_reopenWantsObject = false;
      static uint32_t s_objPool = 0;
      if (s_objPool == 0)
        s_objPool = mem.Alloc(kGuestSlotCount * 64, 16);
      const uint32_t o = s_objPool != 0 ? s_objPool + st * 64u : 0;
      if (o != 0) {
        for (uint32_t q = 0; q < 64; q += 4)
          (void)mem.WriteU32BE(o + q, 0);
        (void)mem.WriteU32BE(o + 0, kMemDeviceObj);
        (void)mem.WriteU32BE(o + 4, st);
        (void)mem.WriteU32BE(o + 8, mb);
        (void)mem.WriteU32BE(o + 28, ms);
        (void)mem.WriteU32BE(o + 32, ms);
        MCLA_LOG_WARN("BE0C8-OBJ #{} obj={:08X} dev={:08X} h={} buf={:08X} "
                      "size={} lr={:08X}",
                      n, o, kMemDeviceObj, st, mb, ms,
                      static_cast<uint32_t>(ctx.lr));
        ctx.r3.u32 = o;
        return;
      }
      MCLA_LOG_WARN("BE0C8-OBJ-FAIL #{} pool=0, returning index {}", n, st);
    }
    ctx.r3.u32 = st;
    return;
  }
    __imp__sub_821BE0C8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821A5CC0);

PPC_FUNC(sub_821A5CC0) {
  FN_FIRE("gpu_device:sub_821A5CC0");
  ctx.r3.u32 = 0;
}

PPC_FUNC_IMPL(__imp__sub_821D3070);
static std::atomic<uint32_t> s_hD3070{0};
extern "C" void __imp__sub_821D3070(PPCContext &, uint8_t *); PPC_FUNC(sub_821D3070) { if (MclaPureVa(0x821D3070u)) { MclaPureCall(0x821D3070u, __imp__sub_821D3070, ctx, base); return; }
  const uint32_t n = s_hD3070.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = ctx.r3.u32;
  uint32_t field8 = 0;
  if (obj != 0 && obj != 0xCDCDCDCDu)
    (void)mem.ReadU32BE(obj + 8, &field8);

  const bool fromMagic = (ctx.r4.u32 & 0x8000u) != 0 &&
                         (ctx.lr == 0x8218C89Cu ||
                          static_cast<uint32_t>(ctx.lr) == 0x8218C89Cu);

  if (obj == 0 || obj == 0xCDCDCDCDu || field8 == 0 || field8 == 0xCDCDCDCDu) {
    if (n <= 16 || fromMagic)
      MCLA_LOG_WARN("D3070-SKIP #{} obj={:08X} +8={:08X} r4={:08X} lr={:08X}",
                    n, obj, field8, ctx.r4.u32,
                    static_cast<uint32_t>(ctx.lr));
    ctx.r3.u32 = 0;
    return;
  }
  if (fromMagic && n <= 16)
    MCLA_LOG_WARN("D3070-RUN #{} obj={:08X} +8={:08X} r4={:08X} lr={:08X}",
                  n, obj, field8, ctx.r4.u32, static_cast<uint32_t>(ctx.lr));
  __imp__sub_821D3070(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821C08F8);
extern "C" void __imp__sub_821C08F8(PPCContext &, uint8_t *); PPC_FUNC(sub_821C08F8) { if (MclaPureVa(0x821C08F8u)) { MclaPureCall(0x821C08F8u, __imp__sub_821C08F8, ctx, base); return; }
  static std::atomic<uint64_t> s_396in{0};
  static std::atomic<uint64_t> s_396out{0};
  const uint64_t k = s_396in.fetch_add(1) + 1;
  const uint32_t self = ctx.r3.u32;
  const uint32_t size = ctx.r4.u32;
  const uint32_t align = ctx.r5.u32;
  const uint32_t ptype = ctx.r6.u32;

  if (k <= 64 || (k % 64) == 0)
    MCLA_LOG_WARN("F396-ALLOC-ENTER #{} self={:08X} size={} align={} lr={:08X} sp={:08X} "
                  "tid={}",
                  k, self, size, align, static_cast<uint32_t>(ctx.lr), ctx.r1.u32,
                  GetCurrentThreadId());
  __imp__sub_821C08F8(ctx, base);
  if (ctx.r3.u32 == 0) {
    static std::atomic<uint32_t> s_null{0};
    const uint32_t q = s_null.fetch_add(1) + 1;
    {
      auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
      uint32_t pool = 0, vt = 0, fn = 0, w[8] = {};
      (void)gm.ReadU32BE(self + 4u * (ptype + 1u), &pool); (void)gm.ReadU32BE(pool, &vt); (void)gm.ReadU32BE(vt + 8u, &fn);
      for (int i = 0; i < 8; ++i) (void)gm.ReadU32BE(pool + 4u * i, &w[i]);
      if (q <= 24 || (q % 200) == 0)
        MCLA_LOG_ERROR("ALLOC-NULL #{} self={:08X} size={} align={} type={} lr={:08X} pool={:08X} vt={:08X} fn={:08X} pool_w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]", q, self, size, align, ptype,
                       static_cast<uint32_t>(ctx.lr), pool, vt, fn, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
  }
  const uint64_t o = s_396out.fetch_add(1) + 1;
  if (o <= 64 || (o % 64) == 0)
    MCLA_LOG_WARN("F396-ALLOC-EXIT #{} (enters={}) self={:08X} size={} ret={:08X} tid={}", o, k,
                  self, size, ctx.r3.u32, GetCurrentThreadId());
}

static void CaptureWave3BlurState(uint32_t rec)
{
    if (rec == 0 || !mcla::cvar::CVarSystem::Instance().GetBool("mcla_motion_blur")) return;
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t tint = 0, desat = 0;
    if (!mem.ReadU32BE(rec + 3400u, &tint) || !mem.ReadU32BE(rec + 3404u, &desat)) return;
    if (tint == 0 && desat == 0) return;
    g_wave3_blurObj = rec;
    g_wave3_savedTintFade = tint;
    g_wave3_savedDesatScale = desat;
}

PPC_FUNC_IMPL(__imp__sub_8260C8E0);
extern "C" void __imp__sub_8260C8E0(PPCContext &, uint8_t *); PPC_FUNC(sub_8260C8E0) { if (MclaNoHostServe(32)) { __imp__sub_8260C8E0(ctx, base); CaptureWave3BlurState(ctx.r3.u32); return; }
  static std::atomic<uint64_t> s_407{0};
  const uint64_t k = s_407.fetch_add(1) + 1;
  const uint32_t r31 = ctx.r3.u32;
  if (k <= 16 || (k % 256) == 0)
    MCLA_LOG_WARN("F407-RECBUILD-ENTER #{} r3={:08X} r4={:08X} r5={:08X} lr={:08X} tid={}", k,
                  ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, static_cast<uint32_t>(ctx.lr),
                  GetCurrentThreadId());
  __imp__sub_8260C8E0(ctx, base);
  CaptureWave3BlurState(r31);
  const uint64_t o = k;
  if (o <= 16 || (o % 256) == 0)
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t f1532 = 0, f1536 = 0, f1540 = 0, f8 = 0;
    (void)mem.ReadU32BE(r31 + 1532u, &f1532);
    (void)mem.ReadU32BE(r31 + 1536u, &f1536);
    (void)mem.ReadU32BE(r31 + 1540u, &f1540);
    (void)mem.ReadU32BE(r31 + 8u, &f8);
    MCLA_LOG_WARN("F407-RECBUILD-EXIT #{} rec={:08X} +1532={:08X} +1536={:08X} +1540={} "
                  "e0={:08X} tid={}",
                  o, r31, f1532, f1536, f1540, f8, GetCurrentThreadId());
  }
}

PPC_FUNC_IMPL(__imp__sub_821CFF40);
extern "C" void __imp__sub_821CFF40(PPCContext &, uint8_t *); PPC_FUNC(sub_821CFF40) { if (MclaPureVa(0x821CFF40u)) { MclaPureCall(0x821CFF40u, __imp__sub_821CFF40, ctx, base); return; }
  static std::atomic<uint64_t> s_442{0};
  static std::atomic<uint64_t> s_442hits{0};
  const uint64_t k = s_442.fetch_add(1) + 1;
  const uint32_t it = ctx.r3.u32;
  const uint32_t namePtr = ctx.r4.u32;
  const uint32_t arg5 = ctx.r5.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  char nm[40] = {0};
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (namePtr != 0u && namePtr != 0xCDCDCDCDu)
    (void)mem.ReadBytes(namePtr, nm, sizeof(nm) - 1);
  for (char &ch : nm) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc < 32u || uc > 126u)
      ch = uc == 0u ? ch : ' ';
  }

  uint32_t i0 = 0, vt = 0, meth = 0;
  (void)mem.ReadU32BE(it + 0, &i0);
  if (i0 != 0u && i0 != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(i0 + 0, &vt);
    (void)mem.ReadU32BE(i0 + 8, &meth);
  }

  uint32_t inner = 0, ipos = 0, ilen = 0, idat = 0, mode = 0;
  (void)mem.ReadU32BE(it + 16, &mode);
  (void)mem.ReadU32BE(it + 12, &inner);
  if (inner != 0u && inner != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(inner + 8, &idat);
    (void)mem.ReadU32BE(inner + 24, &ipos);
    (void)mem.ReadU32BE(inner + 28, &ilen);
  }

  char txt[33] = {0}, txt0[33] = {0};
  if (idat != 0u && idat != 0xCDCDCDCDu) {
    (void)mem.ReadBytes(idat + ipos, txt, sizeof(txt) - 1);
    (void)mem.ReadBytes(idat, txt0, sizeof(txt0) - 1);
  }
  for (char &ch : txt) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc == 0u)
      break;
    if (uc < 32u || uc > 126u)
      ch = '.';
  }
  for (char &ch : txt0) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc == 0u)
      break;
    if (uc < 32u || uc > 126u)
      ch = '.';
  }

  {
    uint32_t sdev = 0, shdl = 0;
    (void)mem.ReadU32BE(inner + 0, &sdev);
    (void)mem.ReadU32BE(inner + 4, &shdl);
    char idsv[8][25] = {{0}};
    uint32_t idw[8] = {0};
    for (int i = 0; i < 8; ++i) {
      (void)mem.ReadU32BE(inner + 0x30u + i * 4u, &idw[i]);
      const uint32_t p = idw[i];
      if (p >= 0x1000u && p != 0xCDCDCDCDu && p != 0xFFFFFFFFu) {
        unsigned char raw[24] = {0};
        if (mem.ReadBytes(p, raw, 24)) {
          bool printable = raw[0] >= 0x20 && raw[0] < 0x7F;
          for (int j = 0; j < 24 && printable; ++j)
            if (raw[j] == 0)
              printable = j > 3;
          if (printable) {
            for (int j = 0; j < 24; ++j) {
              if (raw[j] == 0)
                break;
              idsv[i][j] = (raw[j] >= 32 && raw[j] < 127) ? (char)raw[j] : '.';
            }
          }
        }
      }
    }
    if (k <= 40)
      MCLA_LOG_WARN(
          "F456-STREAMID #{} name='{}' inner={:08X} dev={:08X} handle={:08X} base={:08X} "
          "pos={} len={} w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] "
          "s0='{}' s1='{}' s2='{}' s3='{}' lr={:08X}",
          k, nm, inner, sdev, shdl, idat, ipos, ilen, idw[0], idw[1], idw[2], idw[3], idw[4],
          idw[5], idw[6], idw[7], idsv[0], idsv[1], idsv[2], idsv[3], lr);
  }
  __imp__sub_821CFF40(ctx, base);
  const uint32_t res = ctx.r3.u32 & 0xFFu;
  if (res != 0u)
    (void)s_442hits.fetch_add(1);
  if (k <= 200 || (k % 1000) == 0)
    MCLA_LOG_WARN("F442-SECTION #{} it={:08X} mode={} inner={:08X} data={:08X} pos={} len={} "
                  "at='{}' head='{}' name='{}' r5={:08X} ret={:08X} hits={} lr={:08X} tid={}",
                  k, it, mode, inner, idat, ipos, ilen, txt, txt0, nm, arg5, res,
                  s_442hits.load(), lr, GetCurrentThreadId());
}

PPC_FUNC_IMPL(__imp__sub_821BE4F0);
extern "C" void __imp__sub_821BE4F0(PPCContext &, uint8_t *); PPC_FUNC(sub_821BE4F0) { if (MclaPureVa(0x821BE4F0u)) { MclaPureCall(0x821BE4F0u, __imp__sub_821BE4F0, ctx, base); return; }
  static std::atomic<uint64_t> s_447{0};
  static std::atomic<uint64_t> s_447eof{0};
  const uint64_t k = s_447.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  __imp__sub_821BE4F0(ctx, base);
  const int32_t got = static_cast<int32_t>(ctx.r3.s32);
  if (got == -1)
    (void)s_447eof.fetch_add(1);

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t o24 = 0, o28 = 0, inr = 0, i24 = 0, i28 = 0;
  (void)mem.ReadU32BE(obj + 24, &o24);
  (void)mem.ReadU32BE(obj + 28, &o28);
  (void)mem.ReadU32BE(obj + 12, &inr);
  if (inr != 0u && inr != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(inr + 24, &i24);
    (void)mem.ReadU32BE(inr + 28, &i28);
  }

  char head[57] = {0};
  const bool consumed = o24 != 0u && o24 == o28;
  if (consumed) {
    uint32_t base = 0;
    (void)mem.ReadU32BE(obj + 8, &base);
    if (base != 0u && base != 0xCDCDCDCDu)
      (void)mem.ReadBytes(base, head, sizeof(head) - 1);
    for (char &ch : head) {
      const unsigned char uc = static_cast<unsigned char>(ch);
      if (uc == 0u)
        break;
      if (uc < 32u || uc > 126u)
        ch = '.';
    }
  }
  if (k <= 64 || (k % 512) == 0 || (got == -1 && consumed))
    MCLA_LOG_WARN("F447-REFILL #{} obj={:08X} got={:d} byte={:02X} eof={} obj[+24/+28]={}/{} "
                  "inner={:08X} inner[+24/+28]={}/{} buf='{}' lr={:08X} tid={}",
                  k, obj, got, static_cast<unsigned>(ctx.r3.u32 & 0xFFu), s_447eof.load(), o24, o28,
                  inr, i24, i28, head, lr, GetCurrentThreadId());
}

PPC_FUNC_IMPL(__imp__sub_824C6F08);
PPC_FUNC(sub_824C6F08) {
  FN_FIRE("gpu_device:sub_824C6F08");
  static std::atomic<uint64_t> s_438{0};
  const uint64_t k = s_438.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  __imp__sub_824C6F08(ctx, base);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t v0 = 0, v672 = 0, movie = 0;
  (void)mem.ReadU32BE(obj + 0, &v0);
  (void)mem.ReadU32BE(obj + 672, &v672);
  (void)mem.ReadU32BE(obj + 4, &movie);
  if (k <= 16 || (k % 64) == 0)
    MCLA_LOG_WARN("F438-GFXCTOR #{} obj={:08X} vt0={:08X} vt672={:08X} movie={:08X} lr={:08X} "
                  "tid={}",
                  k, obj, v0, v672, movie, lr, GetCurrentThreadId());
}

static constexpr bool kF432SkipZeroCountGrow = true;

PPC_FUNC_IMPL(__imp__sub_82397060);
PPC_FUNC(sub_82397060) {
  FN_FIRE("gpu_device:sub_82397060");
  static std::atomic<uint64_t> s_395in{0};
  static std::atomic<uint64_t> s_395out{0};
  const uint64_t k = s_395in.fetch_add(1) + 1;
  const uint32_t obj = ctx.r3.u32;
  const uint32_t want = ctx.r4.u32;
  if (k <= 24 || (k % 512) == 0)
    MCLA_LOG_WARN("F395-GROW-ENTER #{} obj={:08X} want={:X} lr={:08X} sp={:08X} tid={}", k,
                  obj, want, static_cast<uint32_t>(ctx.lr), ctx.r1.u32,
                  GetCurrentThreadId());

  if (k <= 4)
  {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t w0 = 0, w8 = 0, w16 = 0;
    (void)mem.ReadU32BE(obj + 0, &w0);
    (void)mem.ReadU32BE(obj + 8, &w8);
    (void)mem.ReadU32BE(obj + 16, &w16);
    MCLA_LOG_WARN("F397-OBJ #{} obj={:08X} [+0)={:08X} [+8)={:08X} [+16)={:08X} arena={:08X} "
                  "tid={}",
                  k, obj, w0, w8, w16, mcla::kernel::kUserHeapArenaVa, GetCurrentThreadId());

    uint32_t head = 0;
    (void)mem.ReadU32BE(0x828559E4u, &head);
    for (uint32_t e = head, gi = 0; gi < 16 && e != 0u && e != 0xCDCDCDCDu; ++gi) {
      uint32_t nm = 0, f4 = 0, f8 = 0, nx = 0;
      (void)mem.ReadU32BE(e + 0, &nm);
      (void)mem.ReadU32BE(e + 4, &f4);
      (void)mem.ReadU32BE(e + 8, &f8);
      (void)mem.ReadU32BE(e + 12, &nx);
      MCLA_LOG_WARN("F401-GROUP #{} enter={} entry={:08X} name={:08X} [+4)={:X} [+8)={:X} "
                    "next={:08X}",
                    gi, k, e, nm, f4, f8, nx);
      if (nx == e)
        break;
      e = nx;
    }
  }
  if (kF432SkipZeroCountGrow && want == 0u) {
    MCLA_LOG_WARN("F432-GROW-SKIP #{} obj={:08X} want=0 lr={:08X} sp={:08X} tid={} "
                  "(link loop would run 2^32-1 times)",
                  k, obj, static_cast<uint32_t>(ctx.lr), ctx.r1.u32, GetCurrentThreadId());
    ctx.r3.u64 = obj;
    return;
  }
  __imp__sub_82397060(ctx, base);
  const uint64_t o = s_395out.fetch_add(1) + 1;
  if (o <= 24 || (o % 512) == 0)
    MCLA_LOG_WARN("F395-GROW-EXIT #{} (enters={}) obj={:08X} want={:X} ret={:08X} tid={}", o, k,
                  obj, want, ctx.r3.u32, GetCurrentThreadId());
}

namespace mcla::gpu {
bool T44WipeOverlaps(uint32_t guestAddr, uint32_t len);

int T44WipePrioOf(uint32_t guestAddr, uint32_t len);
}

PPC_FUNC_IMPL(__imp__sub_823DA950);
PPC_FUNC(sub_823DA950) {
  FN_FIRE("gpu_device:sub_823DA950");
  const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
  static const bool s_noNative = [] { const char *e = std::getenv("MCLA_NO_NATIVE_MEMCPY"); return e && e[0] == '1'; }();
  auto rangeFast = [](uint32_t a, uint32_t n, uint8_t bit) {
    if (static_cast<uint64_t>(a) + n > 0x100000000ull) return false;
    for (uint32_t pg = a >> 16, last = (a + n - 1u) >> 16; pg <= last; ++pg)
      if (!(mcla::native::g_fastPage[pg] & bit)) return false;
    return true;
  };
  if (!s_noNative && len != 0u && len < 0x1000000u &&
      (static_cast<uint64_t>(dst) + len <= src || static_cast<uint64_t>(src) + len <= dst) &&
      rangeFast(dst, len, 2u) && rangeFast(src, len, 1u)) {
    std::memcpy(mcla::native::g_fastMemBase + dst, mcla::native::g_fastMemBase + src, len);
    ctx.r3.u64 = dst;
    return;
  }
  __imp__sub_823DA950(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82193AF8);
static std::atomic<uint32_t> s_h93AF8{0};
static std::atomic<uint32_t> s_93AF8soft{0};
PPC_FUNC(sub_82193AF8) {
  FN_FIRE("gpu_device:sub_82193AF8");
  const uint32_t n = s_h93AF8.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t group = ctx.r3.u32;
  const uint32_t nameA = ctx.r4.u32;
  const uint32_t req = ctx.r5.u32 & 0xFFu;
  const uint32_t lrIn = static_cast<uint32_t>(ctx.lr);
  static const bool s_noNullGuard = []() {
    const char *e = std::getenv("MCLA_NO_SHGRP_NULL_GUARD");
    return e && e[0] == '1';
  }();
  if (group == 0 && !s_noNullGuard) {
    static std::atomic<uint32_t> s_nullCount{0};
    const uint32_t k = s_nullCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (k <= 32 || (k % 500) == 0) {
      MCLA_LOG_WARN("SHGRP-NULL #{} group=00000000 nameA={:08X} req={} lr={:08X} -> 0",
                    k, nameA, req, lrIn);
    }
    ctx.r3.u64 = 0;
    return;
  }

  char want[33] = {0};
  {
    unsigned char raw[32] = {0};
    (void)mem.ReadBytes(nameA, raw, 32u);
    int j = 0;
    for (; j < 32 && raw[j]; ++j)
      want[j] = (raw[j] >= 32u && raw[j] < 127u) ? (char)raw[j] : '?';
    want[j] = 0;
  }

  if (n <= 80) {
    uint32_t vt = 0, arr = 0, cntW = 0;
    (void)mem.ReadU32BE(group + 0, &vt);
    (void)mem.ReadU32BE(group + 8, &arr);
    (void)mem.ReadU32BE(group + 12, &cntW);
    const uint32_t nvars = cntW & 0xFFFFu;
    char first[33] = {0}, second[33] = {0};
    uint32_t e0 = 0, e1 = 0, n0 = 0, n1 = 0;
    if (arr && nvars > 0) {
      (void)mem.ReadU32BE(arr + 0, &e0);
      if (e0 && e0 != 0xCDCDCDCDu) {
        (void)mem.ReadU32BE(e0 + 20, &n0);
        if (n0 && n0 != 0xCDCDCDCDu) {
          unsigned char raw[32] = {0};
          (void)mem.ReadBytes(n0, raw, 32u);
          int j = 0;
          for (; j < 32 && raw[j]; ++j)
            first[j] = (raw[j] >= 32u && raw[j] < 127u) ? (char)raw[j] : '?';
          first[j] = 0;
        }
      }
      if (nvars > 1) {
        (void)mem.ReadU32BE(arr + 4, &e1);
        if (e1 && e1 != 0xCDCDCDCDu) {
          (void)mem.ReadU32BE(e1 + 20, &n1);
          if (n1 && n1 != 0xCDCDCDCDu) {
            unsigned char raw[32] = {0};
            (void)mem.ReadBytes(n1, raw, 32u);
            int j = 0;
            for (; j < 32 && raw[j]; ++j)
              second[j] = (raw[j] >= 32u && raw[j] < 127u) ? (char)raw[j] : '?';
            second[j] = 0;
          }
        }
      }
    }
    MCLA_LOG_WARN("SHGRP-VARS #{} group={:08X} vt={:08X} arr={:08X} nvars={} "
                  "req={} want='{}' e0={:08X}/'{}' e1={:08X}/'{}' lr={:08X}",
                  n, group, vt, arr, nvars, req, want, e0, first, e1, second,
                  lrIn);
  }

  if (req != 0) {
    const uint32_t k = s_93AF8soft.fetch_add(1) + 1;
    if (k <= 16 || (k % 200) == 0)
      MCLA_LOG_WARN("F369-SHGRP-SOFT #{} want='{}' group={:08X} req={} -> 0 lr={:08X}", k, want,
                    group, req, lrIn);
    ctx.r5.u64 = 0;
  }
  __imp__sub_82193AF8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_826113A8);
static std::atomic<uint32_t> s_h6113A8{0};
extern "C" void __imp__sub_826113A8(PPCContext &, uint8_t *); PPC_FUNC(sub_826113A8) { if (MclaNoHostServe(32)) { __imp__sub_826113A8(ctx, base); return; }
  const uint32_t n = s_h6113A8.fetch_add(1) + 1;
  const bool show = n <= 24;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t self = ctx.r3.u32;
  const uint32_t nm = ctx.r4.u32;
  const uint32_t a5 = ctx.r5.u32, a6 = ctx.r6.u32;
  const uint32_t lrIn = static_cast<uint32_t>(ctx.lr);
  uint32_t vt = 0, f8 = 0, f12 = 0, mgrCnt = 0, mgrBase = 0, obj = 0;
  char name[49] = {0};
  if (show) {
    (void)mem.ReadU32BE(self + 0, &vt);
    (void)mem.ReadU32BE(self + 8, &f8);
    (void)mem.ReadU32BE(self + 12, &f12);
    (void)mem.ReadU32BE(0x827D7770u + 3072, &mgrBase);
    (void)mem.ReadU32BE(0x827D7770u + 3076, &mgrCnt);
    (void)mem.ReadU32BE(0x8288E054u, &obj);
    unsigned char raw[48] = {0};
    (void)mem.ReadBytes(nm, raw, 48u);
    int j = 0;
    for (; j < 48 && raw[j]; ++j)
      name[j] = (raw[j] >= 32u && raw[j] < 127u) ? (char)raw[j] : '?';
    name[j] = 0;
    MCLA_LOG_WARN("TYPINIT #{} self={:08X} vt={:08X} +8={:08X} +12={:08X} "
                  "name='{}' r5={:08X} r6={:08X} mgr=[{:08X}] cnt={} "
                  "obj@[8288E054]={:08X} lr={:08X}",
                  n, self, vt, f8, f12, name, a5, a6, mgrBase, mgrCnt, obj,
                  lrIn);
  }
  __imp__sub_826113A8(ctx, base);
  if (show) {
    uint32_t post8 = 0;
    (void)mem.ReadU32BE(self + 8, &post8);
    MCLA_LOG_WARN("TYPINIT-RET #{} self={:08X} -> r3={:08X} +8={:08X}", n,
                  self, ctx.r3.u32, post8);
  }
}

PPC_FUNC_IMPL(__imp__sub_821CFE80);
static std::atomic<uint32_t> s_hRealizeCast{0};
extern "C" void __imp__sub_821CFE80(PPCContext &, uint8_t *); PPC_FUNC(sub_821CFE80) { if (MclaPureVa(0x821CFE80u)) { MclaPureCall(0x821CFE80u, __imp__sub_821CFE80, ctx, base); return; }
  const uint32_t lrIn = static_cast<uint32_t>(ctx.lr);
  const bool show = lrIn == 0x82611048u && s_hRealizeCast.fetch_add(1) < 24;
  const uint32_t obj = ctx.r3.u32, ti = ctx.r4.u32, flag = ctx.r5.u32;
  uint32_t vt = 0, w4 = 0;
  if (show) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(obj + 0, &vt);
    (void)mem.ReadU32BE(obj + 4, &w4);
  }
  const uint32_t r1In = ctx.r1.u32;
  __imp__sub_821CFE80(ctx, base);
  if (show) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

    uint32_t strm = 0, b8 = 0, c16 = 0, n24 = 0, mode20 = 0;
    (void)mem.ReadU32BE(obj + 8, &b8);
    (void)mem.ReadU32BE(obj + 12, &strm);
    (void)mem.ReadU32BE(obj + 16, &c16);
    (void)mem.ReadU32BE(obj + 20, &mode20);
    (void)mem.ReadU32BE(obj + 24, &n24);
    uint8_t raw[32] = {0};
    (void)mem.ReadBytes(obj + 32, raw, 32u);
    char asc[33] = {0};
    for (int j = 0; j < 32; ++j)
      asc[j] = (raw[j] >= 32u && raw[j] < 127u) ? (char)raw[j] : '.';
    uint8_t tok[16] = {0};
    (void)mem.ReadBytes(r1In - 560u, tok, 16u);
    char tokAsc[17] = {0};
    for (int j = 0; j < 16 && tok[j]; ++j)
      tokAsc[j] = (tok[j] >= 32u && tok[j] < 127u) ? (char)tok[j] : '.';
    MCLA_LOG_WARN("REALIZE-CAST obj={:08X} vt={:08X} name={:08X} stream={:08X} "
                  "+8={} +20={} cur={:02X} cnt={} key={:08X} flag={} -> r3={:08X} "
                  "(byte={}) buf='{}' hex={:02X} {:02X} {:02X} {:02X} {:02X} "
                  "{:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} | tok='{}'",
                  obj, vt, w4, strm, b8, mode20, c16 & 0xFFu, n24, ti, flag,
                  ctx.r3.u32, ctx.r3.u32 & 0xFFu, asc, raw[0], raw[1], raw[2],
                  raw[3], raw[4], raw[5], raw[6], raw[7], raw[8], raw[9],
                  raw[10], raw[11], tokAsc);

    if (strm && strm != 0xCDCDCDCDu) {
      uint32_t d0 = 0, h4 = 0, bf8 = 0, c24 = 0, e28 = 0, k32 = 0;
      (void)mem.ReadU32BE(strm + 0, &d0);
      (void)mem.ReadU32BE(strm + 4, &h4);
      (void)mem.ReadU32BE(strm + 8, &bf8);
      (void)mem.ReadU32BE(strm + 24, &c24);
      (void)mem.ReadU32BE(strm + 28, &e28);
      (void)mem.ReadU32BE(strm + 32, &k32);
      MCLA_LOG_WARN("REALIZE-WRAP reader={:08X} wrap={:08X} dev={:08X} h={:08X} "
                    "buf={:08X} cur={:08X} end={:08X} cap={:08X} avail={}",
                    obj, strm, d0, h4, bf8, c24, e28, k32,
                    (int32_t)(e28 - c24));
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_821BE568);
static std::atomic<uint32_t> s_hSeekDead{0};
extern "C" void __imp__sub_821BE568(PPCContext &, uint8_t *); PPC_FUNC(sub_821BE568) { if (MclaPureVa(0x821BE568u)) { MclaPureCall(0x821BE568u, __imp__sub_821BE568, ctx, base); return; }
  const uint32_t obj = ctx.r3.u32;
  const uint32_t pos = ctx.r4.u32;
  const uint32_t lrIn = static_cast<uint32_t>(ctx.lr);
  bool dead = false;
  uint32_t dev = 0, h = 0, cur = 0, en = 0, cap = 0;

  if (obj && obj != 0xCDCDCDCDu) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)mem.ReadU32BE(obj + 0, &dev);
    dead = (dev == 0u || dev == 0xCDCDCDCDu || dev == 0xFFFFFFFFu);
    if (dead) {
      (void)mem.ReadU32BE(obj + 4, &h);
      (void)mem.ReadU32BE(obj + 24, &cur);
      (void)mem.ReadU32BE(obj + 28, &en);
      (void)mem.ReadU32BE(obj + 32, &cap);
    }
  } else {
    dead = true;
  }
  if (dead && s_hSeekDead.fetch_add(1) < 24) {
    MCLA_LOG_WARN("SEEK-DEAD obj={:08X} dev={:08X} h={:08X} cur={} end={:08X} "
                  "cap={:08X} seekto={:08X} lr={:08X}",
                  obj, dev, h, cur, en, cap, pos, lrIn);
  }
  __imp__sub_821BE568(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821917A8);
PPC_FUNC(sub_821917A8) {
  FN_FIRE("gpu_device:sub_821917A8");
  static std::atomic<uint32_t> s_sg{0};

  static const bool s_treeProbe = [] { const char *e = std::getenv("MCLA_TREE_PROBE"); return e && e[0] == '1'; }();

  static const bool s_treeDraw = [] { const char *e = std::getenv("MCLA_TREE_DRAW"); return e && e[0] == '1'; }();

  static const bool s_lodLoad = [] { const char *e = std::getenv("MCLA_LOD_LOAD"); return e && e[0] == '1'; }();
  const uint32_t n = s_sg.fetch_add(1) + 1;
  const uint32_t a2 = ctx.r4.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t w[12] = {};
  for (int i = 0; i < 12; ++i) (void)mem.ReadU32BE(a2 + 4u * i, &w[i]);
  __imp__sub_821917A8(ctx, base);
  if (n <= 40 || ctx.r3.u32 == 0)
    MCLA_LOG_WARN("TEMP-SG-LOAD #{} desc={:08X} ret={} cnt={} w=[{:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X} {:08X}]",
                  n, a2, ctx.r3.u32, w[1], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  if (s_treeProbe)
    MCLA_LOG_ERROR("TREE-PROBE desc={:08X} ret={} cnt={} first={:08X}",
                  a2, ctx.r3.u32, w[1], w[0]);
  if (s_treeDraw)
    MCLA_LOG_ERROR("TREE-DRAW desc={:08X} ret={} cnt={} w0={:08X} w1={:08X} w2={:08X} w3={:08X} "
                  "w4={:08X} w5={:08X} w6={:08X} w7={:08X}",
                  a2, ctx.r3.u32, w[1], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  if (s_lodLoad)
    MCLA_LOG_ERROR("LOD-LOAD desc={:08X} ret={} cnt={} NO-MEASURED-LOD-FIELD "
                   "raw w=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                   a2, ctx.r3.u32, w[1], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
                   w[8], w[9], w[10], w[11]);
}

PPC_FUNC_IMPL(__imp__sub_821CB2A0);
static std::atomic<uint32_t> s_hCB2A0{0};
extern "C" void __imp__sub_821CB2A0(PPCContext &, uint8_t *); PPC_FUNC(sub_821CB2A0) { if (MclaPureVa(0x821CB2A0u)) { MclaPureCall(0x821CB2A0u, __imp__sub_821CB2A0, ctx, base); return; }
  const uint32_t n = s_hCB2A0.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t h = ctx.r4.u32;
  uint32_t buf = 0, size = 0, pos = 0, flag = 0;
  if (h < kGuestSlotCount) {
    const uint32_t slot = kGuestSlotTable + h * 16;
    (void)mem.ReadU32BE(slot + 0, &buf);
    (void)mem.ReadU32BE(slot + 4, &size);
    (void)mem.ReadU32BE(slot + 8, &pos);
    (void)mem.ReadU32BE(slot + 12, &flag);
  }
  if (n <= 40 || (n % 500) == 0)
    MCLA_LOG_WARN("SLOT-CLOSE #{} r3={:08X} h={} slot=[buf={:08X},size={},"
                  "pos={},flag={:02X}] lr={:08X}",
                  n, ctx.r3.u32, h, buf, size, pos, flag & 0xFFu,
                  static_cast<uint32_t>(ctx.lr));
  __imp__sub_821CB2A0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821BE250);
static std::atomic<uint32_t> s_hBE250{0};
static std::atomic<uint64_t> s_winRows{0};
static std::atomic<uint64_t> s_winRefills{0};
extern "C" void __imp__sub_821BE250(PPCContext &, uint8_t *); PPC_FUNC(sub_821BE250) { if (MclaPureVa(0x821BE250u)) { MclaPureCall(0x821BE250u, __imp__sub_821BE250, ctx, base); return; }
  const uint32_t n = s_hBE250.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = ctx.r3.u32;
  const uint32_t dst = ctx.r4.u32;
  const uint32_t count = ctx.r5.u32;

  if (n == 1) {
    MCLA_LOG_WARN("T4311-LEN-SELFTEST fire=[{},{},{},{}] (expect [1,1,0,0]) "
                  "- count>=0x10000000 over [FFFFFFFF,10000000,0FFFFFFF,40000], "
                  "predicate positive control",
                  (0xFFFFFFFFu >= 0x10000000u) ? 1 : 0,
                  (0x10000000u >= 0x10000000u) ? 1 : 0,
                  (0x0FFFFFFFu >= 0x10000000u) ? 1 : 0,
                  (0x00040000u >= 0x10000000u) ? 1 : 0);
  }
  if (count >= 0x10000000u) {
    static std::atomic<uint32_t> s_4311g{0};
    const uint32_t k = s_4311g.fetch_add(1) + 1;
    if (k <= 16 || (k % 4096) == 0)
      MCLA_LOG_ERROR("T4311-LEN-GUARD #{} obj={:08X} dst={:08X} count={:08X} "
                     "lr={:08X} sp={:08X} tid={}", k, obj, dst, count,
                     static_cast<uint32_t>(ctx.lr), ctx.r1.u32,
                     GetCurrentThreadId());
  }
  uint32_t dev = 0, h = 0;
  if (obj && obj != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(obj + 0, &dev);
    (void)mem.ReadU32BE(obj + 4, &h);
  }

  if (!MclaMemNative() && dev == kMemDeviceObj && h != 0 && h < kGuestSlotCount) {
    const int64_t served = SlotTableServeRead(h, dst, count);
    if (served > 0) {

      uint32_t ob = 0, oe = 0, op = 0;
      (void)mem.ReadU32BE(obj + 8, &ob);
      (void)mem.ReadU32BE(obj + 28, &oe);
      (void)mem.ReadU32BE(obj + 24, &op);
      if (ob != 0 && oe != 0)
        (void)mem.WriteU32BE(obj + 24, op + static_cast<uint32_t>(served));
    }
    if (served >= 0) {
      if (n <= 24 || (n % 200) == 0)
        MCLA_LOG_WARN("BE250-SLOT #{} obj={:08X} h={} served={} count={}",
                      n, obj, h, served, count);
      ctx.r3.u32 = static_cast<uint32_t>(served);
      return;
    }
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("BE250-SLOT-MISS #{} obj={:08X} h={} count={}", n, obj, h,
                    count);
    ctx.r3.u32 = static_cast<uint32_t>(-1);
    return;
  }
  if (dev == 0 || dev == 0xCDCDCDCDu) {
    const int64_t served =
        MemoryStreamServeRead(obj, dst, count, static_cast<uint32_t>(ctx.lr));
    if (served >= 0) {
      if (n <= 24 || (n % 200) == 0)
        MCLA_LOG_WARN("BE250-MEM #{} obj={:08X} served={} count={} posfield=+24",
                      n, obj, served, count);
      ctx.r3.u32 = static_cast<uint32_t>(served);
      return;
    }
    if (n <= 24 || (n % 200) == 0)
      MCLA_LOG_WARN("BE250-SKIP #{} obj={:08X} dev={:08X}", n, obj, dev);
    ctx.r3.u32 = static_cast<uint32_t>(-1);
    return;
  }

  if (n <= 40 || (n % 200) == 0) {
    uint32_t f8 = 0, f16 = 0, f24 = 0, f28 = 0, f32 = 0;
    (void)mem.ReadU32BE(obj + 8, &f8);
    (void)mem.ReadU32BE(obj + 16, &f16);
    (void)mem.ReadU32BE(obj + 24, &f24);
    (void)mem.ReadU32BE(obj + 28, &f28);
    (void)mem.ReadU32BE(obj + 32, &f32);
    MCLA_LOG_WARN("BE250-GUEST #{} obj={:08X} dev={:08X} h={} dst={:08X} "
                  "count={} +8={:08X} +16={:08X} +24={:08X} +28={:08X} "
                  "+32={:08X} lr={:08X}",
                  n, obj, dev, h, dst, count, f8, f16, f24, f28, f32,
                  static_cast<uint32_t>(ctx.lr));

    {
      constexpr uint32_t kBoundWrapper = 0x82860C18u;
      std::string w, ref;
      for (int k = 0; k < 24; ++k) {
        uint32_t v = 0;
        (void)mem.ReadU32BE(obj + k * 4u, &v);
        w += fmt::format("{:08X} ", v);
      }
      for (int k = 0; k < 24; ++k) {
        uint32_t v = 0;
        (void)mem.ReadU32BE(kBoundWrapper + k * 4u, &v);
        ref += fmt::format("{:08X} ", v);
      }
      MCLA_LOG_WARN("BE250-OBJ #{} obj={:08X} words=[{}] boundWrapper={:08X} "
                    "words=[{}]",
                    n, obj, w, kBoundWrapper, ref);
    }
  }

  uint32_t p28 = 0, gran = 0, wbuf = 0;
  (void)mem.ReadU32BE(obj + 28, &p28);
  (void)mem.ReadU32BE(obj + 32, &gran);
  (void)mem.ReadU32BE(obj + 8, &wbuf);
  const uint32_t lrWin = static_cast<uint32_t>(ctx.lr);
  __imp__sub_821BE250(ctx, base);
  {
    uint32_t q24 = 0, q28 = 0, past[6] = {0, 0, 0, 0, 0, 0};
    (void)mem.ReadU32BE(obj + 24, &q24);
    (void)mem.ReadU32BE(obj + 28, &q28);
    for (int i = 0; i < 6; ++i)
      (void)mem.ReadU32BE(obj + 0x28u + static_cast<uint32_t>(i * 4), &past[i]);
    uint32_t sl0 = 0, sl1 = 0;

    const bool slotIsBinding =
        MclaSlotTableBindingApplies(dev) && h != 0u && h < kGuestSlotCount;
    if (slotIsBinding) {
      (void)mem.ReadU32BE(kGuestSlotTable + h * 16u, &sl0);
      (void)mem.ReadU32BE(kGuestSlotTable + h * 16u + 4u, &sl1);
    }
    char sp[120] = {0};
    if (h < 16u) {
      std::lock_guard<std::mutex> lk(g_slotPathMtx);
      std::snprintf(sp, sizeof(sp), "%s", g_slotPath[h]);
    }
    const bool refilled = q28 != p28;
    const uint64_t wr = s_winRows.fetch_add(1) + 1;
    if ((refilled && s_winRefills.fetch_add(1) < 40) || wr <= 24 ||
        (wr % 500) == 0) {

      uint32_t winW0 = 0, winW4 = 0, absLo = 0, absHi = 0;
      char hexb[24] = {0};
      if (wbuf != 0u && wbuf != 0xCDCDCDDu) {
        (void)mem.ReadU32BE(wbuf, &winW0);
        (void)mem.ReadU32BE(wbuf + 4u, &winW4);
        uint8_t raw[8] = {0};
        if (mem.ReadBytes(wbuf, raw, sizeof(raw)))
          for (int k = 0; k < 8; ++k)
            std::snprintf(hexb + k * 2, 3, "%02X", raw[k]);

        (void)mem.ReadU32BE(obj + 16, &absHi);
        (void)mem.ReadU32BE(obj + 20, &absLo);
      }

      const uint32_t retR3 = ctx.r3.u32;
      const int32_t retSrawi = static_cast<int32_t>(retR3) >> 2;
      const uint32_t w0 = winW0;
      const uint32_t guestR7 =
          ((w0 & 0x000000FFu) << 24) | ((w0 & 0x0000FF00u) << 8) |
          ((w0 & 0x00FF0000u) >> 8) | ((w0 & 0xFF000000u) >> 24);
      MCLA_LOG_WARN(
          "STREAM-WINDOW #{} inner={:08X} dev={:08X} h={} buf={:08X} cur={} "
          "end={} gran={} endBefore={} curAfter={} endAfter={} refilled={} "
          "slot0={:08X} slot1={:08X} "
          "past=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] path='{}' "
          "lr={:08X} tid={} slotIsBinding={} wrapIdx={} "
          "winW0={:08X} winW4={:08X} winAbs={:08X}{:08X} winHex={} "
          "reqCnt={} reqDst={:08X} retR3={:08X} retSrawi={} swapTaken={} "
          "guestR7={:08X} r7IsCmp={}",
          wr, obj, dev, h, wbuf, q24, q28, gran, p28, q24, q28,
          refilled ? 1 : 0, sl0, sl1, past[0], past[1], past[2], past[3],
          past[4], past[5], sp, lrWin, GetCurrentThreadId(),
          slotIsBinding ? 1 : 0, MclaBdf20WrapIndex(obj), winW0, winW4, absHi,
          absLo, hexb, count, dst, retR3, retSrawi,
          retSrawi > 0 ? 1 : 0, guestR7, guestR7 == 0x61786772u ? 1 : 0);
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_821BE710);

static constexpr uint32_t kAoCmpLr = 0x8218C840u;
static constexpr uint32_t kAoCmpSlotOff = 80u;
static constexpr uint32_t kAoCmpOriImm = 0x6772u;
static constexpr uint32_t kAoCmpFatalLr = 0x8218C864u;
static std::atomic<uint64_t> s_aoCmpRows{0};
static std::atomic<uint32_t> s_hBE710{0};
extern "C" void __imp__sub_821BE710(PPCContext &, uint8_t *); PPC_FUNC(sub_821BE710) { if (MclaPureVa(0x821BE710u)) { MclaPureCall(0x821BE710u, __imp__sub_821BE710, ctx, base); return; }
  const uint32_t n = s_hBE710.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = ctx.r3.u32;
  uint32_t dev = 0, h = 0;
  if (obj && obj != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(obj + 0, &dev);
    (void)mem.ReadU32BE(obj + 4, &h);
  }

  if (!MclaMemNative() && dev == kMemDeviceObj && h != 0 && h < kGuestSlotCount) {
    const uint32_t bytes = ctx.r5.u32 * 4u;
    const int64_t served = SlotTableServeRead(h, ctx.r4.u32, bytes, true);
    if (served >= 0) {
      MCLA_LOG_WARN("BE710-SLOT #{} obj={:08X} h={} words={} served={}", n,
                    obj, h, ctx.r5.u32, served);

      if (static_cast<uint32_t>(ctx.lr) == 0x82557B1Cu && ctx.r4.u32 != 0u &&
          ctx.r4.u32 != 0xCDCDCDCDu) {
        uint32_t w[6] = {0};
        for (uint32_t i = 0u; i < 6u; ++i)
          (void)mem.ReadU32BE(ctx.r4.u32 + i * 4u, &w[i]);
        MCLA_LOG_ERROR("C4-SCRHDR slot magic={:08X} "
                       "w=[{:08X},{:08X},{:08X},{:08X},{:08X},{:08X}] "
                       "h={} words={} retR3={:08X} dst={:08X}",
                       w[4], w[0], w[1], w[2], w[3], w[4], w[5], h,
                       ctx.r5.u32, ctx.r3.u32, ctx.r4.u32);
      }
      ctx.r3.u32 = static_cast<uint32_t>(served) / 4u;
      return;
    }
    MCLA_LOG_WARN("BE710-SLOT-MISS #{} obj={:08X} h={} words={}", n, obj, h,
                  ctx.r5.u32);
    ctx.r3.u32 = static_cast<uint32_t>(-1);
    return;
  }
  if (dev == 0 || dev == 0xCDCDCDCDu) {
    auto &mem2 = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t sbuf = 0, ssize = 0;
    if (s_lastMemStream != 0) {
      (void)mem2.ReadU32BE(s_lastMemStream + 4, &sbuf);
      (void)mem2.ReadU32BE(s_lastMemStream + 8, &ssize);
    }

    const bool haveBody = (sbuf != 0 && ssize >= 4 && ctx.r4.u32 != 0);
    MCLA_LOG_WARN("BE710-DEAD #{} obj={:08X} lastStream={:08X} sbuf={:08X} "
                  "ssize={} r4={:08X} outcome={}",
                  n, obj, s_lastMemStream, sbuf, ssize, ctx.r4.u32,
                  haveBody ? "REFUSE-NO-SRC" : "REFUSE-NO-BODY");
    if (haveBody) {

      {
        uint32_t pos = 0, head = 0, atPos = 0, dstNow = 0;
        (void)mem2.ReadU32BE(s_lastMemStream + 24, &pos);
        (void)mem2.ReadU32BE(sbuf, &head);
        (void)mem2.ReadU32BE(sbuf + (pos < ssize ? pos : 0u), &atPos);
        (void)mem2.ReadU32BE(ctx.r4.u32, &dstNow);
        MCLA_LOG_WARN("BE710-MAGIC-CENSUS #{} obj={:08X} stream={:08X} "
                      "sbuf={:08X} ssize={} pos={} head={:08X} [sbuf+pos]={:08X} "
                      "dst={:08X} dstWordNow={:08X} magic={:08X} r5words={}",
                      n, obj, s_lastMemStream, sbuf, ssize, pos, head, atPos,
                      ctx.r4.u32, dstNow, 0x61786772u, ctx.r5.u32);

        static std::atomic<uint32_t> s_bodyDumped{0};
        if (s_bodyDumped.fetch_add(1) < 6u) {
          uint8_t raw[32] = {0};
          char vis[33] = {0};
          if (mem2.ReadBytes(sbuf, raw, sizeof(raw))) {
            for (int k = 0; k < 32; ++k)
              vis[k] = (raw[k] >= 32u && raw[k] < 127u) ? (char)raw[k] : '.';
          }
          std::string hexb;
          for (int k = 0; k < 32; ++k)
            hexb += fmt::format("{:02X}{}", raw[k], (k % 4 == 3) ? " " : "");
          MCLA_LOG_WARN("BE710-BODY #{} sbuf={:08X} size={} bytes=[{}] "
                        "ascii='{}'",
                        n, sbuf, ssize, hexb, vis);
        }
      }

    }
    ctx.r3.u32 = static_cast<uint32_t>(-1);
    return;
  }
  if (n <= 16 || (n % 200) == 0)
    MCLA_LOG_WARN("BE710 #{} obj={:08X} dev={:08X} h={:08X} r5={}", n, obj, dev,
                  h, ctx.r5.u32);

  static std::atomic<uint64_t> s_beswapRows{0};
  const uint32_t inR5 = ctx.r5.u32;
  const uint32_t inR4 = ctx.r4.u32;

  const uint32_t inR1 = ctx.r1.u32;
  const uint32_t lrIn = static_cast<uint32_t>(ctx.lr);
  __imp__sub_821BE710(ctx, base);
  {
    const uint64_t bw = s_beswapRows.fetch_add(1) + 1;
    if (bw <= 128u || (bw % 100u) == 0u) {
      const uint32_t outR3 = ctx.r3.u32;
      uint32_t dstAfter = 0;
      if (inR4 != 0u && inR4 != 0xCDCDCDDu)
        (void)mem.ReadU32BE(inR4, &dstAfter);
      MCLA_LOG_WARN("BESWAP-RET #{} obj={:08X} dev={:08X} h={:08X} "
                    "inR5words={} inBytes={} retR3={:08X} retWords={} "
                    "swapTaken={} dst={:08X} dstAfter={:08X} r7IsCmp={} "
                    "lrIn={:08X}",
                    bw, obj, dev, h, inR5, inR5 * 4u, outR3, outR3,
                    outR3 != 0u ? 1 : 0, inR4, dstAfter,
                    dstAfter == 0x61786772u ? 1 : 0, lrIn);
    }
  }

  if (lrIn == 0x82557B1Cu && inR4 != 0u && inR4 != 0xCDCDCDCDu) {
    uint32_t w[6] = {0};
    for (uint32_t i = 0u; i < 6u; ++i)
      (void)mem.ReadU32BE(inR4 + i * 4u, &w[i]);
    MCLA_LOG_ERROR("C4-SCRHDR chain magic={:08X} "
                   "w=[{:08X},{:08X},{:08X},{:08X},{:08X},{:08X}] "
                   "words={} retR3={:08X} dst={:08X}",
                   w[4], w[0], w[1], w[2], w[3], w[4], w[5], inR5,
                   ctx.r3.u32, inR4);
  }

  if (lrIn == kAoCmpLr) {
    const uint32_t aoSlot = inR1 + kAoCmpSlotOff;
    uint32_t aoR7 = 0;
    (void)mem.ReadU32BE(aoSlot, &aoR7);

    const uint32_t aoR8 = aoR7 | kAoCmpOriImm;
    const uint32_t aoCmpEq = (aoR7 == aoR8) ? 1u : 0u;
    const uint64_t aoN = s_aoCmpRows.fetch_add(1) + 1;
    if (aoN <= 32u || (aoN % 100u) == 0u)
      MCLA_LOG_WARN(
          "WINWR-CMP #{} lrIn={:08X} r3={:08X} r1={:08X} slot={:08X} "
          "r7={:08X} r8={:08X} r7IsR8={} slotEqDst={} dst={:08X} "
          "beqTaken={} fatalLr={:08X}",
          aoN, lrIn, obj, inR1, aoSlot, aoR7, aoR8, aoCmpEq,
          aoSlot == inR4 ? 1 : 0, inR4, aoCmpEq, kAoCmpFatalLr);
  }
}

PPC_FUNC_IMPL(__imp__sub_8218AF68);
static std::atomic<uint32_t> s_hAF68{0};

static bool AtArrayCtorGuard(PPCContext &__restrict ctx, uint32_t n,
                             uint32_t entryBytes) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);

  if (obj == 0 || obj == 0xCDCDCDCDu) {
    MCLA_LOG_WARN("ATARRAY-SKIP #{} null obj lr={:08X}", n, lr);
    return true;
  }

  const uint32_t countRaw = ctx.r4.u32 & 0xFFFFu;
  const uint32_t capRaw = ctx.r5.u32 & 0xFFFFu;

  if (countRaw > 0x8000u || capRaw > 0x8000u || countRaw > capRaw) {
    MCLA_LOG_WARN("ATARRAY-CLAMP #{} obj={:08X} count={:04X} cap={:04X} "
                  "stride={} lr={:08X} (poisoned args, empty array)",
                  n, obj, countRaw, capRaw, entryBytes, lr);
    (void)mem.WriteU16BE(obj + 4, 0);
    (void)mem.WriteU16BE(obj + 6, 0);
    (void)mem.WriteU32BE(obj + 0, 0);
    return true;
  }

  uint32_t tlsTable = 0;
  if (ctx.r13.u32 != 0 && mem.ReadU32BE(ctx.r13.u32, &tlsTable) &&
      tlsTable != 0 && tlsTable != 0xCDCDCDCDu) {
    uint32_t allocator = 0;
    if (mem.ReadU32BE(tlsTable + 12, &allocator) &&
        allocator != 0 && allocator != 0xCDCDCDCDu) {
      uint32_t vtable = 0;
      if (mem.ReadU32BE(allocator, &vtable) &&
          vtable != 0 && vtable != 0xCDCDCDCDu) {
        uint32_t funcPtr = 0;
        if (mem.ReadU32BE(vtable + 8, &funcPtr) &&
            funcPtr != 0 && funcPtr != 0xCDCDCDCDu) {
          return false;
        }
      }
    }

  }

  MCLA_LOG_WARN("ATARRAY-TLSDEAD #{} obj={:08X} count={} cap={} stride={} "
                "lr={:08X}",
                n, obj, countRaw, capRaw, entryBytes, lr);
  (void)mem.WriteU16BE(obj + 4, static_cast<uint16_t>(countRaw));
  (void)mem.WriteU16BE(obj + 6, static_cast<uint16_t>(capRaw));
  uint32_t arrPtr = 0;
  if (capRaw != 0) {
    arrPtr = mem.Alloc(capRaw * entryBytes, 16);
    if (arrPtr == 0) {
      MCLA_LOG_WARN("ATARRAY-ALLOCFAIL #{} cap={} stride={}", n, capRaw,
                    entryBytes);
      (void)mem.WriteU16BE(obj + 4, 0);
      (void)mem.WriteU16BE(obj + 6, 0);
      (void)mem.WriteU32BE(obj + 0, 0);
      return true;
    }
  }
  (void)mem.WriteU32BE(obj + 0, arrPtr);
  if (arrPtr != 0 && countRaw != 0) {

    if (entryBytes == 16) {
      uint8_t zero[16] = {0};
      for (uint32_t i = 0; i < countRaw; ++i)
        (void)mem.WriteBytes(arrPtr + i * 16u, zero, sizeof(zero));
    } else {
      uint8_t zero[32] = {0};
      zero[28] = 0xFF;
      zero[29] = 0xFF;
      zero[30] = 0xFF;
      zero[31] = 0xFF;
      for (uint32_t i = 0; i < countRaw; ++i)
        (void)mem.WriteBytes(arrPtr + i * 32u, zero, sizeof(zero));
    }
  }
  return true;
}

PPC_FUNC(sub_8218AF68) {
  FN_FIRE("gpu_device:sub_8218AF68");
  const uint32_t n = s_hAF68.fetch_add(1) + 1;
  if (AtArrayCtorGuard(ctx, n, 16))
    return;
  __imp__sub_8218AF68(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82189F00);
static std::atomic<uint32_t> s_h89F00{0};
PPC_FUNC(sub_82189F00) {
  FN_FIRE("gpu_device:sub_82189F00");
  const uint32_t n = s_h89F00.fetch_add(1) + 1;
  if (AtArrayCtorGuard(ctx, n, 32))
    return;
  __imp__sub_82189F00(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8218BFF0);
static std::atomic<uint32_t> s_hBFF0{0};
PPC_FUNC(sub_8218BFF0) {
  FN_FIRE("gpu_device:sub_8218BFF0");
  const uint32_t n = s_hBFF0.fetch_add(1) + 1;
  if (AtArrayCtorGuard(ctx, n, 16))
    return;
  __imp__sub_8218BFF0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8218A008);
static std::atomic<uint32_t> s_h8A008{0};
PPC_FUNC(sub_8218A008) {
  FN_FIRE("gpu_device:sub_8218A008");
  const uint32_t n = s_h8A008.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t outStruct = ctx.r3.u32;

  bool chainAlive = false;
  if (ctx.r13.u32 != 0) {
    uint32_t tlsTable = 0;
    if (mem.ReadU32BE(ctx.r13.u32, &tlsTable) &&
        tlsTable != 0 && tlsTable != 0xCDCDCDCDu) {
      uint32_t allocator = 0;
      if (mem.ReadU32BE(tlsTable + 12, &allocator) &&
          allocator != 0 && allocator != 0xCDCDCDCDu) {
        uint32_t vtable = 0;
        if (mem.ReadU32BE(allocator, &vtable) &&
            vtable != 0 && vtable != 0xCDCDCDCDu) {
          uint32_t funcPtr = 0;
          if (mem.ReadU32BE(vtable + 8, &funcPtr) &&
              funcPtr != 0 && funcPtr != 0xCDCDCDCDu) {
            chainAlive = true;
          }
        }
      }
    }
  }
  if (!chainAlive) {
    if (n <= 5 || (n % 200) == 0)
      MCLA_LOG_WARN("TLS-8A008 #{} chain broken, zeroing out={:08X}", n, outStruct);

    (void)mem.WriteU32BE(outStruct + 0, 0u);
    (void)mem.WriteU32BE(outStruct + 4, 0u);
    return;
  }
  if (n <= 5 || (n % 200) == 0)
    MCLA_LOG_WARN("TLS-8A008 #{} chain alive, calling original", n);
  __imp__sub_8218A008(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821C91C8);
static constexpr uint32_t kF629TlsInitSlots = 32;
static std::atomic<uint32_t> s_tlsChainInitVa[kF629TlsInitSlots];
static std::atomic<uint32_t> s_tlsChainInitSlot{0};
extern "C" void __imp__sub_821C91C8(PPCContext &, uint8_t *); PPC_FUNC(sub_821C91C8) { if (MclaPureVa(0x821C91C8u)) { MclaPureCall(0x821C91C8u, __imp__sub_821C91C8, ctx, base); return; }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  bool chainAlive = false;
  if (ctx.r13.u32 != 0) {
    uint32_t tlsTable = 0;
    if (mem.ReadU32BE(ctx.r13.u32, &tlsTable) &&
        tlsTable != 0 && tlsTable != 0xCDCDCDCDu) {
      uint32_t allocator = 0;
      if (mem.ReadU32BE(tlsTable + 12, &allocator) &&
          allocator != 0 && allocator != 0xCDCDCDCDu) {
        uint32_t vtable = 0;
        if (mem.ReadU32BE(allocator, &vtable) &&
            vtable != 0 && vtable != 0xCDCDCDCDu) {
          uint32_t funcPtr = 0;
          if (mem.ReadU32BE(vtable + 8, &funcPtr) &&
              funcPtr != 0 && funcPtr != 0xCDCDCDCDu) {
            chainAlive = true;
          }
        }
      }
    }
  }
  if (!chainAlive) {

    bool r13Seen = false;
    if (ctx.r13.u32 != 0) {
      for (uint32_t i = 0; i < kF629TlsInitSlots; ++i) {
        if (s_tlsChainInitVa[i].load(std::memory_order_relaxed) == ctx.r13.u32) {
          r13Seen = true;
          break;
        }
      }
    }
    if (!r13Seen && ctx.r13.u32 != 0) {
      s_tlsChainInitVa[s_tlsChainInitSlot.fetch_add(1) % kF629TlsInitSlots].store(
          ctx.r13.u32, std::memory_order_relaxed);
      MCLA_LOG_WARN("W36e-TLS-INIT first init for r13={:08X}", ctx.r13.u32);

      uint32_t allocatorObj = mem.Alloc(16, 16);
      uint32_t vtable = mem.Alloc(16, 16);
      if (allocatorObj != 0 && vtable != 0) {

        (void)mem.WriteU32BE(vtable + 8, 0x82130528);
        (void)mem.WriteU32BE(allocatorObj + 0, vtable);

        uint32_t tlsTable = 0;
        if (mem.ReadU32BE(ctx.r13.u32, &tlsTable) &&
            tlsTable != 0 && tlsTable != 0xCDCDCDCDu) {
          (void)mem.WriteU32BE(tlsTable + 12, allocatorObj);
        }
      }
    }
  }
  __imp__sub_821C91C8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8242FD00);
PPC_FUNC(sub_8242FD00) {
  FN_FIRE("gpu_device:sub_8242FD00");
  static std::atomic<uint32_t> s_dpcIns{0};
  const uint32_t n = s_dpcIns.fetch_add(1) + 1;
  if (n <= 16 || (n % 500) == 0) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t cpuArr = 0, tlsWord = 0, gbase = 0, cnt = 0, ring = 0;
    (void)mem.ReadU32BE(0x82000864u, &cpuArr);
    (void)mem.ReadU32BE(ctx.r13.u32 + 268u, &tlsWord);

    const uint32_t idx = (tlsWord >> 24) & 0xFFu;
    if (cpuArr != 0) {
      (void)mem.ReadU32BE(cpuArr, &gbase);
      const uint32_t obj = gbase + idx * 80u;
      (void)mem.ReadU32BE(obj + 0x2C74u, &cnt);
      (void)mem.ReadU32BE(obj + 0x2C3Cu, &ring);
      MCLA_LOG_WARN("DPC-INS-CENSUS #{} r3={:08X} r4={:08X} r5={:08X} r13={:08X} "
                    "cpuArr={:08X} idx={} obj={:08X} cnt={} slot0={:08X} lr={:08X}",
                    n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r13.u32, cpuArr, idx,
                    obj, cnt, ring, static_cast<uint32_t>(ctx.lr));
    } else {
      MCLA_LOG_WARN("DPC-INS-CENSUS #{} r3={:08X} r4={:08X} r5={:08X} r13={:08X} "
                    "cpuArr=0 (table ptr null) lr={:08X}",
                    n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r13.u32,
                    static_cast<uint32_t>(ctx.lr));
    }
  }
  __imp__sub_8242FD00(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8242F870);
PPC_FUNC(sub_8242F870) {
  FN_FIRE("gpu_device:sub_8242F870");
  static std::atomic<uint32_t> s_dpcSib{0};
  const uint32_t n = s_dpcSib.fetch_add(1) + 1;
  if (n <= 12) {
    MCLA_LOG_WARN("DPC-SIBLING-CENSUS #{} sub_8242F870 r3={:08X} r4={:08X} "
                  "r5={:08X} r13={:08X} lr={:08X}",
                  n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r13.u32,
                  static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8242F870(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8242FB88);
PPC_FUNC(sub_8242FB88) {
  FN_FIRE("gpu_device:sub_8242FB88");
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t kBootWorkerTlsTable = 0x8F201000;
  uint32_t slot12 = 0;
  if (mem.ReadU32BE(kBootWorkerTlsTable + 12, &slot12)) {
    if (slot12 == 0 || slot12 == 0xCDCDCDCDu) {
      static std::atomic<uint32_t> s_bootWorkerTlsInit{0};
      if (s_bootWorkerTlsInit.fetch_add(1) == 0) {
        MCLA_LOG_WARN("W36e-BOOT-WORKER-TLS-INIT fixing 8F201000 slot12={:08X}", slot12);
        uint32_t allocatorObj = mem.Alloc(16, 16);
        uint32_t vtable = mem.Alloc(16, 16);
        if (allocatorObj != 0 && vtable != 0) {
          (void)mem.WriteU32BE(vtable + 8, 0x82130528);
          (void)mem.WriteU32BE(allocatorObj + 0, vtable);
          (void)mem.WriteU32BE(kBootWorkerTlsTable + 12, allocatorObj);
        }
      }
    }
  }

  auto &mem2 = mcla::kernel::GuestMemoryHeap::Instance();
  bool chainAlive = false;
  if (ctx.r13.u32 != 0) {
    uint32_t tlsTable = 0;
    if (mem2.ReadU32BE(ctx.r13.u32, &tlsTable) &&
        tlsTable != 0 && tlsTable != 0xCDCDCDCDu) {
      uint32_t allocator = 0;
      if (mem2.ReadU32BE(tlsTable + 12, &allocator) &&
          allocator != 0 && allocator != 0xCDCDCDCDu) {
        uint32_t vtable = 0;
        if (mem2.ReadU32BE(allocator, &vtable) &&
            vtable != 0 && vtable != 0xCDCDCDCDu) {
          uint32_t funcPtr = 0;
          if (mem2.ReadU32BE(vtable + 8, &funcPtr) &&
              funcPtr != 0 && funcPtr != 0xCDCDCDCDu) {
            chainAlive = true;
          }
        }
      }
    }
  }
  if (!chainAlive) {
    static std::atomic<uint32_t> s_bootWorkerTlsInit2{0};
    if (s_bootWorkerTlsInit2.fetch_add(1) == 0) {
      MCLA_LOG_WARN("W36e-BOOT-WORKER-TLS-INIT current r13={:08X}", ctx.r13.u32);
      uint32_t allocatorObj = mem2.Alloc(16, 16);
      uint32_t vtable = mem2.Alloc(16, 16);
      if (allocatorObj != 0 && vtable != 0) {
        (void)mem2.WriteU32BE(vtable + 8, 0x82130528);
        (void)mem2.WriteU32BE(allocatorObj + 0, vtable);
        uint32_t tlsTable = 0;
        if (mem2.ReadU32BE(ctx.r13.u32, &tlsTable) &&
            tlsTable != 0 && tlsTable != 0xCDCDCDCDu) {
          (void)mem2.WriteU32BE(tlsTable + 12, allocatorObj);
        }
      }
    }
  }
  __imp__sub_8242FB88(ctx, base);
}

PPC_EXTERN_FUNC(__xtl_alloc);
PPC_EXTERN_FUNC(__xtl_free);
static std::atomic<uint32_t> s_hXtlImport{0};
static void XtlImportCensus(const char *which, uint32_t n, uint32_t a,
                            uint32_t b, uint32_t lr = 0) {
  if (n <= 8 || (n % 500) == 0)
    MCLA_LOG_WARN("XTLIMPORT #{} {} a={:08X} b={:08X} lr={:08X} tid={:08X}", n,
                  which, a, b, lr, (uint32_t)GetCurrentThreadId());
}

static bool XtlScratchAllocatorActive(PPCContext &ctx) {
  uint32_t tls = 0, obj = 0;
  auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
  if (!gm.ReadU32BE(ctx.r13.u32, &tls) || tls == 0 || !gm.ReadU32BE(tls + 28u, &obj)) return false;
  return obj != 0 && obj != 0x82830B18u;
}
PPC_FUNC_IMPL(__imp__sub_82130528);
PPC_FUNC(sub_82130528) {
  FN_FIRE("gpu_device:sub_82130528");
  const uint32_t n = s_hXtlImport.fetch_add(1) + 1;
  XtlImportCensus("alloc", n, ctx.r3.u32, 0, ctx.lr);
  if (XtlScratchAllocatorActive(ctx)) { __imp__sub_82130528(ctx, base); return; }

  ctx.r4.u32 = ctx.r3.u32;
  ctx.r5.u32 = 16;
  ctx.r6.u32 = 0;
  const uint32_t tempSz = ctx.r4.u32, tempLr = static_cast<uint32_t>(ctx.lr);
  __xtl_alloc(ctx, base);
  if (ctx.r3.u32 == 0) { static std::atomic<uint32_t> s_tn{0}; const uint32_t k = s_tn.fetch_add(1) + 1; if (k <= 30 || (k % 5000) == 0) MCLA_LOG_ERROR("TEMP-NEW-NULL #{} of {} size={} lr={:08X}", k, n, tempSz, tempLr); }
}

PPC_FUNC_IMPL(__imp__sub_82130550);
PPC_FUNC(sub_82130550) {
  FN_FIRE("gpu_device:sub_82130550");
  const uint32_t n = s_hXtlImport.fetch_add(1) + 1;

  const uint32_t sz = (ctx.r3.u32 > ctx.r4.u32) ? ctx.r3.u32 : ctx.r4.u32;
  XtlImportCensus("alloc-max", n, ctx.r3.u32, ctx.r4.u32);
  if (XtlScratchAllocatorActive(ctx)) { __imp__sub_82130550(ctx, base); return; }
  ctx.r4.u32 = sz;
  ctx.r5.u32 = 16;
  ctx.r6.u32 = 0;
  __xtl_alloc(ctx, base);
  if (ctx.r3.u32 == 0 && sz != 0)
    MCLA_LOG_WARN("XTLIMPORT alloc-max #{} FAILED size={}", n, sz);
}

PPC_FUNC_IMPL(__imp__sub_821D30E8);
static std::atomic<uint32_t> s_hD30E8{0};
extern "C" void __imp__sub_821D30E8(PPCContext &, uint8_t *); PPC_FUNC(sub_821D30E8) { if (MclaPureVa(0x821D30E8u)) { MclaPureCall(0x821D30E8u, __imp__sub_821D30E8, ctx, base); return; }
  const uint32_t n = s_hD30E8.fetch_add(1) + 1;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  if (obj == 0 || obj == 0xCDCDCDCDu) {
    MCLA_LOG_WARN("D30E8-SKIP #{} null obj lr={:08X}", n, lr);
    return;
  }
  uint32_t blk = 0, size = 0, oldPtr = 0;
  (void)mem.ReadU32BE(obj + 8, &blk);
  (void)mem.ReadU32BE(obj + 4, &size);
  if (blk != 0 && blk != 0xCDCDCDCDu)
    (void)mem.ReadU32BE(blk + 0, &oldPtr);

  const uint32_t rounded = (size + 15u) & ~15u;
  (void)mem.WriteU32BE(obj + 4, rounded);

  uint32_t tlsTable = 0;
  if (ctx.r13.u32 != 0 && mem.ReadU32BE(ctx.r13.u32, &tlsTable) &&
      tlsTable != 0 && tlsTable != 0xCDCDCDCDu) {
    __imp__sub_821D30E8(ctx, base);
    return;
  }

  MCLA_LOG_WARN("D30E8-TLSDEAD #{} obj={:08X} blk={:08X} size={} old={:08X}",
                n, obj, blk, rounded, oldPtr);
  if (blk == 0 || blk == 0xCDCDCDCDu) {

    return;
  }
  const uint32_t newPtr = mem.Alloc(rounded ? rounded : 16u, 16);
  if (newPtr == 0) {
    MCLA_LOG_WARN("D30E8-ALLOCFAIL #{} size={}", n, rounded);
    return;
  }
  if (oldPtr != 0) {

    uint8_t tmp[512];
    uint32_t copied = 0;
    uint32_t oldSize = 0;
    (void)mem.ReadU32BE(blk + 4, &oldSize);
    const uint32_t lim = (oldSize < rounded) ? oldSize : rounded;
    while (copied < lim) {
      const uint32_t chunk = (lim - copied > sizeof(tmp)) ? sizeof(tmp) : lim - copied;
      if (!mem.ReadBytes(oldPtr + copied, tmp, chunk) ||
          !mem.WriteBytes(newPtr + copied, tmp, chunk))
        break;
      copied += chunk;
    }
  }
  (void)mem.WriteU32BE(blk + 0, newPtr);
  (void)mem.WriteU32BE(blk + 4, rounded);

  (void)mem.WriteU32BE(obj + 12, 0);
}

PPC_FUNC_IMPL(__imp__sub_82130588);
PPC_FUNC(sub_82130588) {
  FN_FIRE("gpu_device:sub_82130588");
  const uint32_t n = s_hXtlImport.fetch_add(1) + 1;
  XtlImportCensus("free", n, ctx.r3.u32, 0);
  if (ctx.r3.u32 == 0) return;
  if (XtlScratchAllocatorActive(ctx)) { __imp__sub_82130588(ctx, base); return; }

  ctx.r4.u32 = ctx.r3.u32;
  __xtl_free(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821CC800);
static std::atomic<uint32_t> s_gfiEnq{0};
extern "C" void __imp__sub_821CC800(PPCContext &, uint8_t *); PPC_FUNC(sub_821CC800) { if (MclaPureVa(0x821CC800u)) { MclaPureCall(0x821CC800u, __imp__sub_821CC800, ctx, base); return; }

  const uint32_t en = s_gfiEnq.fetch_add(1) + 1;
  const uint32_t mgr = ctx.r3.u32;
  const uint32_t item = ctx.r4.u32;
  uint32_t ih0=0,ih1=0,ih2=0, widx=0,cnt=0, slotH=0;
  auto &m = mcla::kernel::GuestMemoryHeap::Instance();
  (void)m.ReadU32BE(item, &ih0);
  (void)m.ReadU32BE(item+4, &ih1);
  (void)m.ReadU32BE(item+8, &ih2);
  (void)m.ReadU32BE(mgr+224u, &widx);
  (void)m.ReadU32BE(mgr+232u, &cnt);
  (void)m.ReadU32BE(mgr+240u, &slotH);
  uint32_t slotCnt = 0xFFFFFFFFu;
  if (slotH != 0u && slotH != 0xCDCDCDCDu) {
    KernelObject *ko = LookupIdentityKernelObject(slotH);
    if (ko) {
      Semaphore *sem = SafeDynamicCast<Semaphore>(ko);
      if (sem)
        slotCnt = sem->count.load(std::memory_order_relaxed);
    }
  }
  MCLA_LOG_WARN("FI-ENQ #{} mgr={:08X} item={:08X} triple={{ {:08X},{:08X},{:08X} }} "
                "widx224={} count232={} slotSem={:08X} slotCnt={}",
                en, mgr, item, ih0, ih1, ih2, widx, cnt, slotH, slotCnt);
  __imp__sub_821CC800(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_821CBEB0);
static std::atomic<uint32_t> s_devClose{0};
static std::atomic<bool> s_devCloseFirst{false};
extern "C" void __imp__sub_821CBEB0(PPCContext &, uint8_t *); PPC_FUNC(sub_821CBEB0) { if (MclaPureVa(0x821CBEB0u)) { MclaPureCall(0x821CBEB0u, __imp__sub_821CBEB0, ctx, base); return; }
  const uint32_t n = s_devClose.fetch_add(1) + 1;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  const uint32_t thisPtr = ctx.r3.u32;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t cache = 0, threadH = 0;
  if (thisPtr != 0 && thisPtr != 0xCDCDCDCDu) {
    (void)mem.ReadU32BE(thisPtr + 32u, &cache);
    (void)mem.ReadU32BE(thisPtr + 12u, &threadH);
  }
  if (!s_devCloseFirst.exchange(true))
    MCLA_LOG_WARN("DEVCLOSE-FIRST #1 this={:08X} cache={:08X} threadH={:08X} "
                  "lr={:08X}",
                  thisPtr, cache, threadH, lr);
  if (n <= 40 || (n % 200) == 0) {
    MCLA_LOG_WARN("DEVCLOSE enter #{} this={:08X} cache={:08X} threadH={:08X} "
                  "lr={:08X}",
                  n, thisPtr, cache, threadH, lr);
  }
  __imp__sub_821CBEB0(ctx, base);
  if (n <= 40 || (n % 200) == 0) {
    MCLA_LOG_WARN("DEVCLOSE exit #{} ret={:08X} this={:08X} lr={:08X}", n,
                  ctx.r3.u32, thisPtr, lr);
  }
}

PPC_FUNC_IMPL(__imp__sub_82554788);
static std::atomic<uint32_t> s_scrInitClassCount{0};
extern "C" void __imp__sub_82554788(PPCContext &, uint8_t *); PPC_FUNC(sub_82554788) { if (MclaNoHostServe(32)) { __imp__sub_82554788(ctx, base); return; }
  const uint32_t n = s_scrInitClassCount.fetch_add(1) + 1;
  const uint32_t cap = ctx.r3.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  MCLA_LOG_DEBUG("SCRTHREAD-INITCLASS #{} cap={} lr={:08X}", n, cap, lr);
  __imp__sub_82554788(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82554500);
static std::atomic<uint32_t> s_scrAllocCount{0};
extern "C" void __imp__sub_82554500(PPCContext &, uint8_t *); PPC_FUNC(sub_82554500) { if (MclaNoHostServe(32)) { __imp__sub_82554500(ctx, base); return; }
  const uint32_t n = s_scrAllocCount.fetch_add(1) + 1;
  const uint32_t table = ctx.r3.u32;
  const uint32_t cap = ctx.r4.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  __imp__sub_82554500(ctx, base);

  uint32_t buckets = 0, capAfter = 0, countAfter = 0;
  (void)mem.ReadU32BE(table + 0u, &buckets);
  (void)mem.ReadU32BE(table + 4u, &capAfter);
  (void)mem.ReadU32BE(table + 12u, &countAfter);

  bool zeroed = true;
  uint32_t sample[4] = {0};
  for (uint32_t i = 0; i < 4 && i < capAfter; ++i) {
    (void)mem.ReadU32BE(buckets + i * 8u, &sample[i]);
    if (sample[i] != 0) zeroed = false;
  }
  const char *arena = (buckets >= 0xA0000000u && buckets < 0xC0000000u) ? "physical" : "user-heap";
  MCLA_LOG_DEBUG("SCRTHREAD-ALLOC #{} table={:08X} req_cap={} cap={} count={} buckets={:08X} arena={} zeroed={} [0]={:08X} [1]={:08X} lr={:08X}",
                 n, table, cap, capAfter, countAfter, buckets, arena, zeroed ? "yes" : "NO", sample[0], sample[1], lr);
}

static std::atomic<uint32_t> s_scrCmdCount{0};
static char s_lastCmdName[128] = {0};
PPC_FUNC_IMPL(__imp__sub_82554798);
extern "C" void __imp__sub_82554798(PPCContext &, uint8_t *); PPC_FUNC(sub_82554798) { if (MclaNoHostServe(32)) { __imp__sub_82554798(ctx, base); return; }
  const uint32_t n = s_scrCmdCount.fetch_add(1) + 1;
  const uint32_t namePtr = ctx.r3.u32;
  const uint32_t hnd = ctx.r4.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  char nameBuf[64] = {0};
  if (namePtr != 0) {
    const char *p = static_cast<const char *>(mem.Translate(namePtr));
    if (p) {
      strncpy(nameBuf, p, sizeof(nameBuf) - 1);
    }
  }
  strncpy(s_lastCmdName, nameBuf, sizeof(s_lastCmdName) - 1);

  if (nameBuf[0] == '\0') {
    MCLA_LOG_ERROR("SCRTHREAD-EMPTY #{} r3={:08X} r4={:08X} lr={:08X}", n, namePtr, hnd, lr);
  }
  if (n <= 50 || (n % 200) == 0) {
    MCLA_LOG_DEBUG("SCRTHREAD-CMD #{} name='{}' hnd={:08X} lr={:08X}", n, nameBuf, hnd, lr);
  }

  __imp__sub_82554798(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_825578C8);
static std::atomic<uint32_t> s_scrRegCount{0};
extern "C" void __imp__sub_825578C8(PPCContext &, uint8_t *); PPC_FUNC(sub_825578C8) { if (MclaNoHostServe(32)) { __imp__sub_825578C8(ctx, base); return; }
  const uint32_t rn = s_scrRegCount.fetch_add(1) + 1;
  const uint32_t table = ctx.r3.u32;
  const uint32_t hash = ctx.r4.u32;
  const uint32_t hnd = ctx.r5.u32;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  uint32_t capBefore = 0, countBefore = 0, bucketsBefore = 0, initCap = 0;
  (void)mem.ReadU32BE(table + 0u, &bucketsBefore);
  (void)mem.ReadU32BE(table + 4u, &capBefore);
  (void)mem.ReadU32BE(table + 8u, &initCap);
  (void)mem.ReadU32BE(table + 12u, &countBefore);

  __imp__sub_825578C8(ctx, base);

  uint32_t ret = ctx.r3.u32 & 0xFF;
  if (ret == 0) {
    const char *verdict = "unknown";
    if (capBefore == 0) {
      verdict = "wrong capacity (capacity is 0)";
    } else if (countBefore >= capBefore) {
      verdict = "table is full";
    } else {
      bool foundHash = false;
      if (bucketsBefore != 0) {
        for (uint32_t i = 0; i < capBefore; ++i) {
          uint32_t slotH = 0;
          if (mem.ReadU32BE(bucketsBefore + i * 8u, &slotH) && slotH == hash) {
            foundHash = true;
            break;
          }
        }
      }
      if (foundHash) {
        verdict = "collision from registering twice";
      } else {
        verdict = "table not zeroed or bad slot";
      }
    }

    MCLA_LOG_ERROR("SCRTHREAD-FAIL name='{}' table={:08X} cap={} used={} hash={:08X} lr={:08X}",
                   s_lastCmdName, table, capBefore, countBefore, hash, lr);
    MCLA_LOG_DEBUG("SCRTHREAD-CENSUS sub_82554798_calls={} sub_825578C8_calls={}",
                   s_scrCmdCount.load(), rn);
    MCLA_LOG_DEBUG("SCRTHREAD-DIAG verdict='{}'", verdict);
  } else {

    uint32_t cnt = 0;
    (void)mem.ReadU32BE(table + 12u, &cnt);
    if (rn <= 32 || (rn % 200) == 0) {
      MCLA_LOG_DEBUG("C1-REG #{} table={:08X} hash={:08X} hnd={:08X} count={} lr={:08X}",
                     rn, table, hash, hnd, cnt, lr);
    }

    if (table == 0x82811134u) {
      MCLA_LOG_DEBUG("C2-SCRIPTREG #{} hash={:08X} hnd={:08X} count={} lr={:08X}",
                     rn, hash, hnd, cnt, lr);
    }
  }
}

PPC_FUNC_IMPL(__imp__sub_82574FF8);
extern "C" void __imp__sub_82574FF8(PPCContext &, uint8_t *); PPC_FUNC(sub_82574FF8) { if (MclaNoHostServe(32)) { __imp__sub_82574FF8(ctx, base); return; }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t a1 = ctx.r3.u32;
  const uint32_t a2 = ctx.r4.u32;
  uint8_t flag = 0;
  uint32_t p1 = 0;
  uint32_t p2 = 0;
  bool skip = (a2 == 0xFFFFFFF0u) || !mem.IsValid(a1, 101) || !mem.IsValid(a2, 80) ||
              !mem.ReadU8(a1 + 100, &flag) || !mem.ReadU32BE(a2 + 4, &p1) ||
              !mem.IsValid(p1, 16) || !mem.ReadU32BE(p1 + 12, &p2) ||
              !mem.IsValid(p2, flag == 0 ? 64u : 48u);
  if (skip) {
    static std::atomic<uint32_t> s_bvhSkipN{0};
    const uint32_t k = s_bvhSkipN.fetch_add(1) + 1;
    if (k <= 20 || (k % 10000) == 0) {
      MCLA_LOG_WARN("BVH-NODE-SKIP #{} a1={:08X} a2={:08X} flag={} p1={:08X} p2={:08X} a3={:08X} lr={:08X}",
                    k, a1, a2, flag, p1, p2, ctx.r5.u32, static_cast<uint32_t>(ctx.lr));
    }
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_82574FF8(ctx, base);
}
