#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include "renderer/frame_epochs.h"
#include <unordered_map>
#include <vector>

#include "render_queue.h"
#include "d3d12_p0_audit.h"
#include "renderer/resource_cache.h"
#include "renderer/pipeline_cache.h"
#include "renderer/texture_decode.h"
#include "renderer/trace_types.h"

struct F9Draw;

namespace mcla::native {

inline std::atomic<uint64_t> g_fenceWaitNs{0}, g_fenceWaitBlocked{0}, g_fenceWaitCalls{0};

inline std::atomic<uint64_t> g_p0BlackSnapSkip{0}, g_p0BlackSnapChg{0}, g_p0BlackFolded{0},
    g_p0BlackStage1Skip{0}, g_p0BlackGeoDrop{0}, g_p0BlackRectDirty{0};
inline std::atomic<uint32_t> g_p0BlackRectSeq{0}, g_p0BlackRectWhy{0};

inline bool DepthCompareMirrored() {
    static const bool s = [] { const char* e = std::getenv("MCLA_DEPTH_MIRROR"); return !(e && e[0] == '0'); }();
    return s;
}

void SetSdlWindowFlags(uint64_t flags);
uint64_t GetSdlWindowFlags();

class D3D12Backend {
public:
    static constexpr uint32_t kBufferCount = 3;
    static bool PrecachePipelines();

    struct GraphicsSettings {
        uint32_t internalWidth = 1280;
        uint32_t internalHeight = 720;
        float    renderScale = 1.0f;
        bool     aspectCorrection = true;
        bool     vsync = true;

        float    guestAspectRatio = 16.0f / 9.0f;
        float    hudScale = 1.0f;
    };

    struct DeviceCapabilities {
        bool     probed = false;
        bool     tearingSupported = false;
        bool     hdrDisplayCapable = false;
        bool     hdr10SwapChainSupport = false;
        float    hdrMaxLuminance = 0.0f;
        float    hdrMinLuminance = 0.0f;
        float    hdrMaxFullFrameLuminance = 0.0f;
        uint32_t shaderModel = 0;
        uint32_t dxrTier = 0;
        bool     waveOpsSupported = false;
        uint32_t waveLaneCountMin = 0;
        bool     fp16Supported = false;
        uint64_t gpuTimestampFrequency = 0;
    };

    D3D12Backend();
    ~D3D12Backend();

    bool Initialize(HWND hwnd, uint32_t width, uint32_t height);
    void Shutdown();

    bool IsInitialized() const { return m_initialized; }

    bool Resize(uint32_t width, uint32_t height);

    bool BeginFrame();
    bool BeginFrameForDraw();
    bool ClearAndPresent(float r, float g, float b, float a);

    bool PresentBgra(uint32_t width, uint32_t height, const uint8_t* pixels);

    struct GuestTextureEntry;
    struct DrawRecorder;
    struct PreparedDraw;

    struct DynamicMeshDesc {
        uint32_t psoRtvFormat = 0;
        uint64_t commandOrder = 0;
        bool psoRtvKnown = false;
        uint8_t psoRtvCount = 0;
        uint8_t psoRtvMask = 0;
        std::array<uint32_t, 8> psoRtvFormats{};

        bool guestVpValid = false;
        bool rawVb = false;
        float guestVpX = 0, guestVpY = 0, guestVpW = 0, guestVpH = 0;
        bool winScissorValid = false;
        int32_t winScissorL = 0, winScissorT = 0, winScissorR = 0, winScissorB = 0;
        uint32_t clipExtW = 0, clipExtH = 0;
        bool guestDepthClearValid = false;
        bool stencilOn = false;
        uint32_t stencilRef = 0;
        uint32_t guestDepthClear = 0;
        float guestVpMinZ = 0.0f, guestVpMaxZ = 1.0f;
        bool depthMirrored = true;
        uint8_t psoPath = 0;
        const void* vertexBytes = nullptr;
        uint32_t vertexBytesSize = 0;
        uint64_t vbDedupeKey = 0;
        uint32_t vertexStride = 0;
        uint32_t vertexCount = 0;

        bool indexed = false;
        const void* indexBytes = nullptr;
        uint32_t indexBytesSize = 0;
        DXGI_FORMAT indexFormat = DXGI_FORMAT_R16_UINT;
        D3D12_GPU_VIRTUAL_ADDRESS cachedIndexGpu = 0;
        uint32_t cachedIndexBytesSize = 0;

        const void* guestConstBytes = nullptr;
        uint32_t guestConstBytesSize = 0;

        uint64_t vsConstPreHash = 0;
        uint64_t psConstPreHash = 0;
        uint64_t psProgramHash = 0;
        uint64_t vsProgramHash = 0;
        uint32_t f9PsSource = 0;
        uint32_t guestBlendControl0 = 0, guestColorMask = 0, guestDepthControl = 0;

        const void* guestPsConstBytes = nullptr;
        uint32_t guestPsConstBytesSize = 0;
        uint32_t indexCount = 0;

        const GuestTextureEntry* guestTextures = nullptr;
        uint32_t guestTextureCount = 0;
        bool hasGuestSampler = false;
        native::HostSamplerDesc guestSampler = {};

        bool hasGuestSamplerTable = false;
        native::HostSamplerDesc guestSamplerTable[renderer::kShaderSamplerCount] = {};
        uint32_t guestSamplerMask = 0;
        uint32_t activeSamplerMask = 0;

        D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        uint32_t xenosPrimType = 0;
        uint32_t startIndexLocation = 0;
        int32_t baseVertexLocation = 0;

        bool usePrecompiledPipeline = false;

        bool hasRt = false;
        uint32_t rtSurfaceInfo = 0, rtColorInfo = 0, rtDepthInfo = 0, rtScissorBr = 0;

        struct VertexStreamDesc {
            const void* bytes = nullptr;
            uint32_t bytesSize = 0;
            uint32_t stride = 0;
        };
        uint32_t streamCount = 0;
        VertexStreamDesc streams[4] = {};

        D3D12_GPU_VIRTUAL_ADDRESS residentVbGpu[4] = {};
        uint32_t residentVbBytes[4] = {};
        uint32_t residentVbStride[4] = {};
        D3D12_GPU_VIRTUAL_ADDRESS residentIbGpu = 0;
        uint32_t residentIbBytes = 0;

        uint32_t rtColorInfoMrt[4] = {};
        uint8_t rtActiveMask = 1;
        uint8_t rtCount = 1;
    };

    static bool MapXenosPrimType(uint32_t primType, D3D_PRIMITIVE_TOPOLOGY& out,
                                 bool hasGeometryStage = false);

    static void F9RequestCapture(float u01, float v01);
    static bool F9Active();
    static uint32_t F9NotePsHlsl(uint64_t psHash, const std::string& hlsl);

    static uint64_t PrimTypeRefusalCount(uint32_t primType);
    static uint64_t PrimTypeRefusalTotal();

    bool DrawTestMeshedTriangle(uint32_t frame);

    bool DrawDynamicMesh(const DynamicMeshDesc& desc);

    bool DrawDynamicMeshWithPipeline(const DynamicMeshDesc& desc,
                                     ID3D12PipelineState* pipeline);
    bool DrawDynamicMeshWithPipeline(const DynamicMeshDesc& desc,
                                     ID3D12PipelineState* pipeline, DrawRecorder* rec);
    bool DrawDynamicMeshWithPipeline(const DynamicMeshDesc& desc,
                                     ID3D12PipelineState* pipeline, DrawRecorder& rec);

    static uint32_t ConfiguredMtWorkerCount();
    static uint64_t HashConstantBank(const void* guestBytes, uint32_t guestSize);

    static uint64_t HashConstantBankMemo(const void* guestBytes, uint32_t guestSize);
    bool BeginBurstSession();
    void ComputeGuestPassKeys(const DynamicMeshDesc& desc,
                              uint64_t& outRtKey, uint64_t& outDsKey, uint32_t& outGuestH) const;
    bool BeginPreparedPass(const DynamicMeshDesc& desc, uint32_t overrideMinH);
    bool PrepareDrawStage2(PreparedDraw& prep);
    bool DrawPreparedStage3(const PreparedDraw& prep, DrawRecorder& rec);
    bool ExecuteFoldedClearRect(const PreparedDraw& prep);
    bool FlushActiveCommandLists();

    bool ExecuteQueryOp(const QueryOpCommand& qc);
    void PollPendingOcclusionQueries();
    bool HasActiveOcclusionQueries() const { return !m_activeOccSlots.empty(); }

    bool UploadPersistentGeo(uint64_t key, uint64_t contentHash,
                             const void* data, uint32_t sizeBytes,
                             D3D12_RESOURCE_STATES targetState,
                             D3D12_GPU_VIRTUAL_ADDRESS& outGpuVa,
                             std::vector<uint64_t>* outEvictedKeys = nullptr);
    void ReleasePersistentGeo(uint64_t key);

    void RecordSilentDrawReturn(const char* gate, uint32_t a = 0, uint32_t b = 0,
                                uint32_t c = 0);

    enum class BeginFrameGate : uint32_t {
        kNotInitialized = 0,
        kAlreadyInFrame = 1,
        kFenceGate = 2,
        kAllocatorReset = 3,
        kCommandListReset = 4,
        kCount
    };
    void RecordBeginFrameRefusal(BeginFrameGate gate, uint32_t a = 0, uint32_t b = 0);

    void AbandonFrame(const char* owner);

    renderer::PipelineCache& GetPipelineCache() { return m_pipelineCache; }

    struct DrawStats {
        uint64_t drawsIssued = 0;
        uint64_t uploadsBytes = 0;
        uint64_t bytesThisFrame = 0;
        uint64_t cacheHits = 0;
        uint64_t cacheMisses = 0;
    };
    const DrawStats& Stats() const { return m_stats; }

    uint32_t m_drawRefuseLine = 0;
    uint32_t DrawRefuseLine() const { return m_drawRefuseLine; }

    uint32_t BoundRtvFormat() const { return m_boundRtvFormat; }

    bool RenderThreadPixelsValid() const {
        return m_lastPixelValid && m_lastPixelTotal > 0 &&
               m_lastPixelTotal == static_cast<uint64_t>(m_width) * m_height;
    }
    uint32_t RenderThreadPixelX() const { return m_lastPixelX; }
    uint32_t RenderThreadPixelY() const { return m_lastPixelY; }
    uint8_t RenderThreadPixelR() const { return m_lastPixelR; }
    uint8_t RenderThreadPixelG() const { return m_lastPixelG; }
    uint8_t RenderThreadPixelB() const { return m_lastPixelB; }
    uint8_t RenderThreadPixelA() const { return m_lastPixelA; }
    uint64_t RenderThreadNonBlackPixels() const { return m_lastPixelNonBlack; }
    uint64_t RenderPixelCensusTotal() const { return m_lastPixelTotal; }
    uint32_t RenderThreadPixelRowPitch() const { return m_lastPixelRowPitch; }
    uint64_t RenderThreadMaxChannel() const { return m_lastPixelMaxChannel; }
    double RenderThreadMeanChannel() const { return m_lastPixelMeanChannel; }
    uint64_t DrawReadbackCompletions() const { return m_drawReadbackCompletions; }

    enum class FrameOwner : uint8_t { None = 0, Draw = 1, Blit = 2, Clear = 3 };
    static const char* FrameOwnerName(FrameOwner owner);

    uint64_t PresentedFrames() const { return m_presentedFrames; }
    uint64_t m_edWorld0 = 0;

    bool CreateDecodedTexture(const uint8_t* linearPixels, uint32_t width,
                              uint32_t height, uint32_t dxgiFormat);

    struct TextureImportDesc {
        const native::TextureImportPlan* plan = nullptr;
        const uint8_t* mipPayloads[native::kTextureMaxMips] = {};
        uint32_t mipBytes[native::kTextureMaxMips] = {};
        uint32_t mipCount = 1;
        bool generateMipChain = false;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t srvSlot = kTexture2DSlot;

        bool payloadAlreadyExpanded = false;
        const uint8_t* expMipPayloads[native::kTextureMaxMips] = {};
        uint32_t expMipBytes[native::kTextureMaxMips] = {};

        Microsoft::WRL::ComPtr<ID3D12Resource>* outTexture = nullptr;

        D3D12_GPU_DESCRIPTOR_HANDLE* outSrvGpu = nullptr;

        uint32_t* outHeapIndex = nullptr;
        uint64_t* outHeapOffset = nullptr;
        uint64_t* outHeapSize = nullptr;
    };
    bool CreateDecodedTexture(const TextureImportDesc& desc);
    bool CreateDecodedTexture(const TextureImportDesc& desc, ID3D12GraphicsCommandList* recordCl, bool allowMipgen);

    enum class TextureBackendRefusal : uint32_t {
        Unlisted = 0,
        LegacyUnsupportedDxgi,
        LegacyBadArgs,
        NoHostFormat,
        ZeroExtent,
        MipCountOutOfRange,
        MipChainAndGenerate,
        MipLevelHasNoPayload,
        MipZeroHasNoPayload,
        SrvSlotOutOfRange,
        ShortPayload,
        MipgenFailed,
        kCount,
    };

    struct GuestTextureEntry {
        uint64_t drawOrder = 0;
        uint32_t descriptorIndex = 0;
        uint8_t descriptorBytes[24] = {};
        const uint8_t* mipPayloads[native::kTextureMaxMips] = {};
        uint32_t mipBytes[native::kTextureMaxMips] = {};
        uint32_t mipCount = 0;

        uint64_t contentId = 0;
        const uint8_t* expPayloads[native::kTextureMaxMips] = {};
        uint32_t expBytes[native::kTextureMaxMips] = {};
    };

    static void ClearFrameTextures();
    uint32_t BindGuestTextures(const GuestTextureEntry* entries, uint32_t count);
    uint32_t BindGuestTextures(const GuestTextureEntry* entries, uint32_t count, DrawRecorder* rec);
    uint32_t BindGuestTextures(const GuestTextureEntry* entries, uint32_t count, DrawRecorder& rec);

    static bool GuestSamplerTableEnabled();
    bool BindGuestSampler(const native::HostSamplerDesc& hostSampler);
    bool BindGuestSampler(const native::HostSamplerDesc& hostSampler, ID3D12GraphicsCommandList* cl, bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut);

    bool BindGuestSamplerTable(const native::HostSamplerDesc* table, uint32_t mask);
    bool BindGuestSamplerTable(const native::HostSamplerDesc* table, uint32_t mask, ID3D12GraphicsCommandList* cl, bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut);

    void BindDecodedTexture();
    void BindDecodedTexture(ID3D12GraphicsCommandList* cl, D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpu, bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE samplerTableGpu);

    bool CreatePipelineFromDxil(const std::vector<uint8_t>& vsDxil,
                                const std::vector<uint8_t>& psDxil,
                                const std::vector<D3D12_INPUT_ELEMENT_DESC>& inputLayout,
                                const renderer::PipelineState& state,
                                Microsoft::WRL::ComPtr<ID3D12PipelineState>& outPso);

    std::vector<D3D12_INPUT_ELEMENT_DESC>
    BuildInputLayoutFromGrcFvf(const native::GrcFvfDesc& grcFvf);

    bool UploadPacketGeometry(const native::DrawPacket& packet,
                              D3D12_GPU_VIRTUAL_ADDRESS& vbGpu,
                              D3D12_GPU_VIRTUAL_ADDRESS& ibGpu,
                              uint32_t& vertexStride,
                              uint32_t& vertexCount,
                              uint32_t& indexCount,
                              DXGI_FORMAT& indexFormat);

    bool CreateRenderTargetView(ID3D12Resource* texture, DXGI_FORMAT format,
                                D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle);

    bool CreateDepthStencilView(ID3D12Resource* texture, DXGI_FORMAT format,
                                D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle);

    bool GenerateMipmaps(ID3D12Resource* texture, uint32_t mipLevels);

    bool CreateMipGenPipeline();

    bool EnsureMipGenPipeline();

    bool CreateSamplerHeap();

    bool ResolveRenderTarget(ID3D12Resource* srcRt, ID3D12Resource* dstTexture,
                             DXGI_FORMAT format);

    DXGI_FORMAT ActiveGuestRtFormat() const { return (m_guestRtValid && m_guestRt) ? m_guestRt->GetDesc().Format : DXGI_FORMAT_R8G8B8A8_UNORM; }
    bool ExecuteGuestResolve(const native::ResolveCommand& rc);
    void ExecuteGuestClear(const native::ClearCommand& cc);

    bool GetResolvedTexture(uint32_t guestBase, ID3D12Resource** res, DXGI_FORMAT* fmt,
                            uint64_t drawOrder = 0) const;

    static DXGI_FORMAT GuestDepthDxgiFormat(bool hasRt, uint32_t rtDepthInfo);
    uint32_t XuvRsMask(const GuestTextureEntry* entries, uint32_t count, uint32_t& scaleOut) const;
    void NoteRsResolveBase(uint32_t base);
    std::atomic<uint64_t> m_rsResolveBases[1024] = {};

    bool TransitionResource(ID3D12Resource* resource,
                            D3D12_RESOURCE_STATES stateBefore,
                            D3D12_RESOURCE_STATES stateAfter,
                            UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            ID3D12GraphicsCommandList* cl = nullptr);

    static constexpr uint32_t kMaxPreparedTextureSlots = 32;

    struct PreparedDraw {
        uint64_t drawSeq = 0;
        uint64_t commandOrder = 0;

        std::vector<uint8_t> vb;
        std::array<std::vector<uint8_t>, 3> vbStreamsExtra{};
        std::array<uint32_t, 4> streamStrides{};
        std::vector<uint8_t> ib;
        std::vector<D3D12_INPUT_ELEMENT_DESC> inputLayout;
        std::vector<GuestTextureEntry> guestTextures;
        std::vector<std::shared_ptr<const std::vector<uint8_t>>> texHold;
        std::vector<std::vector<uint8_t>> texOwnedPayloads;
        std::array<uint8_t, 4096> vsBank{};
        std::array<uint8_t, 4096> psBank{};
        std::shared_ptr<const DrawConstBank> constBank;
        uint32_t vsConstBytesSize = 0;
        uint32_t psConstBytesSize = 0;
        uint64_t vsConstHash = 0;
        uint64_t psConstHash = 0;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipePso;
        ID3D12PipelineState* pso = nullptr;
        bool hasGeometryStage = false;
        DynamicMeshDesc desc{};

        bool vbCleanHit[4] = {};
        bool vbCheckPersistent[4] = {};
        uint64_t vbPersistentKey[4] = {};
        uint64_t vbContentHash[4] = {};
        uint32_t vbBasePage[4] = {};
        uint32_t vbPageCount[4] = {};
        std::vector<uint32_t> vbEpochSnap[4];
        bool ibCleanHit = false;
        bool ibCheckPersistent = false;
        uint64_t ibPersistentKey = 0;
        uint64_t ibContentHash = 0;
        uint32_t ibBasePage = 0;
        uint32_t ibPageCount = 0;
        std::vector<uint32_t> ibEpochSnap;

        bool foldedClearRect = false;
        uint8_t clearFlags = 0;
        float clearColor[4] = {};
        float clearDepth = 1.0f;
        uint32_t clearRectCount = 0;
        D3D12_RECT clearRects[8] = {};
        uint64_t clearVsHash = 0;
        uint64_t clearPsHash = 0;

        bool valid = false;
        bool forceMainThread = false;
        uint32_t xenosPrimType = 0;
        uint32_t origVerts = 0;
        uint32_t origIdx = 0;
        uint32_t vtxStride = 0;
        uint32_t shaderVsWords = 0;
        uint32_t shaderPsWords = 0;
        bool shaderCompiled = false;
        bool shaderRectGs = false;
        uint64_t vsHash = 0;
        uint64_t psHash = 0;
        bool drawPacketTexEnabled = false;
        uint32_t drawPacketTexCount = 0;

        bool stage2Ready = false;
        bool intoGuestRt = false;
        bool hasDsv = false;
        bool hasFallbackSrvs = false;
        bool bindTextures = false;
        bool hasSampler = false;
        uint64_t passRtKey = 0;
        uint64_t passDsKey = 0;
        uint32_t passH = 0;
        uint32_t targetW = 0;
        uint32_t targetH = 0;
        uint64_t rtvBindKey = 0;
        uint64_t dsvBindKey = 0;
        DXGI_FORMAT boundRtvFormat = DXGI_FORMAT_UNKNOWN;
        uint8_t boundRtvMask = 0;
        std::array<uint32_t, 8> boundRtvFormats{};
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = {};
        uint32_t rtvCount = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[4] = {};
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = {};
        std::array<uint32_t, kMaxPreparedTextureSlots> stagedSlots{};
        uint64_t srvTableHash = 0;
        uint32_t boundTexCount = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE resolvedSamplerGpu = {};
        p0_audit::P0SamplerOwner samplerOwner{};

        const uint8_t* ConstVsBytes() const {
            return constBank ? constBank->vs : vsBank.data();
        }
        const uint8_t* ConstPsBytes() const {
            return constBank ? constBank->ps : psBank.data();
        }

        void FinalizeDescPointers() {
            const uint8_t* constVs = ConstVsBytes();
            const uint8_t* constPs = ConstPsBytes();
            desc.vertexBytes = vb.empty() ? nullptr : vb.data();
            if (desc.streamCount > 0) {
                desc.streams[0].bytes = vb.empty() ? nullptr : vb.data();
                desc.streams[0].bytesSize = static_cast<uint32_t>(vb.size());
                desc.streams[0].stride = streamStrides[0];
                for (uint32_t s = 1; s < desc.streamCount && s < 4u; ++s) {
                    const auto& extra = vbStreamsExtra[s - 1];
                    desc.streams[s].bytes = extra.empty() ? nullptr : extra.data();
                    desc.streams[s].bytesSize = static_cast<uint32_t>(extra.size());
                    desc.streams[s].stride = streamStrides[s];
                }
            }
            desc.indexBytes = ib.empty() ? nullptr : ib.data();
            desc.guestConstBytes = (vsConstBytesSize > 0) ? constVs : nullptr;
            desc.guestConstBytesSize = vsConstBytesSize;
            desc.guestPsConstBytes = (psConstBytesSize > 0) ? constPs : nullptr;
            desc.guestPsConstBytesSize = psConstBytesSize;
            desc.guestTextures = guestTextures.empty() ? nullptr : guestTextures.data();
            desc.guestTextureCount = static_cast<uint32_t>(guestTextures.size());
        }

        void ResetForReuse() {
            drawSeq = 0;
            commandOrder = 0;
            vb.clear();
            for (auto& s : vbStreamsExtra) s.clear();
            streamStrides.fill(0);
            ib.clear();
            inputLayout.clear();
            guestTextures.clear();
            texHold.clear();
            texOwnedPayloads.clear();
            vsConstBytesSize = 0;
            psConstBytesSize = 0;
            constBank.reset();
            vsConstHash = 0;
            psConstHash = 0;
            pipePso.Reset();
            pso = nullptr;
            hasGeometryStage = false;
            desc = DynamicMeshDesc{};
            for (uint32_t s = 0; s < 4u; ++s) {
                vbCleanHit[s] = false;
                vbCheckPersistent[s] = false;
                vbPersistentKey[s] = 0;
                vbContentHash[s] = 0;
                vbBasePage[s] = 0;
                vbPageCount[s] = 0;
                vbEpochSnap[s].clear();
            }
            ibCleanHit = false;
            ibCheckPersistent = false;
            ibPersistentKey = 0;
            ibContentHash = 0;
            ibBasePage = 0;
            ibPageCount = 0;
            ibEpochSnap.clear();
            foldedClearRect = false;
            clearFlags = 0;
            clearColor[0] = clearColor[1] = clearColor[2] = clearColor[3] = 0.0f;
            clearDepth = 1.0f;
            clearRectCount = 0;
            clearVsHash = 0;
            clearPsHash = 0;
            valid = false;
            forceMainThread = false;
            xenosPrimType = 0;
            origVerts = 0;
            origIdx = 0;
            vtxStride = 0;
            shaderVsWords = 0;
            shaderPsWords = 0;
            shaderCompiled = false;
            shaderRectGs = false;
            vsHash = 0;
            psHash = 0;
            drawPacketTexEnabled = false;
            drawPacketTexCount = 0;
            stage2Ready = false;
            intoGuestRt = false;
            hasDsv = false;
            hasFallbackSrvs = false;
            bindTextures = false;
            hasSampler = false;
            passRtKey = 0;
            passDsKey = 0;
            passH = 0;
            targetW = 0;
            targetH = 0;
            rtvBindKey = 0;
            dsvBindKey = 0;
            boundRtvFormat = DXGI_FORMAT_UNKNOWN;
            boundRtvMask = 0;
            boundRtvFormats.fill(0);
            rtvHandle = {};
            rtvCount = 1;
            for (uint32_t i = 0; i < 4u; ++i) rtvHandles[i] = {};
            dsvHandle = {};
            stagedSlots.fill(0);
            srvTableHash = 0;
            boundTexCount = 0;
            resolvedSamplerGpu = {};
            samplerOwner = {};
        }
    };

    void SetBatchDrawFrames(bool on);

    bool FlushDrawFrame();

    ID3D12Device* GetDevice() const { return m_device.Get(); }
    ID3D12GraphicsCommandList* GetCommandList() const { return m_commandList.Get(); }
    ID3D12RootSignature* GetRootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* GetPrecompiledTestPipeline() const { return m_precompiledTestPipeline.Get(); }
    ID3D12PipelineState* GetPrecompiledDrawPipeline() const { return m_precompiledDrawPipeline.Get(); }
    void UpdatePrecompiledSharedConstants(const uint32_t* indices, size_t count);
    bool BindPrecompiledDrawResources(ID3D12GraphicsCommandList* cmdList);
    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }
    bool IsMinimized() const { return m_isMinimized; }

    const GraphicsSettings& GetGraphicsSettings() const { return m_graphicsSettings; }
    void SetGraphicsSettings(const GraphicsSettings& s);

    D3D12_VIEWPORT GetAspectCorrectViewport(float targetAspect = 16.0f / 9.0f) const;

    float GuestAspectRatio() const;

    bool StreamingUpload(ID3D12Resource* dest, const void* data, uint32_t size);

    void WaitForGpu();

    bool WaitForCurrentFrameGpu();

    bool MayWriteBackBuffer(FrameOwner owner);
    bool PresentOwnedFrame(FrameOwner owner);

    bool CreateUploadHeap();
    bool CreateTestRootSignature();
    bool CreatePrecompiledRootSignature();
    bool CreatePrecompiledDescriptorHeaps();
    bool CreatePrecompiledSharedConstantsBuffer();
    bool CreatePrecompiledTestPipeline();
    bool CreateTestPipeline();

    struct TexBindMemoSlot {
        uint32_t descriptorIndex = 0;
        uint32_t mipCount = 0;
        uint64_t contentId = 0;
        uint32_t resolvedKey = 0;
        uint32_t resolvedChainKey = UINT32_MAX;
        uint64_t resolvedWriteOrder = 0;
        uint64_t resolvedContentGen = 0;
        uint64_t resolvedPendingOrder = 0;
        uint64_t resolvedChainOrder = 0;
        uint8_t descriptorBytes[24] = {};
    };
    struct TexBindMemo {
        bool valid = false;
        bool hasStaged = false;
        bool usesResolvedRt = false;
        bool resolvedFallback = false;
        std::size_t resolvedMapSize = 0;
        uint64_t resolveGen = 0;
        uint64_t frameBegins = 0;
        uint32_t frameIndex = UINT32_MAX;
        uint64_t srvTableEpoch = 0;
        uint64_t rtPassEpoch = 0;
        uint64_t texUploadEpoch = 0;
        uint32_t count = 0;
        uint32_t boundCount = 0;
        uint64_t tableHash = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpu = {};
        uint32_t stagedSlots[kMaxPreparedTextureSlots] = {};
        TexBindMemoSlot slots[kMaxPreparedTextureSlots] = {};
        void Invalidate() { valid = false; hasStaged = false; }
    };
    struct DrawRecorder {
        uint32_t index = 0;
        ID3D12GraphicsCommandList* list = nullptr;
        size_t uploadOffset = 0;
        size_t uploadRegionBase = 0;
        size_t uploadSubRegionSize = 0;
        uint32_t srvRingBase = 0;
        uint32_t srvRingTables = 0;
        uint32_t srvRingOffset = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpu = {};
        D3D12_GPU_DESCRIPTOR_HANDLE samplerTableGpu = {};

        bool heapsBound = false;
        bool descriptorHeapsSet = false;
        ID3D12DescriptorHeap* boundSamplerHeap = nullptr;
        ID3D12RootSignature* boundRootSig = nullptr;
        ID3D12PipelineState* boundPso = nullptr;
        int32_t boundStencilRef = -1;
        D3D12_PRIMITIVE_TOPOLOGY boundTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        D3D12_GPU_DESCRIPTOR_HANDLE boundSrvTableGpu = {};
        D3D12_GPU_DESCRIPTOR_HANDLE boundSamplerTableGpu = {};
        D3D12_GPU_VIRTUAL_ADDRESS boundCbGpu = 0;
        D3D12_GPU_VIRTUAL_ADDRESS boundPsGpu = 0;
        TexBindMemo texBindMemo{};
        bool viewportValid = false;
        D3D12_VIEWPORT lastViewport{};
        D3D12_RECT lastScissor{};
        uint32_t boundVbCount = 0;
        std::array<D3D12_VERTEX_BUFFER_VIEW, 4> boundVbViews{};
        bool boundIbValid = false;
        D3D12_INDEX_BUFFER_VIEW boundIbView{};
        bool boundTargetsValid = false;
        uint64_t boundRtvKey = 0;
        uint64_t boundDsvKey = 0;
        bool drawIssued = false;

        uint64_t drawsIssued = 0;
        uint64_t uploadsBytes = 0;
        uint64_t bytesThisFrame = 0;
        bool drewIntoGuestRt = false;
        bool wroteBackBuffer = false;

        bool cbValid = false, psValid = false;
        uint64_t cbFrameIndex = UINT64_MAX, psFrameIndex = UINT64_MAX;
        uint64_t cbHash = 0, psHash = 0;
        D3D12_GPU_VIRTUAL_ADDRESS cbGpu = 0, psGpu = 0;
        renderer::ConstantBankPack cbPack{}, psPack{};
        bool psZeroPath = false;
        std::array<uint8_t, 4096> psCpuBytes{};
        bool listOpen = false;
        bool failedAbort = false;
        uint64_t cacheHits = 0;
        uint64_t cachePipelineDraws = 0;
        uint64_t psoBoundDraws = 0;
        uint64_t constBankDraws = 0;
        uint64_t omSetCalls = 0;
        uint64_t omSetSkips = 0;
        uint32_t srvRingClampedCount = 0;
        void ResetListBindState() {
            heapsBound = false;
            descriptorHeapsSet = false;
            boundSamplerHeap = nullptr;
            boundRootSig = nullptr;
            boundPso = nullptr;
            boundStencilRef = -1;
            boundTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
            boundSrvTableGpu = {};
            boundSamplerTableGpu = {};
            boundCbGpu = 0;
            boundPsGpu = 0;
            texBindMemo.Invalidate();
            viewportValid = false;
            lastViewport = D3D12_VIEWPORT{};
            lastScissor = D3D12_RECT{};
            boundVbCount = 0;
            boundIbValid = false;
            boundTargetsValid = false;
            boundRtvKey = 0;
            boundDsvKey = 0;
        }
        void ResetFrameAccumulators() {
            drawIssued = false;
            failedAbort = false;
            drawsIssued = 0;
            uploadsBytes = 0;
            bytesThisFrame = 0;
            drewIntoGuestRt = false;
            wroteBackBuffer = false;
            cacheHits = 0;
            cachePipelineDraws = 0;
            psoBoundDraws = 0;
            constBankDraws = 0;
            omSetCalls = 0;
            omSetSkips = 0;
            srvRingClampedCount = 0;
        }
    };
    uint8_t* MapUpload(size_t size, size_t alignment, D3D12_GPU_VIRTUAL_ADDRESS& gpu);
    uint8_t* MapUpload(size_t size, size_t alignment, D3D12_GPU_VIRTUAL_ADDRESS& gpu, DrawRecorder& rec);

    Microsoft::WRL::ComPtr<ID3D12Resource> m_uploadHeap;
    size_t m_uploadCapacity = 0;
    size_t m_uploadRegionSize = 0;
    size_t m_mainUploadRegionSize = 0;
    size_t m_uploadOffset = 0;

    uint64_t m_uploadEpoch = 0;
    std::unordered_map<uint64_t, std::pair<uint64_t, D3D12_GPU_VIRTUAL_ADDRESS>> m_vbDedupe;
    static constexpr uint32_t kMaxMtRecorders = 8;

    size_t m_mtUploadOffset[kMaxMtRecorders] = {};
    size_t m_mtUploadSubRegionSize = 0;
    uint8_t* m_uploadMap = nullptr;

    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_frameUploadResources;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_precompiledRootSignature;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_precompiledSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_precompiledSamplerHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_precompiledSharedConstantsBuffer;
    uint8_t* m_precompiledSharedConstantsMap = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS m_precompiledSharedConstantsGpu = 0;
    uint32_t m_precompiledSrvDescriptorSize = 0;
    uint32_t m_precompiledSamplerDescriptorSize = 0;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_testPipeline;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_precompiledTestPipeline;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_precompiledDrawPipeline;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_mipGenRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_mipGenPipeline;

    bool CreateStaticIndexBuffer();
    Microsoft::WRL::ComPtr<ID3D12Resource> m_staticIndexBuffer;
    ResourceCache m_resourceCache;

    static constexpr uint32_t kShaderTextureSlotCount = 32;
    static constexpr uint32_t kTexture2DSlot = 1;

    static constexpr uint32_t kMaxGuestTextureDescriptors = 32;

    static constexpr uint32_t kGuestRtSrvSlot =
        kTexture2DSlot + kMaxGuestTextureDescriptors;
    static constexpr uint32_t kSrvHeapBaseCount = kGuestRtSrvSlot + 1;
    static constexpr uint32_t kSrvRingTablesPerFrameBase = 4096;

    static constexpr uint32_t kSrvRingTablesPerFrameMax = 10240;
    static uint32_t SrvRingTablesPerFrame() {
        return kSrvRingTablesPerFrameMax;
    }
    static constexpr uint32_t kSrvPersistTables = 512;
    static_assert(kSrvHeapBaseCount + (kBufferCount * kSrvRingTablesPerFrameMax +
                  kSrvPersistTables) * kShaderTextureSlotCount <=
                  D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1);
    static constexpr uint32_t kSrvPersistWays = 4;
    static constexpr uint32_t kSrvPersistSets = kSrvPersistTables / kSrvPersistWays;
    static uint32_t SrvPersistBaseSlot() {
        return kSrvHeapBaseCount + kBufferCount * SrvRingTablesPerFrame() * kShaderTextureSlotCount;
    }
    static uint32_t SrvHeapDescriptorCount() {
        return SrvPersistBaseSlot() + kSrvPersistTables * kShaderTextureSlotCount;
    }

    static constexpr uint32_t kShaderConstantBytes = 256 * 16;
    bool CreateSrvHeap();
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_srvHeap;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_dedupeRes[kShaderTextureSlotCount];
    D3D12_SHADER_RESOURCE_VIEW_DESC m_dedupeDesc[kShaderTextureSlotCount] = {};
    bool m_dedupeSet[kShaderTextureSlotCount] = {};
    void ResetStaticSrvDedupe() {
        for (uint32_t i = 0; i < kShaderTextureSlotCount; ++i) { m_dedupeSet[i] = false; m_dedupeRes[i].Reset(); }
    }
    uint32_t m_srvDescriptorSize = 0;
    uint32_t m_srvHeapDescriptorCount = 0;
    uint32_t m_srvRingOffset = 0;

    uint32_t m_mtSrvRingOffset[kMaxMtRecorders] = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_mtSrvTableGpu[kMaxMtRecorders] = {};
    uint32_t m_mtSrvRingBase[kMaxMtRecorders] = {};
    uint32_t m_mtSrvRingTablesPerRecorder = 0;
    uint32_t m_mainSrvRingTables = 0;

    uint32_t m_srvRingPassesFrame = 0;
    uint32_t m_srvRingClampPassesFrame = 0;
    bool m_srvRingFrameHadClamp = false;
    uint64_t m_srvRingClampedFrames = 0;
    D3D12_GPU_DESCRIPTOR_HANDLE m_currentSrvTableGpu = {};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_samplerHeap;
    uint32_t m_samplerDescriptorSize = 0;
    uint32_t m_samplerHeapOffset = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_decodedTexture;
    uint32_t m_decodedTextureHeapIndex = UINT32_MAX;
    uint64_t m_decodedTextureHeapOffset = 0;
    uint64_t m_decodedTextureHeapSize = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_decodedTextureUpload;
    D3D12_GPU_DESCRIPTOR_HANDLE m_decodedTextureSrvGpu = {};
    HRESULT m_lastPresentHr = S_OK;

    struct ResidentTexture {
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        Microsoft::WRL::ComPtr<ID3D12Resource> upload;
        uint32_t heapIndex = UINT32_MAX;
        uint64_t heapOffset = 0;
        uint64_t heapSize = 0;
        uint32_t width = 0, height = 0, mipLevels = 1;
        uint32_t xenosFormat = 0;
        DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;

        uint64_t gen = 0;
        struct StagingSrv {
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            uint32_t slot = UINT32_MAX;
        };
        std::vector<StagingSrv> stagingSrvs;
    };

    static constexpr uint32_t kSrvStagingHeapSize = 65536;

    static constexpr uint32_t kSrvTableCacheSlots = 2048;
    struct SrvTableCacheEntry {
        uint64_t epoch = 0;
        uint32_t frameSlot = UINT32_MAX;
        uint64_t keyHash = 0;
        uint32_t slotVers[kShaderTextureSlotCount] = {};
        uint32_t slotGens[kShaderTextureSlotCount] = {};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = {};
        bool valid = false;
    };
    struct SrvTableCache {
        SrvTableCacheEntry entries[kSrvTableCacheSlots];
        void Clear() { for (auto& e : entries) e.valid = false; }
    };
    bool CreateStagingSrvHeap();
    uint32_t AcquireStagingSrvSlot();
    void ReleaseStagingSrvSlot(uint32_t slot);
    struct ResolvedTex;
    uint32_t GetOrCreateResidentStagingSrv(ResidentTexture* rt, const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc);
    uint32_t GetOrCreateResolvedStagingSrv(ResolvedTex& rt, const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc);
    D3D12_CPU_DESCRIPTOR_HANDLE StagingSrvCpu(uint32_t slot) const;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_srvStagingHeap;
    uint32_t m_srvStagingNext = 1;
    std::vector<uint32_t> m_srvStagingFree;
    std::vector<uint32_t> m_deferredStagingSrvFree;
    uint64_t m_srvTableEpoch = 1;
    uint32_t m_diagWorldDraws = 0;
    uint32_t m_diagLightDraws = 0;
    uint32_t m_diagDrawn = 0;
    uint32_t m_diagDroppedStart = 0;
    uint32_t m_diagPresent = 0;
    uint32_t m_diagZeroStreak = 0;
    bool m_diagEnabled = false;
    void DiagCountDraw(uint32_t guestBase, bool colorWrites);
    uint64_t m_texUploadEpoch = 1;
    std::atomic<uint64_t> m_srvTableCacheHits{0};
    std::atomic<uint64_t> m_srvTableRebuilds{0};
    std::atomic<uint64_t> m_srvPersistHits{0};
    std::atomic<uint64_t> m_srvPersistBuilds{0};
    std::atomic<uint64_t> m_srvPersistFull{0};
    std::atomic<uint64_t> m_srvGenStale{0};
    struct SrvPersistEntry {
        uint64_t keyHash = 0;
        uint64_t lastUseFence = 0;
        uint32_t slotVers[kShaderTextureSlotCount] = {};
        uint32_t slotGens[kShaderTextureSlotCount] = {};
        uint32_t tableIdx = 0;
        bool valid = false;
    };
    SrvPersistEntry m_srvPersist[kSrvPersistTables];
    std::vector<uint32_t> m_srvPersistPending;
    std::vector<uint32_t> m_srvSlotGen;
    void FillSrvTable(uint32_t tableBaseSlot, const uint32_t (&stagedSlots)[kShaderTextureSlotCount]);
    void GatherStagedGens(const uint32_t (&stagedSlots)[kShaderTextureSlotCount],
                          uint32_t (&outGens)[kShaderTextureSlotCount]);
    void SrvPersistClear();
    D3D12_GPU_DESCRIPTOR_HANDLE SrvPersistTry(
        const uint32_t (&stagedSlots)[kShaderTextureSlotCount], uint64_t tableHash,
        bool* outHit, bool* outBuilt);
    SrvTableCache m_mainSrvTableCache;
    SrvTableCache m_mtSrvTableCaches[kMaxMtRecorders];
    static_assert(kMaxPreparedTextureSlots == kShaderTextureSlotCount,
                  "PreparedDraw::stagedSlots must match kShaderTextureSlotCount");
    static_assert(kMaxPreparedTextureSlots == kMaxGuestTextureDescriptors,
                  "TexBindMemo::slots must match kMaxGuestTextureDescriptors");
    TexBindMemo m_mainTexBindMemo{};
    static constexpr uint32_t kTexBindSetWays = 512;
    static constexpr uint32_t kTexBindSetMaxWays = 4096;
    static uint32_t TexBindSetSlots();
    std::vector<TexBindMemo> m_texBindSet;
    static constexpr uint64_t kTextureHeapSize = UINT64_C(256) << 20;
    static constexpr uint64_t kTextureHeapMaxPlacedSize = UINT64_C(64) << 20;
    struct TextureHeap {
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        std::map<uint64_t, uint64_t> freeRanges;
        uint64_t used = 0;
    };
    struct RetiredPlacedRange {
        uint64_t fenceValue = UINT64_MAX;
        uint32_t heapIndex = UINT32_MAX;
        uint64_t offset = 0;
        uint64_t size = 0;
    };
    struct TexUploadChunk {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        uint8_t* mapped = nullptr;
        uint64_t capacity = 0;
        uint64_t used = 0;
        uint64_t fenceValue = 0;
        bool inCurrentFrame = false;
    };
    std::vector<TextureHeap> m_textureHeaps;
    std::future<Microsoft::WRL::ComPtr<ID3D12Heap>> m_pendingTextureHeap;
    std::vector<TextureHeap> m_geoHeaps;
    static constexpr uint32_t kGeoHeapBit = 0x80000000u;
    std::vector<RetiredPlacedRange> m_retiredPlacedRanges;
    std::vector<TexUploadChunk> m_texUploadChunks;
    static constexpr uint64_t kTexUploadChunkBytes = UINT64_C(16) << 20;
    bool AddTexUploadChunk(uint64_t capacity);
    struct TextureUploadLayout {
        uint32_t width = 0;
        uint32_t height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t mipCount = 0;
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_RESOURCE_ALLOCATION_INFO allocation{};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[native::kTextureMaxMips]{};
        uint64_t bytes = 0;
    };
    std::array<TextureUploadLayout, 128> m_textureUploadLayouts{};
    bool AllocateTextureHeapRange(uint64_t size, uint64_t alignment, uint32_t& heapIndexOut, uint64_t& offsetOut, bool buffers = false);
    void FreeTextureHeapRange(uint32_t heapIndex, uint64_t offset, uint64_t size);
    bool AllocateTexUploadSlice(uint64_t totalBytes, ID3D12Resource*& outResource, uint8_t*& outCpuPtr, uint64_t& outOffset);
    std::vector<ResidentTexture> m_texturePoolSlots;
    std::vector<ResidentTexture*> m_texturePoolByHandle;
    std::vector<uint32_t> m_texturePoolFree;
    TextureCache m_textureCache;

    std::vector<uint8_t> m_importScratch;
    std::vector<uint8_t> m_importMipScratch;
    std::vector<uint8_t> m_importMipLevelTmp;

    std::unordered_map<uint64_t, uint32_t> m_guestSamplerIndex;
    D3D12_GPU_DESCRIPTOR_HANDLE m_samplerTableGpu = {};

    uint32_t m_offsetDraws = 0;
    uint32_t m_primTypeRefusals = 0;

    uint32_t m_topologyUnsetRefusals = 0;

    uint32_t m_testLayoutStrideRefusals = 0;

    uint64_t m_noPipelineBypassRefusals = 0;
    uint64_t m_nullPipelineRefusals = 0;
    uint64_t m_cachePipelineDraws = 0;

    uint64_t m_silentDrawReturns = 0;

    uint64_t m_beginFrameBegins = 0;
    uint64_t m_beginFrameRefusals = 0;
    uint64_t m_beginFrameRefusalByGate[static_cast<uint32_t>(BeginFrameGate::kCount)] = {};

    uint64_t m_framesAbandoned = 0;

    uint64_t m_frameAbandonCloseFailures = 0;

    uint64_t m_psoBoundDraws = 0;

    uint64_t m_vsInputStreamRows = 0;

    uint64_t m_commandListBoundRows = 0;

    uint32_t m_boundRtvFormat = 0;

    uint32_t m_rtvFormatRows = 0;

    D3D_FEATURE_LEVEL m_featureLevel = D3D_FEATURE_LEVEL_10_0;
    bool m_geometryStageSupported = false;
    uint32_t m_textureBindPasses = 0;

    uint32_t m_trackedStateDisagreements = 0;

    uint64_t m_frameSerial = 0;

    bool EnsureFbTexture(uint32_t width, uint32_t height);
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fbTexture;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fbUpload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_fbFootprint = {};
    uint32_t m_fbTexW = 0;
    uint32_t m_fbTexH = 0;
    D3D12_RESOURCE_STATES m_fbTexState = D3D12_RESOURCE_STATE_COPY_DEST;
    std::vector<uint8_t> m_fbHost;

    bool EnsureGuestRenderTarget(uint32_t width, uint32_t height,
                                 DXGI_FORMAT format, uint64_t key = 0);
    bool EnsureGuestDepthStencil(uint32_t width, uint32_t height,
                                 DXGI_FORMAT format = DXGI_FORMAT_D24_UNORM_S8_UINT,
                                 uint64_t key = 0);

    bool ResolveGuestRenderTarget();
    bool EnsureBlitPipeline();

    bool GammaLutActive();
    bool EnsureGammaLutPipeline();
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_gammaLutRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_gammaLutPso;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_gammaLutCb;
    uint8_t* m_gammaLutCbMap = nullptr;
    bool BlitGuestRenderTargetToScanout();

    void GuestRenderTargetRefused(const char* why, uint32_t hr = 0xFFFFFFFFu);
    Microsoft::WRL::ComPtr<ID3D12Resource> m_guestRt;

    std::vector<std::pair<uint64_t, Microsoft::WRL::ComPtr<ID3D12Pageable>>> m_retiredTargets;
    void RetireTarget(Microsoft::WRL::ComPtr<ID3D12Pageable> res);
    void PruneRetiredTargets();
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_mirrorSrvHeap;
    uint32_t m_mirrorSrvCursor = 0;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_mirrorRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_mirrorPsoModes[3];
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_mirrorRtvHeap;
    std::vector<uint8_t> m_mirrorVsBytes;
    std::vector<uint8_t> m_mirrorPsBytes[3];
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_guestRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE m_guestRtv = {};
    static constexpr uint32_t kMaxGuestNullRtvs = 4;
    D3D12_CPU_DESCRIPTOR_HANDLE m_guestNullRtvs[kMaxGuestNullRtvs] = {};
    DXGI_FORMAT m_guestNullRtvFmts[kMaxGuestNullRtvs] = {};
    D3D12_CPU_DESCRIPTOR_HANDLE EnsureGuestNullRtv(DXGI_FORMAT fmt);
    D3D12_GPU_DESCRIPTOR_HANDLE m_guestRtSrvGpu = {};
    bool m_guestRtSrvValid = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_blitRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_blitPipeline;
    uint32_t m_guestRtW = 0;
    uint32_t m_guestRtH = 0;
    DXGI_FORMAT m_guestRtFormat = DXGI_FORMAT_UNKNOWN;
    bool m_guestRtValid = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_guestDepth;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_guestDsvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE m_guestDsv = {};
    uint32_t m_guestDepthW = 0;
    uint32_t m_guestDepthH = 0;
    DXGI_FORMAT m_guestDepthFormat = DXGI_FORMAT_UNKNOWN;
    bool m_guestDepthValid = false;

    struct GuestRtEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        uint32_t w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES stateAtFrameStart = D3D12_RESOURCE_STATE_COMMON;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
        uint32_t slot = 0;
        uint64_t draws = 0;
        uint64_t lastClearList = 0;
        uint64_t lastDrawPresent = UINT64_MAX;
        uint64_t drawsSinceClear = 0;
        uint64_t drawsAtPresent = 0;
        uint64_t lastResolveFrame = 0;
        uint64_t lastResolveDraws = UINT64_MAX;
        uint32_t lastResolveDestBase = 0;
        uint64_t lastResolveGen = UINT64_MAX;
        bool drawn = false;
        uint32_t base = 0, pitch = 0, msaa = 0;
    };
    struct GuestDsEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        uint32_t w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
        uint32_t slot = 0;
        uint64_t draws = 0;
        uint64_t lastClearList = 0;
        uint64_t lastResolveFrame = 0;
        uint64_t lastResolveDraws = UINT64_MAX;
        uint32_t lastResolveDestBase = 0;
        uint64_t lastResolveGen = UINT64_MAX;
        bool hasPendingClear = false;
        float pendingClearZ = 1.0f;
        uint8_t pendingClearStencil = 0;
        D3D12_CLEAR_FLAGS pendingClearFlags = static_cast<D3D12_CLEAR_FLAGS>(0);
        bool isMirrored = true;
    };

    struct ResolvedTex {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        uint32_t w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES stateAtFrameStart = D3D12_RESOURCE_STATE_COMMON;
        uint64_t resolves = 0;
        bool valid = false;
        uint64_t lastPresent = 0;
        uint64_t lastWriteOrder = 0;
        uint64_t contentGen = 0;
        bool boundSinceFlush = false;
        DXGI_FORMAT srvFmt = DXGI_FORMAT_UNKNOWN;
        bool isDepth = false;
        int32_t expBias = 0;
        bool rtFlag = false;
        uint8_t destFormat = 0;
        bool destSwap = false;
        bool vinylBaseAtlas = false;
        uint32_t srvStagingSlot = UINT32_MAX;
        ID3D12Resource* srvStagingRes = nullptr;
        uint32_t srvStagingFmt = 0;
        uint32_t guestPageEpoch = 0;
        bool hasGuestPageEpoch = false;
    };
    static constexpr uint32_t kMaxGuestRt = 64;
    std::unordered_map<uint64_t, GuestRtEntry> m_rtCache;
    std::unordered_map<uint64_t, GuestDsEntry> m_dsCache;
    std::unordered_map<uint32_t, ResolvedTex> m_resolved;

    std::unordered_map<uint32_t, uint32_t> m_resolvedLastColour;

    struct ResMipChain {
        ResolvedTex tex;
        uint32_t levels = 0, mipAddr = 0;
        uint32_t base[13] = {};
        uint64_t filledEpoch[13] = {};
        uint64_t writeOrderAtListStart = 0;
        uint32_t filledMask = 0, fullMask = 0, attempts = 0;
        bool created = false, bad = false;
    };
    std::unordered_map<uint32_t, ResMipChain> m_resMips;
    std::unordered_map<uint32_t, uint64_t> m_resMipOwner;
    void InvalidateResMipLevel(ResMipChain& c, uint32_t level) {
        if (level >= c.levels) return;
        const bool wasComplete = c.created && c.filledMask == c.fullMask;
        c.filledMask &= ~(1u << level);
        c.filledEpoch[level] = 0;
        if (wasComplete) AdvanceSrvTableEpoch();
    }
    ResMipChain* ResolvedMipsFind(uint32_t gb, ResolvedTex& baseTex, uint32_t mipAddr, uint32_t mipMax,
                                  ID3D12GraphicsCommandList* cl, uint64_t drawOrder, uint64_t& pendingOrder);
    bool ResolvedMipsCopyLevel(ResMipChain& c, uint32_t level, ResolvedTex& src,
                               ID3D12GraphicsCommandList* cl, uint64_t commandOrder = 0);
    bool BarrierBoundResolvedWrite(uint32_t key, uint64_t commandOrder, const char* kind);
    void AuditResolvedBarrier(bool ok, uint32_t key, uint64_t commandOrder, const char* kind);

    static constexpr size_t kMaxResolvedAltPerKey = 8;
    std::unordered_map<uint32_t, std::vector<ResolvedTex>> m_resolvedAlt;
    GuestRtEntry* m_activeRt = nullptr;
    GuestRtEntry* m_presentRt = nullptr;
    GuestDsEntry* m_activeDs = nullptr;
    uint64_t m_rtResolvesExec = 0, m_rtResolveRefused = 0, m_rtTabDraws = 0;
    uint64_t m_resolveGeneration = 0;
    uint64_t m_submittedResolveGeneration = 0;
    uint64_t m_mainSegmentEpoch = 0;
    uint64_t m_submittedMainSegmentEpoch = 0;
    void InvalidateUnsubmittedResolvedTextures();
    void ActivateGuestRt(GuestRtEntry& e);
    void SyncActiveRtState() { if (m_activeRt) { m_activeRt->state = m_guestRtState; m_activeRt->drawn = m_guestRtDrawn; } }
    D3D12_RESOURCE_STATES& RtStateRef(GuestRtEntry& e) { return &e == m_activeRt ? m_guestRtState : e.state; }
    void LogRtCacheTable();

    Microsoft::WRL::ComPtr<ID3D12Resource> m_rsRb;
    uint64_t m_rsRbSize = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_rsRbFp = {};
    UINT m_rsRbRows = 0;
    UINT64 m_rsRbRowSize = 0;
    bool m_rsRbPending = false;
    uint32_t m_rsRbBase = 0, m_rsRbW = 0, m_rsRbH = 0, m_rsRbIdx = 0;
    DXGI_FORMAT m_rsRbFmt = DXGI_FORMAT_UNKNOWN;
    struct TexProbe { Microsoft::WRL::ComPtr<ID3D12Resource> rb; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; uint32_t w, h; DXGI_FORMAT fmt; char name[64]; };
    std::vector<TexProbe> m_texProbes;
    void FlushTexProbes();
    void ReportResolveReadback();

    D3D12_RESOURCE_STATES m_guestRtState = D3D12_RESOURCE_STATE_COMMON;

    D3D12_RESOURCE_STATES m_guestRtStateAtFrameStart = D3D12_RESOURCE_STATE_COMMON;

    bool m_guestRtDrawn = false;

    bool m_drawsIntoGuestRt = false;
    bool m_hadBackBufferDraw = false;

    uint64_t m_guestRtChangedPx = 0;

    uint32_t m_guestRtModalRgba = 0;
    uint64_t m_guestRtModalCount = 0;
    uint64_t m_guestRtResolves = 0;
    uint64_t m_guestRtRefusals = 0;
    uint64_t m_guestRtCreated = 0;

    static constexpr uint64_t kDrawReadbackMaxReadbacks = 64;
    static constexpr uint64_t kDrawReadbackPresentInterval = 120;
    bool EnsureDrawReadback();
    bool RecordDrawReadback();
    void ReportDrawReadback();
    void F9ArmFrame();
    void F9RecordPixel(ID3D12GraphicsCommandList* cl, ID3D12Resource* rt, uint32_t x, uint32_t y, uint32_t slot);
    void F9CopyBackBuffer();
    void F9Finalize(uint64_t fenceValue);

    static constexpr uint32_t kF9GarageMaxSamples = 4;
    struct F9T13Bind {
        bool present = false;
        bool overwritten = false;
        bool resolved = false;
        bool memoHit = false;
        bool mipChain = false;
        bool isDepth = false;
        uint32_t entries = 0;
        uint32_t entryIndex = UINT32_MAX;
        uint32_t resolveKey = 0;
        uint64_t writeOrder = 0;
        uint32_t logicalW = 0;
        uint32_t logicalH = 0;
        uint32_t stagedSlot = UINT32_MAX;
        bool usedFallback = false;
        bool tableCommitted = false;
        bool tableClamped = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        D3D12_RESOURCE_STATES stateBefore = D3D12_RESOURCE_STATE_COMMON;
    };
    struct F9GarageRec {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        uint32_t status = 0;
        uint32_t resolveKey = 0;
        uint64_t writeOrder = 0;
        uint32_t resW = 0;
        uint32_t resH = 0;
        uint32_t logicalW = 0;
        uint32_t logicalH = 0;
        uint32_t resMips = 0;
        uint32_t samples = 0;
        uint32_t depthOrArray = 0;
        DXGI_FORMAT resFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        UINT srvMap = 0;
        uint32_t px = 0;
        uint32_t py = 0;
        double u = 0.0;
        double v = 0.0;
        double fracX = 0.0;
        double fracY = 0.0;
        uint32_t subresource = 0;
        D3D12_RESOURCE_STATES stateBefore = D3D12_RESOURCE_STATE_COMMON;
        uint32_t rbOffset = 0;
        uint32_t inBounds = 0;
        uint32_t fromMipChain = 0;
        uint32_t refs = 0;
        uint32_t t13Entries = 0;
        uint32_t t13Overwritten = 0;
        uint64_t present = 0;
        uint64_t firstDraw = 0;
        uint64_t lastDraw = 0;
        uint64_t firstCommand = 0;
        uint64_t lastCommand = 0;
    };
    struct ReflCensusRec {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        uint32_t guestBase = 0;
        uint32_t resolveKey = 0;
        uint64_t psProgramHash = 0;
        uint32_t shaderSlot = 0;
        uint32_t stagingSlot = 0;
        uint32_t viewMip = 0;
        uint32_t viewMips = 0;
        uint32_t srvMap = 0;
        uint32_t resMips = 0;
        uint32_t resW = 0;
        uint32_t resH = 0;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES stateBefore = D3D12_RESOURCE_STATE_COMMON;
        uint64_t present = 0;
        uint64_t drawOrder = 0;
        uint64_t commandOrder = 0;
        uint64_t lastWriteOrder = 0;
        uint64_t contentGen = 0;
        uint64_t resolves = 0;
        uint32_t rbOffset = 0;
        uint32_t pageEpoch = 0;
        uint32_t hasPageEpoch = 0;
        uint32_t subresource = 0;
        uint32_t fromMipChain = 0;
        uint32_t identity = 0;
        uint32_t ordinal = 0;
        uint32_t logicalW = 0;
        uint32_t logicalH = 0;
        std::string priority;
        std::string source;
    };
    struct ReflCensusBatch {
        std::vector<ReflCensusRec> recs;
        ReflCensusRec shadow;
        std::vector<F9GarageRec> garage;
        Microsoft::WRL::ComPtr<ID3D12Resource> rb;
        uint64_t fence = 0;
        uint32_t invalid = 0;
        uint32_t hasShadow = 0;
        uint64_t garageEligible = 0;
        uint64_t garageMemo = 0;
        uint64_t garageMissing = 0;
        uint64_t garageUnresolved = 0;
        uint64_t garageRejected = 0;
        uint64_t garageOob = 0;
        uint64_t garageSampled = 0;
        uint64_t garageReused = 0;
        uint64_t garageCapped = 0;
        uint64_t garageDedup = 0;
        uint64_t garageDuplicate = 0;
        uint64_t garageNoTable = 0;
        uint64_t garageHazard = 0;
        uint64_t garageReadbackFail = 0;
    };
    bool ReflCensusEnsureReadback();
    void ReflCensusCapture(uint32_t gb, uint32_t resolveKey, ResolvedTex& tex,
                           const D3D12_SHADER_RESOURCE_VIEW_DESC& srv,
                           uint32_t shaderSlot, uint32_t stagingSlot, uint64_t drawOrder,
                           uint64_t commandOrder, const char* priority, const char* source,
                           bool fromMipChain, uint64_t psProgramHash, ID3D12GraphicsCommandList* cl);
    void ReflCensusCaptureShadow(uint32_t gb, uint32_t resolveKey, ResolvedTex& tex,
                                 const D3D12_SHADER_RESOURCE_VIEW_DESC& srv,
                                 uint32_t shaderSlot, uint32_t stagingSlot, uint64_t drawOrder,
                                 uint64_t commandOrder, const char* priority, const char* source,
                                 bool fromMipChain, uint64_t psProgramHash,
                                 ID3D12GraphicsCommandList* cl);
    void ReflCensusNoteMiss(uint32_t gb, uint64_t psProgramHash, uint32_t shaderSlot,
                            uint32_t reason, const char* status);
    void F9GarageT13Capture(ID3D12GraphicsCommandList* cl, F9Draw& d, const F9T13Bind& bind,
                            ID3D12Resource* activeRt);
    void ReflCensusPollRetained();
    void ReflCensusRetainActive(uint64_t fallbackFence);
    void ReflCensusInvalidateActive(uint32_t reason);
    ReflCensusBatch m_reflCensus;
    std::vector<ReflCensusBatch> m_reflCensusRetained;
    std::vector<uint64_t> m_reflCensusMissTuples;
    uint64_t m_reflCensusSkipped = 0;
    uint64_t m_reflCensusSeen = 0;
    uint64_t m_reflCensusTupleMiss = 0;
    uint64_t m_reflCensusPsUnknown = 0;
    uint64_t m_reflCensusResReject = 0;
    uint64_t m_reflCensusDedup = 0;
    uint64_t m_reflShadowSeen = 0;
    uint64_t m_reflShadowEligible = 0;
    uint64_t m_reflShadowRejected = 0;
    uint64_t m_reflShadowDedup = 0;
    std::vector<uint32_t> m_reflShadowReasons;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_f9PixRb, m_f9FrameRb;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_f9FrameFp = {};
    Microsoft::WRL::ComPtr<ID3D12Resource> m_readbackBuffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_readbackFootprint = {};
    UINT64 m_readbackRowPitch = 0;
    uint32_t m_readbackW = 0;
    uint32_t m_readbackH = 0;
    bool m_readbackDisabled = false;
    bool m_readbackExhaustedLogged = false;
    uint64_t m_drawReadbackAttempts = 0;
    uint64_t m_drawReadbackCreates = 0;
    uint64_t m_drawReadbackCompletions = 0;
    uint64_t m_drawReadbackCreateFailures = 0;
    uint64_t m_drawReadbackMapFailures = 0;

    void QueuePresentBmpCapture();
    void CompletePresentBmpCapture();
    Microsoft::WRL::ComPtr<ID3D12Resource> m_bmpCaptureRb;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_bmpCaptureFp = {};
    UINT64 m_bmpCaptureSize = 0;
    uint64_t m_bmpCaptureFence = 0;
    uint32_t m_bmpCaptureSeq = 0;
    bool m_bmpCapturePending = false;

    uint64_t m_drawReadbackFenceTimeouts = 0;

    static constexpr uint64_t kLateFrameReadbackMaxReadbacks = 4;
    bool RecordLateFrameReadback();
    void ReportLateFrameReadback();
    uint64_t m_lateFrameReadbackAttempts = 0;
    uint64_t m_lateFrameReadbackCompletions = 0;
    uint64_t m_lateFrameReadbackMapFailures = 0;

    uint64_t m_lateFrameReadbackFenceTimeouts = 0;
    bool m_lateFrameExhaustedLogged = false;

    uint64_t m_unwrittenPresentRefused = 0;

    uint64_t m_presentCloseFailures = 0;

    uint64_t m_signalFailures = 0;

    uint64_t m_heldBeatsNotShown = 0;

    bool m_lastPixelValid = false;
    uint32_t m_lastPixelX = 0;
    uint32_t m_lastPixelY = 0;
    uint8_t m_lastPixelR = 0;
    uint8_t m_lastPixelG = 0;
    uint8_t m_lastPixelB = 0;
    uint8_t m_lastPixelA = 0;
    uint64_t m_lastPixelNonBlack = 0;
    uint64_t m_lastPixelTotal = 0;
    uint64_t m_lastPixelMaxChannel = 0;
    double m_lastPixelMeanChannel = 0.0;
    uint32_t m_lastPixelRowPitch = 0;

DrawStats m_stats;

    static constexpr uint32_t kSamplerHeapSize = 2048;
    static constexpr uint32_t kSamplerBlockSize = renderer::kShaderSamplerCount;
    static constexpr uint32_t kMaxSamplerBlocks = kSamplerHeapSize / kSamplerBlockSize;
    struct SamplerBlockSlot {
        uint64_t key = 0;
        uint64_t lastBeginFrame = 0;
        uint64_t fenceValue = 0;
    };
    static constexpr uint32_t kSamplerHeapCount = 4;
    struct SamplerHeapInstance {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        uint32_t heapOffset = 0;
        std::array<SamplerBlockSlot, kMaxSamplerBlocks> blocks{};
        std::unordered_map<uint64_t, uint32_t> blockIndex;
    };
    std::array<SamplerHeapInstance, kSamplerHeapCount> m_samplerHeaps{};
    uint32_t m_activeSamplerHeapIdx = 0;
    bool m_samplerHeapSwitched = false;
    std::array<std::atomic<uint64_t>, kSamplerHeapCount * kMaxSamplerBlocks> m_f9S13Desc{};
    std::array<std::atomic<uint64_t>, kSamplerHeapCount * kMaxSamplerBlocks> m_f9S15Desc{};
    static constexpr uint32_t kPrecompiledSrvHeapSize = 1024;
    static constexpr uint32_t kPrecompiledSamplerHeapSize = 256;

    struct ResourceStateEntry {
        D3D12_RESOURCE_STATES whole = D3D12_RESOURCE_STATE_COMMON;
        std::vector<D3D12_RESOURCE_STATES> perMip;
        bool hasWhole = false;
    };
    std::unordered_map<ID3D12Resource*, ResourceStateEntry> m_resourceStates;

    D3D12_RESOURCE_STATES TrackedState(ID3D12Resource* resource, UINT subresource) const;

    void SetTrackedState(ID3D12Resource* resource, UINT subresource,
                         D3D12_RESOURCE_STATES state);

    uint32_t AcquireTexturePoolSlot();
    void ReleaseTexturePoolSlot(uint64_t handle);

private:
    bool CreateDevice();
    bool CreateSwapChain(HWND hwnd, uint32_t width, uint32_t height);
    bool CreateRenderTargets();
    bool CreateCommandObjects();
    bool CreateCopyQueue();
    bool CreateSyncObjects();

    bool m_initialized = false;
    HWND m_hwnd = nullptr;
    uint32_t m_width = 1280;
    uint32_t m_height = 720;

    uint32_t m_swapW = 1280;
    uint32_t m_swapH = 720;
    bool m_isMinimized = false;
    GraphicsSettings m_graphicsSettings;

    Microsoft::WRL::ComPtr<IDXGIFactory4> m_factory;
    bool m_tearingSupported = false;

    uint32_t m_adapterVendorId = 0;
    bool     m_msaaLineGuardEnabled = false;
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;

    Microsoft::WRL::ComPtr<ID3D12InfoQueue> m_infoQueue;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_commandQueue;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> m_swapChain;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    uint32_t m_rtvDescriptorSize = 0;
    bool MirrorDepthResolvePass(ID3D12Resource* src, ID3D12Resource* dst, uint32_t w, uint32_t h,
                                uint32_t dstX = 0, uint32_t dstY = 0, bool clearDst = false, bool stencilToColour = false,
                                bool invertDepth = true);
    bool ApplyResolveExpBias(ID3D12Resource* res, DXGI_FORMAT fmt, int32_t bias, int32_t x, int32_t y, int32_t w, int32_t h);
    Microsoft::WRL::ComPtr<ID3D12Resource> m_renderTargets[kBufferCount];

public:
    uint32_t MtRecorderCount() const { return m_mtRecorderCount; }
    DrawRecorder* MtRecorder(uint32_t r) {
        return (m_mtRecorderCount > 1 && r < m_mtRecorderCount) ? &m_mtRecorderState[r] : nullptr;
    }

private:
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_commandAllocators[kBufferCount];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_commandList;

    uint32_t m_mtRecorderCount = 1;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_mtAllocators[kBufferCount][kMaxMtRecorders];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_mtCommandLists[kMaxMtRecorders];
    DrawRecorder m_mtRecorderState[kMaxMtRecorders] = {};
    bool m_mainListOpen = false;
    std::vector<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>> m_flushMainAllocPool[kBufferCount];
    std::vector<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>> m_flushMtAllocPool[kBufferCount][kMaxMtRecorders];
    uint32_t m_flushMainAllocCursor[kBufferCount]{};
    uint32_t m_flushMtAllocCursor[kBufferCount][kMaxMtRecorders]{};

    struct FallbackSrv {
        uint32_t idx = 0;
        ID3D12Resource* res = nullptr;
        D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
    };
    struct GuestPassTargets {
        bool intoGuestRt = false;
        ID3D12Resource* drawTarget = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = {};
        uint32_t rtvCount = 1;
        uint8_t rtActiveMask = 1;
        ID3D12Resource* drawTargets[4] = {};
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[4] = {};
        GuestRtEntry* rtEntries[4] = {};
        uint64_t passRtKeys[4] = {};
        DXGI_FORMAT rtvFormats[4] = {};
        bool hasDsv = false;
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = {};
        uint32_t targetW = 0;
        uint32_t targetH = 0;
        DXGI_FORMAT boundRtvFormat = DXGI_FORMAT_UNKNOWN;
        uint64_t passRtKey = 0;
        uint64_t passDsKey = 0;
        uint32_t passH = 0;
    };
    GuestPassTargets m_activePassTargets;
    std::atomic<uint64_t> m_rtPassEpoch{1};
    struct PassMemo {
        bool valid = false;
        uint64_t rtPassEpoch = 0;
        uint64_t beginFrameBegins = 0;
        uint32_t rtColorInfo = 0;
        uint32_t rtDepthInfo = 0;
        uint32_t rtSurfaceInfo = 0;
        uint32_t rtColorInfoMrt[4] = {};
        uint8_t rtActiveMask = 1;
        uint8_t rtCount = 1;
        GuestPassTargets targets{};
        uint64_t rtvKey = 0;
        uint64_t dsvKey = 0;
    };
    PassMemo m_passMemo;
    std::vector<FallbackSrv> m_stage2FallbackSrvs;
    std::vector<FallbackSrv> m_mainFallbackSrvs;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_pixprobe3dRb[kBufferCount];
    bool m_pixprobe3dRbPending[kBufferCount] = {};
    DXGI_FORMAT m_pixprobe3dRbFmt[kBufferCount] = {};
    uint32_t m_pixprobe3dRbBase[kBufferCount] = {};
    uint32_t m_pixprobe3dRbX[kBufferCount] = {};
    uint32_t m_pixprobe3dRbY[kBufferCount] = {};

    struct PersistentGeoEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
        uint64_t contentHash = 0;
        uint32_t sizeBytes = 0;
        uint64_t lastUsedSeq = 0;
        uint32_t heapIndex = UINT32_MAX;
        uint64_t heapOffset = 0;
        uint64_t heapSize = 0;
    };
    void RetirePersistentGeo(PersistentGeoEntry& e);
    static constexpr uint32_t kMaxPersistentGeoEntries = 8192;
    static constexpr uint64_t kMaxPersistentGeoBytes = UINT64_C(256) << 20;
    std::unordered_map<uint64_t, PersistentGeoEntry> m_persistentGeoCache;
    uint64_t m_persistentGeoBytes = 0;
    uint64_t m_persistentGeoUseSeq = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_resolveRbBuf;
    uint64_t m_resolveRbBufSize = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_resolve1xTex;
    uint32_t m_resolve1xW = 0;
    uint32_t m_resolve1xH = 0;
    DXGI_FORMAT m_resolve1xFmt = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_resolve1xRtvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_resolve1xSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_resolveConvPsoRgba8;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_resolveConvPsoRg32f;
    bool EnsureResolveConvertPso(DXGI_FORMAT dstFmt);

    static constexpr uint32_t kMaxOcclusionQuerySlots = 1024;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_occQueryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_occReadbackBuf;
    const uint64_t* m_occReadbackMap = nullptr;
    uint32_t m_occNextSlot = 0;
    std::unordered_map<uint32_t, uint32_t> m_activeOccSlots;
    struct PendingOccQuery {
        uint32_t slot = 0;
        uint32_t queryVa = 0;
        uint32_t reportVa = 0;
        uint64_t fenceValue = UINT64_MAX;
    };
    std::vector<PendingOccQuery> m_pendingOccQueries;
    struct AutoClosedOccQuery {
        uint32_t slot = 0;
        uint64_t fenceValue = UINT64_MAX;
    };
    std::unordered_map<uint32_t, AutoClosedOccQuery> m_autoClosedOccSlots;
    void CloseActiveOcclusionQueriesBeforeClose();
    bool EnsureOcclusionQueryResources();

    DeviceCapabilities m_caps;
    DXGI_FORMAT m_swapChainFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    bool m_hdrActive = false;
    void ProbeDeviceCapabilities();
    void ProbeDisplayCapabilities();

    enum class TsPassBucket : uint8_t {
        Shadow = 0,
        Main3D = 1,
        PostFx = 2,
        Resolve = 3,
        Scanout = 4,
        Count = 5
    };
    static constexpr uint32_t kTsSlotsPerFrame = 512u;
    static constexpr uint32_t kTsBucketCount = static_cast<uint32_t>(TsPassBucket::Count);
    bool EnsureGpuTimestampResources();
    void ReadbackGpuFrameTimestamp(uint32_t frameIdx);
    void ReleaseGpuTimestampResources();
    void TransitionGpuPass(TsPassBucket nextBucket);
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_tsQueryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_tsReadbackBuf;
    const uint64_t* m_tsReadbackMap = nullptr;
    uint64_t m_tsFrequency = 0;
    bool m_tsEnabled = false;
    bool m_tsInitAttempted = false;
    std::array<bool, kBufferCount> m_tsFrameStartRecorded{};
    std::array<bool, kBufferCount> m_tsFrameRecorded{};
    std::array<uint32_t, kBufferCount> m_tsCursor{};
    std::array<uint32_t, kBufferCount> m_tsSpanCount{};
    std::array<TsPassBucket, kBufferCount> m_tsActiveBucket{};
    std::array<std::array<uint8_t, kTsSlotsPerFrame>, kBufferCount> m_tsSpanBucket{};
    double m_lastGpuFrameMs = 0.0;
    double m_avgGpuFrameMs = 0.0;
    double m_winMinGpuMs = 0.0;
    double m_winMaxGpuMs = 0.0;
    std::array<double, kTsBucketCount> m_avgPassMs{};
    uint32_t m_winGpuSamples = 0;
    uint64_t m_totalGpuSamples = 0;
    void BumpRtPassEpoch() {
        m_epochs.AdvanceRtPass();
        m_rtPassEpoch.fetch_add(1, std::memory_order_release);
        m_passMemo.valid = false;
        m_mainTexBindMemo.Invalidate();
    }
    uint64_t AdvanceSrvTableEpoch() {
        m_srvTableEpoch = m_epochs.AdvanceSrvTable();
        return m_srvTableEpoch;
    }
    FrameEpochState m_epochs;
    CacheHealthSnapshot CaptureCacheHealth() const;
    void FoldMtRecorderStats();
    bool WaitForCurrentFrameGpuUnlocked();
    void SetDescriptorHeapsObserved(ID3D12GraphicsCommandList* cl, UINT count,
                                    ID3D12DescriptorHeap* const* heaps);
    ID3D12DescriptorHeap* BoundSamplerHeapForList(ID3D12GraphicsCommandList* cl) const;
    void AuditSampler(const p0_audit::P0SamplerOwner& owner, ID3D12GraphicsCommandList* cl,
                      uint32_t recorder, uint64_t commandOrder);
    void AuditPsoRtv(const p0_audit::P0PsoRtvSnapshot& snapshot, uint32_t recorder);
    uint32_t BindGuestTexturesUnlocked(const GuestTextureEntry* entries, uint32_t count, DrawRecorder* rec,
                                       uint64_t commandOrder = 0, uint64_t psProgramHash = 0,
                                       F9T13Bind* f9T13 = nullptr);
    bool InternGuestSampler(const native::HostSamplerDesc& hostSampler,
                            D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                            p0_audit::P0SamplerOwner& ownerOut);
    bool InternGuestSamplerTable(const native::HostSamplerDesc* table, uint32_t mask,
                                 D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                                 p0_audit::P0SamplerOwner& ownerOut,
                                 uint32_t activeMask = 0);
    bool BindGuestSamplerInternal(const native::HostSamplerDesc& hostSampler, ID3D12GraphicsCommandList* cl,
                                  bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                                  D3D12_GPU_DESCRIPTOR_HANDLE& boundSamplerTableGpu,
                                  ID3D12RootSignature* boundRootSig,
                                  uint64_t commandOrder = 0,
                                  p0_audit::P0SamplerOwner* ownerOut = nullptr);
    bool BindGuestSamplerTableInternal(const native::HostSamplerDesc* table, uint32_t mask, ID3D12GraphicsCommandList* cl,
                                       bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                                       D3D12_GPU_DESCRIPTOR_HANDLE& boundSamplerTableGpu,
                                       ID3D12RootSignature* boundRootSig,
                                       uint32_t activeMask = 0,
                                       D3D12_GPU_DESCRIPTOR_HANDLE* boundSrvTableGpu = nullptr,
                                       uint64_t commandOrder = 0,
                                       p0_audit::P0SamplerOwner* ownerOut = nullptr);
    uint32_t ResolveGuestTexturesToStaging(const GuestTextureEntry* entries, uint32_t count,
                                           ID3D12GraphicsCommandList* uploadCl, bool allowMipgen,
                                           uint32_t (&outStagedSlots)[kShaderTextureSlotCount],
                                           uint64_t& outTableHash,
                                           std::vector<FallbackSrv>* outFallbackSrvs,
                                           uint64_t commandOrder = 0,
                                           bool* outUsedResolvedRt = nullptr,
                                           uint32_t* outResolvedKeys = nullptr,
                                           uint64_t* outResolvedWriteOrders = nullptr,
                                           uint64_t* outResolvedContentGens = nullptr,
                                           uint64_t* outResolvedPendingOrders = nullptr,
                                           uint8_t* outResolvedFallbackFlags = nullptr,
                                           uint64_t psProgramHash = 0,
                                           F9T13Bind* outF9T13 = nullptr,
                                           uint32_t* outResolvedChainKeys = nullptr,
                                           uint64_t* outResolvedChainOrders = nullptr);
    D3D12_GPU_DESCRIPTOR_HANDLE CommitSrvTableFromStaging(const uint32_t (&stagedSlots)[kShaderTextureSlotCount],
                                                          uint64_t tableHash, DrawRecorder* rec,
                                                          const std::vector<FallbackSrv>* fallbackSrvs,
                                                          uint32_t boundCount,
                                                          uint64_t* outCacheHits = nullptr,
                                                          bool* outClamped = nullptr);
    void BindDecodedTextureInternal(ID3D12GraphicsCommandList* cl, D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpuIn,
                                    bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE samplerTableGpu,
                                    D3D12_GPU_DESCRIPTOR_HANDLE& boundSrvTableGpu,
                                    D3D12_GPU_DESCRIPTOR_HANDLE& boundSamplerTableGpu,
                                    ID3D12RootSignature* boundRootSig,
                                    const p0_audit::P0SamplerOwner* expectedOwner = nullptr);
    void ResolveGuestPassTargets(const DynamicMeshDesc& desc, ID3D12GraphicsCommandList* cl,
                                 uint32_t overrideMinH, GuestPassTargets& out);

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_copyQueue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_copyAllocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_copyCommandList;

    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence;
    HANDLE m_fenceEvent = nullptr;
    uint64_t m_fenceValues[kBufferCount] = {};
    uint64_t m_fenceCompletedLB = 0;
    uint64_t m_currentFenceValue = 0;
    uint32_t m_frameIndex = 0;

    uint32_t m_constBankDraws = 0;

    bool m_drawPathTookBackBuffer = false;

    FrameOwner m_frameWriter = FrameOwner::None;
    uint64_t m_presentedFrames = 0;
    uint64_t m_drawOwnedFrames = 0;
    uint64_t m_blitRefused = 0;
    uint64_t m_clearRefused = 0;
    uint64_t m_ownerConflicts = 0;

    struct BufferLedger {
        uint64_t everWritten = 0;
        uint64_t presents = 0;
        uint64_t clears = 0;
        uint64_t draws = 0;
        uint64_t blits = 0;

        uint64_t contentSeq = 0;
        uint64_t contentShown = 0;

        bool contentIsNew() const { return contentSeq != contentShown; }
        uint64_t writes() const { return clears + draws + blits; }
    };
    BufferLedger m_ledger[kBufferCount];

    void ResetBufferLedger(const char* why);

    void NoteBufferWrite(const char* how);

    bool RefuseUnwrittenPresent(const char* ownerName);

    bool RefuseUnchangedPresent(const char* ownerName);

    bool m_inFrame = false;
    uint64_t m_batchDrawFrameReuses = 0;

    bool m_batchDrawFrames = false;
    bool m_batchDrawFrameHasDraw = false;

    bool m_boundTargetsValid = false;
    bool m_mainDescriptorHeapsSet = false;
    ID3D12DescriptorHeap* m_mainBoundSamplerHeap = nullptr;
    uint64_t m_boundRtvKey = 0;
    uint64_t m_boundDsvKey = 0;

    uint64_t m_omSetCalls = 0;
    uint64_t m_omSetSkips = 0;
    uint64_t m_drawsThisFrame = 0;
    uint64_t m_maxDrawsThisFrame = 0;

    uint32_t m_bfGuestRtDraws = 0;
    uint32_t m_bfQuadDraws = 0;
    uint32_t m_bfComposite = 0;
    uint32_t m_bfRefused = 0;
    uint32_t m_bfRefusedQuad = 0;
    uint32_t m_bfRefuseWhy = 0;
    uint32_t m_bfWipeAfterDraw = 0;
    uint32_t m_bfQuadBase = 0;
    uint32_t m_bfQuadDegen = 3;
    uint32_t m_bfQuadSeq = 0;
    float m_bfQuadPos[6] = {};
    uint32_t m_bfBegins = 0;
    uint64_t m_bfSeenSnapSkip = 0;
    uint64_t m_bfSeenSnapChg = 0;
    uint64_t m_bfSeenFolded = 0;
    uint64_t m_bfSeenStage1Skip = 0;
    uint64_t m_bfSeenGeoDrop = 0;
    uint64_t m_bfSeenRectDirty = 0;
    std::recursive_mutex m_mutex;

    renderer::PipelineCache m_pipelineCache;
};

using GraphicsSettings = D3D12Backend::GraphicsSettings;

struct GuestSurfaceCensus {
    uint64_t total = 0;
    uint64_t distinct = 0;
    uint64_t distinctOverflow = 0;
    uint64_t modalCount = 0;
    uint64_t contaminated = 0;
    uint64_t rareCount = 0;
    uint64_t distinctNonModal = 0;
    uint64_t largestNonModal = 0;
    double rareFraction = 0.0;
};

inline constexpr uint32_t kGuestCensusDistinctCap = 4096u;
inline constexpr uint32_t kGuestCensusSlots = kGuestCensusDistinctCap * 4u;

inline constexpr uint32_t kGuestCensusRareCount = 8u;

inline constexpr double kGuestCensusRareFractionMax = 0.05;

inline void CensusGuestSurface(const uint8_t* pixels, uint32_t width,
                               uint32_t height, GuestSurfaceCensus* out) {
    if (!out) return;
    *out = GuestSurfaceCensus{};
    if (!pixels || width == 0 || height == 0) return;

    static thread_local std::vector<uint32_t> slots;
    static thread_local std::vector<uint32_t> keys;
    static thread_local std::vector<uint64_t> counts;
    slots.assign(kGuestCensusSlots, 0u);
    keys.clear();
    counts.clear();
    keys.reserve(kGuestCensusDistinctCap);
    counts.reserve(kGuestCensusDistinctCap);

    auto add = [&](uint32_t key, uint64_t run) -> bool {
        uint32_t slot = ((key * 2654435761u) >> 12) & (kGuestCensusSlots - 1u);
        uint32_t probes = 0;
        while (probes < kGuestCensusSlots) {
            const uint32_t occupant = slots[slot];
            if (occupant == 0u) {
                if (keys.size() >= kGuestCensusDistinctCap) return false;
                keys.push_back(key);
                counts.push_back(run);
                slots[slot] = static_cast<uint32_t>(keys.size());
                return true;
            }
            if (keys[occupant - 1u] == key) {
                counts[occupant - 1u] += run;
                return true;
            }
            slot = (slot + 1u) & (kGuestCensusSlots - 1u);
            ++probes;
        }
        return false;
    };

    uint64_t total = 0;
    uint64_t distinctOverflow = 0;
    uint32_t runKey = 0;
    uint64_t runLen = 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* q = row + static_cast<size_t>(x) * 4u;
            const uint32_t key = static_cast<uint32_t>(q[0]) |
                                 (static_cast<uint32_t>(q[1]) << 8) |
                                 (static_cast<uint32_t>(q[2]) << 16) |
                                 (static_cast<uint32_t>(q[3]) << 24);
            if (runLen != 0 && key == runKey) {
                ++runLen;
            } else {
                if (runLen != 0 && !add(runKey, runLen)) ++distinctOverflow;
                runKey = key;
                runLen = 1;
            }
            ++total;
        }
    }
    if (runLen != 0 && !add(runKey, runLen)) ++distinctOverflow;

    uint32_t modalKey = 0;
    uint64_t modalCount = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (counts[i] > modalCount) { modalCount = counts[i]; modalKey = keys[i]; }
    }

    uint64_t rareCount = 0;
    uint64_t distinctNonModal = 0;
    uint64_t largestNonModal = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (modalCount != 0 && keys[i] == modalKey) continue;
        ++distinctNonModal;
        if (counts[i] > largestNonModal) largestNonModal = counts[i];
        if (counts[i] <= kGuestCensusRareCount) rareCount += counts[i];
    }

    out->total = total;
    out->distinct = static_cast<uint64_t>(keys.size());
    out->distinctOverflow = distinctOverflow;
    out->modalCount = modalCount;
    out->contaminated = total - modalCount;
    out->rareCount = rareCount;
    out->distinctNonModal = distinctNonModal;
    out->largestNonModal = largestNonModal;
    out->rareFraction = (out->contaminated != 0)
                            ? static_cast<double>(rareCount) /
                                  static_cast<double>(out->contaminated)
                            : 0.0;
}

inline bool GuestSurfaceIsCoherent(const GuestSurfaceCensus& c) {
    if (c.total == 0) return false;
    if (c.distinctOverflow != 0) return false;
    if (c.contaminated == 0) return true;
    return c.rareFraction <= kGuestCensusRareFractionMax;
}

D3D12Backend* GetD3D12Backend();

}
