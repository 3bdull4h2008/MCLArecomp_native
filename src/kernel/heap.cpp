#include <stdafx.h>
#include "heap.h"
#include "memory.h"
#include "function.h"
#include "ppc_config.h"

#include "logging.h"
#include <boot_host.h>
#include <atomic>
#include <unordered_set>
#include <windows.h>
#include <intrin.h>
#include <cstdio>
#include <cstdlib>
#include <dbghelp.h>

namespace {
    struct HeapGuardWindow
    {
        HeapGuardWindow() { mcla::boot::HeapGuardDisarm(); }
        ~HeapGuardWindow() { mcla::boot::HeapGuardArm(); }
    };
}

namespace mcla::gpu { void T44WipeTotalsLine(uint32_t probeN); }

static std::unordered_set<void *> &LivePhysAllocs()
{
    static std::unordered_set<void *> set;
    return set;
}

static uintptr_t CallerRva(void *ra)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    return base ? reinterpret_cast<uintptr_t>(ra) - base : 0;
}

namespace
{
    std::once_flag g_symOnce;

    void EnsureSymInit()
    {
        std::call_once(g_symOnce, []() {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        });
    }

    const char *HostSymbol(uint32_t rva, char *out, size_t outSize)
    {
        if (outSize == 0)
            return out;
        out[0] = 0;
        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        if (base == 0)
        {
            std::snprintf(out, outSize, "no-image");
            return out;
        }
        if (rva == 0)
        {
            std::snprintf(out, outSize, "no-host-frame");
            return out;
        }
        EnsureSymInit();
        alignas(8) char scratch[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *si = (SYMBOL_INFO *)scratch;
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (SymFromAddr(GetCurrentProcess(), (DWORD64)(base + (uintptr_t)rva), &disp, si) &&
            si->Name[0] != 0)
        {
            std::snprintf(out, outSize, "%s+0x%llx", si->Name, (unsigned long long)disp);
            return out;
        }

        std::snprintf(out, outSize, "unresolved-0x%x", rva);
        return out;
    }
}

namespace
{
    constexpr uint32_t kArenaUser = 0;
    constexpr uint32_t kArenaPhys = 1;

    struct HeapSite
    {
        uint32_t seq;
        uint32_t arena;
        uint32_t rva;
        uint32_t glr;
        uint32_t size;
    };
    constexpr uint32_t kSiteSlots = 8;
    struct SiteRing
    {
        std::atomic<uint32_t> seq{0};
        HeapSite slot[kSiteSlots];
    };
    SiteRing g_sites[2];

    void RecordSite(uint32_t arena, uint32_t size, void *ra)
    {
        SiteRing &r = g_sites[arena];
        const uint32_t n = r.seq.fetch_add(1, std::memory_order_relaxed) + 1;
        HeapSite &s = r.slot[(n - 1) % kSiteSlots];
        s.size = size;
        s.rva = (uint32_t)CallerRva(ra);
        s.glr = 0;
        if (const PPCContext *c = GetPPCContext())
            s.glr = (uint32_t)c->lr;
        s.arena = arena;
        s.seq = n;
    }

    const HeapSite *NewestSite(uint32_t arena)
    {
        const SiteRing &r = g_sites[arena];
        const uint32_t n = r.seq.load(std::memory_order_relaxed);
        if (n == 0)
            return nullptr;
        return &r.slot[(n - 1) % kSiteSlots];
    }

    [[maybe_unused]] void FormatSites(uint32_t arena, char *out, size_t outSize)
    {
        const SiteRing &r = g_sites[arena];
        const uint32_t n = r.seq.load(std::memory_order_relaxed);
        if (n == 0)
        {
            std::snprintf(out, outSize, "none");
            return;
        }
        const uint32_t first = n > kSiteSlots ? n - kSiteSlots : 0;
        size_t used = 0;
        out[0] = 0;
        for (uint32_t i = first; i < n && used + 1 < outSize; ++i)
        {
            const HeapSite &s = r.slot[i % kSiteSlots];
            const int w = std::snprintf(out + used, outSize - used, "%srva:%#x lr:%08X sz:%#x",
                                        (i != first) ? " | " : "", s.rva, s.glr, s.size);
            if (w <= 0)
                break;
            used += (size_t)w;
        }
    }

}

#if defined(_MSC_VER)
    namespace
    {

    enum : uint32_t
    {
        kO1Idle = 0,
        kO1AllocUser,
        kO1AllocPhys,
        kO1FreeUser,
        kO1FreePhys,
    };
    struct O1InFlight
    {
        uintptr_t inst;
        uintptr_t ptr;
        uint64_t amount;
        uint32_t op;
        uint32_t rva;
        uint32_t glr;

        uint32_t granular;
    };
    thread_local O1InFlight t_o1InFlight{};

    const char *O1OpName(uint32_t op)
    {
        switch (op)
        {
            case kO1AllocUser: return "user-alloc";
            case kO1AllocPhys: return "phys-alloc";
            case kO1FreeUser: return "user-free";
            case kO1FreePhys: return "phys-free";
            default: return "idle";
        }
    }

    uint32_t O1ArenaOf(uint32_t op)
    {
        return (op == kO1AllocPhys || op == kO1FreePhys) ? kArenaPhys : kArenaUser;
    }

    std::atomic<uint32_t> g_o1AvSites{0};
    }

    static long SehO1Filter(EXCEPTION_POINTERS *info)
    {
        if (info && info->ExceptionRecord &&
            info->ExceptionRecord->ExceptionCode == 0xC0000005 &&
            info->ExceptionRecord->NumberParameters >= 2)
        {
            const void *faultAddr =
                (const void *)info->ExceptionRecord->ExceptionInformation[1];

            const O1InFlight &f = t_o1InFlight;
            MCLA_LOG_ERROR("o1heap AV fault-addr={:p} (op={} ) arena={} req={:#x} inst={:p} "
                           "ptr={:p} site_rva={:#x} site_lr={:08X} gran={}",
                           faultAddr,
                           (unsigned long long)
                               info->ExceptionRecord->ExceptionInformation[0],
                           O1OpName(f.op), (uint64_t)f.amount, (void *)f.inst, (void *)f.ptr,
                           f.rva, f.glr, (unsigned)f.granular);

            {
                const uint32_t sn = g_o1AvSites.fetch_add(1, std::memory_order_relaxed) + 1;
                if (sn <= 4 || (sn % 1000) == 0)
                {
                    char sites[512] = {};
                    FormatSites(O1ArenaOf(f.op), sites, sizeof(sites));
                    MCLA_LOG_ERROR("o1heap AV #{} last_sites[{}]: {}", sn, (unsigned)kSiteSlots,
                                   sites);
                }
            }
            const uint8_t *gbase =
                static_cast<const uint8_t *>(
                    mcla::kernel::g_memory.Translate(0));
            const uintptr_t fault = (uintptr_t)faultAddr;
            const uintptr_t lo = (uintptr_t)gbase;

            const uintptr_t off = fault - lo;
            if (gbase != nullptr && fault >= lo && off < 0x100000000ull)
            {
                MCLA_LOG_ERROR("o1heap AV guest-addr={:08X}",
                               static_cast<uint32_t>(off));
                if (off >= 32 && off + 40 <= 0x100000000ull)
                {
                    const uint64_t *p = (const uint64_t *)(fault & ~7ull);
                    MCLA_LOG_ERROR("  [fa-32]={:016X}:{:016X} [fa-16]={:016X}:{:016X}",
                                   p[-4], p[-3], p[-2], p[-1]);
                    MCLA_LOG_ERROR("  [fa+00]={:016X} [fa+08]={:016X}", p[0], p[1]);
                    MCLA_LOG_ERROR("  [fa+16]={:016X} [fa+24]={:016X}", p[2], p[3]);
                }
            }
        }
        return EXCEPTION_EXECUTE_HANDLER;
    }

    void* SehO1Allocate(O1HeapInstance* heap, size_t amount)
    {
        void* ptr = nullptr;

        O1InFlight& f = t_o1InFlight;
        f.inst = reinterpret_cast<uintptr_t>(heap);
        f.ptr = 0;
        f.amount = amount;
        f.op = (heap != nullptr && heap == g_userHeap.physicalHeap) ? kO1AllocPhys : kO1AllocUser;
        f.rva = (uint32_t)CallerRva(_ReturnAddress());
        f.glr = 0;
        f.granular = 0;
        if (const PPCContext* c = GetPPCContext())
            f.glr = static_cast<uint32_t>(c->lr);
        __try
        {
            ptr = o1heapAllocate(heap, amount);
        }
        __except (SehO1Filter(GetExceptionInformation()))
        {
            ptr = nullptr;
        }
        f.op = kO1Idle;
        return ptr;
    }

    void* SehO1AllocateGranular(O1HeapInstance* heap, size_t amount, size_t granularity)
    {
        void* ptr = nullptr;
        O1InFlight& f = t_o1InFlight;
        f.inst = reinterpret_cast<uintptr_t>(heap);
        f.ptr = 0;
        f.amount = amount;
        f.op = (heap != nullptr && heap == g_userHeap.physicalHeap) ? kO1AllocPhys : kO1AllocUser;
        f.rva = (uint32_t)CallerRva(_ReturnAddress());
        f.glr = 0;
        f.granular = 1;
        if (const PPCContext* c = GetPPCContext())
            f.glr = static_cast<uint32_t>(c->lr);
        __try
        {
            ptr = o1heapAllocateGranular(heap, amount, granularity);
        }
        __except (SehO1Filter(GetExceptionInformation()))
        {
            ptr = nullptr;
        }
        f.op = kO1Idle;
        return ptr;
    }

    void SehO1ProbeGranular(const O1HeapInstance* heap, size_t amount, size_t granularity,
                            O1HeapProbeResult* out)
    {
        if (out == nullptr)
            return;
        __try
        {
            o1heapProbeGranular(heap, amount, granularity, out);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            out->probe_av = 1u;
            out->found_bin = -1;
        }
    }
    void SehO1Free(O1HeapInstance* heap, void* ptr)
    {

        O1InFlight& f = t_o1InFlight;
        f.inst = reinterpret_cast<uintptr_t>(heap);
        f.ptr = reinterpret_cast<uintptr_t>(ptr);
        f.amount = 0;
        f.op = (heap != nullptr && heap == g_userHeap.physicalHeap) ? kO1FreePhys : kO1FreeUser;
        f.rva = (uint32_t)CallerRva(_ReturnAddress());
        f.glr = 0;
        if (const PPCContext* c = GetPPCContext())
            f.glr = static_cast<uint32_t>(c->lr);
        __try
        {
            o1heapFree(heap, ptr);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            static std::atomic<uint32_t> s_freeSeh{0};
            const uint32_t n = s_freeSeh.fetch_add(1) + 1;
            if (n <= 8 || (n % 100) == 0)
                MCLA_LOG_ERROR("o1heapFree SEH catch #{} ptr={:p} arena={} site_rva={:#x} "
                               "site_lr={:08X}",
                               n, ptr, O1OpName(f.op), f.rva, f.glr);
        }
        f.op = kO1Idle;
    }
#define MCLA_O1_ALLOC(heap, amount) SehO1Allocate((heap), (amount))
#define MCLA_O1_ALLOC_GRANULAR(heap, amount, gran) SehO1AllocateGranular((heap), (amount), (gran))
#define MCLA_O1_FREE(heap, ptr) SehO1Free((heap), (ptr))
#else
#define MCLA_O1_ALLOC(heap, amount) o1heapAllocate((heap), (amount))
#define MCLA_O1_ALLOC_GRANULAR(heap, amount, gran) o1heapAllocateGranular((heap), (amount), (gran))
#define MCLA_O1_FREE(heap, ptr) o1heapFree((heap), (ptr))
#endif

namespace
{
    struct FragHeaderProbe
    {
        void* next;
        void* prev;
        size_t size;
        bool used;
    };
    constexpr size_t kO1HeapAlignment = sizeof(void*) * 4;
    constexpr size_t kFragmentSizeMin = kO1HeapAlignment * 2;
}

namespace
{
    size_t g_hdrGoldenCap = 0;
    uint8_t *g_hdrArena = nullptr;

    inline O1HeapDiagnostics HeapDiag(O1HeapInstance *h)
    {
        O1HeapDiagnostics d{};
        if (h != nullptr)
            d = o1heapGetDiagnostics(h);
        return d;
    }

    constexpr size_t kO1BinMaskOffset = 0x200;
    uint64_t O1BinMask(const O1HeapInstance *h)
    {
        if (h == nullptr)
            return 0;
        return *reinterpret_cast<const uint64_t *>(reinterpret_cast<const uint8_t *>(h) +
                                                  kO1BinMaskOffset);
    }

    inline size_t O1Log2Pow2(size_t v)
    {
        unsigned long idx = 0;
        _BitScanReverse64(&idx, (unsigned __int64)v);
        return (size_t)idx;
    }

    inline size_t O1RoundUpPow2(size_t v)
    {
        size_t p = kFragmentSizeMin;
        while (p < v && p < ((size_t)1 << 62))
            p <<= 1;
        return p;
    }

    struct PhysClassReq
    {
        size_t frag;
        uint32_t opt;
    };

    inline PhysClassReq O1ClassOf(size_t amount)
    {
        const size_t frag = O1RoundUpPow2(amount + kO1HeapAlignment);
        return {frag, (frag >= kFragmentSizeMin) ? (uint32_t)(O1Log2Pow2(frag) - 6u) : 0u};
    }

    constexpr size_t kO1PageGranule = 4096;

    inline size_t O1GranularCharge(size_t amount)
    {
        return (size_t)((((amount + kO1HeapAlignment) + kO1PageGranule - 1u) / kO1PageGranule) *
                        kO1PageGranule);
    }

    inline size_t O1ConsoleCharge(size_t guestSize)
    {
        const size_t s = (guestSize > 0) ? guestSize : 1;
        return (size_t)((((s + kO1PageGranule) - 1u) / kO1PageGranule) * kO1PageGranule);
    }

    inline bool O1SubPageRouting()
    {

        static const bool kEnabled = [] {
            const char* e = std::getenv("mcla_phys_subpage");
            return !(e != nullptr && e[0] == '0');
        }();
        return kEnabled;
    }
    inline bool O1UsesGranularPolicy(size_t amount, size_t )
    {

        if (O1SubPageRouting() && amount <= kO1PageGranule)
            return false;
        return true;
    }

    enum class PhysVerdict
    {
        Healthy = 0,
        OverFragmented = 1,
        Exhausted = 2,
        DestroyedHeader = 3,
    };

    struct PhysVerdictRow
    {
        PhysVerdict cls = PhysVerdict::Exhausted;
        const char *why = "unclassified";
        uint64_t freeBytes = 0;
        uint64_t suitable = 0;
        uint64_t reqFrag = 0;
        unsigned long long freePpm = 0;

        bool splitExact = true;
    };

    PhysVerdictRow ClassifyPhysPool(const O1HeapDiagnostics &d, uint64_t binMask,
                                    const PhysClassReq &req)
    {
        PhysVerdictRow v;
        v.reqFrag = req.frag;

        if (d.capacity < kFragmentSizeMin || (d.capacity % kFragmentSizeMin) != 0)
        {
            v.cls = PhysVerdict::DestroyedHeader;
            v.why = (d.capacity == 0) ? "capacity_zero" : "capacity_not_a_whole_class_multiple";
            v.splitExact = false;
            return v;
        }
        if (d.allocated > d.capacity)
        {
            v.cls = PhysVerdict::DestroyedHeader;
            v.why = "allocated_exceeds_capacity";
            v.splitExact = false;
            return v;
        }
        v.freeBytes = d.capacity - d.allocated;
        v.freePpm = (d.capacity != 0)
                        ? (unsigned long long)((v.freeBytes * 1000000ull) / d.capacity)
                        : 0ull;
        const uint64_t cand = (req.opt < 64u) ? (~uint64_t(0) << req.opt) : 0ull;
        v.suitable = binMask & cand;
        if (v.freeBytes < req.frag)
            v.why = (v.freeBytes == 0) ? "no_free_fragment" : "free_below_one_request_class";
        else if (v.suitable == 0)
            v.why = "free_but_no_suitable_class";
        else
            v.why = "suitable_class_present";
        v.cls = PhysVerdict::Exhausted;
        if (v.freeBytes >= req.frag)
            v.cls = (v.suitable == 0) ? PhysVerdict::OverFragmented : PhysVerdict::Healthy;

        if (req.opt == 0)
            v.splitExact = false;
        return v;
    }

    const char *PhysVerdictName(int v)
    {
        switch (v)
        {
        case (int)PhysVerdict::Healthy:          return "healthy";
        case (int)PhysVerdict::OverFragmented:  return "over-fragmented";
        case (int)PhysVerdict::Exhausted:       return "exhausted";
        case (int)PhysVerdict::DestroyedHeader: return "destroyed-header";
        default:                                 return "none";
        }
    }

    void PhysStateRow(size_t size, size_t align, uint64_t seq, void *callerRa)
    {
        O1HeapInstance *const h = g_userHeap.physicalHeap;
        const O1HeapDiagnostics d = HeapDiag(h);
        const uint64_t binMask = O1BinMask(h);
        const PhysClassReq req = O1ClassOf(size);
        const uint64_t cand = (req.opt < 64u) ? (~uint64_t(0) << req.opt) : 0ull;
        const uint64_t suitable = binMask & cand;
        const uint64_t smallest = suitable & ~(suitable - 1u);
        const uint32_t glr = GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u;
        const bool classOk = (size > 0) && (d.capacity >= kO1HeapAlignment) &&
                             (size <= d.capacity - kO1HeapAlignment) && (smallest != 0);

        const PhysVerdictRow v = ClassifyPhysPool(d, binMask, req);
        MCLA_LOG_ERROR("PHYS-STATE #{} size={:#x} align={:#x} o1_frag={:#x} class_ok={} "
                       "opt_bin={} cand_mask={:#x} suitable={:#x} smallest={:#x} bin_mask={:#x} "
                       "allocated={:#x} peak_allocated={:#x} capacity={:#x} free={:#x} "
                       "free_ppm={} verdict={} why={} split={} "
                       "pfrag={:#x} page_fits={} pow2_fits={} "
                       "peak_req={:#x} oom={} caller_rva={:#x} glr={:08X} tid={}",
                       (unsigned long long)seq, size, align, req.frag, classOk ? 1 : 0,
                       (unsigned)req.opt, cand, suitable, smallest, binMask, (uint64_t)d.allocated,
                       (uint64_t)d.peak_allocated, (uint64_t)d.capacity, v.freeBytes, v.freePpm,
                       PhysVerdictName((int)v.cls), v.why, v.splitExact ? "exact" : "collapsed",

                       (uint64_t)O1GranularCharge(size),
                       (v.freeBytes >= (uint64_t)O1GranularCharge(size)) ? 1u : 0u,
                       (v.freeBytes >= (uint64_t)req.frag) ? 1u : 0u,
                       (uint64_t)d.peak_request_size, (unsigned long long)d.oom_count,
                       CallerRva(callerRa), glr, GetCurrentThreadId());
    }

    void NotePhysBinProbe(O1HeapInstance* heap, size_t o1Amount, uint32_t n, void* callerRa,
                          const void* arenaBase, uint32_t arenaGuestBase)
    {
        O1HeapProbeResult pr{};
        pr.found_bin = -1;
        SehO1ProbeGranular(heap, o1Amount, kO1PageGranule, &pr);
        char bins[1536] = {};
        size_t off = 0;
        for (uint32_t i = 0; (i < pr.n_bins) && (i < O1HEAP_PROBE_MAX_BINS) && (off + 1 < sizeof(bins));
             ++i)
        {
            const O1HeapProbeBin& b = pr.bins[i];

            const size_t aoff = (arenaBase != nullptr && b.head_addr >= (size_t)arenaBase)
                                    ? (b.head_addr - (size_t)arenaBase)
                                    : ~(size_t)0;
            const uint32_t gva = (aoff == ~(size_t)0) ? 0u : (uint32_t)(arenaGuestBase + aoff);
            const int w = snprintf(bins + off, sizeof(bins) - off,
                                   " b%u=[bin=%u null=%u used=%u len=%u trunc=%u n_ge=%u head=%#llx "
                                   "min=%#llx max=%#llx gva=%08X aoff=%#llx prev=%#llx next=%#llx]",
                                   i, b.bin, b.head_null, b.head_used, b.list_len, b.truncated,
                                   b.n_ge_charge, (unsigned long long)b.head_size,
                                   (unsigned long long)b.min_size, (unsigned long long)b.max_size,
                                   gva, (unsigned long long)aoff,
                                   (unsigned long long)b.head_prev,
                                   (unsigned long long)b.head_next);
            if (w <= 0 || (size_t)w >= sizeof(bins) - off)
                break;
            off += (size_t)w;
        }

        mcla::gpu::T44WipeTotalsLine(n);
        MCLA_LOG_ERROR("PHYS-BINPROBE #{} charge={:#x} valid={} gran_ok={} charge_ok={} start_bin={} "
                       "bits_ge_start={} hops={} cap_would_fire={} found_bin={} found_size={:#x} "
                       "probe_av={} n_bins={}{} caller_rva={:#x}",
                       n, pr.charge, pr.valid, pr.granularity_ok, pr.charge_ok, pr.start_bin,
                       pr.bits_at_or_above_start, pr.hops, pr.cap_would_fire, pr.found_bin,
                       pr.found_size, pr.probe_av, pr.n_bins, bins, CallerRva(callerRa));
    }

    constexpr uint64_t kPhysStateEvery = 1000;
    constexpr uint64_t kPhysStateHead = 8;
    std::atomic<uint64_t> g_physStateSeq{0};

    void NotePhysLive(uint64_t stateSeq);

    void EmitPhysState(size_t size, size_t align, void *callerRa)
    {
        const uint64_t seq = g_physStateSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        if (seq <= kPhysStateHead || (seq % kPhysStateEvery) == 0)
            PhysStateRow(size, align, seq, callerRa);

        static const bool s_physLiveOn = [] { const char *e = std::getenv("MCLA_PHYS_LIVE"); return e && e[0] == '1'; }();
        if (s_physLiveOn) NotePhysLive(seq);
    }

    std::atomic<int> g_physVerdict{-1};
    std::atomic<uint32_t> g_physLastOpt{0};

    void NotePhysVerdict(size_t amount, void *callerRa)
    {
        O1HeapInstance *const h = g_userHeap.physicalHeap;
        if (h == nullptr)
            return;
        const O1HeapDiagnostics d = HeapDiag(h);
        const uint64_t binMask = O1BinMask(h);

        PhysClassReq req;
        if (amount != 0)
        {
            req = O1ClassOf(amount);
            g_physLastOpt.store(req.opt, std::memory_order_relaxed);
        }
        else
        {
            req = {kFragmentSizeMin, g_physLastOpt.load(std::memory_order_relaxed)};
        }
        const PhysVerdictRow v = ClassifyPhysPool(d, binMask, req);
        const int verdict = (int)v.cls;
        const int prev = g_physVerdict.exchange(verdict, std::memory_order_relaxed);
        if (verdict == prev)
            return;
        MCLA_LOG_ERROR("PHYS-VERDICT-CHANGE {} -> {} why={} split={} refusals={} req_amt={:#x} "
                       "req_class={} req_frag={:#x} bin_mask={:#x} suitable={:#x} free={:#x} "
                       "free_ppm={} allocated={:#x} peak_allocated={:#x} capacity={:#x} "
                       "oom={} caller_rva={:#x}",
                       prev < 0 ? "none" : PhysVerdictName(prev), PhysVerdictName(verdict), v.why,
                       v.splitExact ? "exact" : "collapsed",
                       (unsigned long long)g_physStateSeq.load(std::memory_order_relaxed), amount,
                       (unsigned)req.opt, v.reqFrag, binMask, v.suitable, v.freeBytes, v.freePpm,
                       (uint64_t)d.allocated, (uint64_t)d.peak_allocated, (uint64_t)d.capacity,
                       (unsigned long long)d.oom_count, CallerRva(callerRa));
    }

    constexpr uint64_t kPhysPoolHead = 8;
    constexpr uint64_t kPhysPoolEvery = 200;

    constexpr size_t kPhysPoolBucketEdges[5] = {0x10000u,   0x80000u, 0x400000u,
                                                0x2000000u, (size_t)-1};
    constexpr const char* kPhysPoolBucketNames[5] = {"le64K", "le512K", "le4M", "le32M", "gt32M"};
    static_assert(kPhysPoolBucketEdges[4] == (size_t)-1, "the top bucket must be open-ended");

    struct PhysPoolCounters
    {
        std::atomic<uint64_t> attempts{0};
        std::atomic<uint64_t> served{0};
        std::atomic<uint64_t> refused{0};
        std::atomic<uint64_t> overCap{0};
        std::atomic<uint64_t> exhausted{0};
        std::atomic<uint64_t> overFrag{0};
        std::atomic<uint64_t> destroyed{0};

        std::atomic<uint64_t> classPresent{0};
        std::atomic<uint64_t> bucket[5]{};
        std::atomic<uint64_t> maxReq{0};
        std::atomic<uint64_t> maxFrag{0};

        std::atomic<uint64_t> maxServedReq{0};
        std::atomic<uint64_t> maxServedFrag{0};

        std::atomic<uint64_t> roundedOverPool{0};

        std::atomic<uint64_t> largeServed{0};
        std::atomic<uint64_t> largeRefused{0};
        std::atomic<uint64_t> largeReq{0};
        std::atomic<uint64_t> largeCharged{0};
        std::atomic<uint64_t> largeMaxReq{0};
        std::atomic<uint64_t> largeMaxFrag{0};
        std::atomic<uint64_t> seq{0};

        std::atomic<uint64_t> granfitMissed{0};

        std::atomic<uint64_t> pageN{0};
        std::atomic<uint64_t> pageReq{0};
        std::atomic<uint64_t> pageCharge{0};
        std::atomic<uint64_t> pagePow2{0};

        std::atomic<uint64_t> conCharge{0};
        std::atomic<uint64_t> conSize{0};
        std::atomic<uint64_t> alignBytes{0};
        std::atomic<uint64_t> hdrBytes{0};

        std::atomic<uint64_t> physFreedBytes{0};

        std::atomic<uint64_t> bigGuest{0};
        std::atomic<uint64_t> bigFrag{0};
        std::atomic<uint64_t> bigSize{0};
        std::atomic<uint64_t> bigSeq{0};
        std::atomic<uint32_t> bigGlr{0};
        std::atomic<uint64_t> bigRva{0};
        std::atomic<uint64_t> bigFreed{0};

        std::atomic<uint64_t> acctSeq{0};
    };
    PhysPoolCounters g_physPool;

    void PhysPoolBumpMax(std::atomic<uint64_t>& slot, uint64_t v)
    {
        uint64_t cur = slot.load(std::memory_order_relaxed);
        while (v > cur && !slot.compare_exchange_weak(cur, v, std::memory_order_relaxed))
        {
        }
    }

    inline void NotePhysAttempt()
    {
        g_physPool.attempts.fetch_add(1, std::memory_order_relaxed);
    }

    inline void NotePhysServed()
    {
        g_physPool.served.fetch_add(1, std::memory_order_relaxed);
    }

    void NotePhysAcct(size_t amount, size_t measuredFrag, size_t guestSize, size_t alignment,
                      void *callerRa)
    {
        const uint64_t seq = g_physPool.acctSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t n = g_physPool.pageN.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t pow2 = O1RoundUpPow2(amount + kO1HeapAlignment);
        const uint64_t sreq = g_physPool.pageReq.fetch_add(amount, std::memory_order_relaxed) + amount;
        const uint64_t schg =
            g_physPool.pageCharge.fetch_add(measuredFrag, std::memory_order_relaxed) + measuredFrag;
        const uint64_t spow =
            g_physPool.pagePow2.fetch_add(pow2, std::memory_order_relaxed) + pow2;

        const uint64_t con = O1ConsoleCharge(guestSize);
        const uint64_t scon = g_physPool.conCharge.fetch_add(con, std::memory_order_relaxed) + con;
        g_physPool.conSize.fetch_add(guestSize, std::memory_order_relaxed);
        g_physPool.alignBytes.fetch_add(alignment, std::memory_order_relaxed);

        g_physPool.hdrBytes.fetch_add(2u * (uint64_t)kO1HeapAlignment, std::memory_order_relaxed);
        const uint64_t resid = (measuredFrag > con) ? (uint64_t)(measuredFrag - con) : 0ull;
        if (seq > 4 && (seq % 2000) != 0)
            return;

        const O1HeapDiagnostics d = HeapDiag(g_userHeap.physicalHeap);
        const uint64_t free = (d.capacity > d.allocated) ? (d.capacity - d.allocated) : 0ull;
        MCLA_LOG_WARN("PHYS-ACCT #{} policy=page granule={:#x} n={} req={:.1f}MB charge={:.1f}MB "
                      "pow2_would_be={:.1f}MB recovered={:.1f}MB over_req_ppm={} "
                      "live={:.1f}MB cap={:.1f}MB free={:.1f}MB used_ppm={} "
                      "oom={} capped_walks={} refusals={} glr={:08X} caller_rva={:#x} "
                      "con_charge={:.1f}MB over_console_ppm={} resid={}B "
                      "align_bytes={} hdr_bytes={} freed_bytes={} big_guest={:08X} big_frag={:#x}",
                      (unsigned long long)seq, (uint64_t)kO1PageGranule, (unsigned long long)n,
                      (double)sreq / 1048576.0, (double)schg / 1048576.0, (double)spow / 1048576.0,
                      (double)(spow - schg) / 1048576.0,
                      (sreq != 0) ? (unsigned long long)((schg * 1000000ull) / sreq) : 0ull,
                      (double)d.allocated / 1048576.0, (double)d.capacity / 1048576.0,
                      (double)free / 1048576.0,
                      (d.capacity != 0)
                          ? (unsigned long long)((d.allocated * 1000000ull) / (uint64_t)d.capacity)
                          : 0ull,
                      (unsigned long long)d.oom_count, (unsigned long long)d.granular_walk_capped,
                      (unsigned long long)g_physPool.refused.load(std::memory_order_relaxed),
                      GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u,
                      CallerRva(callerRa),

                      (double)scon / 1048576.0,
                      (scon != 0) ? (unsigned long long)((schg * 1000000ull) / scon) : 0ull,
                      (unsigned long long)resid,
                      g_physPool.alignBytes.load(std::memory_order_relaxed),
                      g_physPool.hdrBytes.load(std::memory_order_relaxed),
                      g_physPool.physFreedBytes.load(std::memory_order_relaxed),
                      g_physPool.bigGuest.load(std::memory_order_relaxed),
                      g_physPool.bigFrag.load(std::memory_order_relaxed));
    }

    struct LargeRow
    {
        uint64_t req = 0;
        uint64_t charge = 0;
        uint64_t frag = 0;
        bool served = false;
    };

    void NotePhysLarge(const LargeRow &r, void *callerRa)
    {
        const uint64_t seq = g_physPool.largeServed.load(std::memory_order_relaxed) +
                             g_physPool.largeRefused.load(std::memory_order_relaxed) + 1;
        if (r.served)
        {
            g_physPool.largeServed.fetch_add(1, std::memory_order_relaxed);
            g_physPool.largeReq.fetch_add(r.req, std::memory_order_relaxed);
            g_physPool.largeCharged.fetch_add(r.charge, std::memory_order_relaxed);
            PhysPoolBumpMax(g_physPool.largeMaxReq, r.req);
            PhysPoolBumpMax(g_physPool.largeMaxFrag, r.frag);
        }
        else
        {
            g_physPool.largeRefused.fetch_add(1, std::memory_order_relaxed);
        }

        if (seq > 4 && (seq % 64) != 0)
            return;
        const uint64_t sumReq = g_physPool.largeReq.load(std::memory_order_relaxed);
        const uint64_t sumChg = g_physPool.largeCharged.load(std::memory_order_relaxed);

        const O1HeapDiagnostics d = HeapDiag(g_userHeap.physicalHeap);
        const uint64_t free = (d.capacity > d.allocated) ? (d.capacity - d.allocated) : 0ull;
        MCLA_LOG_WARN("PHYS-LARGE #{} path=granular granule={:#x} outcome={} req={:#x} charge={:#x} "
                      "frag={:#x} req_over_frag_ppm={} cum_req={} cum_charge={} cum_over_ppm={} "
                      "served={} refused={} max_req={:#x} max_frag={:#x} "
                      "pow2_class={:#x} class_over_cap={} free={:#x} cap={:#x} alloc={:#x} "
                      "capped_walks={} glr={:08X} caller_rva={:#x}",
                      (unsigned long long)seq, (uint64_t)kO1PageGranule,
                      r.served ? "served" : "refused", r.req, r.charge, r.frag,
                      (r.req != 0 && r.frag != 0)
                          ? (unsigned long long)((r.req * 1000000ull) / r.frag)
                          : 0ull,
                      (unsigned long long)sumReq, (unsigned long long)sumChg,
                      (sumReq != 0) ? (unsigned long long)((sumChg * 1000000ull) / sumReq) : 0ull,
                      (unsigned long long)g_physPool.largeServed.load(std::memory_order_relaxed),
                      (unsigned long long)g_physPool.largeRefused.load(std::memory_order_relaxed),
                      g_physPool.largeMaxReq.load(std::memory_order_relaxed),
                      g_physPool.largeMaxFrag.load(std::memory_order_relaxed),
                      O1RoundUpPow2(r.req + kO1HeapAlignment),
                      (d.capacity != 0 && O1RoundUpPow2(r.req + kO1HeapAlignment) > (size_t)d.capacity)
                          ? 1u
                          : 0u,
                      free, (uint64_t)d.capacity, (uint64_t)d.allocated,
                      (unsigned long long)d.granular_walk_capped,
                      GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u,
                      CallerRva(callerRa));
    }

    void CheckGranularBlock(const char *phase, size_t amount, size_t charge, void *rawPtr,
                            uint8_t *arenaBase, size_t arenaSize, O1HeapInstance *heap, void *callerRa);
    std::atomic<uint32_t> g_granBad{0};

    void NotePhysPoolFull(size_t amount, void* callerRa)
    {
        O1HeapInstance *const h = g_userHeap.physicalHeap;
        const O1HeapDiagnostics d = HeapDiag(h);
        const PhysClassReq req = O1ClassOf(amount);
        const PhysVerdictRow v = ClassifyPhysPool(d, O1BinMask(h), req);
        const bool overCap = (d.capacity != 0) && (req.frag > (size_t)d.capacity);

        if (overCap && (d.capacity > d.allocated) &&
            (v.freeBytes >= (uint64_t)(amount + kO1HeapAlignment)))
        {
            g_physPool.roundedOverPool.fetch_add(1, std::memory_order_relaxed);
        }

        const size_t pfrag = O1GranularCharge(amount);
        const bool pageFits = (v.freeBytes >= (uint64_t)pfrag);
        if (pageFits && (v.freeBytes < (uint64_t)req.frag))
        {
            g_physPool.granfitMissed.fetch_add(1, std::memory_order_relaxed);
        }

        g_physPool.refused.fetch_add(1, std::memory_order_relaxed);
        switch (v.cls)
        {
            case PhysVerdict::Exhausted:
                g_physPool.exhausted.fetch_add(1, std::memory_order_relaxed);
                if (overCap)
                    g_physPool.overCap.fetch_add(1, std::memory_order_relaxed);
                for (unsigned b = 0; b < 5; ++b)
                {
                    if (amount <= kPhysPoolBucketEdges[b])
                    {
                        g_physPool.bucket[b].fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                PhysPoolBumpMax(g_physPool.maxReq, amount);
                PhysPoolBumpMax(g_physPool.maxFrag, req.frag);
                break;
            case PhysVerdict::OverFragmented:
                g_physPool.overFrag.fetch_add(1, std::memory_order_relaxed);
                break;

            case PhysVerdict::Healthy:
                g_physPool.classPresent.fetch_add(1, std::memory_order_relaxed);
                break;

            default:
                g_physPool.destroyed.fetch_add(1, std::memory_order_relaxed);
                break;
        }

        const uint64_t seq = g_physPool.seq.fetch_add(1, std::memory_order_relaxed) + 1;
        if (seq > kPhysPoolHead && (seq % kPhysPoolEvery) != 0)
            return;
        const uint64_t mreq = g_physPool.maxReq.load(std::memory_order_relaxed);
        const uint64_t mfrag = g_physPool.maxFrag.load(std::memory_order_relaxed);

        const uint64_t sumLgReq = g_physPool.largeReq.load(std::memory_order_relaxed);
        const uint64_t sumLgChg = g_physPool.largeCharged.load(std::memory_order_relaxed);
        MCLA_LOG_ERROR("PHYS-POOL-FULL #{} model=console-512MiB cap_model={:#x} cap_o1={:#x} "
                       "attempts={} served={} refused={} full={} over_cap={} over_frag={} "
                       "destroyed={} class_present={} "
                       "buckets=[{}={} {}={} {}={} {}={} {}={}] max_refused={:#x} "
                       "max_refused_frag={:#x} frag_of_cap_ppm={} rounded_over_pool={} "
                       "max_served={:#x} max_served_frag={:#x} gran={} large_served={} "
                       "large_refused={} large_req={} large_charge={} large_over_req_ppm={} "
                       "large_max_req={:#x} large_max_frag={:#x} gran_bad={} capped_walks={} "
                       "granfit_missed={} pfrag={:#x} page_fits={} "
                       "page_n={} page_req={:.1f}MB page_charge={:.1f}MB "
                       "page_pow2_would_be={:.1f}MB page_over_req_ppm={} "
                       "con_charge={:.1f}MB over_console_ppm={} resid={}B "
                       "align_bytes={} hdr_bytes={} freed_bytes={} big_guest={:08X} big_frag={:#x} "
                       "big_freed={} big_seq={} "
                       "req_class={} free={:#x} "
                       "verdict={} glr={:08X} caller_rva={:#x}",
                       (unsigned long long)seq, (uint64_t)mcla::kernel::kConsolePhysicalBytes,
                       (uint64_t)d.capacity,
                       g_physPool.attempts.load(std::memory_order_relaxed),
                       g_physPool.served.load(std::memory_order_relaxed),
                       g_physPool.refused.load(std::memory_order_relaxed),
                       g_physPool.exhausted.load(std::memory_order_relaxed),
                       g_physPool.overCap.load(std::memory_order_relaxed),
                       g_physPool.overFrag.load(std::memory_order_relaxed),
                       g_physPool.destroyed.load(std::memory_order_relaxed),

                       g_physPool.classPresent.load(std::memory_order_relaxed),
                       kPhysPoolBucketNames[0],
                       g_physPool.bucket[0].load(std::memory_order_relaxed),
                       kPhysPoolBucketNames[1],
                       g_physPool.bucket[1].load(std::memory_order_relaxed),
                       kPhysPoolBucketNames[2],
                       g_physPool.bucket[2].load(std::memory_order_relaxed),
                       kPhysPoolBucketNames[3],
                       g_physPool.bucket[3].load(std::memory_order_relaxed),
                       kPhysPoolBucketNames[4],
                       g_physPool.bucket[4].load(std::memory_order_relaxed), mreq, mfrag,
                       (d.capacity != 0)
                           ? (unsigned long long)((mfrag * 1000000ull) / (uint64_t)d.capacity)
                           : 0ull,
                       g_physPool.roundedOverPool.load(std::memory_order_relaxed),
                       g_physPool.maxServedReq.load(std::memory_order_relaxed),
                       g_physPool.maxServedFrag.load(std::memory_order_relaxed),
                       (uint64_t)kO1PageGranule,
                       (unsigned long long)g_physPool.largeServed.load(std::memory_order_relaxed),
                       (unsigned long long)g_physPool.largeRefused.load(std::memory_order_relaxed),
                       (unsigned long long)sumLgReq, (unsigned long long)sumLgChg,
                       (sumLgReq != 0)
                           ? (unsigned long long)((sumLgChg * 1000000ull) / sumLgReq)
                           : 0ull,
                       g_physPool.largeMaxReq.load(std::memory_order_relaxed),
                       g_physPool.largeMaxFrag.load(std::memory_order_relaxed),
                       (unsigned)g_granBad.load(std::memory_order_relaxed),
                       (unsigned long long)d.granular_walk_capped,

                       (unsigned long long)g_physPool.granfitMissed.load(std::memory_order_relaxed),
                       (uint64_t)pfrag, pageFits ? 1u : 0u,
                       (unsigned long long)g_physPool.pageN.load(std::memory_order_relaxed),
                       (double)g_physPool.pageReq.load(std::memory_order_relaxed) / 1048576.0,
                       (double)g_physPool.pageCharge.load(std::memory_order_relaxed) / 1048576.0,
                       (double)g_physPool.pagePow2.load(std::memory_order_relaxed) / 1048576.0,
                       (g_physPool.pageReq.load(std::memory_order_relaxed) != 0)
                           ? (unsigned long long)((g_physPool.pageCharge.load(std::memory_order_relaxed) *
                                                   1000000ull) /
                                                  g_physPool.pageReq.load(std::memory_order_relaxed))
                           : 0ull,

                       (double)g_physPool.conCharge.load(std::memory_order_relaxed) / 1048576.0,
                       (g_physPool.conCharge.load(std::memory_order_relaxed) != 0)
                           ? (unsigned long long)((g_physPool.pageCharge.load(std::memory_order_relaxed) *
                                                   1000000ull) /
                                                  g_physPool.conCharge.load(std::memory_order_relaxed))
                           : 0ull,
                       (g_physPool.pageCharge.load(std::memory_order_relaxed) >
                        g_physPool.conCharge.load(std::memory_order_relaxed))
                           ? (unsigned long long)(g_physPool.pageCharge.load(std::memory_order_relaxed) -
                                                  g_physPool.conCharge.load(std::memory_order_relaxed))
                           : 0ull,
                       g_physPool.alignBytes.load(std::memory_order_relaxed),
                       g_physPool.hdrBytes.load(std::memory_order_relaxed),
                       g_physPool.physFreedBytes.load(std::memory_order_relaxed),
                       g_physPool.bigGuest.load(std::memory_order_relaxed),
                       g_physPool.bigFrag.load(std::memory_order_relaxed),
                       g_physPool.bigFreed.load(std::memory_order_relaxed),
                       (unsigned long long)g_physPool.bigSeq.load(std::memory_order_relaxed),
                       (unsigned)req.opt, (uint64_t)v.freeBytes, PhysVerdictName((int)v.cls),
                       GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u,
                       CallerRva(callerRa));
    }

    constexpr uint32_t kPhysLiveHits = 8;
    constexpr uint64_t kPhysLiveChunk = 1ull << 20;

    constexpr uint64_t kPhysLiveBudget = 16ull << 20;

    constexpr uint32_t kPhysLiveCtlMz = 0x4D5A9000u;
    constexpr uint32_t kPhysLiveCtlOri = 0x61286772u;

    constexpr uint64_t kPhysLiveStart = mcla::kernel::kNullGuardBytes;

    struct PhysLiveRegion
    {
        uint64_t lo, hi;
    };
    static constexpr PhysLiveRegion kPhysLiveRegions[] = {
        { PPC_IMAGE_BASE, PPC_IMAGE_BASE + PPC_IMAGE_SIZE },
        { 0x8E000000ull, 0x8F400000ull },
        { mcla::kernel::kPhysArenaBeginVa, mcla::kernel::kPhysArenaEndVa },
        { mcla::kernel::kUserHeapArenaVa, mcla::kernel::kUserHeapArenaEnd },
        { kPhysLiveStart, mcla::kernel::kUserHeapArenaVa },
        { mcla::kernel::kUserHeapArenaEnd, PPC_IMAGE_BASE },
        { PPC_IMAGE_BASE + PPC_IMAGE_SIZE, 0x8E000000ull },
        { 0x8F400000ull, mcla::kernel::kPhysArenaBeginVa },
        { mcla::kernel::kPhysArenaEndVa, 0x100000000ull },
    };
    std::atomic<uint64_t> g_physLiveRefs{0};
    std::atomic<uint64_t> g_physLivePoolRefs{0};
    std::atomic<uint64_t> g_physLiveCtl{0};
    std::atomic<uint64_t> g_physLivePass{0};
    std::atomic<uint64_t> g_physLiveHits[kPhysLiveHits]{};
    std::atomic<uint32_t> g_physLiveNHits{0};

    void NotePhysLive(uint64_t stateSeq)
    {
        const uint64_t g = g_physPool.bigGuest.load(std::memory_order_relaxed);
        if (g == 0 || g > 0xFFFFFFFFull)
            return;
        const uint32_t target = (uint32_t)g;
        const uint8_t *const base = mcla::kernel::GuestMemoryHeap::Instance().Base();
        const uint64_t winSz = mcla::kernel::GuestMemoryHeap::Instance().Size();
        if (base == nullptr || winSz < 8)
            return;

        const uint64_t frag = g_physPool.bigFrag.load(std::memory_order_relaxed);
        uint64_t regHit = 0, regTotal = 0;
        for (const void *p : LivePhysAllocs())
        {
            regTotal++;

            const uint64_t pv = mcla::kernel::g_memory.MapVirtual(p);
            if (pv >= target && pv < (target + (frag != 0 ? frag : 1ull)))
                regHit++;
        }

        static std::atomic<uint64_t> cursor{kPhysLiveRegions[0].lo};
        static std::atomic<uint32_t> cursorRgn{0};
        static std::atomic<uint64_t> sweptFor{0};
        static std::atomic<uint64_t> passScanned{0};
        constexpr uint32_t kRgnN = (uint32_t)(sizeof(kPhysLiveRegions) / sizeof(kPhysLiveRegions[0]));
        if (sweptFor.load(std::memory_order_relaxed) != g)
        {

            cursorRgn.store(0, std::memory_order_relaxed);
            cursor.store(kPhysLiveRegions[0].lo, std::memory_order_relaxed);
            sweptFor.store(g, std::memory_order_relaxed);
            g_physLiveRefs.store(0, std::memory_order_relaxed);
            g_physLivePoolRefs.store(0, std::memory_order_relaxed);
            g_physLiveCtl.store(0, std::memory_order_relaxed);
            g_physLivePass.store(0, std::memory_order_relaxed);
            g_physLiveNHits.store(0, std::memory_order_relaxed);
            passScanned.store(0, std::memory_order_relaxed);
        }
        uint32_t rgn = cursorRgn.load(std::memory_order_relaxed);
        uint64_t pos = cursor.load(std::memory_order_relaxed);
        uint64_t scanned = 0, refs = 0, poolRefs = 0, ctl = 0;
        uint64_t hits[kPhysLiveHits];
        uint32_t nHits = 0;
        static uint8_t chunk[kPhysLiveChunk];
        const uint64_t poolLo = mcla::kernel::kPhysArenaBeginVa;
        const uint64_t poolHi = mcla::kernel::kPhysArenaEndVa;
        bool complete = false;

        const auto be = [](uint32_t v) {
            return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
        };

        while (scanned < kPhysLiveBudget)
        {
            const PhysLiveRegion &R = kPhysLiveRegions[rgn];
            const uint64_t hi = (R.hi < winSz) ? R.hi : winSz;
            if (pos < R.lo)
                pos = R.lo;
            if ((pos + 8) > hi)
            {

                rgn++;
                if (rgn == kRgnN)
                {
                    rgn = 0;
                    pos = kPhysLiveRegions[0].lo;
                    complete = true;
                    break;
                }
                pos = kPhysLiveRegions[rgn].lo;
                continue;
            }
            const uint64_t room = hi - pos;
            const uint64_t n = (room < kPhysLiveChunk) ? room : kPhysLiveChunk;
            std::memcpy(chunk, base + pos, (size_t)n);
            for (uint64_t off = 0; (off + 8) <= n; off += 8)
            {
                uint64_t w;
                std::memcpy(&w, chunk + off, sizeof(w));
                const uint32_t d[2] = {be((uint32_t)w), be((uint32_t)(w >> 32))};
                for (unsigned k = 0; k < 2; ++k)
                {
                    if (d[k] == target)
                    {
                        refs++;

                        const uint64_t at = pos + off + (uint64_t)k * 4u;
                        if (at >= poolLo && at < poolHi)
                            poolRefs++;
                        if (nHits < kPhysLiveHits)
                            hits[nHits++] = at;
                    }
                    else if (d[k] == kPhysLiveCtlMz || d[k] == kPhysLiveCtlOri)
                        ctl++;
                }
            }
            pos += n;
            scanned += n;
        }

        if (!complete)
        {
            const PhysLiveRegion &R = kPhysLiveRegions[rgn];
            const uint64_t hi = (R.hi < winSz) ? R.hi : winSz;
            if ((pos + 8) > hi)
            {
                rgn++;
                if (rgn == kRgnN)
                {
                    rgn = 0;
                    pos = kPhysLiveRegions[0].lo;
                    complete = true;
                }
                else
                    pos = kPhysLiveRegions[rgn].lo;
            }
        }

        uint64_t pass = g_physLivePass.load(std::memory_order_relaxed);
        uint64_t showRefs, showPoolRefs, showCtl;
        if (complete)
        {
            pass++;
            g_physLivePass.store(pass, std::memory_order_relaxed);

            showRefs = g_physLiveRefs.load(std::memory_order_relaxed) + refs;
            showPoolRefs = g_physLivePoolRefs.load(std::memory_order_relaxed) + poolRefs;
            showCtl = g_physLiveCtl.load(std::memory_order_relaxed) + ctl;
            g_physLiveRefs.store(0, std::memory_order_relaxed);
            g_physLivePoolRefs.store(0, std::memory_order_relaxed);
            g_physLiveCtl.store(0, std::memory_order_relaxed);
            passScanned.store(0, std::memory_order_relaxed);
        }
        else
        {
            g_physLiveRefs.fetch_add(refs, std::memory_order_relaxed);
            g_physLivePoolRefs.fetch_add(poolRefs, std::memory_order_relaxed);
            g_physLiveCtl.fetch_add(ctl, std::memory_order_relaxed);
            passScanned.fetch_add(scanned, std::memory_order_relaxed);
            showRefs = g_physLiveRefs.load(std::memory_order_relaxed);
            showPoolRefs = g_physLivePoolRefs.load(std::memory_order_relaxed);
            showCtl = g_physLiveCtl.load(std::memory_order_relaxed);
        }
        cursorRgn.store(rgn, std::memory_order_relaxed);
        cursor.store(pos, std::memory_order_relaxed);

        uint32_t n = g_physLiveNHits.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < nHits && n < kPhysLiveHits; ++i)
            g_physLiveHits[n++].store(hits[i], std::memory_order_relaxed);
        g_physLiveNHits.store(n, std::memory_order_relaxed);

        MCLA_LOG_ERROR("PHYS-LIVE #{} state_seq={} block_guest={:08X} frag={:#x} size={:#x} "
                       "alloc_seq={} caller_rva={:#x} glr={:08X} freed={} reg_hit={} reg_total={} "
                       "guest_refs={} pool_refs={} ctl={} scanned={:.1f}MB sweep_ppm={} complete={} pass={} "
                       "hits={} hit0={:08X} hit1={:08X} hit2={:08X}",
                       (unsigned long long)stateSeq, (unsigned long long)stateSeq, target, frag,
                       g_physPool.bigSize.load(std::memory_order_relaxed),
                       (unsigned long long)g_physPool.bigSeq.load(std::memory_order_relaxed),
                       g_physPool.bigRva.load(std::memory_order_relaxed),
                       g_physPool.bigGlr.load(std::memory_order_relaxed),
                       g_physPool.bigFreed.load(std::memory_order_relaxed),
                       (unsigned long long)regHit, (unsigned long long)regTotal,
                       (unsigned long long)showRefs,
                       (unsigned long long)showPoolRefs,
                       (unsigned long long)showCtl,
                       (double)scanned / 1048576.0,
                       (winSz != 0)
                           ? (unsigned long long)((passScanned.load(std::memory_order_relaxed) * 1000000ull) /
                                                  winSz)
                           : 0ull,
                       complete ? 1u : 0u, (unsigned long long)pass,
                       g_physLiveNHits.load(std::memory_order_relaxed),
                       g_physLiveHits[0].load(std::memory_order_relaxed),
                       g_physLiveHits[1].load(std::memory_order_relaxed),
                       g_physLiveHits[2].load(std::memory_order_relaxed));
    }

    void CheckHeapHeader(const char *phase, size_t reqSize, O1HeapInstance *h, void *callerRa)
    {
        if (h == nullptr || g_hdrGoldenCap == 0)
            return;

        const O1HeapDiagnostics d = HeapDiag(h);
        if (d.capacity == g_hdrGoldenCap && d.allocated <= g_hdrGoldenCap &&
            d.peak_allocated <= g_hdrGoldenCap)
            return;
        static std::atomic<uint32_t> s_hdrBad{0};
        const uint32_t n = s_hdrBad.fetch_add(1) + 1;
        if (n <= 8 || (n % 500) == 0)
        {
            uint32_t glr = 0;
            if (const PPCContext *c = GetPPCContext())
                glr = static_cast<uint32_t>(c->lr);
            MCLA_LOG_ERROR("F370-HEAP-HDR #{} phase={} subj={:#x} cap={:#x} want_cap={:#x} "
                           "used={:#x} peak={:#x} oom={} hdr_off={:#x} glr={:08X} caller_rva={:#x}",
                           n, phase, reqSize, d.capacity, g_hdrGoldenCap, d.allocated,
                           d.peak_allocated, static_cast<unsigned long long>(d.oom_count),
                           g_hdrArena ? static_cast<unsigned>(reinterpret_cast<uint8_t *>(h) -
                                                                   g_hdrArena)
                                      : 0u,
                           glr, CallerRva(callerRa));

            auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
            void *re = gm.Translate(mcla::kernel::kUserHeapArenaVa);
            uint8_t raw[40] = {};
            const bool got = gm.ReadBytes(mcla::kernel::kUserHeapArenaVa, raw, static_cast<uint32_t>(sizeof(raw)));
            uint8_t phys[40] = {};
            const bool gotPhys =
                gm.ReadBytes(mcla::kernel::kPhysArenaBeginVa, phys, static_cast<uint32_t>(sizeof(phys)));
            char hex[sizeof(raw) * 2 + 1] = {};
            char asc[sizeof(raw) + 1] = {};
            for (size_t k = 0; k < sizeof(raw); ++k)
            {
                std::snprintf(&hex[k * 2], 3, "%02x", raw[k]);
                asc[k] = (raw[k] >= 32 && raw[k] < 127) ? static_cast<char>(raw[k]) : '.';
            }
            asc[sizeof(raw)] = 0;
            MCLA_LOG_ERROR("F373-HEAP-RAW #{} phase={} base={:p} retrans={:p} moved={} "
                           "read_ok={} phys_read_ok={} phys_same={} hex={} ascii='{}'",
                           n, phase, (void *)g_hdrArena, re, re != (void *)g_hdrArena, got,
                           gotPhys, got && gotPhys && std::memcmp(raw, phys, sizeof(raw)) == 0,
                           hex, asc);
        }
    }
}

namespace
{
    struct TempFragRead { bool ok; uint64_t w[6]; };
    static TempFragRead TempReadFrag(const void *p)
    {
        TempFragRead r{};
        __try { const uint64_t *q = static_cast<const uint64_t *>(p); for (int i = 0; i < 6; ++i) r.w[i] = q[i]; r.ok = true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { r.ok = false; }
        return r;
    }
    static void TempUserBinWalk(O1HeapInstance *h, size_t cap)
    {
        if (h == nullptr) return;
        const uint8_t *inst = reinterpret_cast<const uint8_t *>(h);
        const uint64_t mask = O1BinMask(h);
        MCLA_LOG_ERROR("TEMP-BINWALK inst={:p} arena={:p} cap={:#x} mask={:#x}", (const void *)inst, (void *)g_hdrArena, (uint64_t)cap, mask);
        for (int i = 0; i < 64; ++i)
        {
            const uint64_t head = *reinterpret_cast<const uint64_t *>(inst + i * 8);
            if (head == 0 && !((mask >> i) & 1)) continue;
            const TempFragRead f = TempReadFrag(reinterpret_cast<const void *>(head));
            const bool inArena = head >= (uint64_t)(uintptr_t)g_hdrArena && head < (uint64_t)(uintptr_t)g_hdrArena + cap;
            MCLA_LOG_ERROR("TEMP-BINWALK bin={} maskbit={} head={:#x} inArena={} readable={} next={:#x} prev={:#x} size={:#x} used={:#x} nfree={:#x} pfree={:#x} guestOff={:#x}",
                           i, (unsigned)((mask >> i) & 1), head, inArena, f.ok, f.w[0], f.w[1], f.w[2], f.w[3], f.w[4], f.w[5],
                           (uint64_t)(head - (uint64_t)(uintptr_t)g_hdrArena));
        }
    }
}

namespace
{
    struct ArenaAcct
    {
        std::atomic<uint64_t> events{0};
        std::atomic<uint64_t> nAlloc{0};
        std::atomic<uint64_t> nFree{0};
        std::atomic<uint64_t> reqBytes{0};
        std::atomic<uint64_t> fragBytes{0};
        std::atomic<uint64_t> freeBytes{0};
        std::atomic<uint64_t> liveBytes{0};
        std::atomic<uint64_t> peakLive{0};
        std::atomic<uint64_t> nullAlloc{0};
        std::atomic<uint64_t> rejFree{0};
    };
    ArenaAcct g_acct[2];

    constexpr uint64_t kAcctSummaryEvery = 20000;

    inline double AcctMb(uint64_t b)
    {
        return static_cast<double>(b) / (1024.0 * 1024.0);
    }

    size_t FragFootprint(const void *livePtr)
    {
        const auto *hdr = reinterpret_cast<const FragHeaderProbe *>(
            static_cast<const uint8_t *>(livePtr) - kO1HeapAlignment);
        return hdr->size;
    }

    struct CallerBucket
    {
        std::atomic<uint64_t> key{0};
        std::atomic<uint64_t> n{0};
        std::atomic<uint64_t> req{0};
        std::atomic<uint64_t> frag{0};
    };
    constexpr uint32_t kCallerSlots = 64;

    constexpr uint32_t kCallerTop = 8;
    static_assert(kCallerSlots >= kCallerTop,
                  "F-640: the printed top-N is kCallerSlots (all claimed slots), not kCallerTop; "
                  "this assert exists only to keep the old constant referenced and self-describing");
    struct CallerCensus
    {
        std::atomic<uint64_t> n{0};
        std::atomic<uint64_t> distinct{0};
        std::atomic<uint64_t> overflow{0};
        CallerBucket slot[kCallerSlots];
    };
    CallerCensus g_callers[2];

    constexpr uint32_t kDefAlignSentinel = 0xFFFFFFFFu;
    struct DefAlignAcct
    {
        std::atomic<uint64_t> n{0};
        std::atomic<uint64_t> frag{0};
        std::atomic<uint64_t> req{0};
    };
    DefAlignAcct g_defAlign[2];

    struct DefAlignSite
    {
        uint64_t req;
        uint64_t frag;
        uint32_t rva;
        uint32_t glr;
    };
    constexpr uint32_t kDefAlignSlots = 8;
    struct DefAlignRing
    {
        std::atomic<uint32_t> n{0};
        std::atomic<uint32_t> shown{0};
        DefAlignSite slot[kDefAlignSlots];
    };
    DefAlignRing g_defAlignRing[2];

    void CensusAlloc(uint32_t arena, void *ra, uint64_t req, uint64_t frag, uint32_t alignment)
    {
        CallerCensus &t = g_callers[arena];
        const uint32_t rva = (uint32_t)CallerRva(ra);
        const uint32_t glr = GetPPCContext() ? (uint32_t)GetPPCContext()->lr : 0u;
        t.n.fetch_add(1, std::memory_order_relaxed);
        if (alignment == kDefAlignSentinel)
        {

            DefAlignAcct &da = g_defAlign[arena];
            da.n.fetch_add(1, std::memory_order_relaxed);
            da.frag.fetch_add(frag, std::memory_order_relaxed);
            da.req.fetch_add(req, std::memory_order_relaxed);

            DefAlignRing &dr = g_defAlignRing[arena];
            const uint32_t dn = dr.n.fetch_add(1, std::memory_order_relaxed) + 1;
            if (dn <= kDefAlignSlots)
            {
                DefAlignSite &ds = dr.slot[dn - 1];
                ds.req = req;
                ds.frag = frag;
                ds.rva = (uint32_t)CallerRva(ra);
                ds.glr = glr;
                dr.shown.store(dn, std::memory_order_relaxed);
            }
        }
        const uint64_t key = (static_cast<uint64_t>(rva) << 32) | glr;
        if (key == 0)
        {

            t.overflow.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        for (uint32_t i = 0; i < kCallerSlots; ++i)
        {
            CallerBucket &b = t.slot[i];
            uint64_t k = b.key.load(std::memory_order_relaxed);
            if (k == key)
            {
                b.n.fetch_add(1, std::memory_order_relaxed);
                b.req.fetch_add(req, std::memory_order_relaxed);
                b.frag.fetch_add(frag, std::memory_order_relaxed);
                return;
            }
            if (k == 0)
            {
                uint64_t expect = 0;
                if (b.key.compare_exchange_strong(expect, key, std::memory_order_relaxed,
                                                  std::memory_order_relaxed))
                {
                    t.distinct.fetch_add(1, std::memory_order_relaxed);
                    b.n.fetch_add(1, std::memory_order_relaxed);
                    b.req.fetch_add(req, std::memory_order_relaxed);
                    b.frag.fetch_add(frag, std::memory_order_relaxed);
                    return;
                }

                if (b.key.load(std::memory_order_relaxed) == key)
                {
                    b.n.fetch_add(1, std::memory_order_relaxed);
                    b.req.fetch_add(req, std::memory_order_relaxed);
                    b.frag.fetch_add(frag, std::memory_order_relaxed);
                    return;
                }
            }
        }
        t.overflow.fetch_add(1, std::memory_order_relaxed);
    }

    std::atomic<uint32_t> g_censusBlock{0};

    void CensusTop(uint32_t arena)
    {
        CallerCensus &t = g_callers[arena];

        char symBuf[288];
        const uint64_t n = t.n.load(std::memory_order_relaxed);
        const uint64_t overflow = t.overflow.load(std::memory_order_relaxed);
        const uint32_t block = g_censusBlock.fetch_add(1, std::memory_order_relaxed) + 1;
        const char *arenaName = (arena == kArenaPhys) ? "phys" : "user";

        uint32_t idx[kCallerSlots];
        for (uint32_t i = 0; i < kCallerSlots; ++i)
            idx[i] = i;
        for (uint32_t i = 0; i < kCallerSlots; ++i)
        {
            uint32_t best = i;
            for (uint32_t j = i + 1; j < kCallerSlots; ++j)
            {
                const uint64_t a = t.slot[idx[j]].n.load(std::memory_order_relaxed);
                const uint64_t b = t.slot[idx[best]].n.load(std::memory_order_relaxed);
                if (a > b)
                    best = j;
            }
            const uint32_t tmp = idx[i];
            idx[i] = idx[best];
            idx[best] = tmp;
        }

        uint64_t attributed = 0;
        uint32_t claimed = 0;
        for (uint32_t i = 0; i < kCallerSlots; ++i)
        {
            if (t.slot[i].key.load(std::memory_order_relaxed) == 0)
                continue;
            ++claimed;
            attributed += t.slot[i].n.load(std::memory_order_relaxed);
        }

        const CallerBucket &b0 = t.slot[idx[0]];
        const uint64_t top1 = b0.n.load(std::memory_order_relaxed);
        const uint64_t top1key = b0.key.load(std::memory_order_relaxed);

        const DefAlignAcct &da = g_defAlign[arena];
        const uint64_t dan = da.n.load(std::memory_order_relaxed);
        const uint32_t daShown = g_defAlignRing[arena].shown.load(std::memory_order_relaxed);
        MCLA_LOG_WARN("HEAPLEAK-TOP arena={} block={} SUM n={} distinct={} overflow={} top1_ppm={} "
                      "top1_rva={:#x} top1_glr={:08X} rows={}/{} attributed={} unattributed={} "
                      "attributed_ppm={} acct_ok={} saturated={} "
                      "defalign_n={} defalign_frag={:.1f}MB defalign_req={:.1f}MB "
                      "defalign_mean={}B defalign_rows={}/{}",
                      arenaName, block, n,
                      (unsigned long long)t.distinct.load(std::memory_order_relaxed),
                      (unsigned long long)overflow,
                      n ? (unsigned long long)((top1 * 1000000ull) / n) : 0ull,
                      (unsigned)(top1key >> 32), (unsigned)(top1key & 0xFFFFFFFFu), claimed,
                      (unsigned)kCallerSlots, (unsigned long long)attributed,
                      (unsigned long long)overflow,
                      n ? (unsigned long long)((attributed * 1000000ull) / n) : 0ull,
                      (attributed + overflow >= n) ? 1 : 0,
                      (claimed >= kCallerSlots) ? 1 : 0,
                      (unsigned long long)dan,
                      AcctMb(da.frag.load(std::memory_order_relaxed)),
                      AcctMb(da.req.load(std::memory_order_relaxed)),
                      dan ? (unsigned long long)(da.frag.load(std::memory_order_relaxed) / dan) : 0ull,
                      (unsigned)daShown, (unsigned long long)dan);

        if (dan != 0)
        {
            for (uint32_t i = 0; i < kDefAlignSlots; ++i)
            {
                if (i >= daShown)
                    break;
                const DefAlignSite &ds = g_defAlignRing[arena].slot[i];
                const char *sym = HostSymbol(ds.rva, symBuf, sizeof(symBuf));
                MCLA_LOG_WARN("HEAPLEAK-TOP arena={} block={} DEFLIGN i={} rva={:#x} glr={:08X} "
                              "sym={} n=1 req={:.1f}MB frag={:.1f}MB infl={:.3f} of_n={}",
                              arenaName, block, i + 1, ds.rva, ds.glr, sym, AcctMb(ds.req),
                              AcctMb(ds.frag),
                              ds.req ? static_cast<double>(ds.frag) / (double)ds.req : 0.0,
                              (unsigned long long)dan);
            }
        }

        uint32_t rank = 0;
        for (uint32_t i = 0; i < kCallerSlots; ++i)
        {
            const uint32_t slot = idx[i];
            const CallerBucket &b = t.slot[slot];
            const uint64_t k = b.key.load(std::memory_order_relaxed);
            if (k == 0)
                continue;
            ++rank;
            const uint64_t bn = b.n.load(std::memory_order_relaxed);
            const uint64_t bq = b.req.load(std::memory_order_relaxed);
            const uint64_t bf = b.frag.load(std::memory_order_relaxed);
            const uint32_t brva = (uint32_t)(k >> 32);
            const uint32_t bglr = (uint32_t)(k & 0xFFFFFFFFu);
            const char *sym = HostSymbol(brva, symBuf, sizeof(symBuf));
            MCLA_LOG_WARN("HEAPLEAK-TOP arena={} block={} rank={} slot={} rva={:#x} glr={:08X} "
                          "sym={} n={} req={:.1f}MB frag={:.1f}MB infl={:.3f} "
                          "arena_n={} unattributed={}",
                          arenaName, block, rank, slot, brva, bglr, sym,
                          (unsigned long long)bn, AcctMb(bq), AcctMb(bf),
                          bq ? static_cast<double>(bf) / (double)bq : 0.0, (unsigned long long)n,
                          (unsigned long long)overflow);
        }
    }

    void AcctSummary(ArenaAcct &a, uint32_t arena, O1HeapInstance *inst)
    {
        const uint64_t e = a.events.fetch_add(1, std::memory_order_relaxed) + 1;
        if (e > 2 && (e % kAcctSummaryEvery) != 0)
            return;
        const O1HeapDiagnostics d = HeapDiag(inst);
        const HeapSite *s = NewestSite(arena);

        MCLA_LOG_WARN("HEAPLEAK-SUM arena={} #{} nalloc={} nfree={} req={:.1f}MB "
                      "frag={:.1f}MB freed={:.1f}MB live={:.1f}MB peak={:.1f}MB null={} "
                      "rej_free={} o1_alloc={:.1f}MB o1_peak={:.1f}MB cap={:.1f}MB "
                      "o1_free={:.1f}MB bin_mask={:#x} oom={} "
                      "last_site_rva={:#x} last_site_lr={:08X} last_site_sz={:#x}",
                      arena == kArenaPhys ? "phys" : "user", e,
                      a.nAlloc.load(std::memory_order_relaxed),
                      a.nFree.load(std::memory_order_relaxed),
                      AcctMb(a.reqBytes.load(std::memory_order_relaxed)),
                      AcctMb(a.fragBytes.load(std::memory_order_relaxed)),
                      AcctMb(a.freeBytes.load(std::memory_order_relaxed)),
                      AcctMb(a.liveBytes.load(std::memory_order_relaxed)),
                      AcctMb(a.peakLive.load(std::memory_order_relaxed)),
                      a.nullAlloc.load(std::memory_order_relaxed),
                      a.rejFree.load(std::memory_order_relaxed), AcctMb(d.allocated),
                      AcctMb(d.peak_allocated), AcctMb(d.capacity),
                      AcctMb(d.capacity > d.allocated ? d.capacity - d.allocated : 0),
                      O1BinMask(inst), (unsigned long long)d.oom_count, s ? s->rva : 0u,
                      s ? s->glr : 0u, s ? s->size : 0u);

        CensusTop(arena);
    }

    void AcctAlloc(uint32_t arena, O1HeapInstance *inst, uint64_t req, size_t frag)
    {
        ArenaAcct &a = g_acct[arena];
        a.nAlloc.fetch_add(1, std::memory_order_relaxed);
        a.reqBytes.fetch_add(req, std::memory_order_relaxed);
        a.fragBytes.fetch_add(frag, std::memory_order_relaxed);
        const uint64_t live = a.liveBytes.fetch_add(frag, std::memory_order_relaxed) + frag;
        uint64_t peak = a.peakLive.load(std::memory_order_relaxed);
        while (live > peak &&
               !a.peakLive.compare_exchange_weak(peak, live, std::memory_order_relaxed))
        {
        }
        AcctSummary(a, arena, inst);
    }

    void AcctFree(uint32_t arena, O1HeapInstance *inst, size_t frag)
    {
        ArenaAcct &a = g_acct[arena];
        a.nFree.fetch_add(1, std::memory_order_relaxed);
        a.freeBytes.fetch_add(frag, std::memory_order_relaxed);
        a.liveBytes.fetch_sub(frag, std::memory_order_relaxed);
        AcctSummary(a, arena, inst);
    }
}

static uint8_t *g_userInstMem = nullptr;
static uint8_t *g_physInstMem = nullptr;

static uint8_t *AllocDetachedInstanceMem()
{
    void *const p = VirtualAlloc(nullptr, o1heapInstanceSize(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    return static_cast<uint8_t *>(p);
}

uint8_t *UserHeapInstanceMem(void) { return g_userInstMem; }
uint8_t *PhysHeapInstanceMem(void) { return g_physInstMem; }

void Heap::Init()
{

    heapArenaBase = (uint8_t*)mcla::kernel::g_memory.Translate(mcla::kernel::kUserHeapArenaVa);
    heapArenaSize = mcla::kernel::kUserHeapArenaEnd - mcla::kernel::kUserHeapArenaVa;
    g_userInstMem = AllocDetachedInstanceMem();
    heap = g_userInstMem ? o1heapInitSeparate(g_userInstMem, heapArenaBase, heapArenaSize)
                         : o1heapInit(heapArenaBase, heapArenaSize);
    g_hdrArena = heapArenaBase;
    if (heap != nullptr)
        g_hdrGoldenCap = o1heapGetDiagnostics(heap).capacity;

    physArenaBase = (uint8_t*)mcla::kernel::g_memory.Translate(mcla::kernel::kPhysArenaBeginVa);

    static_assert(mcla::kernel::kPhysArenaBeginVa >= mcla::boot::kPhysLowRegionEndVa,
                  "F-640/B2: the physical allocator's arena must start at or above the "
                  "console's LOW REGION end (0xA0400000), or it would hand out bytes "
                  "that are also the console's physical page 0.");

    physArenaSize = mcla::kernel::PhysArenaSizeBytes();
    g_physInstMem = AllocDetachedInstanceMem();
    physicalHeap = g_physInstMem ? o1heapInitSeparate(g_physInstMem, physArenaBase, physArenaSize)
                                 : o1heapInit(physArenaBase, physArenaSize);
    const uint64_t o1Cap =
        physicalHeap ? (uint64_t)o1heapGetDiagnostics(physicalHeap).capacity : 0ull;

    const uint64_t o1CapAttachedModel =
        (physArenaSize > o1heapInstanceSize()) ? (uint64_t)(physArenaSize - o1heapInstanceSize()) : 0ull;
    MCLA_LOG_WARN("PHYS-POOL phase=init cap_bytes={:#x} cap_mb={:.1f} model=console-512MiB "
                  "replaced_mb=1532.0 ratio=2.992x guest=[{:08X}..{:08X}) o1_capacity={:#x} "
                  "o1_capacity_mb={:.1f} hdr={:p} inst_detached={} inst_host={:p} "
                  "frag0_guest={:08X} o1_cap_delta={:#x} user_inst_detached={} user_inst_host={:p}"
                  " | low_region=[{:08X}..{:08X}) low_bytes={:#x} low_in_allocator=0 "
                  "low_region_owner=console-physical-0(F-640/B2)",
                  (uint64_t)physArenaSize,
                  static_cast<double>(physArenaSize) / (1024.0 * 1024.0),
                  mcla::kernel::kPhysArenaBeginVa,
                  mcla::kernel::kPhysArenaBeginVa + (uint32_t)physArenaSize,
                  (uint64_t)o1Cap,
                  physicalHeap ? static_cast<double>(o1Cap) / (1024.0 * 1024.0) : 0.0,
                  (void*)physArenaBase,
                  (g_physInstMem != nullptr) ? 1 : 0,
                  (void*)g_physInstMem,
                  mcla::kernel::kPhysArenaBeginVa,
                  (uint64_t)(o1Cap - o1CapAttachedModel),
                  (g_userInstMem != nullptr) ? 1 : 0,
                  (void*)g_userInstMem,
                  mcla::boot::kPhysLowRegionVa, mcla::boot::kPhysLowRegionEndVa,
                  (uint64_t)mcla::boot::kPhysLowRegionBytes);
}

void Heap::AttachPhysicalArena(void* base, size_t size)
{
    physArenaBase = (uint8_t*)base;
    physArenaSize = size;
    physicalHeap = o1heapInit(base, size);
}

namespace
{
    const char* ProbeReasonName(Heap::LiveProbe::Reason reason)
    {
        switch (reason)
        {
            case Heap::LiveProbe::Reason::Ok: return "ok";
            case Heap::LiveProbe::Reason::Null: return "null";
            case Heap::LiveProbe::Reason::OutOfArena: return "out-of-arena";
            case Heap::LiveProbe::Reason::Misaligned: return "misaligned";
            case Heap::LiveProbe::Reason::BadSize: return "bad-size";
            case Heap::LiveProbe::Reason::NotUsed: return "not-used";
            case Heap::LiveProbe::Reason::BadPointers: return "bad-pointers";
        }
        return "unknown";
    }

    void CheckGranularBlock(const char *phase, size_t amount, size_t charge, void *rawPtr,
                            uint8_t *arenaBase, size_t arenaSize, O1HeapInstance *heap, void *callerRa)
    {
        if (rawPtr == nullptr)
            return;
        const uintptr_t p = reinterpret_cast<uintptr_t>(rawPtr);
        const size_t measured = FragFootprint(rawPtr);
        Heap::LiveProbe probe;
        const bool live = g_userHeap.IsLiveAllocation(arenaBase, arenaSize, rawPtr, &probe);
        const bool aligned = (p % kO1HeapAlignment) == 0;
        const bool gridOk = (measured >= kFragmentSizeMin) && ((measured % kFragmentSizeMin) == 0);
        if (live && aligned && gridOk && (measured == charge))
            return;
        const uint32_t n = g_granBad.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 100) == 0)
        {
            const O1HeapDiagnostics d = HeapDiag(heap);
            MCLA_LOG_ERROR("PHYS-LARGE-BAD #{} phase={} amount={:#x} charge={:#x} raw={:p} "
                           "measured={:#x} ptr_align_ok={} grid_ok={} live={} why={} next={:p} "
                           "prev={:p} used={} invariants={} capped_walks={} oom={} "
                           "glr={:08X} caller_rva={:#x}",
                           n, phase, amount, charge, rawPtr, measured, aligned ? 1 : 0,
                           gridOk ? 1 : 0, live ? 1 : 0, ProbeReasonName(probe.reason), probe.next,
                           probe.prev, probe.used ? 1 : 0,
                           (heap != nullptr && o1heapDoInvariantsHold(heap)) ? 1 : 0,
                           (unsigned long long)d.granular_walk_capped,
                           (unsigned long long)d.oom_count,
                           GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u,
                           CallerRva(callerRa));
        }
    }
}

namespace
{

    bool ProbeO1Fragment(const uint8_t* arenaBase, size_t arenaSize, void* ptr, Heap::LiveProbe& probe)
    {
        const uintptr_t base = (uintptr_t)arenaBase;
        const uintptr_t p = (uintptr_t)ptr;

        if (p < base + kO1HeapAlignment || p >= base + arenaSize)
        {
            probe.reason = Heap::LiveProbe::Reason::OutOfArena;
            return false;
        }
        if ((p % kO1HeapAlignment) != 0)
        {
            probe.reason = Heap::LiveProbe::Reason::Misaligned;
            return false;
        }

        const FragHeaderProbe* hdr = (const FragHeaderProbe*)(p - kO1HeapAlignment);
        probe.next = hdr->next;
        probe.prev = hdr->prev;
        probe.size = hdr->size;
        probe.used = hdr->used;

        if (probe.size < kFragmentSizeMin || (probe.size % kFragmentSizeMin) != 0 || probe.size > arenaSize)
        {
            probe.reason = Heap::LiveProbe::Reason::BadSize;
            return false;
        }

        if (!probe.used)
        {
            probe.reason = Heap::LiveProbe::Reason::NotUsed;
            return false;
        }

        const auto inArena = [base, arenaSize](void* q) {
            return (uintptr_t)q >= base && (uintptr_t)q < base + arenaSize;
        };
        if ((hdr->prev != nullptr && !inArena(hdr->prev)) || (hdr->next != nullptr && !inArena(hdr->next)))
        {
            probe.reason = Heap::LiveProbe::Reason::BadPointers;
            return false;
        }

        probe.reason = Heap::LiveProbe::Reason::Ok;
        return true;
    }
}

bool Heap::IsLiveAllocation(uint8_t* arenaBase, size_t arenaSize, void* ptr, LiveProbe* out) const
{
    LiveProbe local;
    LiveProbe& probe = out != nullptr ? *out : local;
    probe = {};

    if (arenaBase == nullptr || ptr == nullptr)
    {
        probe.reason = LiveProbe::Reason::Null;
        return false;
    }

    if (ProbeO1Fragment(arenaBase, arenaSize, ptr, probe))
        return true;

    const uintptr_t base = (uintptr_t)arenaBase;
    const uintptr_t p = (uintptr_t)ptr;
    if (arenaBase != physArenaBase || p < base + kO1HeapAlignment || p >= base + arenaSize)
        return false;

    void* raw = nullptr;
    std::memcpy(&raw, (const void*)(p - sizeof(void*)), sizeof(raw));

    LiveProbe rp;
    rp = {};
    const bool rawOk = (raw != nullptr) && ProbeO1Fragment(arenaBase, arenaSize, raw, rp);
    const uintptr_t r = (uintptr_t)raw;
    const uintptr_t delta = (rawOk && p > r) ? (p - r) : 0;
    const bool inside =
        rawOk && p >= r + kO1HeapAlignment && delta <= (uintptr_t)mcla::kernel::kPhysUserPointerSlackBytes &&
        delta < (uintptr_t)rp.size;

    {
        static std::atomic<uint64_t> s_probe{0};
        static std::atomic<uint64_t> s_probeRecovered{0};
        const uint64_t n = s_probe.fetch_add(1, std::memory_order_relaxed) + 1;
        if (inside)
            s_probeRecovered.fetch_add(1, std::memory_order_relaxed);
        if (n <= 8 || (n % 4096) == 0)
        {
            MCLA_LOG_WARN(
                "PHYS-PROBE #{} ptr={:p} guest={:08X} arena=[{:08X},{:08X}) off={:#x} of={:#x} "
                "why={} raw_below={:p} raw_off={:#x} raw_ok={} raw_why={} frag={:#x} delta={:#x} "
                "inside={} seen={} recovered={} glr={:08X}",
                (unsigned long long)n, (void*)ptr, mcla::kernel::g_memory.MapVirtual(ptr),
                mcla::kernel::kPhysArenaBeginVa, mcla::kernel::kPhysArenaEndVa,
                (uint64_t)(p - base), (uint64_t)arenaSize, ProbeReasonName(probe.reason), raw,
                rawOk ? (uint64_t)(r - base) : 0ull, rawOk ? 1 : 0,
                rawOk ? ProbeReasonName(rp.reason) : "null", (uint64_t)rp.size, (uint64_t)delta,
                inside ? 1 : 0, (unsigned long long)n,
                (unsigned long long)s_probeRecovered.load(std::memory_order_relaxed),
                GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u);
        }
    }

    if (!inside)
        return false;

    probe = rp;
    probe.reason = LiveProbe::Reason::Ok;
    return true;
}

void* Heap::Alloc(size_t size)
{
    std::lock_guard lock(mutex);
    HeapGuardWindow hg;

    if (heap == nullptr)
        return nullptr;

    CheckHeapHeader("pre-alloc", size, heap, _ReturnAddress());

    if (size >= 0x40000)
    {
        static std::atomic<uint32_t> s_big{0};
        const uint32_t n = s_big.fetch_add(1) + 1;
        if (n <= 40 || (n % 200) == 0)
        {
            const O1HeapDiagnostics d = HeapDiag(heap);
            MCLA_LOG_WARN("F370-HEAP-BIG #{} size={:#x} used={:#x} peak={:#x} cap={:#x} oom={} "
                          "caller_rva={:#x}",
                          n, size, d.allocated, d.peak_allocated, d.capacity,
                          static_cast<unsigned long long>(d.oom_count),
                          CallerRva(_ReturnAddress()));
            if (n == 1)
            {

                auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
                uint8_t raw[40] = {};
                const bool got =
                    gm.ReadBytes(mcla::kernel::kUserHeapArenaVa, raw, static_cast<uint32_t>(sizeof(raw)));
                char hex[sizeof(raw) * 2 + 1] = {};
                for (size_t k = 0; k < sizeof(raw); ++k)
                    std::snprintf(&hex[k * 2], 3, "%02x", raw[k]);
                MCLA_LOG_WARN("F373-HEAP-GOLDEN #{} base={:p} read_ok={} cap={:#x} hex={}", n,
                              (void *)g_hdrArena, got, d.capacity, hex);
            }
        }
    }

    if (!o1heapDoInvariantsHold(heap))
    {
        static std::atomic<uint32_t> s_badMain{0};
        const uint32_t n = s_badMain.fetch_add(1) + 1;
        if (n <= 8 || (n % 200) == 0)
        {
            const O1HeapDiagnostics d = HeapDiag(heap);
            MCLA_LOG_ERROR("Alloc: o1heap invariants FAIL #{} size={:#x} cap={:#x} used={:#x} "
                           "peak={:#x} oom={} caller_rva={:#x}",
                           n, size, d.capacity, d.allocated, d.peak_allocated,
                           static_cast<unsigned long long>(d.oom_count),
                           CallerRva(_ReturnAddress()));
        }
        return nullptr;
    }
    void* ptr = MCLA_O1_ALLOC(heap, std::max<size_t>(1, size));
    if (ptr == nullptr)
    {
        static std::atomic<uint32_t> s_nullMain{0};
        const uint32_t n = s_nullMain.fetch_add(1) + 1;
        g_acct[kArenaUser].nullAlloc.fetch_add(1, std::memory_order_relaxed);
        if (n <= 8 || (n % 100) == 0)
        {
            const O1HeapDiagnostics d = HeapDiag(heap);
            MCLA_LOG_ERROR("Alloc: o1heapAllocate returned null #{} size={:#x} cap={:#x} "
                           "used={:#x} peak={:#x} oom={} caller_rva={:#x}",
                           n, size, d.capacity, d.allocated, d.peak_allocated,
                           static_cast<unsigned long long>(d.oom_count),
                           CallerRva(_ReturnAddress()));
            TempUserBinWalk(heap, d.capacity);
        }
    }

    RecordSite(kArenaUser, (uint32_t)size, _ReturnAddress());
    if (ptr != nullptr)
    {

        const size_t frag = FragFootprint(ptr);
        AcctAlloc(kArenaUser, heap, size, frag);
        CensusAlloc(kArenaUser, _ReturnAddress(), size, frag, 0);
    }
    CheckHeapHeader("post-alloc", size, heap, _ReturnAddress());
    return ptr;
}

static bool PhysByLrOn() { static const bool on = [] { const char* e = std::getenv("MCLA_TEMP_PHYS_BYLR"); return e && e[0] == '1'; }(); return on; }
static void PhysByLrNote(uintptr_t p, size_t sz, bool add)
{
    static std::mutex mu; static std::unordered_map<uintptr_t, std::pair<uint32_t, size_t>> live; static uint64_t tick = 0;
    static std::unordered_map<uint64_t, uint32_t> fails;
    std::lock_guard<std::mutex> lk(mu);
    if (!add) { live.erase(p); return; }
    PPCContext* c = GetPPCContext();

    uint32_t key = c ? static_cast<uint32_t>(c->lr) : 0u, lr3 = 0;
    if (c && key == 0x821325D4u) {
        auto& gm = mcla::kernel::GuestMemoryHeap::Instance(); uint32_t sp = 0, sp2 = 0, lr2 = 0;
        if (gm.ReadU32BE(c->r1.u32, &sp) && gm.ReadU32BE(sp - 8, &lr2)) key = lr2;
        if (sp && gm.ReadU32BE(sp, &sp2) && sp2) (void)gm.ReadU32BE(sp2 - 8, &lr3);
        if (!p) {
            static int shown = 0;
            if (shown < 6) {
                ++shown; std::string ch; uint32_t s = c->r1.u32;
                for (int i = 0; i < 8 && s; ++i) { uint32_t nx = 0, l = 0; if (!gm.ReadU32BE(s, &nx) || !nx) break; (void)gm.ReadU32BE(nx - 8, &l); ch += fmt::format("{:08X} ", l); s = nx; }
                MCLA_LOG_ERROR("PHYS-BYLR-FAILCHAIN size={:#x} chain={}", sz, ch);
            }
        }
    }
    if (!p) { ++fails[(uint64_t(key) << 32) | lr3]; } else live[p] = {key, sz};
    const uint64_t now = GetTickCount64();
    if (now < tick + 10000) return;
    tick = now;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint64_t>> by;
    uint64_t tot = 0;
    for (auto& kv : live) { auto& e = by[kv.second.first]; ++e.first; e.second += kv.second.second; tot += kv.second.second; }
    std::vector<std::pair<uint64_t, uint32_t>> rows; for (auto& kv : by) rows.emplace_back(kv.second.second, kv.first);
    std::sort(rows.rbegin(), rows.rend());
    MCLA_LOG_ERROR("PHYS-BYLR live={} totalKiB={}", live.size(), tot >> 10);
    for (size_t i = 0; i < rows.size() && i < 15; ++i)
        MCLA_LOG_ERROR("PHYS-BYLR #{} lr={:08X} n={} KiB={}", i, rows[i].second, by[rows[i].second].first, rows[i].first >> 10);
    for (auto& kv : fails)
        MCLA_LOG_ERROR("PHYS-BYLR-FAIL lr2={:08X} lr3={:08X} refused={}", static_cast<uint32_t>(kv.first >> 32), static_cast<uint32_t>(kv.first), kv.second);
}

void* Heap::AllocPhysical(size_t size, size_t alignment)
{

    const bool askedNoAlign = (alignment == 0);
    size = std::max<size_t>(1, size);

    constexpr size_t kPhysSlabGranule = 0x4000;

    static std::atomic<uint64_t> s_slabFloorKept{0};
    static std::atomic<uint64_t> s_slabFloorRelaxed{0};
    if (size >= kPhysSlabGranule) {
        alignment = std::max<size_t>(kPhysSlabGranule, alignment);
        const uint64_t n = s_slabFloorKept.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 4096u) == 0u) {
            MCLA_LOG_WARN("SLAB-FLOOR kept #{} size={:#x} align={:#x} (slab-scale, old behavior)",
                          n, size, alignment);
        }
    } else {
        alignment = std::max<size_t>(16, alignment);
        const uint64_t n = s_slabFloorRelaxed.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 4096u) == 0u) {
            MCLA_LOG_WARN("SLAB-FLOOR relaxed #{} size={:#x} align={:#x} kept={} (T43.16 scope)",
                          n, size, alignment,
                          s_slabFloorKept.load(std::memory_order_relaxed));
        }
    }

    {
        size_t p2 = 16;
        while (p2 < alignment)
            p2 <<= 1;
        alignment = p2;
    }

    std::lock_guard lock(physicalMutex);
    HeapGuardWindow hg;

    if (physicalHeap == nullptr)
        return nullptr;

    if (physArenaBase != nullptr)
    {
        static std::atomic<uint32_t> s_binBad{0};
        static std::atomic<uint32_t> s_physCalls{0};
        const uint32_t call = s_physCalls.fetch_add(1) + 1;
        const uintptr_t lo = (uintptr_t)physArenaBase;
        const uintptr_t hi = lo + physArenaSize;
        uint32_t bad = 0;
        int badSlot = -1;
        uintptr_t badVal = 0;
        uintptr_t bins[64] = {};

        std::memcpy(bins, (const void *)physicalHeap, sizeof(bins));
        for (int i = 0; i < 64; ++i)
        {
            const uintptr_t v = bins[i];
            if (v != 0 && (v < lo || v >= hi))
            {
                ++bad;
                if (badSlot < 0)
                {
                    badSlot = i;
                    badVal = v;
                }
            }
        }

        int linkHop = -1;
        uintptr_t linkVal = 0;
        if (bad == 0)
        {
            static std::atomic<uint32_t> s_walkCursor{0};
            uint32_t cur = s_walkCursor.fetch_add(8) % 64;
            for (int k = 0; k < 8 && linkHop < 0; ++k)
            {
                const int b = (int)((cur + (uint32_t)k) % 64u);
                uintptr_t p = bins[b];
                for (int hop = 0; p != 0 && hop < 8; ++hop)
                {
                    if (p < lo || p >= hi)
                    {
                        linkVal = p;
                        linkHop = hop;
                        bad = 1;
                        badSlot = b;
                        break;
                    }
                    uintptr_t nxt = 0;

                    std::memcpy(&nxt, (const void *)(p + 32), sizeof(nxt));
                    p = nxt;
                }
            }
        }
        if (bad != 0)
        {
            const uint32_t n = s_binBad.fetch_add(1) + 1;
            if (n <= 4)
            {
                const uintptr_t gv = bad ? (badVal ? badVal : linkVal) : 0;
                const uint32_t bogus = (uint32_t)(gv & 0xFFFFFFFFu);
                uint32_t ab = 0, asz = 0, alr = 0;
                bool exact = false;
                const bool known =
                    mcla::kernel::MclaPhysAllocInfo(bogus, &ab, &asz, &alr, &exact);
                uint32_t nb = 0, nsz = 0;
                const bool below =
                    mcla::kernel::MclaPhysNearestAllocBelow(bogus, &nb, &nsz);
                uint32_t glr = 0;
                if (const PPCContext *c = GetPPCContext())
                    glr = (uint32_t)c->lr;
                MCLA_LOG_ERROR("F386-PHYSFREE #{} call={} kind={} bin={} hop={} value={:X} "
                               "high4zero={} plusWindowInArena={} asGuestVa={:08X} allocInfo={} "
                               "base={:08X} size={:X} reqLr={:08X} exact={} nearestBelow={} "
                               "below={:08X}+{:X} guestLr={:08X} tid={}",
                               n, call, (badVal != 0) ? "binhead" : "link", badSlot, linkHop,
                               (unsigned long long)gv, gv < 0x100000000ull ? 1 : 0,
                               (gv < 0x100000000ull && (lo + 0x0000000100000000ull) >= lo &&
                                (gv + 0x0000000100000000ull) >= lo &&
                                (gv + 0x0000000100000000ull) < hi)
                                   ? 1
                                   : 0,
                               bogus,
                               known ? 1 : 0, ab, asz, alr, exact ? 1 : 0, below ? 1 : 0, nb, nsz,
                               glr, GetCurrentThreadId());
            }
        }
    }

    const size_t o1Amount = size + alignment + O1HEAP_ALIGNMENT;

    NotePhysAttempt();

    static const bool kT43ForceInvGate = [] {
        const char *e = std::getenv("MCLA_T43_FORCE_INV_GATE");
        return e != nullptr && e[0] == '1';
    }();
    if (kT43ForceInvGate || !o1heapDoInvariantsHold(physicalHeap))
    {
        static std::atomic<uint32_t> s_badHeap{0};
        const uint32_t n = s_badHeap.fetch_add(1) + 1;
        if (n <= 8 || (n % 200) == 0)
        {
            const auto d = o1heapGetDiagnostics(physicalHeap);
            MCLA_LOG_ERROR("AllocPhysical: o1heap invariants FAIL #{} size={:#x} "
                           "align={:#x} cap={} peak={}",
                           n, size, alignment, d.capacity, d.peak_allocated);
        }

        if (n == 1 && physArenaBase != nullptr)
        {
            const uint8_t* p = physArenaBase;

            uint64_t words[16] = {};
            std::memcpy(words, p, sizeof(words));
            MCLA_LOG_ERROR("o1heap arena[0..127]: {:016X} {:016X} {:016X} {:016X}",
                           words[0], words[1], words[2], words[3]);
            MCLA_LOG_ERROR("o1heap arena[32..]: {:016X} {:016X} {:016X} {:016X}",
                           words[4], words[5], words[6], words[7]);
        }

        EmitPhysState(o1Amount, alignment, _ReturnAddress());
        NotePhysVerdict(o1Amount, _ReturnAddress());
        NotePhysPoolFull(o1Amount, _ReturnAddress());
        if (PhysByLrOn()) PhysByLrNote(0, size, true);
        return nullptr;
    }

    const size_t capBefore = HeapDiag(physicalHeap).capacity;
    const bool granular = O1UsesGranularPolicy(o1Amount, capBefore);
    if (!granular)
    {

        static std::atomic<uint64_t> s_subPageRouted{0};
        const uint64_t n = s_subPageRouted.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 4096u) == 0u)
            MCLA_LOG_WARN("SUB-PAGE-ROUTED #{} amount={:#x} pow2_would_be={:#x} "
                          "page_saved={:#x} (T43.19: mcla_phys_subpage=1; divergence vs console "
                          "page charging is DELIBERATE and cvar-gated)",
                          n, o1Amount, O1RoundUpPow2(o1Amount + kO1HeapAlignment),
                          O1GranularCharge(o1Amount) -
                              O1RoundUpPow2(o1Amount + kO1HeapAlignment));
    }
    void* ptr = granular ? MCLA_O1_ALLOC_GRANULAR(physicalHeap, o1Amount, kO1PageGranule)
                         : MCLA_O1_ALLOC(physicalHeap, o1Amount);
    if (ptr != nullptr)
    {
        NotePhysServed();

        PhysPoolBumpMax(g_physPool.maxServedReq, o1Amount);
        PhysPoolBumpMax(g_physPool.maxServedFrag, FragFootprint(ptr));

        NotePhysAcct(o1Amount, FragFootprint(ptr), size, alignment, _ReturnAddress());
        if (granular)
        {

            const size_t charge = O1GranularCharge(o1Amount);
            LargeRow lr;
            lr.req = o1Amount;
            lr.charge = charge;
            lr.frag = FragFootprint(ptr);
            lr.served = true;
            CheckGranularBlock("post-alloc", o1Amount, charge, ptr, physArenaBase, physArenaSize,
                               physicalHeap, _ReturnAddress());

            NotePhysLarge(lr, _ReturnAddress());

            static std::atomic<uint32_t> s_physProbeOkOnce{0};
            if (s_physProbeOkOnce.fetch_add(1u, std::memory_order_relaxed) == 0u)
                NotePhysBinProbe(physicalHeap, o1Amount, 0, _ReturnAddress(), physArenaBase,
                                 mcla::kernel::kPhysArenaBeginVa);
        }
    }
    if (ptr == nullptr && granular)
    {

        LargeRow lr;
        lr.req = o1Amount;
        lr.charge = O1GranularCharge(o1Amount);
        lr.frag = 0;
        lr.served = false;
        NotePhysLarge(lr, _ReturnAddress());
    }
    if (ptr == nullptr)
    {
        static std::atomic<uint32_t> s_nullPtr{0};
        const uint32_t n = s_nullPtr.fetch_add(1) + 1;
        g_acct[kArenaPhys].nullAlloc.fetch_add(1, std::memory_order_relaxed);

        if (n <= 8 || (n % 100) == 0)
        {
            const O1HeapDiagnostics d = HeapDiag(physicalHeap);
            MCLA_LOG_ERROR("AllocPhysical: o1heapAllocate returned null #{} "
                           "size={:#x} align={:#x} o1_amount={:#x} live={:#x} cap={:#x} peak={:#x} "
                           "oom={} caller_rva={:#x} glr={:08X}",
                           n, size, alignment, o1Amount, d.allocated, d.capacity, d.peak_allocated,
                           (unsigned long long)d.oom_count,
                           CallerRva(_ReturnAddress()),
                           GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u);

            NotePhysBinProbe(physicalHeap, o1Amount, n, _ReturnAddress(), physArenaBase,
                             mcla::kernel::kPhysArenaBeginVa);
        }

        EmitPhysState(o1Amount, alignment, _ReturnAddress());

        NotePhysVerdict(o1Amount, _ReturnAddress());

        NotePhysPoolFull(o1Amount, _ReturnAddress());
        if (PhysByLrOn()) PhysByLrNote(0, size, true);
        return nullptr;
    }

    uintptr_t aligned = ((uintptr_t)ptr + alignment) & ~(alignment - 1);
    if (aligned < (uintptr_t)ptr + O1HEAP_ALIGNMENT)
        aligned += alignment;

    const uintptr_t g = mcla::kernel::g_memory.MapVirtual((void*)aligned);

    *((void**)aligned - 1) = ptr;
    *((size_t*)aligned - 2) = size + O1HEAP_ALIGNMENT;

    {
        const uint64_t frag = FragFootprint(ptr);
        if (frag > g_physPool.bigFrag.load(std::memory_order_relaxed))
        {
            g_physPool.bigFrag.store(frag, std::memory_order_relaxed);
            g_physPool.bigGuest.store(g, std::memory_order_relaxed);
            g_physPool.bigSize.store(size, std::memory_order_relaxed);
            g_physPool.bigSeq.store(g_physPool.pageN.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
            g_physPool.bigGlr.store(GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u,
                                    std::memory_order_relaxed);
            g_physPool.bigRva.store(CallerRva(_ReturnAddress()), std::memory_order_relaxed);
        }
    }

    LivePhysAllocs().insert((void*)aligned);

    RecordSite(kArenaPhys, (uint32_t)size, _ReturnAddress());
    {

        const size_t frag = FragFootprint(*((void**)aligned - 1));
        AcctAlloc(kArenaPhys, physicalHeap, size, frag);
        CensusAlloc(kArenaPhys, _ReturnAddress(), size, frag,
                     askedNoAlign ? kDefAlignSentinel : (uint32_t)alignment);
    }

    {
        if (g >= 0xA0017FE0u && g < 0xA0018060u)
        {
            static std::atomic<uint32_t> s_winAlloc{0};
            const uint32_t n = s_winAlloc.fetch_add(1) + 1;
            uint32_t lr = 0;
            if (const PPCContext *c = GetPPCContext())
                lr = static_cast<uint32_t>(c->lr);
            MCLA_LOG_WARN("WIN76-ALLOC #{} guest={:08X} size={:#x} align={:#x} "
                          "lr={:08X}",
                          n, g, size, alignment, lr);
        }
    }
    if (PhysByLrOn()) PhysByLrNote(aligned, size, true);
    return (void*)aligned;
}

namespace
{

    std::atomic<uint64_t> s_physFreeOk{0};
    std::atomic<uint64_t> s_physFreeRejNotExact{0};
    std::atomic<uint64_t> s_physFreeRejNotLive{0};
    constexpr uint32_t kPhysFreeSumEvery = 16u;
}

void Heap::Free(void* ptr)
{
    if (ptr == nullptr)
        return;

    HeapGuardWindow hg;

    CheckHeapHeader("pre-free", 0, heap, _ReturnAddress());

    if (IsPhysicalArenaPtr(ptr))
    {

        std::lock_guard lock(physicalMutex);
        if (PhysByLrOn()) PhysByLrNote(reinterpret_cast<uintptr_t>(ptr), 0, false);

        {
            static std::atomic<uint64_t> s_freeSeen{0};
            const uint64_t fs = s_freeSeen.fetch_add(1, std::memory_order_relaxed) + 1;
            const uint32_t glr = GetPPCContext() ? static_cast<uint32_t>(GetPPCContext()->lr) : 0u;

            if (fs <= 8 || (fs % 4096) == 0)
            {
                const O1HeapDiagnostics d = HeapDiag(physicalHeap);

                MCLA_LOG_WARN("PHYS-FREE #{} total={} ptr={:p} guest={:08X} "
                              "o1_allocated={:#x} o1_capacity={:#x} o1_free={:#x} "
                              "caller_rva={:#x} glr={:08X} attempted={} honoured={} "
                              "refused={} rej_notexact={} rej_notlive={}",
                              (unsigned long long)fs, (unsigned long long)fs, (void *)ptr,
                              mcla::kernel::g_memory.MapVirtual(ptr), (uint64_t)d.allocated,
                              (uint64_t)d.capacity,
                              (uint64_t)(d.capacity > d.allocated ? d.capacity - d.allocated : 0),
                              CallerRva(_ReturnAddress()), glr,
                              (unsigned long long)fs,
                              (unsigned long long)s_physFreeOk.load(std::memory_order_relaxed),
                              (unsigned long long)(s_physFreeRejNotExact.load(std::memory_order_relaxed) +
                                                   s_physFreeRejNotLive.load(std::memory_order_relaxed)),
                              (unsigned long long)s_physFreeRejNotExact.load(std::memory_order_relaxed),
                              (unsigned long long)s_physFreeRejNotLive.load(std::memory_order_relaxed));
            }

            if ((fs % kPhysFreeSumEvery) == 0u)
            {
                const uint64_t ok = s_physFreeOk.load(std::memory_order_relaxed);
                const uint64_t ne = s_physFreeRejNotExact.load(std::memory_order_relaxed);
                const uint64_t nl = s_physFreeRejNotLive.load(std::memory_order_relaxed);
                const uint64_t rej = ne + nl;
                const O1HeapDiagnostics ds = HeapDiag(physicalHeap);
                MCLA_LOG_WARN("PHYS-FREE-SUM attempted={} honoured={} refused={} "
                              "unaccounted={} honoured_pct={:.4f} rej[non-exact]={} "
                              "rej[non-live]={} o1_allocated={:#x} o1_capacity={:#x} "
                              "o1_free={:#x} phys_freed_bytes={} caller_rva={:#x} glr={:08X}",
                              (unsigned long long)fs, (unsigned long long)ok, (unsigned long long)rej,
                              (unsigned long long)(fs >= ok + rej ? fs - ok - rej : 0ull),

                              fs ? (static_cast<double>(ok) * 100.0 /
                                     static_cast<double>(fs))
                                 : 0.0,
                              (unsigned long long)ne, (unsigned long long)nl,
                              (uint64_t)ds.allocated, (uint64_t)ds.capacity,
                              (uint64_t)(ds.capacity > ds.allocated ? ds.capacity - ds.allocated : 0),
                              (unsigned long long)g_physPool.physFreedBytes.load(std::memory_order_relaxed),
                              CallerRva(_ReturnAddress()), glr);
            }
        }

        if (LivePhysAllocs().erase(ptr) == 0)
        {
            static std::atomic<uint32_t> s_bogusFree{0};
            const uint32_t n = s_bogusFree.fetch_add(1) + 1;
            g_acct[kArenaPhys].rejFree.fetch_add(1, std::memory_order_relaxed);

            s_physFreeRejNotExact.fetch_add(1, std::memory_order_relaxed);
            if (n <= 16)
            {
                uint32_t guestLr = 0;
                if (const PPCContext *c = GetPPCContext())
                    guestLr = static_cast<uint32_t>(c->lr);
                MCLA_LOG_WARN("Heap::Free: rejected NON-EXACT physical free "
                              "#{} ptr={:p} guest={:08X} in_arena={} lr={:08X}",
                              n, ptr, mcla::kernel::g_memory.MapVirtual(ptr), 1, guestLr);
                if (n == 1)
                {

                    EnsureSymInit();
                    void *frames[16] = {};
                    const USHORT nCap =
                        CaptureStackBackTrace(0, 16, frames, nullptr);
                    for (USHORT fi = 0; fi < nCap; ++fi)
                    {
                        alignas(8) char scratch[sizeof(SYMBOL_INFO) + 160];
                        SYMBOL_INFO *si = (SYMBOL_INFO *)scratch;
                        si->SizeOfStruct = sizeof(SYMBOL_INFO);
                        si->MaxNameLen = 159;
                        DWORD64 disp = 0;
                        char nameBuf[200];
                        const char *name = "???";
                        if (SymFromAddr(GetCurrentProcess(),
                                        (DWORD64)frames[fi], &disp, si))
                        {
                            snprintf(nameBuf, sizeof(nameBuf), "%s+0x%llx",
                                     si->Name, (unsigned long long)disp);
                            name = nameBuf;
                        }
                        MCLA_LOG_WARN("BOGUSFREE frame {:02d} {} {}", fi,
                                      (void *)frames[fi], name);
                    }
                }
            }
            return;
        }

        void* rawPtr = *((void**)ptr - 1);

        LiveProbe probe;
        if (!IsLiveAllocation(physArenaBase, physArenaSize, rawPtr, &probe))
        {
            g_acct[kArenaPhys].rejFree.fetch_add(1, std::memory_order_relaxed);
            s_physFreeRejNotLive.fetch_add(1, std::memory_order_relaxed);
            MCLA_LOG_WARN("Heap::Free: rejected non-live physical pointer {:p} "
                          "(raw={:p} reason={} hdr next={} prev={} size=0x{:X} used={} arena=[{:p},{:p}))",
                          ptr, rawPtr, ProbeReasonName(probe.reason), probe.next, probe.prev,
                          probe.size, probe.used, (void*)physArenaBase,
                          (void*)(physArenaBase + physArenaSize));
            return;
        }

        AcctFree(kArenaPhys, physicalHeap, probe.size);

        {
            const uintptr_t g = mcla::kernel::g_memory.MapVirtual(ptr);
            const uintptr_t gsz = *((size_t*)ptr - 2);
            if (g + gsz >= 0xA0017FE0u && g < 0xA0018060u)
            {
                static std::atomic<uint32_t> s_winFree{0};
                const uint32_t n = s_winFree.fetch_add(1) + 1;
                uint32_t lr = 0;
                if (const PPCContext *c = GetPPCContext())
                    lr = static_cast<uint32_t>(c->lr);
                MCLA_LOG_WARN("WIN76-FREE #{} guest={:08X} size={:#x} lr={:08X}",
                              n, g, gsz, lr);
            }
        }
        MCLA_O1_FREE(physicalHeap, rawPtr);

        g_physPool.physFreedBytes.fetch_add(probe.size, std::memory_order_relaxed);

        s_physFreeOk.fetch_add(1, std::memory_order_relaxed);

        {
            const uint64_t bg = g_physPool.bigGuest.load(std::memory_order_relaxed);
            if (bg != 0 && (uint64_t)(uintptr_t)ptr == bg)
            {
                g_physPool.bigFreed.store(1, std::memory_order_relaxed);
            }
        }

        NotePhysVerdict(0, _ReturnAddress());
    }
    else
    {
        std::lock_guard lock(mutex);
        LiveProbe probe;
        if (!IsLiveAllocation(heapArenaBase, heapArenaSize, ptr, &probe))
        {
            g_acct[kArenaUser].rejFree.fetch_add(1, std::memory_order_relaxed);
            MCLA_LOG_WARN("Heap::Free: rejected non-live pointer {:p} "
                          "(reason={} hdr next={} prev={} size=0x{:X} used={} arena=[{:p},{:p}))",
                          ptr, ProbeReasonName(probe.reason), probe.next, probe.prev,
                          probe.size, probe.used, (void*)heapArenaBase,
                          (void*)(heapArenaBase + heapArenaSize));
            return;
        }

        AcctFree(kArenaUser, heap, probe.size);
        MCLA_O1_FREE(heap, ptr);

        CheckHeapHeader("post-free", reinterpret_cast<size_t>(ptr), heap, _ReturnAddress());
    }
}

size_t Heap::Size(void* ptr)
{
    if (!ptr) return 0;

    LiveProbe probe;
    if (IsLiveAllocation(heapArenaBase, heapArenaSize, ptr, &probe))
        return *((size_t*)ptr - 2) - O1HEAP_ALIGNMENT;
    if (physicalHeap != nullptr && IsLiveAllocation(physArenaBase, physArenaSize, ptr, &probe))
        return *((size_t*)ptr - 2) - O1HEAP_ALIGNMENT;
    return 0;
}

uint32_t RtlAllocateHeap(uint32_t heapHandle, uint32_t flags, uint32_t size)
{
    void* ptr = g_userHeap.Alloc(size);
    if (!ptr) return 0;
    if ((flags & 0x8) != 0)
        memset(ptr, 0, size);

    assert(ptr);
    return mcla::kernel::g_memory.MapVirtual(ptr);
}

uint32_t RtlReAllocateHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer, uint32_t size)
{
    void* ptr = g_userHeap.Alloc(size);
    if (!ptr) return 0;
    if ((flags & 0x8) != 0)
        memset(ptr, 0, size);

    if (memoryPointer != 0)
    {
        void* oldPtr = mcla::kernel::g_memory.Translate(memoryPointer);
        memcpy(ptr, oldPtr, std::min<size_t>(size, g_userHeap.Size(oldPtr)));
        g_userHeap.Free(oldPtr);
    }

    assert(ptr);
    return mcla::kernel::g_memory.MapVirtual(ptr);
}

uint32_t RtlFreeHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer)
{
    if (memoryPointer != NULL)
        g_userHeap.Free(mcla::kernel::g_memory.Translate(memoryPointer));

    return true;
}

uint32_t RtlSizeHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer)
{
    if (memoryPointer != NULL)
        return (uint32_t)g_userHeap.Size(mcla::kernel::g_memory.Translate(memoryPointer));

    return 0;
}

uint32_t XAllocMem(uint32_t size, uint32_t flags)
{

    if (size >= 0x04000000u)
    {
        static std::atomic<uint32_t> s_hugeAlloc{0};
        const uint32_t n = s_hugeAlloc.fetch_add(1) + 1;
        if (n <= 40)
        {
            uint32_t lr = 0, sp = 0, a3 = 0, a4 = 0, a5 = 0;
            uint32_t s[8] = {};
            if (const PPCContext *c = GetPPCContext())
            {
                lr = static_cast<uint32_t>(c->lr);
                sp = c->r1.u32;
                a3 = c->r3.u32;
                a4 = c->r4.u32;
                a5 = c->r5.u32;
                for (int k = 0; k < 8; ++k)
                    (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(
                        sp + k * 4u, &s[k]);
            }
            MCLA_LOG_WARN("XALLOC-HUGE #{} size={:#x} flags={:08X} lr={:08X} "
                          "r3={:08X} r4={:08X} r5={:08X} sp={:08X} "
                          "stk=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                          "{:08X} {:08X}]",
                          n, size, flags, lr, a3, a4, a5, sp, s[0], s[1], s[2],
                          s[3], s[4], s[5], s[6], s[7]);
        }
    }
    void* ptr = (flags & 0x80000000) != 0 ?
        g_userHeap.AllocPhysical(size, (1ull << ((flags >> 24) & 0xF))) :
        g_userHeap.Alloc(size);

    if (ptr == nullptr)
        return 0;

    if ((flags & 0x40000000) != 0)
        memset(ptr, 0, size);

    assert(ptr);
    return mcla::kernel::g_memory.MapVirtual(ptr);
}

void XFreeMem(uint32_t baseAddress, uint32_t flags)
{
    if (baseAddress != NULL)
        g_userHeap.Free(mcla::kernel::g_memory.Translate(baseAddress));
}

GUEST_FUNCTION_STUB(sub_82BD7788);
GUEST_FUNCTION_STUB(sub_82BD9250);

GUEST_FUNCTION_HOOK(sub_82BD7D30, RtlAllocateHeap);
GUEST_FUNCTION_HOOK(sub_82BD8600, RtlFreeHeap);
GUEST_FUNCTION_HOOK(sub_82BD88F0, RtlReAllocateHeap);
GUEST_FUNCTION_HOOK(sub_82BD6FD0, RtlSizeHeap);

GUEST_FUNCTION_HOOK(sub_831CC9C8, XAllocMem);
GUEST_FUNCTION_HOOK(sub_831CCA60, XFreeMem);
