#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <variant>
#include <queue>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <atomic>

namespace mcla::native {

struct DrawIndexedCommand {
    uint32_t vbAddr;
    uint32_t ibAddr;
    uint32_t vbSize;
    uint32_t ibSize;
    uint32_t indexCount;
    uint32_t startIndexLocation;
    uint32_t baseVertexLocation;
    uint32_t vbStride;
    uint32_t ibFormat;
    uint32_t primitiveTopology;

    uint32_t vsProgram;
    uint32_t psProgram;

    uint32_t fvfMask;
    uint8_t  fvfSize;
    uint8_t  fvfFlags;
    uint8_t  fvfDynamicOrder;
    uint8_t  fvfChannelCount;
    uint64_t fvfTypes;
    uint8_t  hasGrcFvf;
    uint8_t  _pad[7];
};

struct SetPipelineStateCommand {
    uint64_t psoHash;
};

struct SetVertexBuffersCommand {
    uint32_t vbAddr;
    uint32_t stride;
    uint32_t offset;
};

struct SetIndexBufferCommand {
    uint32_t ibAddr;
    uint32_t format;
    uint32_t size;
};

struct PresentCommand {
    uint32_t frameNumber;
    uint32_t obj;
    uint32_t swapInfo;

    uint32_t surfaceVA;

    int64_t enqNs = 0;
};

struct SetRenderStateCommand {
    uint32_t deviceAddr;
    uint32_t value;
};

struct InitD3D12Command {
    void* hwnd;
    uint32_t width;
    uint32_t height;
};

struct CpVertexFormat {
    uint32_t xenos;
    uint32_t dxgi;
    uint32_t bytes;
    uint32_t known;
};

constexpr uint32_t kCpVertexElementMax = 16u;

constexpr uint32_t kCpMaxTextureDescriptors = 32u;

enum CpVertexEndian : uint32_t {

    kCpVertexEndianNone = 0u,

    kCpVertexEndian8in16 = 1u,

    kCpVertexEndian8in32 = 2u,

    kCpVertexEndian16in32 = 3u,
};

constexpr bool CpVertexEndianIsArchitected(uint32_t e) { return e <= 3u; }

struct CpVertexElement {

    uint32_t elementIndex;
    uint32_t dstReg;
    uint32_t dstRegAm;
    uint32_t srcReg;
    uint32_t srcRegAm;
    uint32_t srcSwizzle;
    uint32_t dstSwizzle;
    uint32_t slotIndex;
    uint32_t strideBytes;
    int32_t  offsetBytes;
    uint32_t miniFetch;
    uint32_t predicated;
    uint32_t conditional;
    uint32_t predCondition;
    uint32_t indexRounded;
    uint32_t fetchWord1;
    CpVertexFormat fmt;

    uint32_t endianness = kCpVertexEndianNone;
};

enum CpShaderAddrSpace : uint32_t {
    kCpShaderAddrAbsent = 0u,
    kCpShaderAddrGuest  = 1u,
    kCpShaderAddrKernel = 2u,
};

constexpr uint32_t kCpShaderBodyDwords = 1024u;
extern uint32_t g_capturedShaderWords[];

struct CpShaderProgram {
    uint32_t present;
    uint32_t addrSpace;
    uint32_t guestAddr;
    uint32_t dwords;

    uint32_t embedded;

    uint32_t captured;

    uint32_t bodyRef;

    uint32_t body[kCpShaderBodyDwords];

    const uint32_t* BodyData() const {
        return bodyRef ? g_capturedShaderWords + (bodyRef - 1u) : body;
    }
};
static_assert(offsetof(CpShaderProgram, body) == 7u * sizeof(uint32_t));

enum CpSnapshotReg : uint32_t {
    kCpSnapPaClipCntl         = 0,
    kCpSnapPaSuScModeCntl     = 1,
    kCpSnapPaClVteCntl        = 2,
    kCpSnapPolyOffFrontScale  = 3,
    kCpSnapPolyOffFrontOffset = 4,
    kCpSnapPolyOffBackScale   = 5,
    kCpSnapPolyOffBackOffset  = 6,
    kCpSnapDepthInfo          = 7,

    kCpSnapColorInfo          = 8,

    kCpSnapBlendControl0      = 9,
    kCpSnapColorMask          = 10,
    kCpSnapDepthControl       = 11,

    kCpSnapColorControl       = 12,
    kCpSnapAlphaRef           = 13,

    kCpSnapVpXScale           = 14,
    kCpSnapVpXOffset          = 15,
    kCpSnapVpYScale           = 16,
    kCpSnapVpYOffset          = 17,
    kCpSnapVpZScale           = 18,
    kCpSnapVpZOffset          = 19,
    kCpSnapWinScissorTL       = 20,
    kCpSnapWinScissorBR       = 21,

    kCpSnapWinOffset          = 22,
    kCpSnapDepthClear         = 23,
    kCpSnapStencilRef         = 24,
    kCpSnapStencilRefBF       = 25,
    kCpSnapBlendControl1      = 26,
    kCpSnapBlendControl2      = 27,
    kCpSnapBlendControl3      = 28,
    kCpSnapRegCount           = 29,
};

struct CpRenderStateSnapshot {
    uint32_t presentMask;
    uint32_t regs[kCpSnapRegCount];
};

constexpr uint32_t kDrawConstBankBytes = 4096u;

struct DrawConstBank {
    uint8_t vs[kDrawConstBankBytes];
    uint8_t ps[kDrawConstBankBytes];
};

struct DrawCapturedCommand {
    DrawCapturedCommand() = default;
    struct NoInit {};
    explicit DrawCapturedCommand(NoInit) {}
    uint32_t vbBase;
    uint32_t vbSize;
    uint32_t vbStride;

    CpVertexFormat vbFormat;

    uint32_t vbDescCount;
    uint32_t vbFullCount;

    uint32_t vbElementCount;
    CpVertexElement vbElements[kCpVertexElementMax];
    struct CpVertexStreamBinding {
        uint32_t vbBase = 0;
        uint32_t vbSize = 0;
        uint32_t vbStride = 0;
        uint32_t slotIndex = 0;
        uint32_t endianness = 0;
    };
    uint32_t vbStreamCount = 0;
    CpVertexStreamBinding vbStreams[4] = {};
    uint32_t rectVertexByteCount = 0;
    uint32_t rectVertexByteOffset = 0;
    uint8_t rectVertexBytes[192] = {};
    uint32_t devTail[48] = {};
    uint32_t ibBase;
    uint32_t ibSize;
    uint32_t frameId;
    uint32_t dev = 0;

    uint32_t ibFmt;
    uint32_t ibSwap;
    uint32_t numIndices;
    uint32_t idxOffset;
    uint32_t primitiveTopology;
    uint32_t sourceSelect;
    uint32_t cpSeq;
    uint32_t opcode;
    uint32_t initiator;

    uint64_t psoHash;

    CpShaderProgram vsProgram;
    CpShaderProgram psProgram;

    CpRenderStateSnapshot rasterState;

    uint32_t extraRegPresent = 0;
    uint32_t blendFactorBits[4] = {};
    uint32_t sqContextMisc = 0;

    uint32_t textureCount;
    uint8_t textureDescriptorBytes[kCpMaxTextureDescriptors][24];

    uint32_t texturePoolVa[kCpMaxTextureDescriptors];

    uint32_t texturePoolVaMip[kCpMaxTextureDescriptors];

    uint32_t rtCaptured;
    uint32_t rtSurfaceInfo, rtColorInfo, rtDepthInfo, rtScissorBr;
    uint32_t rtColorInfoMrt[4] = {};
    uint32_t rtBoundMask = 0;

    uint8_t textureFetchSlot[kCpMaxTextureDescriptors];

    std::shared_ptr<const DrawConstBank> constBank;
};

inline void CopyDrawPrefix(DrawCapturedCommand& d, const DrawCapturedCommand& s) {
    auto* o = reinterpret_cast<uint8_t*>(&d);
    const auto* i = reinterpret_cast<const uint8_t*>(&s);
    constexpr size_t vs = offsetof(DrawCapturedCommand, vsProgram), ps = offsetof(DrawCapturedCommand, psProgram);
    constexpr size_t body = offsetof(CpShaderProgram, body), prog = sizeof(CpShaderProgram);
    constexpr size_t bank = offsetof(DrawCapturedCommand, constBank);
    static_assert(vs + prog <= ps, "vsProgram precedes psProgram");
    static_assert(bank >= ps + prog, "constBank follows psProgram");
    auto cap = [](const CpShaderProgram& p) {
        return p.bodyRef ? 0u : (p.captured < kCpShaderBodyDwords ? p.captured : kCpShaderBodyDwords) * 4u;
    };
    std::memcpy(o, i, vs + body + cap(s.vsProgram));
    std::memcpy(o + vs + prog, i + vs + prog, ps + body + cap(s.psProgram) - (vs + prog));
    std::memcpy(o + ps + prog, i + ps + prog, bank - (ps + prog));
    d.constBank = s.constBank;
}

struct DrawMarkerCommand {
    uint32_t seq;
    uint32_t prim;
    uint32_t numIdx;
};

struct ResizeCommand {
    uint32_t width;
    uint32_t height;
};

struct ResolveCommand {
    uint32_t flags;
    uint32_t surfaceInfo, colorInfo, depthInfo, scissorBr;
    uint32_t copyControl, copyDestBase, copyDestPitch, copyDestInfo;
    int32_t  rect[4];
    uint32_t hasRect;
    int32_t  destX, destY;

    uint32_t colorClear[2], depthClear;
    uint32_t seq;
    uint64_t commandOrder = 0;
    uint32_t rbTicket = 0;
};

inline std::atomic<uint32_t> g_vinylRbDone{0};
inline std::atomic<uint32_t> g_vinylRbIssued{0};
inline std::atomic<uint32_t> g_vinylDestBase[4]{};
inline bool VinylReadbackOn() {
    static const bool on = [] { const char* e = std::getenv("MCLA_VINYL_READBACK"); return !(e && e[0] == '0'); }();
    return on;
}

struct ClearCommand {
    uint32_t flags;
    uint32_t surfaceInfo, colorInfo, depthInfo, scissorBr;
    float    color[4];
    float    z;
    uint32_t stencil;
    uint32_t nRects;
    int32_t  rect[8][4];
    uint32_t seq;
};

struct QueryOpCommand {
    enum class Op : uint8_t {
        End = 1,
        Begin = 2,
    };
    uint32_t queryVa = 0;
    uint32_t reportVa = 0;
    uint32_t reportCount = 1;
    uint32_t reportVas[8] = {};
    uint8_t  flags = 0;
    uint8_t  queryType = 9;
    uint16_t _pad = 0;
};

struct RenderCommand {
    enum Type : uint8_t {
        DRAW_INDEXED,
        SET_PIPELINE_STATE,
        SET_VERTEX_BUFFERS,
        SET_INDEX_BUFFER,
        PRESENT,
        SET_RENDER_STATE,
        NOOP,
        INIT_D3D12,
        DRAW_CAPTURED,
        DRAW_MARKER,
        RESIZE,
        RESOLVE_GUEST,
        CLEAR_GUEST,
        QUERY_OP,
    };

    Type type;
    std::variant<
        DrawIndexedCommand,
        SetPipelineStateCommand,
        SetVertexBuffersCommand,
        SetIndexBufferCommand,
        PresentCommand,
        SetRenderStateCommand,
        InitD3D12Command,
        DrawCapturedCommand,
        DrawMarkerCommand,
        ResizeCommand,
        ResolveCommand,
        ClearCommand,
        QueryOpCommand
    > data;
    uint64_t commandOrder = 0;
};

inline bool IsHeartbeatPresent(const RenderCommand& c) {
    if (c.type != RenderCommand::PRESENT) return false;
    const auto& p = std::get<PresentCommand>(c.data);
    return p.frameNumber == 0 && p.obj == 0 && p.swapInfo == 0;
}

inline bool IsSheddable(const RenderCommand& c) {
    switch (c.type) {
        case RenderCommand::DRAW_INDEXED:
        case RenderCommand::DRAW_MARKER:
        case RenderCommand::SET_RENDER_STATE:
        case RenderCommand::SET_PIPELINE_STATE:
        case RenderCommand::SET_VERTEX_BUFFERS:
        case RenderCommand::SET_INDEX_BUFFER:
        case RenderCommand::NOOP:
            return true;
        case RenderCommand::PRESENT:
            return IsHeartbeatPresent(c);
        default:
            return false;
    }
}

struct ShedCounters {
    uint64_t refusedSheddable = 0;
    uint64_t evictedSheddable = 0;
    uint64_t evictedDurable = 0;
    uint64_t consumerDropped = 0;
    uint64_t depth() const {
        return refusedSheddable + evictedSheddable + evictedDurable +
               consumerDropped;
    }
};

struct QueuePerfCounters {
    uint64_t waits = 0;
    uint64_t timeouts = 0;
    int64_t waitNs = 0;
    int64_t maxWaitNs = 0;
    size_t depth = 0;
    uint32_t producersWaiting = 0;
    bool stalled = false;
};

class CommandQueue {
public:

    static constexpr size_t kShedDepth = 60;
    static constexpr uint32_t kFullWaitMs = 250;

    explicit CommandQueue(size_t maxCapacity = 4096)
        : maxCapacity_(maxCapacity), shutdown_(false) {}

    ~CommandQueue() {
        shutdown();
    }

    void push(const RenderCommand& cmd) { push(RenderCommand(cmd)); }

    void push(RenderCommand&& cmd) {

        const bool sheddable = IsSheddable(cmd);
        if (cmd.type == RenderCommand::PRESENT) {
            if (auto* p = std::get_if<PresentCommand>(&cmd.data)) {
                p->enqNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            }
        }
        pushImpl(sheddable, [&] {
            cmd.commandOrder = nextCommandOrder_++;
            queue_.push(std::move(cmd), maxCapacity_ + kRingSlack);
        });
    }

    void push_draw(const DrawCapturedCommand& dc) {
        if (!CmdRing::On()) {
            RenderCommand c;
            c.type = RenderCommand::DRAW_CAPTURED;
            c.data = dc;
            push(std::move(c));
            return;
        }
        pushImpl(false, [&] {
            RenderCommand& slot = queue_.push_slot(maxCapacity_ + kRingSlack);
            slot.commandOrder = nextCommandOrder_++;
            slot.type = RenderCommand::DRAW_CAPTURED;
            CopyDrawPrefix(slot.data.emplace<DrawCapturedCommand>(DrawCapturedCommand::NoInit{}), dc);
        });
    }
private:
    template <class Insert>
    void pushImpl(bool sheddable, Insert&& insert) {
        std::unique_lock lock(mutex_);
        if (shutdown_) return;

        if (queue_.size() >= kShedDepth && sheddable) {
            refusedSheddable_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        if (queue_.size() >= maxCapacity_ && !consumerStalled_) {

            const size_t resumeAt = ResumeAt();
            ++producersWaiting_;
            const auto waitBegin = std::chrono::steady_clock::now();
            fullWaits_.fetch_add(1, std::memory_order_relaxed);
            consumerStalled_ = !notFull_.wait_for(lock, std::chrono::milliseconds(kFullWaitMs), [this, resumeAt] {
                return queue_.size() < resumeAt || shutdown_;
            });
            const int64_t waitNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - waitBegin).count();
            fullWaitNs_.fetch_add(waitNs, std::memory_order_relaxed);
            int64_t prevMax = fullWaitMaxNs_.load(std::memory_order_relaxed);
            while (waitNs > prevMax && !fullWaitMaxNs_.compare_exchange_weak(prevMax, waitNs, std::memory_order_relaxed)) {}
            if (consumerStalled_) fullWaitTimeouts_.fetch_add(1, std::memory_order_relaxed);
            --producersWaiting_;
            if (shutdown_) return;
        }

        if (!inFlight_ && peeked_ == 0 && queue_.size() >= maxCapacity_ && !queue_.empty()) {

            if (IsSheddable(queue_.front())) {
                evictedSheddable_.fetch_add(1, std::memory_order_relaxed);
            } else {
                evictedDurable_.fetch_add(1, std::memory_order_relaxed);
            }
            queue_.pop();
        }
        if (queue_.full()) {
            (sheddable ? evictedSheddable_ : evictedDurable_).fetch_add(1, std::memory_order_relaxed);
            return;
        }
        insert();
        notEmpty_.notify_one();
    }
public:

    RenderCommand* pop_ref() {
        std::unique_lock lock(mutex_);
        notEmpty_.wait(lock, [this] { return !queue_.empty() || shutdown_; });
        if (shutdown_ && queue_.empty()) return nullptr;
        inFlight_ = true;
        if (OldStallLatch()) consumerStalled_ = false;
        return &queue_.front();
    }

    size_t peek_batch(RenderCommand** out, size_t maxCount) {
        std::unique_lock lock(mutex_);
        notEmpty_.wait(lock, [this] { return queue_.size() > peeked_ || shutdown_; });
        const size_t avail = queue_.size() - peeked_;
        if (avail == 0) return 0;
        if (OldStallLatch()) consumerStalled_ = false;
        const size_t n = avail < maxCount ? avail : maxCount;
        for (size_t i = 0; i < n; ++i) out[i] = &queue_.at(peeked_++);
        return n;
    }
    static bool PeekSupported() { return CmdRing::On(); }
    void pop_done(size_t count = 1u) {
        std::unique_lock lock(mutex_);
        if (peeked_ != 0) {
            const size_t done = count < peeked_ ? count : peeked_;
            for (size_t i = 0; i < done; ++i) queue_.pop();
            peeked_ -= done;
            NotifyNotFull(done > 1u);
            return;
        }
        if (!inFlight_) return;
        inFlight_ = false;
        queue_.pop();
        NotifyNotFull();
    }

    void pop_draw_burst(std::vector<RenderCommand>& out, size_t maxBurst) {
        std::unique_lock lock(mutex_);
        while (out.size() < maxBurst && !queue_.empty() &&
               queue_.front().type == RenderCommand::DRAW_CAPTURED) {
            out.push_back(std::move(queue_.front()));
            queue_.pop();
        }
        if (out.size() > 1) {
            if (OldStallLatch()) consumerStalled_ = false;
            NotifyNotFull();
            notFull_.notify_all();
        }
    }

    void shutdown() {
        std::lock_guard lock(mutex_);
        shutdown_ = true;
        notEmpty_.notify_all();
        notFull_.notify_all();
    }

    size_t size() const {
        std::lock_guard lock(mutex_);
        return queue_.size();
    }

    ShedCounters Shed() const {
        ShedCounters s;
        s.refusedSheddable = refusedSheddable_.load(std::memory_order_relaxed);
        s.evictedSheddable = evictedSheddable_.load(std::memory_order_relaxed);
        s.evictedDurable = evictedDurable_.load(std::memory_order_relaxed);
        s.consumerDropped = consumerDropped_.load(std::memory_order_relaxed);
        return s;
    }

    void NoteConsumerDrop() {
        consumerDropped_.fetch_add(1, std::memory_order_relaxed);
    }

    QueuePerfCounters PerfExchange() {
        std::lock_guard lock(mutex_);
        QueuePerfCounters p;
        p.waits = fullWaits_.exchange(0, std::memory_order_relaxed);
        p.timeouts = fullWaitTimeouts_.exchange(0, std::memory_order_relaxed);
        p.waitNs = fullWaitNs_.exchange(0, std::memory_order_relaxed);
        p.maxWaitNs = fullWaitMaxNs_.exchange(0, std::memory_order_relaxed);
        p.depth = queue_.size();
        p.producersWaiting = producersWaiting_;
        p.stalled = consumerStalled_;
        return p;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable notEmpty_;
    std::condition_variable notFull_;
    static constexpr size_t kRefill = 512;
    static bool Hysteresis() {
        static const bool on = [] { const char* e = std::getenv("MCLA_NO_QUEUE_HYST"); return !(e && e[0] == '1'); }();
        return on;
    }
    static bool OldStallLatch() {
        static const bool old = [] { const char* e = std::getenv("MCLA_NO_QUEUE_STALL_LATCH"); return e && e[0] == '1'; }();
        return old;
    }
    size_t ResumeAt() const {
        return Hysteresis() && maxCapacity_ > 2 * kRefill ? maxCapacity_ - kRefill : maxCapacity_;
    }

    void NotifyNotFull(bool batch = false) {
        const bool canResume = queue_.size() < ResumeAt();
        if (canResume) consumerStalled_ = false;
        if (producersWaiting_ != 0 && canResume) {
            if (batch && producersWaiting_ > 1u) notFull_.notify_all();
            else notFull_.notify_one();
        }
    }
    uint32_t producersWaiting_ = 0;
    bool consumerStalled_ = false;
    bool inFlight_ = false;
    size_t peeked_ = 0;

    struct CmdRing {
        static bool On() {
            static const bool on = [] { const char* e = std::getenv("MCLA_NO_QUEUE_RING"); return !(e && e[0] == '1'); }();
            return on;
        }
        std::queue<RenderCommand> dq;
        std::unique_ptr<RenderCommand[]> buf;
        size_t cap = 0, head = 0, n = 0;
        size_t size() const { return On() ? n : dq.size(); }
        bool empty() const { return size() == 0; }
        RenderCommand& front() { return On() ? buf[head] : dq.front(); }
        const RenderCommand& front() const { return On() ? buf[head] : dq.front(); }
        bool full() const { return On() && buf && n == cap; }
        RenderCommand& at(size_t i) { size_t t = head + i; if (t >= cap) t -= cap; return buf[t]; }
        void pop() {
            if (!On()) { dq.pop(); return; }
            buf[head] = RenderCommand{};
            head = (head + 1u == cap) ? 0u : head + 1u;
            --n;
        }
        RenderCommand& push_slot(size_t capacity) {
            if (!buf) { cap = capacity; buf.reset(new RenderCommand[cap]); }
            size_t t = head + n; if (t >= cap) t -= cap;
            ++n;
            return buf[t];
        }
        void push(RenderCommand&& c, size_t capacity) {
            if (!On()) { dq.push(std::move(c)); return; }
            if (!buf) { cap = capacity; buf.reset(new RenderCommand[cap]); }
            size_t t = head + n; if (t >= cap) t -= cap;
            buf[t] = std::move(c);
            ++n;
        }
    };
    static constexpr size_t kRingSlack = 256;
    CmdRing queue_;
    uint64_t nextCommandOrder_ = 1;
    size_t maxCapacity_;
    std::atomic<bool> shutdown_;

    std::atomic<uint64_t> refusedSheddable_{0};
    std::atomic<uint64_t> evictedSheddable_{0};
    std::atomic<uint64_t> evictedDurable_{0};
    std::atomic<uint64_t> consumerDropped_{0};
    std::atomic<uint64_t> fullWaits_{0};
    std::atomic<uint64_t> fullWaitTimeouts_{0};
    std::atomic<int64_t> fullWaitNs_{0};
    std::atomic<int64_t> fullWaitMaxNs_{0};
};

extern CommandQueue g_commandQueue;

}

namespace mcla::gpu {

uint32_t CpXenosFormatToDxgi(uint32_t fmt, bool *known);

uint32_t CpXenosFormatBytes(uint32_t fmt);

const char *CpXenosFormatName(uint32_t fmt);

}
