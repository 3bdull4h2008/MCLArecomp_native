#include "diag_threads.h"
#include "ppc_config.h"
#include "ppc_context.h"
#include <cpu/ppc_context.h>
#include "ppc_recomp_shared.h"

#include "app.h"
#include "guest_memory.h"
#include "logging.h"
#include "boot_host.h"
#include "kernel/heap.h"
#include "kernel/heap_arena.h"
#include "kernel/memory.h"
#include "apu/audio.h"
#include <image.h>

Image Xex2LoadImage(const uint8_t* data, size_t dataSize);

#include <windows.h>
#include <dbghelp.h>

#include <intrin.h>
#include <unordered_map>

std::atomic<DWORD> s_uiLoadThreadId{0};
std::atomic<bool> s_inUILoad{false};
extern thread_local bool t_inSafeExcept;

#pragma comment(lib, "dbghelp.lib")

extern std::atomic<uint32_t> g_mainGuestThreadId;

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

PPC_EXTERN_FUNC(__xtl_alloc);
PPC_EXTERN_FUNC(__xtl_free);

namespace mcla::gpu { void T44WipeSelfTest(); }
namespace mcla::kernel { void EnsureXboxkrnlRuntimeInitOnBoot(); }

namespace mcla::boot {

void F640PhysAliasInit();

namespace
{
    uint8_t* g_base = nullptr;

    constexpr size_t GuestMemorySize = 0x100000000ull;
    constexpr uintptr_t GuestMemoryBase = 0x100000000ull;

    enum class F640View : uint8_t { kNone = 0, kA64K = 1, kC16M = 2, kE4K = 3 };
    enum class F640Map : uint8_t { kNotAView = 0, kMapped = 1, kNoPoolByte = 2 };

    struct F640ViewDesc
    {
        uint32_t base;
        uint32_t size;
        uint32_t pageShift;
        const char* name;
    };
    constexpr F640ViewDesc kF640Views[] = {
        {0xA0000000u, mcla::kernel::kConsolePhysicalBytes, 16u, "A64K"},
        {0xC0000000u, mcla::kernel::kConsolePhysicalBytes, 24u, "C16M"},
        {0xE0000000u, mcla::kernel::kConsolePhysicalBytes, 12u, "E4K"},
    };
    static_assert(kF640Views[1].pageShift == 24,
                  "F-640: the C view is the 16 MiB-page GPU write-back window (memory.cc:173-180). "
                  "If this fires, the view table is not the reference's.");

    constexpr uint64_t F640PoolPhysBase()
    {
        return (uint64_t)(mcla::kernel::kPhysArenaBeginVa - kF640Views[0].base);
    }
    constexpr uint64_t F640PoolPhysTop()
    {
        return F640PoolPhysBase() + (uint64_t)mcla::kernel::PhysArenaSizeBytes();
    }

    constexpr uint64_t F640ConsolePhysBase() { return 0ull; }
    constexpr uint64_t F640ConsolePhysTop()
    {
        return (uint64_t)mcla::kernel::kConsolePhysicalBytes;
    }

    F640View F640ClassifyView(uint32_t guestVa)
    {
        for (uint32_t i = 0; i < (uint32_t)(sizeof(kF640Views) / sizeof(kF640Views[0])); ++i)
        {
            const F640ViewDesc& v = kF640Views[i];
            if (guestVa >= v.base &&
                (uint64_t)guestVa < (uint64_t)v.base + (uint64_t)v.size)
                return static_cast<F640View>(i + 1);
        }
        return F640View::kNone;
    }

    F640Map F640MapViewToPool(uint32_t viewVa, uint32_t* outPoolVa)
    {
        const F640View view = F640ClassifyView(viewVa);
        if (view == F640View::kNone)
            return F640Map::kNotAView;
        const uint64_t pa = (uint64_t)viewVa - (uint64_t)kF640Views[(uint32_t)view - 1].base;
        if (pa < F640ConsolePhysBase() || pa >= F640ConsolePhysTop())
            return F640Map::kNoPoolByte;
        const uint64_t poolVa = (uint64_t)mcla::boot::kPhysLowRegionVa + pa;

        if (poolVa < (uint64_t)mcla::boot::kPhysLowRegionVa ||
            poolVa >= (uint64_t)mcla::kernel::kPhysArenaEndVa)
            return F640Map::kNoPoolByte;
        if (outPoolVa != nullptr)
            *outPoolVa = (uint32_t)poolVa;
        return F640Map::kMapped;
    }

    uint64_t F640ViewOverlapBytes(F640View view)
    {
        if (view == F640View::kNone)
            return 0;
        const F640ViewDesc& v = kF640Views[(uint32_t)view - 1];
        const uint64_t vLo = v.base, vHi = (uint64_t)v.base + (uint64_t)v.size;
        const uint64_t pLo = mcla::kernel::kPhysArenaBeginVa;
        const uint64_t pHi = (uint64_t)mcla::kernel::kPhysArenaEndVa;
        const uint64_t lo = vLo > pLo ? vLo : pLo;
        const uint64_t hi = vHi < pHi ? vHi : pHi;
        return hi > lo ? (hi - lo) : 0;
    }

    struct F640Counters
    {
        std::atomic<uint64_t> calls{0};
        std::atomic<uint64_t> notAView{0};
        std::atomic<uint64_t> translated{0};
        std::atomic<uint64_t> dropped{0};
        std::atomic<uint64_t> dropSeq{0};
        std::atomic<uint32_t> adopted{0};

        std::atomic<uint64_t> lowRegion{0};
    };
    F640Counters g_f640;

    constexpr uint64_t kF640PrintHead = 32;
    constexpr uint64_t kF640PrintMod = 200;
    bool F640Allow(uint64_t n) { return n <= kF640PrintHead || (n % kF640PrintMod) == 0; }

    std::mutex g_reportMutex;
    BootReport g_report;
    std::atomic<bool> g_bootDone{false};

    thread_local const PPCContext* g_faultCtx = nullptr;
    thread_local const char* g_faultCtxTag = "none";

    std::atomic<const PPCContext*> g_bootWorkerCtx{nullptr};
    uintptr_t g_moduleBase = 0;
    static DWORD s_bootWorkerThreadId = 0;

    std::atomic<DWORD> s_parkSamplerTid{0};

    constexpr uint32_t kB1WatchVas[2] = {0xC6157B80u, 0xC6167C00u};
    std::atomic<uint32_t> g_b1Hit[2]{};
    std::atomic<uint32_t> g_b1Logged{0};

    bool B1HandleSingleStep(PEXCEPTION_POINTERS ei) {
        CONTEXT* c = ei->ContextRecord;
        if (c == nullptr) return false;
        int slot = -1;
        if (c->Dr6 & 1ULL) slot = 0;
        else if (c->Dr6 & 2ULL) slot = 1;
        if (slot < 0) return false;
        const uint32_t n = g_b1Hit[slot].fetch_add(1) + 1;
        const uint32_t ln = g_b1Logged.fetch_add(1) + 1;
        uint32_t glr = 0;
        if (const PPCContext* pc = GetPPCContext()) glr = (uint32_t)pc->lr;
        const uintptr_t rip = (uintptr_t)c->Rip;
        const uintptr_t rv = (g_moduleBase != 0 && rip >= g_moduleBase) ? rip - g_moduleBase : rip;
        if (ln <= 48) {
            MCLA_LOG_WARN("B1-WATCH slot={} va={:08X} hits={} tid={} hostRIP=0x{:X} guestLR={:08X}",
                          slot, kB1WatchVas[slot], n, GetCurrentThreadId(), rv, glr);
        } else {
            c->Dr7 &= ~(1ULL << 0 | 1ULL << 2);
        }
        c->Dr6 = 0;
        return true;
    }

    void B1ArmCurrentThreadImpl() {
        if (g_base == nullptr) {
            MCLA_LOG_WARN("B1-ARM tid={} SKIP base=null", GetCurrentThreadId());
            return;
        }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        HANDLE self = GetCurrentThread();
        if (!GetThreadContext(self, &ctx)) {
            MCLA_LOG_WARN("B1-ARM tid={} FAIL getcontext err={}", GetCurrentThreadId(), GetLastError());
            return;
        }
        ctx.Dr0 = (DWORD64)(uintptr_t)(g_base + kB1WatchVas[0]);
        ctx.Dr1 = (DWORD64)(uintptr_t)(g_base + kB1WatchVas[1]);
        ctx.Dr6 = 0;
        ctx.Dr7 = (1ULL << 0) | (2ULL << 16) | (3ULL << 18)
                | (1ULL << 2) | (2ULL << 20) | (3ULL << 22);
        const bool ok = SetThreadContext(self, &ctx) != 0;
        MCLA_LOG_WARN("B1-ARM tid={} ok={} dr0={:X} dr1={:X}", GetCurrentThreadId(), ok,
                      (uintptr_t)ctx.Dr0, (uintptr_t)ctx.Dr1);
    }

    namespace {
        uintptr_t g_b1gHost = 0;
        SIZE_T g_b1gLen = 0;
        std::atomic<bool> g_b1gArmed{false};
        std::atomic<bool> g_b1gSelfTest{false};
        std::atomic<uint32_t> g_b1gTrips{0};
        std::atomic<uint32_t> g_b1gSelfTests{0};
        std::atomic<uint32_t> g_b1gLogged{0};

        constexpr int kB1gPages = 32;
        std::atomic<uintptr_t> g_b1gPages[kB1gPages];
        std::atomic<int> g_b1gPageN{0};

        bool B1GuardOwns(uintptr_t page) {
            const int n = g_b1gPageN.load(std::memory_order_acquire);
            for (int i = 0; i < n; ++i) {
                if (g_b1gPages[i].load(std::memory_order_relaxed) == page) return true;
            }
            return false;
        }

        void B1GuardClaim(uintptr_t page) {
            const int n = g_b1gPageN.load(std::memory_order_relaxed);
            if (n >= kB1gPages) return;
            g_b1gPages[n].store(page, std::memory_order_relaxed);
            g_b1gPageN.store(n + 1, std::memory_order_release);
        }
    }

    bool B1GuardHandle(PEXCEPTION_POINTERS ei) {
        const EXCEPTION_RECORD* rec = ei->ExceptionRecord;
        if (rec == nullptr || rec->ExceptionCode != 0xC0000005L ||
            rec->NumberParameters < 2) {
            return false;
        }
        const uintptr_t fa = (uintptr_t)rec->ExceptionInformation[1];
        constexpr uintptr_t kPage = 0xFFFull;
        if (!B1GuardOwns(fa & ~kPage)) return false;
        const uint32_t n = g_b1gTrips.fetch_add(1) + 1;
        const bool wantWrite = (rec->ExceptionInformation[0] == 1);
        const bool wasWatched = g_b1gArmed.load(std::memory_order_acquire);
        DWORD old = 0;
        const uintptr_t page = fa & ~kPage;
        VirtualProtect((void*)page, 4096, PAGE_READWRITE, &old);
        g_b1gArmed.store(false, std::memory_order_release);
        if (g_b1gSelfTest.load()) {
            g_b1gSelfTests.fetch_add(1);
            MCLA_LOG_WARN("B1-GUARD tag=SELFTEST trip={} addr={:X} want={} tid={}", n, fa,
                          wantWrite ? "W" : "R", GetCurrentThreadId());
            return true;
        }
        if (g_b1gLogged.fetch_add(1) < 48) {
            const uintptr_t rip = (uintptr_t)ei->ContextRecord->Rip;
            const uintptr_t rv =
                (g_moduleBase != 0 && rip >= g_moduleBase) ? rip - g_moduleBase : rip;
            uint32_t glr = 0;
            if (const PPCContext* pc = GetPPCContext()) glr = (uint32_t)pc->lr;
            MCLA_LOG_WARN("B1-GUARD tag={} trip={} addr={:X} want={} hostRIP=0x{:X} "
                          "guestLR={:08X} tid={}",
                          wasWatched ? "ACCESS" : "LATE", n, fa, wantWrite ? "W" : "R",
                          rv, glr, GetCurrentThreadId());
        }
        return true;
    }

    void B1GuardArmImpl(uint32_t guestVa) {
        if (g_base == nullptr || guestVa == 0) return;
        constexpr SIZE_T kLen = 4096;
        const uintptr_t host = (uintptr_t)(g_base + guestVa) & ~(uintptr_t)0xFFF;
        DWORD old = 0;
        g_b1gHost = host;
        g_b1gLen = kLen;
        if (!VirtualProtect((void*)host, kLen, PAGE_NOACCESS, &old)) {
            MCLA_LOG_WARN("B1-GUARD arm-FAIL va={:08X} host={:X} err={}", guestVa, host,
                          GetLastError());
            return;
        }
        B1GuardClaim(host);
        g_b1gArmed.store(true, std::memory_order_release);
        g_b1gSelfTest.store(true, std::memory_order_release);
        volatile uint32_t sink = 0;
        sink = *reinterpret_cast<volatile uint32_t*>(host);
        (void)sink;
        g_b1gSelfTest.store(false, std::memory_order_release);
        const bool rearmed =
            VirtualProtect((void*)host, kLen, PAGE_NOACCESS, &old) != 0;
        if (rearmed) g_b1gArmed.store(true, std::memory_order_release);
        MCLA_LOG_WARN("B1-GUARD armed va={:08X} host={:X} live={} selftests={} trips={}",
                      guestVa, host, rearmed ? 1 : 0, g_b1gSelfTests.load(),
                      g_b1gTrips.load());
    }

    void HeapGuardDisarmImpl();
    void HeapGuardArmImpl();
    namespace {
        constexpr uint32_t kHeapHdrVa = mcla::kernel::kUserHeapArenaVa;
        constexpr uintptr_t kHdrCapEnd = 8;
        constexpr uintptr_t kHdrEnd = 0x28;
        uintptr_t g_hgPage = 0;
        std::atomic<bool> g_hgLive{false};
        std::atomic<bool> g_hgSelfTest{false};
        std::atomic<uint32_t> g_hgSelfTests{0};
            std::atomic<uint32_t> g_hgTrips{0};
        std::atomic<uint32_t> g_hgCapTrips{0};
        std::atomic<uint32_t> g_hgHdrTrips{0};
        std::atomic<uint32_t> g_hgFragTrips{0};
        std::atomic<uint32_t> g_hgLogged{0};

        std::atomic<uint32_t> g_hgSelfTestLogged{0};
        constexpr uint32_t kHgSelfTestLogCap = 8;

        constexpr uint32_t kPhysHdrVa = mcla::kernel::kPhysArenaBeginVa;
        uintptr_t g_pgPage = 0;
        std::atomic<bool> g_pgLive{false};
        std::atomic<bool> g_pgSelfTest{false};
        std::atomic<uint32_t> g_pgSelfTests{0};
        std::atomic<uint32_t> g_pgTrips{0};
        std::atomic<uint32_t> g_pgLogged{0};

        std::atomic<uint32_t> g_hgTripGen{0};

        uint32_t g_hgArmedTripGen = 0;

        std::atomic<uint32_t> g_hgRepairLog{0};

        std::atomic<uint32_t> g_hgRepairProofLog{0};
        thread_local bool t_hgRepairProof = false;

        std::recursive_mutex g_hgMtx;
        int32_t g_hgDepth = 0;

        thread_local int t_hgWin = 0;

        void PhysGuardDisarmImpl() {
            if (g_pgPage == 0 || !g_pgLive.load(std::memory_order_relaxed)) return;
            g_pgLive.store(false, std::memory_order_relaxed);
            DWORD old = 0;
            VirtualProtect((void *)g_pgPage, 4096, PAGE_READWRITE, &old);
        }

        void PhysGuardForeignTripForTest() {
            std::thread t([] {
                g_pgLive.store(false, std::memory_order_relaxed);
                DWORD old = 0;
                VirtualProtect((void*)g_pgPage, 4096, PAGE_READWRITE, &old);
                g_hgTripGen.fetch_add(1, std::memory_order_relaxed);
            });
            t.join();
        }

        void PhysGuardArmImpl() {

            if (g_base == nullptr || g_pgPage == ~(uintptr_t)0) return;
            if (g_pgPage == 0) {

                uint8_t* const inst = PhysHeapInstanceMem();
                g_pgPage = (inst != nullptr) ? ((uintptr_t)inst & ~(uintptr_t)0xFFF)
                                            : (((uintptr_t)(g_base + kPhysHdrVa)) & ~(uintptr_t)0xFFF);
                MCLA_LOG_WARN("F388-PHYSGUARD target={} page={:X} inst={:p} arena_base_guest={:08X}",
                              inst != nullptr ? "detached-instance" : "arena-base(attached)",
                              g_pgPage, (void*)inst, kPhysHdrVa);
                DWORD old = 0;
                if (!VirtualProtect((void *)g_pgPage, 4096, PAGE_NOACCESS, &old)) {
                    MCLA_LOG_WARN("F388-PHYSGUARD arm-FAIL page={:X} err={}", g_pgPage,
                                  GetLastError());
                    g_pgPage = ~(uintptr_t)0;
                    return;
                }
                g_pgLive.store(true);
                g_pgSelfTest.store(true);
                volatile uint32_t sink = 0;
                sink = *reinterpret_cast<volatile uint32_t *>(g_pgPage);
                (void)sink;
                g_pgSelfTest.store(false);

                if (VirtualProtect((void *)g_pgPage, 4096, PAGE_NOACCESS, &old))
                    g_pgLive.store(true, std::memory_order_relaxed);

                const uint32_t stBefore = g_pgSelfTests.load();
                uint32_t xthread = 0;
                try {
                    t_hgRepairProof = true;
                    PhysGuardForeignTripForTest();
                    HeapGuardDisarmImpl();
                    HeapGuardDisarmImpl();
                    HeapGuardArmImpl();
                    HeapGuardArmImpl();
                    t_hgRepairProof = false;
                    g_pgSelfTest.store(true);
                    volatile uint32_t sink2 = 0;
                    sink2 = *reinterpret_cast<volatile uint32_t *>(g_pgPage);
                    (void)sink2;
                    g_pgSelfTest.store(false);
                    xthread = g_pgSelfTests.load() - stBefore;
                } catch (...) {
                    t_hgRepairProof = false;

                    xthread = 0;
                }

                if (VirtualProtect((void *)g_pgPage, 4096, PAGE_NOACCESS, &old))
                    g_pgLive.store(true, std::memory_order_relaxed);
                MCLA_LOG_WARN("F388-PHYSGUARD SELFTEST done page={:X} selftests={} xthread={} "
                              "(selftests MUST be 1 and xthread MUST be 1, else this probe is blind)",
                              g_pgPage, g_pgSelfTests.load(), xthread);
                return;
            }
            if (g_pgLive.load(std::memory_order_relaxed)) return;
            DWORD old = 0;
            if (VirtualProtect((void *)g_pgPage, 4096, PAGE_NOACCESS, &old))
                g_pgLive.store(true, std::memory_order_relaxed);
        }

        bool PhysGuardHandle(PEXCEPTION_POINTERS ei) {
            if (g_pgPage == 0) return false;
            const EXCEPTION_RECORD *rec = ei->ExceptionRecord;
            if (rec == nullptr || rec->ExceptionCode != 0xC0000005L || rec->NumberParameters < 2)
                return false;
            const uintptr_t fa = (uintptr_t)rec->ExceptionInformation[1];
            if ((fa & ~0xFFFull) != g_pgPage) return false;
            std::lock_guard<std::recursive_mutex> lk(g_hgMtx);
            const bool wasLive = g_pgLive.exchange(false);
            DWORD old = 0;
            VirtualProtect((void *)g_pgPage, 4096, PAGE_READWRITE, &old);

            g_hgTripGen.fetch_add(1, std::memory_order_relaxed);
            const uint32_t n = g_pgTrips.fetch_add(1) + 1;
            const uintptr_t rip = (uintptr_t)ei->ContextRecord->Rip;
            const uintptr_t mb = g_moduleBase ? g_moduleBase : 1;
            if (g_pgSelfTest.load()) {
                g_pgSelfTests.fetch_add(1);
                MCLA_LOG_WARN("F388-PHYSGUARD SELFTEST trip={} page={:X}", n, g_pgPage);
                return true;
            }
            if (g_pgLogged.fetch_add(1) < 3) {
                MCLA_LOG_ERROR("F388-PHYSGUARD trip={} off={:#X} want={} live={} hostRVA={:#x} "
                               "tid={} backtrace:",
                               n, fa - g_pgPage, rec->ExceptionInformation[0] == 1 ? "W" : "R",
                               wasLive, (uintptr_t)(mb ? rip - mb : rip), GetCurrentThreadId());
                void *frames[16] = {};
                const WORD nf = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
                for (WORD i = 0; i < nf; ++i) {
                    const uintptr_t f = (uintptr_t)frames[i];
                    const bool inMod = mb && f >= mb && f < mb + 0x08000000u;
                    MCLA_LOG_ERROR("F388-PHYSGUARD-BT frame={}/{} rva={:x} inmod={}",
                                   static_cast<int>(i), static_cast<int>(nf),
                                   static_cast<unsigned long long>(inMod ? f - mb : f),
                                   inMod ? 1 : 0);
                }
            }
            spdlog::default_logger()->flush();
            return true;
        }
    }

    bool HeapGuardHandle(PEXCEPTION_POINTERS ei) {
        if (g_hgPage == 0) return false;
        const EXCEPTION_RECORD* rec = ei->ExceptionRecord;
        if (rec == nullptr || rec->ExceptionCode != 0xC0000005L || rec->NumberParameters < 2)
            return false;
        const uintptr_t fa = (uintptr_t)rec->ExceptionInformation[1];
        if ((fa & ~0xFFFull) != g_hgPage) return false;

        std::lock_guard<std::recursive_mutex> lk(g_hgMtx);
        const bool wasLive = g_hgLive.exchange(false);
        const uintptr_t off = fa - g_hgPage;
        const bool wantWrite = (rec->ExceptionInformation[0] == 1);
        const uint32_t n = g_hgTrips.fetch_add(1) + 1;
        (void)off;
        if (off < kHdrCapEnd)
            g_hgCapTrips.fetch_add(1);
        else if (off < kHdrEnd)
            g_hgHdrTrips.fetch_add(1);
        else
            g_hgFragTrips.fetch_add(1);
        DWORD old = 0;
        VirtualProtect((void*)g_hgPage, 4096, PAGE_READWRITE, &old);

        g_hgTripGen.fetch_add(1, std::memory_order_relaxed);
        const uintptr_t rip = (uintptr_t)ei->ContextRecord->Rip;
        const uintptr_t rv =
            (g_moduleBase != 0 && rip >= g_moduleBase) ? rip - g_moduleBase : rip;
        uint32_t glr = 0;
        if (const PPCContext* pc = GetPPCContext()) glr = (uint32_t)pc->lr;
        const bool isSelfTest = g_hgSelfTest.load();
        if (isSelfTest) {

            if (g_hgSelfTestLogged.fetch_add(1) < kHgSelfTestLogCap)
                MCLA_LOG_ERROR("F374-HEAPGUARD SELFTEST trip={} off={:#X} want={} live={} selftest=true "
                               "hostRIP=0x{:X} rva={:#X} guestLR={:08X} tid={} "
                               "(cap={},hdr={},frag={})",
                               n, off, wantWrite ? "W" : "R", wasLive, rip, rv,
                               glr, GetCurrentThreadId(), g_hgCapTrips.load(), g_hgHdrTrips.load(),
                               g_hgFragTrips.load());
            g_hgSelfTests.fetch_add(1);
        } else if (off < kHdrEnd && g_hgLogged.fetch_add(1) < 48) {
            MCLA_LOG_ERROR("F374-HEAPGUARD trip={} off={:#X} want={} live={} selftest={} "
                           "hostRIP=0x{:X} rva={:#X} guestLR={:08X} tid={} "
                           "(cap={},hdr={},frag={})",
                           n, off, wantWrite ? "W" : "R", wasLive, isSelfTest, rip, rv,
                           glr, GetCurrentThreadId(), g_hgCapTrips.load(), g_hgHdrTrips.load(),
                           g_hgFragTrips.load());
        }
        spdlog::default_logger()->flush();
        return true;
    }

    void HeapGuardDisarmImpl() {
        std::lock_guard<std::recursive_mutex> lk(g_hgMtx);
        ++g_hgDepth;
        ++t_hgWin;
        PhysGuardDisarmImpl();
        if (g_hgPage == 0 || !g_hgLive.load(std::memory_order_relaxed)) return;
        g_hgLive.store(false, std::memory_order_relaxed);
        DWORD old = 0;
        VirtualProtect((void*)g_hgPage, 4096, PAGE_READWRITE, &old);
    }

    void HeapGuardArmImpl() {
        std::lock_guard<std::recursive_mutex> lk(g_hgMtx);
        if (g_hgDepth > 0) --g_hgDepth;
        if (t_hgWin > 0) --t_hgWin;

        const bool stranded = (g_hgDepth != 0);
        if (stranded && g_hgArmedTripGen == g_hgTripGen.load(std::memory_order_relaxed)) {
            return;
        }
        PhysGuardArmImpl();
        g_hgArmedTripGen = g_hgTripGen.load(std::memory_order_relaxed);
        if (stranded) {
            if (t_hgRepairProof) {

                if (g_hgRepairProofLog.fetch_add(1) == 0) {
                    char lbuf[224];
                    std::snprintf(lbuf, sizeof(lbuf),
                                  "F637-PROOF depth=%d tripGen=%u armedGen=%u - page(s) re-armed "
                                  "OVER a still-open window (deliberate proof; GUARDREPAIR one-shot preserved)",
                                  (int)g_hgDepth, g_hgArmedTripGen, (unsigned)g_hgTripGen.load());
                    BootReportError(lbuf);
                }
            } else if (g_hgRepairLog.fetch_add(1) == 0) {

                char lbuf[224];
                std::snprintf(lbuf, sizeof(lbuf),
                              "F637-GUARDREPAIR depth=%d tripGen=%u armedGen=%u - page(s) re-armed "
                              "OVER a still-open window; a thread has stranded g_hgDepth",
                              (int)g_hgDepth, g_hgArmedTripGen, (unsigned)g_hgTripGen.load());
                BootReportError(lbuf);
            }
        }

        if (g_hgPage == ~(uintptr_t)0) return;
        if (g_hgPage == 0) {
            if (g_base == nullptr) return;

            uint8_t* const inst = UserHeapInstanceMem();
            g_hgPage = (inst != nullptr) ? ((uintptr_t)inst & ~(uintptr_t)0xFFF)
                                        : (((uintptr_t)(g_base + kHeapHdrVa)) & ~(uintptr_t)0xFFF);

            DWORD old = 0;
            if (!VirtualProtect((void*)g_hgPage, 4096, PAGE_NOACCESS, &old)) {
                MCLA_LOG_WARN("F374-HEAPGUARD arm-FAIL page={:X} err={}", g_hgPage, GetLastError());
                g_hgPage = ~(uintptr_t)0;
                return;
            }
            g_hgLive.store(true);
            g_hgSelfTest.store(true);
            volatile uint32_t sink = 0;
            sink = *reinterpret_cast<volatile uint32_t*>(g_hgPage);
            (void)sink;
            g_hgSelfTest.store(false);

            if (VirtualProtect((void*)g_hgPage, 4096, PAGE_NOACCESS, &old))
                g_hgLive.store(true, std::memory_order_relaxed);
            MCLA_LOG_WARN("F374-HEAPGUARD SELFTEST done page={:X} trips={} selftests={} "
                          "(selftests MUST be 1, else this probe is blind)",
                          g_hgPage, g_hgTrips.load(), g_hgSelfTests.load());
            return;
        }
        if (g_hgLive.load(std::memory_order_relaxed)) return;
        DWORD old = 0;
        if (VirtualProtect((void*)g_hgPage, 4096, PAGE_NOACCESS, &old))
            g_hgLive.store(true, std::memory_order_relaxed);
    }

    std::unordered_map<uintptr_t, uint32_t> g_hostToGuest;
    void InsertFunction(uint32_t guest, PPCFunc* host)
    {
        PPC_LOOKUP_FUNC(g_base, guest) = host;
    }

    static uint32_t ReadU32BE(uint8_t* base, uint32_t guestAddr)
    {
        return __builtin_bswap32(*(volatile uint32_t*)(base + guestAddr));
    }

    static void WriteU32BE(uint8_t* base, uint32_t guestAddr, uint32_t value)
    {
        *(volatile uint32_t*)(base + guestAddr) = __builtin_bswap32(value);
    }

    bool AllocateGuestMemory()
    {

        if (mcla::kernel::g_memory.base != nullptr && mcla::kernel::g_memory.size >= GuestMemorySize)
        {
            g_base = mcla::kernel::g_memory.base;
        }
        else
        {
            const char* wwEnv = std::getenv("MCLA_NO_WRITE_WATCH");
            const DWORD wwFlags = (wwEnv && wwEnv[0] == '1') ? 0u : MEM_WRITE_WATCH;
            g_base = (uint8_t*)VirtualAlloc((void*)GuestMemoryBase, GuestMemorySize, MEM_COMMIT | MEM_RESERVE | wwFlags, PAGE_READWRITE);
            if (g_base == nullptr)
            {

                g_base = (uint8_t*)VirtualAlloc(nullptr, GuestMemorySize, MEM_COMMIT | MEM_RESERVE | wwFlags, PAGE_READWRITE);
            }
            if (g_base == nullptr && wwFlags != 0u)
            {
                g_base = (uint8_t*)VirtualAlloc((void*)GuestMemoryBase, GuestMemorySize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                if (g_base == nullptr)
                {
                    g_base = (uint8_t*)VirtualAlloc(nullptr, GuestMemorySize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                }
            }
            if (g_base == nullptr)
            {
                return false;
            }

            mcla::kernel::g_memory.base = g_base;
            mcla::kernel::g_memory.size = GuestMemorySize;
        }

        DWORD oldProtect;
        VirtualProtect(g_base, 4096, PAGE_NOACCESS, &oldProtect);
        mcla::kernel::InitGuestWriteWatch(g_base, GuestMemorySize);

        return true;
    }

    void InstallGuestImage(const Image& image)
    {
        std::memcpy(g_base + image.base, image.data.get(), image.size);
    }

    __attribute__((noinline)) void DumpImageRegion(uint32_t guestAddr, uint32_t words)
    {
        char lbuf[512];
        size_t o = 0;
        o += std::snprintf(lbuf + o, sizeof(lbuf) - o, "[boot] region-dump 0x%08X:", guestAddr);
        for (uint32_t i = 0; i < words; i++)
        {
            uint32_t v = ReadU32BE(g_base, guestAddr + i * 4);
            o += std::snprintf(lbuf + o, sizeof(lbuf) - o, " %08X", v);
        }
        BootReportInfo(lbuf);
    }

    size_t InstallFunctionTable()
    {
        size_t inserted = 0;
        PPCFunc* forceHost = nullptr;
        g_hostToGuest.clear();
        for (size_t i = 0; PPCFuncMappings[i].host != nullptr; i++)
        {
            const uint32_t guest = (uint32_t)PPCFuncMappings[i].guest;
            PPCFunc* host = PPCFuncMappings[i].host;
            InsertFunction(guest, host);
            g_hostToGuest.emplace((uintptr_t)host, guest);
            inserted++;
            if (guest == 0x821A5CC0u) forceHost = host;
        }
        if (forceHost != nullptr)
        {
            InsertFunction(0x821A5CC0u, forceHost);
            char lbuf[128];
            std::snprintf(lbuf, sizeof(lbuf),
                          "[boot] force-map 821A5CC0 -> %p",
                          (void*)forceHost);
            BootReportInfo(lbuf);
        }
        return inserted;
    }

    namespace {
        constexpr size_t F609PcrSize = 0xAB0;
        constexpr size_t F609TlsSize = 0x100;
        constexpr size_t F609TebSize = 0x2E0;
        constexpr size_t F609StackSize = 0x40000;
        constexpr size_t F609TotalSize = F609PcrSize + F609TlsSize + F609TebSize + F609StackSize;
        constexpr size_t F609TebOffset = F609PcrSize + F609TlsSize;

        std::mutex g_f609TagMutex;
        std::unordered_map<uint32_t, const char*> g_f609Tags;

        void RegisterBlockTag(uint32_t pcrVa, const char* tag)
        {
            if (pcrVa == 0 || tag == nullptr)
                return;
            std::lock_guard lock(g_f609TagMutex);
            g_f609Tags[pcrVa] = tag;
        }
    }

    void SetupInitialContext(PPCContext& ctx)
    {
        std::memset(&ctx, 0, sizeof(ctx));

        ctx.fpscr.csr = ctx.fpscr.getcsr() | 0x1F80;

        constexpr uint32_t StackTop = 0x8F000000u;
        constexpr uint32_t StackSize = 0x200000u;
        std::memset(g_base + StackTop - StackSize, 0, StackSize);

        ctx.r1.u32 = StackTop;
        ctx.msr = 0x200A000;

        ctx.r3.u32 = 0x82000000;
        ctx.r4.u32 = 1;
        ctx.r5.u32 = 0;

        constexpr uint32_t ThreadBlock = 0x8F200000u;
        constexpr uint32_t TableBase = ThreadBlock + 0x1000;
        constexpr uint32_t Descriptor = ThreadBlock + 0x2000;
        constexpr uint32_t FuncBlock = ThreadBlock + 0x3000;
        constexpr uint32_t AllocFnGuest = ThreadBlock + 0x4000;
        constexpr uint32_t FreeFnGuest = ThreadBlock + 0x4010;
        constexpr uint32_t Teb = ThreadBlock + 0x5000;

        const auto storeU32 = [](uint32_t guestAddr, uint32_t value) {
            *(volatile uint32_t*)(g_base + guestAddr) = __builtin_bswap32(value);
        };

        std::memset(g_base + ThreadBlock, 0, 0x10000);

        ctx.r13.u32 = ThreadBlock;
        storeU32(ThreadBlock + 0x000, TableBase);
        storeU32(ThreadBlock + 0x100, Teb);
        *(volatile uint8_t*)(g_base + ThreadBlock + 0x10C) = 0;
        storeU32(ThreadBlock + 0x150, 0);

        storeU32(TableBase + 28, Descriptor);
        storeU32(Descriptor + 0, FuncBlock);
        storeU32(FuncBlock + 8, AllocFnGuest);
        storeU32(FuncBlock + 12, FreeFnGuest);

        InsertFunction(AllocFnGuest, &__xtl_alloc);
        InsertFunction(FreeFnGuest, &__xtl_free);

        RegisterBlockTag(ThreadBlock, "boot-worker:static-8F200000");

        (void)0;
    }

    static constexpr uint32_t kCrtXcuBegin = 0x827D0010u;
    static constexpr uint32_t kCrtXcuEnd   = 0x827D13E0u;
    static constexpr uint32_t kCrtWalker   = 0x82132740u;
    static constexpr uint32_t kCrtWalkCall = 0x82132318u;
    static constexpr uint32_t kCrtXcuMaxSlots = 8192u;

    static constexpr uint32_t kTextLo = 0x82130000u, kTextHi = 0x827BDCE4u;
    static constexpr uint32_t kRdataLo = 0x82000600u, kRdataHi = 0x82102824u;
    static constexpr uint32_t kDataLo = 0x827D0000u, kDataHi = 0x8294A72Cu;

    static constexpr uint32_t kHostSubstSlots[] = {
        0x827D8380u, 0x827D838Cu, 0x8288E5ACu, 0x82860AF4u, 0x82860AF8u};

    static constexpr uint32_t kD22E8Sites[] = {
        0x827A7FCCu, 0x827A821Cu, 0x827AD164u, 0x827AFC74u, 0x827B0534u,
        0x827B0554u, 0x827B0574u, 0x827B0594u, 0x827B1044u, 0x827B1064u,
        0x827B10C4u, 0x827B4B54u, 0x827B4B74u, 0x827B4B94u, 0x827B4EA0u};

    struct CrtReg {
        uint32_t site, node, name, buf, size;
    };

    static bool DecodeCrtRegistration(uint32_t site, CrtReg& out, const char** why)
    {
        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
        static constexpr uint32_t kUnset = 0xDEADBEEFu;
        static constexpr int kNoPos = -1;
        uint32_t hi[32];
        uint32_t reg[32] = {};
        int pos[4];
        int lastReset = kNoPos;
        for (uint32_t i = 0; i < 32; ++i)
            hi[i] = kUnset;
        hi[0] = 0;
        for (uint32_t i = 0; i < 4; ++i)
            pos[i] = kNoPos;
        int p = 0;
        for (uint32_t back = 0x30u; back >= 4; back -= 4, ++p)
        {
            uint32_t w = 0;
            if (!mem.ReadU32BE(site - back, &w)) { *why = "UNREADABLE-TEXT"; return false; }
            const uint32_t op = w >> 26, T = (w >> 21) & 0x1Fu, A = (w >> 16) & 0x1Fu;
            const uint32_t uimm = w & 0xFFFFu;
            const uint32_t simm = static_cast<uint32_t>(
                static_cast<int32_t>(static_cast<int16_t>(static_cast<uint16_t>(uimm))));
            if (op == 15 && A == 0) {
                hi[T] = simm << 16; continue;
            }
            if ((op == 14 || op == 24) && hi[A] != kUnset) {
                reg[T] = (op == 14) ? (hi[A] + simm) : (hi[A] | uimm);
                if (T >= 3 && T <= 6) pos[T - 3] = p;
                continue;
            }

            for (uint32_t i = 0; i < 32; ++i)
                hi[i] = kUnset;
            hi[0] = 0;
            for (uint32_t i = 0; i < 4; ++i)
                pos[i] = kNoPos;
            for (uint32_t i = 0; i < 32; ++i)
                reg[i] = 0;
            lastReset = p;
        }
        for (uint32_t i = 0; i < 4; ++i)
            if (pos[i] <= lastReset) { *why = "ARG-NOT-AFTER-RESET"; return false; }
        out.site = site; out.node = reg[3]; out.name = reg[4];
        out.buf = reg[5]; out.size = reg[6];
        if (out.node == 0 || out.name == 0 || out.buf == 0) { *why = "NULL-ARG"; return false; }
        if (out.size == 0 || out.size > (64u << 20)) { *why = "SIZE-SHAPE"; return false; }
        if (out.node < kDataLo || out.node + 16u > kDataHi) { *why = "NODE-NOT-STATIC-DATA"; return false; }
        if (out.name < kRdataLo || out.name >= kRdataHi) { *why = "NAME-NOT-RDATA"; return false; }
        if (out.buf < kDataLo || out.buf >= kDataHi) { *why = "BUF-NOT-STATIC-DATA"; return false; }
        *why = "OK";
        return true;
    }

    static void CensusCrtXcu()
    {
        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();

        char lbuf[768];

        uint32_t firstWord = 0, endWord = 0;
        const bool beginReadOk = mem.ReadU32BE(kCrtXcuBegin, &firstWord);
        const bool endReadOk = mem.ReadU32BE(kCrtXcuEnd, &endWord);
        const bool endSentinelOk = endReadOk && endWord == 0;
        uint32_t slots = 0, nonNull = 0, lo = 0, last = 0, unmapped = 0, truncated = 0;

        uint32_t entries = 0, entriesInText = 0, ffffffff = 0, outOfText = 0;
        uint32_t firstEntry = 0, orderBreaks = 0, adjacentPairs = 0;
        uint32_t regionWords = 0, regionReadFail = 0, prevEntry = 0;
        if (endSentinelOk)
        {

            for (uint32_t va = kCrtXcuBegin; va < kCrtXcuEnd && slots < kCrtXcuMaxSlots; va += 4)
            {
                uint32_t v = 0;
                if (!mem.ReadU32BE(va, &v)) { truncated = 1; break; }
                ++slots;
                if (v == 0)
                    continue;
                if (v < kTextLo || v > kTextHi) { truncated = 2; break; }
                ++nonNull;

                if (g_base != nullptr && PPC_LOOKUP_FUNC(g_base, v) == nullptr)
                    ++unmapped;
                if (lo == 0) lo = v;
                last = v;
            }

            for (uint32_t va = kCrtXcuBegin; va < kCrtXcuEnd && regionWords < kCrtXcuMaxSlots; va += 4)
            {
                uint32_t v = 0;
                if (!mem.ReadU32BE(va, &v)) { regionReadFail = 1; break; }
                ++regionWords;
                if (v == 0xFFFFFFFFu) { ++ffffffff; continue; }
                if (v == 0) continue;
                if (firstEntry == 0) firstEntry = regionWords;
                if (prevEntry != 0)
                {
                    ++adjacentPairs;
                    if (v < prevEntry) ++orderBreaks;
                }
                prevEntry = v;
                ++entries;
                if (v >= kTextLo && v <= kTextHi) ++entriesInText; else ++outOfText;
            }
        }
        std::snprintf(lbuf, sizeof(lbuf),
                      "F640-XCU-TABLE begin=%08X end=%08X slots=%u nonNull=%u first=%08X "
                      "last=%08X unmapped=%u truncated=%u walker=%08X callSite=%08X "
                      "verify=%s",
                      kCrtXcuBegin, kCrtXcuEnd, slots, nonNull, lo, last, unmapped,
                      truncated, kCrtWalker, kCrtWalkCall,
                      endSentinelOk
                          ? "OK"
                          : (endReadOk ? "REFUSED-END-NOT-ZERO" : "REFUSED-END-UNREADABLE"));

        std::snprintf(lbuf + std::strlen(lbuf), sizeof(lbuf) - std::strlen(lbuf),
                      " beginReadOk=%d endReadOk=%d beginWord=%08X endWord=%08X "
                      "beginInText=%d endSentinel=%d regionWords=%u entries=%u "
                      "entriesInText=%u ffffffff=%u outOfText=%u firstEntry=%u "
                      "adjacentPairs=%u orderBreaks=%u regionReadFail=%d "
                      "textRange=%08X-%08X",
                      beginReadOk ? 1 : 0, endReadOk ? 1 : 0, firstWord, endWord,
                      (firstWord >= kTextLo && firstWord <= kTextHi) ? 1 : 0,
                      endSentinelOk ? 1 : 0, regionWords, entries, entriesInText,
                      ffffffff, outOfText, firstEntry, adjacentPairs, orderBreaks,
                      regionReadFail ? 1 : 0, kTextLo, kTextHi);
        BootReportInfo(lbuf);

        DumpImageRegion(kCrtXcuBegin, 8);
        DumpImageRegion(kCrtXcuEnd - 16, 4);

        uint32_t decoded = 0, refused = 0, collide = 0;
        for (const uint32_t site : kD22E8Sites)
        {
            CrtReg r{};
            const char* why = "?";
            if (!DecodeCrtRegistration(site, r, &why))
            {
                ++refused;
                std::snprintf(lbuf, sizeof(lbuf),
                              "F640-XCU-REG-REFUSE site=%08X reason=%s (nothing written)",
                              site, why);
                BootReportInfo(lbuf);
                continue;
            }
            ++decoded;
            bool hostSlot = false;
            for (const uint32_t s : kHostSubstSlots)
                for (uint32_t d = 0; d < 16u; d += 4)
                    if (r.node + d == s) hostSlot = true;
            if (hostSlot) ++collide;
            char name[48] = {0};
            (void)mem.ReadBytes(r.name, name, sizeof(name) - 1);
            std::snprintf(lbuf, sizeof(lbuf),
                          "F640-XCU-REG #%u site=%08X node=%08X name='%s' buf=%08X size=%u "
                          "nodeInStaticData=%d landsOnHostSubstitutedWord=%d",
                          decoded, r.site, r.node, name, r.buf, r.size,
                          (r.node >= kDataLo && r.node < kDataHi) ? 1 : 0, hostSlot ? 1 : 0);
            BootReportInfo(lbuf);
        }

        std::snprintf(lbuf, sizeof(lbuf),
                      "F640-XCU-SUMMARY tableSlots=%u nonNull=%u unmapped=%u truncated=%u "
                      "regSites=%u decoded=%u refused=%u hostSubstitutedCollisions=%u "
                      "walkerRunsThem=1 hostAddsSecondRun=0 ShadowsRegisteredByCtor=0 "
                      "-> the 'preload' half is closed; Shadows is a SERVE gap "
                      "(gpu_device.cpp AFB76-REFUSE), not a missing ctor",
                      slots, nonNull, unmapped, truncated,
                      static_cast<uint32_t>(sizeof(kD22E8Sites) / sizeof(kD22E8Sites[0])),
                      decoded, refused, collide);
        BootReportInfo(lbuf);
    }

    static void SeedEmbeddedNameList()
    {
        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
        constexpr uint32_t kListHead = 0x82860AF8;

        uint32_t head = 0;
        mem.ReadU32BE(kListHead, &head);
        int n = 0;
        int refused = 0;
        for (const uint32_t site : kD22E8Sites)
        {
            CrtReg r{};
            const char* why = "?";
            if (!DecodeCrtRegistration(site, r, &why)) { ++refused; continue; }
            mem.WriteU32BE(r.node + 0, r.name);
            mem.WriteU32BE(r.node + 4, r.buf);
            mem.WriteU32BE(r.node + 8, r.size);
            mem.WriteU32BE(r.node + 12, head);
            head = r.node;
            ++n;
        }

        if (n > 0)
            mem.WriteU32BE(kListHead, head);
        char lbuf[160];
        std::snprintf(lbuf, sizeof(lbuf),
                      "[boot] embed-seed %d CRT triples, listHead=%08X", n,
                      n > 0 ? head : 0u);
        BootReportInfo(lbuf);
        if (refused != 0)
        {
            std::snprintf(lbuf, sizeof(lbuf),
                          "[boot] embed-seed %d sites refused (decoded from image, not "
                          "written; the guest's own initialisers still run)",
                          refused);
            BootReportInfo(lbuf);
        }
    }

    static void ReplayDeadMemoryDeviceCtor()
    {
        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
        constexpr uint32_t kMemDeviceObj = 0x827D838C;
        constexpr uint32_t kFallbackPtr = 0x827D8380;
        constexpr uint32_t kMemVtable = 0x82012918;

        mem.WriteU32BE(kMemDeviceObj + 0, kMemVtable);

        mem.WriteU32BE(kFallbackPtr, kMemDeviceObj);

        SeedEmbeddedNameList();

        uint32_t vt = 0, fb = 0, head = 0;
        mem.ReadU32BE(kMemDeviceObj, &vt);
        mem.ReadU32BE(kFallbackPtr, &fb);
        mem.ReadU32BE(0x82860AF8u, &head);
        char lbuf[192];
        std::snprintf(lbuf, sizeof(lbuf),
                      "[boot] dead-ctor replay: vt@%08X=%08X fallback@%08X=%08X "
                      "listHead=%08X",
                      kMemDeviceObj, vt, kFallbackPtr, fb, head);
        BootReportInfo(lbuf);
    }

    void SeedPreBootSlots()
    {

        if (std::getenv("MCLA_BOOT_CENSUS")) {
            CensusCrtXcu();
        }

        ReplayDeadMemoryDeviceCtor();

        constexpr uint32_t SlotAddr = 0x8285FEA0;
        uint32_t slotValue = 0;
        std::memcpy(&slotValue, g_base + SlotAddr, sizeof(slotValue));
        const uint32_t slotBE = __builtin_bswap32(slotValue);
        if (slotBE != 0)
        {
            char lbuf[192];
            std::snprintf(lbuf, sizeof(lbuf), "[boot] pre-boot init: slot @0x%08X already 0x%08X; leaving as-is",
                          SlotAddr, slotBE);
            BootReportInfo(lbuf);
        }
        else
        {
            BootReportInfo("[boot] pre-boot init: slot @0x8285FEA0 left zero (dispatcher will loop)");
        }

        constexpr uint32_t TablePtrAddr = 0x8288E5AC;
        constexpr uint32_t ScratchTable = 0x8F207000;
        uint32_t tablePtrVal = 0;
        std::memcpy(&tablePtrVal, g_base + TablePtrAddr, sizeof(tablePtrVal));
        if (__builtin_bswap32(tablePtrVal) == 0)
        {
            const uint32_t scratchBE = __builtin_bswap32(ScratchTable);
            std::memcpy(g_base + TablePtrAddr, &scratchBE, sizeof(scratchBE));
            char lbuf[192];
            std::snprintf(lbuf, sizeof(lbuf), "[boot] pre-boot init: table ptr @0x%08X populated with scratch table 0x%08X",
                          TablePtrAddr, ScratchTable);
            BootReportInfo(lbuf);
        }
    }

}

GuestThreadBlock* AllocateGuestThreadBlock(const char* tag, uint32_t cpuNumber)
{

    GuestThreadBlock* block = new GuestThreadBlock();
    if (block == nullptr)
        return nullptr;

    block->pcr = static_cast<uint8_t*>(g_userHeap.Alloc(F609TotalSize));
    if (block->pcr == nullptr)
    {

        static std::atomic<uint32_t> s_f609Oom{0};
        const uint32_t n = s_f609Oom.fetch_add(1) + 1;
        if (n <= 16 || (n % 100) == 0)
        {
            char lbuf[192];
            std::snprintf(lbuf, sizeof(lbuf),
                          "F609-BLOCK-NULL #%u size=0x%zX cpu=%u tag=%s - block NOT published",
                          n, F609TotalSize, cpuNumber, tag ? tag : "?");
            BootReportInfo(lbuf);
        }
        delete block;
        return nullptr;
    }

    std::memset(block->pcr, 0, F609TotalSize);
    block->tag = tag;
    block->cpuNumber = cpuNumber;

    const uint32_t pcrVa = mcla::kernel::g_memory.MapVirtual(block->pcr);
    const uint32_t tlsVa = mcla::kernel::g_memory.MapVirtual(block->pcr + F609PcrSize);
    const uint32_t tebVa = mcla::kernel::g_memory.MapVirtual(block->pcr + F609TebOffset);
    const uint32_t topVa = mcla::kernel::g_memory.MapVirtual(block->pcr + F609TotalSize);

    const auto storeU32 = [pcr = block->pcr](size_t off, uint32_t value) {
        *reinterpret_cast<uint32_t*>(pcr + off) = __builtin_bswap32(value);
    };
    storeU32(0x000, tlsVa);
    storeU32(0x100, tebVa);
    block->pcr[0x10C] = static_cast<uint8_t>(cpuNumber);
    storeU32(F609PcrSize + 0x10, 0xFFFFFFFF);
    storeU32(F609TebOffset + 0x14C, GetCurrentThreadId());

    block->pcrVa = pcrVa;
    block->tlsVa = tlsVa;
    block->tebVa = tebVa;
    block->stackTopVa = topVa;

    RegisterBlockTag(pcrVa, tag);

    char lbuf[224];
    std::snprintf(lbuf, sizeof(lbuf),
                  "F609-BLOCK tag=%s pcr=%08X tls=%08X teb=%08X r1=%08X cpu=%u host=%p",
                  tag ? tag : "?", pcrVa, tlsVa, tebVa, topVa, cpuNumber,
                  static_cast<void*>(block->pcr));
    BootReportInfo(lbuf);
    return block;
}

uint32_t HostSynthR13()
{

    thread_local uint32_t s_pcrVa = 0;
    if (s_pcrVa == 0)
    {
        GuestThreadBlock* b = AllocateGuestThreadBlock("host-synth", 0);
        s_pcrVa = (b && b->valid()) ? b->pcrVa : 0x8F200000u;
    }
    return s_pcrVa;
}

void ReleaseGuestThreadBlock(GuestThreadBlock* block)
{
    if (block == nullptr)
        return;

    {
        std::lock_guard lock(g_f609TagMutex);
        g_f609Tags.erase(block->pcrVa);
    }
    g_userHeap.Free(block->pcr);
    delete block;
}

const char* LookupGuestThreadBlockTag(uint32_t pcrVa)
{
    std::lock_guard lock(g_f609TagMutex);
    const auto it = g_f609Tags.find(pcrVa);
    return it == g_f609Tags.end() ? nullptr : it->second;
}

PPC_FUNC_IMPL(__imp__sub_827B8B38);
PPC_FUNC(sub_827B8B38) {
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    constexpr uint32_t kMemDeviceObj = 0x827D838C;
    constexpr uint32_t kMemVtable = 0x82012918;
    mem.WriteU32BE(kMemDeviceObj + 0, kMemVtable);

    mem.WriteU32BE(0x827D8380, kMemDeviceObj);
}

PPC_FUNC_IMPL(__imp__sub_827B8B20);
PPC_FUNC(sub_827B8B20) {
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    mem.WriteU32BE(0x827D8388, 0x82012918);
}

namespace {

    const char* NearestFunctionName(uint64_t hostAddr)
    {
        static thread_local char buf[160];
        const uintptr_t pc = (uintptr_t)hostAddr;

        DWORD64 imageBase = 0;
        const PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &imageBase, nullptr);
        if (fn != nullptr)
        {
            const uintptr_t start = imageBase + fn->BeginAddress;
            auto it = g_hostToGuest.find(start);
            if (it != g_hostToGuest.end())
            {
                std::snprintf(buf, sizeof(buf), "0x%08x", it->second);
                return buf;
            }
        }

        {
            static std::once_flag symOnce;
            std::call_once(symOnce, []() {
                SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
                SymInitialize(GetCurrentProcess(), nullptr, TRUE);
            });
            SYMBOL_INFO* si = (SYMBOL_INFO*)buf;

            alignas(8) char scratch[sizeof(SYMBOL_INFO) + 96];
            si = (SYMBOL_INFO*)scratch;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 95;
            DWORD64 disp = 0;
            if (SymFromAddr(GetCurrentProcess(), pc, &disp, si))
            {
                std::snprintf(buf, sizeof(buf), "%s+0x%llx", si->Name,
                              (unsigned long long)disp);
                return buf;
            }
        }

        PPCFunc* closest = nullptr;
        for (size_t i = 0; PPCFuncMappings[i].host != nullptr; i++)
        {
            PPCFunc* h = PPCFuncMappings[i].host;
            if ((uintptr_t)h <= pc && (closest == nullptr || (uintptr_t)h > (uintptr_t)closest))
                closest = h;
        }
        if (closest != nullptr)
        {
            const uintptr_t start = (uintptr_t)closest;
            std::snprintf(buf, sizeof(buf), "0x%08x (+0x%llx)", g_hostToGuest[start],
                          (unsigned long long)(pc - start));
            return buf;
        }

        std::snprintf(buf, sizeof(buf), "host 0x%llx", (unsigned long long)hostAddr);
        return buf;
    }

    const char* GuestFnAtHostAddr(uint64_t hostAddr)
    {
        static thread_local char buf[80];
        DWORD64 imageBase = 0;
        const PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry((DWORD64)hostAddr, &imageBase, nullptr);
        if (fn == nullptr)
        {
            std::snprintf(buf, sizeof(buf), "no unwind entry");
            return buf;
        }
        const uintptr_t start = (uintptr_t)(imageBase + fn->BeginAddress);
        for (size_t i = 0; PPCFuncMappings[i].host != nullptr; i++)
        {
            if ((uintptr_t)PPCFuncMappings[i].host == start)
            {

                std::snprintf(buf, sizeof(buf), "guest 0x%08zX (host+0x%llX)", PPCFuncMappings[i].guest,
                              (unsigned long long)(hostAddr - start));
                return buf;
            }
        }
        std::snprintf(buf, sizeof(buf), "host 0x%llx, not a mapped guest fn",
                      (unsigned long long)start);
        return buf;
    }

    static void CaptureFaultInfo(EXCEPTION_POINTERS* info, BootReport& report, bool captureStack)
    {
        const uintptr_t pc = (uintptr_t)info->ContextRecord->Rip;

        if (captureStack)
        {
            void* frames[24] = {};
            const WORD n = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
            report.faultStack.clear();
            for (WORD i = 0; i < n; i++)
            {
                const uintptr_t fa = (uintptr_t)frames[i];
                char buf[128];
                std::snprintf(buf, sizeof(buf), "0x%016zx %s", (size_t)fa, NearestFunctionName(fa));
                report.faultStack.emplace_back(buf);
            }
        }

        DWORD64 imageBase = 0;
        const PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &imageBase, nullptr);
        if (fn != nullptr)
        {
            report.faultOwnerStart = imageBase + fn->BeginAddress;
            report.faultOwnerOffset = pc - report.faultOwnerStart;
        }
        report.faultInfo = NearestFunctionName(pc);
        report.faultHost = pc;
        report.faultRva = pc - g_moduleBase;
        report.faultCode = info->ExceptionRecord->ExceptionCode;
        report.faultAddr = (uintptr_t)info->ExceptionRecord->ExceptionInformation[1];
        report.readFault = info->ExceptionRecord->ExceptionInformation[0] == 0;

        report.faultRax = info->ContextRecord->Rax;
        report.faultRbx = info->ContextRecord->Rbx;
        report.faultRcx = info->ContextRecord->Rcx;
        report.faultRdx = info->ContextRecord->Rdx;
        report.faultRsi = info->ContextRecord->Rsi;
        report.faultRdi = info->ContextRecord->Rdi;
        report.faultR1 = g_faultCtx ? g_faultCtx->r1.u32 : 0;
        report.faultR3 = g_faultCtx ? g_faultCtx->r3.u32 : 0;
        report.faultR13 = g_faultCtx ? g_faultCtx->r13.u32 : 0;
        report.faultLR = g_faultCtx ? (uint32_t)g_faultCtx->lr : 0;
        if (g_faultCtx != nullptr)
        {
            std::memset(report.faultGpr, 0, sizeof(report.faultGpr));
            report.faultGpr[1] = g_faultCtx->r1.u32;
            report.faultGpr[3] = g_faultCtx->r3.u32;
            report.faultGpr[4] = g_faultCtx->r4.u32;
            report.faultGpr[5] = g_faultCtx->r5.u32;
            report.faultGpr[6] = g_faultCtx->r6.u32;
            report.faultGpr[7] = g_faultCtx->r7.u32;
            report.faultGpr[8] = g_faultCtx->r8.u32;
            report.faultGpr[9] = g_faultCtx->r9.u32;
            report.faultGpr[10] = g_faultCtx->r10.u32;
            report.faultGpr[13] = g_faultCtx->r13.u32;
        }

        std::memset(report.faultBytes, 0, sizeof(report.faultBytes));
        if (pc >= g_moduleBase)
            std::memcpy(report.faultBytes, (const void*)pc, sizeof(report.faultBytes));

        if (g_base != nullptr)
        {
            for (int i = 0; i < 16; i++)
                report.faultTable[i] = ReadU32BE(g_base, 0x827EB900u + (uint32_t)i * 4);
        }

        if (report.faultR1 != 0 && g_base != nullptr)
        {
            uint32_t callerLR = 0;
            std::memcpy(&callerLR, g_base + report.faultR1 + 88, sizeof(callerLR));
            report.faultCallerLR = callerLR;
        }
    }

    void LogReport()
    {
        std::scoped_lock lock(g_reportMutex);
        char lbuf[256];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] entry=0x%08X returned=%d",
                      g_report.entryGuest, g_report.returned ? 1 : 0);
        BootReportInfo(lbuf);
        if (g_report.returned)
            return;
        std::snprintf(lbuf, sizeof(lbuf), "[boot] fault: code=0x%08X read=%d addr=0x%016zX host=0x%016zX rva=0x%zX in %s",
                      g_report.faultCode, g_report.readFault ? 1 : 0, (size_t)g_report.faultAddr,
                      (size_t)g_report.faultHost, (size_t)g_report.faultRva, g_report.faultInfo.c_str());
        BootReportError(lbuf);
        if (g_report.faultOwnerStart != 0)
        {
            std::snprintf(lbuf, sizeof(lbuf), "[boot] fault owner host=0x%016zX +0x%zX",
                          (size_t)g_report.faultOwnerStart, (size_t)g_report.faultOwnerOffset);
            BootReportError(lbuf);
        }
        std::snprintf(lbuf, sizeof(lbuf), "[boot] r1=0x%08X r3=0x%08X r13=0x%08X lr=0x%08X callerLR=0x%08X",
                      g_report.faultR1, g_report.faultR3, g_report.faultR13,
                      g_report.faultLR, g_report.faultCallerLR);
        BootReportError(lbuf);
        {
            char tbuf[256];
            int o = std::snprintf(tbuf, sizeof(tbuf), "[boot] fault-table 0x827EB900:");
            for (int i = 0; i < 16; i++)
                o += std::snprintf(tbuf + o, sizeof(tbuf) - (size_t)o, " %08X", g_report.faultTable[i]);
            BootReportInfo(tbuf);
        }

        if (g_report.faultOwnerStart != 0)
        {
            auto it = g_hostToGuest.find(g_report.faultOwnerStart);
            if (it != g_hostToGuest.end())
            {
                std::snprintf(lbuf, sizeof(lbuf), "[boot] fault guest=0x%08X (+0x%zX)",
                              it->second, (size_t)g_report.faultOwnerOffset);
                BootReportError(lbuf);
            }
        }
        for (const auto& line : g_report.faultStack)
        {
            std::snprintf(lbuf, sizeof(lbuf), "[boot]   stack %s", line.c_str());
            BootReportInfo(lbuf);
        }
    }

static LONG WINAPI UnhandledExceptionFilter(PEXCEPTION_POINTERS info)
{
    if (g_faultCtx == nullptr)
        return EXCEPTION_CONTINUE_SEARCH;

    CaptureFaultInfo(info, g_report, false);

    while (t_hgWin > 0)
        HeapGuardArmImpl();
    spdlog::default_logger()->flush();
    for (;;)
        Sleep(1000);
    return EXCEPTION_EXECUTE_HANDLER;
}

#if defined(_MSC_VER)
#endif

void BootWorker(uint32_t entryGuest)
{

    g_mainGuestThreadId.store(GetCurrentThreadId());

    PPCFunc* entryFunc = PPC_LOOKUP_FUNC(g_base, entryGuest);
    if (entryFunc == nullptr)
    {
        std::scoped_lock lock(g_reportMutex);
        g_report.faultInfo = "entry point not present in function table";
        g_bootDone.store(true);
        return;
    }

    PPCContext ctx;
    SetupInitialContext(ctx);
    ctx.lr = 0x00FFFFFF;

    SetPPCContext(ctx);

    g_faultCtx = &ctx;
    g_faultCtxTag = "boot-root";

    g_bootWorkerCtx.store(&ctx, std::memory_order_relaxed);

    static LONG (*const s_vehInner)(PEXCEPTION_POINTERS) = [](PEXCEPTION_POINTERS ExceptionInfo) -> LONG {
        DWORD code = ExceptionInfo->ExceptionRecord->ExceptionCode;
        PVOID addr = ExceptionInfo->ExceptionRecord->ExceptionAddress;
        DWORD flags = ExceptionInfo->ExceptionRecord->ExceptionFlags;
        ULONG_PTR* info = ExceptionInfo->ExceptionRecord->ExceptionInformation;
        DWORD nInfo = ExceptionInfo->ExceptionRecord->NumberParameters;
        const uintptr_t pc = (uintptr_t)addr;
        const uintptr_t rva = (g_moduleBase != 0 && pc >= g_moduleBase) ? pc - g_moduleBase : pc;

        if (code == 0x80000004L && B1HandleSingleStep(ExceptionInfo)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }

        if (code == 0xC0000005L && B1GuardHandle(ExceptionInfo)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }

        if (code == 0xC0000005L && (HeapGuardHandle(ExceptionInfo) ||
                                    PhysGuardHandle(ExceptionInfo))) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }

        if (code == 0xC0000094L && ExceptionInfo->ContextRecord) {
            const uint8_t* ip = (const uint8_t*)pc;
            size_t adv = 0;
            uint8_t rex = 0;
            bool hasRex = false, op16 = false;
            if (ip[0] >= 0x40 && ip[0] <= 0x4F) { rex = ip[0]; hasRex = true; adv = 1; }
            if (ip[adv] == 0x66) { op16 = true; adv += 1; }
            const uint8_t op = ip[adv];
            if ((op == 0xF6 || op == 0xF7)) {
                const uint8_t modrm = ip[adv + 1];
                const unsigned mod = (modrm >> 6) & 3u;
                const unsigned reg = (modrm >> 3) & 7u;
                if ((reg == 6u || reg == 7u) && mod == 3u) {
                    const CONTEXT* c = ExceptionInfo->ContextRecord;
                    const uint64_t regs[16] = { c->Rax, c->Rcx, c->Rdx, c->Rbx,
                        c->Rsp, c->Rbp, c->Rsi, c->Rdi,
                        c->R8, c->R9, c->R10, c->R11,
                        c->R12, c->R13, c->R14, c->R15 };
                    bool isZero = false;
                    unsigned rm = modrm & 7u;
                    if (op == 0xF7) {
                        if (hasRex && (rex & 1)) rm += 8;
                        uint64_t v = regs[rm];
                        if (op16) v &= 0xFFFFu;
                        else if (!(hasRex && (rex & 0x08))) v &= 0xFFFFFFFFu;
                        isZero = (v == 0);
                    } else {
                        uint64_t b = 0;
                        if (!hasRex) {
                            switch (rm) {
                                case 0: b = c->Rax & 0xFFu; break;
                                case 1: b = c->Rcx & 0xFFu; break;
                                case 2: b = c->Rdx & 0xFFu; break;
                                case 3: b = c->Rbx & 0xFFu; break;
                                case 4: b = (c->Rax >> 8) & 0xFFu; break;
                                case 5: b = (c->Rcx >> 8) & 0xFFu; break;
                                case 6: b = (c->Rdx >> 8) & 0xFFu; break;
                                default: b = (c->Rbx >> 8) & 0xFFu; break;
                            }
                        } else {
                            if (rex & 1) rm += 8;
                            b = regs[rm] & 0xFFu;
                        }
                        isZero = (b == 0);
                    }
                    if (isZero) {
                        DWORD64 imageBase = 0;
                        const PRUNTIME_FUNCTION rf =
                            RtlLookupFunctionEntry((DWORD64)pc, &imageBase, nullptr);
                        bool mapped = false;
                        if (rf != nullptr) {
                            const uintptr_t start = (uintptr_t)(imageBase + rf->BeginAddress);
                            for (size_t mi = 0; PPCFuncMappings[mi].host != nullptr; ++mi) {
                                if ((uintptr_t)PPCFuncMappings[mi].host == start) { mapped = true; break; }
                            }
                        }
                        if (mapped) {
                            static std::atomic<uint32_t> s_divSkipN{0};
                            const uint32_t n =
                                s_divSkipN.fetch_add(1, std::memory_order_relaxed);
                            const unsigned ilen = (unsigned)(adv + 2);
                            if (n < 8) {
                                MCLA_LOG_WARN("DIV0-SKIP #{} owner={} {} {}div r/m={} ilen={} "
                                              "-- zero divisor, skipping (Xenia x64 shape)",
                                              n, GuestFnAtHostAddr(pc),
                                              op == 0xF7 ? "F7" : "F6",
                                              reg == 6u ? "" : "i", rm, ilen);
                                spdlog::default_logger()->flush();
                            }
                            ExceptionInfo->ContextRecord->Rip = (DWORD64)(pc + ilen);
                            return EXCEPTION_CONTINUE_EXECUTION;
                        }
                    }
                }
            }
        }

        static std::atomic<uint32_t> s_vehCount{0};
        const uint32_t vehN = s_vehCount.fetch_add(1, std::memory_order_relaxed);
        const bool fullDump = (vehN < 3);

        if (fullDump) {
        FILE* crashFile = nullptr;
        fopen_s(&crashFile, "crash_dump.txt", "w");
        if (crashFile) {
            fprintf(crashFile, "Exception: code=0x%08X addr=0x%p rva=0x%X flags=0x%X nParams=%u thread=%lu\n",
                    code, addr, rva, flags, nInfo, GetCurrentThreadId());
            for (DWORD i = 0; i < nInfo; ++i) {
                fprintf(crashFile, "  Param[%u]=0x%p\n", i, (PVOID)info[i]);
            }

            fprintf(crashFile, "  rip owner=%s\n", GuestFnAtHostAddr(pc));

            const PPCContext* fc = g_faultCtx;
            if (fc != nullptr) {
                fprintf(crashFile, "  ppc ctx=%p tag=%s tid=%lu (registers below belong to THIS context)\n",
                        (const void*)fc, g_faultCtxTag, GetCurrentThreadId());
                fprintf(crashFile, "  ppc r1=%08X lr=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r13=%08X\n",
                        fc->r1.u32, (uint32_t)fc->lr, fc->r3.u32, fc->r4.u32, fc->r5.u32,
                        fc->r6.u32, fc->r7.u32, fc->r8.u32, fc->r9.u32, fc->r10.u32, fc->r13.u32);
            } else {
                fprintf(crashFile, "  ppc ctx=nil tag=%s tid=%lu — nothing published on the faulting thread;"
                                   " any GPR read from this dump would be another frame's (F-046)\n",
                        g_faultCtxTag, GetCurrentThreadId());

                fprintf(crashFile,
                        "  FAULTCTX-GATE gate=thread_local g_faultCtx value=nullptr "
                        "tag=%s tid=%lu "
                        "suppressed=[ppc r1..r13, probe y in {r8,r9,r3,lr}] "
                        "why=no-FaultContextScope-on-this-thread "
                        "(ctor is at :2902, the boot root assignment at :2184; "
                        "measured nil at w685.log:376) "
                        "recovered=[CTRFROMFAULTADDR, below] "
                        "not-recoverable=[live guest ctr/xer/r11/r30 -- host locals "
                        "per ppc_config.h, not PPCContext members]\n",
                        g_faultCtxTag, GetCurrentThreadId());
            }

            {
                const uint64_t b = (uint64_t)(uintptr_t)g_base;
                fprintf(crashFile, "  g_base=0x%llX table=0x%llX\n",
                        (unsigned long long)b,
                        (unsigned long long)(b + PPC_IMAGE_BASE + PPC_IMAGE_SIZE));

                uint32_t probeCands[5];
                int nProbeCands = 0;
                probeCands[nProbeCands++] = (uint32_t)0u;
                if (fc != nullptr) {
                    probeCands[nProbeCands++] = fc->r8.u32;
                    probeCands[nProbeCands++] = fc->r9.u32;
                    probeCands[nProbeCands++] = fc->r3.u32;
                    probeCands[nProbeCands++] = (uint32_t)fc->lr;
                }
                for (int probeI = 0; probeI < nProbeCands; ++probeI) {
                    const uint32_t cand = probeCands[probeI];
                    const uint64_t s64 = (uint64_t)PPC_IMAGE_BASE + PPC_IMAGE_SIZE +
                                         (uint64_t(uint32_t(cand) - PPC_CODE_BASE) * 2);
                    const bool hit = code == 0xC0000005 && nInfo >= 2 &&
                            (uint32_t)(uintptr_t)info[1] == (uint32_t)s64;
                    fprintf(crashFile, "  probe y=%08X -> off32=0x%08X%s\n", cand,
                            (uint32_t)s64, hit ? " == Param[1] (base contributed 0)" : "");
                }

                if (g_base != nullptr && nInfo >= 2) {
                    const uint64_t p1 = (uint64_t)(uintptr_t)info[1];
                    const uint64_t t2 = (p1 - b - PPC_IMAGE_BASE - PPC_IMAGE_SIZE);
                    uint64_t ctrInv = 0;
                    bool solved = false;
                    bool termWrapped = false;
                    if ((t2 & 1u) == 0) {

                        const uint64_t ctrCands[2] = { t2 >> 1, (t2 >> 1) + (1ull << 63) };
                        for (const uint64_t cand : ctrCands) {
                            const int64_t sv = (int64_t)cand;
                            if (sv >= -(int64_t)PPC_CODE_BASE &&
                                sv <= (int64_t)(0xFFFFFFFFull - PPC_CODE_BASE)) {
                                ctrInv = (uint32_t)(cand + PPC_CODE_BASE);
                                solved = true;
                                termWrapped = (sv < 0);
                                break;
                            }
                        }
                    }
                    if (solved) {
                        fprintf(crashFile,
                                "  CTRFROMFAULTADDR code=%08X param1=0x%llX base=0x%llX "
                                "invert=OK ctr=0x%08X term=%s "
                                "note=\"unique 32-bit y with PPC_LOOKUP_FUNC(base,y)"
                                "==Param[1]; NOT a register read\"\n",
                                (unsigned)code, (unsigned long long)p1,
                                (unsigned long long)b, (unsigned)ctrInv,
                                termWrapped ? "wrapped_neg" : "plain");
                    } else {
                        fprintf(crashFile,
                                "  CTRFROMFAULTADDR code=%08X param1=0x%llX base=0x%llX "
                                "invert=%s "
                                "note=\"Param[1] is NOT base+PPC_IMAGE_BASE+PPC_IMAGE_SIZE"
                                "+2*(uint32 y - PPC_CODE_BASE) for any 32-bit y; this "
                                "fault address is not a function-table load\"\n",
                                (unsigned)code, (unsigned long long)p1,
                                (unsigned long long)b,
                                (t2 & 1u) ? "ODD_DELTA" : "NO_32BIT_CTR");
                    }
                }
            }

            if (code == 0xC0000005 && ExceptionInfo->ContextRecord) {
                const CONTEXT* c = ExceptionInfo->ContextRecord;
                fprintf(crashFile, "  host regs rip=%p rax=%p rbx=%p rcx=%p rdx=%p rsi=%p rdi=%p r8=%p r9=%p r10=%p r11=%p rsp=%p\n",
                        (PVOID)c->Rip, (PVOID)c->Rax, (PVOID)c->Rbx, (PVOID)c->Rcx, (PVOID)c->Rdx,
                        (PVOID)c->Rsi, (PVOID)c->Rdi, (PVOID)c->R8, (PVOID)c->R9,
                        (PVOID)c->R10, (PVOID)c->R11, (PVOID)c->Rsp);
            }

            if (code == 0xC0000005 && addr != nullptr && g_base != nullptr)
            {
                const uintptr_t ab = (uintptr_t)g_base;
                const uintptr_t a = (uintptr_t)addr;
                if (a >= ab && (uint64_t)(a - ab) < GuestMemorySize)
                {
                    const uint32_t gva = (uint32_t)(a - ab);
                    if (F640ClassifyView(gva) != F640View::kNone)
                    {
                        uint32_t poolVa = 0;
                        const F640Map map = F640MapViewToPool(gva, &poolVa);
                        char poolStr[16] = "NONE";
                        if (map == F640Map::kMapped)
                            std::snprintf(poolStr, sizeof(poolStr), "%08X", poolVa);
                        fprintf(crashFile,
                                "  F640-CVIEW-FAULT guest=%08X view=%s pa=%08X pool_va=%s "
                                "verdict=%s\n",
                                gva, PhysViewName(gva),
                                gva - kF640Views[(uint32_t)F640ClassifyView(gva) - 1u].base,
                                poolStr,
                                (map == F640Map::kMapped
                                     ? "ALIAS_ABSENT: reached flat memory, not the pool"
                                     : "NO_POOL_BYTE: this physical address has no pool byte "
                                       "in this tree (F-640)"));
                    }
                }
            }

            if (code == 0xC0000005 && nInfo >= 2) {
                const uint32_t needle = (uint32_t)(uintptr_t)info[1];
                if (needle != 0) {
                    uint8_t pat[4] = {(uint8_t)(needle >> 24),
                                      (uint8_t)(needle >> 16),
                                      (uint8_t)(needle >> 8),
                                      (uint8_t)needle};

                    struct Range { uint32_t lo; uint64_t hi; const char* name; };
                    const Range ranges[] = {
                        {0x00600000, 0x00800000, "stacks"},
                        {0x50000000, 0x60000000, "inflate-out"},

                        {mcla::kernel::kPhysArenaBeginVa,
                         (uint64_t)mcla::kernel::kPhysArenaEndVa, "phys-heap"},
                        {0x82000000, 0x82AD3000, "image+bss"},
                    };
                    uint8_t* guestBase = (uint8_t*)mcla::kernel::g_memory.base;
                    int hits = 0;
                    for (const auto& r : ranges) {
                        uint8_t* p = guestBase + r.lo;
                        const size_t len = r.hi - r.lo;
                        for (size_t i = 0; i + 4 <= len && hits < 8; ++i) {
                            if (p[i] == pat[0] && p[i+1] == pat[1] &&
                                p[i+2] == pat[2] && p[i+3] == pat[3]) {
                                const uint32_t va = r.lo + (uint32_t)i;
                                fprintf(crashFile,
                                        "  needle %08X @ guest %08X (%s): ",
                                        needle, va, r.name);
                                for (int k = -16; k < 16; k += 4) {
                                    if ((int)i + k >= 0) {
                                        uint32_t w;
                                        memcpy(&w, p + i + k, 4);
                                        fprintf(crashFile, "%08X ", w);
                                    }
                                }
                                fprintf(crashFile, "\n");
                                ++hits;
                                i += 4;
                            }
                        }
                        if (hits >= 8) break;
                    }
                    if (hits == 0)
                        fprintf(crashFile, "  needle %08X: no occurrences in scanned regions\n", needle);
                }
            }

            if (code == 0xC0000005 && g_faultCtx) {
                const uint32_t r6v = g_faultCtx->r6.u32;

                if (r6v >= mcla::kernel::kPhysArenaBeginVa &&
                    r6v < mcla::kernel::kPhysArenaEndVa) {
                    uint8_t* guestBase = (uint8_t*)mcla::kernel::g_memory.base;
                    uint8_t* p = guestBase + (r6v & ~0xFu) - 0x40;
                    fprintf(crashFile, "  device dump around r6=%08X:\n", r6v);
                    for (int row = 0; row < 12; ++row) {
                        fprintf(crashFile, "   %08X:", (r6v & ~0xFu) - 0x40 + row*16);
                        for (int w = 0; w < 4; ++w) {
                            uint32_t v;
                            memcpy(&v, p + row*16 + w*4, 4);
                            fprintf(crashFile, " %08X", v);
                        }
                        fprintf(crashFile, "\n");
                    }
                }
            }

            if (code == 0xC0000005 || code == 0x80000003 || code == 0xE06D7363) {
                static std::once_flag symOnce;
                std::call_once(symOnce, [] {
                    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
                    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
                });
                void* frames[32] = {};
                const USHORT nFrames = CaptureStackBackTrace(0, 32, frames, nullptr);
                fprintf(crashFile, "Stack trace (%hu frames):\n", nFrames);
                char symBuf[sizeof(SYMBOL_INFO) + 160] = {};
                auto* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
                sym->SizeOfStruct = sizeof(SYMBOL_INFO);
                sym->MaxNameLen = 159;
                SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
                SymInitialize(GetCurrentProcess(), nullptr, TRUE);
                for (USHORT i = 0; i < 32 && i < (USHORT)nFrames; ++i) {
                    DWORD64 disp = 0;
                    char symBuf2[sizeof(SYMBOL_INFO) + 160] = {};
                    auto* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf2);
                    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
                    sym->MaxNameLen = 159;
                    if (SymFromAddr(GetCurrentProcess(), reinterpret_cast<DWORD64>(frames[i]), nullptr, sym)) {
                        fprintf(crashFile, "  [%02u] %s\n", i, sym->Name);
                    } else {
                        fprintf(crashFile, "  [%02u] ??? 0x%p\n", i, frames[i]);
                    }
                }
            }
            fflush(crashFile);
            fclose(crashFile);
        }
        }

        if (!fullDump) {
            MCLA_LOG_ERROR("VEH[{}] (capped) code=0x{:08X} addr=0x{:p} nParams={} thread={}",
                           vehN, code, addr, nInfo, GetCurrentThreadId());
            if (code == 0xE06D7363u && vehN <= 6) {
                void* bt[16] = {};
                const USHORT nb = CaptureStackBackTrace(0, 16, bt, nullptr);
                const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
                char st[400]; int sl = 0; st[0] = 0;
                for (USHORT i = 0; i < nb; ++i) {
                    sl += snprintf(st + sl, sizeof st - sl, " %llX", (unsigned long long)(reinterpret_cast<uintptr_t>(bt[i]) - base));
                }
                MCLA_LOG_ERROR("TEMP-CXXEXC base=0x{:X} rvas={}", base, st);
            }
        } else {
        MCLA_LOG_ERROR("Vectored exception: code=0x{:08X} addr=0x{:p} rva=0x{:X} flags=0x{:X} nParams={} thread={}",
                       code, addr, rva, flags, nInfo, GetCurrentThreadId());
        for (DWORD i = 0; i < nInfo; ++i) {
            MCLA_LOG_ERROR("  Param[{}]=0x{:p}", i, (PVOID)info[i]);
        }

        MCLA_LOG_ERROR("  rip owner={}", GuestFnAtHostAddr(pc));

        const PPCContext* fc = g_faultCtx;
        if (fc != nullptr)
        {
            MCLA_LOG_ERROR("  ppc ctx={:p} tag={} tid={} (registers below belong to THIS context)",
                           (const void*)fc, g_faultCtxTag, GetCurrentThreadId());
            MCLA_LOG_ERROR("  ppc r1={:08X} lr={:08X} r3={:08X} r4={:08X} r5={:08X} r6={:08X} "
                           "r7={:08X} r8={:08X} r9={:08X} r10={:08X} r13={:08X}",
                           fc->r1.u32, (uint32_t)fc->lr, fc->r3.u32, fc->r4.u32, fc->r5.u32,
                           fc->r6.u32, fc->r7.u32, fc->r8.u32, fc->r9.u32, fc->r10.u32, fc->r13.u32);
        }
        else
        {
            MCLA_LOG_ERROR("  ppc ctx=nil tag={} tid={} — nothing published on the faulting thread;"
                           " any GPR read from this dump would be another frame's (F-046)",
                           g_faultCtxTag, GetCurrentThreadId());

            MCLA_LOG_ERROR("  FAULTCTX-GATE gate=thread_local g_faultCtx value=nullptr tag={} tid={} "
                           "suppressed=[ppc r1..r13, probe y in {{r8,r9,r3,lr}}] "
                           "why=no-FaultContextScope-on-this-thread "
                           "(ctor is at :2902, the boot root assignment at :2184; "
                           "measured nil at w685.log:376) "
                           "recovered=[CTRFROMFAULTADDR, below] "
                           "not-recoverable=[live guest ctr/xer/r11/r30 -- host locals "
                           "per ppc_config.h, not PPCContext members]",
                           g_faultCtxTag, GetCurrentThreadId());
        }

        {
            const uint64_t b = (uint64_t)(uintptr_t)g_base;
            MCLA_LOG_ERROR("  g_base=0x{:X} table=0x{:X}", b,
                           b + PPC_IMAGE_BASE + PPC_IMAGE_SIZE);

            uint32_t probeCands[5];
            int nProbeCands = 0;
            probeCands[nProbeCands++] = (uint32_t)0u;
            if (fc != nullptr) {
                probeCands[nProbeCands++] = fc->r8.u32;
                probeCands[nProbeCands++] = fc->r9.u32;
                probeCands[nProbeCands++] = fc->r3.u32;
                probeCands[nProbeCands++] = (uint32_t)fc->lr;
            }
            for (int probeI = 0; probeI < nProbeCands; ++probeI) {
                const uint32_t cand = probeCands[probeI];
                const uint64_t s64 = (uint64_t)PPC_IMAGE_BASE + PPC_IMAGE_SIZE +
                                     (uint64_t(uint32_t(cand) - PPC_CODE_BASE) * 2);
                MCLA_LOG_ERROR("  probe y={:08X} -> off32=0x{:08X}{}", cand, (uint32_t)s64,
                               code == 0xC0000005 && nInfo >= 2 &&
                                       (uint32_t)(uintptr_t)info[1] == (uint32_t)s64
                                   ? " == Param[1] (base contributed 0)"
                                   : "");
            }

            if (g_base != nullptr && nInfo >= 2) {
                const uint64_t p1 = (uint64_t)(uintptr_t)info[1];
                const uint64_t t2 = (p1 - b - PPC_IMAGE_BASE - PPC_IMAGE_SIZE);
                uint64_t ctrInv = 0;
                bool solved = false;
                bool termWrapped = false;
                if ((t2 & 1u) == 0) {

                    const uint64_t ctrCands[2] = { t2 >> 1, (t2 >> 1) + (1ull << 63) };
                    for (const uint64_t cand : ctrCands) {
                        const int64_t sv = (int64_t)cand;
                        if (sv >= -(int64_t)PPC_CODE_BASE &&
                            sv <= (int64_t)(0xFFFFFFFFull - PPC_CODE_BASE)) {
                            ctrInv = (uint32_t)(cand + PPC_CODE_BASE);
                            solved = true;
                            termWrapped = (sv < 0);
                            break;
                        }
                    }
                }
                if (solved) {
                    MCLA_LOG_ERROR("  CTRFROMFAULTADDR code={:08X} param1=0x{:X} base=0x{:X} "
                                   "invert=OK ctr=0x{:08X} term={} "
                                   "note=\"unique 32-bit y with PPC_LOOKUP_FUNC(base,y)"
                                   "==Param[1]; NOT a register read\"",
                                   (unsigned)code, p1, b, (unsigned)ctrInv,
                                   termWrapped ? "wrapped_neg" : "plain");
                } else {
                    MCLA_LOG_ERROR("  CTRFROMFAULTADDR code={:08X} param1=0x{:X} base=0x{:X} "
                                   "invert={} "
                                   "note=\"Param[1] is NOT base+PPC_IMAGE_BASE+PPC_IMAGE_SIZE"
                                   "+2*(uint32 y - PPC_CODE_BASE) for any 32-bit y; this "
                                   "fault address is not a function-table load\"",
                                   (unsigned)code, p1, b,
                                   (t2 & 1u) ? "ODD_DELTA" : "NO_32BIT_CTR");
                }
            }
        }

        if (code == 0xC0000005 && ExceptionInfo->ContextRecord)
        {
            const CONTEXT* c = ExceptionInfo->ContextRecord;
            MCLA_LOG_ERROR("  host regs rip={:p} rax={:p} rbx={:p} rcx={:p} rdx={:p} rsi={:p} rdi={:p} "
                           "r8={:p} r9={:p} r10={:p} r11={:p} rsp={:p}",
                           (PVOID)c->Rip, (PVOID)c->Rax, (PVOID)c->Rbx, (PVOID)c->Rcx, (PVOID)c->Rdx,
                           (PVOID)c->Rsi, (PVOID)c->Rdi, (PVOID)c->R8, (PVOID)c->R9,
                           (PVOID)c->R10, (PVOID)c->R11, (PVOID)c->Rsp);
        }

        if (code == 0xE06D7363) {
            const char* typeName = "unknown";
            __try {
                if (ExceptionInfo->ExceptionRecord &&
                    ExceptionInfo->ExceptionRecord->NumberParameters >= 3) {
                    const ULONG_PTR* params = ExceptionInfo->ExceptionRecord->ExceptionInformation;
                    const uintptr_t imageBase = (ExceptionInfo->ExceptionRecord->NumberParameters >= 4) ? params[3] : 0;
                    struct ThrowInfo_t {
                        uint32_t attributes;
                        int32_t pmfnUnwind;
                        int32_t pForwardCompat;
                        int32_t pCatchableTypeArray;
                    };
                    struct CatchableTypeArray_t {
                        int nCatchableTypes;
                        int arrayOfCatchableTypes[1];
                    };
                    struct CatchableType_t {
                        uint32_t properties;
                        int32_t pType;
                    };
                    struct TypeDescriptor_t {
                        const void* pVFTable;
                        void* spare;
                        char name[1];
                    };
                    const auto* ti = reinterpret_cast<const ThrowInfo_t*>(params[2]);
                    if (ti && imageBase && ti->pCatchableTypeArray) {
                        const auto* cta = reinterpret_cast<const CatchableTypeArray_t*>(imageBase + ti->pCatchableTypeArray);
                        if (cta && cta->nCatchableTypes > 0 && cta->arrayOfCatchableTypes[0]) {
                            const auto* ct = reinterpret_cast<const CatchableType_t*>(imageBase + cta->arrayOfCatchableTypes[0]);
                            if (ct && ct->pType) {
                                const auto* td = reinterpret_cast<const TypeDescriptor_t*>(imageBase + ct->pType);
                                typeName = td->name;
                            }
                        }
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                typeName = "read-fault";
            }
            MCLA_LOG_ERROR("STEP6 C++ Exception 0xE06D7363 type={} thread={}", typeName, GetCurrentThreadId());
        }

        if (code == 0xC0000005 || code == 0x80000003 || code == 0xE06D7363)
        {
            static std::once_flag symOnce;
            std::call_once(symOnce, [] {
                SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
                SymInitialize(GetCurrentProcess(), nullptr, TRUE);
            });
            void* frames[24] = {};
            const USHORT nFrames = CaptureStackBackTrace(0, 24, frames, nullptr);
            char symBuf[sizeof(SYMBOL_INFO) + 160] = {};
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 159;
            MCLA_LOG_ERROR("  host stack (deepest first):");
            for (USHORT i = 0; i < nFrames && i < 14; ++i) {
                DWORD64 disp = 0;
                if (SymFromAddr(GetCurrentProcess(), reinterpret_cast<DWORD64>(frames[i]), &disp, sym)) {
                    MCLA_LOG_ERROR("   [{:2}] {} +0x{:X}", i, sym->Name, disp);
                } else {
                    MCLA_LOG_ERROR("   [{:2}] ??? 0x{:p}", i, frames[i]);
                }
            }
        }
        }
        spdlog::default_logger()->flush();

        bool wildParam = false;
        if (code == 0xC0000005 && nInfo >= 2) {
            const uint32_t p1 = (uint32_t)(uintptr_t)info[1];
            if (p1 >= 0x7E000000u && p1 < 0x7F000000u)
                wildParam = true;
        }
        const uint32_t glr = g_faultCtx ? (uint32_t)g_faultCtx->lr : 0u;
        const bool guestLrSet = (g_faultCtx != nullptr) && glr != 0u && glr != 0x00FFFFFFu;
        const bool guestAv = wildParam || guestLrSet || (g_faultCtx != nullptr && code == 0xC0000005);
        const bool isBootWorker = (GetCurrentThreadId() == s_bootWorkerThreadId);
        const bool isUILoadThread = (GetCurrentThreadId() == s_uiLoadThreadId.load()) || s_inUILoad.load();

        if (isBootWorker || isUILoadThread) {
            if (code == 0xC0000005) {
                if (ExceptionInfo->ContextRecord) {

                    const ULONG_PTR accessType =
                        ExceptionInfo->ExceptionRecord->ExceptionInformation[0];
                    const void* faultAddr = reinterpret_cast<const void*>(
                        ExceptionInfo->ExceptionRecord->ExceptionInformation[1]);
                    MCLA_LOG_WARN(
                        "VEH-NEUTRAL guest AV: lr={:08X} {} host addr {:p} (hostRip={:p}) "
                        "-- recovery disabled, declining",
                        glr,
                        accessType == 0 ? "read of"
                                        : (accessType == 1 ? "write to" : "exec of"),
                        faultAddr, (void*)ExceptionInfo->ContextRecord->Rip);
                    return EXCEPTION_CONTINUE_SEARCH;
                }
            }
        }

        if (code == 0xC0000005 && ExceptionInfo->ContextRecord)
        {
            const uintptr_t rip = (uintptr_t)ExceptionInfo->ContextRecord->Rip;
            bool inHeap = false;
            DWORD64 ib = 0;
            if (const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)rip, &ib, nullptr))
            {
                const uintptr_t begin = (uintptr_t)(ib + rf->BeginAddress);
                const uintptr_t end = (uintptr_t)(ib + rf->EndAddress);
                for (const void *e : {static_cast<const void *>(&o1heapAllocate),
                                      static_cast<const void *>(&o1heapFree)})
                    if ((uintptr_t)e >= begin && (uintptr_t)e < end)
                        inHeap = true;
            }
            if (inHeap)
            {
                MCLA_LOG_WARN("F390-SEHPASS rip={} tid={} inside o1heap entry -- continuing the "
                              "search so SehO1* handles it",
                              g_moduleBase ? (unsigned long long)(rip - g_moduleBase)
                                           : (unsigned long long)rip,
                              GetCurrentThreadId());
                spdlog::default_logger()->flush();
                return EXCEPTION_CONTINUE_SEARCH;
            }
        }

        if (code == 0xC0000005 || code == 0xC000001D || code == 0xC000012A ||
            code == 0xC000008E) {
            if (t_inSafeExcept) {
                MCLA_LOG_WARN("VEH SEHPASS: tid={} code=0x{:08X} inside guarded host block -- continuing search",
                              GetCurrentThreadId(), code);
                spdlog::default_logger()->flush();
                return EXCEPTION_CONTINUE_SEARCH;
            }

            if (GetCurrentThreadId() == s_parkSamplerTid) {
                MCLA_LOG_ERROR("VEH W0: sampler thread {} code=0x{:08X} guest={} -- declining to "
                               "park (it owns the worker's suspend count); continuing the search",
                               GetCurrentThreadId(), code, guestAv ? 1 : 0);
                spdlog::default_logger()->flush();
                return EXCEPTION_CONTINUE_SEARCH;
            }
            MCLA_LOG_ERROR("VEH W0: parking thread {} code=0x{:08X} guest={} wild={} lr={:08X} "
                           "— process stays alive",
                           GetCurrentThreadId(), code, guestAv ? 1 : 0, wildParam ? 1 : 0, glr);

            while (t_hgWin > 0)
                HeapGuardArmImpl();
            spdlog::default_logger()->flush();
            for (;;)
                Sleep(1000);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    };

    PVOID vehHandle = AddVectoredExceptionHandler(1, [](PEXCEPTION_POINTERS e) -> LONG {
        static const bool s_off = [] { const char* v = std::getenv("MCLA_NO_VEH_REENTRY_GUARD"); return v && v[0] == '1'; }();
        static thread_local bool t_in = false;
        if (s_off) return s_vehInner(e);
        if (t_in) return EXCEPTION_CONTINUE_SEARCH;
        t_in = true;
        LONG r = EXCEPTION_CONTINUE_SEARCH;
        try { r = s_vehInner(e); } catch (...) { t_in = false; throw; }
        t_in = false;
        return r;
    });

    LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = SetUnhandledExceptionFilter(UnhandledExceptionFilter);

    apu::XmaEnsureReady();
    mcla::kernel::EnsureXboxkrnlRuntimeInitOnBoot();

    bool returned = false;
    MCLA_LOG_INFO("BootWorker: calling entry point 0x{:08X}", entryGuest);
    s_bootWorkerThreadId = GetCurrentThreadId();
    spdlog::default_logger()->flush();
    entryFunc(ctx, g_base);
    returned = true;
    MCLA_LOG_INFO("BootWorker: entry point returned! r3=0x{:08X} lr=0x{:08X} r1=0x{:08X} r13=0x{:08X}",
                  ctx.r3.u32, (uint32_t)ctx.lr, ctx.r1.u32, ctx.r13.u32);
    spdlog::default_logger()->flush();

    SetUnhandledExceptionFilter(prevFilter);

    {
        std::scoped_lock lock(g_reportMutex);
        g_report.returned = returned;
    }
    g_faultCtx = nullptr;
    g_bootWorkerCtx.store(nullptr, std::memory_order_relaxed);
    g_bootDone.store(true);
}

static void ParkUnwindCapture(const CONTEXT& tc, uint64_t* outRva, uint32_t* outN,
                              uint64_t* outOwnerRva, uint64_t* outOwnerOff)
{
    *outN = 0;
    __try
    {
        DWORD64 imgBase = 0;
        PRUNTIME_FUNCTION pf = RtlLookupFunctionEntry(tc.Rip, &imgBase, nullptr);
        if (pf == nullptr)
            return;
        *outOwnerRva = (uint64_t)pf->BeginAddress;
        *outOwnerOff = tc.Rip - (imgBase + (uint64_t)pf->BeginAddress);

        CONTEXT c = tc;
        DWORD64 imgBaseCur = imgBase;
        ULONG64 est = 0;
        for (uint32_t fr = 0; fr < 8; ++fr)
        {
            if (*outN < 8)
                outRva[(*outN)++] = c.Rip - imgBaseCur;
            PVOID hd = nullptr;
            CONTEXT next = c;
            RtlVirtualUnwind(0, imgBaseCur, c.Rip, pf, &next, &hd, &est, nullptr);

            if (next.Rip == 0 || next.Rip == c.Rip)
                break;
            c = next;
            DWORD64 nb = 0;
            PRUNTIME_FUNCTION npf = RtlLookupFunctionEntry(c.Rip, &nb, nullptr);
            if (npf == nullptr)
            {

                if (*outN < 8)
                    outRva[(*outN)++] = c.Rip - (nb != 0 ? nb : imgBaseCur);
                break;
            }
            imgBaseCur = nb;
            pf = npf;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {

    }
}

struct WorkerResumeGuard
{
    HANDLE h;
    bool live;
    explicit WorkerResumeGuard(HANDLE t) : h(t), live(true) {}
    void Release()
    {
        if (live)
        {
            live = false;
            ResumeThread(h);
        }
    }
    ~WorkerResumeGuard() { Release(); }
};

    volatile uint8_t g_parkProbeSink = 0;
    std::atomic<uint32_t> s_parkBlind{1};

    DWORD WINAPI ParkProbeThread(LPVOID)
{
    uint8_t depth[3][1024];
    std::memset(depth, 0, sizeof(depth));
    for (int round = 0; round < 4; ++round)
    {
        for (int d = 0; d < 3; ++d)
        {
            depth[d][0] = (uint8_t)(d + 1);
            for (int k = 0; k < 100; ++k)
            {
                g_parkProbeSink = depth[d][0];
                Sleep(1);
            }
        }
    }
    return 0;
}

    uint32_t ParkSamplerSelfTest(uintptr_t modBase, uint32_t* sawRva, uint32_t* sawFrames,
                                 uint32_t* sawDistinct)
    {
    *sawRva = 0;
    *sawFrames = 0;
    *sawDistinct = 0;
        HANDLE probe = CreateThread(nullptr, 0, ParkProbeThread, nullptr, 0, nullptr);
    if (probe == nullptr)
        return 0;
    uint64_t seen[3] = {0, 0, 0};
    uint32_t distinct = 0, reads = 0;

    const uint64_t deadline = GetTickCount64() + 1500;
    while (distinct < 3 && GetTickCount64() < deadline)
    {
        CONTEXT tc;
        std::memset(&tc, 0, sizeof(tc));
        tc.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (SuspendThread(probe) == (DWORD)-1)
            break;
        const bool got = GetThreadContext(probe, &tc) != 0;
        if (got)
        {
            ++reads;
            bool dup = false;
            for (uint32_t k = 0; k < distinct; ++k)
                dup = dup || (seen[k] == tc.Rsp);
            if (!dup && distinct < 3)
                seen[distinct++] = tc.Rsp;
            if (*sawFrames == 0)
            {
                *sawRva = (modBase != 0 && tc.Rip >= modBase)
                              ? (uint32_t)(tc.Rip - modBase)
                              : 0;
                uint64_t u[8] = {0}, ownerRva = 0, ownerOff = 0;
                uint32_t n = 0;
                ParkUnwindCapture(tc, u, &n, &ownerRva, &ownerOff);
                *sawFrames = n;
            }
        }
        ResumeThread(probe);

        if ((reads % 16) == 0)
            Sleep(0);
    }
    WaitForSingleObject(probe, 3000);
    CloseHandle(probe);
    *sawDistinct = distinct;
    return (reads > 0 && distinct >= 2 && *sawFrames > 0) ? 1u : 0u;
}

    DWORD WINAPI BootThreadProc(LPVOID param)
    {
        mcla::diag::NameThisThread("boot-main");
        const uint32_t entryGuest = (uint32_t)(uintptr_t)param;
        B1ArmCurrentThreadImpl();
        BootWorker(entryGuest);
        return 0;
    }
}

    void B1ArmGuestThread() { B1ArmCurrentThreadImpl(); }

    void B1GuardArm(uint32_t guestVa) { B1GuardArmImpl(guestVa); }

    void HeapGuardArm() { HeapGuardArmImpl(); }
    void HeapGuardDisarm() { HeapGuardDisarmImpl(); }

    FaultContextScope::FaultContextScope(const PPCContext* ctx, const char* tag)
        : prevCtx_(g_faultCtx), prevTag_(g_faultCtxTag)
    {
        g_faultCtx = ctx;
        g_faultCtxTag = tag;
    }

    FaultContextScope::~FaultContextScope()
    {
        g_faultCtx = prevCtx_;
        g_faultCtxTag = prevTag_;
    }

bool LoadAndPrepare(const std::string& xexPath, uint32_t& entryGuest)
{
    g_moduleBase = (uintptr_t)GetModuleHandle(nullptr);
    if (!AllocateGuestMemory())
    {
        char lbuf[256];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] failed to allocate %llu GiB guest window",
                      (unsigned long long)(GuestMemorySize >> 30));
        BootReportError(lbuf);
        return false;
    }

    mcla::App* app = mcla::GetApp();
    if (app == nullptr)
    {
        BootReportError("[boot] no App instance; cannot wire guest memory");
        return false;
    }
    app->GetGuestMemoryView().SetMemoryBase(g_base, GuestMemorySize);
    app->SetPPCBase(g_base);
    mcla::kernel::GuestMemoryHeap::Instance().Adopt(g_base, GuestMemorySize);

    {
        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
        constexpr uint32_t kFTableGuest = 0x829E0000u;
        constexpr uint32_t kFTableSize = 0x800000u;
        bool wasCommitted = false;
        if (!mem.AllocVirtualFixed(kFTableGuest, kFTableSize, true, false,
                                   &wasCommitted))
        {
            char lbuf[160];
            std::snprintf(lbuf, sizeof(lbuf),
                          "[boot] WARN: could not reserve func-table "
                          "0x%08X+0x%X (wasCommitted=%d)",
                          kFTableGuest, kFTableSize, (int)wasCommitted);
            BootReportInfo(lbuf);
        }
        else
        {

            BootReportInfo("[boot] reserved func-table guest 0x829E0000 +8MB");
        }
    }

    mcla::native::kernel::ScanGuestMemoryForTU83SpawnPointers();

    if (const char* ws = std::getenv("MCLA_WATCH_STREAM"); ws && ws[0] == '1') {
        mcla::native::RegisterGuestWatchRange(0x827E0E30u, 0x827E0E58u);
        mcla::native::RegisterGuestWatchRange(0x8287C7E8u, 0x8287C7F0u);
    }
    mcla::native::RegisterGuestWatchRange(mcla::kernel::kPhysArenaBeginVa,
                                          mcla::kernel::kPhysArenaBeginVa + 0x800u);

    mcla::native::RegisterGuestWatchRange(mcla::kernel::kUserHeapArenaVa,
                                          mcla::kernel::kUserHeapArenaVa + 0x100u);

    mcla::native::RegisterGuestWatchValue(0xCDCDCDCDu);

    mcla::native::RegisterGuestWatchValue(0x80010000u);
    mcla::native::RegisterGuestWatchValue(0x00020037u);

    mcla::native::RegisterGuestWatchRange(0xA0106000u, 0xA0107000u);
    mcla::native::RegisterGuestWatchRange(0xA0197E00u, 0xA0197F00u);

    mcla::native::RegisterGuestWatchRange(0x82102A00u, 0x82129D38u);

    mcla::native::RegisterGuestWatchRange(0x40004B40u, 0x40004DC0u);

    mcla::native::RegisterGuestWatchRange(0x827D7770u, 0x827D7790u);

    mcla::native::RegisterGuestWatchRange(0x828CD064u, 0x828CD0D8u);

    mcla::native::RegisterGuestWatchRange(0x82860844u, 0x82860850u);

    mcla::native::RegisterGuestWatchRange(0xA008261Cu, 0xA0082624u);

    mcla::native::RegisterGuestWatchRange(0xA0418028u, 0xA0418030u);

    mcla::native::RegisterGuestWatchRange(0x8288B9ACu, 0x8288B9B0u);
    mcla::native::RegisterGuestWatchRange(0x8288E6F0u, 0x8288E6F4u);

    mcla::native::RegisterGuestWatchRange(0x82905384u, 0x82905388u);
    mcla::native::RegisterGuestWatchRange(0x8290622Cu, 0x82906230u);

    mcla::native::RegisterGuestWatchRange(0xA0487724u, 0xA0487728u);
    mcla::native::RegisterGuestWatchRange(0xA050A50Du, 0xA050A511u);

    mcla::native::RegisterGuestWatchRange(0x8288B9ECu, 0x8288B9F0u);
    mcla::native::RegisterGuestWatchRange(0x8288BA40u, 0x8288BA48u);

    mcla::native::RegisterGuestWatchRange(0x8288BBE8u, 0x8288BBECu);

    g_userHeap.Init();

    F640PhysAliasInit();

    ::mcla::gpu::T44WipeSelfTest();

    {
        const auto mainDiag = o1heapGetDiagnostics(g_userHeap.heap);
        const auto physDiag = o1heapGetDiagnostics(g_userHeap.physicalHeap);
        MCLA_LOG_INFO("[boot] kernel heaps: main capacity={} physical capacity={}",
                      mainDiag.capacity, physDiag.capacity);
    }

    std::vector<uint8_t> bytes;
    FILE* f = nullptr;
    if (fopen_s(&f, xexPath.c_str(), "rb") != 0 || f == nullptr)
    {
        char lbuf[1024];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] cannot open XEX: %s", xexPath.c_str());
        BootReportError(lbuf);
        return false;
    }
    fseek(f, 0, SEEK_END);
    const long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0)
    {
        fclose(f);
        char lbuf[1024];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] empty XEX: %s", xexPath.c_str());
        BootReportError(lbuf);
        return false;
    }
    bytes.resize((size_t)len);
    if (fread(bytes.data(), 1, (size_t)len, f) != (size_t)len)
    {
        fclose(f);
        char lbuf[1024];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] short read from %s", xexPath.c_str());
        BootReportError(lbuf);
        return false;
    }
    fclose(f);

    Image image = Xex2LoadImage(bytes.data(), bytes.size());
    if (image.data == nullptr || image.size == 0)
    {
        char lbuf[1024];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] Xex2LoadImage failed for %s", xexPath.c_str());
        BootReportError(lbuf);
        return false;
    }
    {
        char lbuf[256];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] image base 0x%08X size 0x%X entry 0x%08X",
                      (uint32_t)image.base, image.size, (uint32_t)image.entry_point);
        BootReportInfo(lbuf);
    }

    InstallGuestImage(image);

    {
        std::error_code ec;
        const std::filesystem::path pe = "build/cache/mcla_pe.bin";
        if (!std::filesystem::exists(pe, ec) && image.data != nullptr)
        {
            std::FILE* f = std::fopen(pe.string().c_str(), "wb");
            if (f)
            {
                const size_t n = std::fwrite(image.data.get(), 1, image.size, f);
                std::fclose(f);
                char lbuf[192];
                std::snprintf(lbuf, sizeof(lbuf),
                              "[boot] dumped %zu bytes to build/cache/mcla_pe.bin", n);
                BootReportInfo(lbuf);
            }
        }
    }
    DumpImageRegion(0x827EB900u, 32);
    const size_t mapped = InstallFunctionTable();
    {
        char lbuf[256];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] installed %zu function-table entries", mapped);
        BootReportInfo(lbuf);
    }

    SeedPreBootSlots();

    entryGuest = (uint32_t)image.entry_point;
    return true;
}

void Start(uint32_t entryGuest)
{
    {
        std::scoped_lock lock(g_reportMutex);
        g_report = BootReport{};
        g_report.entryGuest = entryGuest;
    }
    g_bootDone.store(false);

    {
        char lbuf[256];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] starting guest worker thread, entry @0x%08X", entryGuest);
        BootReportInfo(lbuf);
    }

    constexpr size_t WorkerStackSize = 8 * 1024 * 1024;
    const HANDLE workerHandle = CreateThread(nullptr, WorkerStackSize, BootThreadProc, (LPVOID)(uintptr_t)entryGuest, 0, nullptr);

    if (workerHandle != nullptr && std::getenv("MCLA_PARK_SAMPLE"))
    {
        std::thread([workerHandle]() { mcla::diag::NameThisThread("park-sampler");
            s_parkSamplerTid = GetCurrentThreadId();

            const uintptr_t modBase = (uintptr_t)GetModuleHandle(nullptr);
            {
                char lbuf[256];
                std::snprintf(lbuf, sizeof(lbuf),
                              "PARK-SAMPLE base=%llx -- host pcs are RVAs against this; "
                              "resolve with: python tools/host_rva_resolve.py build/mcla.map "
                              "--base %llx <rva>  (map from the SAME build as this log)",
                              (unsigned long long)modBase, (unsigned long long)modBase);
                BootReportInfo(lbuf);
            }

            {
                char lbuf[1024];
                std::snprintf(lbuf, sizeof(lbuf),
                              "PARK-KEY wrva/srva=host module RVA of the SUSPENDED WORKER pc / "
                              "of the SAMPLER's own pc | live:* = read from the suspended thread's "
                              "real CONTEXT (trustworthy for where the worker is NOW) | "
                              "mirror:* = read from g_bootWorkerCtx, the LAST guest frame that "
                              "published a context (STALE by construction once the guest stops "
                              "calling; NEVER a location, NEVER a dwell %%) | sw*=raw top-of-stack "
                              "words of the worker, which are DATA not return addresses "
                              "(boot_host.cpp:1819-1822) | dev/cur/vbl/flg/ud*=guest MEMORY read BY "
                              "THE SAMPLER at print time, not worker registers (cur = ring write "
                              "pointer, the second liveness witness) | polls=all samples, rows=only "
                              "printed ones, rows-moved/-frozen = did ANY live field change between "
                              "consecutive rows (a spin loop repeats its rip legitimately) | "
                              "blind=0 means ParkSamplerSelfTest saw a change it made; blind=1 "
                              "means every PARK-* row below is a lie");
                BootReportInfo(lbuf);
            }

            uint32_t probeRva = 0, probeFrames = 0, probeDistinct = 0;
            const uint32_t selftest =
                ParkSamplerSelfTest(modBase, &probeRva, &probeFrames, &probeDistinct);
            s_parkBlind.store(selftest == 0 ? 1u : 0u, std::memory_order_relaxed);
            {
                char lbuf[256];
                std::snprintf(lbuf, sizeof(lbuf),
                              "PARK-SELFTEST ok=%u (MUST be 1) distinct-rsp-seen=%u/3"
                              " change-visible-to-suspend=%s probe-rva=%x probe-unwind-frames=%u",
                              selftest, probeDistinct, selftest ? "yes" : "NO-BLIND", probeRva,
                              probeFrames);
                BootReportInfo(lbuf);
            }

            {
                char lbuf[128];
                std::snprintf(lbuf, sizeof(lbuf), "PARK-SAMPLE worker-tid=%08X",
                              (uint32_t)GetThreadId(workerHandle));
                BootReportInfo(lbuf);
            }
            uint64_t lastRip = 0;

            std::unordered_map<uint32_t, uint32_t> hist;
            uint32_t samples = 0;

            uint32_t frozen = 0, movedRows = 0, printed = 0;

            uint64_t prevRip = 0, lastRsp = 0, lastCur = 0;

            uint64_t mirrorChangeTick = GetTickCount64();
            uint64_t lastMirrorTup = 0;
            constexpr uint64_t kMirrorStaleMs = 1000;

            for (int i = 0; i < 600 && !g_bootDone.load(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                CONTEXT tc;
                std::memset(&tc, 0, sizeof(tc));
                tc.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                if (SuspendThread(workerHandle) == (DWORD)-1)
                    break;

                WorkerResumeGuard resumeGuard(workerHandle);
                const bool ok = GetThreadContext(workerHandle, &tc) != 0;
                uint64_t rets[3] = {0, 0, 0};
                if (ok)
                {
                    for (size_t k = 0; k < 3; ++k)
                    {
                        const void* sp = (const void*)(tc.Rsp + 8 * (k + 1));
                        if (!IsBadReadPtr(sp, sizeof(uint64_t)))
                            rets[k] = *(const uint64_t*)sp;
                    }
                    ++samples;
                    if (g_moduleBase != 0 && tc.Rip >= g_moduleBase)
                        ++hist[uint32_t((tc.Rip - g_moduleBase) >> 4)];
                }

                uint64_t urva[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                uint64_t ownerRva = 0, ownerOff = 0;
                uint32_t nU = 0;
                if (ok)
                    ParkUnwindCapture(tc, urva, &nU, &ownerRva, &ownerOff);
                resumeGuard.Release();

                const bool ripChanged = ok && tc.Rip != lastRip;
                if (!ripChanged && !(ok && i % 4 == 3))
                    continue;
                if (ripChanged)
                    lastRip = tc.Rip;

                uint32_t dev = 0, slot = 0, cursor = 0, vbl = 0, flg = 0, ud = 0, ud1 = 0, ud8 = 0;
                {
                    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
                    if (mem.ReadU32BE(0x82000864, &slot) && slot != 0)
                        (void)mem.ReadU32BE(slot, &dev);
                    if (dev != 0)
                    {
                        (void)mem.ReadU32BE(dev + 0x30, &cursor);
                        (void)mem.ReadU32BE(dev + 21648, &vbl);
                        (void)mem.ReadU32BE(dev + 10942, &flg);
                    }

                    (void)mem.ReadU32BE(0xA0003080, &ud);
                    if (ud != 0)
                        (void)mem.ReadU32BE(ud, &ud1);
                    (void)mem.ReadU32BE(0x80003080, &ud8);
                }

                const PPCContext* bwctx =
                    g_bootWorkerCtx.load(std::memory_order_relaxed);
                uint32_t gr3 = 0, gr4 = 0, gr13 = 0, glr = 0;
                uint32_t swM8 = 0, swM16 = 0, swM24 = 0, tls0 = 0;
                uint32_t msp = 0;
                const char* r13tag = nullptr;
                if (bwctx != nullptr)
                {
                    gr3 = bwctx->r3.u32;
                    gr4 = bwctx->r4.u32;
                    gr13 = bwctx->r13.u32;
                    glr = (uint32_t)bwctx->lr;
                    msp = bwctx->r1.u32;

                    r13tag = LookupGuestThreadBlockTag(gr13);
                    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
                    if (gr13 != 0)
                        (void)mem.ReadU32BE(gr13 + 0x0, &tls0);
                    const uint32_t sp = msp;
                    if (sp != 0)
                    {
                        (void)mem.ReadU32BE(sp - 8, &swM8);
                        (void)mem.ReadU32BE(sp - 16, &swM16);
                        (void)mem.ReadU32BE(sp - 24, &swM24);
                    }
                }

                const uint64_t nowTick = GetTickCount64();
                const uint64_t mirrorTup = ((uint64_t)glr << 32) ^ ((uint64_t)gr3 << 8) ^
                                           ((uint64_t)gr4 << 20) ^ ((uint64_t)gr13 << 4) ^ msp;
                if (mirrorTup != lastMirrorTup)
                {
                    lastMirrorTup = mirrorTup;
                    mirrorChangeTick = nowTick;
                }
                const uint64_t mirrorAgeMs = nowTick - mirrorChangeTick;
                const bool mirrorStale = (bwctx == nullptr) || (mirrorAgeMs > kMirrorStaleMs);

                uint32_t moved = 0;
                if (printed > 0)
                {
                    if (tc.Rip != prevRip) ++moved;
                    if (tc.Rsp != lastRsp) ++moved;
                    if (cursor != lastCur) ++moved;
                    if (moved == 0) ++frozen; else ++movedRows;
                }
                ++printed;
                prevRip = tc.Rip;
                lastRsp = tc.Rsp;
                lastCur = cursor;
                {

                    const uintptr_t sRip = (uintptr_t)_ReturnAddress();
                    const unsigned long long wrva =
                        (modBase != 0 && tc.Rip >= modBase)
                            ? (unsigned long long)(tc.Rip - modBase)
                            : (unsigned long long)tc.Rip;
                    const unsigned long long srva =
                        (modBase != 0 && sRip >= modBase)
                            ? (unsigned long long)(sRip - modBase)
                            : (unsigned long long)sRip;
                    char lbuf[1536];
                    std::snprintf(
                        lbuf, sizeof(lbuf),
                        "PARK-SAMPLE mirror=%s(age_ms=%llu) blind=%u polls=%u rows=%u rows-moved=%u"
                        " | live:{rsp=%llx rip-host=%llx wrva=%llx srva=%llx(sampler) moved=%u}"
                        " live:sw0=%llx sw1=%llx sw2=%llx(stack-top-words,NOT-ret-addr)"
                        " | dev=%08X cur=%08X vbl=%u flg=%u ud=%08X ud1=%08X ud8=%08X"
                        " | mirror:STALE/LAST-REGISTERED lr=%08X r3=%08X r4=%08X"
                        " r13=%08X tag=%s tls0=%08X sp=%08X [r1-8]=%08X [r1-16]=%08X [r1-24]=%08X",
                        mirrorStale ? "STALE" : "fresh", (unsigned long long)mirrorAgeMs,
                        s_parkBlind.load(std::memory_order_relaxed), samples, printed, movedRows,
                        (unsigned long long)tc.Rsp, (unsigned long long)tc.Rip, wrva, srva, moved,
                        (unsigned long long)rets[0], (unsigned long long)rets[1],
                        (unsigned long long)rets[2], dev, cursor, vbl, flg, ud, ud1, ud8,
                        glr, gr3, gr4, gr13, r13tag ? r13tag : "-", tls0, msp, swM8, swM16, swM24);
                    BootReportInfo(lbuf);
                }

                {
                    static uint32_t s_pu = 0;
                    const uint32_t pu = ++s_pu;

                    if (pu <= 12 || (pu % 40) == 0)
                    {
                        char ubuf[320];
                        size_t uoff = (size_t)std::snprintf(
                            ubuf, sizeof(ubuf),
                            "PARK-UNWIND #%u blind=%u source=live-suspended-worker frames=%u owner=%llx+%llx rip=[",
                            pu, s_parkBlind.load(std::memory_order_relaxed), nU,
                            (unsigned long long)ownerRva, (unsigned long long)ownerOff);
                        for (uint32_t f = 0; f < nU && uoff + 24 < sizeof(ubuf); ++f)
                            uoff += (size_t)std::snprintf(
                                ubuf + uoff, sizeof(ubuf) - uoff, "%s%llx", f ? "," : "",
                                (unsigned long long)urva[f]);
                        std::snprintf(ubuf + uoff, sizeof(ubuf) - uoff, "]");
                        BootReportInfo(ubuf);
                    }
                }

                if (bwctx != nullptr)
                {
                    auto& mem2 = mcla::kernel::GuestMemoryHeap::Instance();
                    char sbuf[512];
                    size_t so = (size_t)std::snprintf(
                        sbuf, sizeof(sbuf),
                        "PARK-MIRROR-STACK mirror=%s(age_ms=%llu) blind=%u sp=%08X lr=%08X:",
                        mirrorStale ? "STALE" : "fresh",
                        (unsigned long long)mirrorAgeMs,
                        s_parkBlind.load(std::memory_order_relaxed), msp, glr);
                    uint32_t sp = msp;
                    for (int fr = 0; fr < 8 && sp >= 0x80000000u &&
                                    sp < 0x90000000u;
                         ++fr)
                    {
                        uint32_t back = 0, ret = 0;
                        if (!mem2.ReadU32BE(sp, &back) ||
                            !mem2.ReadU32BE(sp - 8, &ret))
                            break;
                        const int w = std::snprintf(sbuf + so, sizeof(sbuf) - so,
                                                    " f%d=%08X", fr, ret);
                        if (w < 0)
                            break;
                        so += (size_t)w;
                        if (back <= sp || back >= 0x90000000u ||
                            back < 0x80000000u)
                            break;
                        sp = back;
                    }
                    BootReportInfo(sbuf);
                }
            }
            {

                char lbuf[2048];
                size_t off = (size_t)std::snprintf(
                    lbuf, sizeof(lbuf),
                    "PARK-HIST source=live-worker-rip counts-not-pct blind=%u polls=%u rows=%u"
                    " rows-moved=%u rows-frozen=%u buckets=%zu top:",
                    s_parkBlind.load(std::memory_order_relaxed), samples, printed, movedRows,
                    frozen, hist.size());
                std::vector<std::pair<uint32_t, uint32_t>> top(hist.begin(), hist.end());
                std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.second > b.second; });
                for (size_t k = 0; k < top.size() && k < 16 && off < sizeof(lbuf); ++k)
                {
                    const int w = std::snprintf(lbuf + off, sizeof(lbuf) - off, " %06x=%u",
                                                (unsigned)(top[k].first * 16), top[k].second);
                    if (w < 0)
                        break;
                    off += (size_t)w;
                }
                BootReportInfo(lbuf);
            }
        }).detach();
    }

    constexpr int WatchdogMs = 300000;
    for (int i = 0; i < WatchdogMs && !g_bootDone.load(); i += 100)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    if (!g_bootDone.load())
    {
        char lbuf[256];
        std::snprintf(lbuf, sizeof(lbuf), "[boot] watchdog fired after %d ms; boot still running (parked in main loop is expected)",
                      WatchdogMs);
        BootReportInfo(lbuf);
        CONTEXT tc;
        std::memset(&tc, 0, sizeof(tc));
        tc.ContextFlags = CONTEXT_CONTROL;
        if (workerHandle != nullptr && SuspendThread(workerHandle) != (DWORD)-1)
        {
            if (GetThreadContext(workerHandle, &tc))
            {
                const uintptr_t rip = (uintptr_t)tc.Rip;
                std::snprintf(lbuf, sizeof(lbuf), "[boot] worker suspended; RIP=0x%llX in %s",
                              (unsigned long long)rip, NearestFunctionName(rip));
                BootReportInfo(lbuf);
            }

            const uint32_t gpuCtxPtrAddr = 0x82839254;
            const uint32_t gpuCtxPtr = ReadU32BE(g_base, gpuCtxPtrAddr);
            if (gpuCtxPtr != 0 && gpuCtxPtr < 0x90000000)
            {
                const uint32_t stateAddr = gpuCtxPtr + 0xD0;
                WriteU32BE(g_base, stateAddr, 1);
                std::snprintf(lbuf, sizeof(lbuf), "[boot] seeded GPU context state @0x%08X+0xD0 = 1", gpuCtxPtr);
                BootReportInfo(lbuf);
            }
            ResumeThread(workerHandle);
        }
    }
    else if (workerHandle != nullptr)
    {
        WaitForSingleObject(workerHandle, INFINITE);
        CloseHandle(workerHandle);
        LogReport();
    }
    else
    {
        LogReport();
    }
}

const BootReport& GetReport()
{
    return g_report;
}

uint32_t GetBootWorkerReg(unsigned regIndex)
{
    if (!g_faultCtx) return 0;

    switch (regIndex) {
    case 1:  return g_faultCtx->r1.u32;
    case 3:  return g_faultCtx->r3.u32;
    case 4:  return g_faultCtx->r4.u32;
    case 5:  return g_faultCtx->r5.u32;
    case 6:  return g_faultCtx->r6.u32;
    case 7:  return g_faultCtx->r7.u32;
    case 8:  return g_faultCtx->r8.u32;
    case 9:  return g_faultCtx->r9.u32;
    case 10: return g_faultCtx->r10.u32;
    case 13: return g_faultCtx->r13.u32;
    default: return 0;
    }
}

namespace {
constexpr uint32_t kCountingSemaCap = 64;
uint32_t g_countingSema[kCountingSemaCap] = {};
uint32_t g_countingSemaInit[kCountingSemaCap] = {};

std::atomic<uint32_t> g_countingSemaHits[kCountingSemaCap] = {};
std::atomic<uint32_t> g_countingSemaN{0};
}

void RegisterCountingSema(uint32_t handle, uint32_t initCount)
{
    if (handle == 0 || initCount == 0)
        return;

    uint32_t i = g_countingSemaN.load(std::memory_order_relaxed);
    for (;;)
    {
        if (i >= kCountingSemaCap)
            return;
        if (g_countingSemaN.compare_exchange_strong(i, i + 1, std::memory_order_acq_rel,
                                                    std::memory_order_relaxed))
            break;

    }
    g_countingSema[i] = handle;
    g_countingSemaInit[i] = initCount;
}

bool IsCountingSema(uint32_t handle, uint32_t *initOut)
{
    const uint32_t n = g_countingSemaN.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_countingSema[i] == handle)
        {
            if (initOut != nullptr)
                *initOut = g_countingSemaInit[i];
            return true;
        }
    }
    return false;
}

bool CountingSemaAllow(uint32_t handle)
{
    const uint32_t n = g_countingSemaN.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_countingSema[i] == handle)
        {

            const uint32_t k =
                g_countingSemaHits[i].fetch_add(1, std::memory_order_relaxed) + 1;
            return k <= 24 || (k % 200) == 0;
        }
    }
    return false;
}

namespace {

constexpr size_t kF640WriterCap = 8;
const char* g_f640Writers[kF640WriterCap] = {};
std::mutex g_f640WriterMtx;
}

void F640RegisterWriterImpl(const char* site)
{
    if (site == nullptr)
        return;
    std::lock_guard<std::mutex> lock(g_f640WriterMtx);
    for (size_t i = 0; i < kF640WriterCap; ++i)
    {
        if (g_f640Writers[i] == nullptr)
        {
            g_f640Writers[i] = site;
            g_f640.adopted.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (std::strcmp(g_f640Writers[i], site) == 0)
            return;
    }

    g_f640.adopted.fetch_add(1, std::memory_order_relaxed);
}

void RegisterPhysAliasWriter(const char* site)
{
    F640RegisterWriterImpl(site);
}

const char* PhysViewName(uint32_t viewVa)
{
    switch (F640ClassifyView(viewVa))
    {
    case F640View::kA64K:  return "A64K";
    case F640View::kC16M:  return "C16M";
    case F640View::kE4K:   return "E4K";
    case F640View::kNone:  break;
    }
    return "-";
}

void LogPhysAliasRow(const char* reason)
{
    const uint64_t calls = g_f640.calls.load(std::memory_order_relaxed);
    const uint64_t notA = g_f640.notAView.load(std::memory_order_relaxed);
    const uint64_t tr = g_f640.translated.load(std::memory_order_relaxed);
    const uint64_t dr = g_f640.dropped.load(std::memory_order_relaxed);
    const uint64_t lr = g_f640.lowRegion.load(std::memory_order_relaxed);
    const uint64_t ad = (uint64_t)g_f640.adopted.load(std::memory_order_relaxed);
    MCLA_LOG_WARN("F640-PHYSALIAS-SUM reason={} calls={} not_a_view={} translated={} dropped={} "
                  "low_region={} adopted_sites={} zero_is_measured={} sum_ok={}",
                  (reason != nullptr ? reason : "-"), calls, notA, tr, dr, lr, ad,
                  (ad > 0 ? 1 : 0),
                  ((notA + tr + dr == calls) ? 1 : 0));
}

void F640CountAndLog(uint32_t viewVa, F640Map map, uint32_t poolVa)
{
    const uint64_t call = g_f640.calls.fetch_add(1, std::memory_order_relaxed) + 1;
    switch (map)
    {
    case F640Map::kMapped:
    {
        const uint64_t n = g_f640.translated.fetch_add(1, std::memory_order_relaxed) + 1;

        if ((uint64_t)poolVa < (uint64_t)mcla::boot::kPhysLowRegionEndVa)
            g_f640.lowRegion.fetch_add(1, std::memory_order_relaxed);
        if (F640Allow(n))
            MCLA_LOG_TRACE("F640-CVIEW-TRANSLATE #{} view={} view_va={:08X} pool_va={:08X} "
                          "pa={:08X} translated_total={}",
                          n, PhysViewName(viewVa), viewVa, poolVa,
                          (uint32_t)((uint64_t)viewVa -
                                     (uint64_t)kF640Views[(uint32_t)F640ClassifyView(viewVa) - 1].base),
                          n);
        return;
    }
    case F640Map::kNoPoolByte:
    {

        const uint64_t n = g_f640.dropped.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t seq = g_f640.dropSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        if (F640Allow(n))
            MCLA_LOG_ERROR("F640-CVIEW-DROPPED #{} attempt={} view={} view_va={:08X} "
                           "pa={:08X} pool_va=NONE reason=NO_POOL_BYTE adopted_sites={} "
                           "NOTE=this_access_is_NOT_reaching_the_pool",
                           n, call, PhysViewName(viewVa), viewVa,
                           (uint32_t)((uint64_t)viewVa -
                                      (uint64_t)kF640Views[(uint32_t)F640ClassifyView(viewVa) - 1].base),
                           (uint64_t)g_f640.adopted.load(std::memory_order_relaxed));
        (void)seq;
        return;
    }
    case F640Map::kNotAView:
        g_f640.notAView.fetch_add(1, std::memory_order_relaxed);
        return;
    }
}

PhysViewResult TranslatePhysViewToPoolVaQuiet(uint32_t viewVa, uint32_t* outPoolVa)
{
    uint32_t poolVa = 0;
    const F640Map map = F640MapViewToPool(viewVa, &poolVa);
    if (map == F640Map::kNoPoolByte)
        return TranslatePhysViewToPoolVa(viewVa, outPoolVa);
    if (outPoolVa != nullptr)
        *outPoolVa = map == F640Map::kMapped ? poolVa : 0u;
    return map == F640Map::kMapped ? PhysViewResult::kMapped : PhysViewResult::kNotAView;
}

PhysViewResult TranslatePhysViewToPoolVa(uint32_t viewVa, uint32_t* outPoolVa)
{
    uint32_t poolVa = 0;
    const F640Map map = F640MapViewToPool(viewVa, &poolVa);
    F640CountAndLog(viewVa, map, poolVa);
    switch (map)
    {
    case F640Map::kMapped:
        if (outPoolVa != nullptr)
            *outPoolVa = poolVa;
        return PhysViewResult::kMapped;
    case F640Map::kNoPoolByte:
        if (outPoolVa != nullptr)
            *outPoolVa = 0;
        return PhysViewResult::kNoPoolByte;
    case F640Map::kNotAView:
        break;
    }
    if (outPoolVa != nullptr)
        *outPoolVa = 0;
    return PhysViewResult::kNotAView;
}

void F640PhysAliasInit()
{
    const uint64_t pa = F640PoolPhysBase() +
                        ((uint64_t)mcla::kernel::PhysArenaSizeBytes() / 2u);
    const uint8_t kCanary = 0xA5u;

    uint32_t poolVa = 0;
    const F640Map self = F640MapViewToPool(kF640Views[0].base + (uint32_t)pa, &poolVa);
    uint8_t before = 0, after = 0, seen[3] = {0, 0, 0};

    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const bool gotBefore = (self == F640Map::kMapped) && mem.ReadBytes(poolVa, &before, 1);
    const bool wrote = (self == F640Map::kMapped) && mem.WriteBytes(poolVa, &kCanary, 1);
    if (wrote)
    {
        for (uint32_t i = 0; i < 3; ++i)
            (void)mem.ReadBytes(kF640Views[i].base + (uint32_t)pa, &seen[i], 1);
    }
    if (self == F640Map::kMapped)
        (void)mem.WriteBytes(poolVa, &before, 1);
    const bool gotAfter = (self == F640Map::kMapped) && mem.ReadBytes(poolVa, &after, 1);

    uint32_t shared = 0;
    for (uint32_t i = 0; i < 3; ++i)
        if (seen[i] == kCanary)
            ++shared;

    const char* mech = (shared == 3)  ? "view-alias(MAPPED)"
                        : (shared == 0) ? "flat-window(TRANSLATE-BY-CALLER)"
                                        : "PARTIAL(alias-broken)";

    uint32_t mappedAtZero = 0;
    uint32_t zeroPoolVa = 0;
    for (uint32_t i = 0; i < 3; ++i)
        if (F640MapViewToPool(kF640Views[i].base, &zeroPoolVa) == F640Map::kMapped)
            ++mappedAtZero;

    {
        struct LowProbe
        {
            uint32_t pa;
            const char* what;
        };
        const LowProbe kProbes[] = {
            {0x00000000u, "guest-fetchvb-slot2-base"},
            {0x001FE0FCu, "guest-fetchvb-slot1-base"},
        };
        const uint8_t kPat[4] = {0xA5u, 0x5Au, 0x3Cu, 0xC3u};
        for (uint32_t i = 0; i < (uint32_t)(sizeof(kProbes) / sizeof(kProbes[0])); ++i)
        {
            const uint32_t lpa = kProbes[i].pa;
            uint32_t lpool = 0;
            const F640Map lm =
                F640MapViewToPool(kF640Views[0].base + lpa, &lpool);
            uint8_t orig[4] = {0, 0, 0, 0};
            uint8_t back[4] = {0, 0, 0, 0};
            uint8_t aView[4] = {0, 0, 0, 0};
            uint8_t cView[4] = {0, 0, 0, 0};
            uint8_t after[4] = {0, 0, 0, 0};
            const bool gotOrig =
                (lm == F640Map::kMapped) && mem.ReadBytes(lpool, orig, sizeof(orig));
            const bool lwrite =
                (lm == F640Map::kMapped) && mem.WriteBytes(lpool, kPat, sizeof(kPat));
            const bool gotBack =
                (lm == F640Map::kMapped) && mem.ReadBytes(lpool, back, sizeof(back));
            (void)mem.ReadBytes(kF640Views[0].base + lpa, aView, sizeof(aView));
            (void)mem.ReadBytes(kF640Views[1].base + lpa, cView, sizeof(cView));
            bool restored = false;
            if (lm == F640Map::kMapped && gotOrig)
            {
                (void)mem.WriteBytes(lpool, orig, sizeof(orig));
                restored = mem.ReadBytes(lpool, after, sizeof(after)) &&
                           std::memcmp(after, orig, sizeof(orig)) == 0;
            }
            const bool roundTrip = lwrite && gotBack &&
                                   std::memcmp(back, kPat, sizeof(kPat)) == 0;
            const bool aViewOk = std::memcmp(aView, kPat, sizeof(kPat)) == 0;
            const bool cViewDiffers = std::memcmp(cView, kPat, sizeof(kPat)) != 0;
            MCLA_LOG_WARN(
                "F640-LOWREGION-PROBE #{} what={} pa={:08X} map={} pool_va={:08X} "
                "in_low_region={} orig={:02X}{:02X}{:02X}{:02X} wrote={} "
                "readback={:02X}{:02X}{:02X}{:02X} roundtrip_ok={} "
                "aView={:02X}{:02X}{:02X}{:02X} aView_ok={} "
                "cView={:02X}{:02X}{:02X}{:02X} cView_differs={} restored={} "
                "NOTE=the_A_view_form_is_the_console's_own_alias; the_C_view_form_is_NOT",
                i + 1, kProbes[i].what, lpa,
                (lm == F640Map::kMapped) ? "MAPPED" : "NO_POOL_BYTE", lpool,
                ((uint64_t)lpool < (uint64_t)mcla::boot::kPhysLowRegionEndVa) ? 1 : 0,
                orig[0], orig[1], orig[2], orig[3], (lwrite ? 1 : 0),
                back[0], back[1], back[2], back[3], (roundTrip ? 1 : 0),
                aView[0], aView[1], aView[2], aView[3], (aViewOk ? 1 : 0),
                cView[0], cView[1], cView[2], cView[3], (cViewDiffers ? 1 : 0),
                (restored ? 1 : 0));
        }
    }

    MEMORY_BASIC_INFORMATION mbi{};
    const bool haveMbi = (g_base != nullptr) && (VirtualQuery(g_base, &mbi, sizeof(mbi)) != 0);
    const bool oneRegion = haveMbi && (mbi.RegionSize >= GuestMemorySize);

    MCLA_LOG_WARN(
        "F640-PHYSALIAS phase=init mech={} canary_shared_views={}/3 probe_pa={:08X} "
        "probe_pool_va={:08X} canary_written={} canary_restored={} zero_pa_mapped_views={}/3 "
        "zero_pa_pool_va={:08X} | "
        "pool=[{:08X}..{:08X}) cap={:#x} cap_mb={:.1f} pool_phys=[{:08X}..{:08X}) "
        "low_region=[{:08X}..{:08X}) low_bytes={:#x} console_phys_window=[{:08X}..{:08X}) "
        "phys_below_allocator={}MiB(covered_by_low_region={}) pool_tail_above_console={}MiB | "
        "views=A:{:08X}/{}KiB C:{:08X}/{}MiB E:{:08X}/{}KiB (size_each={:#x} from "
        "kConsolePhysicalBytes) | A_view_is_pool={} C_minus_pool={:#x} E_minus_pool={:#x} "
        "overlap_in_pool: A={}MiB C={}MiB E={}MiB | window=one_allocation:{} committed:{} "
        "private:{} region_mb={:.1f} | calls={} translated={} dropped={} adopted_sites={} "
        "zero_is_measured={} | adopt=gpu_cp.cpp:3673(rptr-writeback) "
        "native_renderer.cpp:294(present) gpu_mmio.cpp:83(MMIO-physForm)",
        mech, shared, (uint32_t)pa, poolVa, (wrote ? 1 : 0),
        ((gotBefore && gotAfter && before == after) ? 1 : 0), mappedAtZero, zeroPoolVa,
        mcla::kernel::kPhysArenaBeginVa, mcla::kernel::kPhysArenaEndVa,
        (uint64_t)mcla::kernel::PhysArenaSizeBytes(),
        (double)mcla::kernel::PhysArenaSizeBytes() / (1024.0 * 1024.0),
        (uint32_t)F640PoolPhysBase(), (uint32_t)F640PoolPhysTop(),
        mcla::boot::kPhysLowRegionVa, mcla::boot::kPhysLowRegionEndVa,
        (uint64_t)mcla::boot::kPhysLowRegionBytes,
        (uint32_t)F640ConsolePhysBase(), (uint32_t)F640ConsolePhysTop(),
        (double)F640PoolPhysBase() / (1024.0 * 1024.0),
        ((uint64_t)mcla::boot::kPhysLowRegionBytes == F640PoolPhysBase()) ? 1 : 0,
        (double)(F640PoolPhysTop() - (uint64_t)mcla::kernel::kConsolePhysicalBytes) /
            (1024.0 * 1024.0),
        kF640Views[0].base, 1u << (kF640Views[0].pageShift - 10),
        kF640Views[1].base, 1u << (kF640Views[1].pageShift - 20),
        kF640Views[2].base, 1u << (kF640Views[2].pageShift - 10),
        (uint64_t)mcla::kernel::kConsolePhysicalBytes,
        (poolVa == kF640Views[0].base + (uint32_t)pa ? 1 : 0),
        (uint64_t)(kF640Views[1].base - kF640Views[0].base),
        (uint64_t)(kF640Views[2].base - kF640Views[0].base),
        (double)F640ViewOverlapBytes(F640View::kA64K) / (1024.0 * 1024.0),
        (double)F640ViewOverlapBytes(F640View::kC16M) / (1024.0 * 1024.0),
        (double)F640ViewOverlapBytes(F640View::kE4K) / (1024.0 * 1024.0),
        (oneRegion ? 1 : 0), (haveMbi && mbi.State == MEM_COMMIT ? 1 : 0),
        (haveMbi && mbi.Type == MEM_PRIVATE ? 1 : 0),
        (haveMbi ? (double)mbi.RegionSize / (1024.0 * 1024.0) : 0.0),
        g_f640.calls.load(std::memory_order_relaxed),
        g_f640.translated.load(std::memory_order_relaxed),
        g_f640.dropped.load(std::memory_order_relaxed),
        (uint64_t)g_f640.adopted.load(std::memory_order_relaxed),
        ((uint64_t)g_f640.adopted.load(std::memory_order_relaxed) > 0 ? 1 : 0));

    MCLA_LOG_WARN("F640-POOLSCAN phase=init needle_scan_range=[{:08X}..{:08X}) label=phys-heap "
                  "bytes={} r6_device_dump_predicate=in[{:08X}..{:08X}) outside_pool_no_dump=1 "
                  "replaced_ceiling=0x100000000 over_report_bytes={} over_report_mib={:.1f}",
                  mcla::kernel::kPhysArenaBeginVa, mcla::kernel::kPhysArenaEndVa,
                  (uint64_t)mcla::kernel::PhysArenaSizeBytes(),
                  mcla::kernel::kPhysArenaBeginVa, mcla::kernel::kPhysArenaEndVa,
                  (uint64_t)0x100000000ull - (uint64_t)mcla::kernel::kPhysArenaEndVa,
                  (double)((uint64_t)0x100000000ull - (uint64_t)mcla::kernel::kPhysArenaEndVa) /
                      (1024.0 * 1024.0));
}

}
