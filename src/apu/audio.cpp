#include "diag_threads.h"
#include "audio.h"
#include "hooks/hooks.h"
#include "logging.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_audio.h>

#include <generated/ppc_xenon/ppc_config.h>
#include <generated/ppc_xenon/ppc_context.h>
#include <cpu/ppc_context.h>
#include <generated/ppc_xenon/ppc_recomp_shared.h>
#include <kernel/memory.h>
#include <kernel/heap.h>
#include <cpu/guest_thread.h>

#include <apu/xma_decoder.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

void MmTrackAllocationSize(uint32_t guestAddress, uint32_t size);

namespace apu {

namespace {

constexpr int kGuestSampleHz = 48000;
constexpr int kGuestChannels = 6;
constexpr int kGuestSamplesPerFrame = 256;

constexpr int kHostHz = 48000;
constexpr int kHostChannels = 2;

constexpr uint64_t kFramePeriodNs =
    1000000000ull * static_cast<uint64_t>(kGuestSamplesPerFrame) /
    static_cast<uint64_t>(kGuestSampleHz);

constexpr size_t kMinQueueGateFrames = 8;
constexpr size_t kMaxQueueGateFrames = 24;
constexpr uint64_t kAdaptiveWarmupFrames = 188;

constexpr size_t kMaxQueuedSamples =
    static_cast<size_t>(kHostHz) * 2 * kHostChannels;

constexpr uint32_t kAudioThreadPcrSize = 0xAB0;
constexpr uint32_t kAudioThreadTlsSize = 0x100;
constexpr uint32_t kAudioThreadTebSize = 0x2E0;
constexpr uint32_t kAudioThreadStackSize = 0x40000;
constexpr uint32_t kAudioThreadTebOffset = kAudioThreadPcrSize + kAudioThreadTlsSize;
constexpr uint32_t kAudioThreadTotalSize =
    kAudioThreadPcrSize + kAudioThreadTlsSize + kAudioThreadTebSize + kAudioThreadStackSize;

std::mutex g_mutex;
SDL_AudioStream* g_stream = nullptr;
bool g_opened = false;
bool g_subsystemOwned = false;

std::atomic<uint32_t> g_frameCount{0};
std::atomic<bool> g_shuttingDown{false};

std::vector<int16_t> g_queue;
size_t g_queueRead = 0;

std::vector<int16_t> g_callbackSilence;
std::vector<int16_t> g_callbackScratch;

std::vector<int16_t> g_submitScratch;

std::atomic<uint64_t> g_gatedSkips{0};
std::atomic<uint64_t> g_overruns{0};
std::atomic<uint64_t> g_steadyUnderruns{0};
std::atomic<uint64_t> g_playedSamples{0};
std::atomic<size_t> g_queueGateFrames{kMinQueueGateFrames};
std::atomic<uint64_t> g_adaptiveNextGrowUnderrun{0};

std::atomic<uint32_t> g_clientCallback{0};
std::atomic<uint32_t> g_clientUserData{0};
std::atomic<bool> g_workerRunning{false};
std::thread g_workerThread;
std::atomic<uint32_t> g_workerTick{0};
std::atomic<bool> g_workerHadContext{false};

float LoadBeFloat(const void* p) {
    uint32_t bits = 0;
    std::memcpy(&bits, p, sizeof(bits));
    bits = SDL_Swap32(bits);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

void ConvertGuestFrameStereoS16(const void* samples, int16_t* out) {

    const auto* src = static_cast<const uint8_t*>(samples);
    for (int i = 0; i < kGuestSamplesPerFrame; ++i) {
        const float ch0 = LoadBeFloat(src + (0 * kGuestSamplesPerFrame + i) * 4);
        const float ch1 = LoadBeFloat(src + (1 * kGuestSamplesPerFrame + i) * 4);
        const float ch2 = LoadBeFloat(src + (2 * kGuestSamplesPerFrame + i) * 4);
        const float ch4 = LoadBeFloat(src + (4 * kGuestSamplesPerFrame + i) * 4);
        const float ch5 = LoadBeFloat(src + (5 * kGuestSamplesPerFrame + i) * 4);

        static const float s_gain = [] { const char* e = std::getenv("MCLA_AUDIO_GAIN"); const float g = e ? std::strtof(e, nullptr) : 0.8f; return g > 0.0f ? g : 0.8f; }();
        const auto soft = [](float x) { const float a = std::fabs(x); return a <= 0.7f ? x : std::copysign(0.7f + 0.3f * std::tanh((a - 0.7f) / 0.3f), x); };
        const float L = (ch0 + ch4 + ch2 * 0.5f) * s_gain;
        const float R = (ch1 + ch5 + ch2 * 0.5f) * s_gain;
        const float cl = std::clamp(soft(L), -1.0f, 1.0f);
        const float cr = std::clamp(soft(R), -1.0f, 1.0f);
        out[static_cast<size_t>(i) * 2 + 0] = static_cast<int16_t>(cl * 32767.0f);
        out[static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(cr * 32767.0f);
    }
}

constexpr size_t kSubmitScratchSamples =
    static_cast<size_t>(kGuestSamplesPerFrame) * kHostChannels;
constexpr size_t kCallbackScratchSamples = 64 * 1024 / sizeof(int16_t);

void SDLCALL AudioCallback(void* , SDL_AudioStream* stream,
                           int additional_amount, int total_amount) {
    if (g_shuttingDown.load(std::memory_order_relaxed)) {
        return;
    }

    int wantBytes = additional_amount > 0 ? additional_amount : total_amount;
    if (wantBytes <= 0) {
        wantBytes = 256 * kHostChannels * static_cast<int>(sizeof(int16_t));
    }

    if (wantBytes > 64 * 1024) {
        wantBytes = 64 * 1024;
    }
    wantBytes &= ~3;
    if (wantBytes <= 0) {
        return;
    }

    const int wantSamples = wantBytes / static_cast<int>(sizeof(int16_t));

    const int16_t* out = g_callbackSilence.data();
    static std::atomic<bool> s_underrunLogged{false};

    size_t n = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const size_t avail = g_queue.size() - g_queueRead;
        n = (std::min)(avail, static_cast<size_t>(wantSamples));
        if (n > 0) {
            std::memcpy(g_callbackScratch.data(), g_queue.data() + g_queueRead,
                        n * sizeof(int16_t));
            g_queueRead += n;
            if (g_queueRead >= g_queue.size()) {
                g_queue.clear();
                g_queueRead = 0;
            }
            out = g_callbackScratch.data();
            std::fill(g_callbackScratch.begin() + n, g_callbackScratch.begin() + wantSamples, int16_t{0});
            g_playedSamples.fetch_add(n, std::memory_order_relaxed);
        } else if (!s_underrunLogged.exchange(true)) {

            MCLA_LOG_WARN("AUDIO-UNDERRUN: guest queue empty, playing true "
                          "silence (no synthesised tone) - see AUDIO-FRAME "
                          "count for whether the guest ever submitted; "
                          "clientRegistered={} workerTicks={}",
                          g_clientCallback.load(std::memory_order_relaxed)
                                  != 0
                              ? 1
                              : 0,
                          g_workerTick.load(std::memory_order_relaxed));
        }
    }

    if (n < static_cast<size_t>(wantSamples) &&
        g_clientCallback.load(std::memory_order_acquire) != 0) {
        const uint64_t steady = g_steadyUnderruns.fetch_add(1, std::memory_order_relaxed) + 1;
        static const bool s_noAdaptiveAudio = []() {
            const char* e = std::getenv("MCLA_NO_ADAPTIVE_AUDIO");
            return e != nullptr && e[0] == '1';
        }();
        if (!s_noAdaptiveAudio) {
            const uint64_t playedFrames =
                g_playedSamples.load(std::memory_order_relaxed) /
                (static_cast<uint64_t>(kGuestSamplesPerFrame) * kHostChannels);
            if (playedFrames >= kAdaptiveWarmupFrames) {
                size_t curGate = g_queueGateFrames.load(std::memory_order_relaxed);
                if (curGate < kMaxQueueGateFrames &&
                    steady >= g_adaptiveNextGrowUnderrun.load(std::memory_order_relaxed)) {
                    const size_t nextGate =
                        curGate < 12 ? 12 : (curGate < 16 ? 16 : kMaxQueueGateFrames);
                    if (g_queueGateFrames.compare_exchange_strong(
                            curGate, nextGate, std::memory_order_relaxed)) {
                        g_adaptiveNextGrowUnderrun.store(steady + 4, std::memory_order_relaxed);
                        const size_t ms =
                            (nextGate * static_cast<size_t>(kGuestSamplesPerFrame) * 1000u) /
                            static_cast<size_t>(kHostHz);
                        MCLA_LOG_INFO("AUDIO-ADAPTIVE: gateFrames {} -> {} ({} ms) "
                                      "steadyUnderruns={} playedFrames={}",
                                      curGate, nextGate, ms, steady, playedFrames);
                    }
                }
            }
        }
    }

    SDL_PutAudioStreamData(stream, out, wantBytes);
}

void AudioReturnTrampoline(PPCContext& ctx, uint8_t* base) {
    (void)base;
    (void)ctx;
    static std::atomic<uint32_t> s_returns{0};
    const uint32_t n = s_returns.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4 || (n % 2000) == 0) {
        MCLA_LOG_INFO("AUDIO-WORKER: callback returned to trampoline #{} "
                      "(guest LR was live, not a dummy)",
                      n);
    }

}

uint32_t ClaimReturnPc() {
    uint32_t lastGuest = 0;
    for (size_t i = 0; PPCFuncMappings[i].guest != 0; ++i) {
        if (static_cast<uint32_t>(PPCFuncMappings[i].guest) > lastGuest) {
            lastGuest = static_cast<uint32_t>(PPCFuncMappings[i].guest);
        }
    }
    if (lastGuest <= PPC_CODE_BASE) return 0;

    const uint64_t slots = static_cast<uint64_t>(lastGuest - PPC_CODE_BASE) + 1u;
    for (uint64_t s = 0; s + 4 <= slots; s += 4) {
        const uint32_t va = PPC_CODE_BASE + static_cast<uint32_t>(s);
        if (mcla::kernel::g_memory.FindFunction(va) == nullptr) {
            mcla::kernel::g_memory.InsertFunction(
                va, reinterpret_cast<PPCFunc*>(&AudioReturnTrampoline));
            return va;
        }
    }
    return 0;
}

void JoinMmcssProAudio(const char* threadName) {
    static const bool s_noMmcss = []() {
        const char* e = std::getenv("MCLA_NO_MMCSS");
        return e != nullptr && e[0] == '1';
    }();
    if (s_noMmcss) {
        return;
    }
    using SetCharacteristicsFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    static const SetCharacteristicsFn setCharacteristics = []() -> SetCharacteristicsFn {
        HMODULE avrt = LoadLibraryW(L"avrt.dll");
        if (!avrt) {
            return nullptr;
        }
        return reinterpret_cast<SetCharacteristicsFn>(
            reinterpret_cast<void*>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW")));
    }();
    if (!setCharacteristics) {
        MCLA_LOG_WARN("AUDIO-MMCSS: avrt.dll unavailable, {} stays outside MMCSS", threadName);
        return;
    }
    DWORD taskIndex = 0;
    HANDLE task = setCharacteristics(L"Pro Audio", &taskIndex);
    if (task) {
        MCLA_LOG_INFO("AUDIO-MMCSS: {} joined task \"Pro Audio\" (index={})",
                      threadName, static_cast<uint32_t>(taskIndex));
    } else {
        MCLA_LOG_WARN("AUDIO-MMCSS: {} failed to join \"Pro Audio\" (err={})",
                      threadName, static_cast<uint32_t>(GetLastError()));
    }
}

void WorkerMain() { mcla::diag::NameThisThread("audio-worker");
    MCLA_LOG_INFO("AUDIO-WORKER start framePeriodNs={}", kFramePeriodNs);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    JoinMmcssProAudio("audio-worker");

    uint8_t* block = static_cast<uint8_t*>(g_userHeap.Alloc(kAudioThreadTotalSize));
    if (block == nullptr) {

        MCLA_LOG_ERROR("AUDIO-WORKER: no thread block (Alloc(0x{:X}) failed) - "
                       "guest render callback NOT driven",
                       static_cast<unsigned>(kAudioThreadTotalSize));
        return;
    }
    std::memset(block, 0, kAudioThreadTotalSize);
    const uint32_t blockVa = mcla::kernel::g_memory.MapVirtual(block);
    const uint32_t tlsVa = blockVa + kAudioThreadPcrSize;
    const uint32_t tebVa = blockVa + kAudioThreadTebOffset;
    auto& guestHeap = mcla::kernel::GuestMemoryHeap::Instance();

    (void)guestHeap.WriteU32BE(blockVa, tlsVa);
    (void)guestHeap.WriteU32BE(blockVa + 0x100, tebVa);

    constexpr uint32_t kSyntheticAudioThreadId = 0xA0D10001u;
    (void)guestHeap.WriteU32BE(tebVa + 0x14C, kSyntheticAudioThreadId);

    const uint32_t returnPc = ClaimReturnPc();
    if (returnPc == 0) {
        MCLA_LOG_ERROR("AUDIO-WORKER: no free function-table slot for the return "
                       "trampoline - guest render callback NOT driven (a callback "
                       "that returns would dispatch on lr=0 and fault)");
        g_userHeap.Free(block);
        return;
    }

    const uint32_t r13Va = blockVa;
    const uint32_t r1Va = blockVa + kAudioThreadTotalSize;
    MCLA_LOG_INFO("AUDIO-WORKER thread block r13={:08X} r1={:08X} tls={:08X} "
                  "teb={:08X} lr={:08X}",
                  r13Va, r1Va, tlsVa, tebVa, returnPc);

    g_workerHadContext.store(true, std::memory_order_relaxed);

    auto next = std::chrono::steady_clock::now();
    uint32_t tick = 0;

    while (g_workerRunning.load(std::memory_order_relaxed) &&
           !g_shuttingDown.load(std::memory_order_relaxed)) {
        next += std::chrono::nanoseconds(kFramePeriodNs);
        const auto now = std::chrono::steady_clock::now();
        if (next < now) {

            const auto late = now - next;
            g_overruns.fetch_add(1, std::memory_order_relaxed);

            if (late > std::chrono::milliseconds(200)) {
                next = now;
                MCLA_LOG_WARN("AUDIO-WORKER: {} ms behind, resynced",
                              std::chrono::duration_cast<std::chrono::milliseconds>(late)
                                      .count());
            }
        } else {
            std::this_thread::sleep_until(next);
        }

        bool gated = false;
        {
            const size_t gateSamples =
                g_queueGateFrames.load(std::memory_order_relaxed) *
                static_cast<size_t>(kGuestSamplesPerFrame) * kHostChannels;
            std::lock_guard<std::mutex> lock(g_mutex);
            gated = (g_queue.size() - g_queueRead) >= gateSamples;
        }
        if (gated) {
            g_gatedSkips.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        const uint32_t callback = g_clientCallback.load(std::memory_order_relaxed);
        const uint32_t userData = g_clientUserData.load(std::memory_order_relaxed);
        if (callback == 0) {
            continue;
        }

        uint8_t* base = mcla::kernel::g_memory.base;
        PPCFunc* fn = mcla::kernel::g_memory.FindFunction(callback);
        if (!fn) {
            static std::atomic<bool> s_unresolved{false};
            if (!s_unresolved.exchange(true)) {
                MCLA_LOG_WARN("AUDIO-WORKER: callback 0x{:08X} not in "
                              "function table yet",
                              callback);
            }
            continue;
        }

        PPCContext cbCtx{};
        cbCtx.r3.u64 = userData;
        cbCtx.r13.u64 = r13Va;
        cbCtx.r1.u64 = r1Va;
        cbCtx.lr = returnPc;
        cbCtx.msr = 0x200A000;
        cbCtx.fpscr.loadFromHost();
        SetPPCContext(cbCtx);
        fn(cbCtx, base);

        ++tick;
        const uint32_t n = g_workerTick.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 200) == 0) {
            MCLA_LOG_INFO("AUDIO-WORKER tick #{} cb={:08X} ud={:08X}",
                          tick, callback, userData);
        }
    }

    MCLA_LOG_INFO("AUDIO-WORKER stop ticks={} gated={} overruns={}",
                  g_workerTick.load(std::memory_order_relaxed),
                  g_gatedSkips.load(std::memory_order_relaxed),
                  g_overruns.load(std::memory_order_relaxed));
    g_userHeap.Free(block);
}

void StopWorker() {
    g_workerRunning.store(false, std::memory_order_relaxed);
    if (g_workerThread.joinable()) {
        g_workerThread.join();
    }
    g_clientCallback.store(0, std::memory_order_release);
    g_clientUserData.store(0, std::memory_order_relaxed);
}

}

uint32_t RegisterClient(uint32_t callback, uint32_t userData) {
    MCLA_LOG_INFO("[AUDIO-TRACE] apu::RegisterClient ENTER: callback=0x{:08X}, userData=0x{:08X}",
                  callback, userData);
    g_clientUserData.store(userData, std::memory_order_relaxed);
    g_clientCallback.store(callback, std::memory_order_release);

    if (callback != 0 && !g_workerRunning.exchange(true)) {
        MCLA_LOG_INFO("[AUDIO-TRACE] apu::RegisterClient spawning worker thread");
        g_workerThread = std::thread(WorkerMain);
        MCLA_LOG_INFO("[AUDIO-TRACE] AUDIO-WORKER spawned");
    } else if (callback == 0) {
        MCLA_LOG_INFO("[AUDIO-TRACE] apu::RegisterClient: callback is null, not spawning worker");
    } else {
        MCLA_LOG_INFO("[AUDIO-TRACE] apu::RegisterClient: worker already running");
    }
    MCLA_LOG_INFO("[AUDIO-TRACE] apu::RegisterClient EXIT, returning 0x41550001");
    return 0x41550001;
}

void UnregisterClient() {
    MCLA_LOG_INFO("apu::UnregisterClient");
    StopWorker();
}

namespace {

constexpr size_t kXmaContextDataBytes =
    static_cast<size_t>(apu::xma::Decoder::kContextCount) *
    apu::xma::Decoder::kContextStride;
constexpr size_t kXmaContextDataAlign = 256;

std::once_flag g_xmaOnce;
apu::xma::Decoder g_xmaDecoder;

bool LegacyXmaMmioEnabled() {
    static const bool s_legacy = []() {
        const char* e = std::getenv("MCLA_LEGACY_XMA_MMIO");
        return e != nullptr && e[0] == '1';
    }();
    return s_legacy;
}

void EnsureXmaDecoder() {
    std::call_once(g_xmaOnce, []() {
        if (mcla::kernel::g_memory.base == nullptr) {
            MCLA_LOG_ERROR("XMA: guest memory not mapped - XMA contexts "
                           "unavailable");
            return;
        }

        void* raw = g_userHeap.Alloc(kXmaContextDataBytes + kXmaContextDataAlign);
        if (raw == nullptr) {
            MCLA_LOG_ERROR("XMA: context array alloc failed ({} bytes) - "
                           "XMACreateContext will report failure",
                           static_cast<unsigned>(kXmaContextDataBytes));
            return;
        }
        auto addr = reinterpret_cast<uintptr_t>(raw);
        const uintptr_t aligned = (addr + (kXmaContextDataAlign - 1)) &
                                  ~static_cast<uintptr_t>(kXmaContextDataAlign - 1);
        auto* host = reinterpret_cast<uint8_t*>(aligned);
        const uint32_t guestVa = mcla::kernel::g_memory.MapVirtual(host);
        std::memset(host, 0, kXmaContextDataBytes);

        MmTrackAllocationSize(guestVa, static_cast<uint32_t>(kXmaContextDataBytes));
        const bool legacyMirror = LegacyXmaMmioEnabled();
        g_xmaDecoder.Setup(mcla::kernel::g_memory.base, host, guestVa, legacyMirror);
        {

            MEMORY_BASIC_INFORMATION mbi{};
            VirtualQuery(mcla::kernel::g_memory.base + apu::xma::Decoder::kApertureBase,
                         &mbi, sizeof(mbi));
            MCLA_LOG_INFO("XMA-APERTURE regfile={} at {:08X} prot=0x{:X} state=0x{:X} "
                          "ctxarray={:08X} (no VEH, no PAGE_NOACCESS)",
                          legacyMirror ? "legacy-guest-mirror" : "host-private",
                          apu::xma::Decoder::kApertureBase, mbi.Protect, mbi.State, guestVa);
        }
        g_xmaDecoder.set_frame_decoder(apu::xma::FfmpegDecodeFrame, nullptr);
        MCLA_LOG_INFO("XMA: {} contexts x {} B at {:08X} (raw {:016X}) - "
                      "bitstream decoder registered={} (see src/apu/xma_decoder.h)",
                      apu::xma::Decoder::kContextCount,
                      apu::xma::Decoder::kContextStride, guestVa,
                      static_cast<unsigned long long>(addr),
                      g_xmaDecoder.has_frame_decoder() ? "yes" : "NO");
    });
}

}

bool XmaCreateContext(uint32_t* outContextPtr) {
    EnsureXmaDecoder();
    if (g_xmaDecoder.context_array_ptr() == 0) {
        if (outContextPtr) *outContextPtr = 0;
        return false;
    }
    const uint32_t ptr = g_xmaDecoder.AllocateContext();
    static std::atomic<uint32_t> s_created{0};
    const uint32_t n = s_created.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 100) == 0) {
        MCLA_LOG_INFO("XMA: XMACreateContext #{} -> {:08X}", n, ptr);
    }
    if (outContextPtr) *outContextPtr = ptr;
    return ptr != 0;
}

void XmaReleaseContext(uint32_t contextPtr) {
    static std::atomic<uint32_t> s_released{0};
    const uint32_t n = s_released.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 100) == 0) {
        MCLA_LOG_INFO("XMA: XMAReleaseContext #{} ptr={:08X}", n, contextPtr);
    }
    g_xmaDecoder.ReleaseContext(contextPtr);
}

void XmaKickContext(uint32_t contextPtr) { g_xmaDecoder.Enable(contextPtr); }
void XmaLockContext(uint32_t contextPtr) { g_xmaDecoder.Disable(contextPtr); }
void XmaClearContext(uint32_t contextPtr) { g_xmaDecoder.Clear(contextPtr); }
uint32_t XmaReadRegister(uint32_t addr) { return g_xmaDecoder.ReadRegister(addr); }
void XmaWriteRegister(uint32_t addr, uint32_t value) { g_xmaDecoder.WriteRegister(addr, value); }
void XmaEnsureReady() { EnsureXmaDecoder(); }
bool XmaBlockOnContext(uint32_t contextPtr, bool poll) {
    return g_xmaDecoder.BlockOnContext(contextPtr, poll);
}
void XmaSetFrameDecoder(apu::xma::FrameDecoderFn fn, void* user) {
    g_xmaDecoder.set_frame_decoder(fn, user);
}
bool XmaHasFrameDecoder() { return g_xmaDecoder.has_frame_decoder(); }
uint32_t XmaFramesDecoded() { return g_xmaDecoder.frames_decoded(); }

namespace {
constexpr uint32_t kRegCurrentCtx = 0x606, kRegKick = 0x650, kRegLock = 0x690,
                   kRegClear = 0x6A0;

constexpr uint32_t kEntryStride = 96;
std::atomic<uint64_t> g_xmaRegN{0};

void XmaRegLog(const char* op, uint32_t reg, uint32_t val) {
    const uint64_t n = g_xmaRegN.fetch_add(1, std::memory_order_relaxed);
    if (n < 32 || (n % 4096) == 0) {
        MCLA_LOG_INFO("XMA-REG #{} {} reg={:03X} val={:08X}", n, op, reg, val);
    }
}

void XmaContextBit(uint32_t reg0, uint32_t id, const char* op) {
    const uint32_t reg = reg0 + (id >> 5);
    const uint32_t val = 1u << (id & 31u);
    g_xmaDecoder.WriteRegister(apu::xma::Decoder::kApertureBase + reg * 4u, val);
    XmaRegLog(op, reg, val);
}

void XmaForEachEntryId(uint32_t block, uint32_t reg0, const char* op) {
    const auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t count = 0;
    uint32_t arr = 0;
    if (!mem.ReadU32BE(block + 0, &count) || count == 0) return;
    if (!mem.ReadU32BE(block + 8, &arr) || arr == 0) return;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t hwId = 0;
        if (!mem.ReadU16BE(arr + i * kEntryStride + 80, &hwId)) break;
        XmaContextBit(reg0, hwId, op);
    }
}
}
}

PPC_FUNC_IMPL(__imp__sub_823EC8C8);
PPC_FUNC(sub_823EC8C8) {
    static const bool s_noMixerPrio = []() {
        const char* e = std::getenv("MCLA_NO_AUDIO_MIXER_PRIO");
        return e != nullptr && e[0] == '1';
    }();
    if (!s_noMixerPrio) {
        const BOOL ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        MCLA_LOG_INFO("AUDIO-MIXER 0x823EC8C8 priority=highest ok={} err={}",
                      ok ? 1 : 0, ok ? 0u : static_cast<uint32_t>(GetLastError()));
        apu::JoinMmcssProAudio("audio-mixer-823EC8C8");
    }
    __imp__sub_823EC8C8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_823ED100);
PPC_FUNC(sub_823ED100) {
    using namespace apu;
    if (LegacyXmaMmioEnabled()) {
        __imp__sub_823ED100(ctx, base);
        return;
    }
    XmaEnsureReady();
    const uint32_t ctxArrayVa =
        g_xmaDecoder.ReadRegister(xma::Decoder::kApertureBase + 0x600u * 4u);
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(0x828CD9C0u, ctxArrayVa);
    XmaRegLog("rd-init", 0x600u, ctxArrayVa);
}

PPC_FUNC_IMPL(__imp__sub_823EDF00);
PPC_FUNC(sub_823EDF00) {
    using namespace apu;
    if (LegacyXmaMmioEnabled()) {
        if ((PPC_LOAD_U32(ctx.r3.u32 + 4) & 0x20000u) == 0) {
            XmaRegLog("rd", kRegCurrentCtx,
                      g_xmaDecoder.ReadRegister(xma::Decoder::kApertureBase + kRegCurrentCtx * 4u));
        }
        __imp__sub_823EDF00(ctx, base);
        return;
    }

    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t block = ctx.r3.u32;
    uint32_t flags = 0;
    if (!mem.ReadU32BE(block + 4, &flags)) {
        ctx.r3.s64 = 0;
        return;
    }
    if ((flags & 0x20000u) != 0) {
        ctx.r3.s64 = 1;
        return;
    }

    uint32_t count = 0;
    uint32_t arr = 0;
    (void)mem.ReadU32BE(block + 0, &count);
    if (count > 0 && !mem.ReadU32BE(block + 8, &arr)) {
        ctx.r3.s64 = 0;
        return;
    }

    const uint32_t curCtx =
        g_xmaDecoder.ReadRegister(xma::Decoder::kApertureBase + kRegCurrentCtx * 4u);
    XmaRegLog("rd", kRegCurrentCtx, curCtx);
    const uint32_t busyId = curCtx ^ 0x200u;

    for (uint32_t i = 0; i < count; ++i) {
        uint16_t hwId = 0;
        if (!mem.ReadU16BE(arr + i * kEntryStride + 80, &hwId)) {
            ctx.r3.s64 = 0;
            return;
        }
        if (hwId == busyId) {
            ctx.r3.s64 = 0;
            return;
        }
    }

    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t entry = arr + i * kEntryStride;
        uint32_t ctxPtr = 0;
        if (!mem.ReadU32BE(entry + 64, &ctxPtr) || ctxPtr == 0) continue;

        uint8_t ctxHead[48]{};
        if (mem.ReadBytes(ctxPtr & ~0xFu, ctxHead, sizeof(ctxHead))) {
            (void)mem.WriteBytes(entry & ~0xFu, ctxHead, sizeof(ctxHead));
        }

        uint32_t w0 = 0;
        (void)mem.ReadU32BE(entry + 0, &w0);
        const uint32_t validMask = (w0 >> 20) & 0x3u;
        if ((validMask & 1u) == 0) {
            (void)mem.WriteU32BE(entry + 20, 0);
            (void)mem.WriteU32BE(entry + 0, w0 & 0xFFFFF000u);
            (void)mem.WriteU32BE(entry + 84, 0);
        }
        if ((validMask & 2u) == 0) {
            uint32_t w4 = 0;
            (void)mem.ReadU32BE(entry + 4, &w4);
            (void)mem.WriteU32BE(entry + 24, 0);
            (void)mem.WriteU32BE(entry + 4, w4 & 0xFFFFF000u);
            (void)mem.WriteU32BE(entry + 88, 0);
        }
        if (validMask == 0) {
            uint32_t w16 = 0;
            if (mem.ReadU32BE(entry + 16, &w16)) {
                (void)mem.WriteU32BE(entry + 16, w16 & 0x7FFFFFFFu);
            }
        }
    }

    (void)mem.WriteU32BE(block + 4, flags | 0x20000u);
    ctx.r3.s64 = 1;
}

PPC_FUNC_IMPL(__imp__sub_823EDE38);
PPC_FUNC(sub_823EDE38) {
    using namespace apu;
    if (LegacyXmaMmioEnabled()) {
        __imp__sub_823EDE38(ctx, base);
        return;
    }

    const uint32_t block = ctx.r3.u32;
    ctx.r3.u64 = block;
    sub_823EDF00(ctx, base);
    if (ctx.r3.s32 != 0) {
        ctx.r3.s64 = 0;
        return;
    }

    static const int64_t kPollBudgetUs = [] {
        const char* blk = std::getenv("MCLA_XMA_POLL_BLOCK");
        if (blk && blk[0] == '1') return int64_t{125000};
        const char* us = std::getenv("MCLA_XMA_POLL_US");
        if (us && us[0] != '\0') {
            char* end = nullptr;
            const long v = std::strtol(us, &end, 10);
            if (end != us && v >= 0 && v <= 125000) return static_cast<int64_t>(v);
        }
        return int64_t{125000};
    }();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(kPollBudgetUs);
    while (std::chrono::steady_clock::now() <= deadline) {
        if (!g_xmaDecoder.WaitAsyncWork(deadline)) {
            std::this_thread::yield();
        }
        ctx.r3.u64 = block;
        sub_823EDF00(ctx, base);
        if (ctx.r3.s32 != 0) {
            ctx.r3.s64 = 0;
            return;
        }
    }

    g_xmaDecoder.WriteRegister(xma::Decoder::kApertureBase + 0x601u * 4u, 0u);
    g_xmaDecoder.WriteRegister(xma::Decoder::kApertureBase + 0x601u * 4u, 0x03000000u);
    XmaRegLog("reset", 0x601u, 0x03000000u);

    ctx.r3.u64 = block;
    sub_823EDF00(ctx, base);

    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t count = 0;
    (void)mem.ReadU32BE(block + 0, &count);
    for (uint32_t i = 0; i < count; ++i) {
        ctx.r3.u64 = block;
        ctx.r4.u64 = i;
        sub_823ED9E8(ctx, base);
    }
    uint32_t flags = 0;
    (void)mem.ReadU32BE(block + 4, &flags);
    (void)mem.WriteU32BE(block + 4, flags | 0x80000u);
    ctx.r3.s64 = 1;
}

PPC_FUNC_IMPL(__imp__sub_823EE050);
PPC_FUNC(sub_823EE050) {
    using namespace apu;
    if (LegacyXmaMmioEnabled()) {
        const uint32_t block = ctx.r3.u32;
        __imp__sub_823EE050(ctx, base);
        XmaForEachEntryId(block, kRegKick, "kick");
        return;
    }

    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t block = ctx.r3.u32;
    uint32_t count = 0;
    uint32_t flags = 0;
    uint32_t arr = 0;
    (void)mem.ReadU32BE(block + 0, &count);
    (void)mem.ReadU32BE(block + 4, &flags);
    if (count > 0 && mem.ReadU32BE(block + 8, &arr) && arr != 0) {
        if ((flags & 0x20000u) != 0) {
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t entry = arr + i * kEntryStride;
                uint32_t ctxPtr = 0;
                if (!mem.ReadU32BE(entry + 64, &ctxPtr) || ctxPtr == 0) continue;
                uint8_t ctxHead[48]{};
                if (mem.ReadBytes(entry & ~0xFu, ctxHead, sizeof(ctxHead))) {
                    (void)mem.WriteBytes(ctxPtr & ~0xFu, ctxHead, sizeof(ctxHead));
                }
            }
        }
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t hwId = 0;
            if (!mem.ReadU16BE(arr + i * kEntryStride + 80, &hwId)) break;
            XmaContextBit(kRegKick, hwId, "kick");
        }
    }
    (void)mem.WriteU32BE(block + 4, flags & ~0x30000u);
    ctx.r3.s64 = 0;
}

PPC_FUNC_IMPL(__imp__sub_823EDDA0);
PPC_FUNC(sub_823EDDA0) {
    using namespace apu;
    if (LegacyXmaMmioEnabled()) {
        const uint32_t block = ctx.r3.u32;
        const bool locks = (PPC_LOAD_U32(block + 4) & 0x30000u) == 0;
        __imp__sub_823EDDA0(ctx, base);
        if (locks) XmaForEachEntryId(block, kRegLock, "lock");
        return;
    }

    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t block = ctx.r3.u32;
    uint32_t flags = 0;
    if (!mem.ReadU32BE(block + 4, &flags)) {
        ctx.r3.s64 = 0;
        return;
    }
    if ((flags & 0x30000u) == 0) {
        XmaForEachEntryId(block, kRegLock, "lock");
    }
    (void)mem.WriteU32BE(block + 4, flags | 0x10000u);
    ctx.r3.s64 = 0;
}

PPC_FUNC_IMPL(__imp__sub_823EDCD8);
PPC_FUNC(sub_823EDCD8) {
    using namespace apu;
    if (LegacyXmaMmioEnabled()) {
        const uint32_t block = ctx.r3.u32;
        const uint32_t count = PPC_LOAD_U32(block + 0);
        const uint32_t arr = PPC_LOAD_U32(block + 8);
        std::vector<uint8_t> wasEmpty(count);
        for (uint32_t i = 0; i < count; ++i) {
            wasEmpty[i] = PPC_LOAD_U32(arr + i * kEntryStride + 64) == 0;
        }
        __imp__sub_823EDCD8(ctx, base);
        for (uint32_t i = 0; i < count; ++i) {
            if (wasEmpty[i] && PPC_LOAD_U32(arr + i * kEntryStride + 64) != 0) {
                XmaContextBit(kRegClear, PPC_LOAD_U16(arr + i * kEntryStride + 80), "clear");
            }
        }
        return;
    }

    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t block = ctx.r3.u32;
    uint32_t count = 0;
    uint32_t arr = 0;
    (void)mem.ReadU32BE(block + 0, &count);
    if (count > 0 && mem.ReadU32BE(block + 8, &arr) && arr != 0) {
        const uint32_t ctxArrayVa = g_xmaDecoder.context_array_ptr();
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t entry = arr + i * kEntryStride;
            uint32_t existingCtx = 0;
            if (!mem.ReadU32BE(entry + 64, &existingCtx)) {
                ctx.r3.s64 = static_cast<int64_t>(static_cast<int32_t>(0x80070057u));
                return;
            }
            if (existingCtx != 0) continue;

            uint32_t ctxVa = 0;
            if (!XmaCreateContext(&ctxVa)) {
                (void)mem.WriteU32BE(entry + 64, 0);
                ctx.r3.s64 = static_cast<int64_t>(static_cast<int32_t>(0x8007000Eu));
                return;
            }
            (void)mem.WriteU32BE(entry + 64, ctxVa);

            const uint32_t arrayBase =
                (ctxArrayVa != 0) ? ctxArrayVa : g_xmaDecoder.context_array_ptr();
            const uint16_t id =
                static_cast<uint16_t>((static_cast<int32_t>(ctxVa - arrayBase) >> 6) & 0xFFFF);
            (void)mem.WriteU16BE(entry + 80, id);
            XmaContextBit(kRegClear, id, "clear");
        }
    }
    uint32_t flags = 0;
    (void)mem.ReadU32BE(block + 4, &flags);
    (void)mem.WriteU32BE(block + 4, flags | 0x40000u);
    ctx.r3.s64 = 0;
}

namespace apu {

void SubmitFrames(void* samples) {
    const uint32_t n = g_frameCount.fetch_add(1, std::memory_order_relaxed) + 1;

    if (n <= 8 || (n % 200) == 0) {
        MCLA_LOG_INFO("[AUDIO-TRACE] apu::SubmitFrames ENTER #{} samples={}", n,
                      samples ? static_cast<void*>(samples) : nullptr);
        MCLA_LOG_INFO("AUDIO-FRAME #{} samples={}", n,
                      samples ? "yes" : "null");
    }
    if (!samples) {
        MCLA_LOG_INFO("[AUDIO-TRACE] apu::SubmitFrames: null samples, returning");

        return;
    }
    if (n <= 8 || (n % 200) == 0) {

        constexpr int kTotal = kGuestChannels * kGuestSamplesPerFrame;
        const auto* src = static_cast<const uint8_t*>(samples);
        float peak = 0.0f;
        int nonzero = 0;
        int nonfinite = 0;
        for (int i = 0; i < kTotal; ++i) {
            const float s = LoadBeFloat(src + static_cast<size_t>(i) * 4);
            if (!std::isfinite(s)) { ++nonfinite; continue; }
            if (s != 0.0f) ++nonzero;
            peak = std::max(peak, std::fabs(s));
        }
        MCLA_LOG_INFO("AUDIO-PEAK #{} max={:.6f} nonzero={}/{} nonfinite={}", n, peak,
                      nonzero, kTotal, nonfinite);
    }
    if (g_submitScratch.size() < kSubmitScratchSamples) {

        g_submitScratch.assign(kSubmitScratchSamples, 0);
    }
    ConvertGuestFrameStereoS16(samples, g_submitScratch.data());

    std::lock_guard<std::mutex> lock(g_mutex);

    size_t queued = g_queue.size() - g_queueRead;
    if (queued > kMaxQueuedSamples) {
        const size_t drop = queued - kMaxQueuedSamples;
        g_queueRead += drop;
        queued = kMaxQueuedSamples;
    }
    if (g_queueRead > 0) {
        g_queue.erase(g_queue.begin(),
                      g_queue.begin() + static_cast<std::ptrdiff_t>(g_queueRead));
        g_queueRead = 0;
    }
    g_queue.insert(g_queue.end(), g_submitScratch.begin(),
                   g_submitScratch.begin() + static_cast<std::ptrdiff_t>(kSubmitScratchSamples));
}

void Init() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_opened) {
            return;
        }
        g_shuttingDown.store(false, std::memory_order_relaxed);
        g_steadyUnderruns.store(0, std::memory_order_relaxed);
        g_playedSamples.store(0, std::memory_order_relaxed);
        g_queueGateFrames.store(kMinQueueGateFrames, std::memory_order_relaxed);
        g_adaptiveNextGrowUnderrun.store(0, std::memory_order_relaxed);

        g_callbackSilence.assign(kCallbackScratchSamples, 0);
        g_callbackScratch.assign(kCallbackScratchSamples, 0);
        g_submitScratch.assign(kSubmitScratchSamples, 0);

        if (!SDL_WasInit(SDL_INIT_AUDIO)) {
            if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
                MCLA_LOG_ERROR(
                    "AUDIO-OPEN failed: SDL_InitSubSystem(AUDIO): {}",
                    SDL_GetError());
                return;
            }
            g_subsystemOwned = true;
        }

        SDL_AudioSpec spec;
        SDL_zero(spec);
        spec.format = SDL_AUDIO_S16;
        spec.channels = static_cast<Uint8>(kHostChannels);
        spec.freq = kHostHz;

        g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                             &spec, AudioCallback, nullptr);
        if (!g_stream) {
            MCLA_LOG_ERROR("AUDIO-OPEN failed: SDL_OpenAudioDeviceStream: {}",
                           SDL_GetError());
            if (g_subsystemOwned) {
                SDL_QuitSubSystem(SDL_INIT_AUDIO);
                g_subsystemOwned = false;
            }
            return;
        }

        if (!SDL_ResumeAudioStreamDevice(g_stream)) {
            MCLA_LOG_ERROR("AUDIO-OPEN failed: SDL_ResumeAudioStreamDevice: {}",
                           SDL_GetError());
            SDL_DestroyAudioStream(g_stream);
            g_stream = nullptr;
            if (g_subsystemOwned) {
                SDL_QuitSubSystem(SDL_INIT_AUDIO);
                g_subsystemOwned = false;
            }
            return;
        }

        g_opened = true;

        MCLA_LOG_INFO(
            "AUDIO-OPEN ok: {}Hz ch={} format=s16 underrun=silence "
            "framePeriodNs={} stream={}",
            kHostHz, kHostChannels, kFramePeriodNs,
            static_cast<const void*>(g_stream));
    }

    if (g_clientCallback.load(std::memory_order_relaxed) != 0 &&
        !g_workerRunning.exchange(true)) {
        g_workerThread = std::thread(WorkerMain);
        MCLA_LOG_INFO("AUDIO-WORKER spawned (late, post-Init)");
    }
}

void Shutdown() {
    g_shuttingDown.store(true, std::memory_order_relaxed);
    StopWorker();

    SDL_AudioStream* s = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        s = g_stream;
        g_stream = nullptr;
        g_opened = false;
        g_queue.clear();
        g_queueRead = 0;
    }
    if (s) {
        SDL_PauseAudioStreamDevice(s);
        SDL_DestroyAudioStream(s);
    }
    if (g_subsystemOwned) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        g_subsystemOwned = false;
    }
    MCLA_LOG_INFO("apu::Shutdown frames={} ticks={} gated={} overruns={} "
                  "steadyUnderruns={} gateFrames={} workerContext={}",
                  g_frameCount.load(std::memory_order_relaxed),
                  g_workerTick.load(std::memory_order_relaxed),
                  g_gatedSkips.load(std::memory_order_relaxed),
                  g_overruns.load(std::memory_order_relaxed),
                  g_steadyUnderruns.load(std::memory_order_relaxed),
                  g_queueGateFrames.load(std::memory_order_relaxed),
                  g_workerHadContext.load(std::memory_order_relaxed) ? "real" : "NONE");
}

uint64_t SteadyUnderruns() {
    return g_steadyUnderruns.load(std::memory_order_acquire);
}

}
