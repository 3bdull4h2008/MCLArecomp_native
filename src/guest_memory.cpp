#include "guest_memory.h"
#include "kernel/heap_arena.h"
#include "logging.h"
#include <atomic>
#include <intrin.h>
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace mcla::gpu {
void PageWatchOnWrite(uint32_t guestAddr, uint32_t value);
void PageWatchOnRead(uint32_t guestAddr, uint32_t value);

void HeapInstanceStoreReport(uint32_t guestAddr, uint32_t value);

bool T44WipeOverlaps(uint32_t guestAddr, uint32_t len);
bool T44WipeSpan(uint32_t guestAddr, uint32_t len, uint32_t* outStart, uint32_t* outLen);
void T44WipeNote(const char* op, uint32_t guestAddr, uint32_t len, uint64_t val,
                 uint64_t pre, uint32_t preN, const void* hostPc);
}

static constexpr uint32_t kWatchPage = 0x50000000u;

namespace {

constexpr uint32_t kHeapInstanceLo = mcla::kernel::kUserHeapArenaVa;
constexpr uint32_t kHeapInstanceHi = mcla::kernel::kUserHeapArenaVa + 0x240u;

struct HeapInstanceWindow { uint32_t lo; uint32_t hi; const char *tag; };
constexpr uint32_t kPhysInstanceLo = mcla::kernel::kPhysArenaBeginVa;
constexpr uint32_t kPhysInstanceHi = mcla::kernel::kPhysArenaBeginVa + 0x240u;
constexpr HeapInstanceWindow kHeapWindows[] = {
    {kHeapInstanceLo, kHeapInstanceHi, "user"},
    {kPhysInstanceLo, kPhysInstanceHi, "phys"},
};
constexpr size_t kNumHeapWindows = sizeof(kHeapWindows) / sizeof(kHeapWindows[0]);
}
namespace mcla::native {
uint8_t* g_fastMemBase = nullptr;
bool FastMemEnabled() { static const bool on = [] { const char* e = std::getenv("MCLA_NO_FASTMEM"); return !(e && e[0] == '1'); }(); return on; }
bool g_fastMemOff = false;
uint32_t g_fastHeapWin[4] = {kHeapInstanceLo, kHeapInstanceHi, kPhysInstanceLo, kPhysInstanceHi};
alignas(64) uint8_t g_fastPage[65536] = {};
std::atomic<uint64_t> g_stackSlowCount{0};

void RebuildFastPages() {
    static const bool s_off = [] { const char* e = std::getenv("MCLA_NO_FAST_PAGES"); return e && e[0] == '1'; }();
    if (s_off || !g_fastMemBase || g_fastMemOff) {
        std::memset(g_fastPage, 0, sizeof(g_fastPage));
        return;
    }
    auto overlaps = [](uint64_t lo, uint64_t hi, uint64_t plo, uint64_t phi) { return plo < hi && phi > lo; };
    for (uint32_t pg = 0; pg < 65536u; ++pg) {
        const uint64_t lo = uint64_t(pg) << 16, hi = lo + 0x10000u;
        const bool rd = pg != 0u && pg != 0xFFFFu && pg != 0x7FC8u && pg != 0x5000u;
        const bool wr = rd && !overlaps(g_fastHeapWin[0], g_fastHeapWin[1], lo, hi) &&
                        !overlaps(g_fastHeapWin[2], g_fastHeapWin[3], lo, hi) &&
                        !overlaps(0xBD800000u, 0xBE400000u, lo, hi) && pg != 0xA05Au;
        g_fastPage[pg] = static_cast<uint8_t>((rd ? 1u : 0u) | (wr ? 2u : 0u));
    }
}
}
namespace {

inline uintptr_t CachedModuleBase() {
    static const uintptr_t s_modBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    return s_modBase;
}

inline int HeapInstanceStoreHit(uint32_t guestAddr) {
    for (size_t i = 0; i < kNumHeapWindows; ++i)
        if (guestAddr >= kHeapWindows[i].lo && guestAddr < kHeapWindows[i].hi) return (int)i;
    return -1;
}

inline int HeapWindowOverlaps(uint32_t guestAddr, uint32_t size) {
    if (size == 0) return -1;
    const uint64_t end = static_cast<uint64_t>(guestAddr) + size;
    for (size_t i = 0; i < kNumHeapWindows; ++i)
        if (guestAddr < kHeapWindows[i].hi && kHeapWindows[i].lo < end) return (int)i;
    return -1;
}

std::atomic<uint64_t> g_winStores[kNumHeapWindows]{};
std::atomic<uint32_t> g_winLo[kNumHeapWindows] = {0xFFFFFFFFu, 0xFFFFFFFFu};
std::atomic<uint32_t> g_winHi[kNumHeapWindows]{};

void CountWindowStore(size_t wi, uint32_t guestAddr) {
    g_winStores[wi].fetch_add(1, std::memory_order_relaxed);
    uint32_t cur = g_winLo[wi].load(std::memory_order_relaxed);
    while (guestAddr < cur && !g_winLo[wi].compare_exchange_weak(cur, guestAddr, std::memory_order_relaxed)) {}
    cur = g_winHi[wi].load(std::memory_order_relaxed);
    while (guestAddr > cur && !g_winHi[wi].compare_exchange_weak(cur, guestAddr, std::memory_order_relaxed)) {}
}

void ReportHeapInstanceStore(const char *op, uint32_t guestAddr, uint64_t val, void *ra, size_t wi) {
    static std::atomic<uint32_t> s_storeN[kNumHeapWindows]{};
    const HeapInstanceWindow &w = kHeapWindows[wi];
    const uint32_t n = s_storeN[wi].fetch_add(1) + 1;

    if (n <= 16 || (n % 4096) == 0) {
        const uintptr_t base = CachedModuleBase();
        const uintptr_t abs = reinterpret_cast<uintptr_t>(ra);
        const uint64_t total = g_winStores[wi].load(std::memory_order_relaxed);
        MCLA_LOG_ERROR("F374-HEAPSTORE #{} inst={} op={} guest={:08X} inst_off={:#x} val={:#x} "
                       "caller_rva={:#x} tid={} sample_of={} (window is 0x240 bytes: these rows are "
                       "a SAMPLE, the whole event is F631-HEAPEXT or F631-HEAPWIN)",
                       n, w.tag, op, guestAddr, guestAddr - w.lo, val, base ? abs - base : abs,
                       GetCurrentThreadId(), (unsigned long long)total);
        mcla::gpu::HeapInstanceStoreReport(guestAddr, static_cast<uint32_t>(val));

        const uint32_t lo = g_winLo[wi].load(std::memory_order_relaxed);
        const uint32_t hi = g_winHi[wi].load(std::memory_order_relaxed);
        MCLA_LOG_ERROR("F631-HEAPWIN #{} inst={} op={} win_stores={} lo={:08X} hi={:08X} "
                       "saturated={} window=[{:08X},{:08X}) window_bytes=0x{:X} tid={}",
                       n, w.tag, op, (unsigned long long)total, lo, hi,
                       (hi >= w.hi - 4u) ? 1 : 0, w.lo, w.hi,
                       (unsigned)(w.hi - w.lo), GetCurrentThreadId());
    }
    CountWindowStore(wi, guestAddr);
}

void ReportHeapWindowExtent(const char *op, uint32_t guestAddr, uint32_t size, void *ra, size_t wi) {
    static std::atomic<uint64_t> s_extN[kNumHeapWindows]{};
    const HeapInstanceWindow &w = kHeapWindows[wi];
    const uint64_t n = s_extN[wi].fetch_add(1, std::memory_order_relaxed) + 1;

    if (n > 4 && (n % 64) != 0) return;
    const uint32_t hi = guestAddr + size;
    const uint32_t ovLo = guestAddr > w.lo ? guestAddr : w.lo;
    const uint32_t ovHi = hi < w.hi ? hi : w.hi;
    const uintptr_t mbase = CachedModuleBase();
    const uintptr_t abs = reinterpret_cast<uintptr_t>(ra);
    MCLA_LOG_ERROR("F631-HEAPEXT #{} inst={} op={} dst={:08X} len={:#x} window_overlap=[{:08X},{:08X}) "
                   "overlap_bytes={:#x} covers_window={} caller_rva={:#x} tid={}",
                   (unsigned long long)n, w.tag, op, guestAddr, size, ovLo, ovHi,
                   (unsigned)(ovHi > ovLo ? ovHi - ovLo : 0u),
                   (guestAddr <= w.lo && hi >= w.hi) ? 1 : 0,
                   mbase ? abs - mbase : abs, GetCurrentThreadId());
}
}

constexpr uint32_t kMaxWatchRanges = 64;
struct WatchRange
{
    std::atomic<uint32_t> start{0};
    std::atomic<uint32_t> end{0};
};
WatchRange g_watchRanges[kMaxWatchRanges];
std::atomic<uint32_t> g_watchRangeCount{0};

static std::mutex s_watchMtx;

void mcla::native::RegisterGuestWatchRange(uint32_t start, uint32_t end)
{

    static const bool s_watchOn = [] {
        const char* e = std::getenv("MCLA_GUEST_WATCH");
        return e && e[0] == '1';
    }();
    if (!s_watchOn)
        return;
    mcla::native::g_fastMemOff = true;
    mcla::native::RebuildFastPages();
    std::lock_guard lock(s_watchMtx);
    const uint32_t n = g_watchRangeCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_watchRanges[i].start.load(std::memory_order_relaxed) == start)
        {
            return;
        }
    }
    if (n >= kMaxWatchRanges)
    {

        static bool s_warnedRange = false;
        if (!s_warnedRange)
        {
            s_warnedRange = true;
            MCLA_LOG_WARN("WATCH: range cap kMaxWatchRanges={} hit -- dropping [{:08X},{:08X})",
                          kMaxWatchRanges, start, end);
        }
        return;
    }
    g_watchRanges[n].start.store(start, std::memory_order_relaxed);
    g_watchRanges[n].end.store(end, std::memory_order_relaxed);
    g_watchRangeCount.store(n + 1, std::memory_order_release);
    MCLA_LOG_WARN("WATCH: range armed [{:08X},{:08X})", start, end);
}

constexpr uint32_t kMaxWatchValues = 16;
std::atomic<uint32_t> g_watchValues[kMaxWatchValues];
std::atomic<uint32_t> g_watchValueCount{0};

void mcla::native::RegisterGuestWatchValue(uint32_t value)
{

    static const bool s_watchOn = [] {
        const char* e = std::getenv("MCLA_GUEST_WATCH");
        return e && e[0] == '1';
    }();
    if (!s_watchOn)
        return;
    mcla::native::g_fastMemOff = true;
    mcla::native::RebuildFastPages();
    std::lock_guard lock(s_watchMtx);
    const uint32_t n = g_watchValueCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_watchValues[i].load(std::memory_order_relaxed) == value)
        {
            return;
        }
    }
    if (n >= kMaxWatchValues)
    {

        static bool s_warnedValue = false;
        if (!s_warnedValue)
        {
            s_warnedValue = true;
            MCLA_LOG_WARN("WATCH: value cap kMaxWatchValues={} hit -- dropping value {:08X}",
                          kMaxWatchValues, value);
        }
        return;
    }
    g_watchValues[n].store(value, std::memory_order_relaxed);
    g_watchValueCount.store(n + 1, std::memory_order_release);
    MCLA_LOG_WARN("WATCH: value armed {:08X}", value);
}

inline bool WatchValueHit(uint32_t value)
{
    const uint32_t n = g_watchValueCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_watchValues[i].load(std::memory_order_relaxed) == value)
        {
            return true;
        }
    }
    return false;
}

inline bool PageWatchHit(uint32_t guestAddr)
{
    if ((guestAddr & 0xFFFFF000u) == kWatchPage)
    {
        return true;
    }
    const uint32_t n = g_watchRangeCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint32_t s = g_watchRanges[i].start.load(std::memory_order_relaxed);
        const uint32_t e = g_watchRanges[i].end.load(std::memory_order_relaxed);
        if (guestAddr >= s && guestAddr < e)
        {
            return true;
        }
    }
    return false;
}

inline bool RangeOverlapsWatch(uint32_t guestAddr, uint32_t size)
{
    const uint32_t e = guestAddr + size;
    if (size != 0 &&
        (guestAddr & 0xFFFFF000u) == kWatchPage)
    {
        return true;
    }
    const uint32_t n = g_watchRangeCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint32_t s = g_watchRanges[i].start.load(std::memory_order_relaxed);
        const uint32_t r = g_watchRanges[i].end.load(std::memory_order_relaxed);
        if (guestAddr < r && s < e)
        {
            return true;
        }
    }
    return false;
}

namespace {
enum GvU32Why { kGvRange = 0, kGvNullOut, kGvAv, kGvWhyCount };
const char* const kGvU32WhyName[kGvWhyCount] = {"range", "nullout", "av"};

constexpr uint32_t kGvGuardPage = 0x1000u;
constexpr uint64_t kGvPrintFirst = 16;
constexpr uint64_t kGvPrintEvery = 4096;

std::atomic<uint64_t> g_gvTotal{0};
std::atomic<uint64_t> g_gvRows{0};
std::atomic<uint64_t> g_gvByWhy[kGvWhyCount]{};
std::atomic<uint64_t> g_gvFabZero{0};
std::atomic<uint64_t> g_gvFabRows{0};
std::atomic<uint32_t> g_gvLo{0xFFFFFFFFu};
std::atomic<uint32_t> g_gvHi{0};

struct GvU32Fault {
    unsigned long code = 0;
    unsigned long long addr = 0;
};

int GvU32AvFilter(EXCEPTION_POINTERS* ep, void* ctx) {
    auto* f = static_cast<GvU32Fault*>(ctx);
    if (ep && ep->ExceptionRecord) {
        f->code = ep->ExceptionRecord->ExceptionCode;

        if (ep->ExceptionRecord->NumberParameters >= 2)
            f->addr = ep->ExceptionRecord->ExceptionInformation[1];
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static inline uint64_t CallerRvaOf(const void* ra) {
    const uintptr_t mbase = CachedModuleBase();
    const uintptr_t cabs = reinterpret_cast<uintptr_t>(ra);
    return (mbase && cabs > mbase) ? (cabs - mbase) : cabs;
}

void ReportGuestViewU32Refused(uint32_t guestAddr, int why, unsigned long avCode,
                               unsigned long long avAddr, const void* ra,
                               const void* viewBase, uint64_t viewSize) {
    const uint64_t n = g_gvTotal.fetch_add(1, std::memory_order_relaxed) + 1;
    if (why >= 0 && why < kGvWhyCount)
        g_gvByWhy[why].fetch_add(1, std::memory_order_relaxed);
    uint32_t cur = g_gvLo.load(std::memory_order_relaxed);
    while (guestAddr < cur && !g_gvLo.compare_exchange_weak(cur, guestAddr, std::memory_order_relaxed)) {}
    cur = g_gvHi.load(std::memory_order_relaxed);
    while (guestAddr > cur && !g_gvHi.compare_exchange_weak(cur, guestAddr, std::memory_order_relaxed)) {}

    const bool probes = mcla::log::DebugProbes();

    if (guestAddr < kGvGuardPage) {
        const uint64_t f = g_gvFabZero.fetch_add(1, std::memory_order_relaxed) + 1;
        if (probes && (f <= kGvPrintFirst || (f % kGvPrintEvery) == 0)) {
            const uint64_t frows = g_gvFabRows.fetch_add(1, std::memory_order_relaxed) + 1;
            const uint64_t caller_rva = CallerRvaOf(ra);
            MCLA_LOG_ERROR(
                "GUESTVIEW-U32-FABZERO #{} va={:08X} size=4 why={} fab_total={} fab_rows={} "
                "refusals_total={} caller_rva={:#x} tid={} - va is BELOW the 0x1000 guard-page floor: "
                "IsValidRange refused it, *outVal was NOT written, and ReadGuestU32 "
                "(src/guest_memory.h:82) drops the bool, so the RECOMPILER SAW THIS 0 AS MEMORY. "
                "No legitimate guest `lwz` can land here.",
                (unsigned long long)f, guestAddr, kGvU32WhyName[why], (unsigned long long)f,
                (unsigned long long)frows, (unsigned long long)n, caller_rva,
                GetCurrentThreadId());
        }
    }

    if (!probes) return;
    if (n > kGvPrintFirst && (n % kGvPrintEvery) != 0) return;

    const uint64_t rows = g_gvRows.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t total = g_gvTotal.load(std::memory_order_relaxed);
    const uint32_t lo = g_gvLo.load(std::memory_order_relaxed);
    const uint32_t hi = g_gvHi.load(std::memory_order_relaxed);
    const uint64_t fab = g_gvFabZero.load(std::memory_order_relaxed);
    const uint64_t caller_rva = CallerRvaOf(ra);
    MCLA_LOG_ERROR(
        "GUESTVIEW-U32-REFUSED #{} va={:08X} size=4 why={} av_code=0x{:X} av_addr=0x{:X} "
        "n={} rows={} dropped={} lo_va={:08X} hi_va={:08X} "
        "by_why=[range={} nullout={} av={}] fab_zero={} view_base=0x{:X} view_size=0x{:X} "
        "caller_rva={:#x} tid={} - ReadU32BE REFUSED, *outVal NOT written; ReadGuestU32 drops the "
        "bool, so this is a SILENT 0 to the recompiler (cadence: first {} then every {}th)",
        (unsigned long long)n, guestAddr, kGvU32WhyName[why], avCode, avAddr, (unsigned long long)n,
        (unsigned long long)rows, (unsigned long long)(total - rows),
        lo, hi, (unsigned long long)g_gvByWhy[kGvRange].load(std::memory_order_relaxed),
        (unsigned long long)g_gvByWhy[kGvNullOut].load(std::memory_order_relaxed),
        (unsigned long long)g_gvByWhy[kGvAv].load(std::memory_order_relaxed),
        (unsigned long long)fab, reinterpret_cast<uintptr_t>(viewBase), viewSize, caller_rva,
        GetCurrentThreadId(), (unsigned long long)kGvPrintFirst, (unsigned long long)kGvPrintEvery);

    if ((n % kGvPrintEvery) == 0) {
        MCLA_LOG_ERROR(
            "GUESTVIEW-U32-SUMMARY total={} rows={} dropped={} fab_zero={} fab_rows={} "
            "by_why=[range={} nullout={} av={}] lo_va={:08X} hi_va={:08X} view_base=0x{:X} "
            "view_size=0x{:X} tid={}",
            (unsigned long long)total, (unsigned long long)rows, (unsigned long long)(total - rows),
            (unsigned long long)fab, (unsigned long long)g_gvFabRows.load(std::memory_order_relaxed),
            (unsigned long long)g_gvByWhy[kGvRange].load(std::memory_order_relaxed),
            (unsigned long long)g_gvByWhy[kGvNullOut].load(std::memory_order_relaxed),
            (unsigned long long)g_gvByWhy[kGvAv].load(std::memory_order_relaxed),
            lo, hi, reinterpret_cast<uintptr_t>(viewBase), viewSize, GetCurrentThreadId());
    }
}
}

namespace mcla::native {
namespace census {
namespace {

constexpr uint64_t kF635Head = 32;
constexpr uint64_t kF635Stride = 4096;
constexpr size_t kF635SetCap = 64;

struct F635Tally {
    std::mutex mtx;
    uint64_t total = 0;
    uint64_t rows = 0;
    std::unordered_set<uint32_t> ctrs;
    std::unordered_set<uint32_t> lrs;
};

F635Tally g_f635;

std::string JoinCapped(const std::unordered_set<uint32_t>& s, size_t* shown) {
    std::vector<uint32_t> v(s.begin(), s.end());
    std::sort(v.begin(), v.end());
    if (v.size() > kF635SetCap)
        v.resize(kF635SetCap);
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i)
            out += ',';
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%08X", v[i]);
        out += buf;
    }
    *shown = v.size();
    return out;
}

}

void ReportNullSlot(uint32_t ctr, uint32_t lr) {
    static std::mutex mu;
    static std::unordered_set<uint32_t> seen;
    std::lock_guard<std::mutex> lk(mu);
    if (seen.size() < 256u && seen.insert(ctr).second)
        MCLA_LOG_ERROR("BCTR-NULLSLOT ctr={:08X} lr={:08X} (no recompiled function at the target; call skipped)", ctr, lr);
}

void ReportCtrOutOfRange(uint32_t ctr, uintptr_t base, uint32_t lr) {

    const uint64_t slotOff = (static_cast<uint64_t>(ctr) - kPpcCodeBase) * 2u;
    const uint64_t slotVa = static_cast<uint64_t>(kFuncTableGuestVa) + slotOff;
    const uint64_t loadAddr = static_cast<uint64_t>(base) + slotVa;
    const uint64_t ctrSpanHi = static_cast<uint64_t>(kCtrLo) + kCtrSpan;

    const uintptr_t mbase = CachedModuleBase();
    const uintptr_t cabs = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint64_t callerRva = (mbase && cabs > mbase) ? (cabs - mbase) : cabs;

    uint64_t n = 0;
    bool printRow = false;
    bool printSummary = false;
    uint64_t total = 0;
    uint64_t rows = 0;
    size_t nCtr = 0;
    size_t nLr = 0;
    size_t shownCtr = 0;
    size_t shownLr = 0;
    std::string sCtr;
    std::string sLr;
    {
        std::lock_guard<std::mutex> lk(g_f635.mtx);
        n = ++g_f635.total;
        g_f635.ctrs.insert(ctr);
        g_f635.lrs.insert(lr);

        printRow = (n <= kF635Head) || ((n % kF635Stride) == 0);
        if (printRow)
            ++g_f635.rows;

        printSummary = ((n & (n - 1)) == 0);
        if (printRow || printSummary) {
            total = g_f635.total;
            rows = g_f635.rows;
            nCtr = g_f635.ctrs.size();
            nLr = g_f635.lrs.size();
            sCtr = JoinCapped(g_f635.ctrs, &shownCtr);
            sLr = JoinCapped(g_f635.lrs, &shownLr);
        }
    }

    if (printRow) {

        MCLA_LOG_ERROR(
            "F635-CTR-OOR #{} ctr={:08X} slot_off=0x{:X} slot_guest_va=0x{:X} load_addr=0x{:X} "
            "base=0x{:X} lr={:08X} caller_rva={:#x} tid={} n={} total={} rows={} dropped={} "
            "n_ctr={} ctr_set_shown={} n_lr={} lr_set_shown={} ctr_set=[{}] lr_set=[{}] "
            "in_range=[{:08X},{:08X}] - CENSUS, NOT A FIX, NO REFUSAL: this `ctr` is outside "
            "the span every function-table registration in this tree has ever used, so "
            "PPC_LOOKUP_FUNC indexed the guest image at ctr_set address ABOVE; the stock "
            "load then ran unchanged and faulted as it always does. Resolve caller_rva with "
            "tools/host_rva_resolve.py. CADENCE: first {} verbatim then every {}th; the "
            "-SUMMARY carries the EXACT total and EXACT distinct counts.",
            (unsigned long long)n, ctr, (unsigned long long)slotOff,
            (unsigned long long)slotVa, (unsigned long long)loadAddr, (unsigned long long)base, lr,
            (unsigned long long)callerRva, GetCurrentThreadId(), (unsigned long long)n,
            (unsigned long long)total, (unsigned long long)rows, (unsigned long long)(total - rows),
            (unsigned long long)nCtr, (unsigned long long)shownCtr, (unsigned long long)nLr,
            (unsigned long long)shownLr, sCtr, sLr, kCtrLo, ctrSpanHi,
            (unsigned long long)kF635Head, (unsigned long long)kF635Stride);
    }
    if (printSummary) {
        MCLA_LOG_ERROR(
            "F635-CTR-OOR-SUMMARY total={} rows={} dropped={} n_ctr={} ctr_set_shown={} "
            "n_lr={} lr_set_shown={} ctr_set=[{}] lr_set=[{}] in_range=[{:08X},{:08X}] "
            "tid={} - EXACT totals: `total` is every out-of-range `ctr`, `rows` is how many "
            "F635-CTR-OOR rows were printed, so total-rows=dropped by sampling and NOT by "
            "discard. total==0 across a full soak that still faults means the RANGE is wrong.",
            (unsigned long long)total, (unsigned long long)rows,
            (unsigned long long)(total - rows), (unsigned long long)nCtr,
            (unsigned long long)shownCtr, (unsigned long long)nLr, (unsigned long long)shownLr,
            sCtr, sLr, kCtrLo, ctrSpanHi, GetCurrentThreadId());
    }
}

}
}

namespace mcla::native {

GuestMemoryView::GuestMemoryView() = default;

void GuestMemoryView::SetMemoryBase(uint8_t* base, uint64_t size) {
    m_base = base;
    m_size = size;
    if (&GetActiveGuestMemoryView() == this && size >= 0x100000000ULL)
        g_fastMemBase = FastMemEnabled() ? base : nullptr;
    if (&GetActiveGuestMemoryView() == this) RebuildFastPages();
    MCLA_LOG_INFO("GuestMemoryView: memory base=0x{:p} size=0x{:X} ({} MB)",
                (void*)base, size, size / (1024 * 1024));
}

bool GuestMemoryView::IsValidRange(uint32_t guestAddr, uint32_t size) const {

    if (guestAddr < 0x1000 || size == 0) return false;

    const uint64_t end = static_cast<uint64_t>(guestAddr) + size;
    if (end > 0x100000000ULL) return false;

    if (!m_base) return false;
    if (guestAddr >= m_size) return false;
    if (end > m_size) return false;

    return true;
}

const uint8_t* GuestMemoryView::GetHostPtr(uint32_t guestAddr, uint32_t size) const {
    if (!IsValidRange(guestAddr, size)) return nullptr;
    return m_base + guestAddr;
}

uint8_t* GuestMemoryView::GetHostPtrMutable(uint32_t guestAddr, uint32_t size) const {
    if (!IsValidRange(guestAddr, size)) return nullptr;
    return m_base + guestAddr;
}

bool GuestMemoryView::ReadU8(uint32_t guestAddr, uint8_t* outVal) const {
    const uint8_t* ptr = GetHostPtr(guestAddr, sizeof(uint8_t));
    if (!ptr || !outVal) return false;
    *outVal = *ptr;
    return true;
}

bool GuestMemoryView::ReadU16BE(uint32_t guestAddr, uint16_t* outVal) const {
    const uint8_t* ptr = GetHostPtr(guestAddr, sizeof(uint16_t));
    if (!ptr || !outVal) return false;
    uint16_t val;
    std::memcpy(&val, ptr, sizeof(val));
    *outVal = Swap16(val);
    return true;
}

bool GuestMemoryView::ReadU32BE(uint32_t guestAddr, uint32_t* outVal) const {
    if ((guestAddr & 0xFFFF0000u) == 0x7FC80000u) {
        GpuMmioReadFn handler = GetGpuMmioReadHandler();
        if (handler && outVal && handler(guestAddr, outVal)) return true;
    }

    const uint8_t* ptr = GetHostPtr(guestAddr, sizeof(uint32_t));
    if (!ptr) {
        ReportGuestViewU32Refused(guestAddr, kGvRange, 0, 0, _ReturnAddress(), m_base, m_size);
        return false;
    }
    if (!outVal) {
        ReportGuestViewU32Refused(guestAddr, kGvNullOut, 0, 0, _ReturnAddress(), m_base, m_size);
        return false;
    }

    GvU32Fault fault;
    bool av = false;
    __try
    {
        uint32_t val;
        std::memcpy(&val, ptr, sizeof(val));
        *outVal = Swap32(val);
    }
    __except (GvU32AvFilter(GetExceptionInformation(), &fault)) { av = true; }
    if (av) {
        ReportGuestViewU32Refused(guestAddr, kGvAv, fault.code, fault.addr, _ReturnAddress(),
                                  m_base, m_size);
        return false;
    }
    if (PageWatchHit(guestAddr))
        mcla::gpu::PageWatchOnRead(guestAddr, *outVal);
    return true;
}

bool GuestMemoryView::ReadU64BE(uint32_t guestAddr, uint64_t* outVal) const {
    const uint8_t* ptr = GetHostPtr(guestAddr, sizeof(uint64_t));
    if (!ptr || !outVal) return false;
    __try
    {
        uint64_t val;
        std::memcpy(&val, ptr, sizeof(val));
        *outVal = Swap64(val);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

bool GuestMemoryView::ReadF32BE(uint32_t guestAddr, float* outVal) const {
    const uint8_t* ptr = GetHostPtr(guestAddr, sizeof(float));
    if (!ptr || !outVal) return false;
    __try
    {
        uint32_t val;
        std::memcpy(&val, ptr, sizeof(val));
        uint32_t swapped = Swap32(val);
        std::memcpy(outVal, &swapped, sizeof(float));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

bool GuestMemoryView::ReadBytes(uint32_t guestAddr, void* outBuffer, uint32_t size) const {
    const uint8_t* ptr = GetHostPtr(guestAddr, size);
    if (!ptr || !outBuffer) return false;
    __try
    {
        std::memcpy(outBuffer, ptr, size);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

bool GuestMemoryView::WriteU8(uint32_t guestAddr, uint8_t val) const {
    uint8_t* ptr = GetHostPtrMutable(guestAddr, sizeof(uint8_t));
    if (!ptr) return false;

    const bool t44 = mcla::gpu::T44WipeOverlaps(guestAddr, sizeof(uint8_t));
    uint32_t t44Pre = 0;
    __try {
        if (t44) {
            uint8_t raw = 0;
            std::memcpy(&raw, ptr, sizeof(raw));
            t44Pre = raw;
        }
        *ptr = val;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (t44)
        mcla::gpu::T44WipeNote("U8", guestAddr, 1, val, t44Pre, 1, _ReturnAddress());

    if (val == 0xCDu && PageWatchHit(guestAddr))
        mcla::gpu::PageWatchOnWrite(guestAddr, 0xCDCDCDCDu);
    return true;
}

bool GuestMemoryView::WriteU16BE(uint32_t guestAddr, uint16_t val) const {
    uint8_t* ptr = GetHostPtrMutable(guestAddr, sizeof(uint16_t));
    if (!ptr) return false;

    const bool t44 = mcla::gpu::T44WipeOverlaps(guestAddr, sizeof(uint16_t));
    uint32_t t44Pre = 0;
    __try
    {
        if (t44) {
            uint16_t raw = 0;
            std::memcpy(&raw, ptr, sizeof(raw));
            t44Pre = Swap16(raw);
        }
        uint16_t be = Swap16(val);
        std::memcpy(ptr, &be, sizeof(be));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (t44)
        mcla::gpu::T44WipeNote("U16", guestAddr, 2, val, t44Pre, 2, _ReturnAddress());

    if (val == 0xCDCDu && PageWatchHit(guestAddr))
        mcla::gpu::PageWatchOnWrite(guestAddr, 0xCDCDCDCDu);
    return true;
}

bool GuestMemoryView::WriteU32BE(uint32_t guestAddr, uint32_t val) const {
    if ((guestAddr & 0xFFFF0000u) == 0x7FC80000u) {
        GpuMmioWriteFn handler = GetGpuMmioWriteHandler();
        if (handler && handler(guestAddr, val)) return true;
    }
    uint8_t* ptr = GetHostPtrMutable(guestAddr, sizeof(uint32_t));
    if (!ptr) return false;
    if (const int wi = HeapInstanceStoreHit(guestAddr); wi >= 0) {
        ReportHeapInstanceStore("U32", guestAddr, val, _ReturnAddress(), (size_t)wi);
        static std::atomic<uint32_t> s_heapStoreMitigationHits{0};
        const uint32_t mh = s_heapStoreMitigationHits.fetch_add(1) + 1;
        if (mh <= 16 || (mh % 500) == 0) {
            MCLA_LOG_ERROR("MITIGATION-F374: refused guest store to heap instance guestAddr={:08X} val={:08X} hits={}", guestAddr, val, mh);
        }
        return false;
    }
    if (guestAddr == 0xA05A6680u || guestAddr == 0xA05A6684u) {
        static std::atomic<uint32_t> s_a05aHits{0};
        const uint32_t ah = s_a05aHits.fetch_add(1) + 1;
        if (ah <= 32 || (ah % 200) == 0) {
            MCLA_LOG_ERROR("TEMP-OBJ-WRITE #{} addr={:08X} val={:08X} hostRet={:p}",
                           ah, guestAddr, val, _ReturnAddress());
        }
    }

    const bool t44 = mcla::gpu::T44WipeOverlaps(guestAddr, sizeof(uint32_t));
    uint32_t t44Pre = 0;
    __try
    {
        if (t44) {
            uint32_t raw = 0;
            std::memcpy(&raw, ptr, sizeof(raw));
            t44Pre = Swap32(raw);
        }
        uint32_t be = Swap32(val);
        std::memcpy(ptr, &be, sizeof(be));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (t44)
        mcla::gpu::T44WipeNote("U32", guestAddr, 4, val, t44Pre, 4, _ReturnAddress());
    if (PageWatchHit(guestAddr))
        mcla::gpu::PageWatchOnWrite(guestAddr, val);
    else if (WatchValueHit(val))
        mcla::gpu::PageWatchOnWrite(guestAddr, val);
    return true;
}

bool GuestMemoryView::WriteU64BE(uint32_t guestAddr, uint64_t val) const {
    uint8_t* ptr = GetHostPtrMutable(guestAddr, sizeof(uint64_t));
    if (!ptr) return false;
    if (const int wi = HeapInstanceStoreHit(guestAddr); wi >= 0) {
        ReportHeapInstanceStore("U64", guestAddr, val, _ReturnAddress(), (size_t)wi);
        return false;
    }

    const bool t44 = mcla::gpu::T44WipeOverlaps(guestAddr, sizeof(uint64_t));
    uint64_t t44Pre = 0;
    __try
    {
        if (t44) {
            uint64_t raw = 0;
            std::memcpy(&raw, ptr, sizeof(raw));
            t44Pre = Swap64(raw);
        }
        uint64_t be = Swap64(val);
        std::memcpy(ptr, &be, sizeof(be));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (t44)
        mcla::gpu::T44WipeNote("U64", guestAddr, 8, val, t44Pre, 8, _ReturnAddress());
    if (PageWatchHit(guestAddr) || PageWatchHit(guestAddr + 4))
    {
        mcla::gpu::PageWatchOnWrite(guestAddr, static_cast<uint32_t>(val >> 32));
        mcla::gpu::PageWatchOnWrite(guestAddr + 4, static_cast<uint32_t>(val));
    }
    else if (WatchValueHit(static_cast<uint32_t>(val >> 32)) ||
             WatchValueHit(static_cast<uint32_t>(val)))
    {
        mcla::gpu::PageWatchOnWrite(guestAddr, static_cast<uint32_t>(val >> 32));
        mcla::gpu::PageWatchOnWrite(guestAddr + 4, static_cast<uint32_t>(val));
    }
    return true;
}

bool GuestMemoryView::WriteBytes(uint32_t guestAddr, const void* src, uint32_t size) const {
    uint8_t* ptr = GetHostPtrMutable(guestAddr, size);
    if (!ptr || !src) return false;

    uint32_t t44Va = 0, t44Len = 0, t44Off = 0, t44Cap = 0;
    uint64_t t44Pre = 0;
    const bool t44 = mcla::gpu::T44WipeSpan(guestAddr, size, &t44Va, &t44Len);
    if (t44) {
        t44Off = t44Va - guestAddr;
        const uint32_t rem = size - t44Off;
        t44Cap = rem < 8u ? rem : 8u;
    }
    __try
    {
        if (t44) {
            uint64_t raw = 0;
            std::memcpy(&raw, ptr + t44Off, t44Cap);
            t44Pre = _byteswap_uint64(raw);
        }
        std::memcpy(ptr, src, size);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (t44) {
        uint64_t t44Post = 0;
        __try
        {
            uint64_t raw = 0;
            std::memcpy(&raw, ptr + t44Off, t44Cap);
            t44Post = _byteswap_uint64(raw);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { t44Post = 0; }
        mcla::gpu::T44WipeNote("BULK", t44Va, t44Len, t44Post, t44Pre, t44Cap,
                               _ReturnAddress());
    }

    if (const int wi = HeapWindowOverlaps(guestAddr, size); wi >= 0) {
        ReportHeapWindowExtent("bulk", guestAddr, size, _ReturnAddress(), (size_t)wi);
        return false;
    }
    if (size >= 4)
    {

        uint32_t vFirst = 0, vLast = 0;
        std::memcpy(&vFirst, ptr, sizeof(vFirst));
        std::memcpy(&vLast, ptr + size - sizeof(uint32_t), sizeof(vLast));
        vFirst = Swap32(vFirst);
        vLast = Swap32(vLast);
        const bool rangeHit = PageWatchHit(guestAddr) ||
                              PageWatchHit(guestAddr + size - 4) ||
                              RangeOverlapsWatch(guestAddr, size);
        const bool valueHit =
            WatchValueHit(vFirst) || WatchValueHit(vLast);
        if (rangeHit || valueHit)
        {
            mcla::gpu::PageWatchOnWrite(guestAddr, vFirst);
            if (size > 4)
            {
                mcla::gpu::PageWatchOnWrite(guestAddr + size - 4, vLast);
            }
        }
    }
    return true;
}

namespace {
mcla::native::GuestMemoryView* g_activeGuestMemoryView = nullptr;
}

mcla::native::GuestMemoryView& GetActiveGuestMemoryView() {
    static mcla::native::GuestMemoryView fallback;
    return g_activeGuestMemoryView ? *g_activeGuestMemoryView : fallback;
}

void SetActiveGuestMemoryView(mcla::native::GuestMemoryView* view) {
    g_activeGuestMemoryView = view;

    mcla::native::g_fastMemBase =
        (view && view->GetMemorySize() >= 0x100000000ULL && mcla::native::FastMemEnabled()) ? view->GetMemoryBase() : nullptr;
    mcla::native::RebuildFastPages();
}

namespace {
GpuMmioWriteFn g_gpuMmioWriteHandler = nullptr;
GpuMmioReadFn g_gpuMmioReadHandler = nullptr;
}

void SetGpuMmioHandlers(GpuMmioWriteFn writeFn, GpuMmioReadFn readFn) {
    g_gpuMmioWriteHandler = writeFn;
    g_gpuMmioReadHandler = readFn;
}

GpuMmioWriteFn GetGpuMmioWriteHandler() { return g_gpuMmioWriteHandler; }
GpuMmioReadFn GetGpuMmioReadHandler() { return g_gpuMmioReadHandler; }

bool VerifyGuestMemoryViewForTests() {
    GuestMemoryView view;

    constexpr uint32_t kBase = 0x1000;
    uint8_t testMem[0x3000] = {0};
    view.SetMemoryBase(testMem, sizeof(testMem));

    if (view.IsValidRange(0, 1)) return false;
    if (view.IsValidRange(0x1000, 0)) return false;
    if (view.IsValidRange(0x20000000, 0xF0000000)) return false;
    if (view.GetHostPtr(0x12345678, 0)) return false;
    if (view.GetHostPtr(0, 4)) return false;
    if (view.GetHostPtr(0x100, 4)) return false;

    testMem[kBase + 0] = 0x12;
    testMem[kBase + 1] = 0x34;
    testMem[kBase + 2] = 0x56;
    testMem[kBase + 3] = 0x78;

    uint32_t val32 = 0;
    if (!view.ReadU32BE(kBase, &val32)) return false;
    if (val32 != 0x12345678) return false;

    uint16_t val16 = 0;
    if (!view.ReadU16BE(kBase, &val16)) return false;
    if (val16 != 0x1234) return false;

    if (!view.WriteU16BE(0x2000, 0xAABB)) return false;
    if (testMem[0x2000] != 0xAA || testMem[0x2001] != 0xBB) return false;

    return true;
}

uint64_t QueryGuestTimebase() {
    LARGE_INTEGER freq;
    LARGE_INTEGER counter;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&counter);

    const uint64_t now =
        (static_cast<uint64_t>(counter.QuadPart) * 800000000ULL) /
        static_cast<uint64_t>(freq.QuadPart > 0 ? freq.QuadPart : 1);

    static std::atomic<uint64_t> s_maxTick{0};
    static std::atomic<uint64_t> s_clamps{0};
    uint64_t prev = s_maxTick.load(std::memory_order_relaxed);
    while (prev < now &&
           !s_maxTick.compare_exchange_weak(prev, now, std::memory_order_relaxed)) {
    }
    if (now < prev) {
        const uint64_t n = s_clamps.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4 || (n % 1000u) == 0u) {
            MCLA_LOG_WARN("TIMEBASE-CLAMP #{} now={} held={} (host clock "
                          "stepped backward; holding last tick)",
                          n, now, prev);
        }
        return prev;
    }
    return now;
}

}

extern "C" uint64_t mcla_guest_timebase_49875() {
    static const uint64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<uint64_t>(f.QuadPart > 0 ? f.QuadPart : 1); }();
    static const int64_t origin = [] { LARGE_INTEGER c; QueryPerformanceCounter(&c); return static_cast<int64_t>(c.QuadPart); }();
    static const bool raw = [] { const char* e = getenv("MCLA_TEMP_RAW_TSC"); return e && e[0] == '1'; }();
    if (raw) return __rdtsc();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    const int64_t rawDelta = static_cast<int64_t>(c.QuadPart) - origin;
    const uint64_t d = rawDelta > 0 ? static_cast<uint64_t>(rawDelta) : 0ull;
    const uint64_t now = (d / freq) * 49875000ull + (d % freq) * 49875000ull / freq + 49875000ull;

    static std::atomic<uint64_t> s_maxTick49875{49875000ull};
    static std::atomic<uint64_t> s_clamps49875{0};
    uint64_t prev = s_maxTick49875.load(std::memory_order_relaxed);
    while (prev < now &&
           !s_maxTick49875.compare_exchange_weak(prev, now, std::memory_order_relaxed)) {
    }
    if (now < prev) {
        const uint64_t n = s_clamps49875.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4 || (n % 1000u) == 0u) {
            MCLA_LOG_WARN("TIMEBASE-49875-CLAMP #{} now={} held={} (host clock "
                          "stepped backward; holding last tick)",
                          n, now, prev);
        }
        return prev;
    }
    return now;
}
