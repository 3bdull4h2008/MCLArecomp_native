#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <thread>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <functional>
#include <future>
#include <memory>
#include <wrl/client.h>

#include <d3d12.h>

#include "renderer/grc_fvf_decode.h"
#include "renderer/shader_translator.h"
#include "renderer/dxc_runtime.h"

namespace mcla::renderer {

constexpr uint32_t kMaxRenderTargets = 8;
constexpr uint32_t kMaxVertexStreams = 16;

constexpr uint32_t kShaderTextureSlotCount = 32;
constexpr uint32_t kShaderSamplerRegister = 0;
constexpr uint32_t kShaderSamplerCount = 32;
constexpr uint32_t kShaderSamplerRootSlot = 1;
constexpr uint32_t kShaderConstantRootSlot = 2;
constexpr size_t kShaderConstantBankBytes = 256 * 16;
constexpr uint32_t kShaderConstantRootRegister = 0;

constexpr uint32_t kXenosRegPaClipCntl     = 0x2204u;
constexpr uint32_t kXenosRegPaSuScModeCntl = 0x2205u;
constexpr uint32_t kXenosRegPaClVteCntl    = 0x2206u;

constexpr uint32_t kXenosRegPolyOffsetFrontScale  = 0x2380u;
constexpr uint32_t kXenosRegPolyOffsetFrontOffset = 0x2381u;
constexpr uint32_t kXenosRegPolyOffsetBackScale   = 0x2382u;
constexpr uint32_t kXenosRegPolyOffsetBackOffset  = 0x2383u;

constexpr uint32_t kXenosRegDepthInfo = 0x2002u;

enum GuestRegisterPresent : uint32_t {
    kGuestRegNone            = 0u,
    kGuestRegPaSuScModeCntl  = 1u << 0,
    kGuestRegPaClipCntl      = 1u << 1,
    kGuestRegPaClVteCntl     = 1u << 2,

    kGuestRegPolyOffsetFront = 1u << 3,
    kGuestRegPolyOffsetBack  = 1u << 4,

    kGuestRegDepthInfo       = 1u << 5,

    kGuestRegBlendControl    = 1u << 6,
    kGuestRegColorMask       = 1u << 7,
    kGuestRegDepthControl    = 1u << 8,
    kGuestRegBlendControl1   = 1u << 9,
    kGuestRegBlendControl2   = 1u << 10,
    kGuestRegBlendControl3   = 1u << 11,
};

enum PipelineRefusal : uint32_t {
    kRefuseNone                    = 0u,
    kRefuseStateNotDerived         = 1u << 0,
    kRefuseEmptyHlsl               = 1u << 1,
    kRefuseNoDevice                = 1u << 2,
    kRefuseNoRootSignature         = 1u << 3,
    kRefuseEmptyInputLayout        = 1u << 4,
    kRefuseLayoutDeclHashMismatch  = 1u << 5,
    kRefuseUnsupportedPolyMode     = 1u << 6,
    kRefuseTopologyUnknown         = 1u << 7,
    kRefuseOverTextureSlots        = 1u << 8,
    kRefuseSamplerRegister         = 1u << 9,
    kRefuseRequiredDepthState      = 1u << 10,
    kRefuseQueueSaturated          = 1u << 11,

    kRefuseNoPaSuScModeCntl        = 1u << 12,
    kRefuseNoPaClipCntl            = 1u << 13,
    kRefuseNoPaClVteCntl           = 1u << 14,

    kRefuseViewportExtentsUnmeasured = 1u << 15,

    kRefuseNoPolyOffsetFront  = 1u << 16,
    kRefuseNoPolyOffsetBack   = 1u << 17,
    kRefuseNoDepthInfo        = 1u << 18,

    kRefuseBlendConstantFactor = 1u << 22,

    kRefuseGeometryStageUnsupported = 1u << 19,
    kRefuseGeometryShaderUnbuildable = 1u << 20,

    kRefusePsoCreateFailed         = 1u << 21,
};

constexpr uint32_t kPipelineRefusalBitCount = 23u;

static_assert(kRefusePsoCreateFailed < (1u << kPipelineRefusalBitCount),
              "PipelineRefusal has a bit above kPipelineRefusalBitCount");
static_assert(kRefuseGeometryShaderUnbuildable < (1u << kPipelineRefusalBitCount),
              "PipelineRefusal has a bit above kPipelineRefusalBitCount");
static_assert(kRefuseBlendConstantFactor < (1u << kPipelineRefusalBitCount),
              "PipelineRefusal has a bit above kPipelineRefusalBitCount");
static_assert(kPipelineRefusalBitCount == 23u,
              "kPipelineRefusalBitCount must equal the number of assigned bits (0..22)");

void FormatPipelineRefusal(uint32_t mask, char* out, size_t outBytes);

struct PipelineStateD3D12 {
    D3D12_RASTERIZER_DESC raster;
    D3D12_BLEND_DESC blend;
    D3D12_DEPTH_STENCIL_DESC depthStencil;
};

constexpr uint8_t kGeomStageNone = 0;
constexpr uint8_t kGeomStageRectangleList = 1;

struct PipelineState {
    uint32_t targetFormats[kMaxRenderTargets] = {};
    uint32_t depthStencilFormat = 0;

    uint32_t blendState = 0;
    uint32_t rasterState = 0;

    uint32_t depthStencilState = 0;
    uint8_t topology = 0;
    uint8_t sampleCount = 1;

    uint8_t geometryStage = kGeomStageNone;

    uint8_t derivation = 0;
    uint8_t flags = 0;
    bool viewportYFlipped = false;
    PipelineStateD3D12 d3d12;
};

constexpr uint8_t kTopoTriangle = 0;
constexpr uint8_t kTopoLine = 1;
constexpr uint8_t kTopoPoint = 2;

constexpr uint8_t kStateDerivedNone = 0;
constexpr uint8_t kStateDerivedGuest = 1;
constexpr uint8_t kStateDerivedExplicit = 2;

constexpr uint8_t kStateFlagUnmeasuredDepth = 1u << 0;

constexpr uint8_t kStateFlagUnmeasuredBlend = 1u << 1;

inline bool operator==(const PipelineState& a, const PipelineState& b) {

    for (uint32_t i = 0; i < kMaxRenderTargets; ++i)
        if (a.targetFormats[i] != b.targetFormats[i]) return false;
    if (a.depthStencilFormat != b.depthStencilFormat) return false;
    if (a.blendState != b.blendState) return false;
    if (a.rasterState != b.rasterState) return false;
    if (a.depthStencilState != b.depthStencilState) return false;
    if (a.topology != b.topology) return false;
    if (a.sampleCount != b.sampleCount) return false;

    if (a.geometryStage != b.geometryStage) return false;
    if (a.derivation != b.derivation) return false;
    if (a.flags != b.flags) return false;
    if (a.viewportYFlipped != b.viewportYFlipped) return false;

    const D3D12_RASTERIZER_DESC& r0 = a.d3d12.raster;
    const D3D12_RASTERIZER_DESC& r1 = b.d3d12.raster;
    if (r0.FillMode != r1.FillMode || r0.CullMode != r1.CullMode ||
        r0.DepthClipEnable != r1.DepthClipEnable ||
        r0.FrontCounterClockwise != r1.FrontCounterClockwise ||
        r0.DepthBias != r1.DepthBias ||
        r0.DepthBiasClamp != r1.DepthBiasClamp ||
        r0.SlopeScaledDepthBias != r1.SlopeScaledDepthBias ||
        r0.ConservativeRaster != r1.ConservativeRaster)
        return false;

    static const bool s_compareFullRaster = [] {
        const char* e = std::getenv("MCLA_NO_PSO_FULL_RASTER_KEY");
        return !(e && e[0] == '1');
    }();
    if (s_compareFullRaster &&
        (r0.MultisampleEnable != r1.MultisampleEnable ||
         r0.AntialiasedLineEnable != r1.AntialiasedLineEnable ||
         r0.ForcedSampleCount != r1.ForcedSampleCount))
        return false;

    const D3D12_BLEND_DESC& b0 = a.d3d12.blend;
    const D3D12_BLEND_DESC& b1 = b.d3d12.blend;
    if (b0.AlphaToCoverageEnable != b1.AlphaToCoverageEnable ||
        b0.IndependentBlendEnable != b1.IndependentBlendEnable)
        return false;
    for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (b0.RenderTarget[i].BlendEnable != b1.RenderTarget[i].BlendEnable ||
            b0.RenderTarget[i].LogicOpEnable != b1.RenderTarget[i].LogicOpEnable ||
            b0.RenderTarget[i].SrcBlend != b1.RenderTarget[i].SrcBlend ||
            b0.RenderTarget[i].DestBlend != b1.RenderTarget[i].DestBlend ||
            b0.RenderTarget[i].BlendOp != b1.RenderTarget[i].BlendOp ||
            b0.RenderTarget[i].SrcBlendAlpha != b1.RenderTarget[i].SrcBlendAlpha ||
            b0.RenderTarget[i].DestBlendAlpha != b1.RenderTarget[i].DestBlendAlpha ||
            b0.RenderTarget[i].BlendOpAlpha != b1.RenderTarget[i].BlendOpAlpha ||
            b0.RenderTarget[i].LogicOp != b1.RenderTarget[i].LogicOp ||
            b0.RenderTarget[i].RenderTargetWriteMask !=
                b1.RenderTarget[i].RenderTargetWriteMask)
            return false;

    const D3D12_DEPTH_STENCIL_DESC& d0 = a.d3d12.depthStencil;
    const D3D12_DEPTH_STENCIL_DESC& d1 = b.d3d12.depthStencil;
    return d0.DepthEnable == d1.DepthEnable &&
           d0.DepthWriteMask == d1.DepthWriteMask &&
           d0.DepthFunc == d1.DepthFunc &&
           d0.StencilEnable == d1.StencilEnable &&
           d0.StencilReadMask == d1.StencilReadMask &&
           d0.StencilWriteMask == d1.StencilWriteMask &&
           d0.FrontFace.StencilFailOp == d1.FrontFace.StencilFailOp &&
           d0.FrontFace.StencilDepthFailOp == d1.FrontFace.StencilDepthFailOp &&
           d0.FrontFace.StencilPassOp == d1.FrontFace.StencilPassOp &&
           d0.FrontFace.StencilFunc == d1.FrontFace.StencilFunc &&
           d0.BackFace.StencilFailOp == d1.BackFace.StencilFailOp &&
           d0.BackFace.StencilDepthFailOp == d1.BackFace.StencilDepthFailOp &&
           d0.BackFace.StencilPassOp == d1.BackFace.StencilPassOp &&
           d0.BackFace.StencilFunc == d1.BackFace.StencilFunc;
}

struct PipelineKey {
    uint64_t vsHash = 0;
    uint64_t psHash = 0;
    uint64_t vsHlslHash = 0;
    uint64_t psHlslHash = 0;
    uint64_t vertexDeclHash = 0;
    uint64_t inputLayoutHash = 0;
    PipelineState state;

    uint32_t refuseMask = kRefuseNone;
    uint32_t reserved = 0;
};

inline bool operator==(const PipelineKey& a, const PipelineKey& b) {
    return a.vsHash == b.vsHash && a.psHash == b.psHash &&
           a.vsHlslHash == b.vsHlslHash && a.psHlslHash == b.psHlslHash &&
           a.vertexDeclHash == b.vertexDeclHash &&
           a.inputLayoutHash == b.inputLayoutHash && a.state == b.state &&
           a.refuseMask == b.refuseMask;
}

struct PipelineKeyHash {
    std::size_t operator()(const PipelineKey& k) const noexcept;
};

struct PipelineStateInputs {
    uint32_t paClipCntl = 0;
    uint32_t paSuScModeCntl = 0;
    uint32_t paClVteCntl = 0;
    uint32_t colorFormats[kMaxRenderTargets] = {};
    uint32_t depthStencilFormat = 0;

    uint8_t primType = 0;
    bool haveRegisters = false;

    uint32_t registersPresent = kGuestRegNone;

    float polyOffsetFrontScale  = 0.0f;
    float polyOffsetFrontOffset = 0.0f;
    float polyOffsetBackScale   = 0.0f;
    float polyOffsetBackOffset  = 0.0f;

    uint32_t depthFormat = 0;

    uint32_t viewportWidth = 0;
    uint32_t viewportHeight = 0;

    bool requireMeasuredDepthState = false;

    uint32_t blendControl0 = 0;
    uint32_t blendControl[4] = {};
    uint32_t blendColorMask = 0;
    uint32_t depthControl = 0;
    uint32_t stencilRefMask = 0;

    bool samplesFontAtlas = false;

    bool is2DQuad = false;

    bool alphaToMaskEnable = false;

    bool viewportYFlipped = false;

    bool depthMirrored = true;
};

struct DecodedXenosRenderState {

    bool suPresent = false;
    bool cullFront = false;
    bool cullBack = false;
    bool frontIsCw = false;
    uint32_t polyMode = 0;
    uint32_t polyFrontType = 0;
    uint32_t polyBackType = 0;
    bool polyOffsetFrontEn = false;
    bool polyOffsetBackEn = false;
    bool polyOffsetParaEn = false;
    bool msaaEnable = false;
    bool vtxWindowOffsetEn = false;

    bool provokingVtxLast = false;
    bool perspCorrDis = false;
    bool multiPrimIbEna = false;
    bool quadOrderEnable = false;
    bool scOneQuadPerClock = false;

    bool polyOffsetRequested = false;

    bool clPresent = false;
    uint32_t ucpEnaMask = 0;
    uint32_t psUcpMode = 0;
    bool clipDisable = false;
    bool ucpCullOnly = false;

    bool vtePresent = false;
    bool vportXScaleEn = false;
    bool vportXOffsetEn = false;
    bool vportYScaleEn = false;
    bool vportYOffsetEn = false;
    bool vportZScaleEn = false;
    bool vportZOffsetEn = false;

    bool vportTransformApplied = false;

    uint8_t vtxXyFmt = 0, vtxZFmt = 0, vtxW0Fmt = 0;

    uint8_t minMaxPremulRgbMask = 0;
    uint8_t minMaxPremulAlphaMask = 0;
    uint8_t minPremulRgbMask = 0;
    uint8_t minPremulAlphaMask = 0;
};

DecodedXenosRenderState DecodeGuestRenderState(const PipelineStateInputs& in,
                                                uint32_t& refuseMask);

bool VerifyXenosRenderStateLayouts();

PipelineState DerivePipelineState(
    const PipelineStateInputs& in, uint32_t& refuseMask,
    DecodedXenosRenderState* decodedOut = nullptr);

PipelineKey ComputePipelineKey(uint64_t vsHash, uint64_t psHash,
                              uint64_t vsHlslHash, uint64_t psHlslHash,
                              uint64_t vertexDeclHash, const PipelineState& state);

inline PipelineKey ComputePipelineKey(uint64_t vsHash, uint64_t psHash,
                                      uint64_t vertexDeclHash, const PipelineState& state) {
    return ComputePipelineKey(vsHash, psHash, 0, 0, vertexDeclHash, state);
}

PipelineKey ComputePipelineKeyForLayout(uint64_t vsHash, uint64_t psHash,
                                       uint64_t vsHlslHash, uint64_t psHlslHash,
                                       uint64_t vertexDeclHash,
                                       const PipelineState& state,
                                       const std::vector<D3D12_INPUT_ELEMENT_DESC>& inputLayout);

uint64_t HashPipelineKey(const PipelineKey& key);

uint64_t HashShaderBytecode(const std::vector<uint8_t>& bytecode);
uint64_t HashShaderBytecode(const std::string& hlsl);

bool BuildGrcFvfInputLayout(const native::GrcFvfDeclaration& decl,
                            std::vector<D3D12_INPUT_ELEMENT_DESC>& out,
                            uint64_t* outDeclHash = nullptr);

inline bool BuildGrcFvfInputLayout(const native::GrcFvfDesc& raw,
                                   std::vector<D3D12_INPUT_ELEMENT_DESC>& out,
                                   uint64_t* outDeclHash = nullptr) {
    return BuildGrcFvfInputLayout(native::DecodeGrcFvf(raw), out, outDeclHash);
}

uint64_t HashInputLayout(const std::vector<D3D12_INPUT_ELEMENT_DESC>& layout);

struct ConstantBankBinding {
    uint32_t shaderRegister = 0;
    uint32_t space = 0;
    uint32_t requiredBytes = 0;
    uint32_t rootParameter = 0;
    uint32_t valid = 0;
};

struct ConstantBankPack {
    uint32_t registersPacked = 0;
    uint32_t zeroFilledBytes = 0;
    uint32_t guestBytes = 0;
    bool truncated = false;
    bool ok = false;
};

ConstantBankPack PackXenosConstantBank(const uint8_t* guestBeBytes, size_t guestBytes,
                                       uint8_t* dstBank, size_t dstBytes);

ConstantBankBinding ResolveConstantBankBinding(const DxcRuntime::CbvBinding& cbv);

constexpr const char* kGeometryProfile = "gs_6_0";

std::string BuildRectangleGeometryShaderHlsl(std::string_view vsHlsl,
                                             const char* caller);

uint32_t RectangleDrawsOffered();

struct CompileTask {
    PipelineKey key;
    int64_t queuedAtNs = 0;
    std::string vsHlsl;
    std::string psHlsl;
    std::vector<D3D12_INPUT_ELEMENT_DESC> inputLayout;

    std::promise<Microsoft::WRL::ComPtr<ID3D12PipelineState>> promise;
};

struct PipelineCacheStats {
    uint32_t lookups = 0;
    uint32_t hits = 0;
    uint32_t misses = 0;
    uint32_t queued = 0;
    uint32_t inFlightDuplicate = 0;
    uint32_t refusals = 0;
    uint32_t refusalsByReason[32] = {};
    uint32_t saturated = 0;
    uint32_t compileFailures = 0;
    uint32_t dxcUnavailable = 0;
    uint32_t nullInsertRejected = 0;
    uint32_t unmeasuredDepthState = 0;

    uint32_t unmeasuredBlendState = 0;
    uint32_t viewportUnresolved = 0;
    uint32_t missingRegisters = 0;

    uint32_t polyOffsetUnresolved = 0;

    uint32_t rectangleDrawsOffered = 0;
    uint32_t geomStageCreated = 0;
    uint32_t geomStageCompileFailed = 0;
    uint32_t geomStageUnbuildable = 0;

    uint32_t geomStageWaited = 0;
    uint32_t geomStageWaitFailed = 0;
    uint32_t size = 0;    uint32_t inflight = 0;
};

static_assert(kPipelineRefusalBitCount <= 32u,
              "PipelineRefusal grew past PipelineCacheStats::refusalsByReason[32]");

class PipelineCache {
public:
    explicit PipelineCache(std::size_t maxEntries = 16384);
    ~PipelineCache();

    void StartWorker(Microsoft::WRL::ComPtr<ID3D12Device> device,
                     Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature);
    bool Precache(const Microsoft::WRL::ComPtr<ID3D12Device>& device,
                  const Microsoft::WRL::ComPtr<ID3D12RootSignature>& rootSignature);

    void StopWorker();

    Microsoft::WRL::ComPtr<ID3D12PipelineState> GetOrCompile(
        const PipelineKey& key,
        const std::string& vsHlsl,
        const std::string& psHlsl,
        const std::vector<D3D12_INPUT_ELEMENT_DESC>& inputLayout,
        const char* caller = "pipeline_cache.h:undefined",
        bool* outCarriesGeometryStage = nullptr,
        bool isGuestDraw = true,
        bool* outMapHit = nullptr,
        bool* outNegativeHit = nullptr,
        long minimumWaitMs = 0);

    uint32_t Generation() const { return generation_.load(std::memory_order_acquire); }
    uint32_t FailedGeneration() const { return failedGeneration_.load(std::memory_order_acquire); }

    void NoteMemoHit() {
        statLookups_.fetch_add(1, std::memory_order_relaxed);
        statHits_.fetch_add(1, std::memory_order_relaxed);
    }

    void SetFallbackPipeline(Microsoft::WRL::ComPtr<ID3D12PipelineState> fallback);

    void SetGeometryStageSupported(bool supported) { geometryStageSupported_ = supported; }
    bool GeometryStageSupported() const { return geometryStageSupported_; }

    PipelineCacheStats Stats() const;

    std::size_t Size() const {
        std::lock_guard<std::mutex> lock(mapMutex_);
        return map_.size();
    }

    uint32_t SamplerMaskFor(const PipelineKey& key) const;

private:
    enum class PrewarmSource : uint8_t { kLive, kUser, kSeed, kVinylPack };

    void Insert(const PipelineKey& key, Microsoft::WRL::ComPtr<ID3D12PipelineState> pso,
                uint32_t samplerMask, PrewarmSource source);

    void WorkerLoop(Microsoft::WRL::ComPtr<ID3D12Device> device,
                    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature);

    void ResolveCachePaths();
    bool PrewarmPsoCache(Microsoft::WRL::ComPtr<ID3D12Device> device,
                         Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature);
    bool AppendPsoDescription(
        const CompileTask& task,
        const std::vector<uint8_t>& vsDxil,
        const std::vector<uint8_t>& psDxil,
        const std::vector<uint8_t>& gsDxil,
        const std::vector<DxcRuntime::ResourceBinding>& vsResources,
        const std::vector<DxcRuntime::ResourceBinding>& psResources,
        const std::vector<ConstantBankBinding>& bindings,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
        uint64_t rootSignatureHash);

    Microsoft::WRL::ComPtr<ID3D12PipelineState> WaitForGeomStagePso(
        const PipelineKey& key, const char* caller,
        const std::shared_future<Microsoft::WRL::ComPtr<ID3D12PipelineState>>& fut,
        bool* outCarriesGeometryStage, bool queuedByMe, long minimumWaitMs);

    bool RefuseOnce(const PipelineKey& key, uint32_t reason, const char* caller,
                    const char* detail);

    std::size_t maxEntries_;

    static constexpr std::size_t kMaxInflight = 256;

    static constexpr long kGeomStageWaitTimeoutMs = 2000;
    std::vector<PipelineKey> order_;
    std::unordered_map<PipelineKey, Microsoft::WRL::ComPtr<ID3D12PipelineState>, PipelineKeyHash> map_;
    mutable std::mutex mapMutex_;

mutable std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::queue<CompileTask> taskQueue_;
    bool stopWorker_ = false;
    std::vector<std::thread> workerThreads_;
    std::atomic<bool> dxcUnavailable_{false};
    std::atomic<uint64_t> dxcLatchedSkips_{0};

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;

    std::string psoCachePath_;
    std::string psoSeedPath_;
    bool psoSeedOnly_ = false;
    uint64_t psoCacheValidBytes_ = 0;
    uint64_t rootSignatureHash_ = 0;
    bool rootSignatureHashValid_ = false;
    bool psoCacheWritePrepared_ = false;
    bool psoCacheWriteFailed_ = false;
    mutable std::mutex persistMutex_;
    std::unordered_set<PipelineKey, PipelineKeyHash> persistedKeys_;

    Microsoft::WRL::ComPtr<ID3D12PipelineState> fallbackPso_;
    std::mutex fallbackMutex_;


    std::unordered_map<PipelineKey,
                       std::shared_future<Microsoft::WRL::ComPtr<ID3D12PipelineState>>,
                       PipelineKeyHash> inflightFutures_;

    size_t activeWorkers_ = 0;


    std::unordered_map<PipelineKey, uint32_t, PipelineKeyHash> samplerMasks_;

    std::unordered_map<PipelineKey, PrewarmSource, PipelineKeyHash> prewarmSources_;

    std::unordered_set<PipelineKey, PipelineKeyHash> seedKeys_;

    std::unordered_set<PipelineKey, PipelineKeyHash> refusedKeys_;

    static constexpr std::size_t kMaxFailedKeys = 4096;
    std::unordered_set<PipelineKey, PipelineKeyHash> failedKeys_;
    std::vector<PipelineKey> failedOrder_;
    std::atomic<uint32_t> failedCount_{0};
    std::atomic<uint32_t> failedGeneration_{0};
    void RecordFailedKeyLocked(const PipelineKey& key);
    mutable std::mutex statsMutex_;
    PipelineCacheStats stats_;
    std::atomic<uint32_t> statLookups_{0};
    std::atomic<uint32_t> generation_{0};
    std::atomic<uint32_t> statHits_{0};
    std::atomic<uint32_t> statMisses_{0};

    bool geometryStageSupported_ = false;
    static constexpr std::size_t kMaxRefusalKeys = 512;
};

std::string PerfPsoRow();

}
