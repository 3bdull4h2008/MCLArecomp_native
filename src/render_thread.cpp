#include "diag_threads.h"
#include <filesystem>
#include <set>
#include <tuple>
#include "render_thread.h"
#include "logging.h"
#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "kernel/memory.h"
#include "kernel/xdm.h"
#include "kernel/p0_ring.h"
#include "hooks/hooks.h"
#include "renderer/shader_translator.h"
#include "renderer/pipeline_cache.h"
#include "renderer/xenos_shader_ir.h"
#include "renderer/texture_decode.h"
#include "d3d12_backend.h"
#include "gpu_cp.h"
#include "boot_host.h"
#include "kernel/heap_arena.h"
#include "render_queue.h"
#include "gpu_native/gnh_p2.h"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <intrin.h>
#include <emmintrin.h>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <chrono>
#include <deque>
#include <thread>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <memory>
#include <vector>

template <class T> struct StatCtr {
    std::atomic<T> v{0};
    constexpr StatCtr() = default;
    constexpr StatCtr(T x) : v(x) {}
    T fetch_add(T d, std::memory_order = std::memory_order_relaxed) { return v.fetch_add(d, std::memory_order_relaxed); }
    T load(std::memory_order = std::memory_order_relaxed) const { return v.load(std::memory_order_relaxed); }
    void store(T x, std::memory_order = std::memory_order_relaxed) { v.store(x, std::memory_order_relaxed); }
    T fetch_or(T x, std::memory_order = std::memory_order_relaxed) { return v.fetch_or(x, std::memory_order_relaxed); }
    T exchange(T x, std::memory_order = std::memory_order_relaxed) { return v.exchange(x, std::memory_order_relaxed); }
    StatCtr& operator++() { fetch_add(1); return *this; }
    T operator++(int) { return fetch_add(1); }
    operator T() const { return load(); }
};

namespace mcla::native {

static constexpr uint32_t kHeartbeatIntervalMs = 33;
static constexpr uint32_t kTexSetKeyMax = kCpMaxTextureDescriptors * 36u;

static constexpr uint32_t kHeartbeatGuestSuppressMs = 500;

static constexpr uint32_t kQueueDepthWarning = 30;

static constexpr uint32_t kQueueDepthDrop = 60;

static_assert(kQueueDepthDrop == CommandQueue::kShedDepth,
              "producer shed depth must equal the consumer drop depth");

static std::atomic<int64_t> g_lastGuestPresentNs{0};

static std::atomic<uint32_t> g_consumerDrawSeq{0};
static std::atomic<int64_t> g_consumerDrawNs{0};

static std::atomic<const char*> g_consumerStage{"-"};

std::string TempDcTimersRow();
std::string TempDcFrameRow(bool slow);
std::string TempEnvMemoRow();

extern "C" void mcla_legals_probe(uint64_t vsHash, uint64_t psHash, uint64_t drawCount);
namespace {
constexpr size_t kPerfStageCount = 41;
constexpr const char* kPerfStageNames[kPerfStageCount] = {
    "-", "idle-wait", "other-cmd", "draw-top", "tex-loop",
    "vb-fill", "constbank", "layout", "translate-vs", "derive-pso",
    "drawcall", "stage1-end", "stage2", "stage3",
    "tex-cache", "tex-hash", "tex-untile", "vb-check", "cb-hash", "cb-post", "tex-done",
    "pr-harvest", "pr-flush", "pr-read", "pr-census", "pr-blit", "pr-tail",
    "a-barrier", "tex-read", "tex-decode", "tex-linear-hash",
    "tex-cache-wait", "tex-cache-evict", "tex-cache-publish",
    "record-head-wait", "record-draw-wait", "prep-slot-wait", "prep-command-wait", "prep-barrier-wait",
    "tex-endian", "other"
};
inline int PerfStageIndex(const char* s) {
    if (!s) return 0;
    for (size_t i = 0; i < kPerfStageCount - 1u; ++i) {
        if (s == kPerfStageNames[i] || std::strcmp(s, kPerfStageNames[i]) == 0) {
            return static_cast<int>(i);
        }
    }
    return static_cast<int>(kPerfStageCount - 1u);
}

std::atomic<int64_t> s_perfStageNs[2][kPerfStageCount]{};
std::atomic<uint32_t> s_perfStageCalls[2][kPerfStageCount]{};
thread_local int tl_perfBank = 0;
std::atomic<int64_t> s_perfFrameNs[2][kPerfStageCount]{};
std::atomic<uint32_t> s_perfDraws{0};
std::atomic<uint32_t> s_perfFrameDraws{0};
std::atomic<int64_t> s_perfWinStart{0};
thread_local int tl_perfLastIdx = -1;
thread_local int64_t tl_perfLastNs = 0;

std::atomic<uint32_t> s_perfXlMiss[2]{};
std::atomic<int64_t> s_perfXlNs[2]{}, s_perfXlMaxNs[2]{};
std::atomic<int64_t> s_perfOcNs[16]{};
std::atomic<uint32_t> s_perfOcN[16]{};
}

static int64_t PerfNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static bool TraceRoadTextureWaits() {
    static const bool enabled = [] {
        const char* value = std::getenv("MCLA_TRACE_SLOW_TEXTURES");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled && MclaGameplaySeen();
}

static void PerfCharge(int idx, int64_t ns) {
    s_perfStageNs[tl_perfBank][idx].fetch_add(ns, std::memory_order_relaxed);
    s_perfFrameNs[tl_perfBank][idx].fetch_add(ns, std::memory_order_relaxed);
}

static void TempPerfStagePause() {
    if (tl_perfLastIdx >= 0 && tl_perfLastNs != 0) {
        PerfCharge(tl_perfLastIdx, PerfNowNs() - tl_perfLastNs);
    }
    tl_perfLastIdx = -1;
    tl_perfLastNs = 0;
}

static void PerfNoteXlate(int ps, int64_t ns) {
    s_perfXlMiss[ps].fetch_add(1, std::memory_order_relaxed);
    s_perfXlNs[ps].fetch_add(ns, std::memory_order_relaxed);
    int64_t c = s_perfXlMaxNs[ps].load(std::memory_order_relaxed);
    while (ns > c && !s_perfXlMaxNs[ps].compare_exchange_weak(c, ns, std::memory_order_relaxed)) {}
}

static void TempPerfStage(const char* s) {
    const int64_t now = PerfNowNs();
    if (tl_perfLastIdx >= 0 && tl_perfLastNs != 0) {
        PerfCharge(tl_perfLastIdx, now - tl_perfLastNs);
    }
    const int idx = PerfStageIndex(s);
    if (idx != tl_perfLastIdx) s_perfStageCalls[tl_perfBank][idx].fetch_add(1, std::memory_order_relaxed);
    tl_perfLastIdx = idx;
    tl_perfLastNs = now;
    if (idx == 3) {
        int64_t expectedZero = 0;
        (void)s_perfWinStart.compare_exchange_strong(expectedZero, now, std::memory_order_relaxed);
        const uint32_t d = s_perfDraws.fetch_add(1, std::memory_order_relaxed) + 1u;
        s_perfFrameDraws.fetch_add(1, std::memory_order_relaxed);
        const int64_t winStart = s_perfWinStart.load(std::memory_order_relaxed);
        if (now - winStart >= 2000000000LL) {
            s_perfWinStart.store(now, std::memory_order_relaxed);
            s_perfDraws.store(0, std::memory_order_relaxed);

            std::string row;
            for (int bank = 0; bank < 2; ++bank) {
                std::string part;
                for (size_t i = 0; i < kPerfStageCount; ++i) {
                    const int64_t ns = s_perfStageNs[bank][i].exchange(0, std::memory_order_relaxed);
                    const uint32_t n = s_perfStageCalls[bank][i].exchange(0, std::memory_order_relaxed);
                    if (ns > 0 || n > 0) {
                        part += std::string(kPerfStageNames[i]) + "=" + std::to_string(ns / 1000000) + "ms/" +
                                std::to_string(n) + "/" + std::to_string(n ? ns / 1000 / n : 0) + "us ";
                    }
                }
                row += (bank == 0) ? part : (part.empty() ? std::string() : "prepA[ " + part + "] ");
            }
            for (int ps = 0; ps < 2; ++ps) {
                const uint32_t n = s_perfXlMiss[ps].exchange(0, std::memory_order_relaxed);
                const int64_t ns = s_perfXlNs[ps].exchange(0, std::memory_order_relaxed);
                const int64_t mx = s_perfXlMaxNs[ps].exchange(0, std::memory_order_relaxed);
                row += std::string(ps ? "psXlMiss=" : "vsXlMiss=") + std::to_string(n) + "/" +
                       std::to_string(ns / 1000000) + "ms/max" + std::to_string(mx / 1000) + "us ";
            }
            row += "ocT[";
            for (int t = 0; t < 16; ++t) {
                const uint32_t n = s_perfOcN[t].exchange(0, std::memory_order_relaxed);
                const int64_t ns = s_perfOcNs[t].exchange(0, std::memory_order_relaxed);
                if (n) row += std::to_string(t) + "=" + std::to_string(ns / 1000000) + "ms/" + std::to_string(n) + " ";
            }
            row += "] ";
            row += mcla::renderer::PerfPsoRow();
            const QueuePerfCounters qp = g_commandQueue.PerfExchange();
            row += "queue[depth=" + std::to_string(qp.depth) + " fullWait=" + std::to_string(qp.waits) +
                   " waitMs=" + std::to_string(qp.waitNs / 1000000) + " maxWaitMs=" +
                   std::to_string(qp.maxWaitNs / 1000000) + " timeouts=" + std::to_string(qp.timeouts) +
                   " stalled=" + std::to_string(qp.stalled ? 1 : 0) + "] ";
            row += TempDcTimersRow();
            row += TempEnvMemoRow();
            MCLA_LOG_ERROR("PERF-STAGES win={}ms draws={} {}", (now - winStart) / 1000000, d, row);
        }
    }
}

void PerfOnPresent(int64_t executeUs, int64_t presentUs) {
    static int64_t s_last = 0, s_winStart = 0;
    static std::vector<float> s_ms;
    const int64_t now = PerfNowNs();

    if (tl_perfLastIdx >= 0 && tl_perfLastNs != 0) {
        PerfCharge(tl_perfLastIdx, now - tl_perfLastNs);
        tl_perfLastNs = now;
    }
    int64_t frameStages[2][kPerfStageCount];
    for (size_t bank = 0; bank < 2; ++bank) {
        for (size_t i = 0; i < kPerfStageCount; ++i) {
            frameStages[bank][i] = s_perfFrameNs[bank][i].exchange(0, std::memory_order_relaxed);
        }
    }
    const uint32_t frDraws = s_perfFrameDraws.exchange(0, std::memory_order_relaxed);
    if (s_last == 0) { s_last = s_winStart = now; TempDcFrameRow(false); return; }
    const float ms = static_cast<float>(now - s_last) * 1e-6f;
    s_last = now;
    s_ms.push_back(ms);
    static const float s_slowMs = [] { const char* e = std::getenv("MCLA_PERF_SLOW_MS"); return e && *e ? static_cast<float>(std::atof(e)) : 100.0f; }();
    const auto drawCpu = TempDcFrameRow(ms > s_slowMs);
    if (ms > s_slowMs) {
        int64_t fr[kPerfStageCount];
        size_t recordTop = 0, prepTop = 0;
        size_t top = 0;
        for (size_t i = 0; i < kPerfStageCount; ++i) {
            fr[i] = frameStages[0][i] + frameStages[1][i];
            if (fr[i] > fr[top]) top = i;
            if (frameStages[0][i] > frameStages[0][recordTop]) recordTop = i;
            if (frameStages[1][i] > frameStages[1][prepTop]) prepTop = i;
        }
        MCLA_LOG_ERROR("PERF-SLOW-FRAME ms={:.1f} draws={} dominant={} {}ms (idle-wait={}ms derive-pso={}ms translate-vs={}ms tex-loop={}ms drawcall={}ms) record[dominant={} {}us headWait={}us drawWait={}us] prep[dominant={} {}us barrierWait={}us texRead={}us texDecode={}us texEndian={}us] {}{} submit[executeUs={} presentUs={}]",
                       ms, frDraws, kPerfStageNames[top], fr[top] / 1000000, fr[1] / 1000000, fr[9] / 1000000,
                       fr[8] / 1000000, fr[4] / 1000000, fr[10] / 1000000,
                       kPerfStageNames[recordTop], frameStages[0][recordTop] / 1000,
                       frameStages[0][34] / 1000, frameStages[0][35] / 1000,
                       kPerfStageNames[prepTop], frameStages[1][prepTop] / 1000,
                       frameStages[1][38] / 1000, frameStages[1][28] / 1000, frameStages[1][29] / 1000, frameStages[1][39] / 1000,
                       mcla::renderer::PerfPsoRow(), drawCpu, executeUs, presentUs);
    }
    if (now - s_winStart < 2000000000LL) return;
    std::sort(s_ms.begin(), s_ms.end());
    const size_t n = s_ms.size();
    auto pct = [&](double p) { return s_ms[std::min(n - 1, static_cast<size_t>(p * static_cast<double>(n - 1) + 0.5))]; };
    const size_t gt33 = static_cast<size_t>(s_ms.end() - std::upper_bound(s_ms.begin(), s_ms.end(), 33.0f));
    const size_t gt50 = static_cast<size_t>(s_ms.end() - std::upper_bound(s_ms.begin(), s_ms.end(), 50.0f));
    const size_t gt100 = static_cast<size_t>(s_ms.end() - std::upper_bound(s_ms.begin(), s_ms.end(), 100.0f));
    MCLA_LOG_ERROR("PERF-FRAMES win={}ms frames={} fps={:.1f} p50={:.1f}ms p90={:.1f}ms p99={:.1f}ms max={:.1f}ms gt33={} gt100={} p95={:.1f}ms gt50={}",
                   (now - s_winStart) / 1000000, n, n * 1e9 / static_cast<double>(now - s_winStart),
                   pct(0.50), pct(0.90), pct(0.99), s_ms.back(), gt33, gt100, pct(0.95), gt50);
    s_ms.clear();
    s_winStart = now;
}

static const bool g_tempPerfStages = [] {
    const char* e = std::getenv("MCLA_TEMP_PERF_STAGES");
    const char* p = std::getenv("MCLA_PERF_STAGES");
    return (e && e[0] == '1') || (p && p[0] == '1');
}();

static const bool g_psoHlslHash = [] { const char* e = std::getenv("MCLA_PSO_HLSLHASH"); return !(e && e[0] == '0');   }();

static const bool s_envMemoOn = [] { const char* e = std::getenv("MCLA_NO_ENV_MEMO"); return !(e && e[0] == '1'); }();
static const bool g_p0BlackProbe = [] { const char* e = std::getenv("MCLA_P0_BLACK_PROBE"); return e != nullptr && e[0] == '1'; }();
static thread_local bool t_isRenderThread = false;
static std::atomic<uint32_t> g_stage1DrawCount{0};
static std::atomic<uint64_t> g_wwBurstSeq{1};

static std::atomic<int64_t> g_wwKickNs{0};
static std::mutex g_wwKickMu;
static std::condition_variable g_wwKickCv;
static void KickPresentHarvest(int64_t enqNs) {

    int64_t cur = g_wwKickNs.load(std::memory_order_relaxed);
    while (enqNs > cur && !g_wwKickNs.compare_exchange_weak(cur, enqNs, std::memory_order_acq_rel)) {}
    { std::lock_guard<std::mutex> lk(g_wwKickMu); }
    g_wwKickCv.notify_one();
}
#define STALL_STAGE(s) \
    do { \
        if (g_tempPerfStages && (t_isRenderThread || tl_perfBank != 0)) TempPerfStage(s); \
        if (t_isRenderThread) g_consumerStage.store((s), std::memory_order_relaxed); \
    } while (0)

static int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct RenderThread::DrawStage1Meta {
    uint32_t primSlot = 15u;
    uint32_t vertexCount = 0u;
    bool indexed = false;
    uint32_t tcCount = 0u;
    uint32_t tcMaxIndex = 0u;
    uint32_t pipeVsCodeBytes = 0u;
    uint32_t pipePsCodeBytes = 0u;
    uint32_t pipeVsElements = 0u;
    uint32_t pipeVsInstructions = 0u;
    uint32_t pipeVsInterpolants = 0u;
    uint64_t pipeVsHash = 0ull;
    uint64_t pipePsHash = 0ull;
    const char* pipeVsSrc = "absent";
    const char* pipePsSrc = "absent";
    const char* pipeTrStage = "none";
    size_t pipeVsHlslSize = 0u;
    size_t pipePsHlslSize = 0u;
    uint64_t inputDeclHash = 0ull;
    uint32_t pipeColorFormatCode = 0xFFFFFFFFu;
    uint32_t pipeColorFormatDxgi = 0u;
    uint32_t pipeRsPresent = 0u;
    std::string pipeTranslateError;

    void Reset() {
        primSlot = 15u;
        vertexCount = 0u;
        indexed = false;
        tcCount = 0u;
        tcMaxIndex = 0u;
        pipeVsCodeBytes = 0u;
        pipePsCodeBytes = 0u;
        pipeVsElements = 0u;
        pipeVsInstructions = 0u;
        pipeVsInterpolants = 0u;
        pipeVsHash = 0ull;
        pipePsHash = 0ull;
        pipeVsSrc = "absent";
        pipePsSrc = "absent";
        pipeTrStage = "none";
        pipeVsHlslSize = 0u;
        pipePsHlslSize = 0u;
        inputDeclHash = 0ull;
        pipeColorFormatCode = 0xFFFFFFFFu;
        pipeColorFormatDxgi = 0u;
        pipeRsPresent = 0u;
        pipeTranslateError.clear();
    }
};

struct RenderThread::BurstScratch {
    std::vector<RenderCommand> cmds;
    std::vector<D3D12Backend::PreparedDraw> prep;
    std::vector<RenderThread::DrawStage1Meta> meta;
    std::vector<uint64_t> rtKey;
    std::vector<uint64_t> dsKey;
    std::vector<uint32_t> guestH;
    std::vector<size_t> mtRun;
    std::vector<uint8_t> mtOk;

    std::vector<std::thread> workers;
    std::mutex poolMutex;
    std::condition_variable cvWork;
    std::condition_variable cvDone;
    std::function<void(uint32_t workerIdx)> taskFn;
    uint32_t workerCount = 0;
    uint64_t epoch = 0;
    uint32_t activePending = 0;
    bool shutdown = false;

    void EnsureWorkers(uint32_t desired) {
        if (desired <= 1u || !workers.empty()) return;
        workerCount = desired;
        for (uint32_t wi = 1u; wi < desired; ++wi) {
            workers.emplace_back([this, wi]() {
                std::string tname = "render-w" + std::to_string(wi);
                mcla::diag::NameThisThread(tname.c_str());
                uint64_t seenEpoch = 0;
                for (;;) {
                    std::function<void(uint32_t)> fn;
                    {
                        std::unique_lock<std::mutex> lk(poolMutex);
                        cvWork.wait(lk, [&]() { return shutdown || epoch != seenEpoch; });
                        if (shutdown) return;
                        seenEpoch = epoch;
                        fn = taskFn;
                    }
                    if (fn) fn(wi);
                    {
                        std::lock_guard<std::mutex> lk(poolMutex);
                        if (activePending > 0u && --activePending == 0u) {
                            cvDone.notify_one();
                        }
                    }
                }
            });
        }
    }

    template <typename Fn>
    void DispatchWorkers(uint32_t participants, Fn&& fn) {
        if (participants <= 1u || workers.empty()) {
            fn(0u);
            return;
        }
        const uint32_t useThreads = std::min(participants, workerCount);
        {
            std::lock_guard<std::mutex> lk(poolMutex);
            taskFn = [&](uint32_t wi) {
                if (wi < useThreads) fn(wi);
            };
            activePending = static_cast<uint32_t>(workers.size());
            ++epoch;
        }
        cvWork.notify_all();
        fn(0u);
        {
            std::unique_lock<std::mutex> lk(poolMutex);
            cvDone.wait(lk, [&]() { return activePending == 0u; });
            taskFn = nullptr;
        }
    }

    ~BurstScratch() {
        if (!workers.empty()) {
            {
                std::lock_guard<std::mutex> lk(poolMutex);
                shutdown = true;
                ++epoch;
            }
            cvWork.notify_all();
            for (auto& w : workers) {
                if (w.joinable()) w.join();
            }
            workers.clear();
        }
    }
};

namespace {
struct R1GeoTrackEnt {
    uint32_t basePage = 0;
    uint32_t pageCount = 0;
    std::vector<uint32_t> epochs;
    uint64_t contentHash = 0;
    uint32_t sizeBytes = 0;
    uint32_t stride = 0;
    uint32_t maxIndex = 0;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
    uint32_t seenMatches = 0;
    uint32_t cleanHits = 0;
    uint32_t dirtyMisses = 0;
    bool transient = false;
};
std::shared_mutex s_r1GeoMutex;
std::unordered_map<uint64_t, R1GeoTrackEnt> s_r1GeoTracker;

uint64_t MakeR1GeoKey(uint64_t a, uint64_t b, uint64_t c, uint64_t tag) {
    uint64_t h = 14695981039346656037ull ^ tag;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
        h ^= (h >> 29);
    };
    mix(a); mix(b); mix(c);
    return h | 1ull;
}

bool HarvestWriteWatchForRenderThread(bool force = false, int64_t presentEnqNs = 0) {
    static const bool s_noWriteWatch = [] {
        const char* e = std::getenv("MCLA_NO_WRITE_WATCH");
        return e && e[0] == '1';
    }();
    if (s_noWriteWatch || !mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire)) {
        return false;
    }

    static const bool s_wwThread = [] {
        const char* e = std::getenv("MCLA_NO_WW_THREAD");
        return !(e && e[0] == '1');
    }();

    static const bool s_presentAsync = [] {
        const char* e = std::getenv("MCLA_NO_PRESENT_WW_ASYNC");
        return !(e && e[0] == '1');
    }();
    struct Harvester {
        std::atomic<bool> stop{false};
        std::atomic<int64_t> doneStartNs{0};
        std::mutex mu;
        std::condition_variable cv;
        std::thread t{[this] {
            int64_t lastStart = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                auto wanted = [] { return g_wwKickNs.load(std::memory_order_acquire); };
                {
                    std::unique_lock<std::mutex> lk(g_wwKickMu);
                    g_wwKickCv.wait_for(lk, std::chrono::milliseconds(1), [&] { return wanted() > lastStart || stop.load(); });
                }
                const int64_t now = NowNs();
                const int64_t want = wanted();
                if (now - lastStart < 8000000LL && want <= lastStart) continue;
                if (!mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire)) continue;
                lastStart = now;
                mcla::kernel::HarvestDirtyGuestPages();
                g_wwBurstSeq.fetch_add(1, std::memory_order_release);
                { std::lock_guard<std::mutex> lk(mu); doneStartNs.store(now, std::memory_order_release); }
                cv.notify_all();
            }
        }};
        ~Harvester() { stop.store(true); if (t.joinable()) t.join(); }
    };
    if (s_wwThread && (!force || (s_presentAsync && presentEnqNs > 0))) {
        static Harvester h;
        if (!force) return true;
        KickPresentHarvest(presentEnqNs);
        std::unique_lock<std::mutex> lk(h.mu);
        if (h.cv.wait_for(lk, std::chrono::milliseconds(50), [&] {
                return h.doneStartNs.load(std::memory_order_acquire) >= presentEnqNs; })) {
            return true;
        }

    }
    static std::mutex s_harvestMu;
    std::lock_guard<std::mutex> harvestLock(s_harvestMu);
    static int64_t s_lastHarvestNs = 0;
    const int64_t nowNs = NowNs();
    if (!force && s_lastHarvestNs != 0 && (nowNs - s_lastHarvestNs) < 8000000LL) {
        return true;
    }
    s_lastHarvestNs = nowNs;
    mcla::kernel::HarvestDirtyGuestPages();
    g_wwBurstSeq.fetch_add(1, std::memory_order_release);
    return true;
}

D3D12_GPU_VIRTUAL_ADDRESS ResolveOrPromoteR1Geo(
    D3D12Backend& backend, uint64_t key, uint64_t contentHash,
    const void* data, uint32_t sizeBytes, uint32_t stride,
    D3D12_RESOURCE_STATES targetState,
    uint32_t basePage, uint32_t pageCount, const std::vector<uint32_t>& epochSnap,
    uint32_t maxIndex, bool wasCleanHit) {
    if (key == 0 || (!wasCleanHit && sizeBytes == 0)) return 0;
    if (wasCleanHit) {
        std::unique_lock<std::shared_mutex> lk(s_r1GeoMutex);
        auto it = s_r1GeoTracker.find(key);
        if (it != s_r1GeoTracker.end() && !it->second.transient && it->second.gpuVa != 0 &&
            it->second.sizeBytes == sizeBytes) {
            const bool strictOk =
                (contentHash == 0ull || it->second.contentHash == contentHash) &&
                it->second.pageCount > 0u && it->second.epochs.size() >= it->second.pageCount &&
                (epochSnap.empty() || it->second.epochs == epochSnap) &&
                mcla::kernel::GuestPageRangeMatchesEpochs(
                    it->second.basePage, it->second.pageCount, it->second.epochs.data());
            if (!strictOk) {
                static std::atomic<uint32_t> s_kept{0};
                const uint32_t k = s_kept.fetch_add(1, std::memory_order_relaxed) + 1;
                if (k <= 8u || (k % 2000u) == 0u)
                    MCLA_LOG_INFO("R1GEO-CLEANHIT-KEPT #{} key={:016X} bytes={}", k, key, sizeBytes);
            }
            ++it->second.cleanHits;
            return it->second.gpuVa;
        }
        return 0;
    }
    if (!data || pageCount == 0 || epochSnap.empty()) return 0;
    {
        std::unique_lock<std::shared_mutex> lk(s_r1GeoMutex);
        auto it = s_r1GeoTracker.find(key);
        if (it == s_r1GeoTracker.end()) {

            if (s_r1GeoTracker.size() < 32768u) {
                R1GeoTrackEnt& ent = s_r1GeoTracker[key];
                ent.basePage = basePage;
                ent.pageCount = pageCount;
                ent.epochs = epochSnap;
                ent.contentHash = contentHash;
                ent.sizeBytes = sizeBytes;
                ent.stride = stride;
                ent.maxIndex = maxIndex;
                ent.seenMatches = 1u;
            }
            return 0;
        }
        if (it->second.transient) {
            if (it->second.contentHash == contentHash && it->second.sizeBytes == sizeBytes) {
                it->second.basePage = basePage;
                it->second.pageCount = pageCount;
                it->second.epochs = epochSnap;
                it->second.stride = stride;
                it->second.maxIndex = maxIndex;
                ++it->second.seenMatches;
                if (it->second.seenMatches < 4u) return 0;
                it->second.transient = false;
                it->second.dirtyMisses = 0u;
                if (it->second.gpuVa != 0) {
                    return it->second.gpuVa;
                }
            } else {
                it->second.contentHash = contentHash;
                it->second.sizeBytes = sizeBytes;
                it->second.stride = stride;
                it->second.basePage = basePage;
                it->second.pageCount = pageCount;
                it->second.epochs = epochSnap;
                it->second.maxIndex = maxIndex;
                it->second.seenMatches = 1u;
                return 0;
            }
        } else if (it->second.contentHash == contentHash && it->second.sizeBytes == sizeBytes) {
            it->second.basePage = basePage;
            it->second.pageCount = pageCount;
            it->second.epochs = epochSnap;
            it->second.stride = stride;
            it->second.maxIndex = maxIndex;
            it->second.dirtyMisses = 0u;
            ++it->second.seenMatches;
            if (it->second.gpuVa != 0) {
                return it->second.gpuVa;
            }

        } else {
            const bool hadResident = it->second.gpuVa != 0;
            it->second.gpuVa = 0;
            ++it->second.dirtyMisses;
            it->second.contentHash = contentHash;
            it->second.sizeBytes = sizeBytes;
            it->second.stride = stride;
            it->second.basePage = basePage;
            it->second.pageCount = pageCount;
            it->second.epochs = epochSnap;
            it->second.maxIndex = maxIndex;
            it->second.seenMatches = 1u;
            if (it->second.dirtyMisses >= 4u && it->second.cleanHits == 0u) {
                it->second.transient = true;
                it->second.seenMatches = 0u;
            }
            lk.unlock();
            if (hadResident) {
                backend.ReleasePersistentGeo(key);
                static StatCtr<uint32_t> s_invalidations{0};
                const uint32_t n = s_invalidations.fetch_add(1, std::memory_order_relaxed) + 1u;
                if (n <= 12u || (n % 1000u) == 0u) {
                    MCLA_LOG_INFO("RESIDENT-GEO-INVALIDATE #{} kind={} key={:016X} bytes={}",
                                  n, stride == 0u ? "index" : "vertex", key, sizeBytes);
                }
            }
            return 0;
        }
    }
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
    std::vector<uint64_t> evictedKeys;
    const bool uploaded = backend.UploadPersistentGeo(key, contentHash, data, sizeBytes,
                                                      targetState, gpuVa, &evictedKeys);
    std::unique_lock<std::shared_mutex> lk(s_r1GeoMutex);
    for (uint64_t ek : evictedKeys) {
        s_r1GeoTracker.erase(ek);
    }
    if (!uploaded || gpuVa == 0) return 0;
    R1GeoTrackEnt& ent = s_r1GeoTracker[key];
    ent.basePage = basePage;
    ent.pageCount = pageCount;
    ent.epochs = epochSnap;
    ent.contentHash = contentHash;
    ent.sizeBytes = sizeBytes;
    ent.stride = stride;
    ent.maxIndex = maxIndex;
    ent.transient = false;
    ent.dirtyMisses = 0u;
    ent.gpuVa = gpuVa;
    return gpuVa;
}

struct ClearShaderCacheEnt {
    std::vector<uint32_t> vsW;
    std::vector<uint32_t> psW;
    uint32_t psPresent = 0;
    uint64_t vsHash = 0;
    uint64_t psHash = 0;
    mcla::renderer::ClearShaderClassification cls{};
    std::vector<mcla::renderer::VertexInputRef> vsRefs;
};
std::shared_mutex s_clearPlanMutex;
std::unordered_map<uint64_t, std::shared_ptr<const ClearShaderCacheEnt>> s_clearPlanCache;

inline float ReadBeFloatConst(const uint8_t* bank, uint32_t reg, uint32_t comp) {
    if (!bank || reg >= 256u || comp >= 4u) return 0.0f;
    const uint8_t* p = bank + static_cast<size_t>(reg) * 16u + static_cast<size_t>(comp) * 4u;
    const uint32_t u = (static_cast<uint32_t>(p[0]) << 24) |
                       (static_cast<uint32_t>(p[1]) << 16) |
                       (static_cast<uint32_t>(p[2]) << 8) |
                       static_cast<uint32_t>(p[3]);
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

inline bool FindClearAttrOffsetBytes(const std::vector<mcla::renderer::VertexInputRef>& vsRefs,
                                     const mcla::native::DrawCapturedCommand& dc,
                                     uint8_t usage, uint8_t usageIndex,
                                     uint32_t& outOffsetBytes, uint32_t& outDxgi) {
    if (vsRefs.empty()) {
        if (usage == 0u && usageIndex == 0u && dc.vbElementCount > 0u) {
            outOffsetBytes = dc.vbElements[0].offsetBytes;
            outDxgi = dc.vbElements[0].fmt.dxgi;
            return outDxgi == 2u || outDxgi == 6u || outDxgi == 16u || outDxgi == 41u;
        }
        return false;
    }
    for (const auto& r : vsRefs) {
        if (r.usage == usage && r.usageIndex == usageIndex) {
            const uint32_t wantVf = r.vertexFormat & 0x3Fu;
            for (uint32_t ae = 0u; ae < dc.vbElementCount && ae < mcla::native::kCpVertexElementMax; ++ae) {
                const auto& el = dc.vbElements[ae];
                if ((el.fmt.xenos & 0x3Fu) == wantVf) {
                    outOffsetBytes = (r.offset >= 0) ? (static_cast<uint32_t>(r.offset) * 4u) : el.offsetBytes;
                    outDxgi = el.fmt.dxgi;
                    return outDxgi == 2u || outDxgi == 6u || outDxgi == 16u || outDxgi == 41u;
                }
            }
        }
    }
    return false;
}

inline uint32_t DxgiFloatCompCount(uint32_t dxgi) {
    switch (dxgi) {
    case 2u:  return 4u;
    case 6u:  return 3u;
    case 16u: return 2u;
    case 41u: return 1u;
    default:  return 0u;
    }
}

inline bool EvalClearChannel(const mcla::renderer::ClearChannelExpr& expr,
                             const uint8_t* vsBank, const uint8_t* psBank,
                             const uint8_t* vbBytes, uint32_t vbBytesSize,
                             uint32_t vbStride, uint32_t vertCount,
                             const std::vector<mcla::renderer::VertexInputRef>& vsRefs,
                             const mcla::native::DrawCapturedCommand& dc,
                             float& outVal) {
    using mcla::renderer::ClearChannelSource;
    float v = 0.0f;
    switch (expr.source) {
    case ClearChannelSource::Literal:
        v = expr.literal;
        break;
    case ClearChannelSource::PsConstant:
        v = ReadBeFloatConst(psBank, expr.constReg, expr.constComp) * expr.scale + expr.bias;
        break;
    case ClearChannelSource::VsConstant:
        v = ReadBeFloatConst(vsBank, expr.constReg, expr.constComp) * expr.scale + expr.bias;
        break;
    case ClearChannelSource::VertexAttr: {
        uint32_t offB = 0, dxgi = 0;
        if (!FindClearAttrOffsetBytes(vsRefs, dc, expr.attrUsage, expr.attrUsageIndex, offB, dxgi)) {
            return false;
        }
        const uint32_t comps = DxgiFloatCompCount(dxgi);
        if (expr.attrComp >= comps || offB + static_cast<uint32_t>(expr.attrComp + 1u) * 4u > vbStride) {
            return false;
        }
        float first = 0.0f;
        for (uint32_t vi = 0u; vi < vertCount; ++vi) {
            const size_t byteOff = static_cast<size_t>(vi) * vbStride + offB + static_cast<size_t>(expr.attrComp) * 4u;
            if (byteOff + 4u > vbBytesSize) return false;
            float cur = 0.0f;
            std::memcpy(&cur, vbBytes + byteOff, 4u);
            if (!std::isfinite(cur)) return false;
            if (vi == 0u) first = cur;
            else if (std::fabs(cur - first) > 1e-5f) return false;
        }
        v = first * expr.scale + expr.bias;
        break;
    }
    default:
        return false;
    }
    if (!std::isfinite(v)) return false;
    if (expr.saturate) v = std::clamp(v, 0.0f, 1.0f);
    outVal = v;
    return true;
}
}

RenderThread g_renderThread;
CommandQueue g_commandQueue;

struct RenderThread::TwoStageRing {
    static constexpr uint64_t kSlots = 256;
    enum Kind : uint8_t { kStop, kSkip, kDraw, kCmd };
    struct Slot {
        RenderCommand* cmd = nullptr;
        Kind kind = kStop;
        std::atomic<uint32_t> ready{0};
        D3D12Backend::PreparedDraw prep;
        DrawStage1Meta meta;
    };
    std::unique_ptr<Slot[]> slots{new Slot[kSlots]};
    struct alignas(64) Seq {
        std::atomic<uint64_t> v{0};
        std::atomic<bool> sleeping{false};
    };
    Seq head;
    Seq tail;
    alignas(64) std::atomic<bool> readyWaiter{false};

    static bool EarlyPublish() {
        static const bool on = [] { const char* e = std::getenv("MCLA_NO_PREP_EARLY_PUBLISH"); return !(e && e[0] == '1'); }();
        return on;
    }
    void MarkReady(Slot& s) {
        s.ready.store(1u, std::memory_order_seq_cst);
        if (readyWaiter.load(std::memory_order_seq_cst)) s.ready.notify_all();
    }
    void WaitReady(Slot& s) {
        for (int i = 0; i < 2048; ++i) {
            if (s.ready.load(std::memory_order_acquire) != 0u) return;
            _mm_pause();
        }
        for (;;) {
            readyWaiter.store(true, std::memory_order_seq_cst);
            if (s.ready.load(std::memory_order_seq_cst) != 0u) break;
            s.ready.wait(0u, std::memory_order_acquire);
        }
        readyWaiter.store(false, std::memory_order_relaxed);
    }

    static void WaitAtLeast(Seq& s, uint64_t want) {
        for (int i = 0; i < 512; ++i) {
            if (s.v.load(std::memory_order_acquire) >= want) return;
            _mm_pause();
        }
        for (;;) {
            s.sleeping.store(true, std::memory_order_seq_cst);
            const uint64_t cur = s.v.load(std::memory_order_seq_cst);
            if (cur >= want) break;
            s.v.wait(cur, std::memory_order_acquire);
        }
        s.sleeping.store(false, std::memory_order_relaxed);
    }
    static void Publish(Seq& s, uint64_t val) {
        s.v.store(val, std::memory_order_seq_cst);
        if (s.sleeping.load(std::memory_order_seq_cst)) s.v.notify_one();
    }
};

RenderThread::RenderThread() : running_(false), shouldStop_(false) {}

RenderThread::~RenderThread() {
    stop();
}

static void StopStreamTexLookaheadWorkers();

void RenderThread::SetWindowParams(void* hwnd, uint32_t width, uint32_t height) {
    pendingHwnd_ = hwnd;
    pendingWidth_ = width;
    pendingHeight_ = height;
}

void RenderThread::start() {
    if (running_) return;

    running_ = true;
    shouldStop_ = false;
    MCLA_LOG_INFO("RenderThread: started");
    thread_ = std::thread(&RenderThread::threadMain, this);
}

void RenderThread::stop() {
    if (!running_) return;

    shouldStop_ = true;
    g_commandQueue.shutdown();

    if (heartbeat_.joinable()) {
        heartbeat_.join();
    }
    if (thread_.joinable()) {
        thread_.join();
    }

    StopStreamTexLookaheadWorkers();

    if (d3d12Initialized_) {
        backend_.GetPipelineCache().StopWorker();
        backend_.Shutdown();
        d3d12Initialized_ = false;
    }

    running_ = false;
    MCLA_LOG_INFO("RenderThread: stopped");
}

bool RenderThread::AdmitCommand(const RenderCommand& cmd) {

    const size_t qDepth = g_commandQueue.size();

    {
        const ShedCounters shed = g_commandQueue.Shed();
        const uint64_t shedTotal = shed.depth();
        static uint64_t lastShedTotal = 0;
        if (shedTotal != lastShedTotal) {
            lastShedTotal = shedTotal;
            static std::atomic<uint64_t> shedLines{0};
            const uint64_t n = shedLines.fetch_add(1) + 1;
            if (n <= 3 || (n % 200) == 0)
                MCLA_LOG_WARN("QUEUE-SHED total={} refused={} evictSheddable={} "
                              "evictDurable={} consumerDrop={} depth={}",
                              shedTotal, shed.refusedSheddable,
                              shed.evictedSheddable, shed.evictedDurable,
                              shed.consumerDropped, qDepth);
        }
    }

    if (qDepth >= kQueueDepthDrop) {

        if (IsSheddable(cmd)) {
            static std::atomic<uint32_t> dropCount{0};
            const uint32_t n = dropCount.fetch_add(1) + 1;
            if (n <= 5 || (n % 100) == 0)
                MCLA_LOG_WARN("RenderThread: DROPPED cmd type={} queueDepth={} (total dropped={})",
                              static_cast<int>(cmd.type), qDepth, n);

            g_commandQueue.NoteConsumerDrop();
            return false;
        }
    } else if (qDepth >= kQueueDepthWarning) {
        static std::atomic<uint32_t> warnCount{0};
        const uint32_t n = warnCount.fetch_add(1) + 1;
        if (n <= 5 || (n % 100) == 0)
            MCLA_LOG_WARN("RenderThread: queue depth {} (warning threshold={})",
                          qDepth, kQueueDepthWarning);
    }
    return true;
}

void RenderThread::threadMain() {
    t_isRenderThread = true;
    mcla::diag::NameThisThread("render"); mcla::diag::StartDiagThreads();
    MCLA_LOG_INFO("RenderThread: entering command loop");

    std::atomic<bool> samplerStop{false};
    std::thread samplerThread;
    if (const char* e = std::getenv("MCLA_TEMP_SAMPLER"); e && e[0] == '1') {
        HANDLE h = thread_.native_handle();
        samplerThread = std::thread([h, &samplerStop] {
            const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            std::unordered_map<uint64_t, uint32_t> hist; std::mutex modMu; std::unordered_map<uint32_t, std::string> modNames;
            uint32_t total = 0;
            auto last = std::chrono::steady_clock::now();
            while (!samplerStop.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_for(std::chrono::microseconds(900));
                if (SuspendThread(h) == static_cast<DWORD>(-1)) continue;
                CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(h, &ctx)) {
                    HMODULE hm = nullptr; uint64_t key = static_cast<uint64_t>(ctx.Rip) - base;
                    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(ctx.Rip), &hm) && reinterpret_cast<uintptr_t>(hm) != base) {
                        wchar_t nm[MAX_PATH] = {}; GetModuleFileNameW(hm, nm, MAX_PATH);
                        std::wstring w(nm); const size_t sl = w.find_last_of(L"\\");
                        uint32_t hsh = 0; for (wchar_t c : w.substr(sl == std::wstring::npos ? 0 : sl + 1)) hsh = hsh * 131u + static_cast<uint32_t>(c);
                        { std::lock_guard<std::mutex> lk(modMu); modNames[hsh] = std::string(w.begin() + (sl == std::wstring::npos ? 0 : sl + 1), w.end()); }
                        key = (0xF0000000ull << 32) | (static_cast<uint64_t>(hsh) << 24 >> 0 & 0x0FFFFFFFFF000000ull) | ((ctx.Rip - reinterpret_cast<uintptr_t>(hm)) & 0xFFFFFF);
                    }
                    if ((key >> 60) == 0xF) {
                        uint64_t stk[400]; SIZE_T got = 0;
                        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(ctx.Rsp), stk, sizeof stk, &got);
                        const uint64_t imgEnd = base + 0x3B15000ull;
                        for (size_t k = 0; k < got / 8; ++k) {
                            if (stk[k] > base && stk[k] < imgEnd) { ++hist[(0xEull << 60) | (stk[k] - base)]; break; }
                        }
                    }
                    if ((key >> 60) == 0) {
                        uint64_t stk6[6] = {}; uint64_t top = 0; SIZE_T got2 = 0;
                        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(ctx.Rsp), stk6, sizeof stk6, &got2);
                        const uintptr_t imgEnd2 = base + 0x3B15000ull;
                        for (size_t k = 0; k < got2 / 8; ++k) if (stk6[k] > base && stk6[k] < imgEnd2) { top = stk6[k]; break; }
                        if (top != 0) ++hist[(0xDull << 60) | ((key & 0x0FFFFFFFull) << 28) | ((top - base) & 0x0FFFFFFFull)];
                    }
                    ++hist[key]; ++total; }
                ResumeThread(h);
                const auto now = std::chrono::steady_clock::now();
                if (now - last > std::chrono::seconds(10)) {
                    last = now;
                    std::vector<std::pair<uint32_t, uint64_t>> v;
                    for (auto& kv : hist) v.emplace_back(kv.second, kv.first);
                    std::sort(v.begin(), v.end(), std::greater<>());
                    MCLA_LOG_ERROR("TEMP-SAMPLER total={} distinct={}", total, hist.size());
                    for (size_t i = 0; i < v.size() && i < 1600; ++i)
                        { if ((v[i].second >> 60) == 0xF) { const uint32_t hsh = static_cast<uint32_t>((v[i].second >> 24) & 0xFFFFFFFFull); const auto it = modNames.find(hsh);
                            MCLA_LOG_ERROR("TEMP-SAMPLER-MOD {} {:X} {}", it != modNames.end() ? it->second : std::string("?"), v[i].second & 0xFFFFFF, v[i].first); }
                          else if ((v[i].second >> 60) == 0xD) MCLA_LOG_ERROR("TEMP-SAMPLER-PAIR {:X} {:X} {}", (v[i].second >> 28) & 0x0FFFFFFFull, v[i].second & 0x0FFFFFFFull, v[i].first);
                          else if ((v[i].second >> 60) == 0xE) MCLA_LOG_ERROR("TEMP-SAMPLER-CALLER {:X} {}", v[i].second & 0x0FFFFFFFFFFFFFFFull, v[i].first);
                          else MCLA_LOG_ERROR("TEMP-SAMPLER-RVA {:X} {}", v[i].second, v[i].first); }
                    hist.clear(); total = 0;
                }
            }
        });
    }

    if (pendingHwnd_ && !d3d12Initialized_) {
        if (backend_.Initialize(static_cast<HWND>(pendingHwnd_), pendingWidth_, pendingHeight_)) {
            d3d12Initialized_ = true;
            MCLA_LOG_INFO("RenderThread: D3D12 initialized on thread start ({}x{})",
                          pendingWidth_, pendingHeight_);

            backend_.SetBatchDrawFrames(true);

            backend_.GetPipelineCache().StartWorker(
                backend_.GetDevice(), backend_.GetRootSignature());
            MCLA_LOG_INFO("RenderThread: PipelineCache worker started");
            if (!burstScratch_) {
                burstScratch_ = std::make_unique<BurstScratch>();
            }

            if (backend_.BeginFrame()) {
                backend_.ClearAndPresent(0.0f, 0.0f, 0.0f, 1.0f);
                backend_.AbandonFrame("startup-clear");
                MCLA_LOG_INFO("RenderThread: initial clear+present (pure black)");
            }

            heartbeat_ = std::thread([this]() {  mcla::diag::NameThisThread("render-heartbeat");
                const auto kInterval = std::chrono::milliseconds(kHeartbeatIntervalMs);
                const int64_t kSuppressNs =
                    static_cast<int64_t>(kHeartbeatGuestSuppressMs) * 1000000;
                uint32_t ticks = 0, skipped = 0;
                while (!shouldStop_) {
                    std::this_thread::sleep_for(kInterval);
                    if (shouldStop_ || !d3d12Initialized_) continue;

                    ticks++;
                    const int64_t now = NowNs();
                    const int64_t lastGuest =
                        g_lastGuestPresentNs.load(std::memory_order_relaxed);

                    const int64_t lastDraw =
                        g_consumerDrawNs.load(std::memory_order_relaxed);
                    const bool guestFresh =
                        (lastGuest != 0 && (now - lastGuest) < kSuppressNs) ||
                        (mcla::gnh::GetMode() == mcla::gnh::Mode::kNative &&
                         lastDraw != 0 && (now - lastDraw) < kSuppressNs);
                    const size_t depth = g_commandQueue.size();
                    if (guestFresh || depth >= kQueueDepthWarning) {
                        skipped++;
                        if (skipped <= 3 || (skipped % 200) == 0)
                            MCLA_LOG_INFO("RenderThread: HB skip #{} of {} ticks "
                                          "guestFresh={} depth={}",
                                          skipped, ticks,
                                          static_cast<int>(guestFresh), depth);

                        {
                            static uint64_t s_lastWatchSeq = 0;
                            static int64_t s_lastWatchNs = 0;
                            static uint32_t s_stallRows = 0;
                            const uint32_t cseq =
                                g_consumerDrawSeq.load(std::memory_order_relaxed);
                            const int64_t clast =
                                g_consumerDrawNs.load(std::memory_order_relaxed);
                            const int64_t ageMs =
                                (clast != 0) ? (NowNs() - clast) / 1000000 : -1;
                            if (cseq != 0 && (cseq != s_lastWatchSeq || clast != s_lastWatchNs)) {
                                s_lastWatchSeq = cseq;
                                s_lastWatchNs = clast;
                                s_stallRows = 0;
                            } else if (depth > 0 && ageMs > 10000) {
                                if (s_stallRows < 6 || (s_stallRows % 50) == 0) {
                                    MCLA_LOG_WARN("STALL-WATCH consumerSeq={} "
                                                  "ageMs={} queueDepth={} "
                                                  "stage={} -- consumer has not "
                                                  "advanced while work is pending",
                                                  cseq,
                                                  static_cast<long long>(ageMs),
                                                  depth,
                                                  g_consumerStage.load(
                                                      std::memory_order_relaxed));
                                }
                                ++s_stallRows;
                            }
                        }
                        continue;
                    }

                    RenderCommand cmd;
                    cmd.type = RenderCommand::PRESENT;
                    auto& p = cmd.data.emplace<PresentCommand>();
                    p.frameNumber = 0;
                    p.obj = 0;
                    p.swapInfo = 0;
                    p.surfaceVA = 0;
                    g_commandQueue.push(std::move(cmd));
                }
            });
        } else {
            MCLA_LOG_ERROR("RenderThread: D3D12 initialization failed on thread start");
        }
    }

    static const bool s_twoStage = [] {

        const char* off = std::getenv("MCLA_NO_RENDER_2STAGE");
        const char* e = std::getenv("MCLA_RENDER_2STAGE");
        const bool want = !(off && off[0] == '1') && !(e && e[0] == '0');
        return want && CommandQueue::PeekSupported();
    }();
    if (s_twoStage && !shouldStop_) RunTwoStage();
    while (!s_twoStage && !shouldStop_) {
        STALL_STAGE("idle-wait");
        static const bool s_fpsOn = [] { const char* e = std::getenv("MCLA_TEMP_FPS"); return e && e[0] == '1'; }();
        static int64_t s_fpsT0 = 0, s_fpsIdle = 0, s_fpsPop0 = 0; static uint64_t s_fpsF0 = 0, s_fpsD0 = 0;
        if (s_fpsOn) s_fpsPop0 = NowNs();
        RenderCommand* const cmdp = g_commandQueue.pop_ref();
        if (!cmdp) {
            break;
        }
        STALL_STAGE("stage2");
        struct PopDone { bool on = true; void release() { if (on) { on = false; g_commandQueue.pop_done(); } } ~PopDone() { release(); } } popDone;
        RenderCommand& cmd = *cmdp;
        if (s_fpsOn) {
            const int64_t now = NowNs(); s_fpsIdle += now - s_fpsPop0;
            if (s_fpsT0 == 0) s_fpsT0 = now;
            if (now - s_fpsT0 >= 2000000000LL) {
                const double dt = static_cast<double>(now - s_fpsT0) * 1e-9;
                const uint64_t pf = backend_.PresentedFrames(), dr = backend_.Stats().drawsIssued;
                MCLA_LOG_ERROR("TEMP-FPS fps={:.1f} draws/s={:.0f} renderIdle={:.0f}% qDepth={}", static_cast<double>(pf - s_fpsF0) / dt,
                               static_cast<double>(dr - s_fpsD0) / dt, 100.0 * static_cast<double>(s_fpsIdle) / static_cast<double>(now - s_fpsT0), g_commandQueue.size());
                s_fpsT0 = now; s_fpsIdle = 0; s_fpsF0 = pf; s_fpsD0 = dr;
            }
        }

        if (!AdmitCommand(cmd)) continue;

        static const bool s_mtPrepOptIn = [] {
            const char* e = std::getenv("MCLA_MT_PREP");
            const char* off = std::getenv("MCLA_NO_MT_PREP");
            return e && e[0] == '1' && !(off && off[0] == '1');
        }();
        if (s_mtPrepOptIn && d3d12Initialized_ && cmd.type == RenderCommand::DRAW_CAPTURED &&
            backend_.MtRecorderCount() > 1u) {
            if (!burstScratch_) {
                burstScratch_ = std::make_unique<BurstScratch>();
            }
            burstScratch_->cmds.clear();
            burstScratch_->cmds.push_back(std::move(cmd));
            popDone.release();
            g_commandQueue.pop_draw_burst(burstScratch_->cmds, 256);
            ExecuteDrawBurst(burstScratch_->cmds);
            continue;
        }

        if (cmd.type != RenderCommand::DRAW_CAPTURED) {
            STALL_STAGE("other-cmd");

            static const bool s_cmdCount = [] { const char* e = std::getenv("MCLA_CMDCOUNT"); return e && e[0] == '1'; }();
            if (s_cmdCount) {
                static std::atomic<uint64_t> cc[16] = {};
                const uint64_t n = cc[cmd.type & 15u].fetch_add(1) + 1;
                if (n == 1 || (n % 1000) == 0)
                    MCLA_LOG_WARN("CMDCOUNT type={} n={}", unsigned(cmd.type), n);
            }
        }
        if (g_tempPerfStages && cmd.type != RenderCommand::DRAW_CAPTURED) {

            const unsigned ty = unsigned(cmd.type) & 15u;
            const int64_t t0 = PerfNowNs();
            processCommand(cmd);
            s_perfOcNs[ty].fetch_add(PerfNowNs() - t0, std::memory_order_relaxed);
            s_perfOcN[ty].fetch_add(1, std::memory_order_relaxed);
        } else {
            processCommand(cmd);
        }
    }

    samplerStop = true;
    if (samplerThread.joinable()) samplerThread.join();
    burstScratch_.reset();

    if (d3d12Initialized_) {
        backend_.WaitForGpu();
    }

    MCLA_LOG_INFO("RenderThread: exiting command loop");
}

static std::atomic<uint32_t> s_psoCacheHits{0};
static std::atomic<uint32_t> s_psoCacheMisses{0};
static StatCtr<uint32_t> s_psoTranslateFailures{0};

static inline uint64_t HashBlock8(uint64_t seed, const uint8_t* d, size_t n) {
    constexpr uint64_t P = 0x100000001b3ull;
    uint64_t h[8];
    for (uint32_t k = 0; k < 8; ++k) h[k] = seed + 0x9E3779B97F4A7C15ull * (k + 1);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint64_t w[8];
        std::memcpy(w, d + i, 64);
        for (uint32_t k = 0; k < 8; ++k) { h[k] = (h[k] ^ w[k]) * P; h[k] ^= h[k] >> 29; }
    }
    uint64_t r = seed ^ static_cast<uint64_t>(n);
    for (uint32_t k = 0; k < 8; ++k) { r = (r ^ h[k]) * P; r ^= r >> 29; }
    for (; i + 8 <= n; i += 8) { uint64_t w; std::memcpy(&w, d + i, 8); r = (r ^ w) * P; r ^= r >> 29; }
    for (; i < n; ++i) r = (r ^ d[i]) * P;
    return r;
}

static bool OpaqueAlpha1On() { static const bool on = [] { const char* e = std::getenv("MCLA_NO_OPAQUE_ALPHA1"); return !(e && e[0] == '1'); }(); return on; }

static const bool s_charBlend = [] { const char* e = std::getenv("MCLA_CHARBLEND"); return e && e[0] == '1'; }();

static const bool s_charProbe = [] { const char* e = std::getenv("MCLA_CHARPROBE"); return e && e[0] == '1'; }();
static bool CharProbeSkinned(const std::string& hlsl) {
    int n = 0;
    n += hlsl.find(".xxxx, c") != std::string::npos ? 1 : 0;
    n += hlsl.find(".yyyy, c") != std::string::npos ? 1 : 0;
    n += hlsl.find(".zzzz, c") != std::string::npos ? 1 : 0;
    n += hlsl.find(".wwww, c") != std::string::npos ? 1 : 0;
    return n >= 3;
}
static bool HashGuestRangeSeh(uint64_t seed, const uint8_t* p, size_t n, uint64_t* out) {
    __try { *out = HashBlock8(seed, p, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct StreamTexLookaheadId {
    uint8_t ukey[32] = {};
    uint32_t poolVa = 0;
    uint32_t mipVa = 0;
    uint32_t tiledSize = 0;
    uint32_t storedPitch = 0;
    uint32_t storedRows = 0;
    uint32_t inputPitch = 0;
    uint32_t inputHeight = 0;
    uint32_t blocksX = 0;
    uint32_t blocksY = 0;
    uint32_t bpb = 0;
    uint32_t xenosFormat = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitchTexels = 0;
    uint32_t endianness = 0;
    uint32_t depthOrArraySize = 0;
    uint32_t depth = 0;
    uint32_t mipMinLevel = 0;
    uint32_t mipMaxLevel = 0;
    uint32_t baseAddress = 0;
    uint32_t mipAddress = 0;
    uint32_t descriptorIndex = 0;
    uint32_t dimension = 0;
    uint32_t planMode = 0;
    uint32_t planBlockWidth = 0;
    uint32_t planBlockHeight = 0;
    uint32_t planTexelBytes = 0;
    uint32_t planBlockBytes = 0;
    uint32_t planPackedOffsetX = 0;
    uint32_t planPackedOffsetY = 0;
    uint32_t planBlocksX = 0;
    uint32_t planBlocksY = 0;
    uint32_t planArraySize = 0;
    uint32_t planMipCount = 0;
    uint32_t planLinearBytes = 0;
    uint8_t tiled = 0;
    uint8_t packedMips = 0;
    uint8_t stacked = 0;
    uint8_t hasBase = 0;
    uint8_t planBlockCompressed = 0;
    uint8_t planNeedsByteSwap = 0;
    uint8_t planResolvable = 0;
    uint8_t reserved = 0;

    bool SameAs(const StreamTexLookaheadId& o) const {
        return std::memcmp(ukey, o.ukey, 32) == 0 &&
               poolVa == o.poolVa && mipVa == o.mipVa && tiledSize == o.tiledSize &&
               storedPitch == o.storedPitch && storedRows == o.storedRows &&
               inputPitch == o.inputPitch && inputHeight == o.inputHeight &&
               blocksX == o.blocksX && blocksY == o.blocksY && bpb == o.bpb &&
               xenosFormat == o.xenosFormat && width == o.width && height == o.height &&
               pitchTexels == o.pitchTexels && endianness == o.endianness &&
               depthOrArraySize == o.depthOrArraySize && depth == o.depth &&
               mipMinLevel == o.mipMinLevel && mipMaxLevel == o.mipMaxLevel &&
               baseAddress == o.baseAddress && mipAddress == o.mipAddress &&
               descriptorIndex == o.descriptorIndex && dimension == o.dimension &&
               planMode == o.planMode && planBlockWidth == o.planBlockWidth &&
               planBlockHeight == o.planBlockHeight && planTexelBytes == o.planTexelBytes &&
               planBlockBytes == o.planBlockBytes &&
               planPackedOffsetX == o.planPackedOffsetX &&
               planPackedOffsetY == o.planPackedOffsetY &&
               planBlocksX == o.planBlocksX && planBlocksY == o.planBlocksY &&
               planArraySize == o.planArraySize && planMipCount == o.planMipCount &&
               planLinearBytes == o.planLinearBytes &&
               tiled == o.tiled && packedMips == o.packedMips && stacked == o.stacked &&
               hasBase == o.hasBase && planBlockCompressed == o.planBlockCompressed &&
               planNeedsByteSwap == o.planNeedsByteSwap &&
               planResolvable == o.planResolvable;
    }
};

static uint64_t StreamTexLookaheadKeyHash(const uint8_t* k) {
    uint64_t w[4];
    std::memcpy(w, k, 32);
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t x : w) {
        h = (h ^ x) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

static bool StreamTexLookaheadDecode(const StreamTexLookaheadId& id, const uint8_t* tiled,
                                     size_t tiledBytes, std::vector<uint8_t>* lin,
                                     uint64_t* outSourceHash, uint64_t* outLinearHash) {
    if (!tiled || !lin || tiledBytes < id.tiledSize || id.tiledSize == 0u) return false;
    if (id.planLinearBytes == 0u) return false;
    lin->assign(id.planLinearBytes, 0u);
    TextureUntileInfo info{};
    info.format = GetTextureFormatInfo(id.xenosFormat);
    if (!info.format) return false;
    info.offsetX = id.planPackedOffsetX;
    info.offsetY = id.planPackedOffsetY;
    info.width = id.planBlocksX;
    info.height = id.planBlocksY;
    info.inputPitch = id.inputPitch;
    info.inputHeight = id.inputHeight;
    info.outputPitch = id.planBlocksX;
    info.srcBytes = id.tiledSize;
    info.dstBytes = id.planLinearBytes;
    info.compactOutput = true;
    TextureUntileRefusal refusal = TextureUntileRefusal::None;
    UntileTexture2D(tiled, lin->data(), info, &refusal);
    if (refusal != TextureUntileRefusal::None) return false;
    if (!ConvertTextureEndianness(id.endianness, lin->data(), id.planLinearBytes,
                                  id.planTexelBytes)) {
        return false;
    }
    if (outSourceHash)
        *outSourceHash = HashBlock8(0xcbf29ce484222325ull, tiled, id.tiledSize);
    if (outLinearHash)
        *outLinearHash = HashBlock8(0xcbf29ce484222325ull, lin->data(), lin->size());
    return true;
}

struct StreamTexLookaheadJob {
    enum : uint32_t { kQueued = 0, kRunning = 1, kDone = 2, kCancelled = 3, kFailed = 4 };
    std::atomic<uint32_t> state{kQueued};
    StreamTexLookaheadId id;
    std::vector<uint8_t> snap;
    std::shared_ptr<std::vector<uint8_t>> lin;
    std::vector<uint32_t> pageEpochs;
    uint64_t sourceHash = 0;
    uint64_t linearHash = 0;
    uint64_t heldBytes = 0;
    uint64_t gen = 0;
    uint64_t offerSeq = 0;
    int64_t offerFrame = 0;
    uint64_t runNs = 0;
    uint32_t basePage = 0;
    uint32_t pageCount = 0;
    bool wwSnapshot = false;
    bool untileRefused = false;
};

class StreamTexLookaheadPool {
public:
    enum : uint32_t { kNone = 0, kReady = 1, kLate = 2, kRejected = 3 };
    struct TakeResult {
        std::shared_ptr<std::vector<uint8_t>> lin;
        uint64_t linearHash = 0;
        uint64_t sourceHash = 0;
        uint32_t state = kNone;
        const char* why = "none";
    };

    StreamTexLookaheadPool() {
        on_ = [] {
            const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD");
            return e && e[0] == '1';
        }();
        maxJobs_ = [] {
            const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD_MAX_JOBS");
            const unsigned long v = e ? std::strtoul(e, nullptr, 10) : 0ul;
            if (v == 0ul) return 24u;
            return static_cast<uint32_t>(v > 64ul ? 64ul : v);
        }();
        maxBytes_ = [] {
            const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD_MAX_BYTES");
            const unsigned long long v = e ? std::strtoull(e, nullptr, 10) : 0ull;
            return v ? v : (96ull << 20);
        }();
        maxJobBytes_ = [] {
            const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD_MAX_JOB_BYTES");
            const unsigned long long v = e ? std::strtoull(e, nullptr, 10) : 0ull;
            return v ? v : (24ull << 20);
        }();
        threadCount_ = [] {
            const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD_THREADS");
            const unsigned long v = e ? std::strtoul(e, nullptr, 10) : 0ul;
            if (v == 0ul) return 2u;
            return static_cast<uint32_t>(v > 4ul ? 4ul : v);
        }();
        sampleLimit_ = [] {
            const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD_SAMPLE");
            const unsigned long v = e ? std::strtoul(e, nullptr, 10) : 0ul;
            return static_cast<uint32_t>(v ? (v > 256ul ? 256ul : v) : 0ul);
        }();
    }

    ~StreamTexLookaheadPool() { Stop(false); }

    bool On() const { return on_; }
    uint32_t SampleLimit() const { return sampleLimit_; }
    uint64_t Generation() const { return gen_.load(std::memory_order_acquire); }

    bool Fits(uint64_t bytes) {
        if (!on_) return false;
        if (bytes == 0ull || bytes > maxJobBytes_) {
            refusedSize_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (jobs_.size() >= maxJobs_ || heldBytes_ + runningBytes_ + bytes > maxBytes_) {
            refusedBudget_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    bool Submit(const std::shared_ptr<StreamTexLookaheadJob>& job) {
        if (!on_ || !job) return false;
        EnsureStarted();
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_ || workers_.empty()) {
                refusedNoWorker_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            for (const auto& j : jobs_) {
                if (j->gen == gen_.load(std::memory_order_relaxed) &&
                    std::memcmp(j->id.ukey, job->id.ukey, 32) == 0) {
                    refusedDup_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
            }
            if (jobs_.size() >= maxJobs_ || heldBytes_ + runningBytes_ + job->heldBytes > maxBytes_) {
                refusedBudget_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            job->gen = gen_.load(std::memory_order_relaxed);
            jobs_.push_back(job);
            queue_.push_back(job);
            heldBytes_ += job->heldBytes;
            const uint64_t peak = peakHeldBytes_.load(std::memory_order_relaxed);
            if (heldBytes_ > peak) peakHeldBytes_.store(heldBytes_, std::memory_order_relaxed);
            bytesOffered_.fetch_add(job->heldBytes, std::memory_order_relaxed);
        }
        cv_.notify_one();
        const uint64_t n = offered_.fetch_add(1, std::memory_order_relaxed) + 1ull;
        if ((n % 128ull) == 0ull) MaybeLogCensus(false);
        return true;
    }

    TakeResult Take(const StreamTexLookaheadId& id, uint64_t liveSourceHash, bool wwNow) {
        TakeResult r;
        std::shared_ptr<StreamTexLookaheadJob> taken;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t g = gen_.load(std::memory_order_relaxed);
            size_t match = jobs_.size();
            for (size_t i = 0; i < jobs_.size(); ++i) {
                if (jobs_[i]->gen == g &&
                    std::memcmp(jobs_[i]->id.ukey, id.ukey, 32) == 0) {
                    match = i;
                    break;
                }
            }
            if (match == jobs_.size()) {
                r.why = "absent";
                return r;
            }
            const std::shared_ptr<StreamTexLookaheadJob> job = jobs_[match];
            const uint32_t st = job->state.load(std::memory_order_acquire);
            if (st == StreamTexLookaheadJob::kQueued || st == StreamTexLookaheadJob::kRunning) {
                late_.fetch_add(1, std::memory_order_relaxed);
                r.state = kLate;
                r.why = "pending";
                return r;
            }
            if (st != StreamTexLookaheadJob::kDone || !job->lin) {
                failed_.fetch_add(1, std::memory_order_relaxed);
                const bool untileFail = job->untileRefused;
                RemoveLocked(match);
                r.state = kRejected;
                r.why = untileFail ? "untile" : "failed";
                return r;
            }
            if (!job->id.SameAs(id)) {
                RemoveLocked(match);
                invalidId_.fetch_add(1, std::memory_order_relaxed);
                r.state = kRejected;
                r.why = "identity";
                return r;
            }
            if (job->sourceHash != liveSourceHash) {
                RemoveLocked(match);
                invalidHash_.fetch_add(1, std::memory_order_relaxed);
                r.state = kRejected;
                r.why = "hash";
                return r;
            }
            if (job->wwSnapshot && wwNow && job->pageCount > 0u &&
                !mcla::kernel::GuestPageRangeMatchesEpochs(job->basePage, job->pageCount,
                                                           job->pageEpochs.data())) {
                RemoveLocked(match);
                invalidPage_.fetch_add(1, std::memory_order_relaxed);
                r.state = kRejected;
                r.why = "pages";
                return r;
            }
            taken = job;
            RemoveLocked(match);
            ready_.fetch_add(1, std::memory_order_relaxed);
            bytesServed_.fetch_add(job->id.planLinearBytes, std::memory_order_relaxed);
            r.lin = job->lin;
            r.linearHash = job->linearHash;
            r.sourceHash = job->sourceHash;
            r.state = kReady;
            r.why = "ready";
        }
        if (taken && !SampleReady(*taken, id)) {
            r.lin.reset();
            r.state = kRejected;
            r.why = "sample";
            return r;
        }
        if (taken) NoteProduced(id.ukey);
        return r;
    }

    void EndSegment() {
        if (!on_) return;
        uint64_t retired = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            gen_.fetch_add(1, std::memory_order_acq_rel);
            retired = jobs_.size();
            queue_.clear();
            jobs_.clear();
            heldBytes_ = 0;
        }
        droppedEnd_.fetch_add(retired, std::memory_order_relaxed);
        MaybeLogCensus(false);
    }

    bool SeenPrefix(const uint8_t* prefix28) {
        if (!on_) return false;
        std::lock_guard<std::mutex> lk(mu_);
        const uint64_t g = gen_.load(std::memory_order_relaxed);
        for (const auto& j : jobs_) {
            if (j->gen == g && std::memcmp(j->id.ukey, prefix28, 28) == 0) return true;
        }
        uint8_t probe[32] = {};
        std::memcpy(probe, prefix28, 28);
        return produced_.count(StreamTexLookaheadKeyHash(probe)) != 0u;
    }

    void Stop(bool logCensus = true) {
        if (!on_) return;
        std::vector<std::thread> join;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_ && workers_.empty()) return;
            stop_ = true;
            gen_.fetch_add(1, std::memory_order_acq_rel);
            jobs_.clear();
            queue_.clear();
            heldBytes_ = 0;
            join.swap(workers_);
        }
        cv_.notify_all();
        for (auto& t : join) {
            if (t.joinable()) t.join();
        }
        runningBytes_ = 0;
        if (logCensus) MaybeLogCensus(true);
    }

    void MaybeLogCensus(bool force) {
        const uint64_t n = offered_.load(std::memory_order_relaxed);
        if (!force && n == censusLogged_.load(std::memory_order_relaxed)) return;
        censusLogged_.store(n, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(mu_);
        MCLA_LOG_INFO(
            "STREAM-TEX-LOOKAHEAD gen={} held={} peak={} jobs={} offered={} ready={} late={} "
            "failed={} invalid(id={} hash={} page={}) refused(dup={} budget={} size={} "
            "noworker={}) droppedEnd={} ran={} stale={} bytes(offered={} served={}) "
            "sample(ok={} bad={}) runUs(avg={} max={})",
            gen_.load(std::memory_order_relaxed), heldBytes_ + runningBytes_,
            peakHeldBytes_.load(std::memory_order_relaxed), jobs_.size(),
            n, ready_.load(std::memory_order_relaxed), late_.load(std::memory_order_relaxed),
            failed_.load(std::memory_order_relaxed), invalidId_.load(std::memory_order_relaxed),
            invalidHash_.load(std::memory_order_relaxed), invalidPage_.load(std::memory_order_relaxed),
            refusedDup_.load(std::memory_order_relaxed), refusedBudget_.load(std::memory_order_relaxed),
            refusedSize_.load(std::memory_order_relaxed), refusedNoWorker_.load(std::memory_order_relaxed),
            droppedEnd_.load(std::memory_order_relaxed), ran_.load(std::memory_order_relaxed),
            staleRan_.load(std::memory_order_relaxed), bytesOffered_.load(std::memory_order_relaxed),
            bytesServed_.load(std::memory_order_relaxed), sampleOk_.load(std::memory_order_relaxed),
            sampleBad_.load(std::memory_order_relaxed),
            ran_.load(std::memory_order_relaxed)
                ? ranNs_.load(std::memory_order_relaxed) /
                      (ran_.load(std::memory_order_relaxed) * 1000ull)
                : 0ull,
            maxRunNs_.load(std::memory_order_relaxed) / 1000ull);
    }

    bool SampleReady(const StreamTexLookaheadJob& job, const StreamTexLookaheadId& id) {
        if (sampleLimit_ == 0u) return true;
        const uint32_t n = sampleTaken_.fetch_add(1, std::memory_order_relaxed);
        if (n >= sampleLimit_) return true;
        std::vector<uint8_t> snap(id.tiledSize);
        auto& guestMem = mcla::kernel::GuestMemoryHeap::Instance();
        if (!guestMem.ReadBytes(id.poolVa, snap.data(), id.tiledSize)) {
            sampleBad_.fetch_add(1, std::memory_order_relaxed);
            MCLA_LOG_ERROR("STREAM-TEX-LOOKAHEAD-SAMPLE base={:08X} bytes={} read=failed",
                           id.poolVa, id.tiledSize);
            return false;
        }
        std::vector<uint8_t> lin;
        uint64_t srcHash = 0, linHash = 0;
        if (!StreamTexLookaheadDecode(id, snap.data(), snap.size(), &lin, &srcHash, &linHash)) {
            sampleBad_.fetch_add(1, std::memory_order_relaxed);
            MCLA_LOG_ERROR("STREAM-TEX-LOOKAHEAD-SAMPLE base={:08X} bytes={} decode=failed",
                           id.poolVa, id.tiledSize);
            return false;
        }
        const bool same = job.lin && lin.size() == job.lin->size() && srcHash == job.sourceHash &&
                          linHash == job.linearHash &&
                          std::memcmp(lin.data(), job.lin->data(), lin.size()) == 0;
        if (!same) {
            sampleBad_.fetch_add(1, std::memory_order_relaxed);
            MCLA_LOG_ERROR(
                "STREAM-TEX-LOOKAHEAD-SAMPLE-MISMATCH base={:08X} fmt={} {}x{} bytes={} "
                "jobSrc={:016X} liveSrc={:016X} jobLin={:016X} liveLin={:016X}",
                id.poolVa, id.xenosFormat, id.width, id.height, id.planLinearBytes,
                job.sourceHash, srcHash, job.linearHash, linHash);
            return false;
        }
        sampleOk_.fetch_add(1, std::memory_order_relaxed);
        MCLA_LOG_INFO(
            "STREAM-TEX-LOOKAHEAD-SAMPLE ok base={:08X} fmt={} {}x{} bytes={} src={:016X} lin={:016X}",
            id.poolVa, id.xenosFormat, id.width, id.height, id.planLinearBytes,
            job.sourceHash, job.linearHash);
        return true;
    }

private:
    void EnsureStarted() {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ || !workers_.empty()) return;
        const uint32_t n = threadCount_ ? threadCount_ : 1u;
        for (uint32_t i = 0; i < n; ++i) {
            workers_.emplace_back([this]() { WorkerMain(); });
        }
    }

    void RemoveLocked(size_t index) {
        if (index >= jobs_.size()) return;
        heldBytes_ -= jobs_[index]->heldBytes;
        jobs_.erase(jobs_.begin() + static_cast<std::ptrdiff_t>(index));
    }

    void RemoveLocked(StreamTexLookaheadJob* job) {
        for (size_t i = 0; i < jobs_.size(); ++i) {
            if (jobs_[i].get() == job) {
                RemoveLocked(i);
                return;
            }
        }
    }

    void NoteProduced(const uint8_t* ukey) {
        uint8_t probe[32] = {};
        std::memcpy(probe, ukey, 28);
        const uint64_t k = StreamTexLookaheadKeyHash(probe);
        std::lock_guard<std::mutex> lk(mu_);
        if (produced_.count(k) != 0u) return;
        produced_.insert(k);
        producedOrder_.push_back(k);
        while (producedOrder_.size() > 1024u) {
            produced_.erase(producedOrder_.front());
            producedOrder_.pop_front();
        }
    }

    void WorkerMain() {
        mcla::diag::NameThisThread("tex-decode");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            std::shared_ptr<StreamTexLookaheadJob> job;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
                if (queue_.empty()) return;
                job = queue_.front();
                queue_.pop_front();
                runningBytes_ += job->heldBytes;
            }
            uint32_t expect = StreamTexLookaheadJob::kQueued;
            if (!job->state.compare_exchange_strong(expect, StreamTexLookaheadJob::kRunning)) {
                std::lock_guard<std::mutex> lk(mu_);
                runningBytes_ -= job->heldBytes;
                continue;
            }
            const int64_t t0 = PerfNowNs();
            std::vector<uint8_t> lin;
            uint64_t srcHash = 0, linHash = 0;
            const bool ok = StreamTexLookaheadDecode(job->id, job->snap.data(), job->snap.size(),
                                                    &lin, &srcHash, &linHash);
            job->runNs = static_cast<uint64_t>(PerfNowNs() - t0);
            if (ok) {
                job->sourceHash = srcHash;
                job->linearHash = linHash;
                job->lin = std::make_shared<std::vector<uint8_t>>(std::move(lin));
                std::vector<uint8_t>().swap(job->snap);
                ran_.fetch_add(1, std::memory_order_relaxed);
                ranNs_.fetch_add(job->runNs, std::memory_order_relaxed);
                uint64_t prevMax = maxRunNs_.load(std::memory_order_relaxed);
                while (job->runNs > prevMax &&
                       !maxRunNs_.compare_exchange_weak(prevMax, job->runNs,
                                                        std::memory_order_relaxed)) {
                }
            } else {
                job->untileRefused = true;
            }
            job->state.store(ok ? StreamTexLookaheadJob::kDone : StreamTexLookaheadJob::kFailed,
                             std::memory_order_release);
            bool stale = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                runningBytes_ -= job->heldBytes;
                stale = (job->gen != gen_.load(std::memory_order_relaxed));
                if (stale || !ok) RemoveLocked(job.get());
            }
            if (stale) staleRan_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    bool on_ = false;
    uint32_t maxJobs_ = 24;
    uint64_t maxBytes_ = 96ull << 20;
    uint64_t maxJobBytes_ = 24ull << 20;
    uint32_t threadCount_ = 2;
    uint32_t sampleLimit_ = 0;

    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<std::thread> workers_;
    std::deque<std::shared_ptr<StreamTexLookaheadJob>> queue_;
    std::vector<std::shared_ptr<StreamTexLookaheadJob>> jobs_;
    std::unordered_set<uint64_t> produced_;
    std::deque<uint64_t> producedOrder_;
    uint64_t heldBytes_ = 0;
    uint64_t runningBytes_ = 0;
    bool stop_ = false;
    std::atomic<uint64_t> gen_{1};

    std::atomic<uint64_t> offered_{0}, ready_{0}, late_{0}, failed_{0};
    std::atomic<uint64_t> invalidId_{0}, invalidHash_{0}, invalidPage_{0};
    std::atomic<uint64_t> refusedDup_{0}, refusedBudget_{0}, refusedSize_{0}, refusedNoWorker_{0};
    std::atomic<uint64_t> droppedEnd_{0}, ran_{0}, staleRan_{0};
    std::atomic<uint64_t> ranNs_{0}, maxRunNs_{0};
    std::atomic<uint64_t> bytesOffered_{0}, bytesServed_{0};
    std::atomic<uint64_t> peakHeldBytes_{0};
    std::atomic<uint32_t> sampleTaken_{0}, sampleOk_{0}, sampleBad_{0};
    std::atomic<uint64_t> censusLogged_{0};
};

static StreamTexLookaheadPool& StreamTexLookahead() {
    static StreamTexLookaheadPool pool;
    return pool;
}

static void StopStreamTexLookaheadWorkers() {
    StreamTexLookahead().Stop();
}

static void OfferStreamTexLookahead(const DrawCapturedCommand& dc, int64_t presFrame,
                                    uint32_t drawSeq) {
    StreamTexLookaheadPool& pool = StreamTexLookahead();
    if (!pool.On()) return;
    static const bool s_noWin = [] {
        const char* e = std::getenv("MCLA_TEMP_NO_UNTILE_WINDOW");
        return e && e[0] == '1';
    }();
    if (s_noWin) return;
    static const uint32_t s_minBytes = [] {
        const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD_MIN_BYTES");
        const unsigned long long v = e ? std::strtoull(e, nullptr, 10) : 0ull;
        return static_cast<uint32_t>(v ? v : (256ull << 10));
    }();
    static const bool s_noWw = [] {
        const char* e = std::getenv("MCLA_NO_WRITE_WATCH");
        return e && e[0] == '1';
    }();
    const bool wwActive = !s_noWw &&
        mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire);
    const uint32_t texCount =
        std::min<uint32_t>(dc.textureCount, static_cast<uint32_t>(kCpMaxTextureDescriptors));
    if (texCount == 0u) return;
    auto& guestMem = mcla::kernel::GuestMemoryHeap::Instance();
    auto align32 = [](uint32_t v) { return (v + 31u) & ~31u; };
    for (uint32_t ti = 0; ti < texCount; ++ti) {
        GuestTextureDesc gtd{};
        if (!DecodeGuestTextureDescriptor(dc.textureDescriptorBytes[ti], gtd) || !gtd.valid)
            continue;
        if (gtd.dimension != GuestTextureDimension::TwoDOrStacked) continue;
        if (gtd.stacked || gtd.depthOrArraySize != 1u || gtd.depth != 1u) continue;
        if (!gtd.tiled || gtd.packedMips) continue;
        if (gtd.mipMinLevel != 0u) continue;
        if (!gtd.hasBase || gtd.baseAddress == 0u) continue;
        const uint32_t poolVa = dc.texturePoolVa[ti];
        if (poolVa == 0u) continue;
        uint8_t probe[28] = {};
        std::memcpy(probe, dc.textureDescriptorBytes[ti], 24);
        std::memcpy(probe + 24, &poolVa, 4);
        if (pool.SeenPrefix(probe)) continue;
        const TextureImportPlan plan = PlanTextureImport(
            gtd.xenosFormat, gtd.width, gtd.height, gtd.depthOrArraySize, gtd.mipMaxLevel,
            gtd.endianness, gtd.tiled, gtd.packedMips, false, false);
        if (!plan.ok || plan.mode == TextureUploadMode::CpuExpand) continue;
        if (plan.arraySize != 1u) continue;
        if (plan.linearByteSize < s_minBytes) continue;
        const uint32_t bpb = plan.blockBytes ? plan.blockBytes
                                             : GetTextureBytesPerBlock(gtd.xenosFormat);
        if (bpb == 0u || plan.blockWidth == 0u || plan.blockHeight == 0u) continue;
        const uint32_t mipVa = (gtd.mipAddress != 0u) ? dc.texturePoolVaMip[ti] : 0u;
        if (plan.mipCount > 1u && mipVa != 0u && mipVa != poolVa) {
            TextureMipChain chain{};
            if (BuildGuestMipChain(gtd, chain) && chain.levelCount == plan.mipCount &&
                chain.levels[0].linearBytes == plan.linearByteSize && chain.totalBytes > 0u &&
                chain.totalBytes <= 67108864ull && guestMem.IsValid(mipVa, chain.totalBytes)) {
                continue;
            }
        }
        const uint32_t blocksX = (gtd.width + plan.blockWidth - 1u) / plan.blockWidth;
        const uint32_t blocksY = (gtd.height + plan.blockHeight - 1u) / plan.blockHeight;
        uint32_t inputPitch = (gtd.pitchTexels > 0u)
            ? ((gtd.pitchTexels + plan.blockWidth - 1u) / plan.blockWidth)
            : blocksX;
        if (inputPitch < blocksX) inputPitch = blocksX;
        uint32_t inputHeight = (gtd.height > 0u)
            ? ((gtd.height + plan.blockHeight - 1u) / plan.blockHeight)
            : blocksY;
        const uint32_t storedPitch = align32(inputPitch);
        const uint32_t storedRows = align32(inputHeight);
        inputPitch = storedPitch;
        inputHeight = storedRows;
        uint32_t tiledSize = storedPitch * storedRows * bpb;
        if (tiledSize == 0u) tiledSize = plan.linearByteSize;
        const uint32_t alignedReal = storedPitch * align32(blocksY) * bpb;
        const uint32_t tiledCap = std::max(plan.linearByteSize * 4u, alignedReal);
        if (tiledSize > tiledCap) tiledSize = tiledCap;
        if (gtd.width > 16384u || gtd.height > 16384u || gtd.pitchTexels > 16384u) continue;
        if (plan.linearByteSize > 67108864ull || tiledSize > 268435456u) continue;
        if (!guestMem.IsValid(poolVa, tiledSize)) continue;
        StreamTexLookaheadId id{};
        std::memcpy(id.ukey, dc.textureDescriptorBytes[ti], 24);
        std::memcpy(id.ukey + 24, &poolVa, 4);
        std::memcpy(id.ukey + 28, &tiledSize, 4);
        if (!pool.Fits(uint64_t(tiledSize) + plan.linearByteSize)) continue;
        auto job = std::make_shared<StreamTexLookaheadJob>();
        job->snap.resize(tiledSize);
        if (!guestMem.ReadBytes(poolVa, job->snap.data(), tiledSize)) continue;
        std::vector<uint32_t> epochs;
        uint32_t basePage = 0, pageCount = 0;
        if (wwActive) {
            mcla::kernel::SnapshotGuestPageEpochs(poolVa, tiledSize, epochs, &basePage,
                                                 &pageCount);
            if (pageCount == 0u || epochs.size() < pageCount) continue;
        }
        id.poolVa = poolVa;
        id.mipVa = mipVa;
        id.tiledSize = tiledSize;
        id.storedPitch = storedPitch;
        id.storedRows = storedRows;
        id.inputPitch = inputPitch;
        id.inputHeight = inputHeight;
        id.blocksX = blocksX;
        id.blocksY = blocksY;
        id.bpb = bpb;
        id.xenosFormat = gtd.xenosFormat;
        id.width = gtd.width;
        id.height = gtd.height;
        id.pitchTexels = gtd.pitchTexels;
        id.endianness = gtd.endianness;
        id.depthOrArraySize = gtd.depthOrArraySize;
        id.depth = gtd.depth;
        id.mipMinLevel = gtd.mipMinLevel;
        id.mipMaxLevel = gtd.mipMaxLevel;
        id.baseAddress = gtd.baseAddress;
        id.mipAddress = gtd.mipAddress;
        id.descriptorIndex = dc.textureFetchSlot[ti];
        id.dimension = static_cast<uint32_t>(gtd.dimension);
        id.planMode = static_cast<uint32_t>(plan.mode);
        id.planBlockWidth = plan.blockWidth;
        id.planBlockHeight = plan.blockHeight;
        id.planTexelBytes = plan.texelBytes;
        id.planBlockBytes = plan.blockBytes;
        id.planPackedOffsetX = plan.packedOffsetX;
        id.planPackedOffsetY = plan.packedOffsetY;
        id.planBlocksX = plan.blocksX;
        id.planBlocksY = plan.blocksY;
        id.planArraySize = plan.arraySize;
        id.planMipCount = plan.mipCount;
        id.planLinearBytes = plan.linearByteSize;
        id.tiled = gtd.tiled ? 1u : 0u;
        id.packedMips = gtd.packedMips ? 1u : 0u;
        id.stacked = gtd.stacked ? 1u : 0u;
        id.hasBase = gtd.hasBase ? 1u : 0u;
        id.planBlockCompressed = plan.isBlockCompressed ? 1u : 0u;
        id.planNeedsByteSwap = plan.needsByteSwap ? 1u : 0u;
        id.planResolvable = plan.isResolvable ? 1u : 0u;
        job->id = id;
        job->heldBytes = uint64_t(tiledSize) + plan.linearByteSize;
        job->wwSnapshot = wwActive;
        job->basePage = basePage;
        job->pageCount = pageCount;
        job->pageEpochs = std::move(epochs);
        job->offerSeq = g_wwBurstSeq.load(std::memory_order_acquire);
        job->offerFrame = presFrame;
        if (pool.Submit(job)) {
            static std::atomic<uint32_t> s_offerRows{0};
            if (s_offerRows.fetch_add(1, std::memory_order_relaxed) < 8u)
                MCLA_LOG_INFO(
                    "STREAM-TEX-LOOKAHEAD-OFFER seq={} base={:08X} fmt={} {}x{} pitch={} "
                    "tiled={} linear={} pages={}",
                    drawSeq, poolVa, gtd.xenosFormat, gtd.width, gtd.height, gtd.pitchTexels,
                    tiledSize, plan.linearByteSize, pageCount);
        }
    }
}

static void VbSwapDwords(uint8_t* p, uint32_t dwords, int mode) {
    uint32_t i = 0;
    for (; i + 4 <= dwords; i += 4) {
        __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + size_t(i) * 4u));
        if (mode & 1) x = _mm_or_si128(_mm_slli_epi16(x, 8), _mm_srli_epi16(x, 8));
        if (mode & 2) x = _mm_shufflehi_epi16(_mm_shufflelo_epi16(x, _MM_SHUFFLE(2, 3, 0, 1)), _MM_SHUFFLE(2, 3, 0, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + size_t(i) * 4u), x);
    }
    for (; i < dwords; ++i) {
        uint32_t w; std::memcpy(&w, p + size_t(i) * 4u, 4);
        if (mode & 1) w = ((w << 8) & 0xFF00FF00u) | ((w >> 8) & 0x00FF00FFu);
        if (mode & 2) w = (w >> 16) | (w << 16);
        std::memcpy(p + size_t(i) * 4u, &w, 4);
    }
}

struct IndexTranscode {
    std::vector<uint16_t> narrow;
    std::vector<uint32_t> wide;
    bool isWide = false;
    uint32_t count = 0;
    uint32_t maxIndex = 0;
};

bool XenosIndexElement(uint32_t swap, uint32_t& stride, bool& wide) {
    switch (swap) {
    case 0: stride = 2; wide = false; return true;
    case 1: stride = 2; wide = false; return true;
    case 2: stride = 4; wide = true;  return true;
    case 3: stride = 4; wide = false; return true;

    default: return false;
    }
}

bool TranscodeXenosIndices(const uint8_t* raw, uint32_t numIndices, uint32_t swap,
                           IndexTranscode& out) {
    uint32_t stride = 0;
    bool wide = false;
    if (!XenosIndexElement(swap, stride, wide)) return false;

    uint32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
    switch (swap) {

    case 0: b0 = 1; b1 = 0; break;
    case 1: b0 = 0; b1 = 1; break;
    case 2: b0 = 0; b1 = 1; b2 = 2; b3 = 3; break;
    default: b0 = 2; b1 = 3; break;
    }
    out.isWide = wide;
    out.count = numIndices;
    out.maxIndex = 0;
    uint32_t mx = 0;
    if (wide) {
        if (out.wide.size() < numIndices) out.wide.resize(numIndices);
        uint32_t* o = out.wide.data();
        if (swap == 2) {
            for (uint32_t i = 0; i < numIndices; ++i) { uint32_t v; std::memcpy(&v, raw + size_t(i) * 4u, 4); v = _byteswap_ulong(v); o[i] = v; mx = v > mx ? v : mx; }
        } else {
            for (uint32_t i = 0; i < numIndices; ++i) {
                const uint8_t* e = raw + static_cast<size_t>(i) * stride;
                const uint32_t v = (static_cast<uint32_t>(e[b0]) << 24) | (static_cast<uint32_t>(e[b1]) << 16) |
                                   (static_cast<uint32_t>(e[b2]) << 8) | static_cast<uint32_t>(e[b3]);
                o[i] = v; mx = v > mx ? v : mx;
            }
        }
    } else {
        if (out.narrow.size() < numIndices) out.narrow.resize(numIndices);
        uint16_t* o = out.narrow.data();
        if (swap == 0) {
            for (uint32_t i = 0; i < numIndices; ++i) { uint16_t v; std::memcpy(&v, raw + size_t(i) * 2u, 2); o[i] = v; mx = v > mx ? v : mx; }
        } else if (swap == 1) {
            for (uint32_t i = 0; i < numIndices; ++i) { uint16_t v; std::memcpy(&v, raw + size_t(i) * 2u, 2); v = _byteswap_ushort(v); o[i] = v; mx = v > mx ? v : mx; }
        } else {
            for (uint32_t i = 0; i < numIndices; ++i) {
                const uint8_t* e = raw + static_cast<size_t>(i) * stride;
                const uint16_t v = static_cast<uint16_t>((static_cast<uint32_t>(e[b0]) << 8) | static_cast<uint32_t>(e[b1]));
                o[i] = v; mx = v > mx ? v : mx;
            }
        }
    }
    out.maxIndex = mx;
    return true;
}

uint32_t MapXenosColorFormatToDxgi(uint32_t colorFormat) {
    switch (colorFormat) {

        case 4:
            return DXGI_FORMAT_R16G16_SNORM;

        case 5:
            return DXGI_FORMAT_R16G16B16A16_SNORM;

        case 6:
            return DXGI_FORMAT_R16G16_FLOAT;

        case 7:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;

        case 14:
            return DXGI_FORMAT_R32_FLOAT;

        case 15:
            return DXGI_FORMAT_R32G32_FLOAT;

        case 0:
            return DXGI_FORMAT_R8G8B8A8_UNORM;

        case 1:
            return DXGI_FORMAT_R8G8B8A8_UNORM;

        case 2:
        case 10:
            return DXGI_FORMAT_R10G10B10A2_UNORM;

        case 3:
        case 12:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:

            return DXGI_FORMAT_UNKNOWN;
    }
}

StatCtr<uint32_t> s_cpRefuseSrc{0};
StatCtr<uint32_t> s_cpRefuseIbEmpty{0};
StatCtr<uint32_t> s_cpRefuseIbWrap{0};
StatCtr<uint32_t> s_cpRefuseNumIdx{0};
StatCtr<uint32_t> s_cpRefuseSwap{0};
StatCtr<uint32_t> s_cpRefuseIbShort{0};
StatCtr<uint32_t> s_cpRefuseIbUnreadable{0};
StatCtr<uint32_t> s_cpRefuseVbMissing{0};

StatCtr<uint32_t> s_cpRefuseVbElemOutOfRange{0};
StatCtr<uint32_t> s_cpRefuseVbFmtUnmapped{0};
StatCtr<uint32_t> s_cpRefuseVbFmtStride{0};
StatCtr<uint32_t> s_cpRefuseVbFmtShort{0};

StatCtr<uint32_t> s_cpRefuseVbShortRefused{0};

StatCtr<uint32_t> s_cpRefuseVbEndianAbsent{0};
StatCtr<uint32_t> s_cpRefuseVbEndianUnknown{0};
StatCtr<uint32_t> s_cpRefuseVbEndianSplit{0};
StatCtr<uint32_t> s_cpRefusePrimRect{0};
StatCtr<uint32_t> s_cpRefusePrimOther{0};

StatCtr<uint32_t> s_cpRefusePrimQuadRemainder{0};

StatCtr<uint32_t> s_cpRefuseIbMaxIndex{0};
StatCtr<uint32_t> s_cpIndexMeasured{0};

StatCtr<uint32_t> s_cpDrawn{0};

StatCtr<uint32_t> s_cpDrawnSkipped{0};

StatCtr<uint32_t> s_cpTopologyAssigned{0};

static StatCtr<uint32_t> s_1sConsumed[16] = {};
static StatCtr<uint32_t> s_1sDrawn[16] = {};
static StatCtr<uint32_t> s_1sSkipped[16] = {};
static StatCtr<uint32_t> s_1sFlushOk{0};
static StatCtr<uint32_t> s_1sFlushEmpty{0};
static StatCtr<uint32_t> s_1sClearOk{0};
static StatCtr<uint32_t> s_1sClearRefused{0};
static StatCtr<uint32_t> s_1sLastOtherPrim{0};
static std::atomic<int64_t> s_1sLastLogNs{0};
static StatCtr<uint32_t> s_1sSecIdx{0};

static void MaybeLogRender1s(int64_t now = NowNs()) {
    int64_t prev = s_1sLastLogNs.load(std::memory_order_relaxed);
    if (prev == 0) {
        s_1sLastLogNs.compare_exchange_strong(prev, now);
        return;
    }
    if (now - prev < 1000000000LL) return;
    if (!s_1sLastLogNs.compare_exchange_strong(prev, now)) return;
    const uint32_t sec = s_1sSecIdx.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t c4 = s_1sConsumed[4].exchange(0, std::memory_order_relaxed);
    uint32_t c6 = s_1sConsumed[6].exchange(0, std::memory_order_relaxed);
    uint32_t c8 = s_1sConsumed[8].exchange(0, std::memory_order_relaxed);
    uint32_t d4 = s_1sDrawn[4].exchange(0, std::memory_order_relaxed);
    uint32_t d6 = s_1sDrawn[6].exchange(0, std::memory_order_relaxed);
    uint32_t d8 = s_1sDrawn[8].exchange(0, std::memory_order_relaxed);
    uint32_t k4 = s_1sSkipped[4].exchange(0, std::memory_order_relaxed);
    uint32_t k6 = s_1sSkipped[6].exchange(0, std::memory_order_relaxed);
    uint32_t k8 = s_1sSkipped[8].exchange(0, std::memory_order_relaxed);
    uint32_t cOth = 0, dOth = 0, kOth = 0;
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8) continue;
        cOth += s_1sConsumed[i].exchange(0, std::memory_order_relaxed);
        dOth += s_1sDrawn[i].exchange(0, std::memory_order_relaxed);
        kOth += s_1sSkipped[i].exchange(0, std::memory_order_relaxed);
    }
    uint32_t flOk = s_1sFlushOk.exchange(0, std::memory_order_relaxed);
    uint32_t flEm = s_1sFlushEmpty.exchange(0, std::memory_order_relaxed);
    uint32_t clOk = s_1sClearOk.exchange(0, std::memory_order_relaxed);
    uint32_t clRf = s_1sClearRefused.exchange(0, std::memory_order_relaxed);
    uint32_t othPrim = s_1sLastOtherPrim.load(std::memory_order_relaxed);
    MCLA_LOG_DEBUG("TEMP-RENDER-1S s={} cons[p4={} p6={} p8={} oth={}(p={})] "
                   "drawn[p4={} p6={} p8={} oth={}] skip[p4={} p6={} p8={} oth={}] "
                   "present[FlushDrawFrame={} FlushEmpty={} ClearAndPresent={} ClearRefused={}] "
                   "fencewait[ms={} blocked={} calls={}]",
                   sec, c4, c6, c8, cOth, othPrim, d4, d6, d8, dOth, k4, k6, k8, kOth,
                   flOk, flEm, clOk, clRf,
                   g_fenceWaitNs.exchange(0, std::memory_order_relaxed) / 1000000u,
                   g_fenceWaitBlocked.exchange(0, std::memory_order_relaxed),
                   g_fenceWaitCalls.exchange(0, std::memory_order_relaxed));
}

StatCtr<uint32_t> s_deriveAttempted{0};
StatCtr<uint32_t> s_deriveOk{0};
StatCtr<uint32_t> s_deriveRefused{0};
StatCtr<uint32_t> s_deriveRefusedByBit[32] = {};

StatCtr<uint32_t> s_deriveMaskOr{0};

StatCtr<uint32_t> s_deriveNoVsProgram{0};
StatCtr<uint32_t> s_deriveNoPsProgram{0};
StatCtr<uint32_t> s_deriveNoTranslatedPso{0};

StatCtr<uint32_t> s_cpRefuseNoVsProgram{0};
StatCtr<uint32_t> s_cpRefuseNoPsProgram{0};
StatCtr<uint32_t> s_cpRefuseNoPso{0};

StatCtr<uint32_t> s_cpRefuseStateRefused{0};

StatCtr<uint32_t> s_cpRefuseNoColorInfo{0};
StatCtr<uint32_t> s_cpRefuseColorFmtUnmapped{0};

StatCtr<uint32_t> s_cpProgVsAddr{0};
StatCtr<uint32_t> s_cpProgPsAddr{0};
StatCtr<uint32_t> s_cpProgVsAbsent{0};
StatCtr<uint32_t> s_cpProgPsAbsent{0};

StatCtr<uint32_t> s_cpRsCovPaClipCntl{0};
StatCtr<uint32_t> s_cpRsCovPaSuScModeCntl{0};
StatCtr<uint32_t> s_cpRsCovPaClVteCntl{0};
StatCtr<uint32_t> s_cpRsAll3{0};

StatCtr<uint32_t> s_rectListExpanded{0};
StatCtr<uint32_t> s_rectListRefused{0};

StatCtr<uint32_t> s_layoutBuilt{0};
StatCtr<uint32_t> s_layoutNoDecl{0};
StatCtr<uint32_t> s_layoutDeclRefused{0};
StatCtr<uint32_t> s_layoutLogged{0};

StatCtr<uint32_t> s_pipeVsCode{0};
StatCtr<uint32_t> s_pipePsCode{0};
StatCtr<uint32_t> s_pipeEnvelopeBuilt{0};
StatCtr<uint32_t> s_pipeParsed{0};
StatCtr<uint32_t> s_pipeTranslatedVs{0};
StatCtr<uint32_t> s_pipeTranslatedPs{0};
StatCtr<uint32_t> s_pipeLayoutFromVertexElements{0};
StatCtr<uint32_t> s_pipeLayoutNoVertexElements{0};
StatCtr<uint32_t> s_pipePsoRequested{0};
StatCtr<uint32_t> s_pipePsoNull{0};
StatCtr<uint32_t> s_pipePsoCarriesGeomStage{0};
StatCtr<uint32_t> s_pipeLogged{0};

StatCtr<uint32_t> s_cpIssuedLogged{0};

std::atomic<size_t> g_memUntileBytes{0}, g_memVsCache{0}, g_memPsCache{0};

StatCtr<uint32_t> s_constBankAttempts{0};
StatCtr<uint32_t> s_constBankFilled{0};
StatCtr<uint32_t> s_constBankRefNoRegister{0};
StatCtr<uint32_t> s_constBankRefNoAddr{0};
StatCtr<uint32_t> s_constBankRefWrap{0};
StatCtr<uint32_t> s_constBankRefUnmapped{0};
StatCtr<uint32_t> s_constBankRefReadFailed{0};

StatCtr<uint32_t> s_constBankPsPresent{0};
StatCtr<uint32_t> s_constBankPsDroppedNoSlot{0};

static uint32_t ReadPsNumRegField() {
    using mcla::gpu::CpReadGuestRegisters;
    constexpr uint32_t kRegSqProgramCntl = 0x2180u;
    constexpr uint32_t kIdx[1] = {kRegSqProgramCntl};
    uint32_t val[1] = {0};
    uint32_t pres[1] = {0};
    (void)CpReadGuestRegisters(kIdx, 1u, val, pres);

    return pres[0] ? ((val[0] >> 8) & 0x3Fu) : 0u;
}

static bool FillGuestConstantBankTo(uint8_t* vsDst, uint8_t* psDst, uint32_t kBankBytes,
                                    D3D12Backend::DynamicMeshDesc& out) {
    using mcla::gpu::CpReadGuestRegisters;
    using mcla::gpu::CpBuildShaderConstantBank;
    using mcla::gpu::CpShaderConstantInfo;
    using mcla::gpu::CpShaderStage;
    using mcla::gpu::kCpRegSqVsConst;
    using mcla::gpu::kCpRegSqPsConst;

    static constexpr uint32_t kIdx[2] = {kCpRegSqVsConst, kCpRegSqPsConst};
    uint32_t val[2] = {0, 0};
    uint32_t pres[2] = {0, 0};
    (void)CpReadGuestRegisters(kIdx, 2u, val, pres);

    const uint32_t n =
        s_constBankAttempts.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (pres[1]) {
        s_constBankPsPresent.fetch_add(1, std::memory_order_relaxed);
    }

    const char* reason = nullptr;
    uint32_t vsReg = val[0];

    if (!pres[0]) {
        reason = "vs-reg-absent";
        s_constBankRefNoRegister.fetch_add(1, std::memory_order_relaxed);
    }

    if (reason) {
        if (n <= 8u || (n % 200u) == 0u) {
            MCLA_LOG_WARN("CONST-BANK-PRODUCE #{} filled=0 reason={} vsRegPresent={} "
                          "vsReg={:08X} psRegPresent={} psReg={:08X} bankBytes={} "
                          "| totals attempts={} filled={} noReg={} noAddr={} "
                          "wrap={} unmapped={} readFailed={} psPresent={}",
                          n, reason, pres[0], vsReg, pres[1], val[1], kBankBytes,
                          s_constBankAttempts.load(std::memory_order_relaxed),
                          s_constBankFilled.load(std::memory_order_relaxed),
                          s_constBankRefNoRegister.load(std::memory_order_relaxed),
                          s_constBankRefNoAddr.load(std::memory_order_relaxed),
                          s_constBankRefWrap.load(std::memory_order_relaxed),
                          s_constBankRefUnmapped.load(std::memory_order_relaxed),
                          s_constBankRefReadFailed.load(std::memory_order_relaxed),
                          s_constBankPsPresent.load(std::memory_order_relaxed));
        }
        return false;
    }

    CpShaderConstantInfo info{};
    if (!CpBuildShaderConstantBank(CpShaderStage::kVertex, vsDst,
                                   kBankBytes, &info)) {
        s_constBankRefReadFailed.fetch_add(1, std::memory_order_relaxed);
        if (n <= 8u || (n % 200u) == 0u) {
            MCLA_LOG_WARN("CONST-BANK-PRODUCE #{} filled=0 reason=vs-build-failed "
                          "vsRegPresent={} vsReg={:08X} psRegPresent={} "
                          "psReg={:08X} bankBytes={} | totals attempts={} "
                          "filled={} noReg={} noAddr={} wrap={} unmapped={} "
                          "readFailed={} psPresent={}",
                          n, pres[0], vsReg, pres[1], val[1], kBankBytes,
                          s_constBankAttempts.load(std::memory_order_relaxed),
                          s_constBankFilled.load(std::memory_order_relaxed),
                          s_constBankRefNoRegister.load(std::memory_order_relaxed),
                          s_constBankRefNoAddr.load(std::memory_order_relaxed),
                          s_constBankRefWrap.load(std::memory_order_relaxed),
                          s_constBankRefUnmapped.load(std::memory_order_relaxed),
                          s_constBankRefReadFailed.load(std::memory_order_relaxed),
                          s_constBankPsPresent.load(std::memory_order_relaxed));
        }
        return false;
    }

    out.guestConstBytes = vsDst;
    out.guestConstBytesSize = kBankBytes;

    CpShaderConstantInfo psInfo{};
    if (CpBuildShaderConstantBank(CpShaderStage::kPixel, psDst,
                                  kBankBytes, &psInfo)) {
        out.guestPsConstBytes = psDst;
        out.guestPsConstBytesSize = kBankBytes;
    } else if (pres[1] && val[1] != 0u) {
        s_constBankPsDroppedNoSlot.fetch_add(1, std::memory_order_relaxed);
    }
    s_constBankFilled.fetch_add(1, std::memory_order_relaxed);
    if (n <= 8u || (n % 200u) == 0u) {
        MCLA_LOG_WARN("CONST-BANK-PRODUCE #{} filled=1 reason=- vsRegPresent={} "
                      "vsReg={:08X} psRegPresent={} psReg={:08X} bankBytes={} "
                      "vsBase={} vsSize={} entriesFilled={} aluDwordsPresent={} "
                      "(big-endian from the ALU register file, packed by "
                      "PackXenosConstantBank) "
                      "| totals attempts={} filled={} noReg={} noAddr={} "
                      "wrap={} unmapped={} readFailed={} psDroppedNoSlot={}",
                      n, pres[0], vsReg, pres[1], val[1], kBankBytes,
                      info.vsBase, info.vsSize, info.entriesFilled,
                      info.aluDwordsPresent,
                      s_constBankAttempts.load(std::memory_order_relaxed),
                      s_constBankFilled.load(std::memory_order_relaxed),
                      s_constBankRefNoRegister.load(std::memory_order_relaxed),
                      s_constBankRefNoAddr.load(std::memory_order_relaxed),
                      s_constBankRefWrap.load(std::memory_order_relaxed),
                      s_constBankRefUnmapped.load(std::memory_order_relaxed),
                      s_constBankRefReadFailed.load(std::memory_order_relaxed),
                      s_constBankPsDroppedNoSlot.load(std::memory_order_relaxed));
    }
    return true;
}

constexpr uint32_t kEnvMagic        = 0x102A1100u;
constexpr uint32_t kEnvShaderHdrOff = 36u;
constexpr uint32_t kEnvShaderHdrLen = 24u;

constexpr uint32_t kEnvVirtualSize  = kEnvShaderHdrOff + kEnvShaderHdrLen;

static size_t ResolveStageCode(const CpShaderProgram& p,
                              std::vector<uint8_t>& codeOut,
                              const char*& sourceOut) {
    sourceOut = "absent";
    if (p.present == 0u) {
        sourceOut = "no-im-load";
        return 0;
    }

    if (p.captured == 0u || p.captured > kCpShaderBodyDwords) {
        sourceOut = "captured-out-of-range";
        return 0;
    }
    const size_t useDwords = p.captured;
    const uint32_t* const body = p.BodyData();

    codeOut.resize(useDwords * 4u);
    for (size_t i = 0; i < useDwords; ++i) {
        const uint32_t v = body[i];
        codeOut[i * 4 + 0] = static_cast<uint8_t>(v >> 24);
        codeOut[i * 4 + 1] = static_cast<uint8_t>(v >> 16);
        codeOut[i * 4 + 2] = static_cast<uint8_t>(v >> 8);
        codeOut[i * 4 + 3] = static_cast<uint8_t>(v);
    }
    sourceOut = p.embedded != 0u ? "embedded" : "guest-memory";
    return codeOut.size();
}

static size_t StageCodeBytes(const CpShaderProgram& p, const char*& sourceOut) {
    sourceOut = "absent";
    if (p.present == 0u) { sourceOut = "no-im-load"; return 0; }
    if (p.captured == 0u || p.captured > kCpShaderBodyDwords) { sourceOut = "captured-out-of-range"; return 0; }
    sourceOut = p.embedded != 0u ? "embedded" : "guest-memory";
    return static_cast<size_t>(p.captured) * 4u;
}

static uint64_t EnvelopeKeyHashBytes(const uint8_t* p, size_t len, uint64_t h) {
    static const bool s_bytewise = [] { const char* e = std::getenv("MCLA_KEY_BYTEWISE"); return e && e[0] == '1'; }();
    size_t i = 0;
    if (!s_bytewise) {
        for (; i + 8 <= len; i += 8) {
            uint64_t w;
            std::memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x100000001b3ULL;
            h ^= h >> 29;
        }
    }
    for (; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}
static uint64_t EnvelopeKeyHash(const std::vector<uint8_t>& b, uint64_t h) {
    return EnvelopeKeyHashBytes(b.data(), b.size(), h);
}

static std::atomic<uint64_t> s_envMemoHits{0}, s_envMemoMisses{0};
static inline void NoteEnvMemo(bool hit) {
    const uint64_t n = hit ? s_envMemoHits.fetch_add(1, std::memory_order_relaxed) + 1
                           : s_envMemoMisses.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 1000) == 0) {
        MCLA_LOG_DEBUG("EnvelopeMemo {} #{} hits={} misses={}",
                      hit ? "hit" : "miss", n,
                      s_envMemoHits.load(std::memory_order_relaxed),
                      s_envMemoMisses.load(std::memory_order_relaxed));
    }
}

std::string TempEnvMemoRow() {
    return " envMemo=" + std::string(s_envMemoOn ? "on" : "off") +
           " emHits=" + std::to_string(s_envMemoHits.load(std::memory_order_relaxed)) +
           " emMiss=" + std::to_string(s_envMemoMisses.load(std::memory_order_relaxed));
}

static bool BuildProgramEnvelope(const uint8_t* code, size_t codeBytes,
                                 bool isVertex, std::vector<uint8_t>& envOut) {
    if (code == nullptr || codeBytes == 0u) return false;
    envOut.assign(kEnvVirtualSize + codeBytes, 0u);
    uint8_t* const d = envOut.data();
    const auto put = [d](size_t off, uint32_t v) {
        d[off + 0] = static_cast<uint8_t>(v >> 24);
        d[off + 1] = static_cast<uint8_t>(v >> 16);
        d[off + 2] = static_cast<uint8_t>(v >> 8);
        d[off + 3] = static_cast<uint8_t>(v);
    };
    put(0,  kEnvMagic | (isVertex ? 1u : 0u));
    put(4,  kEnvVirtualSize);
    put(8,  static_cast<uint32_t>(codeBytes));

    put(24, kEnvShaderHdrOff);
    put(28, 0);
    put(32, 0);
    put(kEnvShaderHdrOff + 0,  0);
    put(kEnvShaderHdrOff + 4,  static_cast<uint32_t>(codeBytes));
    put(kEnvShaderHdrOff + 8,  0);
    put(kEnvShaderHdrOff + 12, 0);
    put(kEnvShaderHdrOff + 16, 0);
    put(kEnvShaderHdrOff + 20, 0);
    std::memcpy(d + kEnvVirtualSize, code, codeBytes);
    return true;
}

static uint32_t CpVfetchBytesForSwizzle(uint32_t xenosFormat, uint32_t dstSwizzle) {

    uint32_t used = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t sel = (dstSwizzle >> (3u * i)) & 0x7u;
        if (sel <= 3u) {
            used |= (1u << sel);
        }
    }

    if (used == 0u) {
        return 0u;
    }
    uint32_t mask = 0u;
    switch (xenosFormat) {
        case 6: case 7:
            mask = 0b0001; break;
        case 16: case 17:
            mask = (used & 0b0111) ? 0b0001 : 0b0000; break;
        case 25: case 31:
            mask = (used & 0b0011) ? 0b0001 : 0b0000; break;
        case 26: case 32:
            mask = ((used & 0b0011) ? 0b0001 : 0b0000) |
                   ((used & 0b1100) ? 0b0010 : 0b0000); break;
        case 33: case 36:
            mask = used & 0b0001; break;
        case 34: case 37:
            mask = used & 0b0011; break;
        case 35: case 38:
            mask = used; break;
        case 57:
            mask = used & 0b0111; break;
        default:
            return 0u;
    }

    return ((mask & 1u) + ((mask >> 1) & 1u) + ((mask >> 2) & 1u) +
            ((mask >> 3) & 1u)) * 4u;
}

void RenderThread::LogPipeRow(const DrawCapturedCommand& dc,
                              const D3D12Backend::PreparedDraw& prep,
                              const DrawStage1Meta& meta,
                              const char* pipeStop) {
    const uint32_t pn =
        s_pipeLogged.fetch_add(1, std::memory_order_relaxed) + 1u;
    const uint32_t n = static_cast<uint32_t>(prep.drawSeq);
    auto& guestMem = mcla::kernel::GuestMemoryHeap::Instance();
    if (pn > 8u && (pn % 20000u) != 0u) return;
    MCLA_LOG_WARN(
        "DRAW-CP-PIPE #{} draw={} stop={} | vsSrc={} vsB={} psSrc={} "
        "psB={} | envelope={} parsed={} vsElements={} vsInstrs={} "
        "vsInterp={} | vsHlsl={} psHlsl={} vsHash={:016X} "
        "psHash={:016X} | layout={} declHash={:016X} | "
        "psoReq={} psoNull={} psoGeomStage={} || "
        "vsCode={} psCode={} envBuilt={} parsed={} vsTr={} psTr={} "
        "layFromVE={} layNoVE={} pso={} geom={}",
        pn, n, pipeStop, meta.pipeVsSrc, meta.pipeVsCodeBytes, meta.pipePsSrc,
        meta.pipePsCodeBytes,
        s_pipeEnvelopeBuilt.load(std::memory_order_relaxed),
        s_pipeParsed.load(std::memory_order_relaxed),
        meta.pipeVsElements, meta.pipeVsInstructions, meta.pipeVsInterpolants,
        meta.pipeVsHlslSize, meta.pipePsHlslSize, meta.pipeVsHash, meta.pipePsHash,
        prep.inputLayout.size(), meta.inputDeclHash,
        s_pipePsoRequested.load(std::memory_order_relaxed),
        s_pipePsoNull.load(std::memory_order_relaxed),
        prep.hasGeometryStage ? 1u : 0u,
        s_pipeVsCode.load(std::memory_order_relaxed),
        s_pipePsCode.load(std::memory_order_relaxed),
        s_pipeEnvelopeBuilt.load(std::memory_order_relaxed),
        s_pipeParsed.load(std::memory_order_relaxed),
        s_pipeTranslatedVs.load(std::memory_order_relaxed),
        s_pipeTranslatedPs.load(std::memory_order_relaxed),
        s_pipeLayoutFromVertexElements.load(std::memory_order_relaxed),
        s_pipeLayoutNoVertexElements.load(std::memory_order_relaxed),
        s_pipePsoRequested.load(std::memory_order_relaxed),
        s_pipePsoCarriesGeomStage.load(std::memory_order_relaxed));
    if (!meta.pipeTranslateError.empty()) {
        MCLA_LOG_WARN(
            "DRAW-CP-PIPE-ERR #{} draw={} stop={} stage={} err={}",
            pn, n, pipeStop, meta.pipeTrStage, meta.pipeTranslateError);
    }
}

void RenderThread::processCommand(const RenderCommand& cmd) {
    switch (cmd.type) {
        case RenderCommand::INIT_D3D12: {
            const auto& init = std::get<InitD3D12Command>(cmd.data);
            if (!d3d12Initialized_) {
                if (backend_.Initialize(static_cast<HWND>(init.hwnd), init.width, init.height)) {
                    d3d12Initialized_ = true;

                    backend_.SetBatchDrawFrames(true);
                    MCLA_LOG_INFO("RenderThread: D3D12 initialized ({}x{})", init.width, init.height);
                } else {
                    MCLA_LOG_ERROR("RenderThread: D3D12 initialization failed");
                }
            }
            break;
        }
        case RenderCommand::SET_PIPELINE_STATE: {
            const auto& p = std::get<SetPipelineStateCommand>(cmd.data);
            MCLA_LOG_DEBUG("RenderThread: SetPipelineState hash={:016X}", p.psoHash);
            break;
        }
        case RenderCommand::SET_RENDER_STATE: {
            const auto& rs = std::get<SetRenderStateCommand>(cmd.data);
            static StatCtr<uint32_t> rsCount{0};
            const uint32_t n = rsCount.fetch_add(1) + 1;
            if (n <= 20 || (n % 1000) == 0)
                MCLA_LOG_INFO("RenderThread: SET_RENDER_STATE #{} dev={:08X} value={:08X}",
                              n, rs.deviceAddr, rs.value);
            break;
        }
        case RenderCommand::PRESENT: {
            if (!d3d12Initialized_) break;
            const auto& p = std::get<PresentCommand>(cmd.data);
            static StatCtr<uint32_t> presentCount{0};
            const uint32_t n = presentCount.fetch_add(1) + 1;

            const bool heartbeat = IsHeartbeatPresent(cmd);
            if (!heartbeat) {
                STALL_STAGE("pr-harvest");
                mcla::native::D3D12Backend::ClearFrameTextures();
                (void)HarvestWriteWatchForRenderThread(true, p.enqNs);
                static const int s_ringAt = []() {
                    const char* e = std::getenv("MCLA_P0_RING_AT");
                    return e ? std::atoi(e) : 0;
                }();
                static const auto s_ringT0 = std::chrono::steady_clock::now();
                static std::atomic<bool> s_ringDone{false};
                if (s_ringAt > 0 && !s_ringDone.load(std::memory_order_relaxed) &&
                    std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - s_ringT0).count() >= s_ringAt) {
                    s_ringDone.store(true, std::memory_order_relaxed);
                    mcla::p0ring::Dump("timer");
                }
                static const int s_f9ForceAt = []() {
                    const char* e = std::getenv("MCLA_F9_FORCE_AT");
                    return e ? std::atoi(e) : 0;
                }();
                if (s_f9ForceAt > 0 && backend_.PresentedFrames() >= static_cast<uint64_t>(s_f9ForceAt)) {
                    static std::atomic<bool> s_f9ForceDone{false};
                    if (!s_f9ForceDone.exchange(true, std::memory_order_relaxed))
                        backend_.F9RequestCapture(0.5f, 0.5f);
                }
            }

            static std::atomic<bool> s_guestContentSeen{false};

            bool flushedDraw = false;
            if (!heartbeat) {
                STALL_STAGE("pr-flush");
                if (backend_.FlushDrawFrame()) {
                    s_1sFlushOk.fetch_add(1, std::memory_order_relaxed);
                    flushedDraw = true;
                } else {
                    s_1sFlushEmpty.fetch_add(1, std::memory_order_relaxed);
                }
                backend_.PollPendingOcclusionQueries();

                s_guestContentSeen.store(true, std::memory_order_relaxed);
            } else {
                backend_.PollPendingOcclusionQueries();
            }
            MaybeLogRender1s();
            if (flushedDraw) {
                g_lastGuestPresentNs.store(NowNs(), std::memory_order_relaxed);
                break;
            }
            if (backend_.PresentedFrames() > 0) {
                break;
            }
            if (n <= 10 || (n % 120) == 0) {

                const uint32_t mwH =
                    g_mainParkHandle.load(std::memory_order_relaxed);
                const uint32_t mwLr =
                    g_mainParkLr.load(std::memory_order_relaxed);
                const uint64_t mwNs =
                    g_mainParkNs.load(std::memory_order_relaxed);
                const uint64_t mwAge =
                    (mwH != 0) ? static_cast<uint64_t>(NowNs() / 1000000) >= mwNs
                                     ? static_cast<uint64_t>(NowNs() / 1000000) - mwNs
                                     : 0u
                               : 0u;
                MCLA_LOG_INFO(
                    "RenderThread: {} #{} frame={} obj={:08X} fb={:08X} "
                    "surf={:08X} mainwait={:08X} mainwaitlr={:08X} "
                    "mainwait_age_ms={}",
                    heartbeat ? "HB-FLICKER" : "PRESENT", n, p.frameNumber,
                    p.obj, p.swapInfo, p.surfaceVA, mwH, mwLr, mwAge);
            }

            if (!heartbeat) {
                g_lastGuestPresentNs.store(NowNs(), std::memory_order_relaxed);
            }

            float cr = 0.0f, cg = 0.0f, cb = 0.0f;
            bool blitOk = false;

            bool surfaceRefused = false;
            bool coherent = false;

            uint32_t blitVA = 0;
            uint32_t blitPhys = 0;
            const char* blitSrc = "heartbeat-no-guest-present";
            if (!heartbeat) {
                blitSrc = "guest-stated-no-rb-copy-dest";
                const mcla::gpu::CpGuestRenderTarget rt =
                    mcla::gpu::CpGuestRenderTargetInfo();
                blitPhys = rt.copyDestBase;
                if (blitPhys != 0) {
                    if (blitPhys >= mcla::kernel::kConsolePhysicalBytes) {

                        blitSrc = "guest-rb-copy-dest-outside-console-window";
                    } else {
                        uint32_t poolVa = 0;

                        static const bool kRegistered = [] {
                            mcla::boot::RegisterPhysAliasWriter(
                                "render_thread.cpp:present-front-buffer");
                            return true;
                        }();
                        (void)kRegistered;
                        const mcla::boot::PhysViewResult r =
                            mcla::boot::TranslatePhysViewToPoolVa(
                                blitPhys | 0xC0000000u, &poolVa);
                        if (r == mcla::boot::PhysViewResult::kMapped) {
                            blitVA = poolVa;
                            blitSrc = "guest-rb-copy-dest";
                        } else {
                            blitSrc =
                                (r == mcla::boot::PhysViewResult::kNotAView)
                                    ? "guest-rb-copy-dest-not-a-view"
                                    : "guest-rb-copy-dest-no-pool-byte";
                        }
                    }
                }
                if (blitVA == 0) {

                    surfaceRefused = true;
                    static StatCtr<uint64_t> noSurface{0};
                    const uint64_t sn = noSurface.fetch_add(1) + 1;
                    if (sn <= 8 || (sn % 120) == 0)
                        MCLA_LOG_WARN(
                            "PRESENT-SURFACE-NONE #{} src={} phys={:08X} "
                            "resolvedSurf={:08X} fb={:08X} -- NO SURFACE WAS "
                            "NAMED, so NOTHING WAS BLITTED AND NOTHING WAS "
                            "SUBSTITUTED: the back buffer keeps the bytes it "
                            "already holds and the window keeps what it was "
                            "already showing. The console names the displayed "
                            "surface in RB_COPY_DEST_BASE (Xenos register 0x2319, "
                            "read here from the guest's own register file) and "
                            "the guest's VdSwap publishes that same buffer to "
                            "the display engine. noSurface={}",
                            sn, blitSrc, blitPhys, p.surfaceVA, p.swapInfo, sn);
                }
            }

            if (blitVA != 0) {
                auto& guestMem = mcla::kernel::GuestMemoryHeap::Instance();

                static std::vector<uint8_t> fbBuf;
                constexpr uint32_t kFullW = 1280, kFullH = 720;
                constexpr uint32_t kHalfW = 640, kHalfH = 360;
                constexpr uint32_t kFullBytes = kFullW * kFullH * 4;
                constexpr uint32_t kHalfBytes = kHalfW * kHalfH * 4;
                if (fbBuf.size() < kFullBytes) fbBuf.resize(kFullBytes);

                uint32_t fbW = 0, fbH = 0;
                STALL_STAGE("pr-read");
                if (guestMem.ReadBytes(blitVA, fbBuf.data(), kFullBytes)) {
                    fbW = kFullW;
                    fbH = kFullH;
                } else if (guestMem.ReadBytes(blitVA, fbBuf.data(), kHalfBytes)) {
                    fbW = kHalfW;
                    fbH = kHalfH;
                }

                if (fbW != 0) {

                    STALL_STAGE("pr-census");
                    GuestSurfaceCensus census{};
                    CensusGuestSurface(fbBuf.data(), fbW, fbH, &census);
                    coherent = GuestSurfaceIsCoherent(census);

                    const bool emptySurface = (census.distinct <= 1);
                    if (coherent && emptySurface) {
                        coherent = false;
                    }
                    if (coherent) {

                        static StatCtr<uint64_t> coherentCount{0};
                        const uint64_t cn = coherentCount.fetch_add(1) + 1;
                        if (cn <= 8 || (cn % 120) == 0)
                            MCLA_LOG_INFO("GUEST-SURFACE-COHERENT #{} va={:08X} src={} "
                                          "srcPhys={:08X} wh={}x{} "
                                          "total={} distinct={} modalCount={} "
                                          "contaminated={} rareCount={} "
                                          "rareFraction={:.6f} rareFractionMax={:.6f} "
                                          "-- ACCEPTED for upload: every pixel was "
                                          "walked (stride 1, no sampling) and this "
                                          "fraction of the non-background mass sits "
                                          "in colours occurring at most {} times in "
                                          "the whole surface. contaminated=0 is the "
                                          "uniform branch, where there is no "
                                          "scattered mass to be wrong about",
                                          cn, blitVA, blitSrc, blitPhys, fbW, fbH,
                                          census.total,
                                          census.distinct, census.modalCount,
                                          census.contaminated, census.rareCount,
                                          census.rareFraction,
                                          kGuestCensusRareFractionMax,
                                          kGuestCensusRareCount);
                    } else {
                        surfaceRefused = true;

                        const char* why =
                            emptySurface ? "SURFACE-EMPTY" : "SURFACE-DEBRIS";
                        static StatCtr<uint64_t> uncoherentCount{0};
                        const uint64_t rn = uncoherentCount.fetch_add(1) + 1;
                        if (rn <= 8 || (rn % 120) == 0)
                            MCLA_LOG_ERROR(
                                "GUEST-SURFACE-UNCOHERENT-REFUSED #{} va={:08X} "
                                "src={} srcPhys={:08X} why={} wh={}x{} "
                                "total={} distinct={} distinctOverflow={} modalCount={} "
                                "contaminated={} rareCount={} rareFraction={:.6f} "
                                "rareFractionMax={:.6f} rareCountMax={} "
                                "distinctNonModal={} largestNonModal={} "
                                "pxPerNonModalColour={} -- REFUSED, and this is the "
                                "honest answer rather than a fix: the why= field "
                                "names which of the two MEASURED shapes this "
                                "surface has. SURFACE-EMPTY means one colour over "
                                "the whole surface (distinct={}), so those bytes "
                                "hold no region at all -- nothing was drawn there. "
                                "SURFACE-DEBRIS means {} of {} non-background "
                                "pixels sit in colours occurring at most {} times "
                                "in the whole surface, i.e. scattered bright debris "
                                "rather than a region the guest drew. In both "
                                "cases {} of the surface was walked with "
                                "no stride. NOTHING WAS BLITTED AND NOTHING WAS "
                                "SUBSTITUTED: the back buffer keeps the bytes it "
                                "already holds and the window keeps what it was "
                                "already showing. Not a substitute colour, not a "
                                "held copy of the last good frame, not a clamp, and "
                                "not the placeholder constant. A previous sampler "
                                "read {} of {} pixels on this same path and its "
                                "mean could not have separated this surface from a "
                                "black one, because a mean estimates the modal "
                                "value and both surfaces are mostly modal zero. "
                                "distinctOverflow or a zero-pixel surface refuses "
                                "for the same reason: a full histogram cannot prove "
                                "uniformity and an empty walk measured nothing",
                                rn, blitVA, blitSrc, blitPhys, why, fbW, fbH,
                                census.total, census.distinct,
                                census.distinctOverflow, census.modalCount,
                                census.contaminated, census.rareCount,
                                census.rareFraction, kGuestCensusRareFractionMax,
                                kGuestCensusRareCount, census.distinctNonModal,
                                census.largestNonModal,
                                census.distinctNonModal
                                    ? census.contaminated / census.distinctNonModal
                                    : 0,
                                census.distinct, census.contaminated, census.total,
                                kGuestCensusRareCount, census.total,
                                static_cast<uint64_t>(16u * 16u), census.total);
                    }
                }

                if (fbW != 0) {
                  if (coherent) {
                    uint64_t sumR = 0, sumG = 0, sumB = 0;
                    const uint32_t sampleCount = 16 * 16;
                    for (uint32_t y = 0; y < 16; ++y) {
                        for (uint32_t x = 0; x < 16; ++x) {
                            const uint32_t sx = x * (fbW / 16);
                            const uint32_t sy = y * (fbH / 16);
                            const uint32_t off = (sy * fbW + sx) * 4;

                            sumR += fbBuf[off + 0];
                            sumG += fbBuf[off + 1];
                            sumB += fbBuf[off + 2];
                        }
                    }
                    cr = static_cast<float>(sumR / sampleCount) / 255.0f;
                    cg = static_cast<float>(sumG / sampleCount) / 255.0f;
                    cb = static_cast<float>(sumB / sampleCount) / 255.0f;

                    const bool nearBlack = (cr + cg + cb) < 0.02f;
                    if (nearBlack) {
                        static StatCtr<uint32_t> blackCount{0};
                        const uint64_t bn = blackCount.fetch_add(1) + 1;
                        if (bn <= 8 || (bn % 240) == 0)
                            MCLA_LOG_INFO("PRESENT-FB NEAR-BLAME #{} va={:08X} "
                                          "rgb=({:.3f},{:.3f},{:.3f}) — sampled as "
                                          "black, NOT rewritten",
                                          bn, blitVA, cr, cg, cb);
                    }
                    static StatCtr<uint32_t> presentFbCount{0};
                    const uint32_t pfn = presentFbCount.fetch_add(1) + 1;
                    if (pfn <= 16 || (pfn % 60) == 0)
                        MCLA_LOG_INFO("PRESENT-FB sample rgb=({:.2f},{:.2f},{:.2f}) va={:08X} "
                                          "src={} phys={:08X} (fb={:08X}) wh={}x{}",
                                      cr, cg, cb, blitVA, blitSrc, blitPhys,
                                      p.swapInfo, fbW, fbH);

                    STALL_STAGE("pr-blit");
                    if (!backend_.PresentBgra(fbW, fbH, fbBuf.data())) {
                        static StatCtr<uint32_t> blitFail{0};
                        const uint32_t fn = blitFail.fetch_add(1) + 1;
                        if (fn <= 5 || (fn % 120) == 0)
                            MCLA_LOG_WARN("PRESENT-BLIT fail #{} va={:08X} src={} "
                                          "phys={:08X} wh={}x{}",
                                          fn, blitVA, blitSrc, blitPhys, fbW, fbH);
                    } else {
                        STALL_STAGE("pr-tail");
                        blitOk = true;

                        s_guestContentSeen.store(true, std::memory_order_relaxed);
                        static StatCtr<uint32_t> blitCount{0};
                        const uint32_t bn = blitCount.fetch_add(1) + 1;
                        if (bn <= 10 || (bn % 60) == 0)
                            MCLA_LOG_INFO("PRESENT-BLIT #{} {}x{} va={:08X} src={} "
                                          "phys={:08X} (fb={:08X})",
                                          bn, fbW, fbH, blitVA, blitSrc, blitPhys,
                                          p.swapInfo);
                    }
                  }
                } else if (n <= 8 || (n % 240) == 0) {

                    MCLA_LOG_WARN("PRESENT-FB read failed va={:08X} src={} "
                                  "phys={:08X} (fb={:08X})",
                                  blitVA, blitSrc, blitPhys, p.swapInfo);
                }
            }

            if (!blitOk && !surfaceRefused) {

                if (s_guestContentSeen.load(std::memory_order_relaxed)) {

                    if (backend_.ClearAndPresent(cr, cg, cb, 1.0f))
                        s_1sClearOk.fetch_add(1, std::memory_order_relaxed);
                    else
                        s_1sClearRefused.fetch_add(1, std::memory_order_relaxed);
                    break;
                }

                static StatCtr<uint32_t> noSurface{0};
                const uint32_t ns = noSurface.fetch_add(1) + 1;
                if (backend_.BeginFrame()) {
                    if (backend_.ClearAndPresent(cr, cg, cb, 1.0f))
                        s_1sClearOk.fetch_add(1, std::memory_order_relaxed);
                    else
                        s_1sClearRefused.fetch_add(1, std::memory_order_relaxed);

                    backend_.AbandonFrame("present-no-surface");
                }
                if (ns <= 4 || (ns % 240) == 0) {
                    MCLA_LOG_WARN("PRESENT-SURFACE-UNREADABLE #{} -- no guest surface was "
                                   "presented this frame; the window shows the measured "
                                   "clear cr={:.4f} cg={:.4f} cb={:.4f}, NOT guest pixels. "
                                   "The synthetic gradient that used to stand here is "
                                   "deleted (F-758); nothing is drawn over the guest's "
                                   "window any more.",
                                   ns, cr, cg, cb);
                }
            }
            break;
        }
        case RenderCommand::DRAW_CAPTURED: {
            if (!d3d12Initialized_) break;
            static thread_local D3D12Backend::PreparedDraw s_serialPrep;
            static thread_local DrawStage1Meta s_serialMeta;
            (void)HarvestWriteWatchForRenderThread();
            PrepareDrawStage1(cmd, s_serialPrep, s_serialMeta);
            RecordPreparedDraw(cmd, s_serialPrep, s_serialMeta);
            break;
        }
        case RenderCommand::DRAW_MARKER: {
            if (!d3d12Initialized_) break;
            const auto& mk = std::get<DrawMarkerCommand>(cmd.data);
            static StatCtr<uint32_t> markerCount{0};
            const uint32_t n = markerCount.fetch_add(1) + 1;
            if (n <= 10 || (n % 500) == 0)
                MCLA_LOG_INFO("RenderThread: DRAW-MARKER #{} seq={} prim={} numIdx={}",
                              n, mk.seq, mk.prim, mk.numIdx);

            struct MarkerVertex { float pos[3]; float color[4]; };
            const float gx = static_cast<float>(mk.seq % 40u) / 40.0f * 2.0f - 1.0f;
            const float gy = static_cast<float>((mk.seq / 40u) % 23u) / 23.0f * 2.0f - 1.0f;
            const float s = 0.018f;
            const float h = static_cast<float>(mk.seq % 7u) / 7.0f;
            const MarkerVertex verts[4] = {
                { { gx - s, gy - s, 0.0f }, { h, 1.0f - h, 0.35f, 1.0f } },
                { { gx + s, gy - s, 0.0f }, { 1.0f - h, h, 0.35f, 1.0f } },
                { { gx + s, gy + s, 0.0f }, { 0.35f, h, 1.0f - h, 1.0f } },
                { { gx - s, gy + s, 0.0f }, { h, 0.35f, 1.0f - h, 1.0f } },
            };
            static const uint16_t quadIdx[6] = { 0, 1, 2, 0, 2, 3 };

            D3D12Backend::DynamicMeshDesc desc = {};
            desc.vertexBytes = verts;
            desc.vertexBytesSize = sizeof(verts);
            desc.vertexStride = sizeof(MarkerVertex);
            desc.vertexCount = 4;
            desc.indexed = true;
            desc.indexBytes = quadIdx;
            desc.indexBytesSize = sizeof(quadIdx);
            desc.indexFormat = DXGI_FORMAT_R16_UINT;
            desc.indexCount = 6;

            backend_.DrawDynamicMesh(desc);
            break;
        }
        case RenderCommand::RESOLVE_GUEST: {
            if (!d3d12Initialized_) break;
            ResolveCommand resolve = std::get<ResolveCommand>(cmd.data);
            resolve.commandOrder = cmd.commandOrder;
            (void)backend_.ExecuteGuestResolve(resolve);
            if (resolve.rbTicket) g_vinylRbDone.store(resolve.rbTicket, std::memory_order_release);
            break;
        }
        case RenderCommand::CLEAR_GUEST: {
            if (!d3d12Initialized_) break;
            backend_.ExecuteGuestClear(std::get<ClearCommand>(cmd.data));
            break;
        }
        case RenderCommand::QUERY_OP: {
            static const bool s_noOccQuery = [] {
                const char* e = std::getenv("MCLA_NO_OCCLUSION_QUERY");
                const char* e2 = std::getenv("MCLA_NO_HW_ZPD");
                return (e && e[0] == '1') || (e2 && e2[0] == '1');
            }();
            if (!d3d12Initialized_ || s_noOccQuery) break;
            (void)backend_.ExecuteQueryOp(std::get<QueryOpCommand>(cmd.data));
            break;
        }
        case RenderCommand::RESIZE: {
            if (!d3d12Initialized_) break;
            const auto& r = std::get<ResizeCommand>(cmd.data);
            MCLA_LOG_INFO("RenderThread: RESIZE {}x{}", r.width, r.height);
            backend_.Resize(r.width, r.height);
            break;
        }
        case RenderCommand::DRAW_INDEXED:
        case RenderCommand::SET_VERTEX_BUFFERS:
        case RenderCommand::SET_INDEX_BUFFER:
        case RenderCommand::NOOP:
            break;
    }
}

void RenderThread::RecordPreparedDraw(const RenderCommand& cmd, D3D12Backend::PreparedDraw& prep,
                                      DrawStage1Meta& meta) {
    if (prep.valid) {
        if (prep.foldedClearRect) {
            STALL_STAGE("drawcall");
            if (backend_.ExecuteFoldedClearRect(prep)) {
                s_1sDrawn[meta.primSlot].fetch_add(1, std::memory_order_relaxed);
                s_cpDrawn.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            const uint32_t sc = (prep.desc.streamCount > 0 && prep.desc.streamCount <= 4u)
                                    ? prep.desc.streamCount
                                    : 1u;
            for (uint32_t s = 0; s < sc; ++s) {
                if (prep.vbCleanHit[s] || prep.vbCheckPersistent[s]) {
                    const void* vp = (s == 0) ? (prep.vb.empty() ? nullptr : prep.vb.data())
                                              : (prep.vbStreamsExtra[s - 1].empty() ? nullptr : prep.vbStreamsExtra[s - 1].data());
                    const uint32_t vsz = prep.vbCleanHit[s]
                        ? prep.desc.residentVbBytes[s]
                        : ((s == 0) ? static_cast<uint32_t>(prep.vb.size())
                                    : static_cast<uint32_t>(prep.vbStreamsExtra[s - 1].size()));
                    const D3D12_GPU_VIRTUAL_ADDRESS gva = ResolveOrPromoteR1Geo(
                        backend_, prep.vbPersistentKey[s], prep.vbContentHash[s],
                        vp, vsz, prep.streamStrides[s],
                        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        prep.vbBasePage[s], prep.vbPageCount[s], prep.vbEpochSnap[s],
                        0u, prep.vbCleanHit[s]);
                    if (gva != 0) {
                        prep.desc.residentVbGpu[s] = gva;
                        prep.desc.residentVbBytes[s] = prep.vbCleanHit[s] ? prep.desc.residentVbBytes[s] : vsz;
                        prep.desc.residentVbStride[s] = prep.streamStrides[s];
                    } else if (prep.vbCleanHit[s]) {
                        prep.desc.residentVbGpu[s] = 0;
                        if (g_p0BlackProbe) g_p0BlackGeoDrop.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (prep.desc.indexed && (prep.ibCleanHit || prep.ibCheckPersistent)) {
                const uint32_t isz = prep.ibCleanHit ? prep.desc.residentIbBytes
                                                             : static_cast<uint32_t>(prep.ib.size());
                const D3D12_GPU_VIRTUAL_ADDRESS igva = ResolveOrPromoteR1Geo(
                    backend_, prep.ibPersistentKey, prep.ibContentHash,
                    prep.ib.empty() ? nullptr : prep.ib.data(),
                    isz, 0u, D3D12_RESOURCE_STATE_INDEX_BUFFER,
                    prep.ibBasePage, prep.ibPageCount, prep.ibEpochSnap,
                    meta.tcMaxIndex, prep.ibCleanHit);
                if (igva != 0) {
                    prep.desc.residentIbGpu = igva;
                    prep.desc.residentIbBytes = isz;
                } else if (prep.ibCleanHit) {
                    prep.desc.residentIbGpu = 0;
                }
            }
            STALL_STAGE("drawcall");
            const uint64_t cpDrawCallsBefore = backend_.Stats().drawsIssued;
            const bool beganFrame = backend_.BeginFrameForDraw();
            const bool drew = beganFrame
                ? backend_.DrawDynamicMeshWithPipeline(prep.desc, prep.pso)
                : false;
            const bool cpIssuedDrawCall =
                beganFrame && (backend_.Stats().drawsIssued != cpDrawCallsBefore);
            if (!drew && backend_.HasActiveOcclusionQueries()) {
                static std::atomic<uint32_t> s_od{0};
                const uint32_t n = ++s_od;
                if (n <= 16 || (n % 500) == 0)
                    MCLA_LOG_WARN("OCC-DRAW-DROP #{} why=backend-refused beganFrame={} refuseLine={}",
                                  n, beganFrame ? 1 : 0, backend_.DrawRefuseLine());
            }
            FinalizeDrawAccounting(cmd, prep, meta, beganFrame, drew, cpIssuedDrawCall);
        }
    } else if (backend_.HasActiveOcclusionQueries()) {
        static std::atomic<uint32_t> s_os{0};
        const uint32_t n = ++s_os;
        if (n <= 16 || (n % 500) == 0)
            MCLA_LOG_WARN("OCC-DRAW-DROP #{} why=stage1-invalid (PrepareDrawStage1 left prep.valid=false)", n);
    }
    if (!prep.valid && g_p0BlackProbe) g_p0BlackStage1Skip.fetch_add(1, std::memory_order_relaxed);
    prep.ResetForReuse();
    meta.Reset();
}

void RenderThread::PrepareDrawStage1(const RenderCommand& cmd,
                                     D3D12Backend::PreparedDraw& prep,
                                     DrawStage1Meta& meta) {
    prep.commandOrder = cmd.commandOrder;
    prep.desc.commandOrder = cmd.commandOrder;
    struct Stage1TimerGuard {
        ~Stage1TimerGuard() {
            if (g_tempPerfStages && (t_isRenderThread || tl_perfBank != 0)) TempPerfStagePause();
        }
    } stage1TimerGuard;
    do {
            const auto& dc = std::get<DrawCapturedCommand>(cmd.data);
            mcla::renderer::PipelineState derived{};
            bool applyClipDisableRescaleForDraw = false;
            const uint32_t n = prep.drawSeq
                                   ? static_cast<uint32_t>(prep.drawSeq)
                                   : (g_stage1DrawCount.fetch_add(1, std::memory_order_relaxed) + 1u);
            prep.drawSeq = n;
            const int64_t drawTopNs = NowNs();
            if (t_isRenderThread) {
                g_consumerDrawSeq.store(dc.cpSeq, std::memory_order_relaxed);
                g_consumerDrawNs.store(drawTopNs, std::memory_order_relaxed);
                MaybeLogRender1s(drawTopNs);
            }
            uint32_t& primSlot = meta.primSlot;
            primSlot = (dc.primitiveTopology < 16u) ? dc.primitiveTopology : 15u;
            if (primSlot != 4u && primSlot != 6u && primSlot != 8u)
                s_1sLastOtherPrim.store(dc.primitiveTopology, std::memory_order_relaxed);
            s_1sConsumed[primSlot].fetch_add(1, std::memory_order_relaxed);
            STALL_STAGE("draw-top");
            if (n <= 10 || (n % 500) == 0)
                MCLA_LOG_INFO("RenderThread: DRAW_CAPTURED #{} op=0x{:02X} src={} "
                              "prim={} ib={:08X}+{}B fmt={}B swap={} numIdx={} "
                              "idxOff={:08X} vb={:08X}+{}B stride={} "
                              "vbFmt=vf{}/dxgi{}/{}B descs={}/{} "
                              "psoHash={:016X}",
                              n, dc.opcode, dc.sourceSelect, dc.primitiveTopology,
                              dc.ibBase, dc.ibSize, dc.ibFmt, dc.ibSwap,
                              dc.numIndices, dc.idxOffset, dc.vbBase, dc.vbSize,
                              dc.vbStride, dc.vbFormat.xenos, dc.vbFormat.dxgi,
                              dc.vbFormat.bytes, dc.vbFullCount, dc.vbDescCount,
                              dc.psoHash);

            auto& guestMem = mcla::kernel::GuestMemoryHeap::Instance();

            {
                const auto& rs = dc.rasterState;
                const bool vsAddr = (dc.vsProgram.present != 0u &&
                                     dc.vsProgram.embedded == 0u);
                const bool psAddr = (dc.psProgram.present != 0u &&
                                     dc.psProgram.embedded == 0u);
                (vsAddr ? s_cpProgVsAddr : s_cpProgVsAbsent)
                    .fetch_add(1, std::memory_order_relaxed);
                (psAddr ? s_cpProgPsAddr : s_cpProgPsAbsent)
                    .fetch_add(1, std::memory_order_relaxed);
                const bool c0 =
                    (rs.presentMask & (1u << CpSnapshotReg::kCpSnapPaClipCntl)) != 0u;
                const bool c1 = (rs.presentMask &
                                 (1u << CpSnapshotReg::kCpSnapPaSuScModeCntl)) != 0u;
                const bool c2 =
                    (rs.presentMask & (1u << CpSnapshotReg::kCpSnapPaClVteCntl)) != 0u;
                if (c0) s_cpRsCovPaClipCntl.fetch_add(1, std::memory_order_relaxed);
                if (c1) s_cpRsCovPaSuScModeCntl.fetch_add(1, std::memory_order_relaxed);
                if (c2) s_cpRsCovPaClVteCntl.fetch_add(1, std::memory_order_relaxed);
                if (c0 && c1 && c2) s_cpRsAll3.fetch_add(1, std::memory_order_relaxed);
            }

            auto refuse = [&](const char *what, StatCtr<uint32_t> &c,
                              const char *detail) {
                s_1sSkipped[primSlot].fetch_add(1, std::memory_order_relaxed);
                const uint32_t k = c.fetch_add(1, std::memory_order_relaxed) + 1;
                if (k <= 8 || (k % 200) == 0) {
                    MCLA_LOG_ERROR("TEMP-DRAW-REFUSE #{} what={} draw={} prim={} ib={:08X}+{}B "
                                   "numIdx={} vb={:08X}+{}B stride={} vsProg={:08X}/p{}/{}d {}",
                                   k, what, n, dc.primitiveTopology, dc.ibBase, dc.ibSize, dc.numIndices,
                                   dc.vbBase, dc.vbSize, dc.vbStride, dc.vsProgram.guestAddr, dc.vsProgram.present, dc.vsProgram.dwords, detail);
                    MCLA_LOG_WARN("DRAW-CP-REFUSE #{} what={} draw={} ib={:08X}+{}B "
                                  "numIdx={} vb={:08X}+{}B stride={} {}",
                                  k, what, n, dc.ibBase, dc.ibSize, dc.numIndices,
                                  dc.vbBase, dc.vbSize, dc.vbStride, detail);
                }
            };

            static StatCtr<uint32_t> s_cpCensus{0};
            const uint32_t cc = s_cpCensus.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (cc <= 4u || (cc % 200u) == 0u) {

                uint32_t ds = s_deriveAttempted.load(std::memory_order_relaxed);
                uint32_t dok = s_deriveOk.load(std::memory_order_relaxed);
                uint32_t drf = s_deriveRefused.load(std::memory_order_relaxed);

                const uint32_t maskSoFar =
                    s_deriveMaskOr.load(std::memory_order_relaxed);
                char reasons[512] = {};
                mcla::renderer::FormatPipelineRefusal(maskSoFar, reasons,
                                                      sizeof(reasons));
                MCLA_LOG_DEBUG(
                    "PC-DERIVE #{} attempted={} ok={} refused={} "
                    "refusedMaskSoFar=0x{:08X} reasons={} "
                    "|| byReason(stateNotDerived={} emptyHlsl={} noDevice={} "
                    "noRootSig={} emptyInputLayout={} layoutDeclMismatch={} "
                    "unsupportedPolyMode={} unsupportedTopology={} "
                    "srvOutsideT0T3={} samplerNotS0={} "
                    "unmeasuredDepthRequired={} queueSaturated={} "
                    "no2205={} no2204={} no2206={} viewportExtents={} "
                    "noPolyOffsetFront={} noPolyOffsetBack={} noDepthInfo={}) "
                    "|| noVsProgram={} noPsProgram={} noTranslatedPso={} "
                    "rectList(expanded={} refused={})",
                    cc, ds, dok, drf, maskSoFar, reasons,
                    s_deriveRefusedByBit[0].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[1].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[2].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[3].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[4].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[5].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[6].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[7].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[8].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[9].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[10].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[11].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[12].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[13].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[14].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[15].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[16].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[17].load(std::memory_order_relaxed),
                    s_deriveRefusedByBit[18].load(std::memory_order_relaxed),
                    s_deriveNoVsProgram.load(std::memory_order_relaxed),
                    s_deriveNoPsProgram.load(std::memory_order_relaxed),
                    s_deriveNoTranslatedPso.load(std::memory_order_relaxed),
                    s_rectListExpanded.load(std::memory_order_relaxed),
                    s_rectListRefused.load(std::memory_order_relaxed));

                MCLA_LOG_DEBUG(
                    "DRAW-CP-CENSUS #{} consumed={} drawn={} topologyAssigned={} "
                    "|| src-unsupported={} ib-empty={} ib-wrap={} numidx-zero={} "
                    "ib-swap-unhandled={} ib-short={} ib-unreadable={} "
                    "vb-missing={} vb-fmt-unmapped={} vb-fmt-stride={} "
                    "vb-fmt-short={} vb-short={} || prim-rect-list={} "
                    "prim-unmappable={} state-refused={} no-vs-program={} "
                    "no-ps-program={} no-translated-pso={} backendPrimRect={} "
                    "backendPrimTotal={} | vsProgAddr={} psProgAddr={} "
                    "vsProgAbsent={} psProgAbsent={} rsCov2204={} rsCov2205={} "
                    "rsCov2206={} rsAll3={} noColorInfo={} colorFmtUnmapped={}",
                    cc, n - 1u,
                    s_cpDrawn.load(std::memory_order_relaxed),
                    s_cpTopologyAssigned.load(std::memory_order_relaxed),
                    s_cpRefuseSrc.load(std::memory_order_relaxed),
                    s_cpRefuseIbEmpty.load(std::memory_order_relaxed),
                    s_cpRefuseIbWrap.load(std::memory_order_relaxed),
                    s_cpRefuseNumIdx.load(std::memory_order_relaxed),
                    s_cpRefuseSwap.load(std::memory_order_relaxed),
                    s_cpRefuseIbShort.load(std::memory_order_relaxed),
                    s_cpRefuseIbUnreadable.load(std::memory_order_relaxed),
                    s_cpRefuseVbMissing.load(std::memory_order_relaxed),
                    s_cpRefuseVbFmtUnmapped.load(std::memory_order_relaxed),
                    s_cpRefuseVbFmtStride.load(std::memory_order_relaxed),
                    s_cpRefuseVbFmtShort.load(std::memory_order_relaxed),
                    s_cpRefuseVbShortRefused.load(std::memory_order_relaxed),
                    s_cpRefusePrimRect.load(std::memory_order_relaxed),
                    s_cpRefusePrimOther.load(std::memory_order_relaxed),
                    s_cpRefuseStateRefused.load(std::memory_order_relaxed),
                    s_cpRefuseNoVsProgram.load(std::memory_order_relaxed),
                    s_cpRefuseNoPsProgram.load(std::memory_order_relaxed),
                    s_cpRefuseNoPso.load(std::memory_order_relaxed),
                    D3D12Backend::PrimTypeRefusalCount(0x08u),
                    D3D12Backend::PrimTypeRefusalTotal(),

                    s_cpProgVsAddr.load(std::memory_order_relaxed),
                    s_cpProgPsAddr.load(std::memory_order_relaxed),
                    s_cpProgVsAbsent.load(std::memory_order_relaxed),
                    s_cpProgPsAbsent.load(std::memory_order_relaxed),
                    s_cpRsCovPaClipCntl.load(std::memory_order_relaxed),
                    s_cpRsCovPaSuScModeCntl.load(std::memory_order_relaxed),
                    s_cpRsCovPaClVteCntl.load(std::memory_order_relaxed),
                    s_cpRsAll3.load(std::memory_order_relaxed),

                    s_cpRefuseNoColorInfo.load(std::memory_order_relaxed),
                    s_cpRefuseColorFmtUnmapped.load(std::memory_order_relaxed));
            }

            const bool& indexed = meta.indexed;
            meta.indexed = (dc.sourceSelect == 0u);
            if (!indexed && dc.sourceSelect != 2u) {
                refuse("src-unsupported", s_cpRefuseSrc,
                       "- source_select is kImmediate (1) or the invalid class "
                         "(3). Upstream issues no draw for either: it logs and "
                         "sets draw_succeeded=0 (command_processor.cc:1348-1356), "
                         "or takes the default arm (:1362-1366). NOT treated as "
                         "kAutoIndex, because upstream does not either.");
                break;
            }
            if (indexed && dc.ibSize == 0u) {
                refuse("ib-empty", s_cpRefuseIbEmpty,
                       "- kDMA draw with VGT_DMA_SIZE.num_words == 0: no index "
                         "elements. A kAutoIndex draw has ibSize == 0 by "
                         "construction and is NOT this case.");
                break;
            }
            if (indexed &&
                static_cast<uint64_t>(dc.ibBase) + static_cast<uint64_t>(dc.ibSize) >
                    0x100000000ull) {
                refuse("ib-wrap", s_cpRefuseIbWrap,
                       "- index range leaves the 4 GiB guest window; NOT read.");
                break;
            }

            if (dc.numIndices == 0u) {
                refuse("numidx-zero", s_cpRefuseNumIdx,
                       "- VGT_DRAW_INITIATOR.num_indices == 0: a draw of nothing.");
                break;
            }

            {
                static const bool s_noCullBoth = [] { const char* e = std::getenv("MCLA_NO_CULLBOTH_SKIP"); return e && e[0] == '1'; }();
                if (!s_noCullBoth && (dc.rasterState.presentMask & (1u << CpSnapshotReg::kCpSnapPaSuScModeCntl)) &&
                    (dc.rasterState.regs[CpSnapshotReg::kCpSnapPaSuScModeCntl] & 3u) == 3u) {
                    static std::atomic<uint32_t> s_cullBoth{0};
                    const uint32_t cn = s_cullBoth.fetch_add(1, std::memory_order_relaxed) + 1u;
                    if (cn <= 8u || (cn % 20000u) == 0u)
                        MCLA_LOG_WARN("PC-CULL-BOTH-SKIP #{} draw={} prim={} numIdx={} suScMode={:08X}", cn, n,
                                      dc.primitiveTopology, dc.numIndices, dc.rasterState.regs[CpSnapshotReg::kCpSnapPaSuScModeCntl]);
                    s_1sSkipped[primSlot].fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }

            static const bool s_noWwGlobal = [] {
                const char* e = std::getenv("MCLA_NO_WRITE_WATCH");
                return e && e[0] == '1';
            }();
            static const bool s_noPersistentGeo = [] {
                const char* e = std::getenv("MCLA_NO_PERSISTENT_GEO");
                return e && e[0] == '1';
            }();
            static const bool s_noMultistream = [] {
                const char* e = std::getenv("MCLA_NO_MULTISTREAM");
                return e && e[0] == '1';
            }();
            static const bool s_noClearFastpath = [] {
                const char* e = std::getenv("MCLA_NO_CLEAR_FASTPATH");
                return e && e[0] == '1';
            }();
            static const bool s_noMrt = [] {
                const char* e = std::getenv("MCLA_NO_MRT");
                return e && e[0] == '1';
            }();
            static const bool s_noYFlip = [] {
                const char* e = std::getenv("MCLA_NO_YFLIP");
                return e && e[0] == '1';
            }();
            const bool wwActive = !s_noWwGlobal && mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire);

            static thread_local IndexTranscode tc;
            tc.count = 0;
            tc.maxIndex = 0;
            tc.isWide = false;
            if (indexed) {
                uint32_t ibStrideBytes = 0;
                bool wideIndex = false;
                if (!XenosIndexElement(dc.ibSwap, ibStrideBytes, wideIndex)) {
                    refuse("ib-swap-unhandled", s_cpRefuseSwap,
                           "- VGT_DMA_SIZE.swap_mode has no D3D12 index element; "
                             "refusing rather than guessing a byte order.");
                    break;
                }

                const uint64_t want = static_cast<uint64_t>(dc.numIndices) *
                                      static_cast<uint64_t>(ibStrideBytes);
                if (want > static_cast<uint64_t>(dc.ibSize)) {
                    refuse("ib-short", s_cpRefuseIbShort,
                           wideIndex
                               ? "- num_indices * 4B element stride exceeds the "
                                 "resolved index buffer; the draw would read past its "
                                 "own end."
                               : "- num_indices * element stride exceeds the resolved "
                                 "index buffer; the draw would read past its own end.");
                    break;
                }
                if (!guestMem.IsValid(dc.ibBase, dc.ibSize)) {
                    refuse("ib-unreadable", s_cpRefuseIbUnreadable,
                           "- resolved index buffer is outside the guest window.");
                    break;
                }

                const uint32_t ibNeed = static_cast<uint32_t>(std::min<uint64_t>(dc.ibSize, uint64_t(dc.numIndices) * ibStrideBytes));
                const bool ibCanPersist = wwActive && !s_noPersistentGeo &&
                                          dc.primitiveTopology != 6u && dc.primitiveTopology != 13u &&
                                          ibNeed >= 128u;
                const uint64_t ibKey = ibCanPersist
                    ? MakeR1GeoKey(dc.ibBase, ibNeed,
                                   (uint64_t(dc.ibSwap) << 32) | (uint64_t(dc.idxOffset) << 16) | dc.numIndices,
                                   0x49420001ull)
                    : 0ull;
                if (ibCanPersist) {
                    std::shared_lock<std::shared_mutex> rlk(s_r1GeoMutex);
                    auto it = s_r1GeoTracker.find(ibKey);
                    if (it != s_r1GeoTracker.end() && !it->second.transient &&
                        it->second.gpuVa != 0 && it->second.pageCount > 0 &&
                        it->second.sizeBytes == ibNeed &&
                        mcla::kernel::GuestPageRangeMatchesEpochs(
                            it->second.basePage, it->second.pageCount, it->second.epochs.data())) {
                        prep.ibCleanHit = true;
                        prep.ibPersistentKey = ibKey;
                        prep.ibContentHash = it->second.contentHash;
                        prep.desc.residentIbBytes = it->second.sizeBytes;
                        tc.isWide = wideIndex;
                        tc.count = dc.numIndices;
                        tc.maxIndex = it->second.maxIndex;
                    }
                }
                if (!prep.ibCleanHit) {
                    if (ibCanPersist) {
                        mcla::kernel::SnapshotGuestPageEpochs(
                            dc.ibBase, ibNeed, prep.ibEpochSnap, &prep.ibBasePage, &prep.ibPageCount);
                    }
                    static thread_local std::vector<uint8_t> ibRaw;
                    if (ibRaw.size() < ibNeed) ibRaw.resize(ibNeed);
                    if (!guestMem.ReadBytes(dc.ibBase, ibRaw.data(), ibNeed)) {
                        refuse("ib-read-failed", s_cpRefuseIbUnreadable,
                               "- ReadBytes on the validated index buffer failed.");
                        break;
                    }
                    if (!TranscodeXenosIndices(ibRaw.data(), dc.numIndices, dc.ibSwap, tc)) {
                        refuse("ib-transcode-failed", s_cpRefuseSwap,
                               "- index transcode refused the swap mode after the gate "
                                 "accepted it (unreachable; kept so a future swap mode "
                                 "cannot slip through silently).");
                        break;
                    }
                    if (ibCanPersist && prep.ibPageCount > 0) {
                        prep.ibCheckPersistent = true;
                        prep.ibPersistentKey = ibKey;
                    }
                }

                {
                    const uint32_t m =
                        s_cpIndexMeasured.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (m <= 8 || (m % 200) == 0)
                        MCLA_LOG_INFO("DRAW-CP-INDEX #{} va={:08X} elem={}B swap={} "
                                      "count={} maxIndex={} ({} bit) - vertex bytes "
                                      "needed >= {} * stride",
                                      m, dc.ibBase, ibStrideBytes, dc.ibSwap, tc.count,
                                      tc.maxIndex, tc.isWide ? 32 : 16, tc.maxIndex);
                }
            }

            if (dc.vbBase == 0u || dc.vbSize == 0u || dc.vbStride == 0u) {
                refuse("vb-missing", s_cpRefuseVbMissing,
                       indexed
                           ? "- index data is REAL and measured (see "
                             "DRAW-CP-INDEX), but no vertex buffer descriptor "
                             "exists: on the Xenos the VB addresses are computed "
                             "by executing the fetch-shader program, and "
                             "src/gpu_cp.cpp's CpExecImLoad reads the PM4_IM_LOAD "
                             "payloads and discards them, so there is no program "
                             "and therefore no address. NOT substituted with a "
                             "synthetic shape."
                           : "- a NON-INDEXED draw needs no index buffer, so this "
                             "is the whole geometry: the fetch/VB descriptor the CP "
                             "bridge decoded is absent or incomplete (vbBase/vbSize/"
                             "vbStride), so there is no vertex stream to draw. NOT "
                             "substituted with a synthetic shape.");
                break;
            }

            std::vector<uint8_t>& vb = prep.vb;
            std::vector<mcla::native::D3D12Backend::GuestTextureEntry>&
                guestTextures = prep.guestTextures;

            std::vector<std::vector<uint8_t>>& texPayloads = prep.texOwnedPayloads;
            static thread_local std::vector<uint32_t> texW;
            static thread_local std::vector<uint32_t> texH;
            guestTextures.clear();
            texPayloads.clear();

            mcla::native::HostSamplerDesc guestSamplerTab[mcla::renderer::kShaderSamplerCount]{};
            uint32_t guestSamplerMask = 0;
            static const bool s_guestSamplers = []() {
                const char* e = std::getenv("MCLA_TEMP_GUEST_SAMPLER");
                return !(e && e[0] == '0');
            }();
            const uint32_t texCount = std::min<uint32_t>(
                dc.textureCount, static_cast<uint32_t>(mcla::native::kCpMaxTextureDescriptors));
            texW.clear();
            texH.clear();
            guestTextures.reserve(texCount);
            texPayloads.reserve(texCount);
            texW.reserve(texCount);
            texH.reserve(texCount);

            struct TexSetMemo {
                uint32_t n = 0;
                uint8_t key[kTexSetKeyMax];
                uint32_t keyLen = 0;
                bool ww = false;
                uint64_t seq = 0;
                int64_t pres = -1;
                std::vector<mcla::native::D3D12Backend::GuestTextureEntry> entries;
                std::vector<uint32_t> w, h;
                std::vector<std::weak_ptr<const std::vector<uint8_t>>> lins;
                mcla::native::HostSamplerDesc smp[mcla::renderer::kShaderSamplerCount]{};
                uint32_t smpMask = 0;
            };
            static thread_local TexSetMemo s_texSetMemo[16];
            static const bool s_texSetMemoOn = [] {
                auto on = [](const char* n) { const char* e = std::getenv(n); return !(e && e[0] == '1'); };
                return on("MCLA_NO_TEXSET_MEMO") && on("MCLA_TEMP_NO_UNTILE_WINDOW") && on("MCLA_NO_TEXPLAN_MEMO");
            }();
            static const bool s_tsNoWw = [] { const char* e = std::getenv("MCLA_NO_WRITE_WATCH"); return e && e[0] == '1'; }();
            uint8_t tsKey[kTexSetKeyMax];
            uint32_t tsKeyLen = 0;
            TexSetMemo* tsSlot = nullptr;
            const bool tsWw = !s_tsNoWw && mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire);
            const uint64_t tsSeq0 = g_wwBurstSeq.load(std::memory_order_acquire);
            const int64_t tsPres0 = static_cast<int64_t>(backend_.PresentedFrames());
            uint32_t texSetCached = 0;
            std::vector<std::weak_ptr<const std::vector<uint8_t>>>* tsLins = nullptr;
            static thread_local std::vector<std::weak_ptr<const std::vector<uint8_t>>> s_tsLinsScratch;
            bool texSetHit = false;
            if (s_texSetMemoOn && texCount > 0u) {
                for (uint32_t ti = 0; ti < texCount; ++ti) {
                    uint8_t* k = tsKey + ti * 36u;
                    std::memcpy(k, dc.textureDescriptorBytes[ti], 24);
                    k[24] = dc.textureFetchSlot[ti]; k[25] = k[26] = k[27] = 0;
                    std::memcpy(k + 28, &dc.texturePoolVa[ti], 4);
                    std::memcpy(k + 32, &dc.texturePoolVaMip[ti], 4);
                }
                tsKeyLen = texCount * 36u;
                uint64_t kh = 0xcbf29ce484222325ull ^ texCount;
                for (uint32_t i = 0; i + 8u <= tsKeyLen; i += 8u) {
                    uint64_t w; std::memcpy(&w, tsKey + i, 8);
                    kh = (kh ^ w) * 0x100000001b3ull; kh ^= kh >> 29;
                }
                if (tsKeyLen & 7u) { uint32_t w; std::memcpy(&w, tsKey + tsKeyLen - 4u, 4); kh = (kh ^ w) * 0x100000001b3ull; kh ^= kh >> 29; }
                tsSlot = &s_texSetMemo[kh & 15u];
                if (tsSlot->n == texCount && tsSlot->keyLen == tsKeyLen && tsSlot->ww == tsWw &&
                    (tsWw ? tsSlot->seq == tsSeq0 : tsSlot->pres == tsPres0) &&
                    std::memcmp(tsSlot->key, tsKey, tsKeyLen) == 0) {
                    const size_t hold0 = prep.texHold.size();
                    texSetHit = true;
                    for (const auto& wl : tsSlot->lins) {
                        auto sl = wl.lock();
                        if (!sl) { texSetHit = false; break; }
                        prep.texHold.push_back(std::move(sl));
                    }
                    if (texSetHit) {
                        guestTextures.assign(tsSlot->entries.begin(), tsSlot->entries.end());
                        texW.assign(tsSlot->w.begin(), tsSlot->w.end());
                        texH.assign(tsSlot->h.begin(), tsSlot->h.end());
                        texPayloads.resize(texCount);
                        std::memcpy(guestSamplerTab, tsSlot->smp, sizeof(guestSamplerTab));
                        guestSamplerMask = tsSlot->smpMask;
                    } else {
                        prep.texHold.resize(hold0);
                    }
                }
                if (!texSetHit) { s_tsLinsScratch.clear(); tsLins = &s_tsLinsScratch; }
            }

            for (uint32_t ti = 0; ti < (texSetHit ? 0u : texCount); ++ti) {
                STALL_STAGE("tex-loop");
                mcla::native::D3D12Backend::GuestTextureEntry e{};
                e.descriptorIndex = dc.textureFetchSlot[ti];
                for (uint32_t b = 0; b < 24u; ++b) {
                    e.descriptorBytes[b] = dc.textureDescriptorBytes[ti][b];
                }
                e.mipPayloads[0] = nullptr;
                e.mipBytes[0] = 0;
                e.mipCount = 0;

                struct TexDescMemoKey {
                    uint8_t b[24];
                    uint32_t idx;
                    uint64_t gen;
                };
                struct TexDescMemoEnt {
                    TexDescMemoKey key{};
                    bool occupied = false;
                    bool ok = false;
                    mcla::native::GuestTextureDesc desc{};
                };
                static thread_local TexDescMemoEnt s_texdescMemo[16];

                static const bool s_noTexdescMemo = [] {
                    const char* ev = std::getenv("MCLA_TEXDESC_MEMO");
                    return !(ev && ev[0] == '1');
                }();
                static StatCtr<uint32_t> s_tdHit{0}, s_tdMiss{0};
                const uint64_t tdGen = g_wwBurstSeq.load(std::memory_order_acquire);
                TexDescMemoEnt* tdSlot = nullptr;
                if (!s_noTexdescMemo) {
                    uint64_t kh = 0xcbf29ce484222325ull;
                    for (uint32_t i = 0; i < 24u; ++i)
                        kh = (kh ^ e.descriptorBytes[i]) * 0x100000001b3ull;
                    kh = (kh ^ e.descriptorIndex) * 0x100000001b3ull;
                    kh = (kh ^ tdGen) * 0x100000001b3ull;
                    tdSlot = &s_texdescMemo[kh & 15u];
                }

                mcla::native::GuestTextureDesc gtd{};
                bool decodeOk = false;
                bool tdHit = false;
                if (tdSlot && tdSlot->occupied &&
                    tdSlot->key.idx == e.descriptorIndex &&
                    tdSlot->key.gen == tdGen &&
                    std::memcmp(tdSlot->key.b, e.descriptorBytes, 24) == 0) {
                    gtd = tdSlot->desc;
                    decodeOk = tdSlot->ok;
                    tdHit = true;
                }
                if (!tdHit) {
                    decodeOk = mcla::native::DecodeGuestTextureDescriptor(e.descriptorBytes, gtd) &&
                               gtd.valid;
                    if (tdSlot) {
                        std::memcpy(tdSlot->key.b, e.descriptorBytes, 24);
                        tdSlot->key.idx = e.descriptorIndex;
                        tdSlot->key.gen = tdGen;
                        tdSlot->desc = gtd;
                        tdSlot->ok = decodeOk;
                        tdSlot->occupied = true;
                    }
                }
                if (!s_noTexdescMemo) {
                    const uint32_t cn = tdHit
                        ? s_tdHit.fetch_add(1, std::memory_order_relaxed) + 1u
                        : s_tdMiss.fetch_add(1, std::memory_order_relaxed) + 1u;
                    if (cn <= 8u || (cn % 1000u) == 0u) {
                        MCLA_LOG_ERROR("TEXDESC-MEMO {} n={} hit={} miss={} ti={} idx={}",
                                       tdHit ? "HIT" : "MISS", cn,
                                       s_tdHit.load(std::memory_order_relaxed),
                                       s_tdMiss.load(std::memory_order_relaxed),
                                       ti, e.descriptorIndex);
                    }
                }
                if (!decodeOk) {
                    guestTextures.push_back(e);
                    texPayloads.push_back({});
                    texW.push_back(0);
                    texH.push_back(0);
                    continue;
                }

                if (s_guestSamplers && e.descriptorIndex < mcla::renderer::kShaderSamplerCount) {
                    const char* samplerRefusal = nullptr;
                    mcla::native::HostSamplerDesc hs = mcla::native::DecodeGuestSamplerState(gtd, &samplerRefusal);
                    if (!samplerRefusal) {
                        guestSamplerTab[e.descriptorIndex] = hs;
                        guestSamplerMask |= 1u << e.descriptorIndex;
                    }
                }

                static StatCtr<uint32_t> s_texSlotDecide{0};
                const uint32_t tsdN =
                    s_texSlotDecide.fetch_add(1, std::memory_order_relaxed) + 1u;
                if (tsdN <= 8u || (tsdN % 20000u) == 0u) {
                    MCLA_LOG_INFO("TEX-SLOT-DECIDE #{} drawSeq={} ti={} dim={} fmt={} {}x{} "
                                  "curIdx={} curSlot={} poolVa={:08X} needForCube=2",
                                  tsdN, n, ti, static_cast<uint32_t>(gtd.dimension),
                                  gtd.xenosFormat, gtd.width, gtd.height,
                                  e.descriptorIndex, 1u + e.descriptorIndex,
                                  dc.texturePoolVa[ti]);
                }

                const bool is3D = (gtd.dimension == mcla::native::GuestTextureDimension::ThreeD);
                const bool isDS = (gtd.dimension == mcla::native::GuestTextureDimension::TwoDOrStacked &&
                                   gtd.stacked && gtd.depth > 1);
                static const bool s_noTexPlanMemo = [] {
                    const char* e = std::getenv("MCLA_NO_TEXPLAN_MEMO");
                    return e && e[0] == '1';
                }();
                const mcla::native::TextureImportPlan plan = [&] {
                    if (s_noTexPlanMemo) {
                        return mcla::native::PlanTextureImport(
                            gtd.xenosFormat, gtd.width, gtd.height, gtd.depthOrArraySize,
                            gtd.mipMaxLevel, gtd.endianness, gtd.tiled, gtd.packedMips,
                            is3D, isDS);
                    }
                    struct PlanMemoKey {
                        uint32_t xenosFormat = 0;
                        uint32_t w = 0, h = 0, depth = 0, mipMaxLevel = 0;
                        uint8_t endian = 0, tiled = 0, packedMips = 0, is3D = 0, isDS = 0;
                        bool valid = false;
                        bool operator==(const PlanMemoKey& o) const {
                            return valid && o.valid &&
                                   xenosFormat == o.xenosFormat && w == o.w && h == o.h &&
                                   depth == o.depth && mipMaxLevel == o.mipMaxLevel &&
                                   endian == o.endian && tiled == o.tiled &&
                                   packedMips == o.packedMips && is3D == o.is3D && isDS == o.isDS;
                        }
                    };
                    struct PlanMemoBucket {
                        PlanMemoKey keys[2];
                        mcla::native::TextureImportPlan plans[2];
                        uint8_t rr = 0;
                    };
                    static thread_local PlanMemoBucket s_planMemo[256];
                    const PlanMemoKey pk{
                        gtd.xenosFormat,
                        gtd.width, gtd.height, gtd.depthOrArraySize, gtd.mipMaxLevel,
                        static_cast<uint8_t>(gtd.endianness),
                        static_cast<uint8_t>(gtd.tiled ? 1 : 0),
                        static_cast<uint8_t>(gtd.packedMips ? 1 : 0),
                        static_cast<uint8_t>(is3D ? 1 : 0),
                        static_cast<uint8_t>(isDS ? 1 : 0),
                        true};
                    uint64_t ph = static_cast<uint64_t>(pk.xenosFormat) * 0x9E3779B97F4A7C15ULL;
                    ph ^= static_cast<uint64_t>(pk.w) * 0xBF58476D1CE4E5B9ULL;
                    ph ^= static_cast<uint64_t>(pk.h) * 0x94D049BB133111EBULL;
                    ph ^= static_cast<uint64_t>(pk.depth) * 0xD6E8FEB86659FD93ULL;
                    ph ^= (static_cast<uint64_t>(pk.mipMaxLevel) << 16) ^
                          (static_cast<uint64_t>(pk.endian) << 8) ^
                          (static_cast<uint64_t>(pk.tiled) << 3) ^
                          (static_cast<uint64_t>(pk.packedMips) << 2) ^
                          (static_cast<uint64_t>(pk.is3D) << 1) ^
                          static_cast<uint64_t>(pk.isDS);
                    ph ^= ph >> 33;
                    PlanMemoBucket& b = s_planMemo[ph & 255u];
                    if (b.keys[0] == pk) return b.plans[0];
                    if (b.keys[1] == pk) return b.plans[1];
                    mcla::native::TextureImportPlan computed = mcla::native::PlanTextureImport(
                        gtd.xenosFormat, gtd.width, gtd.height, gtd.depthOrArraySize,
                        gtd.mipMaxLevel, gtd.endianness, gtd.tiled, gtd.packedMips,
                        is3D, isDS);
                    const uint8_t way = b.rr & 1u;
                    b.rr ^= 1u;
                    b.keys[way] = pk;
                    b.plans[way] = computed;
                    return computed;
                }();
                if (!plan.ok) {
                    guestTextures.push_back(e);
                    texPayloads.push_back({});
                    texW.push_back(0);
                    texH.push_back(0);
                    continue;
                }

                const uint32_t bpb = plan.blockBytes ? plan.blockBytes
                                                     : mcla::native::GetTextureBytesPerBlock(gtd.xenosFormat);
                const uint32_t blocksX = (gtd.width + plan.blockWidth - 1) / plan.blockWidth;
                const uint32_t blocksY = (gtd.height + plan.blockHeight - 1) / plan.blockHeight;
                uint32_t inputPitch = (gtd.pitchTexels > 0)
                    ? ((gtd.pitchTexels + plan.blockWidth - 1) / plan.blockWidth)
                    : blocksX;
                if (inputPitch < blocksX) inputPitch = blocksX;
                uint32_t inputHeight = (gtd.height > 0)
                    ? ((gtd.height + plan.blockHeight - 1) / plan.blockHeight)
                    : blocksY;

                auto align32 = [](uint32_t v) { return (v + 31u) & ~31u; };
                const uint32_t storedPitch = align32(inputPitch);
                const uint32_t storedRows = align32(inputHeight);
                inputPitch = storedPitch;
                inputHeight = storedRows;
                uint32_t tiledSize = storedPitch * storedRows * bpb;
                if (tiledSize == 0) tiledSize = plan.linearByteSize;

                const uint32_t alignedReal = storedPitch * align32(blocksY) * bpb;
                const uint32_t tiledCap = std::max(plan.linearByteSize * 4, alignedReal);
                if (tiledSize > tiledCap) tiledSize = tiledCap;

                {
                    static StatCtr<uint32_t> s_tsizeRef{0};
                    const uint64_t lin = plan.linearByteSize;

                    const bool dimsWild =
                        gtd.width > 16384u || gtd.height > 16384u ||
                        gtd.pitchTexels > 16384u;
                    if (dimsWild || lin > 67108864ull || tiledSize > 268435456u) {
                        const uint32_t n = s_tsizeRef.fetch_add(1) + 1;
                        if (n <= 4 || (n % 200) == 0) {
                            MCLA_LOG_ERROR("RENDER-TEX-SIZE-REFUSE #{} ti={} "
                                           "fmt={} {}x{} pitch={} tiled={} "
                                           "linear={} -- NULL payload (bind refuses)",
                                           n, ti, gtd.xenosFormat, gtd.width,
                                           gtd.height, gtd.pitchTexels, tiledSize,
                                           lin);
                        }
                        guestTextures.push_back(e);
                        texPayloads.push_back({});
                        texW.push_back(0);
                        texH.push_back(0);
                        continue;
                    }
                }

                uint32_t poolVa = gtd.hasBase ? dc.texturePoolVa[ti] : 0u;
                const uint32_t origPoolVa = dc.texturePoolVa[ti];
                static const bool s_mipMinFix = [] {
                    const char* e = std::getenv("MCLA_NO_MIP_MINLEVEL_FIX");
                    return !(e && e[0] == '1');
                }();
                uint32_t mipVa = (gtd.mipAddress != 0u) ? dc.texturePoolVaMip[ti] : 0u;
                if (s_mipMinFix && gtd.mipMinLevel > 0u && mipVa == 0u && origPoolVa != 0u) {
                    mipVa = origPoolVa;
                }
                if (gtd.mipMinLevel > 0u) {
                    poolVa = 0u;
                }

                struct UntileEnt {
                    uint64_t linearHash = 0;
                    uint64_t sourceHash = 0;
                    uint32_t sourceMipVa = 0;
                    uint32_t sourceLevels = 0;
                    int64_t checkedNs = 0;
                    std::atomic<bool> referenced{false};
                    bool wwValid = false;
                    uint32_t basePage = 0;
                    uint32_t pageCount = 0;
                    std::vector<uint32_t> pageEpochs;
                    uint32_t mipBasePage = 0;
                    uint32_t mipPageCount = 0;
                    std::vector<uint32_t> mipEpochs;
                    std::shared_ptr<std::vector<uint8_t>> lin;
                };
                struct UntileKey { uint8_t b[32]; bool operator==(const UntileKey& o) const { return std::memcmp(b, o.b, 32) == 0; } };
                struct UntileKeyHash { size_t operator()(const UntileKey& k) const { uint64_t w[4]; std::memcpy(w, k.b, 32); uint64_t h = 0xcbf29ce484222325ull; for (uint64_t x : w) { h = (h ^ x) * 0x100000001b3ull; h ^= h >> 29; } return static_cast<size_t>(h); } };
                static std::unordered_map<UntileKey, UntileEnt, UntileKeyHash> s_untileCache;
                static std::shared_mutex s_untileMutex;
                static size_t s_untileCacheBytes = 0;
                static std::deque<UntileKey> s_untileClock;
                static const bool s_sourceReuse = [] {
                    const char* value = std::getenv("MCLA_TEXTURE_SOURCE_REUSE");
                    return !value || std::strcmp(value, "1") == 0;
                }();
                static const bool s_shareTextureDecode = [] {
                    const char* value = std::getenv("MCLA_TEXTURE_SHARE_DECODE");
                    return value && std::strcmp(value, "1") == 0;
                }();
                static const bool s_noDecodeDedup = [] {
                    const char* value = std::getenv("MCLA_NO_TEXTURE_DECODE_DEDUP");
                    return value && std::strcmp(value, "1") == 0;
                }();
                static std::array<std::mutex, 256> s_textureDecodeLocks;
                auto& s_untileHold = prep.texHold;
                static StatCtr<uint32_t> s_uHit{0}, s_uMiss{0};
                UntileKey ukey;
                std::memcpy(ukey.b, e.descriptorBytes, 24);
                std::memcpy(ukey.b + 24, &poolVa, 4);
                std::memcpy(ukey.b + 28, &tiledSize, 4);
                const int64_t presFrame = static_cast<int64_t>(backend_.PresentedFrames());
                static const bool s_noWin = [] { const char* e = std::getenv("MCLA_TEMP_NO_UNTILE_WINDOW"); return e && e[0] == '1'; }();
                static const bool s_coldHashSkip = [] { const char* e = std::getenv("MCLA_TEXTURE_COLD_HASH_SKIP"); return !e || e[0] == '1'; }();
                static const bool s_streamTex = [] {
                    const char* e = std::getenv("MCLA_STREAM_TEX_LOOKAHEAD");
                    return e && e[0] == '1';
                }();
                static const bool s_noWwTex = [] { const char* e = std::getenv("MCLA_NO_WRITE_WATCH"); return e && e[0] == '1'; }();
                const bool wwTexActive = !s_noWwTex && mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire);
                const uint64_t curBurstSeq = g_wwBurstSeq.load(std::memory_order_acquire);
                struct ThreadUntileSlot {
                    int64_t presFrame = -1;
                    uint64_t wwBurstSeq = 0;
                    bool wwActive = false;
                    uint32_t mipVa = 0;
                    uint8_t ukeyBytes[32] = {};
                    uint64_t linearHash = 0;
                    size_t bytesSnap = 0;
                    uint32_t chainLevels = 1;
                    mcla::native::TextureMipChain chain{};
                    std::weak_ptr<const std::vector<uint8_t>> weakLin;
                };
                static thread_local ThreadUntileSlot s_tlUntileMemo[128];
                const size_t uhash = UntileKeyHash{}(ukey);
                ThreadUntileSlot& tlSlot = s_tlUntileMemo[uhash & 127u];
                static const bool s_cidDiag = [] {
                    const char* e = std::getenv("MCLA_CID_DIAG");
                    return e && e[0] == '1';
                }();
                static const bool s_keepUhashCid = [] {
                    const char* e = std::getenv("MCLA_KEEP_UHASH_CID");
                    return e && e[0] == '1';
                }();
                static std::atomic<uint32_t> s_memoHitRows{0};
                static std::atomic<uint32_t> s_memoFillRows{0};
                if (s_cidDiag) {
                    static std::atomic<uint32_t> s_cidN{0};
                    const uint32_t q = s_cidN.fetch_add(1) + 1u;
                    if (q <= 400 || (q % 200) == 0)
                        MCLA_LOG_INFO("CID-DIAG #{} base={:08X} uhash={:016X} poolVa={:08X} tiledSize={}",
                                      q, gtd.baseAddress, static_cast<uint64_t>(uhash), poolVa, tiledSize);
                }

                mcla::native::TextureMipChain chain;
                uint32_t chainLevels = 1;
                const auto setChainLevels = [&](auto& g, const uint8_t* base, size_t bytes, uint32_t levels) {
                    uint32_t n = 1;
                    while (n < levels && uint64_t(chain.levels[n].linearOffset) + chain.levels[n].linearBytes <= bytes) ++n;
                    g.mipPayloads[0] = base;
                    g.mipBytes[0] = plan.linearByteSize;
                    for (uint32_t L = 1; L < n; ++L) {
                        g.mipPayloads[L] = base + chain.levels[L].linearOffset;
                        g.mipBytes[L] = chain.levels[L].linearBytes;
                    }
                    g.mipCount = n;
                };
                auto useCached = [&](const std::shared_ptr<const std::vector<uint8_t>>& lin,
                                     uint64_t cachedHash, size_t bytesSnap) {
                    const uint32_t h = s_uHit.fetch_add(1, std::memory_order_relaxed) + 1u;
                    if ((h % 5000u) == 0) MCLA_LOG_WARN("TEMP-PERF-UNTILE-CACHE hit={} miss={} bytes={}", h, s_uMiss.load(std::memory_order_relaxed), bytesSnap);
                    s_untileHold.push_back(lin);
                    ++texSetCached;
                    if (tsLins) tsLins->push_back(lin);
                    texPayloads.push_back({});
                    texW.push_back(gtd.width);
                    texH.push_back(gtd.height);
                    e.contentId = (cachedHash * 31u + (s_keepUhashCid ? static_cast<uint64_t>(uhash) : 0ull)) | 1u;
                    setChainLevels(e, lin->data(), lin->size(), chainLevels);
                    guestTextures.push_back(e);
                };
                const bool tlFresh = wwTexActive
                    ? (tlSlot.wwActive && tlSlot.wwBurstSeq == curBurstSeq)
                    : (tlSlot.presFrame == presFrame);
                if (!s_noWin && !s_noTexPlanMemo && tlFresh &&
                    tlSlot.mipVa == mipVa &&
                    std::memcmp(tlSlot.ukeyBytes, ukey.b, 32) == 0) {
                    if (auto hitLin = tlSlot.weakLin.lock()) {
                        chain = tlSlot.chain;
                        chainLevels = tlSlot.chainLevels;
                        useCached(hitLin, tlSlot.linearHash, tlSlot.bytesSnap);
                        if (s_cidDiag && s_memoHitRows.fetch_add(1, std::memory_order_relaxed) < 32)
                            MCLA_LOG_ERROR("TEX-MEMO-CID hit key={:016X} cid={:016X}", uhash, e.contentId);
                        continue;
                    }
                }

                static thread_local std::vector<uint8_t> mipTiled;
                uint64_t mipTiledBytes = 0;
                if (plan.mipCount > 1 &&
                    mipVa != 0 && mipVa != poolVa && mcla::native::BuildGuestMipChain(gtd, chain) &&
                    chain.levelCount == plan.mipCount && chain.levels[0].linearBytes == plan.linearByteSize) {
                    mipTiledBytes = chain.totalBytes;
                    if (mipTiledBytes > 0 && mipTiledBytes <= 67108864ull &&
                        guestMem.IsValid(mipVa, static_cast<uint32_t>(mipTiledBytes)))
                        chainLevels = chain.levelCount;
                }
                if (poolVa == 0u && chainLevels <= 1u) {
                    if (s_mipMinFix && origPoolVa != 0u && guestMem.IsValid(origPoolVa, plan.linearByteSize)) {
                        poolVa = origPoolVa;
                        static StatCtr<uint32_t> s_mipFb{0};
                        const uint32_t fbN = s_mipFb.fetch_add(1, std::memory_order_relaxed) + 1u;
                        if (fbN <= 8u || (fbN % 200u) == 0u) {
                            MCLA_LOG_INFO("MIP-MINLEVEL-FIX #{} fallback poolVa restored from origPoolVa=0x{:08X}", fbN, origPoolVa);
                        }
                    } else {
                        guestTextures.push_back(e);
                        texPayloads.push_back({});
                        texW.push_back(0);
                        texH.push_back(0);
                        continue;
                    }
                }
                const uint32_t requestedLevels = chainLevels;
                const auto linearBytes = [&] { return chainLevels > 1 ? chain.linearTotal : plan.linearByteSize; };
                auto recordTlSlot = [&](const std::shared_ptr<const std::vector<uint8_t>>& lin,
                                        uint64_t hVal, size_t bSnap) {
                    if (s_noWin || s_noTexPlanMemo || !lin) return;
                    tlSlot.presFrame = presFrame;
                    tlSlot.wwBurstSeq = curBurstSeq;
                    tlSlot.wwActive = wwTexActive;
                    tlSlot.mipVa = mipVa;
                    std::memcpy(tlSlot.ukeyBytes, ukey.b, 32);
                    tlSlot.linearHash = hVal;
                    tlSlot.bytesSnap = bSnap;
                    tlSlot.chainLevels = chainLevels;
                    tlSlot.chain = chain;
                    tlSlot.weakLin = lin;
                };
                const auto sourceShapeCompatible = [&](const UntileEnt& entry) {
                    return entry.lin && chainLevels == requestedLevels &&
                        entry.sourceMipVa == mipVa && entry.sourceLevels == chainLevels &&
                        entry.lin->size() == linearBytes();
                };
                const bool dedupEligible = s_sourceReuse && s_shareTextureDecode &&
                    linearBytes() >= (1u << 20);
                const bool serializeDecode = !s_noDecodeDedup && linearBytes() >= (1u << 20);
                std::unique_lock<std::mutex> decodeLock;
                bool waitedForDecode = false;
                const char* publishedMiss = "none";
                bool lastHashUseful = false;
                const auto reusePublished = [&]() {
                    STALL_STAGE("tex-cache");
                    std::shared_ptr<const std::vector<uint8_t>> hitLin;
                    uint64_t hitHash = 0;
                    uint64_t hitSourceHash = 0;
                    size_t bytesSnap = 0;
                    {
                        std::shared_lock<std::shared_mutex> rlk(s_untileMutex);
                        auto fit = s_untileCache.find(ukey);
                        const bool found = fit != s_untileCache.end();
                        const bool shapeCompatible = found && sourceShapeCompatible(fit->second);
                        lastHashUseful = s_sourceReuse && shapeCompatible;
                        if (!s_noWin && shapeCompatible) {
                            bool epochsClean = false;
                            if (wwTexActive && fit->second.wwValid) {
                                const bool baseClean = (poolVa == 0u) ||
                                    (fit->second.pageCount > 0 &&
                                     mcla::kernel::GuestPageRangeMatchesEpochs(
                                         fit->second.basePage, fit->second.pageCount, fit->second.pageEpochs.data()));
                                const bool mipClean = (chainLevels <= 1u) ||
                                    (fit->second.mipPageCount > 0 &&
                                     mcla::kernel::GuestPageRangeMatchesEpochs(
                                         fit->second.mipBasePage, fit->second.mipPageCount,
                                         fit->second.mipEpochs.data()));
                                epochsClean = baseClean && mipClean;
                            } else if (!dedupEligible) {
                                epochsClean = (fit->second.checkedNs == presFrame);
                            }
                            if (epochsClean) {
                                if (!fit->second.referenced.load(std::memory_order_relaxed))
                                    fit->second.referenced.store(true, std::memory_order_relaxed);
                                hitLin = fit->second.lin;
                                hitHash = fit->second.linearHash;
                                hitSourceHash = fit->second.sourceHash;
                                bytesSnap = s_untileCacheBytes;
                            } else if (TraceRoadTextureWaits()) {
                                publishedMiss = wwTexActive && fit->second.wwValid ? "epoch-stale"
                                    : dedupEligible ? "no-page-epochs" : "frame-stale";
                            }
                        } else if (TraceRoadTextureWaits()) {
                            publishedMiss = s_noWin ? "disabled" : fit == s_untileCache.end() ? "key-miss" : "entry-mismatch";
                        }
                    }
                    if (hitLin) {
                        if (decodeLock.owns_lock()) decodeLock.unlock();
                        if (waitedForDecode && TraceRoadTextureWaits()) {
                            static std::atomic<uint32_t> preHitRows{0};
                            if (preHitRows.fetch_add(1, std::memory_order_relaxed) < 24)
                                MCLA_LOG_ERROR("TEX-STREAM-SHARED-DECODE present={} order={} base={:08X} mip={:08X} levels={} bytes={} sourceHash={:016X} path=cache",
                                               presFrame, cmd.commandOrder, poolVa, mipVa, chainLevels, linearBytes(), hitSourceHash);
                        }
                        recordTlSlot(hitLin, hitHash, bytesSnap);
                        useCached(hitLin, hitHash, bytesSnap);
                        return true;
                    }
                    return false;
                };
                if (reusePublished()) continue;
                if (serializeDecode) {
                    const size_t decodeBucket =
                        (UntileKeyHash{}(ukey) ^ static_cast<size_t>(mipVa) ^
                         static_cast<size_t>(requestedLevels)) % s_textureDecodeLocks.size();
                    decodeLock = std::unique_lock<std::mutex>(
                        s_textureDecodeLocks[decodeBucket], std::defer_lock);
                    waitedForDecode = !decodeLock.try_lock();
                    if (waitedForDecode) {
                        STALL_STAGE("tex-cache-wait");
                        decodeLock.lock();
                    }
                    if (reusePublished()) continue;
                }

                STALL_STAGE("tex-hash");
                std::vector<uint32_t> snapPageEpochs, snapMipEpochs;
                uint32_t snapBasePage = 0, snapPageCount = 0;
                uint32_t snapMipBasePage = 0, snapMipPageCount = 0;
                if (wwTexActive) {
                    if (poolVa != 0u) {
                        mcla::kernel::SnapshotGuestPageEpochs(poolVa, tiledSize, snapPageEpochs, &snapBasePage, &snapPageCount);
                    }
                    if (chainLevels > 1) {
                        mcla::kernel::SnapshotGuestPageEpochs(mipVa, static_cast<uint32_t>(mipTiledBytes),
                                                              snapMipEpochs, &snapMipBasePage, &snapMipPageCount);
                    }
                }
                static thread_local std::vector<uint8_t> tiledBuf;

                const bool lookaheadEligible =
                    s_streamTex && poolVa != 0u && !is3D && !isDS && gtd.tiled &&
                    !gtd.packedMips && chainLevels == 1u && requestedLevels == 1u &&
                    plan.arraySize == 1u &&
                    plan.mode != mcla::native::TextureUploadMode::CpuExpand &&
                    linearBytes() == plan.linearByteSize && !s_noWin;
                const bool skipLiveSourceHash =
                    s_coldHashSkip && serializeDecode && !lookaheadEligible && !lastHashUseful;
                static std::atomic<uint32_t> s_slowTextureRows{0};
                const bool traceMissRow = TraceRoadTextureWaits() &&
                    s_slowTextureRows.load(std::memory_order_relaxed) < 48;
                const bool liveHashRuns = !skipLiveSourceHash && (poolVa != 0u || chainLevels > 1);
                const int64_t liveHashStart = (traceMissRow && liveHashRuns) ? PerfNowNs() : 0;

                uint64_t uh = 0xcbf29ce484222325ull;
                if (poolVa != 0u &&
                    (!guestMem.IsValid(poolVa, tiledSize) ||
                     (!skipLiveSourceHash &&
                      !HashGuestRangeSeh(uh, guestMem.Base() + poolVa, tiledSize, &uh)))) {
                    guestTextures.push_back(e);
                    texPayloads.push_back({});
                    texW.push_back(0);
                    texH.push_back(0);
                    continue;
                }
                if (!skipLiveSourceHash && chainLevels > 1 &&
                    !HashGuestRangeSeh(uh, guestMem.Base() + mipVa, static_cast<size_t>(mipTiledBytes), &uh)) {
                    if (poolVa == 0u) {
                        guestTextures.push_back(e);
                        texPayloads.push_back({});
                        texW.push_back(0);
                        texH.push_back(0);
                        continue;
                    }
                    chainLevels = 1;
                }
                const int64_t liveHashNs = liveHashStart ? PerfNowNs() - liveHashStart : 0;
                using UntileCacheMap = decltype(s_untileCache);
                struct RetiredUntileEntries {
                    std::vector<UntileCacheMap::node_type> evicted;
                    std::shared_ptr<std::vector<uint8_t>> replaced;
                };
                auto publishUntile = [&](const std::shared_ptr<std::vector<uint8_t>>& lin,
                                         uint64_t linHashIn, uint64_t srcHashIn,
                                         RetiredUntileEntries& retired) -> size_t {
                    if (!lin) return 0u;
                    constexpr size_t budget = 384u << 20;
                    if (lin->size() > budget) return 0;
                    std::unique_lock<std::shared_mutex> wlk(s_untileMutex);
                    auto [current, inserted] = s_untileCache.try_emplace(ukey);
                    auto& slotc = current->second;
                    if (inserted) s_untileClock.push_back(ukey);
                    if (slotc.lin) s_untileCacheBytes -= slotc.lin->size();
                    while (s_untileCacheBytes > budget - lin->size()) {
                        auto victim = s_untileCache.find(s_untileClock.front());
                        s_untileClock.pop_front();
                        if (victim == current || victim->second.referenced.exchange(false, std::memory_order_relaxed)) {
                            s_untileClock.push_back(victim->first);
                            continue;
                        }
                        s_untileCacheBytes -= victim->second.lin->size();
                        retired.evicted.push_back(s_untileCache.extract(victim));
                    }
                    s_untileCacheBytes += lin->size();
                    slotc.referenced.store(false, std::memory_order_relaxed);
                    retired.replaced = std::move(slotc.lin);
                    slotc.linearHash = linHashIn;
                    slotc.sourceHash = srcHashIn;
                    slotc.sourceMipVa = mipVa;
                    slotc.sourceLevels = chainLevels;
                    slotc.checkedNs = presFrame;
                    if (wwTexActive) {
                        slotc.wwValid = (poolVa == 0u || snapPageCount > 0) &&
                                        (chainLevels <= 1u || snapMipPageCount > 0);
                        slotc.basePage = snapBasePage;
                        slotc.pageCount = snapPageCount;
                        std::swap(slotc.pageEpochs, snapPageEpochs);
                        slotc.mipBasePage = snapMipBasePage;
                        slotc.mipPageCount = snapMipPageCount;
                        std::swap(slotc.mipEpochs, snapMipEpochs);
                    } else {
                        slotc.wwValid = false;
                    }
                    slotc.lin = lin;
                    return s_untileCacheBytes;
                };
                if (lookaheadEligible) {
                    StreamTexLookaheadId laId{};
                    std::memcpy(laId.ukey, ukey.b, 32);
                    laId.poolVa = poolVa;
                    laId.mipVa = mipVa;
                    laId.tiledSize = tiledSize;
                    laId.storedPitch = storedPitch;
                    laId.storedRows = storedRows;
                    laId.inputPitch = inputPitch;
                    laId.inputHeight = inputHeight;
                    laId.blocksX = blocksX;
                    laId.blocksY = blocksY;
                    laId.bpb = bpb;
                    laId.xenosFormat = gtd.xenosFormat;
                    laId.width = gtd.width;
                    laId.height = gtd.height;
                    laId.pitchTexels = gtd.pitchTexels;
                    laId.endianness = gtd.endianness;
                    laId.depthOrArraySize = gtd.depthOrArraySize;
                    laId.depth = gtd.depth;
                    laId.mipMinLevel = gtd.mipMinLevel;
                    laId.mipMaxLevel = gtd.mipMaxLevel;
                    laId.baseAddress = gtd.baseAddress;
                    laId.mipAddress = gtd.mipAddress;
                    laId.descriptorIndex = e.descriptorIndex;
                    laId.dimension = static_cast<uint32_t>(gtd.dimension);
                    laId.planMode = static_cast<uint32_t>(plan.mode);
                    laId.planBlockWidth = plan.blockWidth;
                    laId.planBlockHeight = plan.blockHeight;
                    laId.planTexelBytes = plan.texelBytes;
                    laId.planBlockBytes = plan.blockBytes;
                    laId.planPackedOffsetX = plan.packedOffsetX;
                    laId.planPackedOffsetY = plan.packedOffsetY;
                    laId.planBlocksX = plan.blocksX;
                    laId.planBlocksY = plan.blocksY;
                    laId.planArraySize = plan.arraySize;
                    laId.planMipCount = plan.mipCount;
                    laId.planLinearBytes = plan.linearByteSize;
                    laId.tiled = gtd.tiled ? 1u : 0u;
                    laId.packedMips = gtd.packedMips ? 1u : 0u;
                    laId.stacked = gtd.stacked ? 1u : 0u;
                    laId.hasBase = gtd.hasBase ? 1u : 0u;
                    laId.planBlockCompressed = plan.isBlockCompressed ? 1u : 0u;
                    laId.planNeedsByteSwap = plan.needsByteSwap ? 1u : 0u;
                    laId.planResolvable = plan.isResolvable ? 1u : 0u;
                    StreamTexLookaheadPool::TakeResult la =
                        StreamTexLookahead().Take(laId, uh, wwTexActive);
                    if (la.state == StreamTexLookaheadPool::kReady && la.lin &&
                        la.lin->size() == plan.linearByteSize) {
                        RetiredUntileEntries retired;
                        const size_t laBytes =
                            publishUntile(la.lin, la.linearHash, la.sourceHash, retired);
                        g_memUntileBytes.store(laBytes, std::memory_order_relaxed);
                        if (decodeLock.owns_lock()) decodeLock.unlock();
                        recordTlSlot(la.lin, la.linearHash, laBytes);
                        useCached(la.lin, la.linearHash, laBytes);
                        continue;
                    }
                }
                const auto matchesSource = [&](const UntileEnt& entry) {
                    return s_sourceReuse && entry.sourceHash == uh && sourceShapeCompatible(entry);
                };
                const auto reuseSource = [&](bool waitedForDecode) {
                    std::shared_ptr<const std::vector<uint8_t>> hitLin;
                    uint64_t hitHash = 0;
                    size_t bytesSnap = 0;
                    bool needStamp = false;
                    {
                        std::shared_lock<std::shared_mutex> rlk(s_untileMutex);
                        auto fit = s_untileCache.find(ukey);
                        if (fit != s_untileCache.end() && matchesSource(fit->second)) {
                            fit->second.referenced.store(true, std::memory_order_relaxed);
                            hitLin = fit->second.lin;
                            hitHash = fit->second.linearHash;
                            bytesSnap = s_untileCacheBytes;
                            needStamp = (fit->second.checkedNs != presFrame) || wwTexActive;
                        }
                    }
                    if (hitLin) {
                        if (needStamp) {
                            std::unique_lock<std::shared_mutex> wlk(s_untileMutex);
                            auto fit = s_untileCache.find(ukey);
                            if (fit != s_untileCache.end() && fit->second.lin == hitLin && matchesSource(fit->second)) {
                                fit->second.checkedNs = presFrame;
                                if (wwTexActive) {
                                    fit->second.wwValid = (poolVa == 0u || snapPageCount > 0) &&
                                                          (chainLevels <= 1u || snapMipPageCount > 0);
                                    fit->second.basePage = snapBasePage;
                                    fit->second.pageCount = snapPageCount;
                                    std::swap(fit->second.pageEpochs, snapPageEpochs);
                                    fit->second.mipBasePage = snapMipBasePage;
                                    fit->second.mipPageCount = snapMipPageCount;
                                    std::swap(fit->second.mipEpochs, snapMipEpochs);
                                }
                            }
                        }
                        if (decodeLock.owns_lock()) decodeLock.unlock();
                        if (s_sourceReuse && TraceRoadTextureWaits() && linearBytes() >= (1u << 20)) {
                            static std::atomic<uint32_t> sourceHitRows{0};
                            if (sourceHitRows.fetch_add(1, std::memory_order_relaxed) < 24)
                                MCLA_LOG_ERROR("TEX-STREAM-REUSE present={} order={} base={:08X} mip={:08X} levels={} bytes={} sourceHash={:016X} waitedForDecode={}",
                                               presFrame, cmd.commandOrder, poolVa, mipVa, chainLevels, linearBytes(), uh, waitedForDecode);
                        }
                        recordTlSlot(hitLin, hitHash, bytesSnap);
                        useCached(hitLin, hitHash, bytesSnap);
                        return true;
                    }
                    return false;
                };
                if (!skipLiveSourceHash && reuseSource(waitedForDecode)) continue;
                s_uMiss.fetch_add(1, std::memory_order_relaxed);
                const bool traceTextureMiss = traceMissRow;
                const int64_t missStart = traceTextureMiss ? PerfNowNs() : 0;
                STALL_STAGE("tex-read");
                const bool directLinearRead =
                    poolVa != 0u && !gtd.tiled && chainLevels == 1u && requestedLevels == 1u &&
                    storedPitch == blocksX && plan.packedOffsetX == 0u && plan.packedOffsetY == 0u &&
                    tiledSize != 0u && tiledSize == plan.linearByteSize;
                std::vector<uint8_t> linearBuf;
                uint8_t* baseSourceBytes = nullptr;
                if (directLinearRead) {
                    linearBuf.resize(tiledSize);
                    baseSourceBytes = linearBuf.data();
                }
                uint64_t baseSourceHash = 0xcbf29ce484222325ull;
                {
                    if (poolVa != 0u) {
                        if (!baseSourceBytes) {
                            if (tiledBuf.size() < tiledSize) tiledBuf.resize(tiledSize);
                            baseSourceBytes = tiledBuf.data();
                        }
                        if (!guestMem.ReadBytes(poolVa, baseSourceBytes, tiledSize)) {
                            guestTextures.push_back(e);
                            texPayloads.push_back({});
                            texW.push_back(0);
                            texH.push_back(0);
                            continue;
                        }
                    }
                    if (chainLevels > 1) {
                        if (mipTiled.size() < mipTiledBytes) mipTiled.resize(static_cast<size_t>(mipTiledBytes));
                        if (!guestMem.ReadBytes(mipVa, mipTiled.data(), static_cast<uint32_t>(mipTiledBytes))) {
                            if (poolVa == 0u) {
                                guestTextures.push_back(e);
                                texPayloads.push_back({});
                                texW.push_back(0);
                                texH.push_back(0);
                                continue;
                            }
                            chainLevels = 1;
                        }
                    }
                    if (poolVa != 0u) baseSourceHash = HashBlock8(baseSourceHash, baseSourceBytes, tiledSize);
                    uh = baseSourceHash;
                    if (chainLevels > 1) uh = HashBlock8(uh, mipTiled.data(), static_cast<size_t>(mipTiledBytes));
                }

                if (decodeLock.owns_lock() && chainLevels != requestedLevels) decodeLock.unlock();
                const int64_t decodeStart = traceTextureMiss ? PerfNowNs() : 0;
                STALL_STAGE("tex-decode");
                if (!directLinearRead) linearBuf.resize(linearBytes());
                bool fusedSwap = false;
                if (poolVa != 0u && !directLinearRead) {
                    if (gtd.tiled) {
                        mcla::native::TextureUntileInfo info{};
                        info.format = mcla::native::GetTextureFormatInfo(gtd.xenosFormat);
                        info.offsetX = is3D ? 0 : plan.packedOffsetX;
                        info.offsetY = is3D ? 0 : plan.packedOffsetY;
                        info.width = plan.blocksX;
                        info.height = plan.blocksY;
                        info.inputPitch = inputPitch;
                        info.inputHeight = inputHeight;
                        info.outputPitch = plan.blocksX;
                        info.srcBytes = tiledSize;
                        info.dstBytes = plan.linearByteSize;
                        info.compactOutput = !is3D;
                        mcla::native::TextureUntileRefusal refusal = mcla::native::TextureUntileRefusal::None;
                        if (!is3D && !gtd.stacked && !gtd.packedMips && chainLevels == 1u && requestedLevels == 1u &&
                            gtd.endianness != 0u) {
                            fusedSwap = mcla::native::UntileTexture2DAndSwap(
                                tiledBuf.data(), linearBuf.data(), info, gtd.endianness);
                        }
                        if (!fusedSwap) {
                            if (is3D) {
                                mcla::native::UntileTexture3D(tiledBuf.data(), linearBuf.data(), info,
                                                             gtd.depthOrArraySize, &refusal);
                            } else {
                                mcla::native::UntileTexture2D(tiledBuf.data(), linearBuf.data(), info, &refusal);
                            }
                        }
                        if (refusal != mcla::native::TextureUntileRefusal::None) {

                            guestTextures.push_back(e);
                            texPayloads.push_back({});
                            texW.push_back(0);
                            texH.push_back(0);
                            continue;
                        }
                    } else {

                        const uint32_t dstRow = blocksX * bpb, srcRow = storedPitch * bpb;
                        const size_t srcBase = size_t(plan.packedOffsetY) * srcRow + size_t(plan.packedOffsetX) * bpb;
                        if ((srcRow > dstRow || srcBase) && plan.linearByteSize == dstRow * blocksY) {
                            for (uint32_t y = 0; y < blocksY && srcBase + size_t(y) * srcRow + dstRow <= tiledSize; ++y)
                                std::memcpy(linearBuf.data() + size_t(y) * dstRow, tiledBuf.data() + srcBase + size_t(y) * srcRow, dstRow);
                        } else if (tiledSize >= plan.linearByteSize) {
                            std::memcpy(linearBuf.data(), tiledBuf.data(), plan.linearByteSize);
                        } else {
                            std::memcpy(linearBuf.data(), tiledBuf.data(), tiledSize);
                        }
                    }
                }

                static const char testMipRefusal = [] {
                    const char* value = std::getenv("MCLA_TEST_MIP_DECODE_REFUSAL");
                    return value && (value[0] == '1' || value[0] == '2') ? value[0] : '\0';
                }();
                static std::atomic<bool> mipTestInjected{false};
                static std::atomic<uint64_t> mipTestKey{0};
                static std::atomic<bool> mipTestRetried{false};
                bool forceMipRefusal = false;
                if (testMipRefusal && chainLevels > 1 && (testMipRefusal == '1') == (poolVa != 0u)) {
                    forceMipRefusal = !mipTestInjected.exchange(true, std::memory_order_relaxed);
                    if (forceMipRefusal) mipTestKey.store(uhash, std::memory_order_relaxed);
                }
                if (chainLevels > 1) {
                    for (uint32_t L = 1; L < chainLevels; ++L) {
                        if (forceMipRefusal) { chainLevels = 1; break; }
                        const auto& m = chain.levels[L];
                        if (uint64_t(m.guestOffset) + m.byteSize > mipTiledBytes) { chainLevels = 1; break; }
                        mcla::native::TextureUntileInfo li{};
                        li.format = mcla::native::GetTextureFormatInfo(gtd.xenosFormat);
                        li.inputPitch = m.paddedBlocksX;
                        li.inputHeight = m.paddedBlocksY;
                        li.srcBytes = m.byteSize;
                        li.offsetX = m.tileOffsetX;
                        li.offsetY = m.tileOffsetY;
                        li.width = m.blocksX;
                        li.height = m.blocksY;
                        li.outputPitch = m.blocksX;
                        li.dstBytes = m.linearBytes;
                        li.compactOutput = true;
                        mcla::native::TextureUntileRefusal r = mcla::native::TextureUntileRefusal::None;
                        mcla::native::UntileTexture2D(mipTiled.data() + m.guestOffset,
                                                      linearBuf.data() + m.linearOffset, li, &r);
                        if (r != mcla::native::TextureUntileRefusal::None) { chainLevels = 1; break; }
                    }
                    if (chainLevels <= 1u && poolVa == 0u) {
                        if (forceMipRefusal)
                            MCLA_LOG_ERROR("TEX-MIP-TEST key={:016X} requested={} decoded=0 skipped=true cached=false",
                                           uhash, requestedLevels);
                        guestTextures.push_back(e);
                        texPayloads.push_back({});
                        texW.push_back(0);
                        texH.push_back(0);
                        continue;
                    }
                    if (poolVa == 0u && chainLevels > 1u) {

                        const uint32_t firstValidMip = s_mipMinFix
                            ? std::min(std::max(1u, gtd.mipMinLevel), chainLevels - 1u)
                            : 1u;
                        const auto& srcMip = chain.levels[firstValidMip];
                        const uint32_t mbx = srcMip.blocksX ? srcMip.blocksX : 1u;
                        const uint32_t mby = srcMip.blocksY ? srcMip.blocksY : 1u;
                        const uint8_t* srcData = linearBuf.data() + srcMip.linearOffset;
                        for (uint32_t y = 0; y < plan.blocksY; ++y) {
                            const uint32_t sy = std::min(y >> firstValidMip, mby - 1u);
                            for (uint32_t x = 0; x < plan.blocksX; ++x) {
                                const uint32_t sx = std::min(x >> firstValidMip, mbx - 1u);
                                std::memcpy(linearBuf.data() + (size_t(y) * plan.blocksX + x) * bpb,
                                            srcData + (size_t(sy) * mbx + sx) * bpb, bpb);
                            }
                        }
                    }
                }

                const int64_t endianStart = traceTextureMiss ? PerfNowNs() : 0;
                STALL_STAGE("tex-endian");
                const bool completeChain = chainLevels == requestedLevels;
                if (!completeChain) {
                    linearBuf.resize(linearBytes());
                    uh = baseSourceHash;
                    if (forceMipRefusal)
                        MCLA_LOG_ERROR("TEX-MIP-TEST key={:016X} requested={} decoded={} bytes={} expected={} cached=false",
                                       uhash, requestedLevels, chainLevels, linearBuf.size(), plan.linearByteSize);
                }
                if (chainLevels > 1u) {
                    mcla::native::ConvertTextureEndianness(gtd.endianness, linearBuf.data(),
                                                           plan.linearByteSize, plan.texelBytes);
                    for (uint32_t L = 1u; L < chainLevels; ++L) {
                        const auto& m = chain.levels[L];
                        mcla::native::ConvertTextureEndianness(gtd.endianness,
                                                               linearBuf.data() + m.linearOffset,
                                                               m.linearBytes, plan.texelBytes);
                    }
                } else if (!fusedSwap) {
                    mcla::native::ConvertTextureEndianness(gtd.endianness, linearBuf.data(),
                                                           linearBytes(), plan.texelBytes);
                }

                const int64_t hashStart = traceTextureMiss ? PerfNowNs() : 0;
                STALL_STAGE("tex-linear-hash");
                const uint64_t linHash = (directLinearRead && gtd.endianness == 0u) ? baseSourceHash
                    : HashBlock8(0xcbf29ce484222325ull, linearBuf.data(), linearBuf.size());
                if (s_cidDiag) {
                    static std::atomic<uint32_t> s_linN{0};
                    const uint32_t q = s_linN.fetch_add(1) + 1u;
                    if (q <= 400 || (q % 200) == 0)
                        MCLA_LOG_INFO("LINHASH-DIAG #{} base={:08X} linHash={:016X} uhash={:016X} poolVa={:08X} bytes={}",
                                      q, gtd.baseAddress, linHash, static_cast<uint64_t>(uhash), poolVa, linearBuf.size());
                }
                static const bool s_prepExpand = [] {
                    const char* e = std::getenv("MCLA_NO_PREP_EXPAND");
                    return !(e && e[0] == '1');
                }();
                auto newLin = s_prepExpand ? std::make_shared<std::vector<uint8_t>>(std::move(linearBuf))
                                           : std::make_shared<std::vector<uint8_t>>(linearBuf);
                RetiredUntileEntries retired;
                size_t cacheBytesAfter = 0;
                std::shared_ptr<const std::vector<uint8_t>> insertedLin = newLin;
                if (completeChain) {
                    STALL_STAGE("tex-cache-publish");
                    cacheBytesAfter = publishUntile(newLin, linHash, uh, retired);
                }
                if (decodeLock.owns_lock()) decodeLock.unlock();
                STALL_STAGE("tex-done");
                if (traceTextureMiss) {
                    const int64_t elapsed = PerfNowNs() - missStart;
                    const int64_t measuredColdNs = elapsed + liveHashNs;
                    if (measuredColdNs >= 4000000 && s_slowTextureRows.fetch_add(1, std::memory_order_relaxed) < 48) {
                        MCLA_LOG_ERROR("TEX-STREAM-SLOW present={} order={} base={:08X} mip={:08X} fmt={} size={}x{} levels={} bytes={} sourceHash={:016X} readHashUs={} decodeUs={} publishUs={} totalUs={} untileUs={} endianUs={} uhash={:016X} publishedMiss={} liveHashSkipped={} liveHashUs={} measuredColdUs={}",
                                       presFrame, cmd.commandOrder, poolVa, mipVa, gtd.xenosFormat, gtd.width, gtd.height,
                                       chainLevels, linearBytes(), uh, (decodeStart - missStart) / 1000,
                                       (hashStart - decodeStart) / 1000, (elapsed - (hashStart - missStart)) / 1000,
                                       elapsed / 1000, (endianStart - decodeStart) / 1000, (hashStart - endianStart) / 1000,
                                       static_cast<uint64_t>(uhash), publishedMiss, skipLiveSourceHash ? 1 : 0,
                                       liveHashNs / 1000, measuredColdNs / 1000);
                    }
                }
                if (completeChain) {
                    recordTlSlot(insertedLin, linHash, cacheBytesAfter);
                    g_memUntileBytes.store(cacheBytesAfter, std::memory_order_relaxed);
                    if (testMipRefusal && chainLevels > 1 && uhash != 0 &&
                        mipTestKey.load(std::memory_order_relaxed) == uhash &&
                        !mipTestRetried.exchange(true, std::memory_order_relaxed)) {
                        MCLA_LOG_ERROR("TEX-MIP-TEST key={:016X} retry decoded={} bytes={} cached=true",
                                       uhash, chainLevels, insertedLin->size());
                    }
                }
                e.contentId = (linHash * 31u + (s_keepUhashCid ? static_cast<uint64_t>(uhash) : 0ull)) | 1u;
                if (completeChain && s_cidDiag && s_memoFillRows.fetch_add(1, std::memory_order_relaxed) < 32)
                    MCLA_LOG_ERROR("TEX-MEMO-CID fill key={:016X} cid={:016X}", uhash, e.contentId);

                if (!s_prepExpand) {
                    texPayloads.push_back(std::move(linearBuf));
                    texW.push_back(gtd.width);
                    texH.push_back(gtd.height);
                    setChainLevels(e, texPayloads.back().data(), texPayloads.back().size(), chainLevels);
                    guestTextures.push_back(e);
                    continue;
                }
                s_untileHold.push_back(insertedLin);
                texPayloads.push_back({});
                texW.push_back(gtd.width);
                texH.push_back(gtd.height);
                setChainLevels(e, insertedLin->data(), insertedLin->size(), chainLevels);
                if (plan.mode == mcla::native::TextureUploadMode::CpuExpand) {
                    const size_t hold0 = s_untileHold.size();
                    bool expOk = true;
                    for (uint32_t L = 0; L < e.mipCount && expOk; ++L) {
                        mcla::native::TextureImportPlan mp = plan;
                        if (L > 0u) {
                            const uint32_t mw = std::max(1u, gtd.width >> L), mh = std::max(1u, gtd.height >> L);
                            mp.blocksX = plan.blockWidth <= 1u ? mw : (mw + plan.blockWidth - 1u) / plan.blockWidth;
                            mp.blocksY = plan.blockHeight <= 1u ? mh : (mh + plan.blockHeight - 1u) / plan.blockHeight;
                            mp.linearByteSize = static_cast<uint32_t>(
                                uint64_t(mp.blocksX) * mp.blocksY * plan.blockBytes * mp.arraySize);
                        }
                        auto ex = std::make_shared<std::vector<uint8_t>>();
                        expOk = mcla::native::ExpandTextureToImportBytes(mp, e.mipPayloads[L], e.mipBytes[L], *ex, nullptr);
                        if (expOk) {
                            e.expPayloads[L] = ex->data();
                            e.expBytes[L] = static_cast<uint32_t>(ex->size());
                            s_untileHold.push_back(std::move(ex));
                        }
                    }
                    if (!expOk) {
                        for (uint32_t L = 0; L < mcla::native::kTextureMaxMips; ++L) { e.expPayloads[L] = nullptr; e.expBytes[L] = 0; }
                        s_untileHold.resize(hold0);
                    }
                }
                guestTextures.push_back(e);
            }

            if (tsLins && texSetCached == texCount && guestTextures.size() == texCount &&
                texW.size() == texCount && texH.size() == texCount &&
                tsSeq0 == g_wwBurstSeq.load(std::memory_order_acquire) &&
                tsPres0 == static_cast<int64_t>(backend_.PresentedFrames())) {
                tsSlot->n = texCount;
                tsSlot->keyLen = tsKeyLen;
                std::memcpy(tsSlot->key, tsKey, tsKeyLen);
                tsSlot->ww = tsWw;
                tsSlot->seq = tsSeq0;
                tsSlot->pres = tsPres0;
                tsSlot->entries.assign(guestTextures.begin(), guestTextures.end());
                tsSlot->w.assign(texW.begin(), texW.end());
                tsSlot->h.assign(texH.begin(), texH.end());
                tsSlot->lins.swap(*tsLins);
                std::memcpy(tsSlot->smp, guestSamplerTab, sizeof(guestSamplerTab));
                tsSlot->smpMask = guestSamplerMask;
            }
            STALL_STAGE("vb-check");
            uint32_t streamCount = (!s_noMultistream && dc.vbStreamCount > 0u && dc.vbStreamCount <= 4u)
                                       ? dc.vbStreamCount
                                       : 1u;
            mcla::native::DrawCapturedCommand::CpVertexStreamBinding streams[4]{};
            if (!s_noMultistream && dc.vbStreamCount > 0u && dc.vbStreamCount <= 4u) {
                for (uint32_t s = 0u; s < streamCount; ++s) streams[s] = dc.vbStreams[s];
            } else {
                streams[0].vbBase = dc.vbBase;
                streams[0].vbSize = dc.vbSize;
                streams[0].vbStride = dc.vbStride;
                streams[0].slotIndex = (dc.vbElementCount > 0u) ? dc.vbElements[0].slotIndex : 0u;
                streams[0].endianness = (dc.vbElementCount > 0u) ? dc.vbElements[0].endianness : 0u;
            }

            static const bool s_vbDumpEnabled = [](){
                const char* e = std::getenv("MCLA_VB_DUMP");
                return e != nullptr && e[0] == '1';
            }();
            static const bool s_stride36UvDiv = [](){
                const char* e = std::getenv("MCLA_TEMP_STRIDE36_UVDIV");
                return e != nullptr && e[0] == '1';
            }();
            bool hasColorAt24 = false;
            if (s_stride36UvDiv) {
                for (uint32_t fe = 0u; fe < dc.vbElementCount &&
                                        fe < mcla::native::kCpVertexElementMax; ++fe) {
                    if (dc.vbElements[fe].offsetBytes == 24u &&
                        dc.vbElements[fe].fmt.dxgi == 28u) {
                        hasColorAt24 = true;
                        break;
                    }
                }
            }

            bool vsUsesNonZeroSrcFetch = false;
            for (uint32_t fe = 0u; fe < dc.vbElementCount &&
                                    fe < mcla::native::kCpVertexElementMax; ++fe) {
                const auto& el = dc.vbElements[fe];
                if (el.miniFetch == 0u &&
                    (el.srcReg != 0u || (el.srcSwizzle & 3u) != 0u)) {
                    vsUsesNonZeroSrcFetch = true;
                    break;
                }
            }

            uint32_t vertexCount = dc.vbSize / dc.vbStride;
            bool rawVbDraw = false;
            if (!indexed) {
                const uint64_t vbWant =
                    (static_cast<uint64_t>(dc.idxOffset) +
                     static_cast<uint64_t>(dc.numIndices)) *
                    static_cast<uint64_t>(dc.vbStride);
                const bool isAutoQuad =
                    (dc.primitiveTopology == 13u && dc.numIndices >= 4u &&
                     (dc.numIndices % 4u) == 0u && dc.vbSize >= 4u);
                if (isAutoQuad &&
                    ((streamCount == 1u && vsUsesNonZeroSrcFetch) ||
                     vbWant > static_cast<uint64_t>(dc.vbSize))) {
                    if (streamCount > 1u) {
                        refuse("rawvb-multistream-unsupported", s_cpRefuseVbMissing,
                               "- non-indexed quad list RAWVB cannot bind >1 vertex stream.");
                        break;
                    }
                    rawVbDraw = true;
                } else if (vbWant > static_cast<uint64_t>(dc.vbSize)) {
                    refuse("vb-short", s_cpRefuseVbMissing,
                           "- non-indexed draw: (idxOffset + num_indices) * vbStride exceeds the "
                             "resolved vertex buffer, so the draw would read past "
                             "its own end. See numIdx/vb/stride on this line.");
                    s_cpRefuseVbShortRefused.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                vertexCount = dc.numIndices;
            }

            bool vbAborted = false;
            bool uvRewritten = false;
            int immWhy0 = -1;
            for (uint32_t s = 0u; s < streamCount; ++s) {
                const auto& st = streams[s];
                prep.streamStrides[s] = st.vbStride;
                if (st.vbBase == 0u || st.vbSize == 0u || st.vbStride == 0u) {
                    refuse("vb-missing", s_cpRefuseVbMissing,
                           "- multi-stream vertex buffer descriptor incomplete.");
                    vbAborted = true;
                    break;
                }
                if (st.vbSize > 67108864u) {
                    static StatCtr<uint32_t> s_vbSizeRef{0};
                    const uint32_t n2 = s_vbSizeRef.fetch_add(1) + 1;
                    if (n2 <= 4 || (n2 % 200) == 0) {
                        MCLA_LOG_ERROR("RENDER-VB-SIZE-REFUSE #{} vbBase={:08X} "
                                       "vbSize={} -- NULL draw (bind refuses)",
                                       n2, st.vbBase, st.vbSize);
                    }
                    refuse("vb-size-wild", s_cpRefuseVbMissing,
                           "- vertex buffer size exceeds the 64 MiB host cap; "
                           "refused rather than copied.");
                    vbAborted = true;
                    break;
                }

                uint32_t streamEndian = mcla::native::kCpVertexEndianNone;
                bool streamEndianSeen = false;
                bool streamEndianSplit = false;
                for (uint32_t fe = 0u; fe < dc.vbElementCount &&
                                        fe < mcla::native::kCpVertexElementMax; ++fe) {
                    if (streamCount > 1u && dc.vbElements[fe].slotIndex != st.slotIndex) {
                        continue;
                    }
                    const uint32_t e = dc.vbElements[fe].endianness;
                    if (!streamEndianSeen) {
                        streamEndian = e;
                        streamEndianSeen = true;
                    } else if (e != streamEndian) {
                        streamEndianSplit = true;
                        break;
                    }
                }
                if (!streamEndianSeen) {
                    if (streamCount == 1u && dc.vbElementCount == 0u) {
                        refuse("vb-endian-absent", s_cpRefuseVbEndianAbsent,
                               "- the command carries no vertex element, so it carries "
                                 "no fetch constant and therefore no byte-order selector. "
                                 "NOT assumed to be kNone: a missing selector is not the "
                                 "same fact as a guest that stated one.");
                        vbAborted = true;
                        break;
                    }
                    streamEndian = st.endianness;
                }
                if (streamEndianSplit) {
                    refuse("vb-endian-split", s_cpRefuseVbEndianSplit,
                           "- two elements of the same vertex stream name different byte orders, "
                             "so no single transform can be applied to it.");
                    vbAborted = true;
                    break;
                }
                if (!mcla::native::CpVertexEndianIsArchitected(streamEndian)) {
                    refuse("vb-endian-unknown", s_cpRefuseVbEndianUnknown,
                           "- the carried byte-order selector is outside the four "
                             "architected values, and the guest field is 2 bits wide, "
                             "so this is a producer value, not a guest one. NOT "
                             "masked, rounded or clamped into 0..3.");
                    vbAborted = true;
                    break;
                }

                const bool stream0NeedsCpuBytes =
                    (s == 0u) &&
                    ((!indexed && dc.primitiveTopology == 8u) ||
                     (s_stride36UvDiv && hasColorAt24 && st.vbStride == 36u && !texW.empty() && !texH.empty()) ||
                     s_vbDumpEnabled);
                static thread_local std::unique_ptr<uint8_t[]> t_immSnapBuf;
                static thread_local uint32_t t_immSnapCap = 0;
                int immWhy = -1;
                uint32_t immOff = 0u;
                uint32_t immLen = 0u;
                if (st.slotIndex == 95u) {
                    if (st.vbSize > t_immSnapCap) {
                        t_immSnapBuf.reset(new uint8_t[st.vbSize]);
                        t_immSnapCap = st.vbSize;
                    }
                    immWhy = mcla::gnh::FillNativeImmVertexRange(
                        dc.cpSeq, st.vbBase, t_immSnapBuf.get(), st.vbSize, immOff, immLen);
                }
                if (s == 0u) immWhy0 = immWhy;
                uint8_t* const t_immSnap = t_immSnapBuf.get();
                const bool vbCanPersist = wwActive && !s_noPersistentGeo &&
                                          !stream0NeedsCpuBytes && st.vbSize >= 256u &&
                                          immWhy != 0 && immWhy != 6;
                const uint64_t vbKey = vbCanPersist
                    ? MakeR1GeoKey(st.vbBase, st.vbSize,
                                   (uint64_t(st.vbStride) << 32) | (uint64_t(streamEndian) << 16) | st.slotIndex,
                                   0x56420001ull)
                    : 0ull;
                if (vbCanPersist) {
                    std::shared_lock<std::shared_mutex> rlk(s_r1GeoMutex);
                    auto it = s_r1GeoTracker.find(vbKey);
                    if (it != s_r1GeoTracker.end() && !it->second.transient &&
                        it->second.gpuVa != 0 && it->second.pageCount > 0 &&
                        it->second.sizeBytes == st.vbSize &&
                        mcla::kernel::GuestPageRangeMatchesEpochs(
                            it->second.basePage, it->second.pageCount, it->second.epochs.data())) {
                        prep.vbCleanHit[s] = true;
                        prep.vbPersistentKey[s] = vbKey;
                        prep.vbContentHash[s] = it->second.contentHash;
                        prep.desc.residentVbBytes[s] = it->second.sizeBytes;
                        prep.desc.residentVbStride[s] = st.vbStride;
                        continue;
                    }
                }

                if (vbCanPersist) {
                    mcla::kernel::SnapshotGuestPageEpochs(
                        st.vbBase, st.vbSize, prep.vbEpochSnap[s], &prep.vbBasePage[s], &prep.vbPageCount[s]);
                }

                const bool immComplete =
                    immWhy == 0 && immOff == 0u && immLen == st.vbSize && !s_vbDumpEnabled &&
                    guestMem.IsValid(st.vbBase, st.vbSize);
                std::vector<uint8_t>& sBuf = (s == 0u) ? vb : prep.vbStreamsExtra[s - 1u];
                if (sBuf.size() != st.vbSize) sBuf.resize(st.vbSize);
                if (s == 0u) STALL_STAGE("vb-fill");
                if (immComplete) {
                    std::memcpy(sBuf.data(), t_immSnap, st.vbSize);
                } else if (!guestMem.ReadBytes(st.vbBase, sBuf.data(), st.vbSize)) {
                    refuse("vb-unreadable", s_cpRefuseVbMissing,
                           "- vertex buffer range validated but ReadBytes failed.");
                    vbAborted = true;
                    break;
                }

                if (immWhy >= 0) {
                    static std::atomic<uint32_t> s_immHit{0}, s_immMiss{0}, s_immDiff{0}, s_immWhy[7]{}, s_cbDiff{0};
                    static std::atomic<uint32_t> s_immShort{0};
                    static std::atomic<uint32_t> s_immMissP4{0}, s_immMissP6{0}, s_immMissP8{0},
                        s_immMissP13{0}, s_immMissPOther{0};
                    static const bool s_cbApply = [] { const char* e = std::getenv("MCLA_IMM_CB_APPLY"); return e && e[0] == '1'; }();
                    s_immWhy[immWhy].fetch_add(1, std::memory_order_relaxed);
                    if (immWhy == 0) {
                        const size_t o = static_cast<size_t>(immOff);
                        const size_t n = static_cast<size_t>(immLen);
                        if (o <= sBuf.size() && n <= sBuf.size() - o && n != 0u) {
                            if (!immComplete && std::memcmp(sBuf.data() + o, t_immSnap + o, n) != 0) {
                                s_immDiff.fetch_add(1, std::memory_order_relaxed);
                                std::memcpy(sBuf.data() + o, t_immSnap + o, n);
                            }
                            s_immHit.fetch_add(1, std::memory_order_relaxed);
                            if (n < static_cast<size_t>(st.vbSize))
                                s_immShort.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            s_immMiss.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else if (immWhy == 6) {
                        if (std::memcmp(sBuf.data(), t_immSnap, st.vbSize) != 0) {
                            s_cbDiff.fetch_add(1, std::memory_order_relaxed);
                            if (s_cbApply) std::memcpy(sBuf.data(), t_immSnap, st.vbSize);
                        }
                    } else {
                        s_immMiss.fetch_add(1, std::memory_order_relaxed);
                        if (immWhy == 2 && dc.primitiveTopology == 4u) {
                            static std::atomic<uint32_t> s_msq{0};
                            const uint32_t mq = s_msq.fetch_add(1, std::memory_order_relaxed) + 1u;
                            if (mq <= 8u || (mq % 200000u) == 0u)
                                MCLA_LOG_INFO("IMM-MISS-SEQ #{} seq={} vb={:08X} size={} stride={}",
                                              mq, dc.cpSeq, st.vbBase, st.vbSize, st.vbStride);
                        }
                        switch (dc.primitiveTopology) {
                            case 4u: s_immMissP4.fetch_add(1, std::memory_order_relaxed); break;
                            case 6u: s_immMissP6.fetch_add(1, std::memory_order_relaxed); break;
                            case 8u: s_immMissP8.fetch_add(1, std::memory_order_relaxed); break;
                            case 13u: s_immMissP13.fetch_add(1, std::memory_order_relaxed); break;
                            default: s_immMissPOther.fetch_add(1, std::memory_order_relaxed); break;
                        }
                    }
                    const uint32_t n = s_immHit.load(std::memory_order_relaxed) + s_immMiss.load(std::memory_order_relaxed);
                    if (n == 1u || (n % 20000u) == 0u)
                        MCLA_LOG_INFO("IMM-SNAP n={} hit={} miss={} staleFixed={} why=noSeq:{}/id:{}/base:{}/len:{}/torn:{} cbReplay={} cbDiff={} cbApply={} idPrim=p4:{} p6:{} p8:{} p13:{} other:{} partial:{} staleFixedScope={}",
                                      n, s_immHit.load(), s_immMiss.load(), s_immDiff.load(), s_immWhy[1].load(),
                                      s_immWhy[2].load(), s_immWhy[3].load(), s_immWhy[4].load(), s_immWhy[5].load(),
                                      s_immWhy[6].load(), s_cbDiff.load(), s_cbApply ? 1 : 0,
                                      s_immMissP4.load(), s_immMissP6.load(), s_immMissP8.load(),
                                      s_immMissP13.load(), s_immMissPOther.load(), s_immShort.load(),
                                      s_vbDumpEnabled ? "all-compared" : "partial-live-read");
                }

                if (s == 0u && dc.rectVertexByteCount) {
                    const bool sameRange = (st.vbBase == dc.vbBase && st.vbStride == dc.vbStride);
                    const uint64_t offset = dc.rectVertexByteOffset;
                    const size_t length = dc.rectVertexByteCount;
                    if (!sameRange) {
                        static std::atomic<uint32_t> s_rectSnapSkips{0};
                        const uint32_t sn = s_rectSnapSkips.fetch_add(1, std::memory_order_relaxed);
                        if (g_p0BlackProbe) g_p0BlackSnapSkip.fetch_add(1, std::memory_order_relaxed);
                        if (sn < 8u || (sn % 1024u) == 0u)
                            MCLA_LOG_INFO("P0-RECT-SNAPSHOT-SKIP #{} seq={} snapVb={:08X} snapStride={} curVb={:08X} curStride={} offset={} bytes={}",
                                          sn + 1u, dc.cpSeq, dc.vbBase, dc.vbStride, st.vbBase, st.vbStride, offset, length);
                    } else if (offset + length <= sBuf.size() && length <= sizeof(dc.rectVertexBytes)) {
                        uint8_t* dst = sBuf.data() + static_cast<size_t>(offset);
                        if (std::memcmp(dst, dc.rectVertexBytes, length) != 0) {
                            static const bool s_rectPreferFresh = [] {
                                const char* e = std::getenv("MCLA_RECT_PREFER_FRESH");
                                return e != nullptr && e[0] == '1';
                            }();
                            if (!s_rectPreferFresh) std::memcpy(dst, dc.rectVertexBytes, length);
                            static std::atomic<uint32_t> changes{0};
                            const uint32_t n = changes.fetch_add(1, std::memory_order_relaxed);
                            if (g_p0BlackProbe) g_p0BlackSnapChg.fetch_add(1, std::memory_order_relaxed);
                            if (n < 8u || n % 1024u == 0u)
                                MCLA_LOG_INFO("P0-RECT-SNAPSHOT-CHANGED #{} seq={} vb={:08X} offset={} bytes={}", n + 1u, dc.cpSeq, st.vbBase, offset, length);
                        }
                    }
                }

                if (s == 0u && s_vbDumpEnabled) {
                    static StatCtr<uint32_t> s_vbDump{0};
                    static const uint32_t s_vbDumpCap = [](){
                        const char* e = std::getenv("MCLA_VB_DUMP_CAP");
                        return (e && *e) ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : 900u;
                    }();
                    const uint32_t dn = s_vbDump.fetch_add(1) + 1;
                    if (dn <= s_vbDumpCap && dc.vbSize <= 65536u && dc.vbStride > 0 &&
                        (dc.vbSize % dc.vbStride) == 0u) {
                        char name[96];
                        std::snprintf(name, sizeof(name), "vb_raw_%04d_%08X_s%02u_%u.bin",
                                      dn, dc.vbBase, dc.vbStride, dc.vbSize);
                        if (std::FILE* f = std::fopen(name, "wb")) {
                            std::fwrite(sBuf.data(), 1, dc.vbSize, f);
                            std::fclose(f);
                        }
                        MCLA_LOG_INFO("VB-DRAW #{} vb={:08X} size={} stride={} n={} prim={} tex={} t0={:08X} t1={:08X}",
                                      dn, dc.vbBase, dc.vbSize, dc.vbStride, dc.numIndices,
                                      dc.primitiveTopology, dc.textureCount,
                                      dc.textureCount > 0u ? dc.texturePoolVa[0] : 0u,
                                      dc.textureCount > 1u ? dc.texturePoolVa[1] : 0u);
                        if (dn <= 8 || (dn % 200) == 0) {
                            char els[280] = {0};
                            size_t w = 0;
                            for (uint32_t fe = 0u;
                                 fe < dc.vbElementCount && fe < mcla::native::kCpVertexElementMax &&
                                 w + 48 < sizeof(els); ++fe) {
                                w += static_cast<size_t>(std::snprintf(
                                    els + w, sizeof(els) - w,
                                    "e%u:off%u,st%u,xs%u,b%u,en%u,",
                                    dc.vbElements[fe].elementIndex,
                                    dc.vbElements[fe].offsetBytes,
                                    dc.vbElements[fe].strideBytes,
                                    dc.vbElements[fe].fmt.xenos,
                                    dc.vbElements[fe].fmt.bytes,
                                    dc.vbElements[fe].endianness));
                            }
                            MCLA_LOG_WARN("VB-DUMP #{} base={:08X} size={} stride={} nelem={} nverts={} [{}]",
                                          dn, dc.vbBase, dc.vbSize, dc.vbStride, dc.vbElementCount,
                                          (dc.vbStride > 0) ? (dc.vbSize / dc.vbStride) : 0u, els);
                            for (uint32_t tb = 0u;
                                 tb < dc.textureCount && tb < 4u; ++tb) {
                                mcla::native::GuestTextureDesc bt{};
                                const uint8_t* bts = dc.textureDescriptorBytes[tb];
                                if (mcla::native::DecodeGuestTextureDescriptor(
                                        bts, bt) && bt.valid) {
                                    MCLA_LOG_WARN(
                                        "TEXTURE-BIND #{} ti={} dim={} "
                                        "baseAddress={:08X} {}x{} "
                                        "xenos={} endianness={} "
                                        "tiled={} poolVa={:08X}",
                                        dn, tb,
                                        static_cast<uint32_t>(bt.dimension),
                                        bt.baseAddress, bt.width, bt.height,
                                        bt.xenosFormat,
                                        bt.endianness, bt.tiled,
                                        dc.texturePoolVa[tb]);
                                } else {
                                    MCLA_LOG_WARN(
                                        "TEXTURE-BIND #{} ti={} "
                                        "DECODE-REFUSED(first4={:02X}{:02X}"
                                        "{:02X}{:02X})",
                                        dn, tb, bts[0], bts[1], bts[2], bts[3]);
                                }
                            }
                        }
                    }
                }

                if (streamEndian != mcla::native::kCpVertexEndianNone) {
                    const uint32_t dwords = st.vbSize / 4u;
                    uint8_t *vbPtr = sBuf.data();
                    switch (streamEndian) {
                    case mcla::native::kCpVertexEndian8in16:  VbSwapDwords(vbPtr, dwords, 1); break;
                    case mcla::native::kCpVertexEndian8in32:  VbSwapDwords(vbPtr, dwords, 3); break;
                    case mcla::native::kCpVertexEndian16in32: VbSwapDwords(vbPtr, dwords, 2); break;
                    default: break;
                    }
                }

                if (s_stride36UvDiv && s == 0u && hasColorAt24 && st.vbStride == 36u && st.vbSize >= 36u && !texW.empty() && !texH.empty()) {
                    const uint32_t w = texW[0];
                    const uint32_t h = texH[0];
                    if (w > 0u && h > 0u) {
                        const uint32_t numVerts = st.vbSize / 36u;
                        for (uint32_t v = 0; v < numVerts; ++v) {
                            uint8_t* uvb = sBuf.data() + v * 36u + 28u;
                            float u = 0.f, vv = 0.f;
                            std::memcpy(&u, uvb, 4);
                            std::memcpy(&vv, uvb + 4, 4);
                            const float amax = std::max(std::abs(u), std::abs(vv));
                            if (amax > 2.0f) {
                                float nu = u / static_cast<float>(w);
                                float nv = vv / static_cast<float>(h);
                                nu -= std::floor(nu);
                                nv -= std::floor(nv);
                                u = nu;
                                vv = nv;
                                std::memcpy(uvb, &u, 4);
                                std::memcpy(uvb + 4, &vv, 4);
                                uvRewritten = true;
                            }
                        }
                    }
                }

                if (vbCanPersist && prep.vbPageCount[s] > 0 && !(s == 0u && uvRewritten)) {
                    prep.vbCheckPersistent[s] = true;
                    prep.vbPersistentKey[s] = vbKey;
                    prep.vbContentHash[s] = HashBlock8(0xcbf29ce484222325ull, sBuf.data(), st.vbSize);
                }
            }
            if (vbAborted) break;

            bool vbFmtUnmapped = false;
            bool vbElemOutOfRange = false;
            for (uint32_t fe = 0u; fe < dc.vbElementCount; ++fe) {
                if (fe >= mcla::native::kCpVertexElementMax) {
                    vbElemOutOfRange = true;
                    break;
                }
                if (dc.vbElements[fe].fmt.known == 0u ||
                    dc.vbElements[fe].fmt.bytes == 0u) {
                    vbFmtUnmapped = true;
                    break;
                }
            }
            if (vbElemOutOfRange) {
                refuse("vb-elem-out-of-range", s_cpRefuseVbElemOutOfRange,
                       "- vbElementCount exceeds kCpVertexElementMax, so the "
                         "captured element table and the array holding it "
                         "disagree. NOT walked; NOT drawn.");
                break;
            }
            if (vbFmtUnmapped) {
                refuse("vb-fmt-unmapped", s_cpRefuseVbFmtUnmapped,
                       "- the vfetch's 6-bit data_format() is not one of the "
                         "named xenos::VertexFormats, so it has no byte size "
                         "and no DXGI equivalent. NOT defaulted to any format. "
                         "(element ordinal and format id are on "
                         "CP-FETCHVB-DESC / DRAW-CP-LAYOUT.)");
                break;
            }
            if (dc.vbElementCount == 0u &&
                (dc.vbFormat.known == 0u || dc.vbFormat.bytes == 0u)) {
                refuse("vb-fmt-unmapped", s_cpRefuseVbFmtUnmapped,
                       "- the vfetch's 6-bit data_format() is not one of the named "
                         "xenos::VertexFormats, so it has no byte size and no DXGI "
                         "equivalent. NOT defaulted to any format.");
                break;
            }
            if (dc.vbStride < dc.vbFormat.bytes) {
                refuse("vb-fmt-stride", s_cpRefuseVbFmtStride,
                       "- vbStride is smaller than the decoded format's own size, "
                         "so one vertex cannot hold one element. NOT drawn; the "
                         "decode is wrong, not the draw.");
                break;
            }
            if (!indexed && !rawVbDraw &&
                (static_cast<uint64_t>(dc.idxOffset) +
                 static_cast<uint64_t>(dc.numIndices)) *
                        static_cast<uint64_t>(dc.vbFormat.bytes) >
                    static_cast<uint64_t>(dc.vbSize)) {
                refuse("vb-fmt-short", s_cpRefuseVbFmtShort,
                       "- non-indexed draw: (idxOffset + num_indices) * the decoded format's size "
                         "exceeds the resolved vertex buffer. See numIdx/vb/stride on this "
                         "line and stride/fmtB on CP-DRAW-BRIDGE.");
                break;
            }

            D3D12Backend::DynamicMeshDesc& desc = prep.desc;
            desc.rawVb = rawVbDraw;
            desc.streamCount = streamCount;
            {
                namespace rqw = mcla::native;
                const auto& sr = dc.rasterState;
                const uint32_t need = (1u << rqw::CpSnapshotReg::kCpSnapWinScissorTL) | (1u << rqw::CpSnapshotReg::kCpSnapWinScissorBR);
                if ((sr.presentMask & need) == need) {
                    const uint32_t tl = sr.regs[rqw::CpSnapshotReg::kCpSnapWinScissorTL], br = sr.regs[rqw::CpSnapshotReg::kCpSnapWinScissorBR];
                    const bool haveWo = !(tl >> 31) &&
                                        (sr.presentMask & (1u << rqw::CpSnapshotReg::kCpSnapWinOffset)) != 0u;
                    const uint32_t wo = haveWo ? sr.regs[rqw::CpSnapshotReg::kCpSnapWinOffset] : 0u;
                    const int32_t ox = int32_t(wo << 17) >> 17, oy = int32_t(wo << 1) >> 17;
                    const int32_t l = int32_t(tl & 0x3FFFu) + ox, t = int32_t((tl >> 16) & 0x3FFFu) + oy;
                    const int32_t r = int32_t(br & 0x3FFFu) + ox, b = int32_t((br >> 16) & 0x3FFFu) + oy;
                    if (r > l && b > t) {
                        desc.winScissorValid = true; desc.winScissorL = l; desc.winScissorT = t; desc.winScissorR = r; desc.winScissorB = b;
                    }
                }
            }
            bool vpYFlipped = false;
            float vpXs = 0.0f, vpXo = 0.0f, vpYs = 0.0f, vpYo = 0.0f;
            {
                namespace rqs = mcla::native;
                const auto& vr = dc.rasterState;
                const uint32_t vte = vr.regs[rqs::CpSnapshotReg::kCpSnapPaClVteCntl];
                const uint32_t need = (1u << rqs::CpSnapshotReg::kCpSnapVpXScale) | (1u << rqs::CpSnapshotReg::kCpSnapVpYOffset) |
                                      (1u << rqs::CpSnapshotReg::kCpSnapPaClVteCntl);
                if ((vr.presentMask & need) == need && (vte & 0xFu) == 0xFu) {
                    std::memcpy(&vpXs, &vr.regs[rqs::CpSnapshotReg::kCpSnapVpXScale], 4);
                    std::memcpy(&vpXo, &vr.regs[rqs::CpSnapshotReg::kCpSnapVpXOffset], 4);
                    std::memcpy(&vpYs, &vr.regs[rqs::CpSnapshotReg::kCpSnapVpYScale], 4);
                    std::memcpy(&vpYo, &vr.regs[rqs::CpSnapshotReg::kCpSnapVpYOffset], 4);
                    const float w = 2.0f * std::fabs(vpXs), h = 2.0f * std::fabs(vpYs);
                    if (std::isfinite(vpXs + vpXo + vpYs + vpYo) && w >= 1.0f && h >= 1.0f && w <= 8192.0f && h <= 8192.0f) {
                        desc.guestVpValid = true;
                        desc.guestVpX = vpXo - std::fabs(vpXs); desc.guestVpY = vpYo - std::fabs(vpYs);
                        desc.guestVpW = w; desc.guestVpH = h;
                        float vpZs = 1.0f;
                        if (vr.presentMask & (1u << rqs::CpSnapshotReg::kCpSnapVpZScale)) {
                            std::memcpy(&vpZs, &vr.regs[rqs::CpSnapshotReg::kCpSnapVpZScale], 4);
                        }
                        static const bool s_noStdZFixVp = []() {
                            const char* e = std::getenv("MCLA_NO_STDZ_SHADOW_FIX");
                            return e && e[0] == '1';
                        }();
                        const bool vteHasZScale = (vte & 0x10u) != 0u;
                        desc.depthMirrored = DepthCompareMirrored() && (s_noStdZFixVp ? true : (vteHasZScale && vpZs < 0.0f));
                        vpYFlipped = !s_noYFlip && (vpYs > 0.0f) && ((vte & 0x4u) != 0u);

                        static const bool s_yflipCensus = [] {
                            const char* e = std::getenv("MCLA_TEMP_YFLIP_CENSUS");
                            return e && e[0] == '1';
                        }();
                        if (s_yflipCensus && vpYs > 0.0f) {
                            if ((vte & 0x4u) == 0u) {
                                static std::atomic<uint32_t> s_yPosNoFlip{0};
                                const uint32_t n = s_yPosNoFlip.fetch_add(1) + 1;
                                if (n <= 8 || (n % 4096u) == 0u)
                                    MCLA_LOG_ERROR("YFLIP-CENSUS ys>0 vteY=0 n={} ys={:.3f} vte={:08X}",
                                                   n, vpYs, vte);
                            } else {

                                static std::atomic<uint32_t> s_yPosFlip{0};
                                const uint32_t n = s_yPosFlip.fetch_add(1) + 1;
                                if (n <= 4 || (n % 4096u) == 0u)
                                    MCLA_LOG_ERROR("YFLIP-CENSUS-CONTROL ys>0 vteY=1 n={} ys={:.3f}", n, vpYs);
                            }
                        }
                    }
                }
            }
            if (dc.rtCaptured) {
                desc.hasRt = true;
                desc.rtSurfaceInfo = dc.rtSurfaceInfo;
                desc.rtColorInfo = dc.rtColorInfo;
                desc.rtDepthInfo = dc.rtDepthInfo;
                desc.rtScissorBr = dc.rtScissorBr;
                if (!s_noMrt) {
                    if (dc.rtBoundMask == 0u && dc.psProgram.present == 0u) {
                        desc.rtCount = 0;
                        desc.rtActiveMask = 0;
                    } else if (dc.rtBoundMask != 0u) {
                        uint8_t rtCnt = 0;
                        for (uint32_t i = 0u; i < 4u; ++i) {
                            desc.rtColorInfoMrt[i] = dc.rtColorInfoMrt[i];
                            if (dc.rtBoundMask & (1u << i)) rtCnt = static_cast<uint8_t>(i + 1u);
                        }
                        desc.rtActiveMask = static_cast<uint8_t>(dc.rtBoundMask & 0xFu);
                        desc.rtCount = rtCnt;
                    } else {
                        desc.rtColorInfoMrt[0] = dc.rtColorInfo;
                        desc.rtActiveMask = 1;
                        desc.rtCount = 1;
                    }
                } else {
                    desc.rtColorInfoMrt[0] = dc.rtColorInfo;
                    desc.rtActiveMask = 1;
                    desc.rtCount = 1;
                }
            }
            if (dc.rasterState.presentMask & (1u << mcla::native::CpSnapshotReg::kCpSnapDepthClear)) {
                desc.guestDepthClearValid = true;
                desc.guestDepthClear = dc.rasterState.regs[mcla::native::CpSnapshotReg::kCpSnapDepthClear];
            }
            desc.vertexBytes = vb.empty() ? nullptr : vb.data();
            desc.vertexBytesSize = static_cast<uint32_t>(vb.size());
            if (!prep.vbCleanHit[0] && streamCount == 1u && dc.vbSize >= 16384u && !vb.empty()) {
                uint64_t h = 1469598103934665603ull;
                auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
                mix(dc.vbBase); mix(dc.vbSize); mix(dc.vbStride); mix(dc.vbElementCount);
                for (uint32_t fe = 0; fe < dc.vbElementCount && fe < mcla::native::kCpVertexElementMax; ++fe)
                    mix((uint64_t(dc.vbElements[fe].fmt.xenos) << 32) | (uint64_t(dc.vbElements[fe].offsetBytes) << 8) | dc.vbElements[fe].endianness);
                const uint8_t* vp = vb.data();
                const size_t hashBytes = std::min<size_t>(dc.vbSize, vb.size());
                h = HashBlock8(h, vp, hashBytes);
                desc.vbDedupeKey = h | 1ull;
            }
            desc.vertexStride = dc.vbStride;
            desc.vertexCount = vertexCount;
            {
                static const bool s_uvDiagEnabled = [] { const char* e = std::getenv("MCLA_LOG_LEVEL"); return e && e[0] >= '0' && e[0] <= '2'; }();
                static std::atomic<uint32_t> s_uvDiag{0};
                const uint32_t ud = s_uvDiagEnabled ? (s_uvDiag.fetch_add(1, std::memory_order_relaxed) + 1u) : 0u;
                if (s_uvDiagEnabled && !vb.empty() && vb.size() >= 36 && (ud <= 4 || (ud % 500) == 0)) {

                    {
                        char hex[253] = {};
                        char flt[353] = {};
                        const uint32_t avail =
                            (dc.vbSize < 84u) ? dc.vbSize : 84u;
                        for (uint32_t k = 0; k < avail; ++k) {
                            std::snprintf(hex + k * 2, 3, "%02X",
                                          vb.data()[k]);
                        }
                        for (uint32_t k = 0; k + 4 <= avail && k < 84; k += 4) {
                            float fv = 0;
                            std::memcpy(&fv, vb.data() + k, 4);
                            char tmp[32] = {};
                            std::snprintf(tmp, sizeof(tmp), "%.3g,",
                                          static_cast<double>(fv));
                            std::strncat(flt, tmp,
                                         sizeof(flt) - std::strlen(flt) - 1);
                        }
                        MCLA_LOG_INFO("VERTEX-V0 #{} vbBase={:08X} stride={} "
                                      "bytes={} floats=[{}]",
                                      ud, dc.vbBase, dc.vbStride, hex, flt);
                    }
                    uint32_t w6 = 0, w7 = 0, w8 = 0;
                    float f6 = 0, f7 = 0, f8 = 0;
                    std::memcpy(&w6, vb.data() + 24, 4);
                    std::memcpy(&w7, vb.data() + 28, 4);
                    std::memcpy(&w8, vb.data() + 32, 4);
                    std::memcpy(&f6, &w6, 4);
                    std::memcpy(&f7, &w7, 4);
                    std::memcpy(&f8, &w8, 4);
                    MCLA_LOG_INFO("VERTEX-UV #{} stride={} off24={:08X}({:.4f}) "
                                  "off28={:08X}({:.4f}) off32={:08X}({:.4f})",
                                  ud, dc.vbStride, w6, f6, w7, f7, w8, f8);

                    if (!texPayloads.empty() && !texPayloads[0].empty() &&
                        texW.size() > 0 && texH.size() > 0 && texW[0] > 0 &&
                        f7 >= 0.0f && f7 < 1.0f && f8 >= 0.0f && f8 < 1.0f) {
                        uint32_t tw = texW[0], th = texH[0];
                        uint32_t tx = static_cast<uint32_t>(f7 * tw);
                        uint32_t ty = static_cast<uint32_t>(f8 * th);
                        if (tx >= tw) tx = tw - 1;
                        if (ty >= th) ty = th - 1;
                        const uint8_t* px = texPayloads[0].data() +
                                            (static_cast<size_t>(ty) * tw + tx) * 4u;

                        if ((static_cast<size_t>(ty) * tw + tx + 1u) * 4u <=
                            texPayloads[0].size()) {
                            MCLA_LOG_INFO("TEXEL-AT-UV #{} u={:.4f} v={:.4f} "
                                          "tex={}x{} xy={}x{} rgba=({},{},{},{})",
                                          ud, f7, f8, tw, th, tx, ty,
                                          px[0], px[1], px[2], px[3]);

                            uint32_t fy = (th - 1) - ty;
                            if ((static_cast<size_t>(fy) * tw + tx + 1u) * 4u <=
                                texPayloads[0].size()) {
                                const uint8_t* fx = texPayloads[0].data() +
                                                    (static_cast<size_t>(fy) * tw + tx) * 4u;
                                MCLA_LOG_INFO("TEXEL-FLIP #{} u={:.4f} v={:.4f} "
                                              "xy={}x{} rgba=({},{},{},{})",
                                              ud, f7, f8, tx, fy,
                                              fx[0], fx[1], fx[2], fx[3]);
                            }
                        }
                    }
                }
            }

            {
              static StatCtr<uint32_t> s_vdump{0};
              const uint32_t vn =
                  s_vdump.fetch_add(1, std::memory_order_relaxed) + 1u;
              if (vn <= 12u || (vn % 500u) == 0u) {
                uint32_t dw[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                float fl[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                const size_t avail = std::min<size_t>(vb.size(), 32u);
                if (avail > 0u) {
                  std::memcpy(dw, vb.data(), avail);
                }
                std::memcpy(fl, dw, sizeof(fl));
                MCLA_LOG_WARN(
                    "DRAW-CP-VERTEX #{} vbBase={:08X} vbSize={} stride={} fmtB={} "
                    "descs={}/{} numIdx={} vtxCount={} | dword[0..7]=[{:08X} "
                    "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}] "
                    "float[0..7]=[{:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} "
                    "{:.4f} {:.4f}]",
                    vn, dc.vbBase, dc.vbSize, dc.vbStride, dc.vbFormat.bytes,
                    dc.vbDescCount, dc.vbFullCount, dc.numIndices, vertexCount,
                    dw[0], dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], dw[7], fl[0],
                    fl[1], fl[2], fl[3], fl[4], fl[5], fl[6], fl[7]);
              }
            }

            desc.indexed = indexed;

            desc.baseVertexLocation = static_cast<int32_t>(dc.idxOffset);
            if (indexed) {
                if (!prep.ibCleanHit &&
                    !(dc.primitiveTopology == 13u || (dc.primitiveTopology == 6u && tc.count >= 3u))) {
                    const uint32_t ibSz = tc.count * (tc.isWide ? 4u : 2u);
                    prep.ib.resize(ibSz);
                    if (ibSz > 0u) {
                        std::memcpy(prep.ib.data(),
                                    tc.isWide ? static_cast<const void*>(tc.wide.data())
                                              : static_cast<const void*>(tc.narrow.data()),
                                    ibSz);
                        if (prep.ibCheckPersistent) {
                            prep.ibContentHash = HashBlock8(0xcbf29ce484222325ull, prep.ib.data(), ibSz);
                        }
                    }
                    desc.indexBytes = prep.ib.data();
                } else {
                    desc.indexBytes = nullptr;
                }
                desc.indexBytesSize = tc.count * (tc.isWide ? 4u : 2u);
                desc.indexFormat = tc.isWide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;

                desc.indexCount = tc.count;
            }
            bool constBanksBuilt = false;
            auto ensureConstBanks = [&]() {
                if (constBanksBuilt) return;
                constBanksBuilt = true;
                STALL_STAGE("constbank");
                static_assert(mcla::native::kDrawConstBankBytes == mcla::renderer::kShaderConstantBankBytes,
                              "queued bank snapshot matches the renderer constant bank size");
                const bool nativeBank = dc.constBank != nullptr;
                prep.constBank = dc.constBank;
                if (!nativeBank) {
                    if (dc.frameId & 0x80000000u) {
                        static std::atomic<uint32_t> s_bankMiss{0};
                        const uint32_t bm = s_bankMiss.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (bm <= 16u || (bm % 1000u) == 0u)
                            MCLA_LOG_ERROR("CONST-BANK-MISS #{} frameId={:08X} seq={} prim={} numIdx={}", bm, dc.frameId, dc.cpSeq,
                                           dc.primitiveTopology, dc.numIndices);
                    }
                    static const bool s_keepCpBankFallback = [] {
                        const char* e = std::getenv("MCLA_KEEP_CP_BANK_FALLBACK");
                        return e && e[0] == '1';
                    }();
                    bool devBanksOk = false;
                    if (!s_keepCpBankFallback && dc.dev != 0u) {
                        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
                        const uint32_t n = mcla::renderer::kShaderConstantBankBytes;
                        devBanksOk = mem.ReadBytes(dc.dev + 0x780u, prep.vsBank.data(), n) &&
                                     mem.ReadBytes(dc.dev + 0x1780u, prep.psBank.data(), n);
                        if (devBanksOk) {
                            prep.vsConstBytesSize = n;
                            prep.psConstBytesSize = n;
                            desc.guestConstBytes = prep.ConstVsBytes();
                            desc.guestConstBytesSize = n;
                            desc.guestPsConstBytes = prep.ConstPsBytes();
                            desc.guestPsConstBytesSize = n;
                        }
                    }
                    if (!devBanksOk && FillGuestConstantBankTo(prep.vsBank.data(), prep.psBank.data(),
                                                mcla::renderer::kShaderConstantBankBytes, desc)) {
                        prep.vsConstBytesSize = desc.guestConstBytesSize;
                        prep.psConstBytesSize = desc.guestPsConstBytesSize;
                    }
                }
                if (nativeBank) {
                    prep.vsConstBytesSize = mcla::renderer::kShaderConstantBankBytes;
                    prep.psConstBytesSize = mcla::renderer::kShaderConstantBankBytes;
                    desc.guestConstBytes = prep.ConstVsBytes();
                    desc.guestConstBytesSize = prep.vsConstBytesSize;
                    desc.guestPsConstBytes = prep.ConstPsBytes();
                    desc.guestPsConstBytesSize = prep.psConstBytesSize;
                    {
                        static StatCtr<uint32_t> s_nc{0};
                        const uint32_t q = s_nc.fetch_add(1) + 1;
                        if (q <= 12 || (q % 20000) == 0) {
                            std::vector<uint8_t> cpPs(mcla::renderer::kShaderConstantBankBytes);
                            mcla::gpu::CpShaderConstantInfo inf{};
                            const bool ok = mcla::gpu::CpBuildShaderConstantBank(mcla::gpu::CpShaderStage::kPixel, cpPs.data(),
                                                                                 mcla::renderer::kShaderConstantBankBytes, &inf);
                            auto rf = [](const uint8_t* p, uint32_t o) { uint32_t u = (uint32_t(p[o])<<24)|(uint32_t(p[o+1])<<16)|(uint32_t(p[o+2])<<8)|p[o+3]; float f; std::memcpy(&f,&u,4); return f; };
                            auto cnt = [](const uint8_t* p) { uint32_t c = 0; for (uint32_t k = 0; k < 256; ++k) { uint32_t a=0; for (int j=0;j<16;++j) a|=p[k*16+j]; c += a!=0; } return c; };
                            const uint8_t* np = prep.ConstPsBytes();
                            MCLA_LOG_WARN("TEMP-NATIVE-VS-CP-CONST #{} cpBuilt={} nativeNZ={} cpNZ={} native c254.raw={:02X}{:02X}{:02X}{:02X} c255.raw={:02X}{:02X}{:02X}{:02X} cp c254=({:.3f},{:.3f},{:.3f},{:.3f}) c255=({:.3f},{:.3f},{:.3f},{:.3f}) cp c26.x={:.3f} native c26.x(raw be)={:.3f}",
                                q, ok?1:0, cnt(np), cnt(cpPs.data()), np[4064],np[4065],np[4066],np[4067], np[4080],np[4081],np[4082],np[4083],
                                rf(cpPs.data(),4064),rf(cpPs.data(),4068),rf(cpPs.data(),4072),rf(cpPs.data(),4076),
                                rf(cpPs.data(),4080),rf(cpPs.data(),4084),rf(cpPs.data(),4088),rf(cpPs.data(),4092),
                                rf(cpPs.data(),416), rf(np,416));
                        }
                    }
                }

                STALL_STAGE("cb-hash");

                static thread_local std::shared_ptr<const mcla::native::DrawConstBank> s_nativeHashBank;
                static thread_local uint64_t s_nativeVsHash = 0, s_nativePsHash = 0;
                static const bool s_noBankDedup = [] { const char* e = std::getenv("MCLA_NO_BANK_DEDUP"); return e && e[0] == '1'; }();
                if (nativeBank && !s_noBankDedup && dc.constBank == s_nativeHashBank) {
                    prep.vsConstHash = s_nativeVsHash;
                    prep.psConstHash = s_nativePsHash;
                } else {
                    if (prep.vsConstBytesSize > 0u) {
                        prep.vsConstHash = D3D12Backend::HashConstantBankMemo(prep.ConstVsBytes(), prep.vsConstBytesSize);
                    }
                    if (prep.psConstBytesSize > 0u) {
                        prep.psConstHash = D3D12Backend::HashConstantBankMemo(prep.ConstPsBytes(), prep.psConstBytesSize);
                    }
                    if (s_noBankDedup) s_nativeHashBank.reset();
                    else s_nativeHashBank = dc.constBank;
                    s_nativeVsHash = prep.vsConstHash;
                    s_nativePsHash = prep.psConstHash;
                }
                desc.vsConstPreHash = prep.vsConstHash;
                desc.psConstPreHash = prep.psConstHash;
                STALL_STAGE("cb-post");
            };

            if (!s_noClearFastpath && !indexed && dc.primitiveTopology == 8u && streamCount == 1u &&
                dc.rtCaptured != 0u && dc.numIndices >= 3u && (dc.numIndices % 3u) == 0u &&
                (dc.numIndices / 3u) <= 8u && dc.vbStride > 0u && (dc.vbStride % 4u) == 0u &&
                dc.vbElementCount > 0u && dc.vbElementCount <= mcla::native::kCpVertexElementMax &&
                static_cast<uint64_t>(dc.numIndices) * dc.vbStride <= vb.size() &&
                dc.vsProgram.present != 0u && dc.vsProgram.captured > 0u &&
                dc.vsProgram.captured <= kCpShaderBodyDwords &&
                (dc.psProgram.present == 0u ||
                 (dc.psProgram.captured > 0u && dc.psProgram.captured <= kCpShaderBodyDwords))) {
                bool floatOnly = true;
                for (uint32_t fe = 0u; fe < dc.vbElementCount; ++fe) {
                    const uint32_t dx = dc.vbElements[fe].fmt.dxgi;
                    if (dx != 2u && dx != 6u && dx != 16u && dx != 41u && dx != 34u && dx != 10u) {
                        floatOnly = false;
                        break;
                    }
                }
                const auto& rs = dc.rasterState;
                const bool haveClip = (rs.presentMask & (1u << CpSnapshotReg::kCpSnapPaClipCntl)) != 0u;
                const bool haveSu = (rs.presentMask & (1u << CpSnapshotReg::kCpSnapPaSuScModeCntl)) != 0u;
                const bool haveVte = (rs.presentMask & (1u << CpSnapshotReg::kCpSnapPaClVteCntl)) != 0u;
                const bool haveCc = (rs.presentMask & (1u << CpSnapshotReg::kCpSnapColorControl)) != 0u;
                const uint32_t ccReg = haveCc ? rs.regs[CpSnapshotReg::kCpSnapColorControl] : 0u;
                const bool alphaTestOn = haveCc && ((ccReg >> 3) & 1u) != 0u && (ccReg & 7u) != 7u;
                static const bool s_noAlphaToMaskClr = [] { const char* e = std::getenv("MCLA_NO_ALPHA_TO_MASK"); return e && e[0] == '1'; }();
                const bool alphaToMaskOn = !s_noAlphaToMaskClr && haveCc && ((ccReg >> 4) & 1u) != 0u;

                const bool haveColorMask = (rs.presentMask & (1u << CpSnapshotReg::kCpSnapColorMask)) != 0u;
                const uint32_t colorMask = haveColorMask ? rs.regs[CpSnapshotReg::kCpSnapColorMask] : 0xFu;
                const bool haveBlend0 = (rs.presentMask & (1u << CpSnapshotReg::kCpSnapBlendControl0)) != 0u;
                const uint32_t blend0 = rs.regs[CpSnapshotReg::kCpSnapBlendControl0];
                const bool blendIdentity = !haveBlend0 || (blend0 == 0x00010001u);

                const bool haveDc = (rs.presentMask & (1u << CpSnapshotReg::kCpSnapDepthControl)) != 0u;
                const uint32_t dcv = rs.regs[CpSnapshotReg::kCpSnapDepthControl];
                static const bool s_noStencilClr = [] { const char* e = std::getenv("MCLA_NO_STENCIL"); return e && e[0] == '1'; }();
                const bool stencilOn = !s_noStencilClr && haveDc && ((dcv & 1u) != 0u);
                const bool zEn = haveDc && ((dcv & 2u) != 0u);
                const bool zWr = haveDc && ((dcv & 4u) != 0u);
                const uint32_t zFn = (dcv >> 4) & 7u;
                const bool depthGateOk = !stencilOn && (!zEn || zFn == 7u);

                const uint32_t rtMask = s_noMrt ? 1u : (desc.rtActiveMask & 0xFu);
                const uint32_t rt0Mask = colorMask & 0xFu;
                const bool rtColorFormatValid =
                    (MapXenosColorFormatToDxgi((dc.rtColorInfo >> 16) & 0xFu) != DXGI_FORMAT_UNKNOWN);
                const bool colorClearAllowed =
                    (dc.psProgram.present != 0u) && ((rtMask & 1u) != 0u) && rtColorFormatValid &&
                    (rt0Mask == 0xFu) && ((rtMask & ~1u) == 0u || (colorMask & 0xFFF0u) == 0u) && blendIdentity;
                const bool colorMaskGateOk = (rt0Mask == 0u) || colorClearAllowed;
                const bool depthClearAllowed = zEn && zWr && (zFn == 7u);

                if (floatOnly && haveClip && haveSu && haveVte && !alphaTestOn && !alphaToMaskOn &&
                    depthGateOk && colorMaskGateOk && (colorClearAllowed || depthClearAllowed)) {
                    const uint32_t vsN = dc.vsProgram.captured;
                    const uint32_t psN = (dc.psProgram.present != 0u) ? dc.psProgram.captured : 0u;
                    const uint32_t* const vsWords = dc.vsProgram.BodyData();
                    const uint32_t* const psWords = dc.psProgram.BodyData();
                    uint64_t clrKey = HashBlock8(0xcbf29ce484222325ull ^ dc.psProgram.present,
                                                 reinterpret_cast<const uint8_t*>(vsWords), vsN * 4u);
                    if (psN > 0u) {
                        clrKey = HashBlock8(clrKey, reinterpret_cast<const uint8_t*>(psWords), psN * 4u);
                    }
                    std::shared_ptr<const ClearShaderCacheEnt> plan;
                    {
                        std::shared_lock<std::shared_mutex> clk(s_clearPlanMutex);
                        auto it = s_clearPlanCache.find(clrKey);
                        if (it != s_clearPlanCache.end() &&
                            it->second->psPresent == dc.psProgram.present &&
                            it->second->vsW.size() == vsN && it->second->psW.size() == psN &&
                            std::memcmp(it->second->vsW.data(), vsWords, vsN * 4u) == 0 &&
                            (psN == 0u || std::memcmp(it->second->psW.data(), psWords, psN * 4u) == 0)) {
                            plan = it->second;
                        }
                    }
                    if (!plan) {
                        static thread_local std::vector<uint8_t> cVsCode, cPsCode, cVsEnv, cPsEnv;
                        const char* dummySrc = nullptr;
                        const size_t vsBytes = ResolveStageCode(dc.vsProgram, cVsCode, dummySrc);
                        const size_t psBytes = (dc.psProgram.present != 0u)
                                                   ? ResolveStageCode(dc.psProgram, cPsCode, dummySrc)
                                                   : 0u;
                        auto ent = std::make_shared<ClearShaderCacheEnt>();
                        ent->psPresent = dc.psProgram.present;
                        ent->vsW.assign(vsWords, vsWords + vsN);
                        if (psN > 0u) ent->psW.assign(psWords, psWords + psN);
                        mcla::renderer::ShaderProgram vsP, psP;
                        if (vsBytes > 0u && BuildProgramEnvelope(cVsCode.data(), cVsCode.size(), true, cVsEnv) &&
                            mcla::renderer::ParseShaderProgram(cVsEnv.data(), cVsEnv.size(), vsP)) {
                            bool psOk = (dc.psProgram.present == 0u);
                            if (!psOk && psBytes > 0u &&
                                BuildProgramEnvelope(cPsCode.data(), cPsCode.size(), false, cPsEnv) &&
                                mcla::renderer::ParseShaderProgram(cPsEnv.data(), cPsEnv.size(), psP)) {
                                psOk = true;
                            }
                            if (psOk) {
                                ent->vsHash = mcla::renderer::HashShaderBytecode(cVsEnv);
                                ent->psHash = (dc.psProgram.present != 0u)
                                                  ? mcla::renderer::HashShaderBytecode(cPsEnv)
                                                  : 0ull;
                                ent->cls = mcla::renderer::ClassifyClearRectShaders(
                                    vsP, (dc.psProgram.present != 0u) ? &psP : nullptr,
                                    cVsEnv.data(), cVsEnv.size(),
                                    (dc.psProgram.present != 0u) ? cPsEnv.data() : nullptr,
                                    (dc.psProgram.present != 0u) ? cPsEnv.size() : 0u);
                                ent->vsRefs = mcla::renderer::ReferencedVertexInputs(vsP);
                            }
                        }
                        {
                            std::unique_lock<std::shared_mutex> clk(s_clearPlanMutex);
                            if (s_clearPlanCache.size() >= 4096) s_clearPlanCache.clear();
                            s_clearPlanCache[clrKey] = ent;
                        }
                        plan = std::move(ent);
                    }

                    uint32_t posOffB = 0u, posDxgi = 0u;
                    const uint32_t posComps = (plan && plan->cls.eligible &&
                                               FindClearAttrOffsetBytes(plan->vsRefs, dc, plan->cls.vs.posUsage,
                                                                        plan->cls.vs.posUsageIndex, posOffB, posDxgi))
                                                  ? DxgiFloatCompCount(posDxgi)
                                                  : 0u;
                    if (plan && plan->cls.eligible && posComps >= 2u &&
                        posOffB + posComps * 4u <= dc.vbStride) {
                        const uint32_t rectCount = dc.numIndices / 3u;
                        const bool wantColorClear = colorClearAllowed && plan->cls.ps.writesColor0;
                        const bool wantDepthClear = depthClearAllowed &&
                            (!plan->cls.ps.psPresent || !plan->cls.ps.writesDepth ||
                             plan->cls.ps.oDepth.source != mcla::renderer::ClearChannelSource::Invalid);
                        if (wantColorClear || wantDepthClear) {
                            ensureConstBanks();
                            const uint8_t* constVsBytes = prep.ConstVsBytes();
                            const uint8_t* constPsBytes = prep.ConstPsBytes();
                            bool paramsOk = true;
                            float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                            if (wantColorClear) {
                                for (uint32_t ci = 0u; ci < 4u; ++ci) {
                                    if (!EvalClearChannel(plan->cls.ps.oC0[ci], constVsBytes, constPsBytes,
                                                          vb.data(), static_cast<uint32_t>(vb.size()), dc.vbStride,
                                                          dc.numIndices, plan->vsRefs, dc, clearColor[ci])) {
                                        paramsOk = false;
                                        break;
                                    }
                                }
                            }
                            float psFixedDepth = 0.0f;
                            if (paramsOk && wantDepthClear && plan->cls.ps.psPresent && plan->cls.ps.writesDepth) {
                                if (!EvalClearChannel(plan->cls.ps.oDepth, constVsBytes, constPsBytes,
                                                      vb.data(), static_cast<uint32_t>(vb.size()), dc.vbStride,
                                                      dc.numIndices, plan->vsRefs, dc, psFixedDepth)) {
                                    paramsOk = false;
                                }
                            }

                            auto evalAxis = [&](const mcla::renderer::ClearPosAxisPlan& ax, const float vertPos[4],
                                                float& outVal) -> bool {
                                if (!ax.valid) return false;
                                float base = ax.fromVertexPos ? ((ax.vertComp < 4u) ? vertPos[ax.vertComp] : 0.0f) : 0.0f;
                                float sc = (ax.scaleConstReg >= 0)
                                               ? ReadBeFloatConst(constVsBytes, static_cast<uint32_t>(ax.scaleConstReg), ax.scaleConstComp)
                                               : 1.0f;
                                sc *= ax.inlineScale;
                                float off = (ax.offsetConstReg >= 0)
                                                ? ReadBeFloatConst(constVsBytes, static_cast<uint32_t>(ax.offsetConstReg), ax.offsetConstComp)
                                                : 0.0f;
                                off += ax.inlineOffset;
                                outVal = base * sc + off;
                                return std::isfinite(outVal);
                            };

                            uint64_t dummyRt = 0, dummyDs = 0;
                            uint32_t guestH = 0;
                            backend_.ComputeGuestPassKeys(desc, dummyRt, dummyDs, guestH);
                            const uint32_t rawGuestW = dc.rtSurfaceInfo & 0x3FFFu;
                            const uint32_t guestW = (rawGuestW > 0u) ? rawGuestW : backend_.GetWidth();
                            if (guestH == 0u) guestH = backend_.GetHeight();

                            const uint32_t vte = rs.regs[CpSnapshotReg::kCpSnapPaClVteCntl];
                            const uint32_t clipCntl = rs.regs[CpSnapshotReg::kCpSnapPaClipCntl];
                            const bool clipDisable = (clipCntl & (1u << 16)) != 0u;
                            const bool directPxSpace = clipDisable && ((vte & 0xFu) == 0u);

                            D3D12_RECT candRects[8] = {};
                            uint32_t candCount = 0u;
                            float hostDepth = 0.0f;
                            bool depthSet = false;

                            for (uint32_t q = 0u; paramsOk && q < rectCount; ++q) {
                                float px[3] = {}, py[3] = {}, pz[3] = {}, pw[3] = {};
                                for (uint32_t vi = 0u; vi < 3u; ++vi) {
                                    const uint8_t* vp = vb.data() + static_cast<size_t>(q * 3u + vi) * dc.vbStride + posOffB;
                                    std::memcpy(&px[vi], vp + 0u, 4u);
                                    std::memcpy(&py[vi], vp + 4u, 4u);
                                    pz[vi] = (posComps >= 3u) ? ([&] { float f = 0.0f; std::memcpy(&f, vp + 8u, 4u); return f; }()) : 0.0f;
                                    pw[vi] = (posComps >= 4u) ? ([&] { float f = 1.0f; std::memcpy(&f, vp + 12u, 4u); return f; }()) : 1.0f;
                                    if (!std::isfinite(px[vi] + py[vi] + pz[vi] + pw[vi])) { paramsOk = false; break; }
                                }
                                if (!paramsOk) break;
                                if (std::fabs(pz[0] - pz[1]) > 1e-5f || std::fabs(pz[0] - pz[2]) > 1e-5f ||
                                    std::fabs(pw[0] - pw[1]) > 1e-5f || std::fabs(pw[0] - pw[2]) > 1e-5f) {
                                    paramsOk = false;
                                    break;
                                }
                                const float xMin = std::min({px[0], px[1], px[2]});
                                const float xMax = std::max({px[0], px[1], px[2]});
                                const float yMin = std::min({py[0], py[1], py[2]});
                                const float yMax = std::max({py[0], py[1], py[2]});
                                const float spanX = xMax - xMin;
                                const float spanY = yMax - yMin;
                                if (!(spanX > 1e-5f && spanY > 1e-5f)) { paramsOk = false; break; }
                                const float tolX = std::max(1e-4f, spanX * 1e-4f);
                                const float tolY = std::max(1e-4f, spanY * 1e-4f);
                                bool rightTriOk = true;
                                for (uint32_t vi = 0u; vi < 3u; ++vi) {
                                    const bool eqX = (std::fabs(px[vi] - xMin) <= tolX) || (std::fabs(px[vi] - xMax) <= tolX);
                                    const bool eqY = (std::fabs(py[vi] - yMin) <= tolY) || (std::fabs(py[vi] - yMax) <= tolY);
                                    if (!eqX || !eqY) { rightTriOk = false; break; }
                                }
                                if (!rightTriOk) { paramsOk = false; break; }

                                const float vLo[4] = {xMin, yMin, pz[0], pw[0]};
                                const float vHi[4] = {xMax, yMax, pz[0], pw[0]};
                                float oLo[4] = {}, oHi[4] = {};
                                for (uint32_t c = 0u; c < 4u; ++c) {
                                    if (!evalAxis(plan->cls.vs.oPos[c], vLo, oLo[c]) ||
                                        !evalAxis(plan->cls.vs.oPos[c], vHi, oHi[c])) {
                                        paramsOk = false;
                                        break;
                                    }
                                }
                                if (!paramsOk || std::fabs(oLo[3]) < 1e-6f || std::fabs(oLo[3] - oHi[3]) > 1e-5f) {
                                    paramsOk = false;
                                    break;
                                }
                                const float ndcX0 = oLo[0] / oLo[3], ndcX1 = oHi[0] / oHi[3];
                                const float ndcY0 = oLo[1] / oLo[3], ndcY1 = oHi[1] / oHi[3];
                                const float ndcZ = oLo[2] / oLo[3];

                                float sx0 = 0.0f, sx1 = 0.0f, sy0 = 0.0f, sy1 = 0.0f;
                                if (desc.guestVpValid) {
                                    sx0 = vpXo + ndcX0 * vpXs;
                                    sx1 = vpXo + ndcX1 * vpXs;
                                    sy0 = vpYo + ndcY0 * vpYs;
                                    sy1 = vpYo + ndcY1 * vpYs;
                                } else if (directPxSpace) {
                                    sx0 = ndcX0; sx1 = ndcX1;
                                    sy0 = ndcY0; sy1 = ndcY1;
                                } else {
                                    sx0 = (ndcX0 * 0.5f + 0.5f) * static_cast<float>(guestW);
                                    sx1 = (ndcX1 * 0.5f + 0.5f) * static_cast<float>(guestW);
                                    sy0 = (0.5f - ndcY0 * 0.5f) * static_cast<float>(guestH);
                                    sy1 = (0.5f - ndcY1 * 0.5f) * static_cast<float>(guestH);
                                }
                                const float fxMin = std::min(sx0, sx1), fxMax = std::max(sx0, sx1);
                                const float fyMin = std::min(sy0, sy1), fyMax = std::max(sy0, sy1);
                                const LONG ix0 = static_cast<LONG>(std::lround(fxMin));
                                const LONG ix1 = static_cast<LONG>(std::lround(fxMax));
                                const LONG iy0 = static_cast<LONG>(std::lround(fyMin));
                                const LONG iy1 = static_cast<LONG>(std::lround(fyMax));
                                if (std::fabs(fxMin - float(ix0)) > 1e-2f || std::fabs(fxMax - float(ix1)) > 1e-2f ||
                                    std::fabs(fyMin - float(iy0)) > 1e-2f || std::fabs(fyMax - float(iy1)) > 1e-2f) {
                                    paramsOk = false;
                                    break;
                                }
                                LONG cl = std::max<LONG>(0, ix0);
                                LONG ct = std::max<LONG>(0, iy0);
                                LONG cr = std::min<LONG>(static_cast<LONG>(guestW), ix1);
                                LONG cb = std::min<LONG>(static_cast<LONG>(guestH), iy1);
                                if (desc.guestVpValid) {
                                    cl = std::max<LONG>(cl, static_cast<LONG>(std::floor(desc.guestVpX)));
                                    ct = std::max<LONG>(ct, static_cast<LONG>(std::floor(desc.guestVpY)));
                                    cr = std::min<LONG>(cr, static_cast<LONG>(std::ceil(desc.guestVpX + desc.guestVpW)));
                                    cb = std::min<LONG>(cb, static_cast<LONG>(std::ceil(desc.guestVpY + desc.guestVpH)));
                                }
                                if (desc.winScissorValid) {
                                    cl = std::max<LONG>(cl, static_cast<LONG>(desc.winScissorL));
                                    ct = std::max<LONG>(ct, static_cast<LONG>(desc.winScissorT));
                                    cr = std::min<LONG>(cr, static_cast<LONG>(desc.winScissorR));
                                    cb = std::min<LONG>(cb, static_cast<LONG>(desc.winScissorB));
                                }
                                if (cl < cr && ct < cb && candCount < 8u) {
                                    candRects[candCount++] = {cl, ct, cr, cb};
                                }
                                if (wantDepthClear) {
                                    const float zd = (plan->cls.ps.psPresent && plan->cls.ps.writesDepth)
                                                         ? psFixedDepth
                                                         : std::clamp(ndcZ, 0.0f, 1.0f);
                                    if (!depthSet) {
                                        hostDepth = zd;
                                        depthSet = true;
                                    } else if (std::fabs(zd - hostDepth) > 1e-5f) {
                                        paramsOk = false;
                                        break;
                                    }
                                }
                            }
                            if (paramsOk && candCount > 0u) {
                                if (g_p0BlackProbe && dc.primitiveTopology == 8u)
                                    g_p0BlackFolded.fetch_add(1, std::memory_order_relaxed);
                                prep.foldedClearRect = true;
                                prep.clearFlags = (wantColorClear ? 1u : 0u) | (wantDepthClear ? 2u : 0u);
                                std::memcpy(prep.clearColor, clearColor, sizeof(clearColor));
                                prep.clearDepth = DepthCompareMirrored() ? (1.0f - hostDepth) : hostDepth;
                                prep.clearRectCount = candCount;
                                for (uint32_t ci = 0u; ci < candCount; ++ci) prep.clearRects[ci] = candRects[ci];
                                prep.clearVsHash = plan->vsHash;
                                prep.clearPsHash = plan->psHash;
                                meta.vertexCount = vertexCount;
                                prep.valid = true;
                                break;
                            }
                        }
                    }
                }
            }

            bool rectCpuExpanded = false;
            bool quadCpuExpanded = false;
            if (!indexed && dc.primitiveTopology == 8u && dc.numIndices >= 3u &&
                (dc.numIndices % 3u) == 0u && dc.vbStride > 0u &&
                dc.vbStride % 4u == 0u) {
                bool floatOnly = true;
                for (uint32_t fe = 0u; fe < dc.vbElementCount &&
                                      fe < mcla::native::kCpVertexElementMax; ++fe) {
                    const uint32_t dx = dc.vbElements[fe].fmt.dxgi;
                    if (dx != 2u && dx != 6u && dx != 16u && dx != 41u &&
                        dx != 34u && dx != 10u) {
                        floatOnly = false;
                        break;
                    }
                }
                if (dc.vbElementCount == 0u) floatOnly = false;
                const uint32_t rectCount = dc.numIndices / 3u;
                const uint64_t expVerts64 = static_cast<uint64_t>(rectCount) * 4ull;
                if (floatOnly && expVerts64 <= 65535ull &&
                    (static_cast<uint64_t>(dc.idxOffset) + static_cast<uint64_t>(dc.numIndices)) *
                            dc.vbStride <=
                        vb.size()) {
                    const uint32_t expVerts = static_cast<uint32_t>(expVerts64);
                    const uint32_t expIdx = rectCount * 6u;
                    if (g_p0BlackProbe) {
                        g_p0BlackRectDirty.fetch_add(1, std::memory_order_relaxed);
                        if (immWhy0 > 0) {
                            g_p0BlackRectWhy.store(static_cast<uint32_t>(immWhy0), std::memory_order_relaxed);
                            g_p0BlackRectSeq.store(dc.cpSeq, std::memory_order_relaxed);
                        }
                    }
                    static thread_local std::vector<uint8_t> rectVbScratch;
                    const size_t needVb = static_cast<size_t>(expVerts) * dc.vbStride;
                    if (rectVbScratch.size() < needVb) rectVbScratch.resize(needVb);
                    prep.ib.resize(static_cast<size_t>(expIdx) * 2u);
                    uint16_t* rectIbOut = reinterpret_cast<uint16_t*>(prep.ib.data());
                    const uint32_t lanes = dc.vbStride / 4u;
                    static const bool s_rectTrace = []() {
                        const char* e = std::getenv("MCLA_P0_RECT_TRACE");
                        return e != nullptr && e[0] == '1';
                    }();
                    if (s_rectTrace && dc.numIndices >= 3u) {
                        uint32_t posOff = 0xFFFFFFFFu;
                        uint32_t declaredDst = 0xFFFFFFFFu;
                        for (uint32_t fe = 0u; fe < dc.vbElementCount && fe < mcla::native::kCpVertexElementMax; ++fe) {
                            if (dc.vbElements[fe].fmt.dxgi == DXGI_FORMAT_R32G32B32_FLOAT && dc.vbElements[fe].offsetBytes == 0) {
                                posOff = dc.vbElements[fe].offsetBytes;
                                declaredDst = fe;
                                break;
                            }
                        }
                        if (posOff == 0xFFFFFFFFu) posOff = 0u;
                        float pos[3][2] = {};
                        if (posOff + 8u <= dc.vbStride) {
                            for (uint32_t q = 0u; q < 3u; ++q) {
                                const uint8_t* vp = vb.data() +
                                    (static_cast<size_t>(dc.idxOffset) + static_cast<size_t>(q)) * dc.vbStride + posOff;
                                std::memcpy(&pos[q][0], vp, 4);
                                std::memcpy(&pos[q][1], vp + 4, 4);
                            }
                        }
                        const bool degen = (pos[1][0] - pos[0][0]) * (pos[2][1] - pos[0][1]) == (pos[2][0] - pos[0][0]) * (pos[1][1] - pos[0][1]);
                        const bool clipQuad = pos[0][0] >= -1.5f && pos[0][0] <= 1.5f && pos[1][0] >= -1.5f &&
                                              pos[1][0] <= 1.5f && pos[2][0] >= -1.5f && pos[2][0] <= 1.5f &&
                                              pos[0][1] >= -1.5f && pos[0][1] <= 1.5f && pos[1][1] >= -1.5f &&
                                              pos[1][1] <= 1.5f && pos[2][1] >= -1.5f && pos[2][1] <= 1.5f;
                        static StatCtr<uint32_t> s_rectTraceAll{0};
                        static StatCtr<uint32_t> s_rectTraceDegen{0};
                        static StatCtr<uint32_t> s_rectTraceClip{0};
                        uint32_t tintDword = 0xFFFFFFFFu;
                        if (dc.vbStride >= 28u) {
                            std::memcpy(&tintDword, vb.data() + static_cast<size_t>(dc.idxOffset) * dc.vbStride + 24u, 4);
                        }
                        const bool tintBad = (tintDword != 0xFFFFFFFFu);
                        const uint32_t tot = s_rectTraceAll.fetch_add(1) + 1;
                        const uint32_t dg = degen ? (s_rectTraceDegen.fetch_add(1) + 1) : 0u;
                        const uint32_t cq = clipQuad ? (s_rectTraceClip.fetch_add(1) + 1) : 0u;
                        if ((clipQuad && (tintBad || cq <= 8u)) || (degen && (dg <= 32u || dg % 256u == 0u)) ||
                            (!degen && !clipQuad && (tot <= 8u || tot % 4096u == 0u))) {
                            std::string dwords;
                            for (uint32_t dw = 0u; dw < 9u && dw * 4u + 4u <= dc.vbStride; ++dw) {
                                uint32_t w = 0u;
                                std::memcpy(&w, vb.data() + static_cast<size_t>(dc.idxOffset) * dc.vbStride + dw * 4u, 4);
                                dwords += fmt::format(" {:08X}", w);
                            }
                            MCLA_LOG_WARN("P0-RECT-TRACE #{} degen#{} clip#{} degen={} tint={:08X} seq={} vb={:08X} size={} stride={} idxOff={} "
                                          "posOff={} posElem={} snap={} snapOff={} n={} p0=({},{}) p1=({},{}) p2=({},{}) v0dwords:{}",
                                          tot, dg, cq, degen ? 1 : 0, tintDword, dc.cpSeq, dc.vbBase, dc.vbSize, dc.vbStride, dc.idxOffset,
                                          posOff, declaredDst, dc.rectVertexByteCount, dc.rectVertexByteOffset,
                                          dc.numIndices, pos[0][0], pos[0][1], pos[1][0],
                                          pos[1][1], pos[2][0], pos[2][1], dwords);
                        }
                    }
                    {
                        static StatCtr<uint32_t> s_rl{0};
                        if (s_rl.fetch_add(1) < 12u) {
                            std::string es;
                            for (uint32_t fe = 0u; fe < dc.vbElementCount && fe < 8u; ++fe)
                                es += fmt::format(" [slot={} off={} dxgi={} dstReg={} end={}]", dc.vbElements[fe].slotIndex,
                                                  dc.vbElements[fe].offsetBytes, dc.vbElements[fe].fmt.dxgi, dc.vbElements[fe].dstReg,
                                                  dc.vbElements[fe].endianness);
                            std::string vs0;
                            for (uint32_t l = 0u; l < lanes && l < 12u; ++l) {
                                float f; std::memcpy(&f, vb.data() + l * 4u, 4);
                                vs0 += fmt::format(" {}", f);
                            }
                            MCLA_LOG_WARN("TEMP-RECT-LAYOUT n={} stride={} elems={}{} v0:{}", rectCount, dc.vbStride, dc.vbElementCount, es, vs0);
                        }
                    }
                    for (uint32_t q = 0u; q < rectCount; ++q) {
                        const uint8_t* v0 = vb.data() +
                            (static_cast<size_t>(dc.idxOffset) + static_cast<size_t>(q * 3u)) * dc.vbStride;
                        const uint8_t* v1 = v0 + dc.vbStride;
                        const uint8_t* v2 = v0 + 2u * dc.vbStride;
                        uint8_t* out0 = rectVbScratch.data() +
                            static_cast<size_t>(q * 4u) * dc.vbStride;
                        uint8_t* out1 = out0 + dc.vbStride;
                        uint8_t* out2 = out0 + 2u * dc.vbStride;
                        uint8_t* out3 = out0 + 3u * dc.vbStride;
                        std::memcpy(out0, v0, dc.vbStride);
                        std::memcpy(out1, v1, dc.vbStride);
                        std::memcpy(out2, v2, dc.vbStride);

                        auto lane = [&](const uint8_t* v, uint32_t l) {
                            float f = 0.0f;
                            std::memcpy(&f, v + static_cast<size_t>(l) * 4u, 4);
                            return f;
                        };
                        const uint8_t* vv[3] = {v0, v1, v2};
                        uint32_t piv = 0u;
                        float bestDot = 3.4e38f;
                        for (uint32_t pi = 0u; pi < 3u; ++pi) {
                            const uint8_t* pp = vv[pi];
                            const uint8_t* pa = vv[(pi + 1u) % 3u];
                            const uint8_t* pb = vv[(pi + 2u) % 3u];
                            const float d = std::fabs((lane(pa, 0) - lane(pp, 0)) * (lane(pb, 0) - lane(pp, 0)) +
                                                      (lane(pa, 1) - lane(pp, 1)) * (lane(pb, 1) - lane(pp, 1)));
                            if (d < bestDot) { bestDot = d; piv = pi; }
                        }
                        for (uint32_t l = 0u; l < lanes; ++l) {
                            const float f3 = lane(vv[(piv + 1u) % 3u], l) + lane(vv[(piv + 2u) % 3u], l) - lane(vv[piv], l);
                            std::memcpy(out3 + static_cast<size_t>(l) * 4u, &f3, 4);
                        }
                        const uint32_t ia = (piv + 1u) % 3u, ib = (piv + 2u) % 3u;
                        const float cr1 = (lane(v1, 0) - lane(v0, 0)) * (lane(v2, 1) - lane(v0, 1)) -
                                          (lane(v1, 1) - lane(v0, 1)) * (lane(v2, 0) - lane(v0, 0));
                        const float cr2 = (lane(vv[ib], 0) - lane(vv[ia], 0)) * (lane(out3, 1) - lane(vv[ia], 1)) -
                                          (lane(vv[ib], 1) - lane(vv[ia], 1)) * (lane(out3, 0) - lane(vv[ia], 0));
                        const bool flip2 = (cr1 < 0.0f) != (cr2 < 0.0f);
                        const uint16_t b = static_cast<uint16_t>(q * 4u);
                        rectIbOut[q * 6u + 0u] = static_cast<uint16_t>(b + 0u);
                        rectIbOut[q * 6u + 1u] = static_cast<uint16_t>(b + 1u);
                        rectIbOut[q * 6u + 2u] = static_cast<uint16_t>(b + 2u);
                        rectIbOut[q * 6u + 3u] = static_cast<uint16_t>(b + (flip2 ? ib : ia));
                        rectIbOut[q * 6u + 4u] = static_cast<uint16_t>(b + (flip2 ? ia : ib));
                        rectIbOut[q * 6u + 5u] = static_cast<uint16_t>(b + 3u);
                    }
                    vb.assign(rectVbScratch.data(), rectVbScratch.data() + needVb);
                    desc.vertexBytes = vb.data();
                    desc.vbDedupeKey = 0;
                    desc.vertexBytesSize = static_cast<uint32_t>(needVb);
                    desc.vertexCount = expVerts;
                    desc.indexed = true;
                    desc.baseVertexLocation = 0;
                    desc.indexBytes = prep.ib.data();
                    desc.indexBytesSize = expIdx * 2u;
                    desc.indexFormat = DXGI_FORMAT_R16_UINT;
                    desc.indexCount = expIdx;
                    rectCpuExpanded = true;
                    s_rectListExpanded.fetch_add(1, std::memory_order_relaxed);
                }
            }

            if (indexed && dc.primitiveTopology == 13u && tc.count >= 4u) {

                if (tc.maxIndex >= vertexCount) {
                    refuse("ib-maxindex", s_cpRefuseIbMaxIndex,
                           "- indexed-quad: maxIndex >= vertexCount, index would "
                             "read past the vertex buffer. NOT drawn.");
                    break;
                }
                const uint32_t quadCount = tc.count / 4u;
                const uint32_t remainder = tc.count % 4u;
                if (remainder != 0u) {

                    const uint32_t rk =
                        s_cpRefusePrimQuadRemainder.fetch_add(1, std::memory_order_relaxed) + 1u;
                    if (rk <= 8u || (rk % 200u) == 0u) {
                        MCLA_LOG_ERROR("TEMP-DRAW-REFUSE #{} what={} draw={} prim={} ib={:08X}+{}B "
                                       "numIdx={} vb={:08X}+{}B stride={} {}",
                                       rk, "prim-quad-remainder", n, dc.primitiveTopology, dc.ibBase, dc.ibSize, tc.count,
                                       dc.vbBase, dc.vbSize, dc.vbStride,
                                       "- indexed-quad remainder: count % 4 != 0; floor(count/4)"
                                       " quads expanded, remainder indices not drawn.");
                        MCLA_LOG_WARN("DRAW-CP-REFUSE #{} what={} draw={} ib={:08X}+{}B "
                                      "numIdx={} vb={:08X}+{}B stride={} {}",
                                      rk, "prim-quad-remainder", n, dc.ibBase, dc.ibSize, tc.count,
                                      dc.vbBase, dc.vbSize, dc.vbStride,
                                      "- indexed-quad remainder: count % 4 != 0; floor(count/4)"
                                      " quads expanded, remainder indices not drawn.");
                    }
                }
                const uint32_t expIdx = quadCount * 6u;

                const bool needWide = tc.isWide || (vertexCount > 65535u) || (tc.maxIndex > 65535u);
                if (needWide) {
                    prep.ib.resize(static_cast<size_t>(expIdx) * 4u);
                    uint32_t* wideOut = reinterpret_cast<uint32_t*>(prep.ib.data());
                    for (uint32_t q = 0u; q < quadCount; ++q) {
                        uint32_t i0, i1, i2, i3;
                        if (tc.isWide) {
                            i0 = tc.wide[q * 4u + 0u];
                            i1 = tc.wide[q * 4u + 1u];
                            i2 = tc.wide[q * 4u + 2u];
                            i3 = tc.wide[q * 4u + 3u];
                        } else {
                            i0 = tc.narrow[q * 4u + 0u];
                            i1 = tc.narrow[q * 4u + 1u];
                            i2 = tc.narrow[q * 4u + 2u];
                            i3 = tc.narrow[q * 4u + 3u];
                        }
                        wideOut[q * 6u + 0u] = i0;
                        wideOut[q * 6u + 1u] = i1;
                        wideOut[q * 6u + 2u] = i2;
                        wideOut[q * 6u + 3u] = i0;
                        wideOut[q * 6u + 4u] = i2;
                        wideOut[q * 6u + 5u] = i3;
                    }
                    desc.indexBytes = prep.ib.data();
                    desc.indexBytesSize = expIdx * 4u;
                    desc.indexFormat = DXGI_FORMAT_R32_UINT;
                } else {
                    prep.ib.resize(static_cast<size_t>(expIdx) * 2u);
                    uint16_t* narrowOut = reinterpret_cast<uint16_t*>(prep.ib.data());
                    for (uint32_t q = 0u; q < quadCount; ++q) {
                        const uint16_t i0 = tc.narrow[q * 4u + 0u];
                        const uint16_t i1 = tc.narrow[q * 4u + 1u];
                        const uint16_t i2 = tc.narrow[q * 4u + 2u];
                        const uint16_t i3 = tc.narrow[q * 4u + 3u];
                        narrowOut[q * 6u + 0u] = i0;
                        narrowOut[q * 6u + 1u] = i1;
                        narrowOut[q * 6u + 2u] = i2;
                        narrowOut[q * 6u + 3u] = i0;
                        narrowOut[q * 6u + 4u] = i2;
                        narrowOut[q * 6u + 5u] = i3;
                    }
                    desc.indexBytes = prep.ib.data();
                    desc.indexBytesSize = expIdx * 2u;
                    desc.indexFormat = DXGI_FORMAT_R16_UINT;
                }
                desc.indexCount = expIdx;
                quadCpuExpanded = true;
            }
            if (indexed && dc.primitiveTopology == 6u && tc.count >= 3u) {

                static thread_local std::vector<uint32_t> stripIb;
                stripIb.clear();
                const uint32_t reset = tc.isWide ? 0xFFFFFFFFu : 0xFFFFu;
                uint32_t a = 0, b = 0, sN = 0;
                for (uint32_t i = 0; i < tc.count; ++i) {
                    const uint32_t v = tc.isWide ? tc.wide[i] : tc.narrow[i];
                    if (v == reset) { sN = 0; continue; }
                    if (sN >= 2) {
                        if (sN & 1u) { stripIb.push_back(b); stripIb.push_back(a); }
                        else         { stripIb.push_back(a); stripIb.push_back(b); }
                        stripIb.push_back(v);
                    }
                    a = b; b = v; ++sN;
                }
                const uint32_t stripBytes = static_cast<uint32_t>(stripIb.size() * 4u);
                prep.ib.resize(stripBytes);
                if (stripBytes > 0u) std::memcpy(prep.ib.data(), stripIb.data(), stripBytes);
                desc.indexBytes = prep.ib.empty() ? nullptr : prep.ib.data();
                desc.indexBytesSize = stripBytes;
                desc.indexFormat = DXGI_FORMAT_R32_UINT;
                desc.indexCount = static_cast<uint32_t>(stripIb.size());
                quadCpuExpanded = true;
            }
            if (!indexed && dc.primitiveTopology == 13u && dc.numIndices >= 4u &&
                (dc.numIndices % 4u) == 0u && dc.vbStride > 0u) {

                const uint32_t quadCount = dc.numIndices / 4u;
                const uint32_t expIdx = quadCount * 6u;

                const uint32_t baseIdx = rawVbDraw ? dc.idxOffset : 0u;
                const uint64_t maxIdx = static_cast<uint64_t>(baseIdx) +
                                        static_cast<uint64_t>(dc.numIndices) - 1ull;
                if (maxIdx > 65535ull) {
                    prep.ib.resize(static_cast<size_t>(expIdx) * 4u);
                    uint32_t* autoOut = reinterpret_cast<uint32_t*>(prep.ib.data());
                    for (uint32_t q = 0u; q < quadCount; ++q) {
                        const uint32_t b = baseIdx + q * 4u;
                        autoOut[q * 6u + 0u] = b + 0u;
                        autoOut[q * 6u + 1u] = b + 1u;
                        autoOut[q * 6u + 2u] = b + 2u;
                        autoOut[q * 6u + 3u] = b + 0u;
                        autoOut[q * 6u + 4u] = b + 2u;
                        autoOut[q * 6u + 5u] = b + 3u;
                    }
                    desc.indexBytesSize = expIdx * 4u;
                    desc.indexFormat = DXGI_FORMAT_R32_UINT;
                } else {
                    prep.ib.resize(static_cast<size_t>(expIdx) * 2u);
                    uint16_t* autoOut = reinterpret_cast<uint16_t*>(prep.ib.data());
                    for (uint32_t q = 0u; q < quadCount; ++q) {
                        const uint16_t b = static_cast<uint16_t>(baseIdx + q * 4u);
                        autoOut[q * 6u + 0u] = static_cast<uint16_t>(b + 0u);
                        autoOut[q * 6u + 1u] = static_cast<uint16_t>(b + 1u);
                        autoOut[q * 6u + 2u] = static_cast<uint16_t>(b + 2u);
                        autoOut[q * 6u + 3u] = static_cast<uint16_t>(b + 0u);
                        autoOut[q * 6u + 4u] = static_cast<uint16_t>(b + 2u);
                        autoOut[q * 6u + 5u] = static_cast<uint16_t>(b + 3u);
                    }
                    desc.indexBytesSize = expIdx * 2u;
                    desc.indexFormat = DXGI_FORMAT_R16_UINT;
                }
                if (rawVbDraw) {
                    desc.baseVertexLocation = 0;
                }
                desc.indexed = true;
                desc.indexBytes = prep.ib.data();
                desc.indexCount = expIdx;
                quadCpuExpanded = true;
            }

            ensureConstBanks();

            if (!guestTextures.empty()) {
                for (auto& texture : guestTextures) texture.drawOrder = cmd.commandOrder;
                desc.guestTextures = guestTextures.data();
                desc.guestTextureCount = static_cast<uint32_t>(guestTextures.size());
                if (s_guestSamplers) {
                    desc.hasGuestSamplerTable = true;
                    desc.guestSamplerMask = guestSamplerMask;
                    std::memcpy(desc.guestSamplerTable, guestSamplerTab, sizeof(guestSamplerTab));
                    for (const auto& gt : guestTextures) {
                        if (gt.mipPayloads[0] != nullptr || gt.contentId != 0) {
                            desc.activeSamplerMask |= (1u << gt.descriptorIndex);
                        }
                    }
                } else {

                    mcla::native::GuestTextureDesc s0Desc{};
                    if (mcla::native::DecodeGuestTextureDescriptor(guestTextures[0].descriptorBytes, s0Desc) && s0Desc.valid) {
                        desc.guestSampler = mcla::native::DecodeGuestSamplerState(s0Desc);
                        desc.hasGuestSampler = true;
                        static StatCtr<uint32_t> s_tfs{0};
                        const uint32_t tfn = s_tfs.fetch_add(1, std::memory_order_relaxed) + 1u;
                        if (tfn <= 8u || (tfn % 500u) == 0u)
                            MCLA_LOG_INFO("TFETCH-SAMPLER-WIRED #{} filter=0x{:X} addr={}/{}/{} aniso={} minLod={:.4g} maxLod={:.4g} mipBias={:.4g}",
                                          tfn, desc.guestSampler.filter, desc.guestSampler.addressU, desc.guestSampler.addressV,
                                          desc.guestSampler.addressW, desc.guestSampler.maxAnisotropy, desc.guestSampler.minLod,
                                          desc.guestSampler.maxLod, desc.guestSampler.mipLodBias);
                    }
                }
            }

            std::vector<D3D12_INPUT_ELEMENT_DESC>& inputLayout = prep.inputLayout;
            inputLayout.clear();

            static thread_local std::vector<mcla::renderer::VertexInputSemantic> pinnedLayout;
            pinnedLayout.clear();
            uint64_t inputDeclHash = 0;
            const char *layoutRefusal = "none";

            Microsoft::WRL::ComPtr<ID3D12PipelineState> pipePso;
            bool pipeHasGeomStage = false;
            const char *pipeStop = "none";
            uint32_t pipeVsCodeBytes = 0, pipePsCodeBytes = 0;
            uint32_t pipeVsElements = 0;
            uint32_t pipeVsInstructions = 0, pipeVsInterpolants = 0;
            uint64_t pipeVsHash = 0, pipePsHash = 0;
            bool pipeVsPrecompiledAvail = false, pipePsPrecompiledAvail = false;
            uint64_t pipeVsPrecompiledHash = 0, pipePsPrecompiledHash = 0;
            const char *pipeVsSrc = "absent", *pipePsSrc = "absent";
            static const std::string kEmptyHlsl;
            std::shared_ptr<const mcla::renderer::TranslatedShader> pipeVsHold;
            std::shared_ptr<const mcla::renderer::TranslatedShader> pipePsHold;
            std::shared_ptr<const std::string> pipeVsModHold;
            std::shared_ptr<const std::string> pipePsModHold;
            const std::string *pipeVsHlsl = &kEmptyHlsl;
            const std::string *pipePsHlsl = &kEmptyHlsl;
            uint64_t pipeVsHlslHash = 0, pipePsHlslHash = 0;
            std::string pipeTranslateError;

            static thread_local std::vector<uint8_t> vsCode, psCode, vsEnv, psEnv;
            const uint8_t* vsEnvPtr = nullptr; size_t vsEnvBytes = 0;
            const uint8_t* psEnvPtr = nullptr; size_t psEnvBytes = 0;
            static thread_local std::vector<uint8_t> tl_vsCodeDump;

            static thread_local uint32_t s_vpCacheGen = 0;
            const void* memoProgPtr = nullptr;
            const void* envMemoCurPtr = nullptr;
            uint32_t memoGen = 0;
            uint64_t memoVsEnvKeyHash = 0, memoPsEnvKeyHash = 0;
            bool memoVsValid = false, memoPsValid = false;
            vsCode.clear(); psCode.clear(); vsEnv.clear(); psEnv.clear();
            auto findInputSlot = [&](uint32_t fetchSlotIdx) -> UINT {
                if (streamCount <= 1u) return 0u;
                for (uint32_t s = 0u; s < streamCount; ++s) {
                    if (streams[s].slotIndex == fetchSlotIdx) return static_cast<UINT>(s);
                }
                return 0u;
            };

            const char *pipeTrStage = "none";

            uint32_t pipeColorFormatCode = 0xFFFFFFFFu;
            uint32_t pipeColorFormatDxgi = 0u;
            uint32_t pipeStencilRef = 0u;
            bool pipeStencilOn = false;

            uint32_t pipeRsPresent = 0u;
            {
                STALL_STAGE("layout");

                mcla::native::GrcFvfDesc liveDecl{};
                if (liveDecl.fvfMask != 0u && liveDecl.fvfSize != 0u) {
                    inputLayout = backend_.BuildInputLayoutFromGrcFvf(liveDecl);
                    if (inputLayout.empty()) {
                        layoutRefusal = "decl-refused";
                        s_layoutDeclRefused.fetch_add(1,
                                                      std::memory_order_relaxed);
                    } else {
                        inputDeclHash = mcla::native::HashGrcFvfDeclaration(
                            mcla::native::DecodeGrcFvf(liveDecl));
                        s_layoutBuilt.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    layoutRefusal = "no-decl-carried";
                    s_layoutNoDecl.fetch_add(1, std::memory_order_relaxed);

                    static const bool s_vpFast = [] { const char* e = std::getenv("MCLA_NO_LAYOUT_FASTHIT"); return !(e && e[0] == '1'); }();
                    if (s_vpFast) {
                        pipeVsCodeBytes = static_cast<uint32_t>(StageCodeBytes(dc.vsProgram, pipeVsSrc));
                        pipePsCodeBytes = static_cast<uint32_t>(StageCodeBytes(dc.psProgram, pipePsSrc));
                    } else {
                    pipeVsCodeBytes = static_cast<uint32_t>(
                        ResolveStageCode(dc.vsProgram, vsCode, pipeVsSrc));
                    pipePsCodeBytes = static_cast<uint32_t>(
                        ResolveStageCode(dc.psProgram, psCode, pipePsSrc));
                    }
                    if (pipeVsCodeBytes != 0u) {
                        s_pipeVsCode.fetch_add(1, std::memory_order_relaxed);

                        static const bool s_vsDump = [] {
                            const char* e = std::getenv("MCLA_TEMP_DUMP_VSALL");
                            return e && e[0] == '1';
                        }();
                        if (s_vsDump) {

                            const char* dumpSrc = "dump";
                            (void)ResolveStageCode(dc.vsProgram, tl_vsCodeDump, dumpSrc);
                        }
                    }
                    if (pipePsCodeBytes != 0u)
                        s_pipePsCode.fetch_add(1, std::memory_order_relaxed);

                    struct VpEnt { std::vector<uint8_t> vs, ps; uint32_t psPresent = 0; std::shared_ptr<const mcla::renderer::ShaderProgram> prog;
                                   std::vector<uint32_t> vsW, psW; std::vector<uint8_t> vsEnvC, psEnvC;
                                   std::vector<mcla::renderer::VertexInputRef> vsRefs;
                                   uint64_t vsRefsDeclHash = 0;

                                   const void* progPtr = nullptr;
                                   uint32_t gen = 0;
                                   uint64_t vsEnvKeyHash = 0, psEnvKeyHash = 0;
                                   bool envKeyValid = false; };
                    static thread_local std::unordered_map<uint64_t, VpEnt> s_vpCache;
                    uint64_t vpKey = 0;
                    std::shared_ptr<const mcla::renderer::ShaderProgram> vsHold;
                    const std::vector<mcla::renderer::VertexInputRef>* vsRefsPtr = nullptr;
                    uint64_t vsRefsDeclHash = 0;
                    const size_t vsN = pipeVsCodeBytes / 4u, psN = pipePsCodeBytes / 4u;
                    const uint32_t* const vsWords = dc.vsProgram.BodyData();
                    const uint32_t* const psWords = dc.psProgram.BodyData();
                    if (pipeVsCodeBytes != 0u) {
                        if (s_vpFast) {
                            vpKey = HashBlock8(HashBlock8(0xcbf29ce484222325ull ^ dc.psProgram.present,
                                reinterpret_cast<const uint8_t*>(vsWords), vsN * 4u),
                                reinterpret_cast<const uint8_t*>(psWords), psN * 4u);
                            const auto vit = s_vpCache.find(vpKey);
                            if (vit != s_vpCache.end() && vit->second.psPresent == dc.psProgram.present &&
                                vit->second.vsW.size() == vsN && vit->second.psW.size() == psN &&
                                std::memcmp(vit->second.vsW.data(), vsWords, vsN * 4u) == 0 &&
                                std::memcmp(vit->second.psW.data(), psWords, psN * 4u) == 0) {
                                vsHold = vit->second.prog;
                                vsEnvPtr = vit->second.vsEnvC.data();
                                vsEnvBytes = vit->second.vsEnvC.size();
                                psEnvPtr = vit->second.psEnvC.data();
                                psEnvBytes = vit->second.psEnvC.size();
                                vsRefsPtr = &vit->second.vsRefs;
                                vsRefsDeclHash = vit->second.vsRefsDeclHash;
                                if (s_envMemoOn && vit->second.envKeyValid) {
                                    envMemoCurPtr = vsHold.get();
                                    memoProgPtr = vit->second.progPtr;
                                    memoGen = vit->second.gen;
                                    memoVsEnvKeyHash = vit->second.vsEnvKeyHash;
                                    memoPsEnvKeyHash = vit->second.psEnvKeyHash;
                                    memoVsValid = true;
                                    memoPsValid = (psEnvBytes != 0u);
                                }
                            } else {
                                (void)ResolveStageCode(dc.vsProgram, vsCode, pipeVsSrc);
                                (void)ResolveStageCode(dc.psProgram, psCode, pipePsSrc);
                            }
                        } else {
                        vpKey = HashBlock8(HashBlock8(0xcbf29ce484222325ull ^ dc.psProgram.present, vsCode.data(), vsCode.size()), psCode.data(), psCode.size());
                        const auto vit = s_vpCache.find(vpKey);
                        if (vit != s_vpCache.end() && vit->second.psPresent == dc.psProgram.present && vit->second.vs == vsCode && vit->second.ps == psCode) {
                            vsHold = vit->second.prog;
                            vsRefsPtr = &vit->second.vsRefs;
                            vsRefsDeclHash = vit->second.vsRefsDeclHash;
                        }
                        }
                    }
                    if (vsHold || (pipeVsCodeBytes != 0u &&
                        BuildProgramEnvelope(vsCode.data(), vsCode.size(), true, vsEnv))) {
                        s_pipeEnvelopeBuilt.fetch_add(1, std::memory_order_relaxed);

                        if (vsHold || dc.psProgram.present == 0u ||
                            BuildProgramEnvelope(psCode.data(), psCode.size(), false, psEnv)) {
                            mcla::renderer::ShaderProgram vsProgOwn;
                            const bool vpOk = vsHold ? true
                                : mcla::renderer::ParseShaderProgram(vsEnv.data(), vsEnv.size(), vsProgOwn);
                            if (vpOk && !vsHold) {
                                if (s_vpCache.size() > 4096) { s_vpCache.clear(); ++s_vpCacheGen; }
                                VpEnt& ent = s_vpCache[vpKey];
                                ent.psPresent = dc.psProgram.present;
                                if (!s_vpFast) { ent.vs = vsCode; ent.ps = psCode; }
                                if (s_vpFast) {
                                    ent.vsW.assign(vsWords, vsWords + vsN);
                                    ent.psW.assign(psWords, psWords + psN);
                                    ent.vsEnvC = vsEnv; ent.psEnvC = psEnv;
                                }
                                ent.prog = std::make_shared<const mcla::renderer::ShaderProgram>(std::move(vsProgOwn));
                                vsHold = ent.prog;
                                ent.vsRefs = mcla::renderer::ReferencedVertexInputs(*ent.prog);
                                {
                                    static thread_local std::vector<uint8_t> tl_vfCodes;
                                    tl_vfCodes.clear();
                                    tl_vfCodes.reserve(ent.vsRefs.size() * 4u);
                                    for (const auto& r2 : ent.vsRefs) {
                                        const uint32_t be = r2.vertexFormat;
                                        tl_vfCodes.push_back(static_cast<uint8_t>(be >> 24));
                                        tl_vfCodes.push_back(static_cast<uint8_t>(be >> 16));
                                        tl_vfCodes.push_back(static_cast<uint8_t>(be >> 8));
                                        tl_vfCodes.push_back(static_cast<uint8_t>(be));
                                    }
                                    ent.vsRefsDeclHash = mcla::renderer::HashShaderBytecode(tl_vfCodes);
                                }
                                vsRefsPtr = &ent.vsRefs;
                                vsRefsDeclHash = ent.vsRefsDeclHash;
                                vsEnvPtr = vsEnv.data();
                                vsEnvBytes = vsEnv.size();
                                psEnvPtr = psEnv.data();
                                psEnvBytes = psEnv.size();
                                if (s_envMemoOn) {
                                    ent.progPtr = ent.prog.get();
                                    envMemoCurPtr = ent.prog.get();
                                    ent.gen = s_vpCacheGen;
                                    ent.vsEnvKeyHash = EnvelopeKeyHash(vsEnv, 0xcbf29ce484222325ULL);
                                    if (!psEnv.empty())
                                        ent.psEnvKeyHash = EnvelopeKeyHash(psEnv, 0xcbf29ce484222325ULL);
                                    ent.envKeyValid = true;
                                    memoProgPtr = ent.progPtr;
                                    memoGen = ent.gen;
                                    memoVsEnvKeyHash = ent.vsEnvKeyHash;
                                    memoPsEnvKeyHash = ent.psEnvKeyHash;
                                    memoVsValid = true;
                                    memoPsValid = !psEnv.empty();
                                }
                            }
                            if (vpOk) {
                                const mcla::renderer::ShaderProgram& vsProg = *vsHold;
                                s_pipeParsed.fetch_add(1, std::memory_order_relaxed);

                                pipeVsElements = static_cast<uint32_t>(vsProg.vertexElements.size());
                                pipeVsInstructions = static_cast<uint32_t>(vsProg.instructions.size());
                                pipeVsInterpolants = static_cast<uint32_t>(vsProg.interpolators.size());
                                if (pipeVsElements == 0u) {

                                    if (dc.vbElementCount > 0u &&
                                        dc.vbElementCount <=
                                            mcla::native::kCpVertexElementMax) {
                                      static const uint32_t kUsageByElement[] = {
                                          0u,
                                          3u,
                                          6u,
                                          5u,
                                          5u,
                                          10u,
                                          1u,
                                          2u,
                                      };
                                      for (uint32_t ae = 0u; ae < dc.vbElementCount;
                                           ++ae) {
                                        const auto& el = dc.vbElements[ae];
                                        if (el.fmt.known == 0u || el.fmt.dxgi == 0u)
                                          continue;

                                        uint32_t usageSeen[14] = {};
                                        for (uint32_t ae2 = 0u; ae2 < ae; ++ae2) {
                                          const auto& el2 = dc.vbElements[ae2];
                                          if (el2.fmt.known == 0u || el2.fmt.dxgi == 0u)
                                            continue;
                                          const uint32_t u2 =
                                              ae2 < 8u ? kUsageByElement[ae2] : 0u;
                                          if (u2 < 14u) ++usageSeen[u2];
                                        }
                                        uint32_t usage =
                                            ae < 8u ? kUsageByElement[ae] : 0u;
                                        if (usage >= 14u) usage = 0u;
                                        const uint32_t semanticIndex = usageSeen[usage];
                                        D3D12_INPUT_ELEMENT_DESC e = {};
                                        e.SemanticName =
                                            mcla::renderer::VertexUsageSemanticName(
                                                usage);
                                        e.SemanticIndex = semanticIndex;
                                        e.Format =
                                            static_cast<DXGI_FORMAT>(el.fmt.dxgi);
                                        e.InputSlot = findInputSlot(el.slotIndex);
                                        e.InputSlotClass =
                                            D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
                                        e.AlignedByteOffset = el.offsetBytes;
                                        inputLayout.push_back(e);
                                        mcla::renderer::VertexInputSemantic sem;
                                        sem.usage = usage;
                                        sem.usageIndex = semanticIndex;
                                        pinnedLayout.push_back(sem);
                                      }
                                    }
                                    if (inputLayout.empty()) {
                                      s_pipeLayoutNoVertexElements.fetch_add(
                                          1, std::memory_order_relaxed);
                                      layoutRefusal = "no-vertex-elements";
                                    } else {
                                      layoutRefusal = "none";
                                    }
                                } else {

                                    layoutRefusal = "none";

                                    static thread_local std::vector<mcla::renderer::VertexInputRef> tl_refsFallback;
                                    const auto& refs = vsRefsPtr
                                        ? *vsRefsPtr
                                        : (tl_refsFallback = mcla::renderer::ReferencedVertexInputs(vsProg));
                                    for (size_t ri = 0; ri < refs.size(); ++ri) {
                                        const auto& r = refs[ri];

                                        const uint32_t wantVf = r.vertexFormat & 0x3Fu;
                                        const mcla::native::CpVertexElement *matchedElem = nullptr;
                                        const uint32_t wantOffBytes = (r.offset >= 0) ? (static_cast<uint32_t>(r.offset) * 4u) : 0xFFFFFFFFu;
                                        for (uint32_t ae = 0u;
                                             ae < dc.vbElementCount &&
                                             ae < mcla::native::kCpVertexElementMax;
                                             ++ae) {
                                            const auto& el = dc.vbElements[ae];
                                            if ((el.fmt.xenos & 0x3Fu) == wantVf &&
                                                el.slotIndex == r.slotIndex &&
                                                (wantOffBytes == 0xFFFFFFFFu || el.offsetBytes == wantOffBytes)) {
                                                matchedElem = &el;
                                                break;
                                            }
                                        }
                                        if (matchedElem == nullptr) {
                                            for (uint32_t ae = 0u;
                                                 ae < dc.vbElementCount &&
                                                 ae < mcla::native::kCpVertexElementMax;
                                                 ++ae) {
                                                const auto& el = dc.vbElements[ae];
                                                if ((el.fmt.xenos & 0x3Fu) == wantVf &&
                                                    el.slotIndex == r.slotIndex) {
                                                    matchedElem = &el;
                                                    break;
                                                }
                                            }
                                        }
                                        if (matchedElem == nullptr && streamCount <= 1u) {
                                            for (uint32_t ae = 0u;
                                                 ae < dc.vbElementCount &&
                                                 ae < mcla::native::kCpVertexElementMax;
                                                 ++ae) {
                                                if ((dc.vbElements[ae].fmt.xenos & 0x3Fu) == wantVf) {
                                                    matchedElem = &dc.vbElements[ae];
                                                    break;
                                                }
                                            }
                                        }
                                        const mcla::native::CpVertexFormat *carried =
                                            matchedElem ? &matchedElem->fmt : nullptr;
                                        if (carried == nullptr) {
                                            layoutRefusal = "no-carried-element-for-fmt";
                                            inputLayout.clear();
                                            pinnedLayout.clear();
                                            break;
                                        }

                                        const bool haveFormat =
                                            (carried->known != 0u) &&
                                            (carried->dxgi != 0u);
                                        if (!haveFormat) {
                                            layoutRefusal = "no-format-for-element";
                                            inputLayout.clear();
                                            pinnedLayout.clear();
                                            break;
                                        }
                                        D3D12_INPUT_ELEMENT_DESC e = {};
                                        e.SemanticName =
                                            mcla::renderer::VertexUsageSemanticName(r.usage);
                                        e.SemanticIndex = r.usageIndex;
                                        e.Format =
                                            static_cast<DXGI_FORMAT>(carried->dxgi);
                                        e.InputSlot = findInputSlot(matchedElem ? matchedElem->slotIndex : r.slotIndex);
                                        e.InputSlotClass =
                                            D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

                                        e.AlignedByteOffset =
                                            (r.offset >= 0)
                                                ? (static_cast<UINT>(r.offset) * 4u)
                                                : D3D12_APPEND_ALIGNED_ELEMENT;
                                        inputLayout.push_back(e);
                                        mcla::renderer::VertexInputSemantic sem;
                                        sem.usage = r.usage;
                                        sem.usageIndex = r.usageIndex;
                                        pinnedLayout.push_back(sem);
                                    }
                                    if (!inputLayout.empty() &&
                                        std::strcmp(layoutRefusal, "none") == 0) {

                                        const uint32_t wantDesc =
                                            (dc.vbDescCount > 0u) ? dc.vbDescCount
                                                                   : inputLayout.size();
                                        uint32_t topBySlot[4] = {};
                                        for (const auto& e : inputLayout) {
                                            const uint32_t sl = (e.InputSlot < 4u) ? e.InputSlot : 0u;
                                            if (e.AlignedByteOffset !=
                                                D3D12_APPEND_ALIGNED_ELEMENT) {
                                                topBySlot[sl] = (e.AlignedByteOffset >
                                                       topBySlot[sl]) ? e.AlignedByteOffset + 1u
                                                            : topBySlot[sl] + 1u;
                                            }
                                        }
                                        bool strideExceeded = false;
                                        for (uint32_t s = 0u; s < streamCount; ++s) {
                                            if (topBySlot[s] > streams[s].vbStride) {
                                                strideExceeded = true;
                                                break;
                                            }
                                        }

                                        if (inputLayout.size() > wantDesc) {
                                            {
                                                static StatCtr<uint32_t> s_lm{0};
                                                const uint32_t lm = s_lm.fetch_add(1) + 1;
                                                                                                if (lm <= 12 || lm % 500 == 0)
                                                    MCLA_LOG_WARN("GNH-LAYOUT-MISMATCH #{} layout={} wantDesc={} vbElem={} full={} streams={} sel={} stride={}",
                                                                  lm, inputLayout.size(), wantDesc, dc.vbElementCount,
                                                                  dc.vbFullCount, dc.vbStreamCount, dc.sourceSelect, dc.vbStride);
                                            }
                                            layoutRefusal = "layout-element-count-mismatch";
                                            inputLayout.clear();
                                            pinnedLayout.clear();
                                        } else if (strideExceeded) {
                                            layoutRefusal = "layout-past-stride";
                                            inputLayout.clear();
                                            pinnedLayout.clear();
                                        } else {
                                            s_pipeLayoutFromVertexElements.fetch_add(
                                                1, std::memory_order_relaxed);

                                            if (vsRefsPtr) {
                                                inputDeclHash = vsRefsDeclHash;
                                            } else {
                                                static thread_local std::vector<uint8_t> vfCodes;
                                                vfCodes.clear();
                                                vfCodes.reserve(refs.size() * 4u);
                                                for (const auto& r2 : refs) {
                                                    const uint32_t be = r2.vertexFormat;
                                                    vfCodes.push_back(static_cast<uint8_t>(be >> 24));
                                                    vfCodes.push_back(static_cast<uint8_t>(be >> 16));
                                                    vfCodes.push_back(static_cast<uint8_t>(be >> 8));
                                                    vfCodes.push_back(static_cast<uint8_t>(be));
                                                }
                                                inputDeclHash = mcla::renderer::HashShaderBytecode(vfCodes);
                                            }
                                        }
                                    }
                                }
                            } else {
                                layoutRefusal = "vs-parse-refused";
                            }
                        }
                    }
                }

                uint64_t accountedRaw = 0;
                uint32_t countedElems = 0;
                for (uint32_t ae = 0u;
                     ae < dc.vbElementCount && ae < mcla::native::kCpVertexElementMax;
                     ++ae) {
                    accountedRaw += CpVfetchBytesForSwizzle(
                        dc.vbElements[ae].fmt.xenos,
                        dc.vbElements[ae].dstSwizzle);
                    ++countedElems;
                }
                if (countedElems == 0u) {

                    accountedRaw = dc.vbFormat.bytes;
                }
                const uint32_t accounted =
                    (accountedRaw > static_cast<uint64_t>(dc.vbStride))
                        ? dc.vbStride
                        : static_cast<uint32_t>(accountedRaw);
                const uint32_t lb =
                    s_layoutLogged.fetch_add(1, std::memory_order_relaxed) + 1u;
                if (lb <= 8u || (lb % 20000u) == 0u) {
                    MCLA_LOG_WARN(
                        "DRAW-CP-LAYOUT #{} draw={} elements={} declHash={:016X} "
                        "refusal={} | vf={} dxgi={} fmtB={} stride={} "
                        "bytesUnaccounted={} nDesc={} nFull={} "
                        "descriptorsNotCarried={} built={} noDecl={} "
                        "declRefused={}",
                        lb, n, inputLayout.size(), inputDeclHash,
                        layoutRefusal, dc.vbFormat.xenos, dc.vbFormat.dxgi,
                        dc.vbFormat.bytes, dc.vbStride,
                        dc.vbStride - accounted, dc.vbDescCount,
                        dc.vbFullCount,
                        (dc.vbDescCount > 1u) ? (dc.vbDescCount - 1u) : 0u,
                        s_layoutBuilt.load(std::memory_order_relaxed),
                        s_layoutNoDecl.load(std::memory_order_relaxed),
                        s_layoutDeclRefused.load(std::memory_order_relaxed));

                    for (size_t li = 0; li < inputLayout.size(); ++li) {
                        MCLA_LOG_WARN("DRAW-CP-LAYOUT-ELEM #{} draw={} elem={}/{} "
                                      "sem={}{} offB={} dxgi={}",
                                      lb, n, li, inputLayout.size(),
                                      inputLayout[li].SemanticName ? inputLayout[li].SemanticName : "?",
                                      inputLayout[li].SemanticIndex,
                                      inputLayout[li].AlignedByteOffset,
                                      static_cast<uint32_t>(inputLayout[li].Format));
                    }
                }
            }

            auto pipeRow = [&]() {
                const uint32_t pn =
                    s_pipeLogged.fetch_add(1, std::memory_order_relaxed) + 1u;
                if (pn > 8u && (pn % 20000u) != 0u) return;

                mcla_legals_probe(pipeVsHash, pipePsHash, pn);
                MCLA_LOG_WARN(
                    "DRAW-CP-PIPE #{} draw={} stop={} | vsSrc={} vsB={} psSrc={} "
                    "psB={} | envelope={} parsed={} vsElements={} vsInstrs={} "
                    "vsInterp={} | vsHlsl={} psHlsl={} vsHash={:016X} "
                    "psHash={:016X} | layout={} declHash={:016X} | "
                    "psoReq={} psoNull={} psoGeomStage={} || "
                    "vsCode={} psCode={} envBuilt={} parsed={} vsTr={} psTr={} "
                    "layFromVE={} layNoVE={} pso={} geom={}",
                    pn, n, pipeStop, pipeVsSrc, pipeVsCodeBytes, pipePsSrc,
                    pipePsCodeBytes,
                    s_pipeEnvelopeBuilt.load(std::memory_order_relaxed),
                    s_pipeParsed.load(std::memory_order_relaxed),
                    pipeVsElements, pipeVsInstructions, pipeVsInterpolants,
                    pipeVsHlsl->size(), pipePsHlsl->size(), pipeVsHash, pipePsHash,
                    inputLayout.size(), inputDeclHash,
                    s_pipePsoRequested.load(std::memory_order_relaxed),
                    s_pipePsoNull.load(std::memory_order_relaxed),
                    pipeHasGeomStage ? 1u : 0u,
                    s_pipeVsCode.load(std::memory_order_relaxed),
                    s_pipePsCode.load(std::memory_order_relaxed),
                    s_pipeEnvelopeBuilt.load(std::memory_order_relaxed),
                    s_pipeParsed.load(std::memory_order_relaxed),
                    s_pipeTranslatedVs.load(std::memory_order_relaxed),
                    s_pipeTranslatedPs.load(std::memory_order_relaxed),
                    s_pipeLayoutFromVertexElements.load(std::memory_order_relaxed),
                    s_pipeLayoutNoVertexElements.load(std::memory_order_relaxed),
                    s_pipePsoRequested.load(std::memory_order_relaxed),
                    s_pipePsoCarriesGeomStage.load(std::memory_order_relaxed));

                if (!pipeTranslateError.empty()) {
                    MCLA_LOG_WARN(
                        "DRAW-CP-PIPE-ERR #{} draw={} stop={} stage={} err={}",
                        pn, n, pipeStop, pipeTrStage, pipeTranslateError);
                }
            };

            {
                s_deriveAttempted.fetch_add(1, std::memory_order_relaxed);
                mcla::renderer::PipelineStateInputs psi;
                const auto& rs = dc.rasterState;
                psi.paClipCntl = rs.regs[CpSnapshotReg::kCpSnapPaClipCntl];
                psi.paSuScModeCntl =
                    rs.regs[CpSnapshotReg::kCpSnapPaSuScModeCntl];
                psi.paClVteCntl = rs.regs[CpSnapshotReg::kCpSnapPaClVteCntl];
                psi.viewportYFlipped = vpYFlipped;

                psi.primType = static_cast<uint8_t>(
                    rectCpuExpanded ? 0x04u : dc.primitiveTopology);

                psi.haveRegisters = (rs.presentMask &
                                     (mcla::renderer::kGuestRegPaClipCntl |
                                      mcla::renderer::kGuestRegPaSuScModeCntl |
                                      mcla::renderer::kGuestRegPaClVteCntl)) ==
                                    (mcla::renderer::kGuestRegPaClipCntl |
                                     mcla::renderer::kGuestRegPaSuScModeCntl |
                                     mcla::renderer::kGuestRegPaClVteCntl);

                psi.registersPresent =
                    ((rs.presentMask &
                      (1u << CpSnapshotReg::kCpSnapPaClipCntl))
                         ? mcla::renderer::kGuestRegPaClipCntl
                         : mcla::renderer::kGuestRegNone) |
                    ((rs.presentMask &
                      (1u << CpSnapshotReg::kCpSnapPaSuScModeCntl))
                         ? mcla::renderer::kGuestRegPaSuScModeCntl
                         : mcla::renderer::kGuestRegNone) |
                    ((rs.presentMask &
                      (1u << CpSnapshotReg::kCpSnapPaClVteCntl))
                         ? mcla::renderer::kGuestRegPaClVteCntl
                         : mcla::renderer::kGuestRegNone) |
                    ((rs.presentMask & ((1u << CpSnapshotReg::kCpSnapPolyOffFrontScale) |
                                        (1u << CpSnapshotReg::kCpSnapPolyOffFrontOffset)))
                         ? mcla::renderer::kGuestRegPolyOffsetFront
                         : mcla::renderer::kGuestRegNone) |
                    ((rs.presentMask & ((1u << CpSnapshotReg::kCpSnapPolyOffBackScale) |
                                        (1u << CpSnapshotReg::kCpSnapPolyOffBackOffset)))
                         ? mcla::renderer::kGuestRegPolyOffsetBack
                         : mcla::renderer::kGuestRegNone) |
                    ((rs.presentMask & (1u << CpSnapshotReg::kCpSnapDepthInfo))
                         ? mcla::renderer::kGuestRegDepthInfo
                         : mcla::renderer::kGuestRegNone) |

                    ((rs.presentMask & (1u << CpSnapshotReg::kCpSnapBlendControl0))
                         ? mcla::renderer::kGuestRegBlendControl
                         : mcla::renderer::kGuestRegNone) |
                    ((!s_noMrt && (rs.presentMask & (1u << CpSnapshotReg::kCpSnapBlendControl1)))
                         ? mcla::renderer::kGuestRegBlendControl1
                         : mcla::renderer::kGuestRegNone) |
                    ((!s_noMrt && (rs.presentMask & (1u << CpSnapshotReg::kCpSnapBlendControl2)))
                         ? mcla::renderer::kGuestRegBlendControl2
                         : mcla::renderer::kGuestRegNone) |
                    ((!s_noMrt && (rs.presentMask & (1u << CpSnapshotReg::kCpSnapBlendControl3)))
                         ? mcla::renderer::kGuestRegBlendControl3
                         : mcla::renderer::kGuestRegNone) |
                    ((rs.presentMask & (1u << CpSnapshotReg::kCpSnapColorMask))
                         ? mcla::renderer::kGuestRegColorMask
                         : mcla::renderer::kGuestRegNone);
                {
                    static const bool s_noAlphaToMask = [] {
                        const char* e = std::getenv("MCLA_NO_ALPHA_TO_MASK");
                        return e && e[0] == '1';
                    }();
                    psi.alphaToMaskEnable =
                        !s_noAlphaToMask &&
                        ((rs.presentMask & (1u << CpSnapshotReg::kCpSnapColorControl)) != 0u) &&
                        (((rs.regs[CpSnapshotReg::kCpSnapColorControl] >> 4) & 1u) != 0u);
                }

                const uint32_t poFloats[4] = {
                    rs.regs[CpSnapshotReg::kCpSnapPolyOffFrontScale],
                    rs.regs[CpSnapshotReg::kCpSnapPolyOffFrontOffset],
                    rs.regs[CpSnapshotReg::kCpSnapPolyOffBackScale],
                    rs.regs[CpSnapshotReg::kCpSnapPolyOffBackOffset]};
                std::memcpy(&psi.polyOffsetFrontScale, &poFloats[0],
                            sizeof(psi.polyOffsetFrontScale));
                std::memcpy(&psi.polyOffsetFrontOffset, &poFloats[1],
                            sizeof(psi.polyOffsetFrontOffset));
                std::memcpy(&psi.polyOffsetBackScale, &poFloats[2],
                            sizeof(psi.polyOffsetBackScale));
                std::memcpy(&psi.polyOffsetBackOffset, &poFloats[3],
                            sizeof(psi.polyOffsetBackOffset));

                psi.depthFormat =
                    (psi.registersPresent & mcla::renderer::kGuestRegDepthInfo)
                        ? ((rs.regs[CpSnapshotReg::kCpSnapDepthInfo] >> 16) & 1u)
                        : 0u;

                const auto grt = gpu::CpGuestRenderTargetInfo();
                psi.viewportWidth = backend_.GetWidth();
                psi.viewportHeight = backend_.GetHeight();

                if (rs.presentMask & (1u << mcla::native::CpSnapshotReg::kCpSnapDepthControl)) {
                    psi.registersPresent |= mcla::renderer::kGuestRegDepthControl;
                    psi.depthControl = rs.regs[mcla::native::CpSnapshotReg::kCpSnapDepthControl];

                    float zs = 1.0f;
                    std::memcpy(&zs, &rs.regs[mcla::native::CpSnapshotReg::kCpSnapVpZScale], 4);
                    const bool vteHasZScale = (rs.regs[mcla::native::CpSnapshotReg::kCpSnapPaClVteCntl] & 0x10u) != 0u;
                    static const bool s_noStdZFixPsi = []() {
                        const char* e = std::getenv("MCLA_NO_STDZ_SHADOW_FIX");
                        return e && e[0] == '1';
                    }();
                    const bool drawMirrored = DepthCompareMirrored() && (s_noStdZFixPsi ? true : (vteHasZScale && zs < 0.0f));
                    psi.depthMirrored = drawMirrored;
                    if (DepthCompareMirrored() && vteHasZScale && zs < 0.0f) {
                        static constexpr uint32_t kMirror[8] = {0, 4, 2, 6, 1, 5, 3, 7};
                        const uint32_t f = (psi.depthControl >> 4) & 7u;
                        psi.depthControl = (psi.depthControl & ~0x70u) | (kMirror[f] << 4);
                    }
                }

                {
                    static const bool s_noStencil = [] { const char* e = std::getenv("MCLA_NO_STENCIL"); return e && e[0] == '1'; }();
                    const uint32_t dcv = psi.depthControl;
                    uint32_t refMask = 0;
                    if (psi.registersPresent & mcla::renderer::kGuestRegDepthControl) {
                        const bool cullFront = (rs.regs[CpSnapshotReg::kCpSnapPaSuScModeCntl] & 1u) != 0u;
                        refMask = rs.regs[((dcv & (1u << 7)) && cullFront) ? CpSnapshotReg::kCpSnapStencilRefBF
                                                                          : CpSnapshotReg::kCpSnapStencilRef];
                        if (s_noStencil) psi.depthControl &= ~1u;
                    }
                    psi.stencilRefMask = refMask;
                    {
                        static std::atomic<uint32_t> cTot{0}, cPres{0}, cSten{0}, cBf{0}, cRef{0};
                        const uint32_t t = cTot.fetch_add(1) + 1;
                        if (psi.registersPresent & mcla::renderer::kGuestRegDepthControl) cPres.fetch_add(1);
                        if (dcv & 1u) { cSten.fetch_add(1); if (dcv & (1u << 7)) cBf.fetch_add(1); if (refMask) cRef.fetch_add(1); }

                        static std::atomic<uint32_t> cBfDiff{0};
                        if ((dcv & 1u) && (dcv & (1u << 7)) && (psi.registersPresent & mcla::renderer::kGuestRegDepthControl) &&
                            (rs.regs[CpSnapshotReg::kCpSnapStencilRef] & 0xFFu) != (rs.regs[CpSnapshotReg::kCpSnapStencilRefBF] & 0xFFu)) {
                            const uint32_t n = cBfDiff.fetch_add(1) + 1;
                            if (n <= 4 || (n % 200) == 0)
                                MCLA_LOG_WARN("STENCIL-BF-REF-MISMATCH #{} front_ref={:02X} back_ref={:02X} bound_ref={:02X} (D3D12 single ref; BF ref only used when cull_front)",
                                              n, rs.regs[CpSnapshotReg::kCpSnapStencilRef] & 0xFFu, rs.regs[CpSnapshotReg::kCpSnapStencilRefBF] & 0xFFu, refMask & 0xFFu);
                        }
                        if (t == 1 || (t % 5000) == 0)
                            MCLA_LOG_WARN("STENCIL-CENSUS draws={} depthctl_present={} stencil_enable={} backface={} refmask_nonzero_on_stencil={}",
                                          t, cPres.load(), cSten.load(), cBf.load(), cRef.load());
                    }
                    pipeStencilRef = refMask & 0xFFu;
                    pipeStencilOn = !s_noStencil && (dcv & 1u) != 0u &&
                                    (psi.registersPresent & mcla::renderer::kGuestRegDepthControl) != 0u;
                }

                psi.depthStencilFormat = D3D12Backend::GuestDepthDxgiFormat(dc.rtCaptured, dc.rtDepthInfo);

                {
                    if (!s_noMrt && dc.rtCaptured != 0u) {
                        if (dc.rtBoundMask == 0u && dc.psProgram.present == 0u) {

                            pipeColorFormatCode = 0xFFFFFFFFu;
                            pipeColorFormatDxgi = 0u;
                            pipeRsPresent = rs.presentMask;
                        } else if (dc.rtBoundMask != 0u) {
                            bool unmappedRt0 = false;
                            bool setPipeFmt = false;
                            for (uint32_t i = 0u; i < 4u; ++i) {
                                if (!(dc.rtBoundMask & (1u << i))) continue;
                                const uint32_t code = (dc.rtColorInfoMrt[i] >> 16) & 0xFu;
                                const uint32_t dxgi = MapXenosColorFormatToDxgi(code);
                                if (dxgi == DXGI_FORMAT_UNKNOWN) {
                                    if (i == 0u) {
                                        unmappedRt0 = true;
                                        s_cpRefuseColorFmtUnmapped.fetch_add(1, std::memory_order_relaxed);
                                        const uint32_t rn = dc.cpSeq;
                                        if (rn <= 8u || (rn % 200u) == 0u) {
                                            MCLA_LOG_WARN(
                                                "CP-COLORFMT-UNMAPPED #{} drawSeq={} "
                                                "colorFormat={} rbColorInfo={:08X} rsPresent={:08X}",
                                                rn, rn, code, dc.rtColorInfoMrt[i], rs.presentMask);
                                        }
                                        refuse("color-fmt-unmapped", s_cpRefuseColorFmtUnmapped,
                                               "- RB_COLOR_INFO.color_format is a code with no DXGI_FORMAT.");
                                        break;
                                    }
                                    continue;
                                }
                                psi.colorFormats[i] = dxgi;
                                if (!setPipeFmt) {
                                    pipeColorFormatCode = code;
                                    pipeColorFormatDxgi = dxgi;
                                    pipeRsPresent = rs.presentMask;
                                    setPipeFmt = true;
                                }
                            }
                            if (unmappedRt0) break;
                        } else {
                            const uint32_t code = (dc.rtColorInfo >> 16) & 0xFu;
                            const uint32_t dxgi = MapXenosColorFormatToDxgi(code);
                            if (dxgi == DXGI_FORMAT_UNKNOWN) {
                                s_cpRefuseColorFmtUnmapped.fetch_add(1, std::memory_order_relaxed);
                                refuse("color-fmt-unmapped", s_cpRefuseColorFmtUnmapped,
                                       "- RB_COLOR_INFO.color_format has no DXGI_FORMAT.");
                                break;
                            }
                            psi.colorFormats[0] = dxgi;
                            pipeColorFormatCode = code;
                            pipeColorFormatDxgi = dxgi;
                            pipeRsPresent = rs.presentMask;
                        }
                    } else {
                    const bool colorInfoPresent =
                        dc.rtCaptured != 0u ||
                        (rs.presentMask &
                         (1u << CpSnapshotReg::kCpSnapColorInfo)) != 0u;
                    if (colorInfoPresent) {
                        const uint32_t code =
                            ((dc.rtCaptured ? dc.rtColorInfo
                                            : rs.regs[CpSnapshotReg::kCpSnapColorInfo]) >> 16) & 0xFu;
                        const uint32_t dxgi = MapXenosColorFormatToDxgi(code);
                        if (dxgi == DXGI_FORMAT_UNKNOWN) {
                            s_cpRefuseColorFmtUnmapped.fetch_add(
                                1, std::memory_order_relaxed);
                            const uint32_t rn = dc.cpSeq;
                            if (rn <= 8u || (rn % 200u) == 0u) {
                                MCLA_LOG_WARN(
                                    "CP-COLORFMT-UNMAPPED #{} drawSeq={} "
                                    "colorFormat={} (unassigned in "
                                    "xenos::ColorRenderTargetFormat, "
                                    "xenos.h:299-319) rbColorInfo={:08X} "
                                    "rsPresent={:08X} -- NO render target format "
                                    "exists for this code; NOT defaulted",
                                    rn, rn, code,
                                    rs.regs[CpSnapshotReg::kCpSnapColorInfo],
                                    rs.presentMask);
                            }
                            refuse("color-fmt-unmapped", s_cpRefuseColorFmtUnmapped,
                                   "- RB_COLOR_INFO.color_format is a code with "
                                   "no DXGI_FORMAT (8/9/11/13 are unassigned, "
                                   "xenos.h:299-319). NOT defaulted to any "
                                   "format; the draw has no render target to "
                                   "name, so no PSO can be built from it.");
                            break;
                        }
                        psi.colorFormats[0] = dxgi;
                        pipeColorFormatCode = code;
                        pipeColorFormatDxgi = dxgi;
                        pipeRsPresent = rs.presentMask;
                    } else {
                        s_cpRefuseNoColorInfo.fetch_add(1, std::memory_order_relaxed);
                        const uint32_t rn = dc.cpSeq;
                        if (rn <= 8u || (rn % 200u) == 0u) {
                            MCLA_LOG_WARN(
                                "CP-COLORFMT-NOINFO #{} drawSeq={} rsPresent={:08X}"
                                " -- RB_COLOR_INFO (0x2001) was NOT presented "
                                "before this draw, so no render target format is "
                                "the guest's. NOT defaulted",
                                rn, rn, rs.presentMask);
                        }
                        refuse("no-color-info", s_cpRefuseNoColorInfo,
                               "- the state derived and no RB_COLOR_INFO (0x2001) "
                               "was presented before this draw, so there is no "
                               "render target format to name. NOT defaulted to "
                               "any format.");
                        break;
                    }
                    }
                }

                psi.blendControl0 = rs.regs[CpSnapshotReg::kCpSnapBlendControl0];
                psi.blendControl[0] = rs.regs[CpSnapshotReg::kCpSnapBlendControl0];
                psi.blendControl[1] = s_noMrt ? 0u : rs.regs[CpSnapshotReg::kCpSnapBlendControl1];
                psi.blendControl[2] = s_noMrt ? 0u : rs.regs[CpSnapshotReg::kCpSnapBlendControl2];
                psi.blendControl[3] = s_noMrt ? 0u : rs.regs[CpSnapshotReg::kCpSnapBlendControl3];
                psi.blendColorMask = rs.regs[CpSnapshotReg::kCpSnapColorMask];

                const bool opaqueRgbOnly = (dc.rtBoundMask <= 1u || s_noMrt) &&
                    OpaqueAlpha1On() && (psi.blendColorMask & 0xFu) == 7u && psi.blendControl0 == 0x00010001u;
                if (opaqueRgbOnly) psi.blendColorMask |= 0x8u;
                const bool alphaFixApplies = opaqueRgbOnly;

                if (s_charBlend) {
                    const unsigned lowMask = static_cast<unsigned>(psi.blendColorMask & 0xFu);
                    if (lowMask != 0u) {
                        const uint32_t texBase = dc.textureCount ? dc.texturePoolVa[0] : 0u;
                        const uint64_t key = (uint64_t(lowMask) << 48) ^
                            (uint64_t(psi.blendControl0) << 16) ^
                            (uint64_t(dc.rtBoundMask) << 8) ^
                            (uint64_t(texBase >> 16) & 0xFFu);
                        static std::unordered_set<uint64_t> s_cbSeen;
                        if (s_cbSeen.size() < 8192 && s_cbSeen.insert(key).second) {
                            MCLA_LOG_ERROR("CHARBLEND mask={:#x} blend0={:#x} rtBound={} a1={} "
                                           "texBase={:08X} idx={} prim={}",
                                           lowMask, psi.blendControl0, dc.rtBoundMask,
                                           alphaFixApplies ? 1 : 0, texBase,
                                           dc.numIndices, dc.primitiveTopology);
                        }
                    }
                }

                {
                    bool samplesFontAtlas = false;
                    for (uint32_t _ti = 0; _ti < dc.textureCount; ++_ti) {
                        const uint32_t poolVa = dc.texturePoolVa[_ti];
                        if (poolVa == 0xB3BCC000u || poolVa == 0x13BCC000u ||
                            (poolVa & 0x1FFFFFFFu) == 0x13BCC000u) {
                            samplesFontAtlas = true;
                            break;
                        }
                        if (_ti < 4u) {
                            mcla::native::GuestTextureDesc td{};
                            if (mcla::native::DecodeGuestTextureDescriptor(
                                    dc.textureDescriptorBytes[_ti], td) && td.valid) {
                                if (td.baseAddress == 0x13BCC000u ||
                                    (td.baseAddress & 0x1FFFFFFFu) == 0x13BCC000u) {
                                    samplesFontAtlas = true;
                                    break;
                                }
                            }
                        }
                    }
                    psi.samplesFontAtlas = samplesFontAtlas;
                    psi.is2DQuad = (dc.vbStride == 36u || dc.primitiveTopology == 8u || samplesFontAtlas);
                }

                uint32_t refuseMask = mcla::renderer::kRefuseNone;
                mcla::renderer::DecodedXenosRenderState decodedRenderState;
                derived =
                    mcla::renderer::DerivePipelineState(
                        psi, refuseMask, &decodedRenderState);

                if ((pipeVsHash == 0x8864A97C3620B77AULL || pipeVsHash == 0xC668134EB77260DEULL))
                    derived.d3d12.blend.RenderTarget[0].RenderTargetWriteMask = 0;
                desc.stencilOn = pipeStencilOn;
                desc.stencilRef = pipeStencilRef;
                {
                    static const int s_hud = [] { const char* e = std::getenv("MCLA_TEMP_HUDDRAW"); return e ? e[0] - '0' : 0; }();
                    if (s_hud) {
                        const float tw = float(backend_.GetWidth()), th = float(backend_.GetHeight());
                        float x0 = 0, y0 = 0, x1 = tw, y1 = th;
                        if (desc.guestVpValid) { x0 = desc.guestVpX; y0 = desc.guestVpY; x1 = x0 + desc.guestVpW; y1 = y0 + desc.guestVpH; }
                        if (desc.winScissorValid) { x0 = std::max(x0, float(desc.winScissorL)); y0 = std::max(y0, float(desc.winScissorT));
                                                    x1 = std::min(x1, float(desc.winScissorR)); y1 = std::min(y1, float(desc.winScissorB)); }
                        const bool bl = (x1 <= tw * 0.5f && y0 >= th * 0.5f && x1 > x0 && y1 > y0) ||
                                        (s_hud == 2 && !(dc.rasterState.regs[CpSnapshotReg::kCpSnapDepthControl] & 2u));
                        static std::atomic<uint32_t> s_n{0};
                        const uint32_t n = bl ? s_n.fetch_add(1) + 1 : 0;
                        if (bl && (n <= 300 || (n % (s_hud == 2 ? 400u : 100u)) == 0)) {
                            const auto& r = dc.rasterState.regs;
                            std::string tx;
                            for (uint32_t ti = 0; ti < dc.textureCount && ti < 4u; ++ti) {
                                mcla::native::GuestTextureDesc td{};
                                if (mcla::native::DecodeGuestTextureDescriptor(dc.textureDescriptorBytes[ti], td) && td.valid)
                                    tx += fmt::format(" t{}={}x{}fmt{}@{:08X}", ti, td.width, td.height, td.xenosFormat, td.baseAddress);
                            }
                            MCLA_LOG_WARN("HUDDRAW #{} rect=({:.0f},{:.0f})-({:.0f},{:.0f}) blend={:08X} cmask={:X} depthctl={:08X} stencilrefmask={:08X}/bf={:08X} stencilOn={} colorctl={:08X} stride={} topo={} vs={:016X} ps={:016X}{}",
                                          n, x0, y0, x1, y1, r[CpSnapshotReg::kCpSnapBlendControl0], r[CpSnapshotReg::kCpSnapColorMask] & 0xFu,
                                          r[CpSnapshotReg::kCpSnapDepthControl], r[CpSnapshotReg::kCpSnapStencilRef], r[CpSnapshotReg::kCpSnapStencilRefBF],
                                          pipeStencilOn ? 1 : 0, r[CpSnapshotReg::kCpSnapColorControl], dc.vbStride, dc.primitiveTopology,
                                          pipeVsHash, pipePsHash, tx);
                        }
                    }
                }
                applyClipDisableRescaleForDraw =
                    decodedRenderState.clPresent &&
                    decodedRenderState.clipDisable &&
                    decodedRenderState.vtePresent &&
                    !decodedRenderState.vportTransformApplied;
                if (refuseMask != mcla::renderer::kRefuseNone) {
                    s_deriveRefused.fetch_add(1, std::memory_order_relaxed);

                    s_deriveMaskOr.fetch_or(refuseMask,
                                            std::memory_order_relaxed);

                    for (uint32_t bit = 0; bit < 32u; ++bit) {
                        if ((refuseMask & (1u << bit)) == 0u) continue;
                        s_deriveRefusedByBit[bit].fetch_add(
                            1, std::memory_order_relaxed);
                    }

                    char reasons[512] = {};
                    mcla::renderer::FormatPipelineRefusal(refuseMask, reasons,
                                                          sizeof(reasons));
                    if (dc.primitiveTopology == 0x08u) {

                        s_rectListRefused.fetch_add(1, std::memory_order_relaxed);
                        refuse("prim-rect-list", s_cpRefusePrimRect,
                               "- xenos::PrimitiveType::kRectangleList "
                               "(xenos.h:53) has no D3D12 primitive type, so "
                               "DerivePipelineState refused the key with "
                               "reason(s)=");

                        const uint32_t rn = dc.cpSeq;
                        if (rn <= 8u || (rn % 200u) == 0u) {
                            MCLA_LOG_WARN(
                                "PC-DERIVE-REFUSE #{} drawSeq={} prim=0x{:02X} "
                                "refuseMask=0x{:08X} reasons={} | "
                                "rsPresent={:08X} haveRegisters={}",
                                rn, rn, dc.primitiveTopology, refuseMask,
                                reasons, rs.presentMask,
                                psi.haveRegisters ? 1u : 0u);
                        }
                    } else {
                        refuse("state-refused", s_cpRefuseStateRefused,
                               "- DerivePipelineState refused the pipeline key; "
                               "the named reasons are on PC-DERIVE-REFUSE and the "
                               "per-bit totals on PC-DERIVE. NOT drawn on a "
                               "default rasteriser.");
                    }

                    break;
                }
                s_deriveOk.fetch_add(1, std::memory_order_relaxed);

                if (derived.derivation == mcla::renderer::kStateDerivedNone) {
                    s_cpRefuseStateRefused.fetch_add(1, std::memory_order_relaxed);
                    s_deriveMaskOr.fetch_or(
                        static_cast<uint32_t>(mcla::renderer::kRefuseStateNotDerived),
                        std::memory_order_relaxed);
                    refuse("state-not-derived", s_cpRefuseStateRefused,
                           "- DerivePipelineState returned a state with no "
                           "derivation provenance (kStateDerivedNone). That is "
                           "the PC-REG-LAYOUT-BAD self-check path: the register "
                           "overlays do not decode the measured guest values, so "
                           "every shift in the derivation is wrong somewhere. "
                           "NOT drawn on the returned state.");
                    break;
                }

                (void)0;

                if (dc.vsProgram.present == 0u) {
                    s_deriveNoVsProgram.fetch_add(1, std::memory_order_relaxed);
                    refuse("no-vs-program", s_cpRefuseNoVsProgram,
                           "- the state derived, but no PM4_IM_LOAD has ever "
                           "delivered a vertex program, so there is no shader to "
                           "translate. NOT defaulted to any program.");
                    break;
                }

                const bool noColorWrite =
                    (dc.rasterState.presentMask & (1u << CpSnapshotReg::kCpSnapColorMask)) != 0u &&
                    (dc.rasterState.regs[CpSnapshotReg::kCpSnapColorMask] & 0xFu) == 0u;
                const bool noBoundColorRt = !s_noMrt && (dc.rtCaptured != 0u && dc.rtBoundMask == 0u);
                const bool depthOnlyNoPs =
                    dc.psProgram.present == 0u &&
                    (noColorWrite || noBoundColorRt || backend_.HasActiveOcclusionQueries());
                if (dc.psProgram.present == 0u && !depthOnlyNoPs) {
                    s_deriveNoPsProgram.fetch_add(1, std::memory_order_relaxed);
                    refuse("no-ps-program", s_cpRefuseNoPsProgram,
                           "- the state derived, but no PM4_IM_LOAD has ever "
                           "delivered a pixel program, so there is no shader to "
                           "translate. NOT defaulted to any program.");
                    break;
                }
                {

                    if (inputLayout.empty()) {
                        { static StatCtr<uint32_t> s_tp{0}; const uint32_t q = ++s_tp;
                          if (q <= 6 || q % 100000 == 0)
                            MCLA_LOG_WARN("TEMP-GATEA #{} draw={} psPresent={} psBytes={} vsBytes={} vsElem={} vbElemCnt={} refusal={} layFromVE={} parsed={}",
                                q, 0, dc.psProgram.present, pipePsCodeBytes, pipeVsCodeBytes, pipeVsElements, dc.vbElementCount, layoutRefusal, s_pipeParsed.load(), pipeVsInstructions); }
                        pipeStop = layoutRefusal;
                        pipeRow();
                        s_deriveNoTranslatedPso.fetch_add(1, std::memory_order_relaxed);
                        refuse("no-translated-pso", s_cpRefuseNoPso,
                               "- the state DERIVED (refuseMask == 0) and both stages "
                               "named a program, and the program's OWN code was "
                               "recovered and parsed, but no D3D12 input layout could "
                               "be derived from it, so there is no pipeline to bind. "
                               "See DRAW-CP-PIPE for the gate that stopped it. NOT "
                               "drawn on any substitute: the break ends the draw "
                               "here, so this command reaches neither "
                               "MapXenosPrimType nor any draw call and is never read "
                               "through an input layout the guest never declared.");
                        break;
                    }

                    {

                        if (vsEnvBytes == 0u || (!depthOnlyNoPs && psEnvBytes == 0u)) {
                            vsCode.clear(); psCode.clear(); vsEnv.clear(); psEnv.clear();
                            vsEnvPtr = nullptr; vsEnvBytes = 0u;
                            psEnvPtr = nullptr; psEnvBytes = 0u;
                            memoVsValid = memoPsValid = false;
                            const char *vsSrc = "absent";
                            (void)ResolveStageCode(dc.vsProgram, vsCode, vsSrc);

                            {
                                static const bool s_on = [] {
                                    const char* e = std::getenv("MCLA_TEMP_DUMP_VSALL");
                                    return e && e[0] == '1';
                                }();
                                if (s_on) tl_vsCodeDump = vsCode;
                            }
                            const char *psSrc = "absent";
                            (void)ResolveStageCode(dc.psProgram, psCode, psSrc);
                            if (BuildProgramEnvelope(vsCode.data(), vsCode.size(), true, vsEnv) &&
                                (depthOnlyNoPs ||
                                 BuildProgramEnvelope(psCode.data(), psCode.size(), false, psEnv))) {
                                vsEnvPtr = vsEnv.data();
                                vsEnvBytes = vsEnv.size();
                                psEnvPtr = psEnv.data();
                                psEnvBytes = psEnv.size();
                            } else {
                                vsEnv.clear();
                                vsEnvPtr = nullptr;
                                vsEnvBytes = 0u;
                            }
                        }
                        if (vsEnvBytes == 0u || (!depthOnlyNoPs && psEnvBytes == 0u)) {
                            pipeStop = "envelope-refused";
                            pipeRow();
                            refuse("no-translated-pso", s_cpRefuseNoPso,
                                   "- a stage had no usable program bytes to wrap. "
                                   "See DRAW-CP-PIPE. NOT translated from nothing.");
                            break;
                        }
                        struct CachedModHlsl {
                            std::shared_ptr<const std::string> hlsl;
                            uint64_t hlslHash = 0;
                        };
                        auto mixHlslHash64 = [](uint64_t h, uint64_t a, uint64_t b) -> uint64_t {
                            uint64_t x = h ^ (a * 0x9E3779B97F4A7C15ULL + 0xBF58476D1CE4E5B9ULL);
                            x ^= (x >> 30);
                            x *= 0xBF58476D1CE4E5B9ULL;
                            x ^= b * 0x94D049BB133111EBULL;
                            x ^= (x >> 27);
                            x *= 0x94D049BB133111EBULL;
                            x ^= (x >> 31);
                            return x ? x : 1ULL;
                        };
                        struct VsModKey {
                            uint64_t vsCacheKey = 0;
                            uint32_t modMask = 0;
                            bool operator==(const VsModKey& o) const {
                                return vsCacheKey == o.vsCacheKey && modMask == o.modMask;
                            }
                        };
                        struct VsModKeyHash {
                            size_t operator()(const VsModKey& k) const {
                                uint64_t x = k.vsCacheKey ^ (static_cast<uint64_t>(k.modMask) * 0x9E3779B97F4A7C15ULL);
                                x ^= (x >> 33);
                                x *= 0xff51afd7ed558ccdULL;
                                x ^= (x >> 33);
                                return static_cast<size_t>(x);
                            }
                        };
                        pipeTrStage = "vs";
                        STALL_STAGE("translate-vs");

                        static std::shared_mutex s_vsCacheMtx;
                        static std::unordered_map<uint64_t, std::shared_ptr<const mcla::renderer::TranslatedShader>> s_vsCache;
                        static std::atomic<uint32_t> s_vsCacheGen{0};
                        static std::atomic<uint32_t> s_vsModCacheGen{0};

                        uint64_t vsCacheKey;
                        if (s_envMemoOn && memoVsValid && envMemoCurPtr &&
                            memoProgPtr == envMemoCurPtr && memoGen == s_vpCacheGen) {
                            vsCacheKey = memoVsEnvKeyHash;
                            NoteEnvMemo(true);
                        } else {
                            vsCacheKey = EnvelopeKeyHashBytes(vsEnvPtr, vsEnvBytes, 0xcbf29ce484222325ULL);
                            NoteEnvMemo(false);
                        }
                        vsCacheKey ^= inputDeclHash;
                        vsCacheKey *= 0x100000001b3ULL;
                        vsCacheKey ^= (applyClipDisableRescaleForDraw ? 1ULL : 0ULL);
                        vsCacheKey *= 0x100000001b3ULL;
                        uint32_t clipExtW = 0, clipExtH = 0;

                        static const bool s_noClipExt = [] { const char* e = std::getenv("MCLA_NO_CLIPEXT"); return e && e[0] == '1'; }();
                        if (!s_noClipExt && applyClipDisableRescaleForDraw && dc.rtCaptured && (dc.rtSurfaceInfo & 0x3FFFu) != 0u) {
                            clipExtW = dc.rtSurfaceInfo & 0x3FFFu;
                            const uint32_t br = (dc.rtScissorBr >> 16) & 0x7FFFu;
                            clipExtH = (br > 0u && br <= 4096u) ? br : 720u;
                            vsCacheKey ^= (uint64_t(clipExtW) << 32) | clipExtH;
                            vsCacheKey *= 0x100000001b3ULL;
                        }
                        desc.clipExtW = clipExtW; desc.clipExtH = clipExtH;
                        static std::unordered_map<uint64_t, uint64_t> s_vsHlslHash;
                        static std::unordered_map<VsModKey, CachedModHlsl, VsModKeyHash> s_vsModCache;
                        struct VsL1Ent {
                            bool occupied = false;
                            uint64_t key = 0;
                            uint32_t gen = 0;
                            uint64_t hlslHash = 0;
                            std::shared_ptr<const mcla::renderer::TranslatedShader> sp;
                        };
                        static thread_local VsL1Ent s_vsL1[64];
                        const uint32_t vsGenSnap = s_vsCacheGen.load(std::memory_order_acquire);
                        VsL1Ent& vsL1Slot = s_vsL1[(vsCacheKey ^ (vsCacheKey >> 16)) & 63u];
                        if (vsL1Slot.occupied && vsL1Slot.key == vsCacheKey && vsL1Slot.gen == vsGenSnap) {
                            pipeVsHold = vsL1Slot.sp;
                            if (g_psoHlslHash) pipeVsHlslHash = vsL1Slot.hlslHash;
                        } else {
                            {
                                std::shared_lock<std::shared_mutex> rlk(s_vsCacheMtx);
                                auto vsCacheIt = s_vsCache.find(vsCacheKey);
                                if (vsCacheIt != s_vsCache.end()) {
                                    pipeVsHold = vsCacheIt->second;
                                    if (g_psoHlslHash) {
                                        auto hh = s_vsHlslHash.find(vsCacheKey);
                                        if (hh != s_vsHlslHash.end()) pipeVsHlslHash = hh->second;
                                    }
                                    vsL1Slot = {true, vsCacheKey, vsGenSnap, pipeVsHlslHash, pipeVsHold};
                                }
                            }
                            if (!pipeVsHold) {
                                mcla::renderer::TranslatedShader vsMiss;
                                const int64_t xlT0 = g_tempPerfStages ? PerfNowNs() : 0;
                                const bool vsXlOk = mcla::renderer::TranslateShaderPinned(
                                        vsEnvPtr, vsEnvBytes, pinnedLayout.data(),
                                        pinnedLayout.size(), vsMiss, pipeTranslateError,
                                        applyClipDisableRescaleForDraw, nullptr, clipExtW, clipExtH);
                                if (g_tempPerfStages) PerfNoteXlate(0, PerfNowNs() - xlT0);
                                if (!vsXlOk) {
                                    pipeStop = "vs-translate-refused";
                                    pipeRow();
                                    refuse("no-translated-pso", s_cpRefuseNoPso,
                                           "- TranslateShaderPinned refused the vertex "
                                           "shader. See DRAW-CP-PIPE. NOT drawn on a "
                                           "default shader.");
                                    break;
                                }
                                if (clipExtW) {
                                    static std::atomic<uint32_t> s_clipExtLog{0};
                                    const uint32_t n = s_clipExtLog.fetch_add(1, std::memory_order_relaxed);
                                    if (n < 16 || (n % 1000) == 0)
                                        MCLA_LOG_INFO("CLIPEXT-BAKED vs={:016X} ext={}x{} scale={}", vsMiss.programHash, clipExtW, clipExtH, 2.0f / clipExtW);
                                }
                                auto sp = std::make_shared<const mcla::renderer::TranslatedShader>(std::move(vsMiss));
                                const uint64_t hlslHash = g_psoHlslHash ? mcla::renderer::HashShaderBytecode(sp->hlsl) : 0ull;
                                std::unique_lock<std::shared_mutex> wlk(s_vsCacheMtx);
                                auto vsCacheIt = s_vsCache.find(vsCacheKey);
                                if (vsCacheIt == s_vsCache.end()) {
                                    if (s_vsCache.size() >= 4096) {
                                        s_vsCache.clear(); s_vsHlslHash.clear(); s_vsModCache.clear();
                                        s_vsCacheGen.fetch_add(1u, std::memory_order_release);
                                        s_vsModCacheGen.fetch_add(1u, std::memory_order_release);
                                    }
                                    vsCacheIt = s_vsCache.emplace(vsCacheKey, sp).first;
                                    if (g_psoHlslHash) s_vsHlslHash[vsCacheKey] = hlslHash;
                                    g_memVsCache.store(s_vsCache.size(), std::memory_order_relaxed);
                                }
                                pipeVsHold = vsCacheIt->second;
                                if (g_psoHlslHash) {
                                    auto hh = s_vsHlslHash.find(vsCacheKey);
                                    if (hh != s_vsHlslHash.end()) pipeVsHlslHash = hh->second;
                                }
                                vsL1Slot = {true, vsCacheKey, s_vsCacheGen.load(std::memory_order_relaxed), pipeVsHlslHash, pipeVsHold};
                            }
                        }
                        const mcla::renderer::TranslatedShader& vsOut = *pipeVsHold;
                        s_pipeTranslatedVs.fetch_add(1, std::memory_order_relaxed);
                        pipeVsHlsl = &vsOut.hlsl;
                        pipeVsHash = vsOut.programHash;

                        if ((vsOut.programHash == 0x8864A97C3620B77AULL || vsOut.programHash == 0xC668134EB77260DEULL))
                            derived.d3d12.blend.RenderTarget[0].RenderTargetWriteMask = 0;
                        const bool vsRawVb = desc.rawVb;
                        if (vsRawVb) {
                            pipeVsHash ^= 0x7A7A7A7A7A7A7A7AULL;
                            static StatCtr<uint32_t> s_rawN{0};
                            const uint32_t rn = s_rawN.fetch_add(1, std::memory_order_relaxed) + 1u;
                            if (rn <= 20u || (rn % 5000u) == 0u)
                                MCLA_LOG_WARN("RAWVB-DRAW #{} numIdx={} vbSize={} stride={} vs={:016X}", rn,
                                              dc.numIndices, dc.vbSize, dc.vbStride, pipeVsHash);
                        }
                        const uint32_t vsModMask = (vsRawVb ? 4u : 0u) | (vpYFlipped ? 8u : 0u);
                        if (vsModMask != 0u) {
                            const VsModKey modKey{vsCacheKey, vsModMask};
                            struct VsModL1Ent {
                                bool occupied = false;
                                VsModKey key{};
                                uint32_t gen = 0;
                                CachedModHlsl val{};
                            };
                            static thread_local VsModL1Ent s_vsModL1[32];
                            const uint32_t modGenSnap = s_vsModCacheGen.load(std::memory_order_acquire);
                            VsModL1Ent& modL1Slot = s_vsModL1[(VsModKeyHash{}(modKey)) & 31u];
                            if (modL1Slot.occupied && modL1Slot.key == modKey && modL1Slot.gen == modGenSnap) {
                                pipeVsModHold = modL1Slot.val.hlsl;
                                pipeVsHlslHash = modL1Slot.val.hlslHash;
                            } else {
                                {
                                    std::shared_lock<std::shared_mutex> rlk(s_vsCacheMtx);
                                    auto modIt = s_vsModCache.find(modKey);
                                    if (modIt != s_vsModCache.end()) {
                                        pipeVsModHold = modIt->second.hlsl;
                                        pipeVsHlslHash = modIt->second.hlslHash;
                                        modL1Slot = {true, modKey, modGenSnap, modIt->second};
                                    }
                                }
                                if (!pipeVsModHold) {
                                    std::string prefix;
                                    if (vsRawVb) prefix += "#define XE_RAWVB 1\n";
                                    if (vpYFlipped) prefix += "#define XE_YFLIP 1\n";
                                    std::string built;
                                    built.reserve(prefix.size() + vsOut.hlsl.size());
                                    built.append(prefix);
                                    built.append(vsOut.hlsl);
                                    CachedModHlsl entry;
                                    entry.hlsl = std::make_shared<const std::string>(std::move(built));
                                    entry.hlslHash = (pipeVsHlslHash != 0)
                                        ? mixHlslHash64(pipeVsHlslHash, static_cast<uint64_t>(vsModMask), 0ULL)
                                        : 0ULL;
                                    std::unique_lock<std::shared_mutex> wlk(s_vsCacheMtx);
                                    auto modIt = s_vsModCache.find(modKey);
                                    if (modIt == s_vsModCache.end()) {
                                        if (s_vsModCache.size() >= 4096) {
                                            s_vsModCache.clear();
                                            s_vsModCacheGen.fetch_add(1u, std::memory_order_release);
                                        }
                                        modIt = s_vsModCache.emplace(modKey, std::move(entry)).first;
                                    }
                                    pipeVsModHold = modIt->second.hlsl;
                                    pipeVsHlslHash = modIt->second.hlslHash;
                                    modL1Slot = {true, modKey, s_vsModCacheGen.load(std::memory_order_relaxed), modIt->second};
                                }
                            }
                            pipeVsHlsl = pipeVsModHold.get();
                        }
                        pipeVsPrecompiledAvail = vsOut.precompiledAvailable;
                        pipeVsPrecompiledHash = vsOut.precompiledCacheHash;

                        static const bool s_dumpVs = [] {
                            const char* e = std::getenv("MCLA_TEMP_DUMP_VSALL");
                            return e && e[0] == '1';
                        }();
                        static const uint64_t s_dumpVsHash = [] {
                            const char* e = std::getenv("MCLA_DUMP_VS_HASH");
                            return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
                        }();
                        if ((s_dumpVs || (s_dumpVsHash != 0 && pipeVsHash == s_dumpVsHash)) &&
                            pipeVsHash != 0u) {
                            std::filesystem::create_directories("vs_hlsl");
                            char fn[128];
                            std::snprintf(fn, sizeof fn, "vs_hlsl/%016llX.vs.bin", (unsigned long long)pipeVsHash);
                            if (std::FILE* f = std::fopen(fn, "wb")) {
                                std::fwrite(tl_vsCodeDump.data(), 1, tl_vsCodeDump.size(), f); std::fclose(f);
                            }
                            std::snprintf(fn, sizeof fn, "vs_hlsl/%016llX.vs.hlsl", (unsigned long long)pipeVsHash);
                            if (std::FILE* f = std::fopen(fn, "wb")) {
                                std::fwrite(pipeVsHlsl->data(), 1, pipeVsHlsl->size(), f); std::fclose(f);
                            }
                            if (s_dumpVsHash != 0 && pipeVsHash == s_dumpVsHash)
                                MCLA_LOG_WARN("DUMP-VS-HIT hash={:016X} bytes={}", pipeVsHash,
                                              pipeVsHlsl->size());
                        }
                        struct PsAtKey {
                            uint64_t psCacheKey = 0;
                            uint32_t func = 0;
                            uint32_t arefRaw = 0;
                            uint32_t flags = 0;
                            bool operator==(const PsAtKey& o) const {
                                return psCacheKey == o.psCacheKey && func == o.func &&
                                       arefRaw == o.arefRaw && flags == o.flags;
                            }
                        };
                        struct PsAtKeyHash {
                            size_t operator()(const PsAtKey& k) const {
                                uint64_t x = k.psCacheKey ^ (static_cast<uint64_t>(k.func) * 0x9E3779B97F4A7C15ULL);
                                x ^= (x >> 30);
                                x *= 0xBF58476D1CE4E5B9ULL;
                                x ^= static_cast<uint64_t>(k.arefRaw) * 0x94D049BB133111EBULL;
                                x ^= static_cast<uint64_t>(k.flags) * 0xD6E8FEB86659FD93ULL;
                                x ^= (x >> 31);
                                return static_cast<size_t>(x);
                            }
                        };
                        static const mcla::renderer::TranslatedShader kEmptyPsShader{};
                        const mcla::renderer::TranslatedShader* psOutP = &kEmptyPsShader;
                        uint64_t psCacheKey = 0;
                        pipeTrStage = "ps";
                        static std::shared_mutex s_psCacheMtx;
                        static std::unordered_map<PsAtKey, CachedModHlsl, PsAtKeyHash> s_psAtCache;
                        static std::atomic<uint32_t> s_psCacheGen{0};
                        static std::atomic<uint32_t> s_psAtCacheGen{0};
                        if (!depthOnlyNoPs) {
                            const uint32_t psNumReg = ReadPsNumRegField();
                            static std::unordered_map<uint64_t, std::shared_ptr<const mcla::renderer::TranslatedShader>> s_psCache;
                            static std::unordered_map<uint64_t, uint64_t> s_psHlslHash;

                            if (s_envMemoOn && memoPsValid && envMemoCurPtr &&
                                memoProgPtr == envMemoCurPtr && memoGen == s_vpCacheGen) {
                                psCacheKey = memoPsEnvKeyHash;
                                NoteEnvMemo(true);
                            } else {
                                psCacheKey = EnvelopeKeyHashBytes(psEnvPtr, psEnvBytes, 0xcbf29ce484222325ULL);
                                NoteEnvMemo(false);
                            }
                            psCacheKey ^= pipeVsHash;
                            psCacheKey *= 0x100000001b3ULL;
                            psCacheKey ^= static_cast<uint64_t>(psNumReg);
                            psCacheKey *= 0x100000001b3ULL;

                            mcla::renderer::ShaderTranslateExtras psExtras;
                            {
                                static const bool s_noRt7e3 = [] { const char* e = std::getenv("MCLA_NO_RT7E3_CLAMP"); return e && e[0] == '1'; }();
                                static const bool s_noPgen = [] { const char* e = std::getenv("MCLA_NO_PARAM_GEN"); return e && e[0] == '1'; }();
                                if (!s_noRt7e3) {
                                    for (uint32_t i = 0; i < 4u; ++i) {
                                        const uint32_t info = (i == 0u) ? (dc.rtColorInfoMrt[0] ? dc.rtColorInfoMrt[0] : dc.rtColorInfo)
                                                                         : ((dc.rtBoundMask >> i) & 1u ? dc.rtColorInfoMrt[i] : 0u);
                                        const uint32_t fmt = (info >> 16) & 0xFu;
                                        if (fmt == 3u || fmt == 12u) {
                                            psExtras.rt7e3Mask |= 1u << i;

                                            static const bool s_noBias = [] { const char* e = std::getenv("MCLA_NO_RT7E3_BIAS"); return e && e[0] == '1'; }();
                                            if (!s_noBias) psExtras.rtExpBias[i] = int32_t(info << 6) >> 26;
                                        }
                                    }
                                }
                                if (!s_noPgen && (dc.extraRegPresent & 2u)) {

                                    constexpr uint32_t kIdx[1] = {0x2180u};
                                    uint32_t val[1] = {0}, pres[1] = {0};
                                    (void)mcla::gpu::CpReadGuestRegisters(kIdx, 1u, val, pres);
                                    const uint32_t pgReg = (dc.sqContextMisc >> 8) & 0xFFu;
                                    if (pres[0] && ((val[0] >> 18) & 1u) && pgReg < 16u) {
                                        psExtras.paramGenReg = static_cast<int32_t>(pgReg);
                                        const uint32_t pt = dc.primitiveTopology;
                                        psExtras.paramGenPrim = (pt == 1u) ? 2u : (pt == 2u || pt == 3u || pt == 12u) ? 1u : 0u;
                                        static std::atomic<uint32_t> s_pgenLog{0};
                                        const uint32_t pn = s_pgenLog.fetch_add(1, std::memory_order_relaxed);
                                        if (pn < 8u || (pn % 20000u) == 0u)
                                            MCLA_LOG_INFO("PARAMGEN-USED #{} reg={} prim={} programCntl={:08X} sqMisc={:08X}",
                                                          pn + 1u, pgReg, psExtras.paramGenPrim, val[0], dc.sqContextMisc);
                                    }
                                }

                                psExtras.xuvRsMask = backend_.XuvRsMask(guestTextures.data(), static_cast<uint32_t>(guestTextures.size()), psExtras.xuvRsScale);
                                psCacheKey ^= (uint64_t(psExtras.rt7e3Mask) << 40) ^ (uint64_t(psExtras.paramGenReg + 1) << 48) ^
                                              (uint64_t(psExtras.paramGenPrim) << 56);
                                for (uint32_t i = 0; i < 4u; ++i)
                                    if (psExtras.rtExpBias[i]) { psCacheKey *= 0x100000001b3ULL; psCacheKey ^= (uint64_t(uint8_t(psExtras.rtExpBias[i])) << 8) | i; }
                                if (psExtras.xuvRsMask) {
                                    psCacheKey *= 0x100000001b3ULL;
                                    psCacheKey ^= (uint64_t(psExtras.xuvRsMask) << 8) ^ uint64_t(psExtras.xuvRsScale);
                                }
                                psCacheKey *= 0x100000001b3ULL;
                            }
                            struct PsL1Ent {
                                bool occupied = false;
                                uint64_t key = 0;
                                uint32_t gen = 0;
                                uint64_t hlslHash = 0;
                                std::shared_ptr<const mcla::renderer::TranslatedShader> sp;
                            };
                            static thread_local PsL1Ent s_psL1[64];
                            const uint32_t psGenSnap = s_psCacheGen.load(std::memory_order_acquire);
                            PsL1Ent& psL1Slot = s_psL1[(psCacheKey ^ (psCacheKey >> 16)) & 63u];
                            if (psL1Slot.occupied && psL1Slot.key == psCacheKey && psL1Slot.gen == psGenSnap) {
                                pipePsHold = psL1Slot.sp;
                                if (g_psoHlslHash) pipePsHlslHash = psL1Slot.hlslHash;
                            } else {
                                {
                                    std::shared_lock<std::shared_mutex> rlk(s_psCacheMtx);
                                    auto psCacheIt = s_psCache.find(psCacheKey);
                                    if (psCacheIt != s_psCache.end()) {
                                        pipePsHold = psCacheIt->second;
                                        if (g_psoHlslHash) {
                                            auto hh = s_psHlslHash.find(psCacheKey);
                                            if (hh != s_psHlslHash.end()) pipePsHlslHash = hh->second;
                                        }
                                        psL1Slot = {true, psCacheKey, psGenSnap, pipePsHlslHash, pipePsHold};
                                    }
                                }
                                if (!pipePsHold) {
                                    mcla::renderer::TranslatedShader psMiss;
                                    mcla::renderer::PixelShaderPairing psPairing;
                                    psPairing.vsContainer = vsEnvPtr;
                                    psPairing.vsContainerSize = vsEnvBytes;
                                    psPairing.psNumReg = psNumReg;
                                    const int64_t xlT0 = g_tempPerfStages ? PerfNowNs() : 0;
                                    const bool psXlOk = mcla::renderer::TranslateShaderPinned(
                                            psEnvPtr, psEnvBytes, nullptr, 0, psMiss,
                                            pipeTranslateError, false, &psPairing, 0, 0, &psExtras);
                                    if (g_tempPerfStages) PerfNoteXlate(1, PerfNowNs() - xlT0);
                                    if (!psXlOk) {
                                        pipeStop = "ps-translate-refused";
                                        pipeRow();
                                        refuse("no-translated-pso", s_cpRefuseNoPso,
                                               "- TranslateShaderPinned refused the pixel "
                                               "shader. See DRAW-CP-PIPE. NOT drawn on a "
                                               "default shader.");
                                        break;
                                    }
                                    auto sp = std::make_shared<const mcla::renderer::TranslatedShader>(std::move(psMiss));
                                    const uint64_t hlslHash = g_psoHlslHash ? mcla::renderer::HashShaderBytecode(sp->hlsl) : 0ull;
                                    std::unique_lock<std::shared_mutex> wlk(s_psCacheMtx);
                                    auto psCacheIt = s_psCache.find(psCacheKey);
                                    if (psCacheIt == s_psCache.end()) {
                                        if (s_psCache.size() >= 4096) {
                                            s_psCache.clear(); s_psHlslHash.clear(); s_psAtCache.clear();
                                            s_psCacheGen.fetch_add(1u, std::memory_order_release);
                                            s_psAtCacheGen.fetch_add(1u, std::memory_order_release);
                                        }
                                        psCacheIt = s_psCache.emplace(psCacheKey, sp).first;
                                        if (g_psoHlslHash) s_psHlslHash[psCacheKey] = hlslHash;
                                        g_memPsCache.store(s_psCache.size(), std::memory_order_relaxed);
                                    }
                                    pipePsHold = psCacheIt->second;
                                    if (g_psoHlslHash) {
                                        auto hh = s_psHlslHash.find(psCacheKey);
                                        if (hh != s_psHlslHash.end()) pipePsHlslHash = hh->second;
                                    }
                                    psL1Slot = {true, psCacheKey, s_psCacheGen.load(std::memory_order_relaxed), pipePsHlslHash, pipePsHold};
                                }
                            }
                            psOutP = pipePsHold.get();
                        }
                        const mcla::renderer::TranslatedShader& psOut = *psOutP;
                        s_pipeTranslatedPs.fetch_add(1, std::memory_order_relaxed);
                        pipePsHlsl = &psOut.hlsl;
                        {

                            static const bool s_toneCensus = [] { const char* e = std::getenv("MCLA_TONE_CENSUS"); return e && e[0] == '1'; }();
                            static const uint64_t s_dumpPsHash = [] { const char* e = std::getenv("MCLA_DUMP_PS_HASH"); return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL; }();
                            if (s_toneCensus) {
                                uint32_t ci[4];
                                for (uint32_t i = 0; i < 4u; ++i)
                                    ci[i] = (i == 0u) ? (dc.rtColorInfoMrt[0] ? dc.rtColorInfoMrt[0] : dc.rtColorInfo)
                                                      : ((dc.rtBoundMask >> i) & 1u ? dc.rtColorInfoMrt[i] : 0u);
                                const uint64_t k = psOut.programHash ^ (uint64_t(ci[0]) * 0x9E3779B97F4A7C15ULL) ^ (uint64_t(ci[1]) << 7) ^ (uint64_t(ci[2]) << 13) ^ (uint64_t(ci[3]) << 19);
                                static std::mutex s_tcMu;
                                static std::unordered_set<uint64_t> s_tcSeen;
                                std::lock_guard<std::mutex> lk(s_tcMu);
                                if (s_tcSeen.size() < 600 && s_tcSeen.insert(k).second)
                                    MCLA_LOG_WARN("TONE-CENSUS ps={:016X} rt0=fmt{}/bias{}/base{:03X} rt1=fmt{}/bias{} rt2=fmt{}/bias{} rt3=fmt{}/bias{} mask={:X} n={}",
                                                  psOut.programHash, (ci[0] >> 16) & 0xFu, int32_t(ci[0] << 6) >> 26, ci[0] & 0xFFFu,
                                                  (ci[1] >> 16) & 0xFu, int32_t(ci[1] << 6) >> 26, (ci[2] >> 16) & 0xFu, int32_t(ci[2] << 6) >> 26,
                                                  (ci[3] >> 16) & 0xFu, int32_t(ci[3] << 6) >> 26, dc.rtBoundMask, s_tcSeen.size());
                            }
                            if (s_dumpPsHash != 0 && psOut.programHash == s_dumpPsHash) {
                                static std::atomic<bool> s_dumped{false};
                                if (!s_dumped.exchange(true)) {
                                    std::error_code ec; std::filesystem::create_directories("ps_hlsl", ec);
                                    char fn[128];
                                    std::snprintf(fn, sizeof fn, "ps_hlsl/%016llX.ps.hlsl", (unsigned long long)s_dumpPsHash);
                                    if (std::FILE* f = std::fopen(fn, "wb")) { std::fwrite(psOut.hlsl.data(), 1, psOut.hlsl.size(), f); std::fclose(f); }
                                }
                            }
                        }
                        {
                            const auto& ars = dc.rasterState;
                            const bool have = (ars.presentMask >> mcla::native::CpSnapshotReg::kCpSnapColorControl) & 1u;
                            const uint32_t cc = have ? ars.regs[mcla::native::CpSnapshotReg::kCpSnapColorControl] : 0u;
                            const uint32_t func = cc & 7u;
                            const uint32_t arefRaw = ars.regs[mcla::native::CpSnapshotReg::kCpSnapAlphaRef];
                            float aref = 0.0f;
                            std::memcpy(&aref, &arefRaw, 4);
                            static const bool s_noAlphaToMask = [] {
                                const char* e = std::getenv("MCLA_NO_ALPHA_TO_MASK");
                                return e && e[0] == '1';
                            }();
                            const bool alphaTestOn = have && ((cc >> 3) & 1u) && func != 7u && std::isfinite(aref);
                            const bool alphaToMaskOn = !s_noAlphaToMask && have && (((cc >> 4) & 1u) != 0u) &&
                                                       (derived.sampleCount <= 1u);
                            const uint32_t alphaToMaskOffsets = alphaToMaskOn ? ((cc >> 24) & 0xFFu) : 0u;
                            const uint32_t alphaToMaskGuestMsaa = alphaToMaskOn && dc.rtCaptured
                                ? std::min((dc.rtSurfaceInfo >> 16) & 3u, 2u) : 0u;
                            const uint32_t minMaxRgb = decodedRenderState.minMaxPremulRgbMask;
                            const uint32_t minMaxAlpha = decodedRenderState.minMaxPremulAlphaMask;
                            const uint32_t minRgb = decodedRenderState.minPremulRgbMask;
                            const uint32_t minAlpha = decodedRenderState.minPremulAlphaMask;

                            {
                                static const bool s_alphaJoin = [] {
                                    const char* e = std::getenv("MCLA_ALPHA_JOIN");
                                    return e && e[0] == '1';
                                }();
                                if (s_alphaJoin) {

                                    if (n <= 20u || (n % 100u) == 0u)
                                        MCLA_LOG_ERROR("ALPHA-JOIN draw={} ps={:016X} cc={:08X} func={} aref={:.6g} "
                                                       "test={} a2m={} mmrgb={:X} mma={:X} minrgb={:X} mina={:X} have={}",
                                                       n, psOut.programHash, cc, func, aref,
                                                       alphaTestOn ? 1u : 0u, alphaToMaskOn ? 1u : 0u,
                                                       minMaxRgb, minMaxAlpha,
                                                       minRgb, minAlpha,
                                                       have ? 1u : 0u);
                                    const uint32_t pm = minMaxRgb | minMaxAlpha | minRgb | minAlpha;
                                    if (pm && (psOut.psExportColorMask & ~pm)) {
                                        static std::atomic<uint32_t> s_mrt{0};
                                        const uint32_t m = s_mrt.fetch_add(1) + 1;
                                        if (m <= 50u || (m % 1000u) == 0u)
                                            MCLA_LOG_ERROR("MINMAX-MRT n={} ps={:016X} exp={:X} mmrgb={:X} mma={:X} minrgb={:X} mina={:X}",
                                                           m, psOut.programHash, psOut.psExportColorMask,
                                                           minMaxRgb, minMaxAlpha, minRgb, minAlpha);
                                    }
                                }
                            }
                            if (!pipePsHlsl->empty() && (alphaTestOn || alphaToMaskOn || minMaxRgb || minMaxAlpha || minRgb || minAlpha))
                            {
                                const uint32_t psFlags = (alphaTestOn ? 1u : 0u) |
                                                         (alphaToMaskOn ? 2u : 0u) |
                                                         ((minMaxRgb & 0xFu) << 2) |
                                                         ((minMaxAlpha & 0xFu) << 6) |
                                                         ((minRgb & 0xFu) << 10) |
                                                         ((minAlpha & 0xFu) << 14) |
                                                         (alphaToMaskOffsets << 18) |
                                                         (alphaToMaskGuestMsaa << 26);
                                const PsAtKey atKey{
                                    psCacheKey,
                                    alphaTestOn ? func : 7u,
                                    alphaTestOn ? arefRaw : 0u,
                                    psFlags};
                                std::shared_ptr<const std::string> atHold;
                                uint64_t atHash = 0;
                                struct PsAtL1Ent {
                                    bool occupied = false;
                                    PsAtKey key{};
                                    uint32_t gen = 0;
                                    CachedModHlsl val{};
                                };
                                static thread_local PsAtL1Ent s_psAtL1[64];
                                const uint32_t atGenSnap = s_psAtCacheGen.load(std::memory_order_acquire);
                                PsAtL1Ent& atL1Slot = s_psAtL1[(PsAtKeyHash{}(atKey)) & 63u];
                                if (atL1Slot.occupied && atL1Slot.key == atKey && atL1Slot.gen == atGenSnap) {
                                    atHold = atL1Slot.val.hlsl;
                                    atHash = atL1Slot.val.hlslHash;
                                } else {
                                    {
                                        std::shared_lock<std::shared_mutex> rlk(s_psCacheMtx);
                                        auto atIt = s_psAtCache.find(atKey);
                                        if (atIt != s_psAtCache.end()) {
                                            atHold = atIt->second.hlsl;
                                            atHash = atIt->second.hlslHash;
                                            atL1Slot = {true, atKey, atGenSnap, atIt->second};
                                        }
                                    }
                                    if (!atHold) {
                                        std::string hdr;
                                        if (alphaTestOn) {
                                            hdr += fmt::format("#define XE_ALPHA_FUNC {}\n#define XE_ALPHA_REF {:.9g}\n", func, aref);
                                        }
                                        if (alphaToMaskOn) {
                                            hdr += fmt::format("#define XE_ALPHA_TO_MASK 1\n#define XE_ALPHA_TO_MASK_OFFSETS {}u\n"
                                                               "#define XE_ALPHA_TO_MASK_GUEST_MSAA {}\n",
                                                               alphaToMaskOffsets, alphaToMaskGuestMsaa);
                                        }
                                        if (minMaxRgb) hdr += fmt::format("#define XE_MM_RGB_MASK {}\n", minMaxRgb);
                                        if (minMaxAlpha) hdr += fmt::format("#define XE_MM_A_MASK {}\n", minMaxAlpha);
                                        if (minRgb) hdr += fmt::format("#define XE_MIN_RGB_MASK {}\n", minRgb);
                                        if (minAlpha) hdr += fmt::format("#define XE_MIN_A_MASK {}\n", minAlpha);
                                        static const bool s_hashvizA0 = [] {
                                            const char* e = std::getenv("MCLA_HASHVIZ_A0");
                                            return e && e[0] == '1';
                                        }();
                                        std::string built;
                                        built.reserve(hdr.size() + pipePsHlsl->size() + 64);
                                        built.append(hdr);
                                        if (s_hashvizA0) built += "#define XE_HASHVIZ_A0 1\n";
                                        built.append(*pipePsHlsl);
                                        CachedModHlsl entry;
                                        entry.hlsl = std::make_shared<const std::string>(std::move(built));
                                        entry.hlslHash = (pipePsHlslHash != 0)
                                            ? mixHlslHash64(pipePsHlslHash,
                                                            (static_cast<uint64_t>(atKey.func) << 32) | atKey.flags,
                                                            static_cast<uint64_t>(atKey.arefRaw))
                                            : 0ULL;
                                        std::unique_lock<std::shared_mutex> wlk(s_psCacheMtx);
                                        auto atIt = s_psAtCache.find(atKey);
                                        if (atIt == s_psAtCache.end()) {
                                            if (s_psAtCache.size() >= 4096) {
                                                s_psAtCache.clear();
                                                s_psAtCacheGen.fetch_add(1u, std::memory_order_release);
                                            }
                                            atIt = s_psAtCache.emplace(atKey, std::move(entry)).first;
                                        }
                                        atHold = atIt->second.hlsl;
                                        atHash = atIt->second.hlslHash;
                                        atL1Slot = {true, atKey, s_psAtCacheGen.load(std::memory_order_relaxed), atIt->second};
                                    }
                                }
                                pipePsModHold = std::move(atHold);
                                pipePsHlsl = pipePsModHold.get();
                                pipePsHlslHash = atHash;
                                if (pipePsHlslHash == 0) {
                                    pipePsHlslHash = mixHlslHash64(
                                        psCacheKey ? psCacheKey : 0x9e3779b97f4a7c15ULL,
                                        (static_cast<uint64_t>(atKey.func) << 32) | atKey.flags,
                                        static_cast<uint64_t>(atKey.arefRaw));
                                }
                            }
                        }
                        pipePsHash = psOut.programHash;

                        {
                            static const std::vector<uint32_t> s_tu = [] {
                                std::vector<uint32_t> v;
                                const char* e = std::getenv("MCLA_TEXUSE");
                                if (!e || !*e) return v;
                                if (std::strcmp(e, "all") == 0) return std::vector<uint32_t>{0xFFFFFFFFu};
                                if (e[0] == '1' && e[1] == 0) return std::vector<uint32_t>{0x1B754000u, 0x1B768000u, 0x1BA74000u, 0x1BA88000u, 0x1A144000u, 0x1B3BC000u};
                                for (const char* p = e; *p;) {
                                    char* end = nullptr;
                                    const unsigned long x = std::strtoul(p, &end, 16);
                                    if (end == p) break;
                                    v.push_back(static_cast<uint32_t>(x) & 0x1FFFFFFFu);
                                    p = (*end == ',') ? end + 1 : end;
                                }
                                return v;
                            }();
                            if (!s_tu.empty()) {
                                static std::mutex s_tuMtx;
                                static std::unordered_set<uint64_t> s_tuSeen;
                                for (uint32_t ti = 0; ti < dc.textureCount && ti < mcla::native::kCpMaxTextureDescriptors; ++ti) {
                                    const uint32_t b = dc.texturePoolVa[ti] & 0x1FFFFFFFu;
                                    static const bool s_tuAllBases = (s_tu.size() == 1u && s_tu[0] == 0xFFFFFFFFu);
                                    if (!s_tuAllBases && std::find(s_tu.begin(), s_tu.end(), b) == s_tu.end()) continue;
                                    const uint64_t k = pipePsHash ^ (uint64_t(b) << 8) ^ ti;
                                    std::lock_guard<std::mutex> lk(s_tuMtx);
                                    static const bool s_tuAll = std::getenv("MCLA_TEXUSE_ALL") != nullptr;
                                    if (s_tuAll) {
                                        if (pipePsHash == 0x101533F473570A4Full) continue;
                                        static std::atomic<uint32_t> s_tuN{0};
                                        if (s_tuN.fetch_add(1, std::memory_order_relaxed) >= 4096u) continue;
                                    } else if (s_tuSeen.size() >= 512 || !s_tuSeen.insert(k).second) {
                                        continue;
                                    }
                                    MCLA_LOG_ERROR("TEXUSE base={:08X} slot={} ps={:016X} vs={:016X} mask={:#x} blend0={:08X} "
                                                   "colorInfo={:08X} depthInfo={:08X} rtBound={} a1={} idx={} prim={} nTex={} vb={:08X} stride={} psProg={:08X} rtBase={} pitch={}",
                                                   b, ti, pipePsHash, pipeVsHash, psi.blendColorMask, psi.blendControl0,
                                                   dc.rasterState.regs[CpSnapshotReg::kCpSnapColorInfo],
                                                   dc.rasterState.regs[CpSnapshotReg::kCpSnapDepthInfo],
                                                   dc.rtBoundMask, opaqueRgbOnly ? 1 : 0, dc.numIndices,
                                                   dc.primitiveTopology, dc.textureCount, dc.vbBase, dc.vbStride,
                                                   dc.psProgram.guestAddr, dc.rtColorInfo & 0x7FFu, dc.rtSurfaceInfo & 0x3FFFu);
                                }
                            }
                        }
                        if (s_charProbe && pipeVsHlsl && CharProbeSkinned(*pipeVsHlsl) &&
                            dc.numIndices >= 30u) {
                            static std::unordered_set<uint64_t> s_cpSeen;
                            const uint64_t kc = (pipeVsHash << 1) ^ pipePsHash;
                            if (s_cpSeen.size() < 512 && s_cpSeen.insert(kc).second) {
                                MCLA_LOG_WARN("CHARPROBE vs={:016X} ps={:016X} idx={} stride={} "
                                              "tex={:08X} nTex={}", pipeVsHash, pipePsHash,
                                              dc.numIndices, dc.vbStride,
                                              dc.textureCount ? dc.texturePoolVa[0] : 0u,
                                              dc.textureCount);
                            }
                        }
                        {
                            static const int s_hv = [] { const char* e = std::getenv("MCLA_HASHVIZ"); return (e && *e) ? std::atoi(e) : -1; }();
                            if (opaqueRgbOnly && !pipePsHlsl->empty()) {
                                static std::unordered_map<uint64_t, std::shared_ptr<const std::string>> s_a1Cache;
                                const uint64_t a1Key = pipePsHlslHash ^ psCacheKey;
                                std::shared_ptr<const std::string> a1Hold;
                                {
                                    std::shared_lock<std::shared_mutex> rlk(s_psCacheMtx);
                                    auto it = s_a1Cache.find(a1Key);
                                    if (it != s_a1Cache.end()) a1Hold = it->second;
                                }
                                if (!a1Hold) {
                                    auto sp = std::make_shared<const std::string>("#define XE_ALPHA1\n" + *pipePsHlsl);
                                    std::unique_lock<std::shared_mutex> wlk(s_psCacheMtx);
                                    auto it = s_a1Cache.find(a1Key);
                                    if (it == s_a1Cache.end()) {
                                        if (s_a1Cache.size() >= 4096) s_a1Cache.clear();
                                        it = s_a1Cache.emplace(a1Key, sp).first;
                                    }
                                    a1Hold = it->second;
                                }
                                pipePsModHold = std::move(a1Hold);
                                pipePsHlsl = pipePsModHold.get();
                                pipePsHlslHash = mixHlslHash64(pipePsHlslHash ? pipePsHlslHash : psCacheKey, 0x4131ull, 1ull);
                            }
                            if (s_hv >= 0 && !pipePsHlsl->empty() && dc.numIndices >= 30) {
                                static std::unordered_map<uint64_t, std::shared_ptr<const std::string>> s_hvCache;
                                const uint64_t hvKey = pipePsHlslHash ^ psCacheKey;
                                std::shared_ptr<const std::string> hvHold;
                                {
                                    std::shared_lock<std::shared_mutex> rlk(s_psCacheMtx);
                                    auto it = s_hvCache.find(hvKey);
                                    if (it != s_hvCache.end()) hvHold = it->second;
                                }
                                if (!hvHold) {
                                    uint64_t d = pipePsHash; for (int i = 0; i < s_hv; ++i) d /= 7;
                                    static const char* kPal[7] = {"1,0,0", "0,1,0", "0,0,1", "0,1,1", "1,0,1", "1,1,0", "1,1,1"};
                                    const uint32_t c = static_cast<uint32_t>(d % 7);
                                    MCLA_LOG_ERROR("HASHVIZ ps={:016X} digit{}={} rgb={}", pipePsHash, s_hv, c, kPal[c]);
                                    auto sp = std::make_shared<const std::string>(
                                        fmt::format("#define XE_HASHVIZ_RGB float3({})\n", kPal[c]) + *pipePsHlsl);
                                    std::unique_lock<std::shared_mutex> wlk(s_psCacheMtx);
                                    auto it = s_hvCache.find(hvKey);
                                    if (it == s_hvCache.end()) {
                                        if (s_hvCache.size() >= 4096) s_hvCache.clear();
                                        it = s_hvCache.emplace(hvKey, sp).first;
                                    }
                                    hvHold = it->second;
                                }
                                pipePsModHold = std::move(hvHold);
                                pipePsHlsl = pipePsModHold.get();
                                pipePsHlslHash = mixHlslHash64(pipePsHlslHash ? pipePsHlslHash : psCacheKey, 0x4856ull, static_cast<uint64_t>(s_hv));
                            }
                        }
                        pipePsPrecompiledAvail = psOut.precompiledAvailable;
                        pipePsPrecompiledHash = psOut.precompiledCacheHash;
                        if (vsOut.hlsl.empty() || (psOut.hlsl.empty() && !depthOnlyNoPs)) {
                            pipeStop = "empty-hlsl";
                            pipeRow();
                            refuse("no-translated-pso", s_cpRefuseNoPso,
                                   "- a stage translated but produced no HLSL. See "
                                   "DRAW-CP-PIPE. NOT drawn on empty source.");
                            break;
                        }

                    }

                    {
                        STALL_STAGE("derive-pso");
                        static const bool s_psoMemoOn = [] { const char* e = std::getenv("MCLA_NO_PSO_MEMO"); return !(e && e[0] == '1'); }();
                        struct PsoMemo {
                            bool valid = false, carries = false, negative = false;
                            uint32_t gen = 0, failGen = 0;
                            uint64_t vsHash = 0, psHash = 0, vsHlsl = 0, psHlsl = 0, decl = 0;
                            uint32_t smpMask = 0;
                            mcla::renderer::PipelineState state{};
                            std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
                            Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
                        };
                        static thread_local PsoMemo s_psoMemo[32];
                        auto& pc = backend_.GetPipelineCache();
                        uint64_t psoSlotH = pipeVsHash ^ (pipePsHash * 0x9E3779B97F4A7C15ULL);
                        psoSlotH ^= (pipeVsHlslHash * 0xBF58476D1CE4E5B9ULL) ^ (pipePsHlslHash * 0x94D049BB133111EBULL);
                        psoSlotH ^= (inputDeclHash * 0xD6E8FEB86659FD93ULL) ^ (static_cast<uint64_t>(inputLayout.size()) * 0x517CC1B727220A95ULL);
                        PsoMemo& psoSlot = s_psoMemo[((psoSlotH ^ (psoSlotH >> 32)) & 31u)];

                        const bool memoOk = s_psoMemoOn && pipeVsHlslHash != 0 && pipePsHlslHash != 0;
                        bool memoHit = false;
                        if (memoOk && psoSlot.valid &&
                            (psoSlot.negative ? (psoSlot.failGen == pc.FailedGeneration())
                                              : (psoSlot.gen == pc.Generation())) &&
                            psoSlot.vsHash == pipeVsHash && psoSlot.psHash == pipePsHash &&
                            psoSlot.vsHlsl == pipeVsHlslHash && psoSlot.psHlsl == pipePsHlslHash &&
                            psoSlot.decl == inputDeclHash && psoSlot.state == derived &&
                            psoSlot.layout.size() == inputLayout.size()) {
                            memoHit = true;
                            for (size_t li = 0; li < inputLayout.size(); ++li) {
                                const D3D12_INPUT_ELEMENT_DESC& a = psoSlot.layout[li];
                                const D3D12_INPUT_ELEMENT_DESC& b = inputLayout[li];
                                if (a.SemanticIndex != b.SemanticIndex || a.Format != b.Format ||
                                    a.AlignedByteOffset != b.AlignedByteOffset || a.InputSlot != b.InputSlot ||
                                    a.InputSlotClass != b.InputSlotClass || a.InstanceDataStepRate != b.InstanceDataStepRate ||
                                    (a.SemanticName != b.SemanticName &&
                                     (!a.SemanticName || !b.SemanticName || std::strcmp(a.SemanticName, b.SemanticName) != 0))) {
                                    memoHit = false;
                                    break;
                                }
                            }
                        }
                        mcla::renderer::PipelineKey key;
                        if (!memoHit) {
                            key = mcla::renderer::ComputePipelineKeyForLayout(
                                pipeVsHash, pipePsHash,
                                pipeVsHlslHash ? pipeVsHlslHash : mcla::renderer::HashShaderBytecode(*pipeVsHlsl),
                                pipePsHlslHash ? pipePsHlslHash : mcla::renderer::HashShaderBytecode(*pipePsHlsl),
                                inputDeclHash, derived,
                                inputLayout);
                        }
                        s_pipePsoRequested.fetch_add(1, std::memory_order_relaxed);

                        static bool s_enablePrecompiledSubstitution = [] {
                            const char* env = std::getenv("MCLA_USE_PRECOMPILED_PSO");
                            return (env != nullptr && env[0] == '1');
                        }();
                        if (s_enablePrecompiledSubstitution &&
                            pipeVsPrecompiledAvail && pipePsPrecompiledAvail) {
                            if (pipeVsPrecompiledHash == 0x015E705A375C3C99ull &&
                                backend_.GetPrecompiledDrawPipeline()) {
                                pipePso = backend_.GetPrecompiledDrawPipeline();
                                desc.usePrecompiledPipeline = true;
                            } else if (backend_.GetPrecompiledTestPipeline()) {
                                pipePso = backend_.GetPrecompiledTestPipeline();
                                desc.usePrecompiledPipeline = true;
                            }
                            if (desc.usePrecompiledPipeline) {
                                static StatCtr<uint32_t> s_substitutions{0};
                                const uint32_t subNo = s_substitutions.fetch_add(1, std::memory_order_relaxed) + 1;
                                if (subNo <= 8 || (subNo % 200) == 0) {
                                    MCLA_LOG_INFO("PRECOMP-PSO-SUBSTITUTED #{} vsHash={:016X} psHash={:016X} -- using precompiled PSO and root signature",
                                                  subNo, pipeVsPrecompiledHash, pipePsPrecompiledHash);
                                }
                            }
                        }
                        auto capturePsoRtvMetadata = [&](const mcla::renderer::PipelineState& state) {
                            desc.psoRtvKnown = true;
                            desc.psoRtvCount = 0;
                            desc.psoRtvMask = 0;
                            for (uint32_t i = 0; i < desc.psoRtvFormats.size(); ++i) {
                                desc.psoRtvFormats[i] = state.targetFormats[i];
                                if (state.targetFormats[i] != DXGI_FORMAT_UNKNOWN) {
                                    ++desc.psoRtvCount;
                                    desc.psoRtvMask |= static_cast<uint8_t>(1u << i);
                                }
                            }
                        };
                        if (!desc.usePrecompiledPipeline) {
                            if (memoHit) {
                                if (psoSlot.negative) {
                                    pipePso.Reset();
                                    pipeHasGeomStage = false;
                                } else {
                                    pipePso = psoSlot.pso;
                                    pipeHasGeomStage = psoSlot.carries;
                                    capturePsoRtvMetadata(derived);
                                    if (psoSlot.smpMask != 0) desc.activeSamplerMask = psoSlot.smpMask;
                                    pc.NoteMemoHit();
                                }
                            } else {

                                const uint32_t gen0 = pc.Generation();
                                const uint32_t failGen0 = pc.FailedGeneration();
                                bool mapHit = false;
                                bool negHit = false;
                                static const long vinylPsoWaitMs = [] {
                                    const char* value = std::getenv("MCLA_VINYL_PSO_WAIT_MS");
                                    return value ? std::clamp(std::strtol(value, nullptr, 10), 0L, 250L) : 0L;
                                }();
                                const uint32_t surfacePitch = dc.rtSurfaceInfo & 0x3FFFu;
                                const bool vinylBake = vinylPsoWaitMs > 0 && dc.rtCaptured &&
                                    (dc.rtColorInfo & 0x7FFu) == 0u &&
                                    (surfacePitch == 560u || surfacePitch == 1040u) &&
                                    ((pipePsHash == 0xB8853F24557D7E96ull && pipeVsHash == 0x281FC53E9D90A4D7ull) ||
                                     (pipePsHash == 0x9648A9F2B40BB7D2ull && pipeVsHash == 0x3263F3DEF3BB5734ull) ||
                                     (pipePsHash == 0x101533F473570A4Full && pipeVsHash == 0x5CFA054D2FD125F8ull));
                                pipePso = pc.GetOrCompile(
                                    key, *pipeVsHlsl, *pipePsHlsl, inputLayout,
                                    "render_thread.cpp:F-716", &pipeHasGeomStage, true, &mapHit, &negHit,
                                    vinylBake ? vinylPsoWaitMs : 0L);
                                if (mapHit && pipePso) capturePsoRtvMetadata(key.state);
                                if (memoOk && mapHit && pipePso) {
                                    psoSlot.valid = true;
                                    psoSlot.negative = false;
                                    psoSlot.carries = pipeHasGeomStage;
                                    psoSlot.gen = gen0;
                                    psoSlot.vsHash = pipeVsHash; psoSlot.psHash = pipePsHash;
                                    psoSlot.vsHlsl = pipeVsHlslHash; psoSlot.psHlsl = pipePsHlslHash;
                                    psoSlot.decl = inputDeclHash;
                                    psoSlot.state = derived;
                                    psoSlot.layout = inputLayout;
                                    psoSlot.pso = pipePso;
                                    const uint32_t sm = pc.SamplerMaskFor(key);
                                    if (sm != 0) desc.activeSamplerMask = sm;
                                    psoSlot.smpMask = sm;
                                } else if (memoOk && negHit && !pipePso) {
                                    psoSlot.valid = true;
                                    psoSlot.negative = true;
                                    psoSlot.carries = false;
                                    psoSlot.failGen = failGen0;
                                    psoSlot.vsHash = pipeVsHash; psoSlot.psHash = pipePsHash;
                                    psoSlot.vsHlsl = pipeVsHlslHash; psoSlot.psHlsl = pipePsHlslHash;
                                    psoSlot.decl = inputDeclHash;
                                    psoSlot.state = derived;
                                    psoSlot.layout = inputLayout;
                                    psoSlot.pso.Reset();
                                } else {
                                    psoSlot.valid = false;
                                }
                            }
                        }
                        if (!pipePso) {
                            pipeStop = "pso-refused";
                            pipeRow();
                            s_pipePsoNull.fetch_add(1, std::memory_order_relaxed);
                            s_cpRefuseNoPso.fetch_add(1, std::memory_order_relaxed);
                            refuse("no-translated-pso", s_cpRefuseNoPso,
                                   "- the key was built from the guest's own "
                                   "translated shaders and input layout and "
                                   "GetOrCompile returned null, so its own refusal "
                                   "counters and names are the authority. NOT drawn "
                                   "on the fallback: that PSO has no geometry stage "
                                   "and no guest layout.");
                            break;
                        }
                        if (pipeHasGeomStage) {
                            s_pipePsoCarriesGeomStage.fetch_add(1,
                                                                std::memory_order_relaxed);
                        }
                    }
                }
            }

            desc.xenosPrimType = dc.primitiveTopology;

            if (!D3D12Backend::MapXenosPrimType(
                (rectCpuExpanded || quadCpuExpanded) ? 0x04u : dc.primitiveTopology,
                                                 desc.topology,
                                                 pipeHasGeomStage)) {

                if (dc.primitiveTopology == 0x08u) {
                    refuse("prim-rect-list", s_cpRefusePrimRect,
                           "- xenos::PrimitiveType::kRectangleList (xenos.h:53): 3 "
                             "vertices per rectangle, expanded by the reference to a "
                             "two-triangle strip IN THE VERTEX SHADER "
                             "(primitive_processor.cc:392-398, :449-457). NOT "
                             "substituted with a triangle list, which would draw one "
                             "of the rectangle's two triangles.");
                } else {
                    refuse("prim-unmappable", s_cpRefusePrimOther,
                           "- D3D12 has no topology for this Xenos prim_type; see "
                             "MapXenosPrimType (src/d3d12_backend.cpp:265-319).");
                }
                break;
            }
            s_cpTopologyAssigned.fetch_add(1, std::memory_order_relaxed);

            meta.vertexCount = vertexCount;
            meta.tcCount = tc.count;
            meta.tcMaxIndex = tc.maxIndex;
            meta.pipeVsCodeBytes = pipeVsCodeBytes;
            meta.pipePsCodeBytes = pipePsCodeBytes;
            meta.pipeVsElements = pipeVsElements;
            meta.pipeVsInstructions = pipeVsInstructions;
            meta.pipeVsInterpolants = pipeVsInterpolants;
            meta.pipeVsHash = pipeVsHash;
            meta.pipePsHash = pipePsHash;
            meta.pipeVsSrc = pipeVsSrc;
            meta.pipePsSrc = pipePsSrc;
            meta.pipeTrStage = pipeTrStage;
            meta.pipeVsHlslSize = pipeVsHlsl->size();
            meta.pipePsHlslSize = pipePsHlsl->size();
            meta.inputDeclHash = inputDeclHash;
            meta.pipeColorFormatCode = pipeColorFormatCode;
            meta.pipeColorFormatDxgi = pipeColorFormatDxgi;
            meta.pipeRsPresent = pipeRsPresent;
            meta.pipeTranslateError = pipeTranslateError;
            prep.hasGeometryStage = pipeHasGeomStage;
            desc.psoRtvFormat = pipeColorFormatDxgi;
            desc.psoPath = 2;
            desc.psProgramHash = pipePsHash;
                {
                    static const bool s_vt = std::getenv("MCLA_TEMP_VINYL_TRACE") != nullptr;
                    static std::atomic<uint32_t> s_vtc{0};
                    if (s_vt && desc.psProgramHash == 0x9648A9F2B40BB7D2ull && s_vtc.fetch_add(1) < 6)
                        MCLA_LOG_ERROR("VINYL-RASTER su={:08X} vte={:08X} clip={:08X} ys={:.3f} yo={:.3f} xs={:.3f} xo={:.3f} yflip={}",
                                       dc.rasterState.regs[CpSnapshotReg::kCpSnapPaSuScModeCntl], dc.rasterState.regs[CpSnapshotReg::kCpSnapPaClVteCntl], dc.rasterState.regs[CpSnapshotReg::kCpSnapPaClipCntl], vpYs, vpYo, vpXs, vpXo, vpYFlipped ? 1 : 0);
                }
            desc.vsProgramHash = pipeVsHash;
            desc.guestBlendControl0 = dc.rasterState.regs[CpSnapshotReg::kCpSnapBlendControl0];
            desc.guestColorMask = dc.rasterState.regs[CpSnapshotReg::kCpSnapColorMask];
            desc.guestDepthControl = dc.rasterState.regs[CpSnapshotReg::kCpSnapDepthControl];
            if (D3D12Backend::F9Active() && pipePsHlsl)
                desc.f9PsSource = D3D12Backend::F9NotePsHlsl(pipePsHash, *pipePsHlsl);
            prep.pipePso = pipePso;
            prep.pso = pipePso.Get();
            prep.FinalizeDescPointers();
            prep.valid = true;
    } while (false);
}

void RenderThread::FinalizeDrawAccounting(const RenderCommand& cmd,
                                          const D3D12Backend::PreparedDraw& prep,
                                          const DrawStage1Meta& meta,
                                          bool beganFrame,
                                          bool drew,
                                          bool cpIssuedDrawCall) {
    const auto& dc = std::get<DrawCapturedCommand>(cmd.data);
    const uint32_t n = static_cast<uint32_t>(prep.drawSeq);
    const uint32_t primSlot = meta.primSlot;
    const uint32_t vertexCount = meta.vertexCount;
    const bool indexed = meta.indexed;
    const uint64_t pipeVsHash = meta.pipeVsHash, pipePsHash = meta.pipePsHash;
    const uint32_t pipeColorFormatCode = meta.pipeColorFormatCode, pipeColorFormatDxgi = meta.pipeColorFormatDxgi, pipeRsPresent = meta.pipeRsPresent;
    const auto& desc = prep.desc;
    auto& guestMem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)drew; (void)vertexCount; (void)pipeVsHash; (void)pipePsHash; (void)guestMem; (void)desc;

    static const bool s_skyDraw = [] {
        const char* e = std::getenv("MCLA_TEMP_SKYDRAW");
        return e && e[0] == '1';
    }();
    if (s_skyDraw) {
        static std::atomic<uint32_t> s_skyGateCalls{0}, s_skyBail{0};
        const uint32_t g = s_skyGateCalls.fetch_add(1) + 1u;
        if (g == 1u) MCLA_LOG_ERROR("SKY-GATE active");
        if (!(drew && pipeVsHash != 0u && desc.guestConstBytes != nullptr &&
              desc.guestConstBytesSize >= 192u && dc.vbStride >= 12u && dc.vbSize >= dc.vbStride)) {
            const uint32_t b = s_skyBail.fetch_add(1) + 1u;
            if (b <= 2u) MCLA_LOG_ERROR("SKY-BAIL #{} drew={} vs={:016X} cb={} cbSize={} stride={} vbSize={}",
                                       b, drew ? 1 : 0, pipeVsHash, desc.guestConstBytes ? 1 : 0,
                                       desc.guestConstBytesSize, dc.vbStride, dc.vbSize);
        }
    }
    if (s_skyDraw && drew && pipeVsHash != 0u && desc.guestConstBytes != nullptr &&
        desc.guestConstBytesSize >= 192u && dc.vbStride >= 12u && dc.vbSize >= dc.vbStride) {
        const uint8_t* cb = static_cast<const uint8_t*>(desc.guestConstBytes);
        float cm[16];
        auto beF = [](const uint8_t* p) {
            const uint32_t u = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                               (uint32_t(p[2]) << 8) | p[3];
            float f; std::memcpy(&f, &u, 4); return f;
        };
        for (int k = 0; k < 16; ++k) cm[k] = beF(cb + 128u + size_t(k) * 4u);
        const uint32_t stride = dc.vbStride;
        const uint32_t nv = std::min<uint32_t>(dc.vbSize / stride, 2048u);
        std::vector<uint8_t> vbBuf(size_t(nv) * stride);
        if (guestMem.ReadBytes(dc.vbBase, vbBuf.data(), vbBuf.size())) {
            auto pos = [&](uint32_t v, float p[3]) -> bool {
                if (v >= nv) return false;
                const uint8_t* q = vbBuf.data() + size_t(v) * stride;
                for (int c = 0; c < 3; ++c) p[c] = beF(q + size_t(c) * 4u);
                return true;
            };
            std::vector<uint8_t> ibBuf;
            if (dc.ibBase && dc.ibSize && dc.ibSize <= (1u << 22)) {
                ibBuf.resize(dc.ibSize);
                if (!guestMem.ReadBytes(dc.ibBase, ibBuf.data(), ibBuf.size())) ibBuf.clear();
            }

            static const bool s_dumpAll = [] {
                const char* e = std::getenv("MCLA_TEMP_DUMP_ALLDRAWS");
                return e && e[0] == '1';
            }();
            static std::unordered_map<uint64_t, uint32_t> s_dumpedPerVs;

            static const uint32_t s_dumpCap = [] {
                const char* e = std::getenv("MCLA_TEMP_DUMP_CAP");
                const unsigned long v = e ? std::strtoul(e, nullptr, 10) : 0;
                return v ? static_cast<uint32_t>(v) : 8u;
            }();
            if (s_dumpAll && s_dumpedPerVs[pipeVsHash]++ < s_dumpCap) {
                std::filesystem::create_directories("replay2");
                char fn[160];
                const auto wr = [&](const char* ext, const void* p, size_t len) {
                    std::snprintf(fn, sizeof fn, "replay2/d%05u_%016llX.%s", n,
                                  (unsigned long long)pipeVsHash, ext);
                    if (std::FILE* f = std::fopen(fn, "wb")) {
                        std::fwrite(p, 1, len, f); std::fclose(f);
                    }
                };

                std::vector<uint8_t> hostVb(vbBuf.size());
                for (size_t i = 0; i + 3u < vbBuf.size(); i += 4u) {
                    hostVb[i] = vbBuf[i + 3]; hostVb[i + 1] = vbBuf[i + 2];
                    hostVb[i + 2] = vbBuf[i + 1]; hostVb[i + 3] = vbBuf[i];
                }
                wr("vb", hostVb.data(), hostVb.size());
                wr("ib", ibBuf.data(), ibBuf.size());
                wr("cb", cb, std::min<size_t>(desc.guestConstBytesSize, 4096u));
                char txt[512];
                const int tn = std::snprintf(txt, sizeof txt,
                    "di=%u prim=%u nIdx=%u ibFmt=%u ibSwap=%u idxOff=%u stride=%u vbSize=%u frame=%08X ps=%016llX\n",
                    n, dc.primitiveTopology, dc.numIndices, dc.ibFmt, dc.ibSwap, dc.idxOffset,
                    dc.vbStride, dc.vbSize, dc.frameId, (unsigned long long)pipePsHash);
                wr("txt", txt, size_t(std::max(tn, 0)));

                {
                    std::string tex;
                    for (uint32_t gi = 0; gi < desc.guestTextureCount && desc.guestTextures; ++gi) {
                        const D3D12Backend::GuestTextureEntry& ge = desc.guestTextures[gi];
                        const uint8_t* b = ge.descriptorBytes;
                        const uint32_t d1 = (uint32_t(b[4]) << 24) | (uint32_t(b[5]) << 16) |
                                            (uint32_t(b[6]) << 8) | b[7];
                        const uint32_t d2 = (uint32_t(b[8]) << 24) | (uint32_t(b[9]) << 16) |
                                            (uint32_t(b[10]) << 8) | b[11];
                        tex += fmt::format("{:08X}/fmt{:02X};", d1 & 0xFFFFF000u, d1 & 0x3Fu);
                        (void)d2;
                    }
                    MCLA_LOG_ERROR("TEMP-TEXBIND draw={} ps={:016X} tex={}", n,
                                   (unsigned long long)pipePsHash, tex);
                }
            }
            auto indexAt = [&](uint32_t i) -> uint32_t {
                if (ibBuf.empty()) return i;
                if (dc.ibFmt == 0u && ibBuf.size() >= size_t(i) * 2u + 2u)
                    return (uint32_t(ibBuf[size_t(i) * 2u]) << 8) | ibBuf[size_t(i) * 2u + 1u];
                if (dc.ibFmt == 1u && ibBuf.size() >= size_t(i) * 4u + 4u) {
                    const uint8_t* q = ibBuf.data() + size_t(i) * 4u;
                    return (uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) |
                           (uint32_t(q[2]) << 8) | q[3];
                }
                return i;
            };
            uint32_t skyTris = 0, tested = 0;
            float hiNy = -1e30f, hiNx = -1e30f, loNx = 1e30f;
            const uint32_t ni = std::min<uint32_t>(dc.numIndices, 6000u);
            for (uint32_t t = 0u; t + 2u < ni; t += 3u) {
                float p[3][4];
                bool ok = true;
                for (uint32_t k = 0u; k < 3u; ++k) {
                    float v[3] = {0, 0, 0};
                    if (!pos(indexAt(t + k), v)) { ok = false; break; }
                    for (int c = 0; c < 4; ++c)
                        p[k][c] = v[0] * cm[c] + v[1] * cm[4 + c] + v[2] * cm[8 + c] + cm[12 + c];
                    if (p[k][3] <= 0.0001f) ok = false;
                }
                if (!ok) continue;
                ++tested;
                for (uint32_t k = 0u; k < 3u; ++k) {
                    const float nx = p[k][0] / p[k][3], ny = p[k][1] / p[k][3];
                    hiNy = std::max(hiNy, ny); hiNx = std::max(hiNx, nx); loNx = std::min(loNx, nx);
                    if (ny > 0.25f) ++skyTris;
                }
            }
            if (tested) {

                static std::atomic<uint32_t> s_skyTested{0};
                const uint32_t q = s_skyTested.fetch_add(1) + 1u;
                if (q <= 8u || (q % 2000u) == 0u)
                    MCLA_LOG_ERROR("SKY-CTRL #{} draw={} vs={:016X} tested={} hiNy={:.3f} nx=[{:.2f},{:.2f}]",
                                  q, n, pipeVsHash, tested, hiNy, loNx, hiNx);
            }
            if (tested && skyTris) {
                static std::atomic<uint32_t> s_skyRows{0};
                const uint32_t r = s_skyRows.fetch_add(1) + 1u;
                if (r <= 20u || (r % 500u) == 0u)
                    MCLA_LOG_ERROR("SKY-DRAW #{} draw={} vs={:016X} ps={:016X} skyVerts={}/{} "
                                  "hiNy={:.3f} nx=[{:.2f},{:.2f}] vb={:08X}/{} nIdx={} rt={:08X}",
                                  r, n, pipeVsHash, pipePsHash, skyTris, tested * 3u,
                                  hiNy, loNx, hiNx, dc.vbBase, dc.vbSize, dc.numIndices,
                                  dc.rtColorInfo);
            }
        }
    }
    const char* pipeStop = "none";
    {
        if (!beganFrame) {
            pipeStop = "begin-frame-false";
        } else if (cpIssuedDrawCall) {
            pipeStop = "drawn";
        } else {
            pipeStop = prep.pso ? "draw-refused" : "no-pso-at-draw";
            LogPipeRow(dc, prep, meta, pipeStop);
        }
                const uint32_t in = s_cpIssuedLogged.fetch_add(
                                        1, std::memory_order_relaxed) + 1u;
                if (in <= 8u || (in % 20000u) == 0u) {
                    MCLA_LOG_WARN(
                        "DRAW-CP-ISSUED #{} draw={} beginFrame={} drawCall={} "
                        "returned={} pso={} | colorFormatCode={} "
                        "colorFormatDxgi={} rsPresent={:08X} -- "
                        "colorFormatDxgi is what the PSO's RTVFormats[0] was "
                        "built from; compare it with D3D12-RTV-FORMAT, the "
                        "format of the render target actually bound. A "
                        "disagreement rasterizes nothing without an error.",
                        in, n, beganFrame ? 1 : 0,
                        (beganFrame && prep.pso) ? 1 : 0, drew ? 1 : 0,
                        prep.pso ? 1u : 0u, pipeColorFormatCode,
                        pipeColorFormatDxgi, pipeRsPresent);
                }

                const uint32_t boundRtvDxgi = backend_.BoundRtvFormat();
                if (in <= 8u || (in % 20000u) == 0u) {
                    MCLA_LOG_WARN(
                        "CP-COLORFMT-VSRTV #{} draw={} psoRtvDxgi={} boundRtvDxgi={} "
                        "agree={} boundSet={} colorFormatCode={} | psoRtvDxgi is "
                        "MapXenosColorFormatToDxgi(colorFormatCode) -- the value "
                        "renderer/pipeline_cache.cpp put in RTVFormats[0]; "
                        "boundRtvDxgi is the backend's D3D12-RTV-FORMAT value, "
                        "read off the bound back buffer's own descriptor. "
                        "boundSet=0 means no render target has been bound yet, so "
                        "no comparison is possible and agree is reported 0, NOT as "
                        "a match. psoRtvDxgi=28 is R8G8B8A8_UNORM.",
                        in, n, pipeColorFormatDxgi, boundRtvDxgi,
                        (boundRtvDxgi != 0 && boundRtvDxgi == pipeColorFormatDxgi)
                            ? 1 : 0,
                        (boundRtvDxgi != 0) ? 1u : 0u, pipeColorFormatCode);
                }
            }

            if (cpIssuedDrawCall) {
                s_1sDrawn[primSlot].fetch_add(1, std::memory_order_relaxed);
                {
                }

                const uint32_t dn =
                    s_cpDrawn.fetch_add(1, std::memory_order_relaxed) + 1;
                if (dn <= 8 || (dn % 20000) == 0) {
                    MCLA_LOG_DEBUG("TEMP-DRAW-DRAWN #{} prim={} topo={} vertices={} "
                                   "indexed={} stride={}",
                                   dn, dc.primitiveTopology,
                                   static_cast<uint32_t>(desc.topology), vertexCount,
                                   indexed ? 1u : 0u, dc.vbStride);

                    MCLA_LOG_INFO("DRAW-CP-DRAWN #{} prim={} topo={} vertices={} "
                                  "indexed={} indices={} maxIndex={} fmt=vf{}:dxgi{}:{}B "
                                  "stride={} descs={}/{}",
                                  dn, dc.primitiveTopology,
                                  static_cast<uint32_t>(desc.topology), vertexCount,
                                  indexed ? 1u : 0u, indexed ? meta.tcCount : 0u,
                                  indexed ? meta.tcMaxIndex : 0u, dc.vbFormat.xenos,
                                  dc.vbFormat.dxgi, dc.vbFormat.bytes, dc.vbStride,
                                  dc.vbFullCount, dc.vbDescCount);
                }
            } else {
                s_1sSkipped[primSlot].fetch_add(1, std::memory_order_relaxed);
                static StatCtr<uint32_t> s_drawSkipped{0};
                const uint32_t sn = s_drawSkipped.fetch_add(1, std::memory_order_relaxed) + 1;
                if (sn <= 8 || (sn % 200) == 0) {
                    MCLA_LOG_DEBUG("TEMP-DRAW-SKIPPED #{} pipeStop={}", sn, pipeStop);
                }

                const uint32_t sk =
                    s_cpDrawnSkipped.fetch_add(1, std::memory_order_relaxed) + 1;
                if (sk <= 8 || (sk % 200) == 0) {
                    MCLA_LOG_WARN(
                        "DRAW-CP-DRAWN-SKIPPED #{} draw={} stop={} beganFrame={} "
                        "issuedDrawCall=0 pso={} drawnTotal={} | this command "
                        "reached the draw site and NO draw call was recorded, so "
                        "it is deliberately NOT counted in DRAW-CP-DRAWN and NOT "
                        "in DRAW-CP-CENSUS drawn=. stop=begin-frame-false is the "
                        "backend gate (D3D12-BEGINFRAME-REFUSE names which exit); "
                        "stop=draw-refused is inside the draw body "
                        "(D3D12-DRAW-RETURN names which gate); "
                        "stop=no-pso-at-draw means there was no PSO to draw with.",
                        sk, n, pipeStop, cpIssuedDrawCall ? 1 : 0,
                        prep.pso ? 1u : 0u,
                        s_cpDrawn.load(std::memory_order_relaxed));
                }
            }
            if (std::strcmp(pipeStop, "drawn") == 0) LogPipeRow(dc, prep, meta, pipeStop);

            if (backend_.RenderThreadPixelsValid()) {
                const uint64_t blackNb = backend_.RenderThreadNonBlackPixels();
                const uint64_t blackTot = backend_.RenderPixelCensusTotal();
                if (backend_.PresentedFrames() > 2000u && blackTot >= 100000u &&
                    blackNb * 100ull < blackTot * 25ull) {
                    static std::atomic<bool> s_f9Armed{false};
                    if (!s_f9Armed.exchange(true))
                        backend_.F9RequestCapture(0.5f, 0.5f);
                    static std::atomic<uint32_t> s_blackDraw{0};
                    const uint32_t bd = s_blackDraw.fetch_add(1, std::memory_order_relaxed) + 1u;
                    if (bd <= 80u)
                        MCLA_LOG_WARN("P0-BLACK-DRAW #{} draw={} seq={} prim={} topo={} idx={} count={} verts={} vb={:08X}+{}B stride={} vs={:08X} ps={:08X} rtBase={} pitch={} nonBlack={}/{} present={}",
                                      bd, n, dc.cpSeq, dc.primitiveTopology, static_cast<uint32_t>(desc.topology),
                                      indexed ? 1u : 0u, indexed ? meta.tcCount : 0u, vertexCount,
                                      dc.vbBase, dc.vbSize, dc.vbStride, dc.vsProgram.guestAddr, dc.psProgram.guestAddr,
                                      dc.rtColorInfo & 0x7FFu, dc.rtSurfaceInfo & 0x3FFFu,
                                      blackNb, blackTot, backend_.PresentedFrames());
                }
                static StatCtr<uint32_t> pixelRow{0};
                const uint32_t prn = pixelRow.fetch_add(1, std::memory_order_relaxed) + 1u;
                if (prn <= 8u || (prn % 200u) == 0u) {
                    MCLA_LOG_WARN(
                        "DRAW-CP-PIXEL #{} draw={} rgba=({},{},{},{}) at ({},{}) "
                        "rowPitch={} | nonBlack={}/{} ({:.4f}%) maxChannel={} "
                        "meanChannel={:.4f} readbacks={} -- a sample of the "
                        "surface THIS draw wrote, timestamped after DRAW-CP-DRAWN. "
                        "PRESENT-FB samples the guest's linear surface at present "
                        "time and, in build/w699.log, every one of its rows "
                        "predated every draw; this one cannot. Read the value, not "
                        "the presence of the row: rgba is a single probe at the "
                        "viewport centre, and rgb=0,0,0 with alpha=255 is a real "
                        "black frame, not a missing sample. Pair with "
                        "D3D12-DRAW-PIXEL, which is the same measurement one layer "
                        "down where the copy and the Map happen.",
                        prn, n, backend_.RenderThreadPixelR(), backend_.RenderThreadPixelG(),
                        backend_.RenderThreadPixelB(), backend_.RenderThreadPixelA(),
                        backend_.RenderThreadPixelX(), backend_.RenderThreadPixelY(),
                        backend_.RenderThreadPixelRowPitch(),
                        backend_.RenderThreadNonBlackPixels(),
                        backend_.RenderPixelCensusTotal(),
                        backend_.RenderPixelCensusTotal()
                            ? (100.0 * static_cast<double>(backend_.RenderThreadNonBlackPixels()) /
                               static_cast<double>(backend_.RenderPixelCensusTotal()))
                            : 0.0,
                        backend_.RenderThreadMaxChannel(),
                        backend_.RenderThreadMeanChannel(),
                        backend_.DrawReadbackCompletions());
                }
            }
}

void RenderThread::ExecuteDrawBurst(const std::vector<RenderCommand>& burst) {
    static const bool s_noMtPrep = [] {
        const char* e = std::getenv("MCLA_NO_MT_PREP");
        return e && e[0] == '1';
    }();
    mcla::renderer::ClipDisableRescaleConstants rescale{};
    const uint32_t cfgW = D3D12Backend::ConfiguredMtWorkerCount();
    const uint32_t recW = backend_.MtRecorderCount();
    const uint32_t maxW = std::min(cfgW, recW);
    bool allDraws = true;
    for (const RenderCommand& cmd : burst) {
        if (cmd.type != RenderCommand::DRAW_CAPTURED) {
            allDraws = false;
            break;
        }
    }
    if (s_noMtPrep || !d3d12Initialized_ || !burstScratch_ || !allDraws ||
        burst.size() < 8u || maxW <= 1u ||
        !mcla::renderer::QueryClipDisableRescale(&rescale) || !rescale.valid) {
        for (const RenderCommand& cmd : burst) {
            if (cmd.type == RenderCommand::DRAW_CAPTURED) processCommand(cmd);
            else { STALL_STAGE("other-cmd"); processCommand(cmd); }
        }
        return;
    }

    const size_t N = burst.size();
    (void)HarvestWriteWatchForRenderThread();

    BurstScratch& bs = *burstScratch_;
    bs.prep.resize(N);
    bs.meta.resize(N);
    bs.mtOk.assign(N, 0u);
    bs.mtRun.clear();

    const uint32_t baseSeq = g_stage1DrawCount.fetch_add(static_cast<uint32_t>(N), std::memory_order_relaxed);

    const uint32_t stage1W = std::min<uint32_t>(maxW, static_cast<uint32_t>(N));
    bs.EnsureWorkers(maxW);

    STALL_STAGE("stage1-end");
    {
        std::atomic<size_t> nextIdx{0};
        bs.DispatchWorkers(stage1W, [&](uint32_t ) {
            for (;;) {
                const size_t idx = nextIdx.fetch_add(1u, std::memory_order_relaxed);
                if (idx >= N) break;
                auto& prep = bs.prep[idx];
                auto& meta = bs.meta[idx];
                prep.ResetForReuse();
                meta.Reset();
                prep.drawSeq = static_cast<uint64_t>(baseSeq) + static_cast<uint64_t>(idx) + 1ull;
                PrepareDrawStage1(burst[idx], prep, meta);
            }
        });
    }

    if (!backend_.BeginBurstSession()) {
        for (size_t i = 0u; i < N; ++i) {
            if (!bs.prep[i].valid || bs.prep[i].foldedClearRect) continue;
            FinalizeDrawAccounting(burst[i], bs.prep[i], bs.meta[i], false, false, false);
        }
        return;
    }

    static const bool s_hideLegals = [] {
        const char* e = std::getenv("MCLA_HIDE_LEGALS");
        return e && e[0] == '1';
    }();
    auto isLegalGlyphDraw = [&](size_t idx) -> bool {
        return s_hideLegals && bs.meta[idx].pipeVsHash == 0x1A5B2B313B294EAEull;
    };
    auto runSerialOne = [&](size_t idx) {
        if (isLegalGlyphDraw(idx)) {
            static std::atomic<uint32_t> s_legalDropped{0};
            const uint32_t k = s_legalDropped.fetch_add(1) + 1u;
            if (k <= 8u || (k % 1000u) == 0u)
                MCLA_LOG_ERROR("LEGALS-DROP #{} draw={} (legal glyph VS, MCLA_HIDE_LEGALS=1)", k, idx);
            FinalizeDrawAccounting(burst[idx], bs.prep[idx], bs.meta[idx], false, false, false);
            return;
        }
        STALL_STAGE("drawcall");
        const uint64_t cpDrawCallsBefore = backend_.Stats().drawsIssued;
        const bool beganFrame = backend_.BeginFrameForDraw();
        const bool drew = beganFrame
            ? backend_.DrawDynamicMeshWithPipeline(bs.prep[idx].desc, bs.prep[idx].pso)
            : false;
        const bool cpIssuedDrawCall =
            beganFrame && (backend_.Stats().drawsIssued != cpDrawCallsBefore);
        FinalizeDrawAccounting(burst[idx], bs.prep[idx], bs.meta[idx], beganFrame, drew, cpIssuedDrawCall);
    };

    auto alignUp256 = [](size_t v) -> size_t { return (v + 255ull) & ~size_t(255ull); };

    auto flushMtBatch = [&]() {
        const size_t M = bs.mtRun.size();
        if (M == 0u) return;

        static const size_t s_mtRecThreshold = []() -> size_t {
            if (const char* e = std::getenv("MCLA_MT_RECORD"); e && e[0] == '1') return 8u;
            return 64u;
        }();
        const uint32_t recCount = std::min<uint32_t>(maxW, static_cast<uint32_t>(M));

        bool useMt = (M >= s_mtRecThreshold && recCount >= 2u) && !D3D12Backend::F9Active();
        if (useMt) {
            for (uint32_t r = 0u; r < recCount; ++r) {
                const D3D12Backend::DrawRecorder* rec = backend_.MtRecorder(r);
                if (!rec || !rec->listOpen) {
                    useMt = false;
                    break;
                }
                const size_t beg = (static_cast<size_t>(r) * M) / recCount;
                const size_t end = (static_cast<size_t>(r + 1u) * M) / recCount;
                size_t estUp = 0u;
                uint32_t estSrv = 0u;
                for (size_t k = beg; k < end; ++k) {
                    const auto& p = bs.prep[bs.mtRun[k]];
                    const auto& d = p.desc;
                    const uint32_t sc = (d.streamCount > 0u && d.streamCount <= 4u) ? d.streamCount : 1u;
                    for (uint32_t s = 0u; s < sc; ++s) {
                        if (d.residentVbGpu[s] == 0u) {
                            const uint32_t sz = (d.streamCount > 0u) ? d.streams[s].bytesSize : d.vertexBytesSize;
                            if (sz > 0u) estUp += alignUp256(sz);
                        }
                    }
                    if (d.indexed && d.residentIbGpu == 0u && d.cachedIndexGpu == 0u && d.indexBytesSize > 0u) {
                        estUp += alignUp256(d.indexBytesSize);
                    }
                    if (p.vsConstBytesSize > 0u) estUp += 4352u;
                    if (p.psConstBytesSize > 0u) estUp += 4352u;
                    if (p.bindTextures) ++estSrv;
                }
                if (rec->uploadOffset + estUp > rec->uploadSubRegionSize ||
                    rec->srvRingOffset + estSrv > rec->srvRingTables) {
                    useMt = false;
                    break;
                }
            }
        }

        if (!useMt) {
            for (size_t idx : bs.mtRun) {
                runSerialOne(idx);
            }
            bs.mtRun.clear();
            return;
        }

        STALL_STAGE("stage3");
        bs.DispatchWorkers(recCount, [&](uint32_t wi) {
            D3D12Backend::DrawRecorder* rec = backend_.MtRecorder(wi);
            const size_t beg = (static_cast<size_t>(wi) * M) / recCount;
            const size_t end = (static_cast<size_t>(wi + 1u) * M) / recCount;
            for (size_t k = beg; k < end; ++k) {
                const size_t idx = bs.mtRun[k];
                bs.mtOk[idx] = isLegalGlyphDraw(idx)
                    ? 0u
                    : (backend_.DrawPreparedStage3(bs.prep[idx], *rec) ? 1u : 0u);
            }
        });
        (void)backend_.FlushActiveCommandLists();
        for (size_t idx : bs.mtRun) {
            const bool ok = (bs.mtOk[idx] != 0u);
            FinalizeDrawAccounting(burst[idx], bs.prep[idx], bs.meta[idx], true, ok, ok);
        }
        bs.mtRun.clear();
    };

    bool passActive = false;
    uint64_t curRtKey = 0u;
    uint64_t curDsKey = 0u;
    uint32_t curGuestH = 0u;

    for (size_t i = 0u; i < N; ++i) {
        auto& p = bs.prep[i];
        if (!p.valid) continue;

        if (p.foldedClearRect) {
            flushMtBatch();
            passActive = false;
            STALL_STAGE("drawcall");
            if (backend_.ExecuteFoldedClearRect(p)) {
                s_1sDrawn[bs.meta[i].primSlot].fetch_add(1, std::memory_order_relaxed);
                s_cpDrawn.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }

        const uint32_t sc = (p.desc.streamCount > 0u && p.desc.streamCount <= 4u) ? p.desc.streamCount : 1u;
        for (uint32_t s = 0u; s < sc; ++s) {
            if (p.vbCleanHit[s] || p.vbCheckPersistent[s]) {
                const void* vp = (s == 0u) ? (p.vb.empty() ? nullptr : p.vb.data())
                                           : (p.vbStreamsExtra[s - 1u].empty() ? nullptr : p.vbStreamsExtra[s - 1u].data());
                const uint32_t vsz = p.vbCleanHit[s]
                    ? p.desc.residentVbBytes[s]
                    : ((s == 0u) ? static_cast<uint32_t>(p.vb.size())
                                 : static_cast<uint32_t>(p.vbStreamsExtra[s - 1u].size()));
                const D3D12_GPU_VIRTUAL_ADDRESS gva = ResolveOrPromoteR1Geo(
                    backend_, p.vbPersistentKey[s], p.vbContentHash[s],
                    vp, vsz, p.streamStrides[s],
                    D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    p.vbBasePage[s], p.vbPageCount[s], p.vbEpochSnap[s],
                    0u, p.vbCleanHit[s]);
                if (gva != 0u) {
                    p.desc.residentVbGpu[s] = gva;
                    p.desc.residentVbBytes[s] = p.vbCleanHit[s] ? p.desc.residentVbBytes[s] : vsz;
                    p.desc.residentVbStride[s] = p.streamStrides[s];
                } else if (p.vbCleanHit[s]) {
                    p.desc.residentVbGpu[s] = 0u;
                }
            }
        }
        if (p.desc.indexed && (p.ibCleanHit || p.ibCheckPersistent)) {
            const uint32_t isz = p.ibCleanHit ? p.desc.residentIbBytes
                                              : static_cast<uint32_t>(p.ib.size());
            const D3D12_GPU_VIRTUAL_ADDRESS igva = ResolveOrPromoteR1Geo(
                backend_, p.ibPersistentKey, p.ibContentHash,
                p.ib.empty() ? nullptr : p.ib.data(),
                isz, 0u, D3D12_RESOURCE_STATE_INDEX_BUFFER,
                p.ibBasePage, p.ibPageCount, p.ibEpochSnap,
                bs.meta[i].tcMaxIndex, p.ibCleanHit);
            if (igva != 0u) {
                p.desc.residentIbGpu = igva;
                p.desc.residentIbBytes = isz;
            } else if (p.ibCleanHit) {
                p.desc.residentIbGpu = 0u;
            }
        }

        uint64_t rtKey = 0u, dsKey = 0u;
        uint32_t guestH = 0u;
        backend_.ComputeGuestPassKeys(p.desc, rtKey, dsKey, guestH);

        if (!passActive || rtKey != curRtKey || dsKey != curDsKey || guestH != curGuestH) {
            flushMtBatch();
            curRtKey = rtKey;
            curDsKey = dsKey;
            curGuestH = guestH;
            passActive = backend_.BeginPreparedPass(p.desc, guestH);
        }

        if (passActive && !p.desc.usePrecompiledPipeline) {
            (void)backend_.PrepareDrawStage2(p);
        }

        if (!passActive || !p.stage2Ready || p.forceMainThread || p.desc.usePrecompiledPipeline) {
            flushMtBatch();
            passActive = false;
            runSerialOne(i);
            continue;
        }

        bs.mtRun.push_back(i);
    }

    flushMtBatch();
}

void RenderThread::RunTwoStage() {
    ring2_ = std::make_unique<TwoStageRing>();
    TwoStageRing& r = *ring2_;
    MCLA_LOG_WARN("RENDER-2STAGE on: prep thread + record thread, ring={} slots (off: MCLA_NO_RENDER_2STAGE=1)",
                  TwoStageRing::kSlots);
    const char* batchRelease = std::getenv("MCLA_QUEUE_BATCH_RELEASE");
    const size_t releaseLimit = batchRelease && batchRelease[0] == '1' ? 8u : 1u;
    prepThread_ = std::thread(&RenderThread::PrepThreadMain, this);
    for (uint64_t t = 0;;) {
        STALL_STAGE("record-head-wait");
        TwoStageRing::WaitAtLeast(r.head, t + 1u);
        const uint64_t ready = releaseLimit == 1u ? t + 1u : r.head.v.load(std::memory_order_acquire);
        size_t done = 0;
        do {
            TwoStageRing::Slot& s = r.slots[(t + done) % TwoStageRing::kSlots];
            if (s.kind == TwoStageRing::kStop || (done != 0u && s.kind == TwoStageRing::kCmd)) break;
            if (s.kind == TwoStageRing::kDraw) {
                if (TwoStageRing::EarlyPublish()) {
                    STALL_STAGE("record-draw-wait");
                    static std::atomic<uint32_t> roadWaitRows{0};
                    const bool traceWait = TraceRoadTextureWaits() &&
                        roadWaitRows.load(std::memory_order_relaxed) < 32 &&
                        s.ready.load(std::memory_order_relaxed) == 0;
                    const int64_t waitStart = traceWait ? PerfNowNs() : 0;
                    r.WaitReady(s);
                    if (traceWait) {
                        const int64_t waitNs = PerfNowNs() - waitStart;
                        if (waitNs >= 4000000 && roadWaitRows.fetch_add(1, std::memory_order_relaxed) < 32) {
                            MCLA_LOG_ERROR("TEX-STREAM-DRAW-WAIT present={} order={} waitUs={}",
                                           backend_.PresentedFrames(), s.cmd->commandOrder, waitNs / 1000);
                        }
                    }
                }
                STALL_STAGE("stage2");
                RecordPreparedDraw(*s.cmd, s.prep, s.meta);
            } else if (s.kind == TwoStageRing::kCmd) {
                STALL_STAGE("other-cmd");
                if (g_tempPerfStages) {
                    const unsigned ty = unsigned(s.cmd->type) & 15u;
                    const int64_t t0 = PerfNowNs();
                    processCommand(*s.cmd);
                    s_perfOcNs[ty].fetch_add(PerfNowNs() - t0, std::memory_order_relaxed);
                    s_perfOcN[ty].fetch_add(1, std::memory_order_relaxed);
                } else {
                    processCommand(*s.cmd);
                }
            }
            s.cmd = nullptr;
            ++done;
            if (s.kind == TwoStageRing::kCmd) break;
        } while (done < releaseLimit && t + done < ready);
        if (done == 0u) break;
        g_commandQueue.pop_done(done);
        t += done;
        TwoStageRing::Publish(r.tail, t);
    }
    if (prepThread_.joinable()) prepThread_.join();
}

void RenderThread::PrepThreadMain() {
    t_isRenderThread = true;
    tl_perfBank = 1;
    mcla::diag::NameThisThread("render-prep");
    TwoStageRing& r = *ring2_;
    constexpr size_t kPrepBatchMax = 64u;
    const char* pw = std::getenv("MCLA_PREP_WORKERS");
    const uint32_t prepWorkers = (pw && pw[0]) ? std::max<uint32_t>(1u, static_cast<uint32_t>(std::strtoul(pw, nullptr, 10)))
                                               : 2u;
    if (!burstScratch_) burstScratch_ = std::make_unique<BurstScratch>();
    if (prepWorkers > 1u) burstScratch_->EnsureWorkers(prepWorkers);
    RenderCommand* batch[kPrepBatchMax];
    uint64_t h = 0;
    for (;;) {
        const uint64_t tail = r.tail.v.load(std::memory_order_acquire);
        uint64_t freeSlots = (h >= tail) ? (TwoStageRing::kSlots - (h - tail)) : 0u;
        if (freeSlots == 0u) {
            STALL_STAGE("prep-slot-wait");
            TwoStageRing::WaitAtLeast(r.tail, h + 1u - TwoStageRing::kSlots);
            freeSlots = TwoStageRing::kSlots - (h - r.tail.v.load(std::memory_order_acquire));
        }
        const size_t cap = std::min<size_t>(kPrepBatchMax, static_cast<size_t>(freeSlots));
        STALL_STAGE("prep-command-wait");
        const size_t n = shouldStop_ ? 0u : g_commandQueue.peek_batch(batch, cap);
        if (n == 0u) {
            TwoStageRing::Slot& s = r.slots[h % TwoStageRing::kSlots];
            s.cmd = nullptr;
            s.kind = TwoStageRing::kStop;
            TwoStageRing::Publish(r.head, h + 1u);
            break;
        }
        size_t drawCount = 0;
        for (size_t i = 0; i < n; ++i) {
            TwoStageRing::Slot& s = r.slots[(h + i) % TwoStageRing::kSlots];
            s.cmd = batch[i];
            if (!AdmitCommand(*batch[i])) {
                s.kind = TwoStageRing::kSkip;
            } else if (batch[i]->type == RenderCommand::DRAW_CAPTURED) {
                if (d3d12Initialized_) {
                    s.kind = TwoStageRing::kDraw;
                    ++drawCount;
                } else {
                    s.kind = TwoStageRing::kSkip;
                }
            } else {
                s.kind = TwoStageRing::kCmd;
                if (batch[i]->type == RenderCommand::PRESENT && !IsHeartbeatPresent(*batch[i]))
                    KickPresentHarvest(std::get<PresentCommand>(batch[i]->data).enqNs);
            }
        }
        static const bool s_resolveBarrier = [] {
            const char* e = std::getenv("MCLA_RESOLVE_BARRIER");
            return !(e && e[0] == '0');
        }();
        static const int s_allBarrier = [] {
            const char* e = std::getenv("MCLA_2STAGE_ALL_BARRIER");
            return e ? std::atoi(e) : 0;
        }();
        auto isBarrier = [&](const TwoStageRing::Slot& s) {
            if (s.kind != TwoStageRing::kCmd) return false;
            if (s_allBarrier == 1) return true;
            if (s_allBarrier == 2) return s.cmd->type == RenderCommand::CLEAR_GUEST || s.cmd->type == RenderCommand::PRESENT;
            switch (s.cmd->type) {
                case RenderCommand::SET_RENDER_STATE: case RenderCommand::SET_PIPELINE_STATE:
                case RenderCommand::NOOP: case RenderCommand::DRAW_INDEXED: case RenderCommand::SET_VERTEX_BUFFERS:
                case RenderCommand::SET_INDEX_BUFFER: case RenderCommand::CLEAR_GUEST: case RenderCommand::DRAW_MARKER:
                case RenderCommand::PRESENT:
                    return false;
                case RenderCommand::RESOLVE_GUEST:
                    return s_resolveBarrier;
                default:
                    return true;
            }
        };
        auto prepRange = [&](size_t a, size_t b) {
            size_t draws = 0;
            for (size_t i = a; i < b; ++i)
                draws += r.slots[(h + i) % TwoStageRing::kSlots].kind == TwoStageRing::kDraw;
            if (draws == 0u) return;
            if (prepWorkers > 1u && draws >= 4u) {
                std::atomic<size_t> nextI{a};
                const uint32_t useW = std::min<uint32_t>(prepWorkers, static_cast<uint32_t>(draws));
                burstScratch_->DispatchWorkers(useW, [&](uint32_t) {
                    const int previousBank = tl_perfBank;
                    tl_perfBank = 1;
                    for (;;) {
                        const size_t i = nextI.fetch_add(1u, std::memory_order_relaxed);
                        if (i >= b) break;
                        TwoStageRing::Slot& s = r.slots[(h + i) % TwoStageRing::kSlots];
                        if (s.kind == TwoStageRing::kDraw) { PrepareDrawStage1(*s.cmd, s.prep, s.meta); r.MarkReady(s); }
                    }
                    tl_perfBank = previousBank;
                });
            } else {
                for (size_t i = a; i < b; ++i) {
                    TwoStageRing::Slot& s = r.slots[(h + i) % TwoStageRing::kSlots];
                    if (s.kind == TwoStageRing::kDraw) { PrepareDrawStage1(*s.cmd, s.prep, s.meta); r.MarkReady(s); }
                }
            }
        };
        static const bool s_presentHarvest = [] {
            const char* e = std::getenv("MCLA_NO_PREP_PRESENT_HARVEST");
            return !(e && e[0] == '1');
        }();
        auto offerLookahead = [&](size_t a, size_t b) {
            StreamTexLookaheadPool& pool = StreamTexLookahead();
            if (!pool.On()) return;
            STALL_STAGE("tex-cache");
            const int64_t presFrame = static_cast<int64_t>(backend_.PresentedFrames());
            for (size_t i = a; i < b; ++i) {
                const TwoStageRing::Slot& s = r.slots[(h + i) % TwoStageRing::kSlots];
                if (s.kind != TwoStageRing::kDraw || !s.cmd) continue;
                OfferStreamTexLookahead(std::get<DrawCapturedCommand>(s.cmd->data), presFrame,
                                        static_cast<uint32_t>(s.cmd->commandOrder));
            }
        };
        const bool early = TwoStageRing::EarlyPublish();
        if (drawCount > 0u) (void)HarvestWriteWatchForRenderThread();
        size_t segStart = 0;
        bool lastBarrier = false;
        while (segStart < n) {
            size_t segEnd = n;
            lastBarrier = false;
            int64_t presentEnqNs = 0;
            for (size_t i = segStart; i < n; ++i) {
                const TwoStageRing::Slot& sl = r.slots[(h + i) % TwoStageRing::kSlots];
                if (isBarrier(sl)) { segEnd = i + 1u; lastBarrier = true; break; }
                if (s_presentHarvest && sl.kind == TwoStageRing::kCmd && sl.cmd->type == RenderCommand::PRESENT && d3d12Initialized_ &&
                    !IsHeartbeatPresent(*sl.cmd)) {
                    presentEnqNs = std::get<PresentCommand>(sl.cmd->data).enqNs;
                    segEnd = i + 1u;
                    break;
                }
            }
            if (early) {
                for (size_t i = segStart; i < segEnd; ++i)
                    r.slots[(h + i) % TwoStageRing::kSlots].ready.store(0u, std::memory_order_relaxed);
                TwoStageRing::Publish(r.head, h + segEnd);
            }
            offerLookahead(segStart, segEnd);
            prepRange(segStart, segEnd);
            if (!early) TwoStageRing::Publish(r.head, h + segEnd);
            StreamTexLookahead().EndSegment();
            if (presentEnqNs != 0) {
                STALL_STAGE("pr-harvest");
                (void)HarvestWriteWatchForRenderThread(true, presentEnqNs);
            }
            if (lastBarrier) {
                STALL_STAGE("prep-barrier-wait");
                TwoStageRing::WaitAtLeast(r.tail, h + segEnd);
            }
            segStart = segEnd;
        }
        h += n;
    }
    TempPerfStagePause();
}

}
