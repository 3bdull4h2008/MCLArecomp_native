#include "diag_threads.h"
#include "pipeline_cache.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <atomic>
#include <cstdlib>
#include <vector>
#include "common/logging.h"
#include "d3d12_backend.h"
#include "dxc_runtime.h"
#include "texture_decode.h"
#include <filesystem>
#include <fstream>
#include <set>
#include <mutex>

namespace mcla::renderer {

#define MCLA_ASSERT_SDK_FILTER(nativeName, sdkName)                            \
    static_assert(                                                              \
        static_cast<uint32_t>(native::kD3D12Filter##nativeName) ==             \
            static_cast<uint32_t>(D3D12_FILTER_##sdkName),                     \
        "renderer/texture_decode.h kD3D12Filter" #nativeName                    \
        " disagrees with d3d12.h D3D12_FILTER_" #sdkName)
MCLA_ASSERT_SDK_FILTER(MinMagMipPoint, MIN_MAG_MIP_POINT);
MCLA_ASSERT_SDK_FILTER(MinMagPointMipLinear, MIN_MAG_POINT_MIP_LINEAR);

MCLA_ASSERT_SDK_FILTER(MinPointMagMipPoint, MIN_POINT_MAG_LINEAR_MIP_POINT);
MCLA_ASSERT_SDK_FILTER(MinPointMagMipLinear, MIN_POINT_MAG_MIP_LINEAR);
MCLA_ASSERT_SDK_FILTER(MinLinearMagMipPoint, MIN_LINEAR_MAG_MIP_POINT);
MCLA_ASSERT_SDK_FILTER(MinLinearMagMipLinear, MIN_LINEAR_MAG_POINT_MIP_LINEAR);
MCLA_ASSERT_SDK_FILTER(MinMagMipLinear, MIN_MAG_MIP_LINEAR);
MCLA_ASSERT_SDK_FILTER(Anisotropic, ANISOTROPIC);
MCLA_ASSERT_SDK_FILTER(ComparisonMinMagMipPoint, COMPARISON_MIN_MAG_MIP_POINT);
MCLA_ASSERT_SDK_FILTER(ComparisonMinMagPointMipLinear, COMPARISON_MIN_MAG_POINT_MIP_LINEAR);
MCLA_ASSERT_SDK_FILTER(ComparisonMinPointMagMipPoint, COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT);
MCLA_ASSERT_SDK_FILTER(ComparisonMinPointMagMipLinear, COMPARISON_MIN_POINT_MAG_MIP_LINEAR);
MCLA_ASSERT_SDK_FILTER(ComparisonMinLinearMagMipPoint, COMPARISON_MIN_LINEAR_MAG_MIP_POINT);
MCLA_ASSERT_SDK_FILTER(ComparisonMinLinearMagMipLinear, COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR);
MCLA_ASSERT_SDK_FILTER(ComparisonMinMagMipLinear, COMPARISON_MIN_MAG_MIP_LINEAR);
MCLA_ASSERT_SDK_FILTER(ComparisonAnisotropic, COMPARISON_ANISOTROPIC);
#undef MCLA_ASSERT_SDK_FILTER

#define MCLA_ASSERT_SDK_VALUE(constant, sdkName)                               \
    static_assert(static_cast<uint32_t>(constant) ==                           \
                      static_cast<uint32_t>(sdkName),                          \
                  "renderer/texture_decode.h " #constant " disagrees with "    \
                  "d3d12.h " #sdkName)
MCLA_ASSERT_SDK_VALUE(native::kD3D12AddressModeWrap, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
MCLA_ASSERT_SDK_VALUE(native::kD3D12AddressModeMirror, D3D12_TEXTURE_ADDRESS_MODE_MIRROR);
MCLA_ASSERT_SDK_VALUE(native::kD3D12AddressModeClamp, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
MCLA_ASSERT_SDK_VALUE(native::kD3D12AddressModeBorder, D3D12_TEXTURE_ADDRESS_MODE_BORDER);
MCLA_ASSERT_SDK_VALUE(native::kD3D12AddressModeMirrorOnce, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncNone, D3D12_COMPARISON_FUNC_NONE);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncNever, D3D12_COMPARISON_FUNC_NEVER);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncLess, D3D12_COMPARISON_FUNC_LESS);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncEqual, D3D12_COMPARISON_FUNC_EQUAL);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncLessEqual, D3D12_COMPARISON_FUNC_LESS_EQUAL);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncGreater, D3D12_COMPARISON_FUNC_GREATER);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncNotEqual, D3D12_COMPARISON_FUNC_NOT_EQUAL);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncGreaterEqual, D3D12_COMPARISON_FUNC_GREATER_EQUAL);
MCLA_ASSERT_SDK_VALUE(native::kD3D12ComparisonFuncAlways, D3D12_COMPARISON_FUNC_ALWAYS);
#undef MCLA_ASSERT_SDK_VALUE

static uint64_t CombineHash(uint64_t a, uint64_t b) {
    uint64_t h = a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2));
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static uint64_t HashBytes(const void* data, size_t len, uint64_t seed) {

    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed ^ 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

static uint64_t HashState(const PipelineState& state) {
    uint64_t h = 0;
    for (uint32_t i = 0; i < kMaxRenderTargets; ++i)
        h = CombineHash(h, state.targetFormats[i]);
    h = CombineHash(h, state.depthStencilFormat);
    h = CombineHash(h, state.blendState);
    h = CombineHash(h, state.rasterState);
    h = CombineHash(h, state.depthStencilState);
    h = CombineHash(h, state.topology);
    h = CombineHash(h, state.sampleCount);
    h = CombineHash(h, state.geometryStage);
    h = CombineHash(h, state.derivation);
    h = CombineHash(h, state.flags);
    h = CombineHash(h, state.viewportYFlipped ? 1u : 0u);

    static const bool s_legacyRawHash = [] {
        const char* e = std::getenv("MCLA_NO_PSO_STABLE_KEY_HASH");
        return e && e[0] == '1';
    }();
    static const bool s_fullRasterKey = [] {
        const char* e = std::getenv("MCLA_NO_PSO_FULL_RASTER_KEY");
        return !(e && e[0] == '1');
    }();
    if (s_legacyRawHash) {
        h = HashBytes(&state.d3d12.raster, sizeof(state.d3d12.raster), h);
        h = HashBytes(&state.d3d12.blend, sizeof(state.d3d12.blend), h);
        h = HashBytes(&state.d3d12.depthStencil, sizeof(state.d3d12.depthStencil), h);
        return h;
    }
    auto mixFloat = [&h](float value) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        h = CombineHash(h, bits);
    };
    const D3D12_RASTERIZER_DESC& raster = state.d3d12.raster;
    h = CombineHash(h, static_cast<uint32_t>(raster.FillMode));
    h = CombineHash(h, static_cast<uint32_t>(raster.CullMode));
    h = CombineHash(h, static_cast<uint32_t>(raster.FrontCounterClockwise));
    h = CombineHash(h, static_cast<uint32_t>(raster.DepthBias));
    mixFloat(raster.DepthBiasClamp);
    mixFloat(raster.SlopeScaledDepthBias);
    h = CombineHash(h, static_cast<uint32_t>(raster.DepthClipEnable));
    if (s_fullRasterKey) {
        h = CombineHash(h, static_cast<uint32_t>(raster.MultisampleEnable));
        h = CombineHash(h, static_cast<uint32_t>(raster.AntialiasedLineEnable));
        h = CombineHash(h, raster.ForcedSampleCount);
    }
    h = CombineHash(h, static_cast<uint32_t>(raster.ConservativeRaster));
    const D3D12_BLEND_DESC& blend = state.d3d12.blend;
    h = CombineHash(h, static_cast<uint32_t>(blend.AlphaToCoverageEnable));
    h = CombineHash(h, static_cast<uint32_t>(blend.IndependentBlendEnable));
    for (const auto& target : blend.RenderTarget) {
        h = CombineHash(h, static_cast<uint32_t>(target.BlendEnable));
        h = CombineHash(h, static_cast<uint32_t>(target.LogicOpEnable));
        h = CombineHash(h, static_cast<uint32_t>(target.SrcBlend));
        h = CombineHash(h, static_cast<uint32_t>(target.DestBlend));
        h = CombineHash(h, static_cast<uint32_t>(target.BlendOp));
        h = CombineHash(h, static_cast<uint32_t>(target.SrcBlendAlpha));
        h = CombineHash(h, static_cast<uint32_t>(target.DestBlendAlpha));
        h = CombineHash(h, static_cast<uint32_t>(target.BlendOpAlpha));
        h = CombineHash(h, static_cast<uint32_t>(target.LogicOp));
        h = CombineHash(h, target.RenderTargetWriteMask);
    }
    const D3D12_DEPTH_STENCIL_DESC& depthStencil = state.d3d12.depthStencil;
    h = CombineHash(h, static_cast<uint32_t>(depthStencil.DepthEnable));
    h = CombineHash(h, static_cast<uint32_t>(depthStencil.DepthWriteMask));
    h = CombineHash(h, static_cast<uint32_t>(depthStencil.DepthFunc));
    h = CombineHash(h, static_cast<uint32_t>(depthStencil.StencilEnable));
    h = CombineHash(h, depthStencil.StencilReadMask);
    h = CombineHash(h, depthStencil.StencilWriteMask);
    for (const auto* face : {&depthStencil.FrontFace, &depthStencil.BackFace}) {
        h = CombineHash(h, static_cast<uint32_t>(face->StencilFailOp));
        h = CombineHash(h, static_cast<uint32_t>(face->StencilDepthFailOp));
        h = CombineHash(h, static_cast<uint32_t>(face->StencilPassOp));
        h = CombineHash(h, static_cast<uint32_t>(face->StencilFunc));
    }
    return h;
}

PipelineKey ComputePipelineKey(uint64_t vsHash, uint64_t psHash,
                              uint64_t vsHlslHash, uint64_t psHlslHash,
                              uint64_t vertexDeclHash, const PipelineState& state) {
    PipelineKey key;
    key.vsHash = vsHash;
    key.psHash = psHash;
    key.vsHlslHash = vsHlslHash;
    key.psHlslHash = psHlslHash;
    key.vertexDeclHash = vertexDeclHash;
    key.inputLayoutHash = 0;
    key.state = state;

    if (state.derivation == kStateDerivedNone) key.refuseMask |= kRefuseStateNotDerived;
    if (state.sampleCount == 0) key.refuseMask |= kRefuseStateNotDerived;
    return key;
}

PipelineKey ComputePipelineKeyForLayout(
        uint64_t vsHash, uint64_t psHash,
        uint64_t vsHlslHash, uint64_t psHlslHash,
        uint64_t vertexDeclHash,
        const PipelineState& state,
        const std::vector<D3D12_INPUT_ELEMENT_DESC>& inputLayout) {
    PipelineKey key = ComputePipelineKey(vsHash, psHash, vsHlslHash, psHlslHash, vertexDeclHash, state);
    key.inputLayoutHash = HashInputLayout(inputLayout);
    if (inputLayout.empty()) key.refuseMask |= kRefuseEmptyInputLayout;
    return key;
}

uint64_t HashPipelineKey(const PipelineKey& key) {
    uint64_t h = CombineHash(key.vsHash, key.psHash);
    h = CombineHash(h, key.vsHlslHash);
    h = CombineHash(h, key.psHlslHash);
    h = CombineHash(h, key.vertexDeclHash);
    h = CombineHash(h, key.inputLayoutHash);
    h = CombineHash(h, HashState(key.state));
    h = CombineHash(h, key.refuseMask);
    return h;
}

std::size_t PipelineKeyHash::operator()(const PipelineKey& k) const noexcept {
    return static_cast<std::size_t>(HashPipelineKey(k));
}

static uint64_t Fnv1a64(const uint8_t* data, size_t len) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < len; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

uint64_t HashShaderBytecode(const std::vector<uint8_t>& bytecode) {
    return Fnv1a64(bytecode.data(), bytecode.size());
}

uint64_t HashShaderBytecode(const std::string& hlsl) {

    const char* p = hlsl.data();
    size_t n = hlsl.size();
    uint64_t h = 0xcbf29ce484222325ull ^ n;
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t w;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return n ? (h ^ Fnv1a64(reinterpret_cast<const uint8_t*>(p), n)) * 0x100000001b3ull : h;
}

void FormatPipelineRefusal(uint32_t mask, char* out, size_t outBytes) {
    if (!out || outBytes == 0) return;
    out[0] = '\0';
    struct Entry { uint32_t bit; const char* name; };
    static constexpr Entry kNames[] = {
        {kRefuseStateNotDerived,        "state-not-derived"},
        {kRefuseEmptyHlsl,              "empty-hlsl"},
        {kRefuseNoDevice,               "no-device"},
        {kRefuseNoRootSignature,        "no-root-signature"},
        {kRefuseEmptyInputLayout,       "empty-input-layout"},
        {kRefuseLayoutDeclHashMismatch, "layout-hash-mismatch"},
        {kRefuseUnsupportedPolyMode,    "unsupported-poly-mode"},
        {kRefuseTopologyUnknown,        "unsupported-topology"},
        {kRefuseOverTextureSlots,       "srv-outside-t0-t3"},
        {kRefuseSamplerRegister,        "sampler-not-s0"},
        {kRefuseRequiredDepthState,     "unmeasured-depth-state-required"},
        {kRefuseQueueSaturated,         "compile-queue-saturated"},

        {kRefuseNoPaSuScModeCntl,       "no-0x2205-pa-su-sc-mode-cntl"},
        {kRefuseNoPaClipCntl,           "no-0x2204-pa-cl-clip-cntl"},
        {kRefuseNoPaClVteCntl,          "no-0x2206-pa-cl-vte-cntl"},
        {kRefuseViewportExtentsUnmeasured, "viewport-extents-unmeasured"},

        {kRefuseNoPolyOffsetFront,  "no-0x2380-0x2381-pa-su-poly-offset-front"},
        {kRefuseNoPolyOffsetBack,   "no-0x2382-0x2383-pa-su-poly-offset-back"},
        {kRefuseNoDepthInfo,        "no-0x2002-rb-depth-info-depth-format"},

        {kRefuseGeometryStageUnsupported, "geom-stage-unsupported-at-this-feature-level"},
        {kRefuseGeometryShaderUnbuildable, "geom-stage-not-derivable-from-vs-signature"},

        {kRefusePsoCreateFailed,       "pso-create-failed"},

        {kRefuseBlendConstantFactor,   "blend-constant-factor"},
    };

    static_assert(sizeof(kNames) / sizeof(kNames[0]) == kPipelineRefusalBitCount,
                  "kNames has one entry per PipelineRefusal bit, no more and no fewer");
    size_t used = 0;

    for (const auto& e : kNames) {
        if (!(mask & e.bit)) continue;
        const size_t n = std::strlen(e.name);
        const size_t need = used ? n + 1 : n;
        if (used + need + 1 >= outBytes) break;
        if (used) out[used++] = '|';
        std::memcpy(out + used, e.name, n);
        used += n;
        out[used] = '\0';
    }

    if (used == 0 && mask != kRefuseNone) {
        std::snprintf(out, outBytes, "unnamed-0x%08X", mask);
        return;
    }
    if (used == 0) std::strncpy(out, "none", outBytes - 1);
}

namespace {

constexpr float kD3D10PolygonOffsetFactorUnorm24 =
    static_cast<float>((UINT32_C(1) << 24) - 1);
constexpr float kD3D10PolygonOffsetFactorFloat24 =
    static_cast<float>(UINT32_C(1) << (21 + 3));

constexpr float kPolygonOffsetScaleSubpixelUnit = 1.0f / 16.0f;

int32_t D3D10IntegerPolygonOffset(bool isFloat24, float polygonOffset) {
    const float factor = isFloat24
            ? kD3D10PolygonOffsetFactorFloat24 * (1.0f / 8.0f)
            : kD3D10PolygonOffsetFactorUnorm24;
    int32_t v = static_cast<int32_t>(std::ceil(std::abs(polygonOffset) * factor));
    if (isFloat24) v <<= 3;
    return polygonOffset < 0 ? -v : v;
}

struct SuScModeCntl {
    uint32_t cullFront       : 1;
    uint32_t cullBack        : 1;
    uint32_t face            : 1;
    uint32_t polyMode        : 2;
    uint32_t polyFrontType   : 3;
    uint32_t polyBackType    : 3;
    uint32_t polyOffFrontEn  : 1;
    uint32_t polyOffBackEn   : 1;
    uint32_t polyOffParaEn   : 1;
    uint32_t _pad14          : 1;
    uint32_t msaaEnable      : 1;
    uint32_t vtxWindowOffset : 1;
    uint32_t _pad17          : 2;

    uint32_t provokingVtxLast  : 1;
    uint32_t perspCorrDis      : 1;
    uint32_t multiPrimIbEna    : 1;

    uint32_t _pad22            : 1;
    uint32_t quadOrderEnable   : 1;
    uint32_t scOneQuadPerClock : 1;
    uint32_t _pad25            : 7;

};

struct ClipCntl {
    uint32_t ucpEna0 : 1;
    uint32_t ucpEna1 : 1;
    uint32_t ucpEna2 : 1;
    uint32_t ucpEna3 : 1;
    uint32_t ucpEna4 : 1;
    uint32_t ucpEna5 : 1;
    uint32_t pad6    : 8;
    uint32_t psUcpMode : 2;
    uint32_t clipDisable : 1;
    uint32_t ucpCullOnly : 1;
    uint32_t boundaryEdge : 1;
    uint32_t dxClipSpaceDef : 1;
    uint32_t disClipErrDetect : 1;
    uint32_t vtxKillOr : 1;
    uint32_t xyNanRetain : 1;
    uint32_t zNanRetain : 1;
    uint32_t wNanRetain : 1;
    uint32_t pad25 : 7;
};

struct ClVteCntl {
    uint32_t vportXScaleEn  : 1;
    uint32_t vportXOffsetEn : 1;
    uint32_t vportYScaleEn  : 1;
    uint32_t vportYOffsetEn : 1;
    uint32_t vportZScaleEn  : 1;
    uint32_t vportZOffsetEn : 1;
    uint32_t pad6           : 2;
    uint32_t vtxXyFmt       : 1;
    uint32_t vtxZFmt        : 1;
    uint32_t vtxW0Fmt       : 1;
    uint32_t perfcounterRef : 1;
    uint32_t rest           : 20;
};

static_assert(sizeof(SuScModeCntl) == sizeof(uint32_t),
              "PA_SU_SC_MODE_CNTL overlay must stay exactly one dword "
              "(D2: 17 named + 2 (_pad17) + 3 named + 1 (_pad22) + 2 named + "
              "7 (_pad25) = 32)");
static_assert(sizeof(ClipCntl) == sizeof(uint32_t),
              "PA_CL_CLIP_CNTL overlay must stay exactly one dword");
static_assert(sizeof(ClVteCntl) == sizeof(uint32_t),
              "PA_CL_VTE_CNTL overlay must stay exactly one dword");

struct F646LayoutProbe {
    uint32_t raw;
    uint32_t expectCullFront, expectCullBack, expectFace, expectPolyMode;
    uint32_t expectPolyFrontType, expectPolyBackType, expectMsaa;
    uint32_t expectClipDisable;
    uint32_t expectVportXScaleEn, expectVtxXyFmt, expectVtxZFmt;
};

constexpr F646LayoutProbe kF646Measured = {
     0x00010000u,
     0u,  0u,  0u,
     0u,  0u,  0u,
     0u,
     1u,
     0u,  0u,  0u,
};

constexpr uint32_t kF646VteRaw = (1u << 8) | (1u << 9);

constexpr uint32_t kD2Pad17Raw  = (1u << 17) | (1u << 18);
constexpr uint32_t kD2ProvokingVtxLastRaw = (1u << 19);
constexpr uint32_t kD2PerspCorrDisRaw     = (1u << 20);
constexpr uint32_t kD2MultiPrimIbEnaRaw   = (1u << 21);
constexpr uint32_t kD2Pad22Raw            = (1u << 22);
constexpr uint32_t kD2QuadOrderEnableRaw  = (1u << 23);
constexpr uint32_t kD2ScOneQuadPerClockRaw = (1u << 24);
constexpr uint32_t kD2Pad25Raw            = (1u << 25);

struct D2TailValues {
    uint32_t pad17, provokingVtxLast, perspCorrDis, multiPrimIbEna;
    uint32_t pad22, quadOrderEnable, scOneQuadPerClock, pad25;
};
static D2TailValues ReadSuScModeCntlTail(uint32_t raw) {
    SuScModeCntl s{};
    std::memcpy(&s, &raw, sizeof(s));
    return D2TailValues{s._pad17,  s.provokingVtxLast, s.perspCorrDis,
                        s.multiPrimIbEna, s._pad22,     s.quadOrderEnable,
                        s.scOneQuadPerClock, s._pad25};
}

}

bool VerifyXenosRenderStateLayouts() {
    SuScModeCntl su{};
    std::memcpy(&su, &kF646Measured.raw, sizeof(su));
    if (su.cullFront != kF646Measured.expectCullFront) return false;
    if (su.cullBack != kF646Measured.expectCullBack) return false;
    if (su.face != kF646Measured.expectFace) return false;
    if (su.polyMode != kF646Measured.expectPolyMode) return false;
    if (su.polyFrontType != kF646Measured.expectPolyFrontType) return false;
    if (su.polyBackType != kF646Measured.expectPolyBackType) return false;
    if (su.msaaEnable != kF646Measured.expectMsaa) return false;

    if (su.vtxWindowOffset != 1u) return false;

    struct TailCase { uint32_t raw; D2TailValues expect; };
    static constexpr TailCase kD2Cases[] = {

        {kD2Pad17Raw,             {3u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}},
        {kD2ProvokingVtxLastRaw,  {0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u}},
        {kD2PerspCorrDisRaw,      {0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u}},
        {kD2MultiPrimIbEnaRaw,    {0u, 0u, 0u, 1u, 0u, 0u, 0u, 0u}},
        {kD2Pad22Raw,             {0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u}},
        {kD2QuadOrderEnableRaw,   {0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u}},
        {kD2ScOneQuadPerClockRaw, {0u, 0u, 0u, 0u, 0u, 0u, 1u, 0u}},

        {kD2Pad25Raw,             {0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u}},
    };
    for (const TailCase& c : kD2Cases) {
        const D2TailValues got = ReadSuScModeCntlTail(c.raw);
        if (got.pad17 != c.expect.pad17 ||
            got.provokingVtxLast != c.expect.provokingVtxLast ||
            got.perspCorrDis != c.expect.perspCorrDis ||
            got.multiPrimIbEna != c.expect.multiPrimIbEna ||
            got.pad22 != c.expect.pad22 ||
            got.quadOrderEnable != c.expect.quadOrderEnable ||
            got.scOneQuadPerClock != c.expect.scOneQuadPerClock ||
            got.pad25 != c.expect.pad25)
            return false;
    }

    {
        constexpr uint32_t kD2AllNamedRaw = (1u << 17) | (1u << 18) | (1u << 19) |
                                            (1u << 20) | (1u << 21) | (1u << 23) |
                                            (1u << 24);
        const D2TailValues got = ReadSuScModeCntlTail(kD2AllNamedRaw);
        if (got.pad17 != 3u || got.provokingVtxLast != 1u || got.perspCorrDis != 1u ||
            got.multiPrimIbEna != 1u || got.pad22 != 0u || got.quadOrderEnable != 1u ||
            got.scOneQuadPerClock != 1u || got.pad25 != 0u)
            return false;
    }

    ClipCntl cl{};
    std::memcpy(&cl, &kF646Measured.raw, sizeof(cl));
    if (cl.clipDisable != kF646Measured.expectClipDisable) return false;
    if (cl.ucpEna0 || cl.ucpEna1 || cl.ucpEna2 || cl.ucpEna3 || cl.ucpEna4 ||
        cl.ucpEna5 || cl.psUcpMode || cl.ucpCullOnly || cl.boundaryEdge ||
        cl.dxClipSpaceDef || cl.disClipErrDetect || cl.vtxKillOr ||
        cl.xyNanRetain || cl.zNanRetain || cl.wNanRetain)
        return false;

    ClVteCntl vte{};
    std::memcpy(&vte, &kF646VteRaw, sizeof(vte));
    if (vte.vtxXyFmt != 1u) return false;
    if (vte.vtxZFmt != 1u) return false;
    if (vte.vtxW0Fmt != 0u) return false;
    if (vte.vportXScaleEn != 0u) return false;
    if (vte.vportYScaleEn != 0u) return false;
    if (vte.vportZScaleEn != 0u) return false;
    if (vte.vportXOffsetEn != 0u) return false;
    if (vte.vportYOffsetEn != 0u) return false;
    if (vte.vportZOffsetEn != 0u) return false;
    if (vte.perfcounterRef != 0u) return false;
    return true;
}

static void ApplyBaselineD3D12State(PipelineState& s) {
    D3D12_RASTERIZER_DESC& r = s.d3d12.raster;
    r.FillMode = D3D12_FILL_MODE_SOLID;
    r.CullMode = D3D12_CULL_MODE_NONE;
    r.DepthClipEnable = TRUE;
    r.FrontCounterClockwise = TRUE;

    r.DepthBias = 0;
    r.DepthBiasClamp = 0.0f;
    r.SlopeScaledDepthBias = 0.0f;

    r.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    r.AntialiasedLineEnable = FALSE;
    r.MultisampleEnable = (s.sampleCount > 1) ? TRUE : FALSE;

    D3D12_BLEND_DESC& b = s.d3d12.blend;
    b.AlphaToCoverageEnable = FALSE;
    b.IndependentBlendEnable = FALSE;

    for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        b.RenderTarget[i].BlendEnable = FALSE;
        b.RenderTarget[i].LogicOpEnable = FALSE;
        b.RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
        b.RenderTarget[i].DestBlend = D3D12_BLEND_ZERO;
        b.RenderTarget[i].BlendOp = D3D12_BLEND_OP_ADD;
        b.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
        b.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ZERO;
        b.RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTarget[i].LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    D3D12_DEPTH_STENCIL_DESC& d = s.d3d12.depthStencil;
    d.DepthEnable = FALSE;
    d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.StencilEnable = FALSE;
    d.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    d.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    d.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    d.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    d.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    d.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.BackFace = d.FrontFace;
}

static constexpr uint32_t kCountedPrimTypes = 17;

static const char* XenosPrimTypeName(uint32_t primType) {
    switch (primType) {
        case 0x00: return "kNone";
        case 0x01: return "kPointList";
        case 0x02: return "kLineList";
        case 0x03: return "kLineStrip";
        case 0x04: return "kTriangleList";
        case 0x05: return "kTriangleFan";
        case 0x06: return "kTriangleStrip";
        case 0x07: return "kTriangleWithWFlags";
        case 0x08: return "kRectangleList";
        case 0x0C: return "kLineLoop";
        case 0x0D: return "kQuadList";
        case 0x0E: return "kQuadStrip";
        case 0x0F: return "kPolygon";
        default:   return primType < 0x10 ? "kUndefined" : "k2DOrTessellation";
    }
}

namespace {
void CountMissingRegister(const char* regName, const char* regIndex) {
    static std::atomic<uint32_t> s_missing{0};
    const uint32_t n = s_missing.fetch_add(1) + 1;
    if (n <= 4 || (n % 200) == 0)
        MCLA_LOG_WARN("PC-REG-MISSING #{} {} (0x{}) absent from the draw packet; "
                      "PSO refused, raster state NOT defaulted to zero",
                      n, regName, regIndex);
}
}

DecodedXenosRenderState DecodeGuestRenderState(const PipelineStateInputs& in,
                                                uint32_t& refuseMask) {
    DecodedXenosRenderState d;

    if (!(in.registersPresent & kGuestRegPaSuScModeCntl)) {
        refuseMask |= kRefuseNoPaSuScModeCntl;
        CountMissingRegister("PA_SU_SC_MODE_CNTL", "2205");
    } else {
        SuScModeCntl su;
        std::memcpy(&su, &in.paSuScModeCntl, sizeof(su));
        d.suPresent   = true;
        d.cullFront   = su.cullFront != 0u;
        d.cullBack    = su.cullBack != 0u;
        d.frontIsCw   = su.face != 0u;
        d.polyMode    = su.polyMode;
        d.polyFrontType = su.polyFrontType;
        d.polyBackType  = su.polyBackType;
        d.polyOffsetFrontEn = su.polyOffFrontEn != 0u;
        d.polyOffsetBackEn  = su.polyOffBackEn != 0u;
        d.polyOffsetParaEn  = su.polyOffParaEn != 0u;
        d.msaaEnable  = su.msaaEnable != 0u;
        d.vtxWindowOffsetEn = su.vtxWindowOffset != 0u;

        d.provokingVtxLast  = su.provokingVtxLast != 0u;
        d.perspCorrDis      = su.perspCorrDis != 0u;
        d.multiPrimIbEna    = su.multiPrimIbEna != 0u;
        d.quadOrderEnable   = su.quadOrderEnable != 0u;
        d.scOneQuadPerClock = su.scOneQuadPerClock != 0u;

        d.polyOffsetRequested = su.polyOffFrontEn != 0u || su.polyOffBackEn != 0u ||
                                su.polyOffParaEn != 0u;
    }

    if (!(in.registersPresent & kGuestRegPaClipCntl)) {
        refuseMask |= kRefuseNoPaClipCntl;
        CountMissingRegister("PA_CL_CLIP_CNTL", "2204");
    } else {
        ClipCntl cl;
        std::memcpy(&cl, &in.paClipCntl, sizeof(cl));
        d.clPresent   = true;
        d.ucpEnaMask  = (cl.ucpEna0 ? 1u : 0u) | (cl.ucpEna1 ? 2u : 0u) |
                        (cl.ucpEna2 ? 4u : 0u) | (cl.ucpEna3 ? 8u : 0u) |
                        (cl.ucpEna4 ? 16u : 0u) | (cl.ucpEna5 ? 32u : 0u);
        d.psUcpMode   = cl.psUcpMode;
        d.clipDisable = cl.clipDisable != 0u;
        d.ucpCullOnly = cl.ucpCullOnly != 0u;
    }

    if (!(in.registersPresent & kGuestRegPaClVteCntl)) {
        refuseMask |= kRefuseNoPaClVteCntl;
        CountMissingRegister("PA_CL_VTE_CNTL", "2206");
    } else {
        ClVteCntl vte;
        std::memcpy(&vte, &in.paClVteCntl, sizeof(vte));
        d.vtePresent   = true;
        d.vportXScaleEn  = vte.vportXScaleEn  != 0u;
        d.vportXOffsetEn = vte.vportXOffsetEn != 0u;
        d.vportYScaleEn  = vte.vportYScaleEn  != 0u;
        d.vportYOffsetEn = vte.vportYOffsetEn != 0u;
        d.vportZScaleEn  = vte.vportZScaleEn  != 0u;
        d.vportZOffsetEn = vte.vportZOffsetEn != 0u;
        d.vtxXyFmt = static_cast<uint8_t>(vte.vtxXyFmt);
        d.vtxZFmt  = static_cast<uint8_t>(vte.vtxZFmt);
        d.vtxW0Fmt = static_cast<uint8_t>(vte.vtxW0Fmt);

        d.vportTransformApplied = d.vportXScaleEn || d.vportXOffsetEn ||
                                  d.vportYScaleEn || d.vportYOffsetEn ||
                                  d.vportZScaleEn || d.vportZOffsetEn;
    }

    if (d.vportTransformApplied &&
        (in.viewportWidth == 0u || in.viewportHeight == 0u)) {
        refuseMask |= kRefuseViewportExtentsUnmeasured;
        static std::atomic<uint32_t> s_vport{0};
        const uint32_t n = s_vport.fetch_add(1) + 1;
        if (n <= 4 || (n % 200) == 0)
            MCLA_LOG_WARN("PC-VPORT-UNRESOLVED #{} PA_CL_VTE_CNTL says a viewport "
                          "transform IS applied but no extents were captured; "
                          "PSO refused rather than an identity viewport guessed",
                          n);
    }
    return d;
}

static std::atomic<uint32_t> s_rectangleDrawsOffered{0};

uint32_t RectangleDrawsOffered() {
    return s_rectangleDrawsOffered.load(std::memory_order_relaxed);
}

PipelineState DerivePipelineState(const PipelineStateInputs& in, uint32_t& refuseMask,
                                  DecodedXenosRenderState* decodedOut) {
    if (decodedOut) *decodedOut = DecodedXenosRenderState{};

    static std::atomic<uint32_t> s_layoutChecked{0};
    if (s_layoutChecked.fetch_add(1) == 0) {
        if (!VerifyXenosRenderStateLayouts()) {
            MCLA_LOG_ERROR("PC-REG-LAYOUT-BAD: a PA_SU_SC_MODE_CNTL / "
                           "PA_CL_CLIP_CNTL / PA_CL_VTE_CNTL overlay decodes the "
                           "MEASURED guest value incorrectly. Every shift below is "
                           "wrong somewhere; fix against registers.h:456-489 / "
                           ":534-563 / :566-584 and register_table.inc:540-542. "
                           "Geometry will render wrong with no error until this "
                           "is fixed.");
            refuseMask = kRefuseStateNotDerived;
            return PipelineState{};
        }
    }

    PipelineState s = {};
    refuseMask = kRefuseNone;
    s.sampleCount = 1;
    ApplyBaselineD3D12State(s);

    for (uint32_t i = 0; i < kMaxRenderTargets; ++i)
        s.targetFormats[i] = in.colorFormats[i];
    s.depthStencilFormat = in.depthStencilFormat;

    s.blendState = in.paClipCntl;
    s.rasterState = in.paSuScModeCntl;
    s.depthStencilState = in.paClVteCntl;

    switch (in.primType) {
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x0D:
            s.topology = kTopoTriangle; break;
        case 0x02:
        case 0x03:
            s.topology = kTopoLine; break;
        case 0x01:
            s.topology = kTopoPoint; break;
        case 0x08:

            s.topology = kTopoTriangle;
            s.geometryStage = kGeomStageRectangleList;
            {

                const uint32_t n = ++s_rectangleDrawsOffered;
                if (n <= 8 || (n % 200) == 0)
                    MCLA_LOG_INFO("PC-RECT-OFFERED #{} rectangle-list draw keyed with "
                                  "the expansion geometry stage (vs/ps unchanged)",
                                  n);
            }
            break;

        default: {
            s.topology = kTopoTriangle;
            refuseMask |= kRefuseTopologyUnknown;

            static std::atomic<uint32_t> s_primRefusals[kCountedPrimTypes] = {};
            const uint32_t slot = in.primType < kCountedPrimTypes ? in.primType
                                                                  : kCountedPrimTypes;
            const uint32_t n = s_primRefusals[slot].fetch_add(1) + 1;
            if (n <= 4 || (n % 200) == 0)
                MCLA_LOG_WARN("PC-PRIM-REFUSED #{} xenos primType=0x{:02X} ({}) has no "
                              "D3D12 primitive type; PSO refused, not substituted",
                              n, in.primType, XenosPrimTypeName(in.primType));
            break;
        }
    }

    s.sampleCount = 1;
    s.viewportYFlipped = in.viewportYFlipped;
    ApplyBaselineD3D12State(s);

    D3D12_RASTERIZER_DESC& r = s.d3d12.raster;
    D3D12_DEPTH_STENCIL_DESC& d = s.d3d12.depthStencil;

    if (!in.haveRegisters) {

        refuseMask |= kRefuseStateNotDerived;
        return s;
    }

    uint32_t regRefusals = kRefuseNone;
    const DecodedXenosRenderState xr = DecodeGuestRenderState(in, regRefusals);
    if (decodedOut) *decodedOut = xr;
    refuseMask |= regRefusals;

    if (in.is2DQuad) {
        r.CullMode = D3D12_CULL_MODE_NONE;
    }
    else if (!xr.suPresent) {

    }
    else if (xr.cullFront && xr.cullBack) {
        r.CullMode = D3D12_CULL_MODE_NONE;
        static std::atomic<uint32_t> s_cullBoth{0};
        const uint32_t n = s_cullBoth.fetch_add(1) + 1;
        if (n <= 4 || (n % 200) == 0)
            MCLA_LOG_WARN("PC-CULL-BOTH #{} no D3D12 equivalent, using NONE", n);
    }
    else if (xr.cullBack)             r.CullMode = D3D12_CULL_MODE_BACK;
    else if (xr.cullFront)            r.CullMode = D3D12_CULL_MODE_FRONT;
    else                            r.CullMode = D3D12_CULL_MODE_NONE;

    static const bool s_forceCullNone = [] {
        const char* e = std::getenv("MCLA_TEMP_FORCE_CULL_NONE");
        return e && e[0] == '1';
    }();
    if (s_forceCullNone) r.CullMode = D3D12_CULL_MODE_NONE;

    if (xr.suPresent) r.FrontCounterClockwise = xr.frontIsCw ? FALSE : TRUE;

    if (in.viewportYFlipped) r.FrontCounterClockwise = r.FrontCounterClockwise ? FALSE : TRUE;

    if (xr.suPresent) {
        if (xr.polyMode == 0) {
            r.FillMode = D3D12_FILL_MODE_SOLID;
        } else if (xr.polyMode == 1) {
            uint32_t polygonType = 2;
            if (!xr.cullFront) polygonType = std::min(polygonType, xr.polyFrontType);
            if (!xr.cullBack)  polygonType = std::min(polygonType, xr.polyBackType);
            if (polygonType == 2) {
                r.FillMode = D3D12_FILL_MODE_SOLID;
            } else {

                refuseMask |= kRefuseUnsupportedPolyMode;
                r.FillMode = D3D12_FILL_MODE_SOLID;
            }
        } else {
            refuseMask |= kRefuseUnsupportedPolyMode;
        }
    }

    if (xr.suPresent && xr.polyOffsetRequested) {

        const bool polygonal = (s.topology == kTopoTriangle);
        bool useFront = false;
        if (polygonal) {
            useFront = xr.polyOffsetFrontEn && !xr.cullFront;
        } else {

            useFront = xr.polyOffsetParaEn;
        }

        const bool useBack = polygonal && !useFront && xr.polyOffsetBackEn &&
                             !xr.cullBack;
        const uint32_t neededReg =
            useFront ? kGuestRegPolyOffsetFront
                     : (useBack ? kGuestRegPolyOffsetBack : 0u);
        const bool magnitudesPresent = neededReg != 0u &&
                                       (in.registersPresent & neededReg) != 0u;
        if (!magnitudesPresent) {

            if (neededReg == 0u) {
                static std::atomic<uint32_t> s_polyOffInert{0};
                const uint32_t n = s_polyOffInert.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0)
                    MCLA_LOG_WARN("PC-POLYOFF #{} PA_SU_SC_MODE_CNTL bits 11-13 request a "
                                  "bias but draw_util.cc:93-121 selects no magnitude for a "
                                  "{} primitive (front={} back={} cullFront={} cullBack={} "
                                  "para={}); the Xenos hardware likewise applies none",
                                  n, polygonal ? "polygonal" : "non-polygonal",
                                  xr.polyOffsetFrontEn ? 1 : 0,
                                  xr.polyOffsetBackEn ? 1 : 0, xr.cullFront ? 1 : 0,
                                  xr.cullBack ? 1 : 0, xr.polyOffsetParaEn ? 1 : 0);
            } else {
                refuseMask |= useFront ? kRefuseNoPolyOffsetFront
                                       : kRefuseNoPolyOffsetBack;
                CountMissingRegister(useFront ? "PA_SU_POLY_OFFSET_FRONT_SCALE+OFFSET"
                                               : "PA_SU_POLY_OFFSET_BACK_SCALE+OFFSET",
                                     useFront ? "2380-2381" : "2382-2383");
            }
        } else if (!(in.registersPresent & kGuestRegDepthInfo)) {

            refuseMask |= kRefuseNoDepthInfo;
            CountMissingRegister("RB_DEPTH_INFO", "2002");
        } else {
            const float scale = useFront ? in.polyOffsetFrontScale
                                         : in.polyOffsetBackScale;
            const float offset = useFront ? in.polyOffsetFrontOffset
                                          : in.polyOffsetBackOffset;

            static const bool s_noStdZBiasFix = []() {
                const char* e = std::getenv("MCLA_NO_STDZ_SHADOW_FIX");
                const char* bias = std::getenv("MCLA_P0_LEGACY_DEPTH_BIAS");
                return (e && e[0] == '1') || (bias && bias[0] == '1');
            }();
            static const bool s_alternateDepthBias = [] {
                const char* e = std::getenv("MCLA_P0_ALTERNATE_DEPTH_BIAS");
                return e && e[0] == '1';
            }();
            bool legacyBias = s_noStdZBiasFix;
            if (s_alternateDepthBias) {
                using Clock = std::chrono::steady_clock;
                static const auto start = Clock::now();
                static std::atomic<int64_t> lastWindow{-1};
                const int64_t window = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count() / 3;
                legacyBias = (window & 1) != 0;
                if (lastWindow.exchange(window, std::memory_order_relaxed) != window) {
                    MCLA_LOG_INFO("P0-BIAS-WINDOW id={} legacy={}", window, legacyBias);
                }
            }
            const bool mirrored = legacyBias ? native::DepthCompareMirrored() : in.depthMirrored;
            const float biasSign = mirrored ? -1.0f : 1.0f;
            r.DepthBias = biasSign * static_cast<float>(
                D3D10IntegerPolygonOffset(in.depthFormat == 1u, offset));
            r.SlopeScaledDepthBias = biasSign * scale * kPolygonOffsetScaleSubpixelUnit;
            r.DepthBiasClamp = 0.0f;
        }
    }

    if (xr.clPresent)
        r.DepthClipEnable = xr.clipDisable ? FALSE : TRUE;

    if (xr.suPresent && xr.msaaEnable) {
        static std::atomic<uint32_t> s_msaaEn{0};
        const uint32_t n = s_msaaEn.fetch_add(1) + 1;
        if (n <= 4 || (n % 200) == 0)
            MCLA_LOG_WARN("PC-MSAA-EN #{} PA_SU_SC_MODE_CNTL.msaa_enable=1 but the "
                          "sample COUNT is uncaptured -- keeping 1", n);
    }

    s.flags |= kStateFlagUnmeasuredDepth;
    if (in.requireMeasuredDepthState) refuseMask |= kRefuseRequiredDepthState;
    if (s.depthStencilFormat == 0) {

        d.DepthEnable = FALSE;
        d.StencilEnable = FALSE;
    } else {

        if (!(in.registersPresent & kGuestRegDepthControl) && (in.is2DQuad || in.samplesFontAtlas)) {

            d.DepthEnable = FALSE;
            d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            d.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            d.StencilEnable = FALSE;
        } else if (in.registersPresent & kGuestRegDepthControl) {
            const uint32_t dc = in.depthControl;
            const bool zEnable = (dc & (1u << 1)) != 0;
            const bool zWrite = (dc & (1u << 2)) != 0;
            const uint32_t zFunc = (dc >> 4) & 7u;
            d.DepthEnable = zEnable ? TRUE : FALSE;
            d.DepthWriteMask = zWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            d.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(D3D12_COMPARISON_FUNC_NEVER + zFunc);

            const bool stencilEn = (dc & (1u << 0)) != 0;
            d.StencilEnable = stencilEn ? TRUE : FALSE;
            if (stencilEn) {

                d.StencilReadMask = static_cast<UINT8>((in.stencilRefMask >> 8) & 0xFFu);
                d.StencilWriteMask = static_cast<UINT8>((in.stencilRefMask >> 16) & 0xFFu);
                auto op = [](uint32_t v) { return static_cast<D3D12_STENCIL_OP>(D3D12_STENCIL_OP_KEEP + (v & 7u)); };
                auto fn = [](uint32_t v) { return static_cast<D3D12_COMPARISON_FUNC>(D3D12_COMPARISON_FUNC_NEVER + (v & 7u)); };
                d.FrontFace.StencilFunc = fn(dc >> 8);
                d.FrontFace.StencilFailOp = op(dc >> 11);
                d.FrontFace.StencilPassOp = op(dc >> 14);
                d.FrontFace.StencilDepthFailOp = op(dc >> 17);
                if (dc & (1u << 7)) {
                    d.BackFace.StencilFunc = fn(dc >> 20);
                    d.BackFace.StencilFailOp = op(dc >> 23);
                    d.BackFace.StencilPassOp = op(dc >> 26);
                    d.BackFace.StencilDepthFailOp = op(dc >> 29);
                } else {
                    d.BackFace = d.FrontFace;
                }
            }
        } else {

            d.DepthEnable = TRUE;
            d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            d.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            d.StencilEnable = FALSE;
        }
    }

    {
        static constexpr uint32_t kColorFactorMap[32] = {
            0, 1, 0, 0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 10, 11, 12,

        };
        static constexpr uint32_t kAlphaFactorMap[32] = {
            0, 1, 0, 0, 4, 5, 4, 5, 8, 9, 8, 9, 10, 11, 10, 11, 12,

        };

        static constexpr D3D12_BLEND kD3DBlendMap[13] = {
            D3D12_BLEND_ZERO, D3D12_BLEND_ONE,
            D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR,
            D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA,
            D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_DEST_COLOR,
            D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA,
            D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR,
            D3D12_BLEND_SRC_ALPHA_SAT};
        static constexpr D3D12_BLEND_OP kD3DBlendOpMap[8] = {
            D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT,
            D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX,
            D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_ADD,
            D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_ADD};
        const auto decodeGuestRtBlend = [&](uint32_t rt, uint32_t ctl, uint32_t writeMask,
                                              D3D12_RENDER_TARGET_BLEND_DESC& dst) {
            const uint32_t cSrc = ctl & 0x1Fu;
            const uint32_t cOp = (ctl >> 5) & 0x7u;
            const uint32_t cDst = (ctl >> 8) & 0x1Fu;
            const uint32_t aSrc = (ctl >> 16) & 0x1Fu;
            const uint32_t aOp = (ctl >> 21) & 0x7u;
            const uint32_t aDst = (ctl >> 24) & 0x1Fu;
            const uint32_t fCSrc = kColorFactorMap[cSrc];
            const uint32_t fCDst = kColorFactorMap[cDst];
            const uint32_t fASrc = kAlphaFactorMap[aSrc];
            const uint32_t fADst = kAlphaFactorMap[aDst];

            static const bool s_noMinMaxConstOk = [] {
                const char* e = std::getenv("MCLA_NO_MINMAX_CONST_OK");
                return e && e[0] == '1';
            }();
            if (((s_noMinMaxConstOk || (cOp != 2u && cOp != 3u)) &&
                 (fCSrc == 10u || fCSrc == 11u || fCDst == 10u || fCDst == 11u)) ||
                ((s_noMinMaxConstOk || (aOp != 2u && aOp != 3u)) &&
                 (fASrc == 10u || fASrc == 11u || fADst == 10u || fADst == 11u))) {
                refuseMask |= kRefuseBlendConstantFactor;
                static std::atomic<uint32_t> s_blendConst{0};
                const uint32_t n = s_blendConst.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0) {
                    MCLA_LOG_WARN("PC-BLEND-CONSTANT #{} rt={} blendControl={:08X} "
                                  "(a constant factor needs OMSetBlendFactor, "
                                  "which no path sets) -- refused, not defaulted",
                                  n, rt, ctl);
                }
                return;
            }
            dst.SrcBlend = kD3DBlendMap[fCSrc];
            dst.DestBlend = kD3DBlendMap[fCDst];
            dst.BlendOp = kD3DBlendOpMap[cOp];
            dst.SrcBlendAlpha = kD3DBlendMap[fASrc];
            dst.DestBlendAlpha = kD3DBlendMap[fADst];
            dst.BlendOpAlpha = kD3DBlendOpMap[aOp];
            dst.RenderTargetWriteMask = static_cast<UINT8>(writeMask);

            const bool isIdentity =
                (fCSrc == 1u && fCDst == 0u && cOp == 0u && fASrc == 1u &&
                 fADst == 0u && aOp == 0u) ||
                (fCSrc == 0u && fCDst == 0u && cOp == 0u && fASrc == 0u &&
                 fADst == 0u && aOp == 0u);
            dst.BlendEnable = isIdentity ? FALSE : TRUE;

            static std::atomic<uint32_t> s_blendDerived{0};
            const uint32_t n = s_blendDerived.fetch_add(1) + 1;
            if (n <= 4 || (n % 20000) == 0) {
                MCLA_LOG_WARN("PC-BLEND-DERIVED #{} rt={} blendControl={:08X} "
                              "mask={:01X} src={} dst={} op={} srcA={} "
                              "dstA={} opA={} enable={} -- measured guest "
                              "blend equation (F-904)",
                              n, rt, ctl, writeMask, fCSrc, fCDst, cOp, fASrc,
                              fADst, aOp, dst.BlendEnable ? 1 : 0);
            }
        };

        const uint32_t blendBits[4] = {
            kGuestRegBlendControl, kGuestRegBlendControl1,
            kGuestRegBlendControl2, kGuestRegBlendControl3};
        const uint32_t blendCtls[4] = {
            (in.blendControl[0] != 0u) ? in.blendControl[0] : in.blendControl0,
            in.blendControl[1], in.blendControl[2], in.blendControl[3]};
        const bool hasColorMask = (in.registersPresent & kGuestRegColorMask) != 0u;
        const bool blendPresent =
            (in.registersPresent &
             (kGuestRegBlendControl | kGuestRegBlendControl1 |
              kGuestRegBlendControl2 | kGuestRegBlendControl3)) != 0u;
        bool anyMrtBlendOrMask = blendPresent || hasColorMask;

        for (uint32_t rt = 0; rt < 4u; ++rt) {
            const uint32_t writeMask =
                hasColorMask ? ((in.blendColorMask >> (rt * 4u)) & 0xFu) : 0xFu;
            if ((in.registersPresent & blendBits[rt]) != 0u) {
                decodeGuestRtBlend(rt, blendCtls[rt], writeMask, s.d3d12.blend.RenderTarget[rt]);
                anyMrtBlendOrMask = true;
            } else if (hasColorMask) {
                s.d3d12.blend.RenderTarget[rt].RenderTargetWriteMask = static_cast<UINT8>(writeMask);
            }
        }
        if (anyMrtBlendOrMask) {
            s.d3d12.blend.IndependentBlendEnable = TRUE;
        }

        if (blendPresent) {
        } else {

            s.flags |= kStateFlagUnmeasuredBlend;

            if (hasColorMask) {
                static std::atomic<uint32_t> s_colorMaskApplied{0};
                const uint32_t cm = s_colorMaskApplied.fetch_add(1) + 1;
                if (cm <= 8 || (cm % 500) == 0)
                    MCLA_LOG_INFO("PC-COLORMASK-APPLIED #{} mask={:04X} depthOnlyPso={}", cm, in.blendColorMask & 0xFFFFu,
                                  (in.blendColorMask & 0xFFFFu) == 0u ? 1 : 0);
            }
            {

                static std::atomic<uint32_t> s_blendBaseline{0};
                const uint32_t n = s_blendBaseline.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0)
                    MCLA_LOG_WARN("PC-BLEND-BASELINE #{} blend state is the declared "
                                  "blend-off baseline (kStateFlagUnmeasuredBlend); no "
                                  "Xenos blend register was presented for this draw",
                                  n);
            }
        }

        {
            static const int s_blendUi = [] {
                const char* e = std::getenv("MCLA_BLEND_TEXT");
                return (e && e[0] == '0') ? 0 : (e && e[0] == '1') ? 1 : 2;
            }();

            const bool guestBlendKnown = (in.registersPresent & kGuestRegBlendControl) != 0;
            if (s_blendUi >= 1 && (s_blendUi == 1 || !guestBlendKnown) &&
                (in.samplesFontAtlas || in.is2DQuad)) {
                D3D12_RENDER_TARGET_BLEND_DESC& tb0 =
                    s.d3d12.blend.RenderTarget[0];
                const UINT8 keepMask = tb0.RenderTargetWriteMask;
                tb0.BlendEnable = TRUE;
                tb0.SrcBlend = D3D12_BLEND_SRC_ALPHA;
                tb0.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                tb0.BlendOp = D3D12_BLEND_OP_ADD;
                tb0.SrcBlendAlpha = D3D12_BLEND_ONE;
                tb0.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                tb0.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                tb0.RenderTargetWriteMask = (s_blendUi == 2 && (in.registersPresent & kGuestRegColorMask)) ? keepMask : D3D12_COLOR_WRITE_ENABLE_ALL;
                s.d3d12.blend.IndependentBlendEnable = TRUE;
                static std::atomic<uint32_t> s_blendUiApplied{0};
                const uint32_t bn = s_blendUiApplied.fetch_add(1) + 1;
                if (bn <= 4 || (bn % 200) == 0) {
                    MCLA_LOG_WARN("BLEND-UI-ON #{} slot0 <- "
                                  "SRC_ALPHA/INV_SRC_ALPHA (font atlas / 2D quad "
                                  "draw; alpha blend enabled)",
                                  bn);
                }
            }
        }
    }

    if (s.sampleCount > 1u && in.alphaToMaskEnable) {
        s.d3d12.blend.AlphaToCoverageEnable = TRUE;
    }

    static const bool s_noMinMaxPremul = [] {
        const char* e = std::getenv("MCLA_NO_MINMAX_PREMUL");
        return e && e[0] == '1';
    }();
    static const bool s_noMinPremul = [] {
        const char* e = std::getenv("MCLA_NO_MIN_PREMUL");
        return e && e[0] == '1';
    }();
    for (uint32_t rt = 0; rt < 4u; ++rt) {
        D3D12_RENDER_TARGET_BLEND_DESC& fb = s.d3d12.blend.RenderTarget[rt];
        const uint8_t rtBit = static_cast<uint8_t>(1u << rt);
        if (fb.BlendEnable && (fb.BlendOp == D3D12_BLEND_OP_MIN || fb.BlendOp == D3D12_BLEND_OP_MAX)) {
            if (!s_noMinMaxPremul && decodedOut && fb.SrcBlend == D3D12_BLEND_SRC_ALPHA && fb.DestBlend == D3D12_BLEND_ONE) {
                if (fb.BlendOp == D3D12_BLEND_OP_MAX) {
                    decodedOut->minMaxPremulRgbMask |= rtBit;
                } else if (fb.BlendOp == D3D12_BLEND_OP_MIN && !s_noMinPremul) {
                    decodedOut->minPremulRgbMask |= rtBit;
                }
            }
            fb.SrcBlend = D3D12_BLEND_ONE;
            fb.DestBlend = D3D12_BLEND_ONE;
        }
        if (fb.BlendEnable && (fb.BlendOpAlpha == D3D12_BLEND_OP_MIN || fb.BlendOpAlpha == D3D12_BLEND_OP_MAX)) {
            if (!s_noMinMaxPremul && decodedOut && fb.SrcBlendAlpha == D3D12_BLEND_SRC_ALPHA && fb.DestBlendAlpha == D3D12_BLEND_ONE) {
                if (fb.BlendOpAlpha == D3D12_BLEND_OP_MAX) {
                    decodedOut->minMaxPremulAlphaMask |= rtBit;
                } else if (fb.BlendOpAlpha == D3D12_BLEND_OP_MIN && !s_noMinPremul) {
                    decodedOut->minPremulAlphaMask |= rtBit;
                }
            }
            fb.SrcBlendAlpha = D3D12_BLEND_ONE;
            fb.DestBlendAlpha = D3D12_BLEND_ONE;
        }
    }

    s.derivation = kStateDerivedGuest;
    return s;
}

bool BuildGrcFvfInputLayout(const native::GrcFvfDeclaration& decl,
                            std::vector<D3D12_INPUT_ELEMENT_DESC>& out,
                            uint64_t* outDeclHash) {
    out.clear();
    if (outDeclHash) *outDeclHash = 0;
    if (!decl.valid || decl.unknownChannel) return false;

    if (decl.sizeMismatch) return false;

    native::GrcFvfLayoutEntry entries[native::kGrcFvfChannelCount];
    uint32_t count = 0;
    if (!native::BuildGrcFvfLayout(decl, entries, count)) return false;

    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        D3D12_INPUT_ELEMENT_DESC e = {};

        e.AlignedByteOffset = entries[i].byteOffset;
        e.Format = static_cast<DXGI_FORMAT>(entries[i].dxgiFormat);
        e.InputSlot = 0;
        e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        e.InstanceDataStepRate = 0;

        e.SemanticName = VertexUsageSemanticName(entries[i].usage);
        e.SemanticIndex = entries[i].usageIndex;
        out.push_back(e);
    }
    if (outDeclHash) *outDeclHash = native::HashGrcFvfDeclaration(decl);
    return !out.empty();
}

uint64_t HashInputLayout(const std::vector<D3D12_INPUT_ELEMENT_DESC>& layout) {
    uint64_t h = 0xcbf29ce484222325ULL;
    auto mix = [&h](const void* data, size_t size) {
        h = HashBytes(data, size, h);
    };
    for (const auto& e : layout) {
        const uint32_t fields[5] = {e.SemanticIndex, static_cast<uint32_t>(e.Format),
                                   e.AlignedByteOffset, e.InputSlot,
                                   static_cast<uint32_t>(e.InputSlotClass)};
        mix(fields, sizeof(fields));
        const uint32_t step = e.InstanceDataStepRate;
        mix(&step, sizeof(step));
        if (e.SemanticName) {
            const uint32_t len = static_cast<uint32_t>(std::strlen(e.SemanticName));
            mix(&len, sizeof(len));
            h = HashBytes(e.SemanticName, len, h);
        }
    }
    const uint32_t n = static_cast<uint32_t>(layout.size());
    mix(&n, sizeof(n));
    return h;
}

ConstantBankPack PackXenosConstantBank(const uint8_t* guestBeBytes, size_t guestBytes,
                                       uint8_t* dstBank, size_t dstBytes) {
    ConstantBankPack r = {};
    if (!dstBank || dstBytes < 16) return r;

    std::memset(dstBank, 0, dstBytes);

    const size_t usable = std::min(guestBytes, dstBytes);
    r.guestBytes = static_cast<uint32_t>(std::min(guestBytes, dstBytes));
    r.truncated = guestBytes > dstBytes;

    for (size_t off = 0; off + 16 <= usable; off += 16) {
        float f[4];
        for (uint32_t c = 0; c < 4; ++c) {

            const uint8_t* p = guestBeBytes + off + c * 4;
            const uint32_t be = (static_cast<uint32_t>(p[0]) << 24) |
                                (static_cast<uint32_t>(p[1]) << 16) |
                                (static_cast<uint32_t>(p[2]) << 8) |
                                 static_cast<uint32_t>(p[3]);
            uint32_t le;
            std::memcpy(&le, &be, sizeof(le));
            std::memcpy(&f[c], &le, sizeof(f[c]));
        }
        std::memcpy(dstBank + off, f, 16);
        ++r.registersPacked;
    }
    const size_t covered = static_cast<size_t>(r.registersPacked) * 16;
    r.zeroFilledBytes = static_cast<uint32_t>(dstBytes - covered);
    r.ok = true;
    return r;
}

ConstantBankBinding ResolveConstantBankBinding(const DxcRuntime::CbvBinding& cbv) {
    ConstantBankBinding b = {};
    b.shaderRegister = cbv.register_;
    b.space = cbv.space_;
    b.requiredBytes = cbv.byteSize;

    if (cbv.space_ == 0 && cbv.register_ == kShaderConstantRootRegister) {
        b.rootParameter = kShaderConstantRootSlot;
        b.valid = 1;
    }
    return b;
}

constexpr uint32_t kPsoCacheFileVersion = 1;
constexpr uint32_t kPsoTranslatorCacheVersion = 1;
constexpr uint32_t kPsoDxcCacheVersion = 1;
constexpr uint32_t kPsoCacheHeaderBytes = 12;
constexpr uint32_t kPsoRecordHeaderBytes = 16;
constexpr uint32_t kPsoCacheMaxRecords = 65536;
constexpr uint32_t kPsoCacheMaxRecordBytes = 16 * 1024 * 1024;
constexpr uint64_t kPsoCacheMaxFileBytes = 512ull * 1024 * 1024;
constexpr uint32_t kPsoCacheMaxInputElements = 64;
constexpr uint32_t kPsoCacheMaxSemanticBytes = 128;
constexpr uint32_t kPsoCacheMaxBlobBytes = 8 * 1024 * 1024;
constexpr uint32_t kPsoCacheMaxResources = 256;
constexpr uint32_t kPsoCacheMaxBindings = 64;

struct PsoCacheCounters {
    std::atomic<uint64_t> persistAttempts{0};
    std::atomic<uint64_t> persistSaved{0};
    std::atomic<uint64_t> persistFailed{0};
    std::atomic<uint64_t> persistSkippedDedup{0};
    std::atomic<uint64_t> prewarmExamined{0};
    std::atomic<uint64_t> prewarmCreated{0};
    std::atomic<uint64_t> prewarmFailed{0};
    std::atomic<uint64_t> prewarmStale{0};
    std::atomic<uint64_t> prewarmCorrupt{0};
    std::atomic<uint64_t> prewarmHits{0};
};
PsoCacheCounters g_psoCacheCounters;

bool ShouldLogPsoCensus(uint64_t n) {
    return n <= 4 || (n % 200) == 0;
}

static std::filesystem::path PsoExecutableDirectory() {
    std::vector<char> exe(32768, '\0');
    const DWORD n = GetModuleFileNameA(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (n > 0 && n < exe.size()) {
        const std::filesystem::path dir =
            std::filesystem::path(std::string(exe.data(), n)).parent_path();
        if (!dir.empty()) return dir;
    }
    return {};
}

std::string ResolvePsoCachePath() {
    if (const char* env = std::getenv("MCLA_PSO_CACHE"); env && *env)
        return env;
    const std::filesystem::path dir = PsoExecutableDirectory();
    if (!dir.empty()) return (dir / "pso_cache.bin").string();
    return "pso_cache.bin";
}

std::string ResolvePsoSeedPath() {
    if (const char* env = std::getenv("MCLA_PSO_SEED"); env && *env)
        return env;
    const std::filesystem::path dir = PsoExecutableDirectory();
    if (!dir.empty()) return (dir / "pso_title_seed.bin").string();
    return "pso_title_seed.bin";
}

std::string ResolveVinylPsoPackPath() {
    const char* env = std::getenv("MCLA_VINYL_PSO_PACK");
    if (env != nullptr) {
        if (env[0] == '\0' || (env[0] == '0' && env[1] == '\0')) return {};
        return env;
    }
    const std::filesystem::path dir = PsoExecutableDirectory();
    if (dir.empty()) return {};
    std::error_code ec;
    const std::filesystem::path candidate = dir / "pso_vinyl_pack.bin";
    if (!std::filesystem::exists(candidate, ec) || ec) return {};
    return candidate.string();
}

static std::string ResolveDxilCachePath(uint64_t h, const char* profile) {
    if (const char* env = std::getenv("MCLA_DXIL_CACHE"); env && *env)
        return (std::filesystem::path(env) / fmt::format("{:016X}_{}.dxil", h, profile)).string();
    const std::filesystem::path dir = PsoExecutableDirectory();
    if (!dir.empty() && std::filesystem::exists(dir / "dxil_cache"))
        return (dir / "dxil_cache" / fmt::format("{:016X}_{}.dxil", h, profile)).string();
    if (std::filesystem::exists("build/dxil_cache"))
        return (std::filesystem::path("build/dxil_cache") / fmt::format("{:016X}_{}.dxil", h, profile)).string();
    if (!dir.empty())
        return (dir / "dxil_cache" / fmt::format("{:016X}_{}.dxil", h, profile)).string();
    return fmt::format("dxil_cache/{:016X}_{}.dxil", h, profile);
}

static std::filesystem::path NormalizePsoCachePath(const std::string& path) {
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(std::filesystem::path(path), ec);
    if (ec) absolute = std::filesystem::path(path);
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(absolute, ec);
    if (!ec) absolute = canonical;
    return absolute.lexically_normal();
}

static bool SamePsoCachePath(const std::string& lhs, const std::string& rhs) {
    std::error_code ec;
    if (std::filesystem::equivalent(std::filesystem::path(lhs), std::filesystem::path(rhs), ec) && !ec)
        return true;
    auto fold = [](std::filesystem::path path) {
        std::string value = NormalizePsoCachePath(path.string()).string();
        for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return value;
    };
    return fold(lhs) == fold(rhs);
}

bool HashSerializedRootSignature(uint64_t& hash) {
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = kShaderTextureSlotCount;
    srvRange.BaseShaderRegister = 0;
    srvRange.RegisterSpace = 0;
    srvRange.OffsetInDescriptorsFromTableStart = 0;

    const char* samplerEnv = std::getenv("MCLA_TEMP_GUEST_SAMPLER");
    const bool guestSamplers = !(samplerEnv && samplerEnv[0] == '0');
    D3D12_DESCRIPTOR_RANGE samplerRange = {};
    samplerRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samplerRange.NumDescriptors = guestSamplers ? kShaderSamplerCount : 1u;
    samplerRange.BaseShaderRegister = 0;
    samplerRange.RegisterSpace = 0;
    samplerRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER rootParams[5] = {};
    rootParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParams[0].DescriptorTable.NumDescriptorRanges = 1;
    rootParams[0].DescriptorTable.pDescriptorRanges = &srvRange;
    rootParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParams[1].DescriptorTable.NumDescriptorRanges = 1;
    rootParams[1].DescriptorTable.pDescriptorRanges = &samplerRange;
    rootParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rootParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParams[2].Descriptor.ShaderRegister = 0;
    rootParams[2].Descriptor.RegisterSpace = 0;
    rootParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    rootParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParams[3].Descriptor.ShaderRegister = 0;
    rootParams[3].Descriptor.RegisterSpace = 0;
    rootParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rootParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rootParams[4].Descriptor.ShaderRegister = 0;
    rootParams[4].Descriptor.RegisterSpace = 1;
    rootParams[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 5;
    desc.pParameters = rootParams;
    desc.NumStaticSamplers = 0;
    desc.pStaticSamplers = nullptr;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    Microsoft::WRL::ComPtr<ID3DBlob> blob, errorBlob;
    const HRESULT hr = D3D12SerializeRootSignature(
        &desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &errorBlob);
    if (FAILED(hr) || !blob || blob->GetBufferSize() == 0) return false;
    hash = HashBytes(blob->GetBufferPointer(), blob->GetBufferSize(), 0);
    return true;
}

struct PsoDescription {
    PipelineKey key = {};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    std::vector<uint8_t> vsDxil, psDxil, dsDxil, hsDxil, gsDxil;
    std::vector<std::string> semantics;
    std::vector<D3D12_INPUT_ELEMENT_DESC> inputLayout;
    std::vector<DxcRuntime::ResourceBinding> vsResources, psResources;
    std::vector<ConstantBankBinding> cbvBindings;
    uint64_t rootSignatureHash = 0;
    uint32_t translatorVersion = 0;
    uint32_t dxcVersion = 0;
};

struct PsoWriter {
    std::vector<uint8_t> bytes;
    void U8(uint8_t v) { bytes.push_back(v); }
    void U32(uint32_t v) {
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<uint8_t>(v >> (i * 8)));
    }
    void U64(uint64_t v) {
        for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<uint8_t>(v >> (i * 8)));
    }
    void F32(float v) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        U32(bits);
    }
    void Bytes(const std::vector<uint8_t>& value) {
        if (value.size() > kPsoCacheMaxBlobBytes) return;
        U32(static_cast<uint32_t>(value.size()));
        bytes.insert(bytes.end(), value.begin(), value.end());
    }
    void String(std::string_view value) {
        if (value.size() > kPsoCacheMaxSemanticBytes) return;
        U32(static_cast<uint32_t>(value.size()));
        bytes.insert(bytes.end(), value.begin(), value.end());
    }
};

struct PsoReader {
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    size_t offset = 0;
    bool ok = true;
    bool Need(size_t count) {
        if (!ok || count > size - offset) { ok = false; return false; }
        return true;
    }
    bool U8(uint8_t& value) {
        if (!Need(1)) return false;
        value = bytes[offset++];
        return true;
    }
    bool U32(uint32_t& value) {
        if (!Need(4)) return false;
        value = 0;
        for (unsigned i = 0; i < 4; ++i) value |= static_cast<uint32_t>(bytes[offset++]) << (i * 8);
        return true;
    }
    bool U64(uint64_t& value) {
        if (!Need(8)) return false;
        value = 0;
        for (unsigned i = 0; i < 8; ++i) value |= static_cast<uint64_t>(bytes[offset++]) << (i * 8);
        return true;
    }
    template <typename T>
    bool E(T& value) {
        uint32_t raw = 0;
        if (!U32(raw)) return false;
        value = static_cast<T>(raw);
        return true;
    }
    bool F32(float& value) {
        uint32_t bits = 0;
        if (!U32(bits)) return false;
        std::memcpy(&value, &bits, sizeof(value));
        return true;
    }
    bool Bytes(std::vector<uint8_t>& value) {
        uint32_t count = 0;
        if (!U32(count) || count > kPsoCacheMaxBlobBytes || !Need(count)) return false;
        value.assign(bytes + offset, bytes + offset + count);
        offset += count;
        return true;
    }
    bool String(std::string& value) {
        uint32_t count = 0;
        if (!U32(count) || count > kPsoCacheMaxSemanticBytes || !Need(count)) return false;
        value.assign(reinterpret_cast<const char*>(bytes + offset), count);
        offset += count;
        return true;
    }
};

void PutResources(PsoWriter& writer,
                  const std::vector<DxcRuntime::ResourceBinding>& resources) {
    writer.U32(static_cast<uint32_t>(resources.size()));
    for (const auto& resource : resources) {
        writer.U32(resource.type);
        writer.U32(resource.register_);
        writer.U32(resource.space_);
        writer.U32(resource.byteSize);
        writer.U32(resource.firstVariableRegister);
    }
}

bool ReadResources(PsoReader& reader,
                   std::vector<DxcRuntime::ResourceBinding>& resources) {
    uint32_t count = 0;
    if (!reader.U32(count) || count > kPsoCacheMaxResources) return false;
    resources.clear();
    resources.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        DxcRuntime::ResourceBinding resource;
        if (!reader.U32(resource.type) || !reader.U32(resource.register_) ||
            !reader.U32(resource.space_) || !reader.U32(resource.byteSize) ||
            !reader.U32(resource.firstVariableRegister)) return false;
        resources.push_back(resource);
    }
    return true;
}

void PutD3D12State(PsoWriter& writer,
                   const D3D12_RASTERIZER_DESC& raster,
                   const D3D12_BLEND_DESC& blend,
                   const D3D12_DEPTH_STENCIL_DESC& depthStencil) {
    writer.U32(blend.AlphaToCoverageEnable);
    writer.U32(blend.IndependentBlendEnable);
    for (const auto& target : blend.RenderTarget) {
        writer.U32(target.BlendEnable);
        writer.U32(target.LogicOpEnable);
        writer.U32(target.SrcBlend);
        writer.U32(target.DestBlend);
        writer.U32(target.BlendOp);
        writer.U32(target.SrcBlendAlpha);
        writer.U32(target.DestBlendAlpha);
        writer.U32(target.BlendOpAlpha);
        writer.U32(target.LogicOp);
        writer.U32(target.RenderTargetWriteMask);
    }
    writer.U32(raster.FillMode);
    writer.U32(raster.CullMode);
    writer.U32(raster.FrontCounterClockwise);
    writer.U32(static_cast<uint32_t>(raster.DepthBias));
    writer.F32(raster.DepthBiasClamp);
    writer.F32(raster.SlopeScaledDepthBias);
    writer.U32(raster.DepthClipEnable);
    writer.U32(raster.MultisampleEnable);
    writer.U32(raster.AntialiasedLineEnable);
    writer.U32(raster.ForcedSampleCount);
    writer.U32(raster.ConservativeRaster);
    writer.U32(depthStencil.DepthEnable);
    writer.U32(depthStencil.DepthWriteMask);
    writer.U32(depthStencil.DepthFunc);
    writer.U32(depthStencil.StencilEnable);
    writer.U8(depthStencil.StencilReadMask);
    writer.U8(depthStencil.StencilWriteMask);
    for (const auto* face : {&depthStencil.FrontFace, &depthStencil.BackFace}) {
        writer.U32(face->StencilFailOp);
        writer.U32(face->StencilDepthFailOp);
        writer.U32(face->StencilPassOp);
        writer.U32(face->StencilFunc);
    }
}

bool ReadD3D12State(PsoReader& reader,
                    D3D12_RASTERIZER_DESC& raster,
                    D3D12_BLEND_DESC& blend,
                    D3D12_DEPTH_STENCIL_DESC& depthStencil) {
    if (!reader.E(blend.AlphaToCoverageEnable) ||
        !reader.E(blend.IndependentBlendEnable)) return false;
    for (auto& target : blend.RenderTarget) {
        static const bool s_noDeserFix = [] {
            const char* e = std::getenv("MCLA_NO_PSO_DESERIALIZATION_FIX");
            return e && e[0] == '1';
        }();
        uint32_t writeMask = 0;
        if (!reader.E(target.BlendEnable) || !reader.E(target.LogicOpEnable) ||
            !reader.E(target.SrcBlend) || !reader.E(target.DestBlend) ||
            !reader.E(target.BlendOp) || !reader.E(target.SrcBlendAlpha) ||
            !reader.E(target.DestBlendAlpha) || !reader.E(target.BlendOpAlpha) ||
            !reader.E(target.LogicOp)) return false;
        if (s_noDeserFix) {
            if (!reader.U8(target.RenderTargetWriteMask)) return false;
        } else {
            if (!reader.U32(writeMask)) return false;
            target.RenderTargetWriteMask = static_cast<UINT8>(writeMask);
        }
    }
    if (!reader.E(raster.FillMode) || !reader.E(raster.CullMode) ||
        !reader.E(raster.FrontCounterClockwise)) return false;
    uint32_t depthBiasBits = 0;
    if (!reader.U32(depthBiasBits)) return false;
    std::memcpy(&raster.DepthBias, &depthBiasBits, sizeof(raster.DepthBias));
    if (!reader.F32(raster.DepthBiasClamp) || !reader.F32(raster.SlopeScaledDepthBias) ||
        !reader.E(raster.DepthClipEnable) || !reader.E(raster.MultisampleEnable) ||
        !reader.E(raster.AntialiasedLineEnable) || !reader.U32(raster.ForcedSampleCount) ||
        !reader.E(raster.ConservativeRaster)) return false;
    if (!reader.E(depthStencil.DepthEnable) || !reader.E(depthStencil.DepthWriteMask) ||
        !reader.E(depthStencil.DepthFunc) || !reader.E(depthStencil.StencilEnable) ||
        !reader.U8(depthStencil.StencilReadMask) ||
        !reader.U8(depthStencil.StencilWriteMask)) return false;
    for (auto* face : {&depthStencil.FrontFace, &depthStencil.BackFace}) {
        if (!reader.E(face->StencilFailOp) || !reader.E(face->StencilDepthFailOp) ||
            !reader.E(face->StencilPassOp) || !reader.E(face->StencilFunc)) return false;
    }
    return true;
}

bool WritePsoPayload(std::vector<uint8_t>& payload, const CompileTask& task,
                     const std::vector<uint8_t>& vsDxil,
                     const std::vector<uint8_t>& psDxil,
                     const std::vector<uint8_t>& gsDxil,
                     const std::vector<DxcRuntime::ResourceBinding>& vsResources,
                     const std::vector<DxcRuntime::ResourceBinding>& psResources,
                     const std::vector<ConstantBankBinding>& bindings,
                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                     uint64_t rootSignatureHash) {
    if (rootSignatureHash == 0 || task.inputLayout.size() > kPsoCacheMaxInputElements ||
        vsDxil.size() > kPsoCacheMaxBlobBytes || psDxil.size() > kPsoCacheMaxBlobBytes ||
        gsDxil.size() > kPsoCacheMaxBlobBytes || vsResources.size() > kPsoCacheMaxResources ||
        psResources.size() > kPsoCacheMaxResources || bindings.size() > kPsoCacheMaxBindings ||
        desc.DS.BytecodeLength != 0 || desc.HS.BytecodeLength != 0 ||
        desc.StreamOutput.NumEntries != 0 || desc.StreamOutput.NumStrides != 0 ||
        desc.CachedPSO.CachedBlobSizeInBytes != 0) return false;
    for (const auto& input : task.inputLayout) {
        if (!input.SemanticName || std::strlen(input.SemanticName) > kPsoCacheMaxSemanticBytes)
            return false;
    }

    PsoWriter writer;
    writer.U64(task.key.vsHash);
    writer.U64(task.key.psHash);
    writer.U64(task.key.vsHlslHash);
    writer.U64(task.key.psHlslHash);
    writer.U64(task.key.vertexDeclHash);
    writer.U64(task.key.inputLayoutHash);
    writer.U32(task.key.refuseMask);
    writer.U32(task.key.reserved);
    for (uint32_t format : task.key.state.targetFormats) writer.U32(format);
    writer.U32(task.key.state.depthStencilFormat);
    writer.U32(task.key.state.blendState);
    writer.U32(task.key.state.rasterState);
    writer.U32(task.key.state.depthStencilState);
    writer.U8(task.key.state.topology);
    writer.U8(task.key.state.sampleCount);
    writer.U8(task.key.state.geometryStage);
    writer.U8(task.key.state.derivation);
    writer.U8(task.key.state.flags);
    writer.U8(task.key.state.viewportYFlipped ? 1u : 0u);
    PutD3D12State(writer, task.key.state.d3d12.raster, task.key.state.d3d12.blend,
                  task.key.state.d3d12.depthStencil);

    writer.Bytes(vsDxil);
    writer.Bytes(psDxil);
    writer.Bytes(std::vector<uint8_t>{});
    writer.Bytes(std::vector<uint8_t>{});
    writer.Bytes(gsDxil);
    writer.U32(desc.StreamOutput.NumEntries);
    writer.U32(desc.StreamOutput.NumStrides);
    writer.U32(desc.StreamOutput.RasterizedStream);
    PutD3D12State(writer, desc.RasterizerState, desc.BlendState, desc.DepthStencilState);
    writer.U32(desc.SampleMask);
    writer.U32(static_cast<uint32_t>(task.inputLayout.size()));
    for (const auto& input : task.inputLayout) {
        writer.String(input.SemanticName);
        writer.U32(input.SemanticIndex);
        writer.U32(input.Format);
        writer.U32(input.InputSlot);
        writer.U32(input.AlignedByteOffset);
        writer.U32(input.InputSlotClass);
        writer.U32(input.InstanceDataStepRate);
    }
    writer.U32(desc.IBStripCutValue);
    writer.U32(desc.PrimitiveTopologyType);
    writer.U32(desc.NumRenderTargets);
    for (DXGI_FORMAT format : desc.RTVFormats) writer.U32(format);
    writer.U32(desc.DSVFormat);
    writer.U32(desc.SampleDesc.Count);
    writer.U32(desc.SampleDesc.Quality);
    writer.U32(desc.NodeMask);
    writer.U64(desc.CachedPSO.CachedBlobSizeInBytes);
    writer.U32(desc.Flags);
    writer.U64(rootSignatureHash);
    writer.U32(kPsoTranslatorCacheVersion);
    writer.U32(kPsoDxcCacheVersion);
    PutResources(writer, vsResources);
    PutResources(writer, psResources);
    writer.U32(static_cast<uint32_t>(bindings.size()));
    for (const auto& binding : bindings) {
        writer.U32(binding.shaderRegister);
        writer.U32(binding.space);
        writer.U32(binding.requiredBytes);
        writer.U32(binding.rootParameter);
        writer.U32(binding.valid);
    }
    if (writer.bytes.size() > kPsoCacheMaxRecordBytes) return false;
    payload = std::move(writer.bytes);
    return true;
}

bool ReadPsoPayload(const uint8_t* data, size_t size, PsoDescription& record) {
    PsoReader reader{data, size, 0, true};
    auto fail = [&reader] { return !reader.ok; };
    if (!reader.U64(record.key.vsHash) || !reader.U64(record.key.psHash) ||
        !reader.U64(record.key.vsHlslHash) || !reader.U64(record.key.psHlslHash) ||
        !reader.U64(record.key.vertexDeclHash) || !reader.U64(record.key.inputLayoutHash) ||
        !reader.U32(record.key.refuseMask) || !reader.U32(record.key.reserved)) return false;
    for (uint32_t& format : record.key.state.targetFormats)
        if (!reader.U32(format)) return false;
    if (!reader.U32(record.key.state.depthStencilFormat) ||
        !reader.U32(record.key.state.blendState) || !reader.U32(record.key.state.rasterState) ||
        !reader.U32(record.key.state.depthStencilState)) return false;
    uint8_t viewportYFlipped = 0;
    if (!reader.U8(record.key.state.topology) || !reader.U8(record.key.state.sampleCount) ||
        !reader.U8(record.key.state.geometryStage) || !reader.U8(record.key.state.derivation) ||
        !reader.U8(record.key.state.flags) || !reader.U8(viewportYFlipped) || viewportYFlipped > 1)
        return false;
    record.key.state.viewportYFlipped = viewportYFlipped != 0;
    if (!ReadD3D12State(reader, record.key.state.d3d12.raster,
                        record.key.state.d3d12.blend, record.key.state.d3d12.depthStencil))
        return false;
    if (!reader.Bytes(record.vsDxil) || !reader.Bytes(record.psDxil) ||
        !reader.Bytes(record.dsDxil) || !reader.Bytes(record.hsDxil) ||
        !reader.Bytes(record.gsDxil)) return false;
    if (!reader.U32(record.desc.StreamOutput.NumEntries) ||
        !reader.U32(record.desc.StreamOutput.NumStrides) ||
        !reader.U32(record.desc.StreamOutput.RasterizedStream)) return false;
    if (!ReadD3D12State(reader, record.desc.RasterizerState, record.desc.BlendState,
                        record.desc.DepthStencilState) || !reader.U32(record.desc.SampleMask))
        return false;
    uint32_t inputCount = 0;
    if (!reader.U32(inputCount) || inputCount == 0 || inputCount > kPsoCacheMaxInputElements)
        return false;
    record.semantics.reserve(inputCount);
    record.inputLayout.reserve(inputCount);
    for (uint32_t i = 0; i < inputCount; ++i) {
        std::string semantic;
        D3D12_INPUT_ELEMENT_DESC input = {};
        if (!reader.String(semantic) || semantic.empty() || !reader.U32(input.SemanticIndex) ||
            !reader.E(input.Format) || !reader.U32(input.InputSlot) ||
            !reader.U32(input.AlignedByteOffset) || !reader.E(input.InputSlotClass) ||
            !reader.U32(input.InstanceDataStepRate)) return false;
        record.semantics.push_back(std::move(semantic));
        record.inputLayout.push_back(input);
    }
    for (size_t i = 0; i < record.inputLayout.size(); ++i)
        record.inputLayout[i].SemanticName = record.semantics[i].c_str();
    if (!reader.E(record.desc.IBStripCutValue) ||
        !reader.E(record.desc.PrimitiveTopologyType) ||
        !reader.U32(record.desc.NumRenderTargets)) return false;
    for (DXGI_FORMAT& format : record.desc.RTVFormats)
        if (!reader.E(format)) return false;
    if (!reader.E(record.desc.DSVFormat) || !reader.U32(record.desc.SampleDesc.Count) ||
        !reader.U32(record.desc.SampleDesc.Quality) || !reader.U32(record.desc.NodeMask)) return false;
    uint64_t cachedSize = 0;
    if (!reader.U64(cachedSize) || cachedSize != 0 || !reader.E(record.desc.Flags) ||
        !reader.U64(record.rootSignatureHash) || !reader.U32(record.translatorVersion) ||
        !reader.U32(record.dxcVersion) || !ReadResources(reader, record.vsResources) ||
        !ReadResources(reader, record.psResources)) return false;
    uint32_t bindingCount = 0;
    if (!reader.U32(bindingCount) || bindingCount == 0 || bindingCount > kPsoCacheMaxBindings)
        return false;
    record.cbvBindings.reserve(bindingCount);
    for (uint32_t i = 0; i < bindingCount; ++i) {
        ConstantBankBinding binding;
        if (!reader.U32(binding.shaderRegister) || !reader.U32(binding.space) ||
            !reader.U32(binding.requiredBytes) || !reader.U32(binding.rootParameter) ||
            !reader.U32(binding.valid)) return false;
        record.cbvBindings.push_back(binding);
    }
    if (fail() || reader.offset != reader.size) return false;
    record.desc.VS.pShaderBytecode = record.vsDxil.empty() ? nullptr : record.vsDxil.data();
    record.desc.VS.BytecodeLength = record.vsDxil.size();
    record.desc.PS.pShaderBytecode = record.psDxil.empty() ? nullptr : record.psDxil.data();
    record.desc.PS.BytecodeLength = record.psDxil.size();
    record.desc.DS.pShaderBytecode = record.dsDxil.empty() ? nullptr : record.dsDxil.data();
    record.desc.DS.BytecodeLength = record.dsDxil.size();
    record.desc.HS.pShaderBytecode = record.hsDxil.empty() ? nullptr : record.hsDxil.data();
    record.desc.HS.BytecodeLength = record.hsDxil.size();
    record.desc.GS.pShaderBytecode = record.gsDxil.empty() ? nullptr : record.gsDxil.data();
    record.desc.GS.BytecodeLength = record.gsDxil.size();
    record.desc.InputLayout.pInputElementDescs = record.inputLayout.data();
    record.desc.InputLayout.NumElements = static_cast<UINT>(record.inputLayout.size());
    return true;
}

bool FullRasterizerEqual(const D3D12_RASTERIZER_DESC& a,
                         const D3D12_RASTERIZER_DESC& b) {
    return a.FillMode == b.FillMode && a.CullMode == b.CullMode &&
           a.FrontCounterClockwise == b.FrontCounterClockwise && a.DepthBias == b.DepthBias &&
           a.DepthBiasClamp == b.DepthBiasClamp &&
           a.SlopeScaledDepthBias == b.SlopeScaledDepthBias &&
           a.DepthClipEnable == b.DepthClipEnable && a.MultisampleEnable == b.MultisampleEnable &&
           a.AntialiasedLineEnable == b.AntialiasedLineEnable &&
           a.ForcedSampleCount == b.ForcedSampleCount && a.ConservativeRaster == b.ConservativeRaster;
}

bool ResourcesFitRootSignature(const std::vector<DxcRuntime::ResourceBinding>& resources) {
    const char* samplerEnv = std::getenv("MCLA_TEMP_GUEST_SAMPLER");
    const uint32_t samplerLimit =
        !(samplerEnv && samplerEnv[0] == '0') ? kShaderSamplerCount : 1u;
    for (const auto& resource : resources) {
        if (resource.type == DxcRuntime::kSitSampler) {
            if (resource.space_ != 0 || resource.register_ >= samplerLimit) return false;
        } else if (resource.type == DxcRuntime::kSitCbuffer) {
            if (resource.space_ != 0 || resource.register_ != kShaderConstantRootRegister) return false;
        } else if (resource.type == DxcRuntime::kSitTexture ||
                   resource.type == DxcRuntime::kSitStructuredBuffer ||
                   resource.type == DxcRuntime::kSitByteAddressBuffer) {
            if (resource.type == DxcRuntime::kSitByteAddressBuffer &&
                resource.space_ == 1 && resource.register_ == 0) continue;
            if (resource.space_ != 0 || resource.register_ >= kShaderTextureSlotCount) return false;
        }
    }
    return true;
}

bool ValidatePsoDescription(const PsoDescription& record, std::string& error) {
    error.clear();
    auto reject = [&error](const char* reason) { error = reason; return false; };
    if (record.translatorVersion != kPsoTranslatorCacheVersion || record.dxcVersion != kPsoDxcCacheVersion)
        return reject("cache format version mismatch");
    if (record.rootSignatureHash == 0) return reject("missing root-signature hash");
    if (record.key.refuseMask != kRefuseNone || record.key.reserved != 0)
        return reject("record key carries a refusal/reserved value");
    if ((record.key.state.derivation != kStateDerivedGuest &&
         record.key.state.derivation != kStateDerivedExplicit) || record.key.state.sampleCount == 0)
        return reject("record key has no derived state/sample count");
    if (record.vsDxil.empty()) return reject("record has no vertex DXIL");
    if (!record.dsDxil.empty() || !record.hsDxil.empty()) return reject("unsupported DS/HS stage");
    if (record.desc.StreamOutput.NumEntries != 0 || record.desc.StreamOutput.NumStrides != 0)
        return reject("unsupported stream output");
    if (record.desc.CachedPSO.CachedBlobSizeInBytes != 0) return reject("driver PSO blob is forbidden");
    if (record.inputLayout.empty() || HashInputLayout(record.inputLayout) != record.key.inputLayoutHash)
        return reject("input layout does not match the key");
    const bool wantsGeometry = record.key.state.geometryStage != kGeomStageNone;
    if (wantsGeometry != !record.gsDxil.empty()) return reject("geometry stage/key mismatch");
    if (wantsGeometry && record.key.state.geometryStage != kGeomStageRectangleList)
        return reject("unknown geometry stage");
    if (!record.psDxil.empty() && record.psResources.size() > kPsoCacheMaxResources)
        return reject("pixel reflection exceeds bounds");
    if (record.psDxil.empty() && !record.psResources.empty())
        return reject("PS-less record carries pixel reflection");
    if (!ResourcesFitRootSignature(record.vsResources) ||
        !ResourcesFitRootSignature(record.psResources)) return reject("reflection exceeds root signature");
    if (record.cbvBindings.empty()) return reject("record has no constant-bank binding");
    for (const auto& binding : record.cbvBindings) {
        if (binding.valid != 1 || binding.space != 0 ||
            binding.shaderRegister != kShaderConstantRootRegister ||
            binding.rootParameter != kShaderConstantRootSlot)
            return reject("invalid constant-bank binding");
    }
    if (record.desc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
        return reject("render-target count exceeds D3D12 limit");
    for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        const bool named = i < record.desc.NumRenderTargets;
        if ((record.desc.RTVFormats[i] != DXGI_FORMAT_UNKNOWN) != named)
            return reject("render-target formats are not contiguous");
    }
    if (record.desc.NumRenderTargets == 0 &&
        (record.desc.DSVFormat == DXGI_FORMAT_UNKNOWN || !record.psDxil.empty()))
        return reject("zero render targets on a non-depth-only record");
    if (record.desc.DSVFormat == DXGI_FORMAT_UNKNOWN &&
        record.desc.DepthStencilState.DepthEnable) return reject("depth enabled without DSV format");
    if (record.desc.SampleDesc.Count == 0 || record.desc.SampleDesc.Count > 255)
        return reject("invalid sample count");
    uint8_t topology = kTopoTriangle;
    switch (record.desc.PrimitiveTopologyType) {
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE: topology = kTopoTriangle; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE: topology = kTopoLine; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT: topology = kTopoPoint; break;
        default: return reject("unknown primitive topology type");
    }
    PipelineState expected = record.key.state;
    expected.topology = topology;
    for (uint32_t i = 0; i < kMaxRenderTargets; ++i) expected.targetFormats[i] = record.desc.RTVFormats[i];
    expected.depthStencilFormat = record.desc.DSVFormat;
    expected.sampleCount = static_cast<uint8_t>(record.desc.SampleDesc.Count);
    expected.d3d12.raster = record.desc.RasterizerState;
    expected.d3d12.blend = record.desc.BlendState;
    PipelineState keyState = record.key.state;
    if (record.psDxil.empty()) {
        static const bool s_noDepthBlendFix = [] {
            const char* e = std::getenv("MCLA_NO_PSO_DEPTH_BLEND_VALIDATION_FIX");
            return e && e[0] == '1';
        }();
        for (auto& target : expected.d3d12.blend.RenderTarget) target.RenderTargetWriteMask = 0;
        if (!s_noDepthBlendFix) {
            for (auto& target : keyState.d3d12.blend.RenderTarget) target.RenderTargetWriteMask = 0;
        }
    }
    expected.d3d12.depthStencil = record.desc.DepthStencilState;
    if (!FullRasterizerEqual(record.key.state.d3d12.raster, record.desc.RasterizerState) ||
        !(expected == keyState)) return reject("PSO description does not match PipelineKey");
    return true;
}

struct PsoCacheScan {
    std::vector<PsoDescription> records;
    std::vector<std::vector<uint8_t>> recordPayloads;
    uint64_t validBytes = 0;
    uint64_t corrupt = 0;
    uint64_t stale = 0;
    uint64_t examined = 0;
    uint64_t duplicates = 0;
    uint64_t conflicts = 0;
    bool rejected = false;
};

PsoCacheScan ScanPsoCache(const std::string& path, uint64_t rootSignatureHash,
                          bool keepRecords, bool strictSeed = false) {
    PsoCacheScan result;
    keepRecords = keepRecords || strictSeed;
    auto rejectSeed = [&] { if (strictSeed) result.rejected = true; };
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        result.corrupt = 1;
        rejectSeed();
        return result;
    }
    if (!exists) return result;
    const uint64_t fileSize = std::filesystem::file_size(path, ec);
    if (ec || fileSize > kPsoCacheMaxFileBytes) {
        result.corrupt = 1;
        rejectSeed();
        return result;
    }
    std::ifstream input(path, std::ios::binary);
    char magic[4] = {};
    uint32_t version = 0, headerBytes = 0;
    input.read(magic, 4);
    input.read(reinterpret_cast<char*>(&version), 4);
    input.read(reinterpret_cast<char*>(&headerBytes), 4);
    if (!input || std::memcmp(magic, "MPSC", 4) != 0 ||
        version != kPsoCacheFileVersion || headerBytes != kPsoCacheHeaderBytes) {
        result.corrupt = 1;
        rejectSeed();
        return result;
    }
    uint64_t offset = kPsoCacheHeaderBytes;
    std::unordered_map<PipelineKey, size_t, PipelineKeyHash> recordIndex;
    while (offset < fileSize) {
        if (fileSize - offset < kPsoRecordHeaderBytes || result.examined >= kPsoCacheMaxRecords) {
            ++result.corrupt;
            rejectSeed();
            break;
        }
        char recordMagic[4] = {};
        uint32_t payloadSize = 0;
        uint64_t checksum = 0;
        input.read(recordMagic, 4);
        input.read(reinterpret_cast<char*>(&payloadSize), 4);
        input.read(reinterpret_cast<char*>(&checksum), 8);
        if (!input || std::memcmp(recordMagic, "PSOR", 4) != 0 ||
            payloadSize > kPsoCacheMaxRecordBytes || payloadSize > fileSize - offset - kPsoRecordHeaderBytes) {
            ++result.corrupt;
            rejectSeed();
            break;
        }
        std::vector<uint8_t> payload(payloadSize);
        input.read(reinterpret_cast<char*>(payload.data()), payloadSize);
        offset += kPsoRecordHeaderBytes + payloadSize;
        result.validBytes = offset;
        ++result.examined;
        if (!input || HashBytes(payload.data(), payload.size(), 0) != checksum) {
            ++result.corrupt;
            rejectSeed();
            continue;
        }
        if (!keepRecords) continue;
        PsoDescription record;
        std::string error;
        if (!ReadPsoPayload(payload.data(), payload.size(), record)) {
            ++result.corrupt;
            rejectSeed();
            continue;
        }
        if (record.translatorVersion != kPsoTranslatorCacheVersion ||
            record.dxcVersion != kPsoDxcCacheVersion || record.rootSignatureHash != rootSignatureHash) {
            ++result.stale;
            rejectSeed();
            continue;
        }
        if (!ValidatePsoDescription(record, error)) {
            ++result.corrupt;
            rejectSeed();
            continue;
        }
        auto existing = recordIndex.find(record.key);
        if (existing == recordIndex.end()) {
            recordIndex.emplace(record.key, result.records.size());
            result.records.push_back(std::move(record));
            result.recordPayloads.push_back(std::move(payload));
        } else if (result.recordPayloads[existing->second] == payload) {
            ++result.duplicates;
        } else {
            ++result.conflicts;
            if (strictSeed) {
                rejectSeed();
            } else {

                result.records[existing->second] = std::move(record);
                result.recordPayloads[existing->second] = std::move(payload);
            }
        }
    }
    if (result.rejected) {
        result.records.clear();
        result.recordPayloads.clear();
    }
    return result;
}

std::vector<uint8_t> MakePsoCacheHeader() {
    PsoWriter writer;
    writer.bytes.push_back('M');
    writer.bytes.push_back('P');
    writer.bytes.push_back('S');
    writer.bytes.push_back('C');
    writer.U32(kPsoCacheFileVersion);
    writer.U32(kPsoCacheHeaderBytes);
    return writer.bytes;
}

std::vector<uint8_t> MakePsoRecordHeader(const std::vector<uint8_t>& payload) {
    PsoWriter writer;
    writer.bytes.push_back('P');
    writer.bytes.push_back('S');
    writer.bytes.push_back('O');
    writer.bytes.push_back('R');
    writer.U32(static_cast<uint32_t>(payload.size()));
    writer.U64(HashBytes(payload.data(), payload.size(), 0));
    return writer.bytes;
}

PipelineCache::PipelineCache(std::size_t maxEntries) : maxEntries_(maxEntries) {
    if (const char* e = std::getenv("MCLA_PSO_CACHE_MAX"); e && std::strtoull(e, nullptr, 10) > 0u)
        maxEntries_ = static_cast<std::size_t>(std::strtoull(e, nullptr, 10));
    map_.reserve(maxEntries_);
    order_.reserve(maxEntries_);
}

PipelineCache::~PipelineCache() {
    StopWorker();
}

void PipelineCache::ResolveCachePaths() {
    psoCachePath_ = ResolvePsoCachePath();
    psoSeedPath_ = ResolvePsoSeedPath();
    psoSeedOnly_ = SamePsoCachePath(psoCachePath_, psoSeedPath_);
}

bool PipelineCache::Precache(const Microsoft::WRL::ComPtr<ID3D12Device>& device,
                             const Microsoft::WRL::ComPtr<ID3D12RootSignature>& rootSignature) {
    ResolveCachePaths();
    rootSignatureHashValid_ = HashSerializedRootSignature(rootSignatureHash_);
    return PrewarmPsoCache(device, rootSignature);
}

void PipelineCache::StartWorker(Microsoft::WRL::ComPtr<ID3D12Device> device,
                                Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature) {
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!workerThreads_.empty()) return;
    }

    device_ = device;
    rootSignature_ = rootSignature;
    ResolveCachePaths();
    const char* prewarmEnv = std::getenv("MCLA_NO_PSO_PREWARM");
    const char* persistEnv = std::getenv("MCLA_NO_PSO_PERSIST");
    const char* seedEnv = std::getenv("MCLA_NO_PSO_SEED");
    const bool prewarmDisabled = prewarmEnv && prewarmEnv[0] == '1';
    const bool seedDisabled = seedEnv && seedEnv[0] == '1';
    const bool persistDisabled = (persistEnv && persistEnv[0] == '1') || psoSeedOnly_;
    const char* coldFallbackEnv = std::getenv("MCLA_NO_PSO_COLD_TEST_REFUSAL");
    const char* nonGeomFallbackEnv = std::getenv("MCLA_PSO_NONGEOM_FALLBACK");
    const char* rawHashEnv = std::getenv("MCLA_NO_PSO_STABLE_KEY_HASH");
    const char* rasterKeyEnv = std::getenv("MCLA_NO_PSO_FULL_RASTER_KEY");
    MCLA_LOG_INFO("PC-PSO-KEY-HASH #0 mode={} fullRasterKey={} positiveControl=1 "
                  "-- field-wise hashing keeps persisted keys stable",
                  rawHashEnv && rawHashEnv[0] == '1' ? "raw-legacy" : "field-wise",
                  rasterKeyEnv && rasterKeyEnv[0] == '1' ? 0 : 1);
    MCLA_LOG_INFO("PC-PSO-COLD-POLICY #0 allowFixedTestFallback={} nonGeomOptIn={} "
                  "positiveControl=1 -- cold misses wait for a real PSO or refuse",
                  (coldFallbackEnv && coldFallbackEnv[0] == '1') ||
                          (nonGeomFallbackEnv && nonGeomFallbackEnv[0] == '1')
                      ? 1 : 0,
                  nonGeomFallbackEnv && nonGeomFallbackEnv[0] == '1' ? 1 : 0);
    MCLA_LOG_INFO("PSO-SEED-CONFIG #0 enabled={} path={} seedOnly={} userPersistence={} positiveControl=1",
                  seedDisabled ? 0 : 1, psoSeedPath_, psoSeedOnly_ ? 1 : 0,
                  persistDisabled ? 0 : 1);
    if (psoSeedOnly_)
        MCLA_LOG_WARN("PSO-SEED-PATH-ALIAS #0 user={} seed={} -- normalized paths match; "
                      "seed is read-only and user persistence is disabled",
                      psoCachePath_, psoSeedPath_);
    MCLA_LOG_INFO("PSO-PERSIST-SAVE #0 disabled={} path={} positiveControl=1 "
                  "-- description appends are worker-only", persistDisabled ? 1 : 0,
                  psoCachePath_);
    if (!prewarmDisabled || !persistDisabled)
        rootSignatureHashValid_ = HashSerializedRootSignature(rootSignatureHash_);
    if (!rootSignatureHashValid_ && (!prewarmDisabled || !persistDisabled)) {
        if (!persistDisabled)
            g_psoCacheCounters.persistFailed.fetch_add(1, std::memory_order_relaxed);
        MCLA_LOG_WARN("PSO-PERSIST-SAVE #0 rootHashValid=0 failed={} "
                      "-- D3D12SerializeRootSignature failed; persistence/prewarm disabled safely",
                      g_psoCacheCounters.persistFailed.load());
    }

    if (prewarmDisabled) {
        PsoCacheScan userScan;
        if (!persistDisabled && rootSignatureHashValid_) {
            userScan = ScanPsoCache(psoCachePath_, rootSignatureHash_, true);
            psoCacheValidBytes_ = userScan.validBytes;
            g_psoCacheCounters.prewarmCorrupt.fetch_add(userScan.corrupt, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(persistMutex_);
            for (const auto& rec : userScan.records) {
                persistedKeys_.insert(rec.key);
            }
        }
        MCLA_LOG_INFO("PSO-PREWARM #0 disabled=1 path={} seedPath={} records=0 examined={} created=0 failed=0 "
                      "stale={} corrupt={} seed=0 user={} merged=0 conflicts={} rejected=0 duplicates={} positiveControl=1",
                      psoCachePath_, psoSeedPath_, userScan.examined, userScan.stale, userScan.corrupt,
                      userScan.records.size(), userScan.conflicts, userScan.duplicates);
    } else {
        PrewarmPsoCache(device, rootSignature);
    }

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        stopWorker_ = false;
        dxcUnavailable_.store(false, std::memory_order_release);
        dxcLatchedSkips_.store(0, std::memory_order_relaxed);
        const char* value = std::getenv("MCLA_PSO_WORKERS");
        const long count = std::clamp(value ? std::strtol(value, nullptr, 10) : 1L, 1L, 4L);
        workerThreads_.reserve(static_cast<size_t>(count));
        for (long i = 0; i < count; ++i) {
            workerThreads_.emplace_back(&PipelineCache::WorkerLoop, this, device_, rootSignature_);
        }
        if (count > 1) MCLA_LOG_ERROR("PSO-WORKERS count={}", count);
    }
}

bool PipelineCache::PrewarmPsoCache(Microsoft::WRL::ComPtr<ID3D12Device> device,
                                    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature) {
    if (!device || !rootSignature || !rootSignatureHashValid_) {
        g_psoCacheCounters.prewarmFailed.fetch_add(1, std::memory_order_relaxed);
        MCLA_LOG_WARN("PSO-PREWARM #0 disabled=0 path={} seedPath={} records=0 created=0 failed=1 "
                      "stale=0 corrupt=0 seed=0 user=0 merged=0 conflicts=0 rejected=0 duplicates=0 "
                      "reason=device/root-signature/hash unavailable",
                      psoCachePath_, psoSeedPath_);
        return false;
    }
    PsoCacheScan userScan;
    if (!psoSeedOnly_)
        userScan = ScanPsoCache(psoCachePath_, rootSignatureHash_, true);
    const char* seedEnv = std::getenv("MCLA_NO_PSO_SEED");
    const bool seedDisabled = seedEnv && seedEnv[0] == '1';
    PsoCacheScan seedScan;
    if (!seedDisabled)
        seedScan = ScanPsoCache(psoSeedPath_, rootSignatureHash_, true, true);
    const char* vinylOffEnv = std::getenv("MCLA_NO_VINYL_PSO_PACK");
    const std::string vinylPackPath = (vinylOffEnv && vinylOffEnv[0] == '1')
                                          ? std::string{}
                                          : ResolveVinylPsoPackPath();
    PsoCacheScan vinylScan;
    if (!vinylPackPath.empty())
        vinylScan = ScanPsoCache(vinylPackPath, rootSignatureHash_, true, true);
    psoCacheValidBytes_ = userScan.validBytes;
    g_psoCacheCounters.prewarmExamined.fetch_add(userScan.examined + seedScan.examined + vinylScan.examined, std::memory_order_relaxed);
    g_psoCacheCounters.prewarmStale.fetch_add(userScan.stale + seedScan.stale + vinylScan.stale, std::memory_order_relaxed);
    g_psoCacheCounters.prewarmCorrupt.fetch_add(userScan.corrupt + seedScan.corrupt + vinylScan.corrupt, std::memory_order_relaxed);
    const size_t seedRecordCount = seedScan.rejected ? 0 : seedScan.records.size();
    const size_t userRecordCount = userScan.records.size();
    const size_t vinylRecordCount = vinylScan.rejected ? 0 : vinylScan.records.size();
    {
        std::lock_guard<std::mutex> lock(persistMutex_);
        for (const auto& record : userScan.records) persistedKeys_.insert(record.key);
        for (size_t i = 0; i < seedRecordCount; ++i) seedKeys_.insert(seedScan.records[i].key);
        for (const auto& record : vinylScan.records) persistedKeys_.insert(record.key);
    }
    const std::string vinylPathText = vinylPackPath.empty() ? "-" : vinylPackPath;
    MCLA_LOG_INFO("PSO-VINYL-PACK #0 enabled={} path={} records={} examined={} stale={} corrupt={} "
                  "conflicts={} rejected={} -- additive vinyl-bake prewarm; title seed unchanged",
                  vinylPackPath.empty() ? 0 : 1, vinylPathText, vinylRecordCount,
                  vinylScan.examined, vinylScan.stale, vinylScan.corrupt,
                  vinylScan.conflicts, vinylScan.rejected ? 1 : 0);
    if (vinylScan.rejected)
        MCLA_LOG_WARN("PSO-VINYL-PACK-REJECTED #0 path={} examined={} stale={} corrupt={} conflicts={} "
                      "-- pack ignored; cold-cache behaviour stays unchanged",
                      vinylPathText, vinylScan.examined, vinylScan.stale,
                      vinylScan.corrupt, vinylScan.conflicts);
    MCLA_LOG_INFO("PSO-SEED-SCAN #0 enabled={} path={} records={} examined={} stale={} corrupt={} conflicts={} rejected={}",
                  seedDisabled ? 0 : 1, psoSeedPath_, seedRecordCount, seedScan.examined,
                  seedScan.stale, seedScan.corrupt, seedScan.conflicts, seedScan.rejected ? 1 : 0);
    if (seedScan.rejected)
        MCLA_LOG_WARN("PSO-SEED-REJECTED #0 path={} examined={} stale={} corrupt={} conflicts={} "
                      "-- whole seed ignored; startup continues without it",
                      psoSeedPath_, seedScan.examined, seedScan.stale, seedScan.corrupt, seedScan.conflicts);

    PsoCacheScan scan;
    scan.records.reserve(seedRecordCount + userRecordCount + vinylRecordCount);
    scan.recordPayloads.reserve(seedRecordCount + userRecordCount + vinylRecordCount);
    scan.examined = userScan.examined + seedScan.examined + vinylScan.examined;
    std::vector<uint8_t> seedOrigin;
    seedOrigin.reserve(seedRecordCount + userRecordCount + vinylRecordCount);
    std::unordered_map<PipelineKey, size_t, PipelineKeyHash> mergedIndex;
    mergedIndex.reserve(seedRecordCount + userRecordCount + vinylRecordCount);
    auto appendMerged = [&](PsoDescription& record, std::vector<uint8_t>& payload, uint8_t origin) {
        mergedIndex.emplace(record.key, scan.records.size());
        scan.records.push_back(std::move(record));
        scan.recordPayloads.push_back(std::move(payload));
        seedOrigin.push_back(origin);
    };
    for (size_t i = 0; i < seedRecordCount; ++i)
        appendMerged(seedScan.records[i], seedScan.recordPayloads[i], 1u);
    uint64_t crossDuplicates = 0;
    uint64_t crossConflicts = 0;
    for (size_t i = 0; i < userRecordCount; ++i) {
        auto existing = mergedIndex.find(userScan.records[i].key);
        if (existing == mergedIndex.end()) {
            appendMerged(userScan.records[i], userScan.recordPayloads[i], 0u);
        } else if (scan.recordPayloads[existing->second] == userScan.recordPayloads[i]) {
            ++crossDuplicates;
        } else {
            ++crossConflicts;
            if (ShouldLogPsoCensus(crossConflicts))
                MCLA_LOG_WARN("PSO-SEED-CONFLICT #{} key={:016X} winner=seed -- valid user duplicate discarded",
                              crossConflicts, HashPipelineKey(userScan.records[i].key));
        }
    }
    uint64_t vinylSkipped = 0;
    for (size_t i = 0; i < vinylRecordCount; ++i) {
        auto existing = mergedIndex.find(vinylScan.records[i].key);
        if (existing == mergedIndex.end()) {
            appendMerged(vinylScan.records[i], vinylScan.recordPayloads[i], 2u);
        } else {
            ++vinylSkipped;
            if (scan.recordPayloads[existing->second] != vinylScan.recordPayloads[i])
                MCLA_LOG_WARN("PSO-VINYL-PACK-CONFLICT #{} key={:016X} winner={} -- pack record discarded",
                              vinylSkipped, HashPipelineKey(vinylScan.records[i].key),
                              seedOrigin[existing->second] == 1u ? "seed" : "user");
        }
    }
    std::vector<size_t> compileOrder;
    compileOrder.reserve(scan.records.size());
    for (size_t i = 0; i < scan.records.size(); ++i)
        if (seedOrigin[i] == 2u) compileOrder.push_back(i);
    for (size_t i = 0; i < scan.records.size(); ++i)
        if (seedOrigin[i] != 2u) compileOrder.push_back(i);
    scan.duplicates = userScan.duplicates + seedScan.duplicates + crossDuplicates;
    scan.conflicts = userScan.conflicts + seedScan.conflicts + crossConflicts;

    bool geometrySupported = geometryStageSupported_;
    if (!geometrySupported) {
        const D3D_FEATURE_LEVEL requested = D3D_FEATURE_LEVEL_11_0;
        D3D12_FEATURE_DATA_FEATURE_LEVELS levels{1, &requested, D3D_FEATURE_LEVEL_11_0};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS,
                                                  &levels, sizeof(levels))))
            geometrySupported = levels.MaxSupportedFeatureLevel >= D3D_FEATURE_LEVEL_11_0;
    }

    static const bool s_noPrewarmMt = [] {
        const char* e = std::getenv("MCLA_NO_PSO_PREWARM_MT");
        return e && e[0] == '1';
    }();

    const size_t totalRecords = scan.records.size();
    const size_t hwThreads = std::thread::hardware_concurrency();
    const size_t targetThreads = s_noPrewarmMt
        ? 1
        : std::min<size_t>(4, std::max<size_t>(1, hwThreads));
    const size_t actualThreads = (totalRecords <= 1) ? 1 : targetThreads;

    struct PrewarmOutcome {
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
        HRESULT hr = S_OK;
    };
    std::vector<PrewarmOutcome> outcomes(totalRecords);

    if (actualThreads > 1) {
        std::atomic<size_t> nextIdx{0};
        auto workerFn = [&]() {
            while (true) {
                const size_t slot = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (slot >= compileOrder.size()) break;
                const size_t i = compileOrder[slot];
                PsoDescription& record = scan.records[i];
                record.desc.pRootSignature = rootSignature.Get();
                if (record.key.state.geometryStage != kGeomStageNone && !geometrySupported) {
                    outcomes[i].hr = E_FAIL;
                } else {
                    outcomes[i].hr = device->CreateGraphicsPipelineState(&record.desc,
                                                                         IID_PPV_ARGS(&outcomes[i].pso));
                }
            }
        };
        std::vector<std::thread> workers;
        workers.reserve(actualThreads);
        for (size_t t = 0; t < actualThreads; ++t) {
            workers.emplace_back(workerFn);
        }
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }
    } else {
        for (size_t slot = 0; slot < compileOrder.size(); ++slot) {
            const size_t i = compileOrder[slot];
            PsoDescription& record = scan.records[i];
            record.desc.pRootSignature = rootSignature.Get();
            if (record.key.state.geometryStage != kGeomStageNone && !geometrySupported) {
                outcomes[i].hr = E_FAIL;
            } else {
                outcomes[i].hr = device->CreateGraphicsPipelineState(&record.desc,
                                                                     IID_PPV_ARGS(&outcomes[i].pso));
            }
        }
    }

    uint64_t vinylCreated = 0;
    size_t created = 0;
    for (size_t i = 0; i < totalRecords; ++i) {
        PsoDescription& record = scan.records[i];
        const uint64_t attempt = i + 1;
        const HRESULT hr = outcomes[i].hr;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso = std::move(outcomes[i].pso);
        if (FAILED(hr) || !pso) {
            g_psoCacheCounters.prewarmFailed.fetch_add(1, std::memory_order_relaxed);
            if (ShouldLogPsoCensus(attempt)) {
                MCLA_LOG_WARN("PSO-PREWARM #{} ok=0 key={:016X} hr=0x{:08X} records={} "
                              "created={} failed={} stale={} corrupt={}",
                              attempt, HashPipelineKey(record.key), static_cast<uint32_t>(hr),
                              scan.records.size(), g_psoCacheCounters.prewarmCreated.load(),
                              g_psoCacheCounters.prewarmFailed.load(),
                              g_psoCacheCounters.prewarmStale.load(),
                              g_psoCacheCounters.prewarmCorrupt.load());
            }
            continue;
        }
        uint32_t samplerMask = 0;
        for (const auto& res : record.psResources) {
            if (res.type == DxcRuntime::kSitSampler && res.space_ == 0 && res.register_ < 32u) {
                samplerMask |= (1u << res.register_);
            }
        }
        for (const auto& res : record.vsResources) {
            if (res.type == DxcRuntime::kSitSampler && res.space_ == 0 && res.register_ < 32u) {
                samplerMask |= (1u << res.register_);
            }
        }
        const auto source = seedOrigin[i] == 1u ? PrewarmSource::kSeed
                          : seedOrigin[i] == 2u ? PrewarmSource::kVinylPack : PrewarmSource::kUser;
        Insert(record.key, pso, samplerMask, source);
        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            if (record.key.state.flags & kStateFlagUnmeasuredDepth) ++stats_.unmeasuredDepthState;
            if (record.key.state.flags & kStateFlagUnmeasuredBlend) ++stats_.unmeasuredBlendState;
            if (record.key.state.geometryStage != kGeomStageNone) ++stats_.geomStageCreated;
        }
        ++created;
        g_psoCacheCounters.prewarmCreated.fetch_add(1, std::memory_order_relaxed);
        if (seedOrigin[i] == 2u) ++vinylCreated;
        if (ShouldLogPsoCensus(attempt)) {
            MCLA_LOG_INFO("PSO-PREWARM #{} ok=1 key={:016X} records={} created={} failed={} "
                          "stale={} corrupt={}", attempt, HashPipelineKey(record.key),
                          scan.records.size(), g_psoCacheCounters.prewarmCreated.load(),
                          g_psoCacheCounters.prewarmFailed.load(),
                          g_psoCacheCounters.prewarmStale.load(),
                          g_psoCacheCounters.prewarmCorrupt.load());
        }
    }

    MCLA_LOG_INFO("PSO-PREWARM #0 disabled=0 path={} seedPath={} records={} examined={} created={} failed={} "
                  "stale={} corrupt={} threads={} seed={} user={} merged={} conflicts={} rejected={} duplicates={} "
                  "vinyl={} vinylCreated={} vinylSkipped={} vinylRejected={} positiveControl=1",
                  psoCachePath_, psoSeedPath_, scan.records.size(), scan.examined,
                  g_psoCacheCounters.prewarmCreated.load(), g_psoCacheCounters.prewarmFailed.load(),
                  g_psoCacheCounters.prewarmStale.load(), g_psoCacheCounters.prewarmCorrupt.load(), actualThreads,
                  seedRecordCount, userRecordCount, scan.records.size(), scan.conflicts,
                  seedScan.rejected ? 1u : 0u, scan.duplicates,
                  vinylRecordCount, vinylCreated, vinylSkipped, vinylScan.rejected ? 1u : 0u);
    return created > 0 && created == totalRecords && !seedScan.rejected && !vinylScan.rejected &&
           !(userScan.stale || userScan.corrupt || seedScan.stale || seedScan.corrupt ||
             vinylScan.stale || vinylScan.corrupt || scan.conflicts);
}

bool PipelineCache::AppendPsoDescription(
        const CompileTask& task,
        const std::vector<uint8_t>& vsDxil,
        const std::vector<uint8_t>& psDxil,
        const std::vector<uint8_t>& gsDxil,
        const std::vector<DxcRuntime::ResourceBinding>& vsResources,
        const std::vector<DxcRuntime::ResourceBinding>& psResources,
        const std::vector<ConstantBankBinding>& bindings,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
        uint64_t rootSignatureHash) {
    const uint64_t attempt = g_psoCacheCounters.persistAttempts.fetch_add(1, std::memory_order_relaxed) + 1;
    const char* env = std::getenv("MCLA_NO_PSO_PERSIST");
    if ((env && env[0] == '1') || psoSeedOnly_) {
        if (ShouldLogPsoCensus(attempt))
            MCLA_LOG_INFO("PSO-PERSIST-SAVE #{} disabled=1 key={:016X} saved={} failed={} reason={}",
                          attempt, HashPipelineKey(task.key),
                          g_psoCacheCounters.persistSaved.load(),
                          g_psoCacheCounters.persistFailed.load(),
                          psoSeedOnly_ ? "user-path-aliases-seed" : "environment");
        return false;
    }

    static const bool s_noPersistDedup = [] {
        const char* e = std::getenv("MCLA_NO_PSO_PERSIST_DEDUP");
        return e && e[0] == '1';
    }();

    std::lock_guard<std::mutex> lock(persistMutex_);

    if (seedKeys_.find(task.key) != seedKeys_.end()) {
        const uint64_t skipped = g_psoCacheCounters.persistSkippedDedup.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLogPsoCensus(skipped))
            MCLA_LOG_INFO("PSO-PERSIST-SEED-KEY-SKIP #{} key={:016X} skipped={} saved={} -- seed keys never enter the user file",
                          skipped, HashPipelineKey(task.key), skipped,
                          g_psoCacheCounters.persistSaved.load());
        return true;
    }

    if (!s_noPersistDedup && persistedKeys_.find(task.key) != persistedKeys_.end()) {
        const uint64_t skipped = g_psoCacheCounters.persistSkippedDedup.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLogPsoCensus(skipped)) {
            MCLA_LOG_INFO("PSO-PERSIST-DEDUP #{} key={:016X} skipped={} saved={}",
                          skipped, HashPipelineKey(task.key), skipped,
                          g_psoCacheCounters.persistSaved.load());
        }
        return true;
    }

    auto fail = [&](const char* reason, bool latch) {
        g_psoCacheCounters.persistFailed.fetch_add(1, std::memory_order_relaxed);
        if (latch) psoCacheWriteFailed_ = true;
        if (ShouldLogPsoCensus(attempt))
            MCLA_LOG_WARN("PSO-PERSIST-SAVE #{} ok=0 key={:016X} saved={} failed={} reason={}",
                          attempt, HashPipelineKey(task.key), g_psoCacheCounters.persistSaved.load(),
                          g_psoCacheCounters.persistFailed.load(), reason);
        return false;
    };
    if (psoCacheWriteFailed_) return fail("previous append failed; writes latched off", false);
    if (!rootSignatureHashValid_ || rootSignatureHash_ != rootSignatureHash)
        return fail("root-signature hash unavailable/changed", true);
    std::vector<uint8_t> payload;
    if (!WritePsoPayload(payload, task, vsDxil, psDxil, gsDxil, vsResources,
                         psResources, bindings, desc, rootSignatureHash))
        return fail("description exceeds format bounds", false);

    if (!psoCacheWritePrepared_) {
        std::error_code ec;
        const std::filesystem::path parent = std::filesystem::path(psoCachePath_).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
        if (ec) return fail("cache directory create failed", true);
        if (psoCacheValidBytes_ == 0) {
            const std::vector<uint8_t> header = MakePsoCacheHeader();
            std::ofstream out(psoCachePath_, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(header.data()), header.size());
            out.flush();
            if (!out) return fail("cache header write failed", true);
            psoCacheValidBytes_ = header.size();
        } else {
            const uint64_t currentSize = std::filesystem::file_size(psoCachePath_, ec);
            if (ec) return fail("cache size query failed", true);
            if (currentSize != psoCacheValidBytes_) {
                std::filesystem::resize_file(psoCachePath_, psoCacheValidBytes_, ec);
                if (ec) return fail("corrupt tail truncate failed", true);
            }
        }
        psoCacheWritePrepared_ = true;
    }

    const std::vector<uint8_t> recordHeader = MakePsoRecordHeader(payload);
    if (psoCacheValidBytes_ + recordHeader.size() + payload.size() > kPsoCacheMaxFileBytes)
        return fail("cache size bound reached", true);
    std::ofstream out(psoCachePath_, std::ios::binary | std::ios::app);
    out.write(reinterpret_cast<const char*>(recordHeader.data()), recordHeader.size());
    out.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    out.flush();
    if (!out) return fail("record append failed", true);
    psoCacheValidBytes_ += recordHeader.size() + payload.size();
    persistedKeys_.insert(task.key);
    g_psoCacheCounters.persistSaved.fetch_add(1, std::memory_order_relaxed);
    if (ShouldLogPsoCensus(attempt)) {
        MCLA_LOG_INFO("PSO-PERSIST-SAVE #{} ok=1 key={:016X} bytes={} saved={} failed={} path={}",
                      attempt, HashPipelineKey(task.key), payload.size(),
                      g_psoCacheCounters.persistSaved.load(),
                      g_psoCacheCounters.persistFailed.load(), psoCachePath_);
    }
    return true;
}

void PipelineCache::StopWorker() {
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        stopWorker_ = true;
        queueCv_.notify_all();
    }
    for (auto& worker : workerThreads_) worker.join();
    workerThreads_.clear();
}

bool PipelineCache::RefuseOnce(const PipelineKey& key, uint32_t reason,
                               const char* caller, const char* detail) {
    uint64_t keyHash = HashPipelineKey(key);
    bool print = false;
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        ++stats_.refusals;
        for (uint32_t bit = 0; bit < 32; ++bit)
            if (reason & (1u << bit)) ++stats_.refusalsByReason[bit];

        if (reason & (kRefuseNoPaSuScModeCntl | kRefuseNoPaClipCntl |
                      kRefuseNoPaClVteCntl))
            ++stats_.missingRegisters;
        if (reason & kRefuseViewportExtentsUnmeasured)
            ++stats_.viewportUnresolved;

        if (reason & (kRefuseNoPolyOffsetFront | kRefuseNoPolyOffsetBack |
                      kRefuseNoDepthInfo))
            ++stats_.polyOffsetUnresolved;

        if (refusedKeys_.size() < kMaxRefusalKeys)
            print = refusedKeys_.insert(key).second;
    }
    if (print) {
        char reasonText[256] = {};
        FormatPipelineRefusal(reason, reasonText, sizeof(reasonText));
        std::fprintf(stderr,
                     "PipelineCache: REFUSING pipeline key=%016llX vs=%016llX ps=%016llX "
                     "decl=%016llX layout=%016llX topo=%u reason=%s caller=%s%s%s\n",
                     static_cast<unsigned long long>(keyHash),
                     static_cast<unsigned long long>(key.vsHash),
                     static_cast<unsigned long long>(key.psHash),
                     static_cast<unsigned long long>(key.vertexDeclHash),
                     static_cast<unsigned long long>(key.inputLayoutHash),
                     key.state.topology, reasonText, caller ? caller : "?",
                     detail ? " -- " : "", detail ? detail : "");
    }
    return print;
}

namespace {

struct StageSemantics {

    std::vector<std::string> names;
    bool has(const std::string& n) const {
        for (const auto& x : names) if (x == n) return true;
        return false;
    }
};

bool SemanticFromParamLine(std::string_view line, std::string* out) {
    const size_t colon = line.rfind(':');
    if (colon == std::string_view::npos) return false;
    std::string_view tail = line.substr(colon + 1);
    while (!tail.empty() && (tail.front() == ' ' || tail.front() == '\t')) tail.remove_prefix(1);

    size_t end = 0;
    while (end < tail.size() &&
           ((tail[end] >= 'A' && tail[end] <= 'Z') || (tail[end] >= 'a' && tail[end] <= 'z') ||
            (tail[end] >= '0' && tail[end] <= '9') || tail[end] == '_')) {
        ++end;
    }
    if (end == 0) return false;
    out->assign(tail.substr(0, end));
    return true;
}

StageSemantics CollectSemantics(std::string_view hlsl, bool vertexStage) {
    StageSemantics s;
    size_t pos = 0;
    while (pos < hlsl.size()) {
        const size_t eol = hlsl.find('\n', pos);
        const std::string_view line =
            hlsl.substr(pos, (eol == std::string_view::npos ? hlsl.size() : eol) - pos);
        pos = (eol == std::string_view::npos) ? hlsl.size() : eol + 1;

        size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        const bool isIn = line.compare(i, 3, "in ") == 0;
        const bool isOut = line.compare(i, 4, "out ") == 0;
        if (!isIn && !isOut) continue;
        if (line.find('=') != std::string_view::npos) continue;
        std::string name;
        if (!SemanticFromParamLine(line, &name)) continue;
        if (vertexStage && !isOut) continue;
        if (!vertexStage && !isIn) continue;
        s.names.push_back(name);
    }
    return s;
}

bool IsSystemValue(const std::string& n) {
    return n.rfind("SV_", 0) == 0;
}

std::vector<std::string> UnproducedPixelInputs(const StageSemantics& vsOut,
                                               const StageSemantics& psIn) {
    std::vector<std::string> missing;
    for (const auto& n : psIn.names) {
        if (IsSystemValue(n)) continue;
        if (vsOut.has(n)) continue;
        missing.push_back(n);
    }
    return missing;
}

std::string JoinNames(const std::vector<std::string>& v) {
    if (v.empty()) return "none";
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += "|";
        out += v[i];
    }
    return out;
}

std::string JoinBindings(
    const std::vector<DxcRuntime::ResourceBinding>& bindings) {
    if (bindings.empty()) return "none";
    std::string out;
    for (size_t i = 0; i < bindings.size(); ++i) {
        if (i) out += "|";
        const auto& binding = bindings[i];
        out += std::to_string(binding.type) + ":" +
               std::to_string(binding.register_) + ":" +
               std::to_string(binding.space_);
    }
    return out;
}

std::string JoinSignature(
    const std::vector<DxcRuntime::SignatureParameter>& parameters) {
    if (parameters.empty()) return "none";
    std::string out;
    for (size_t i = 0; i < parameters.size(); ++i) {
        if (i) out += "|";
        const auto& parameter = parameters[i];
        out += parameter.semanticName + std::to_string(parameter.semanticIndex) +
               ":" + std::to_string(parameter.systemValueType) + ":" +
               std::to_string(parameter.componentType) + "/" +
               std::to_string(parameter.mask) + "/" +
               std::to_string(parameter.readWriteMask) + "@" +
               std::to_string(parameter.register_);
    }
    return out;
}

void LogPsoDebugMessages(ID3D12InfoQueue* infoQueue, UINT64 firstMessage) {
    static std::atomic<uint32_t> s_psoInfoQueueDumps{0};
    const uint32_t n = s_psoInfoQueueDumps.fetch_add(1) + 1;
    if (n > 4) return;
    if (!infoQueue) {
        MCLA_LOG_WARN("PC-PSO-D3D12-INFO #{} unavailable; enable "
                      "MCLA_D3D12_DEBUG_LAYER=1 before starting the process",
                      n);
        return;
    }

    const UINT64 messageCount =
        infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
    if (messageCount <= firstMessage) {
        MCLA_LOG_WARN("PC-PSO-D3D12-INFO #{} no new debug-layer messages "
                      "followed CreateGraphicsPipelineState",
                      n);
        return;
    }

    constexpr UINT64 kMaxMessages = 8;
    const UINT64 lastMessage =
        std::min(messageCount, firstMessage + kMaxMessages);
    for (UINT64 i = firstMessage; i < lastMessage; ++i) {
        SIZE_T messageBytes = 0;
        const HRESULT sizeHr =
            infoQueue->GetMessage(i, nullptr, &messageBytes);
        if (messageBytes < sizeof(D3D12_MESSAGE)) {
            MCLA_LOG_WARN("PC-PSO-D3D12-INFO #{} message={} size-query-hr=0x{:08X} "
                          "returned an invalid message size {}",
                          n, i, static_cast<uint32_t>(sizeHr), messageBytes);
            continue;
        }

        std::vector<uint64_t> storage(
            (messageBytes + sizeof(uint64_t) - 1) / sizeof(uint64_t));
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        const HRESULT messageHr =
            infoQueue->GetMessage(i, message, &messageBytes);
        if (FAILED(messageHr)) {
            MCLA_LOG_WARN("PC-PSO-D3D12-INFO #{} message={} retrieval-hr=0x{:08X}",
                          n, i, static_cast<uint32_t>(messageHr));
            continue;
        }

        MCLA_LOG_WARN("PC-PSO-D3D12-INFO #{} message={} id={} severity={} {}",
                      n, i, static_cast<uint32_t>(message->ID),
                      static_cast<uint32_t>(message->Severity),
                      message->pDescription ? message->pDescription : "");
    }
    if (messageCount > lastMessage) {
        MCLA_LOG_WARN("PC-PSO-D3D12-INFO #{} omitted {} additional messages",
                      n, messageCount - lastMessage);
    }
}

void ProbeFailedPsoDescriptor(
    ID3D12Device* device, DxcRuntime& dxc,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& original,
    const std::vector<uint8_t>& vsDxil,
    const std::vector<uint8_t>& psDxil) {
    static std::atomic<uint32_t> s_psoDescriptorProbes{0};
    const uint32_t n = s_psoDescriptorProbes.fetch_add(1) + 1;
    if (n != 1) return;

    MCLA_LOG_WARN("PC-PSO-FAIL-DESC #{} rtCount={} rt0={} dsv={} samples={}/{} "
                  "topologyType={} inputElements={} rootSignature={}",
                  n, original.NumRenderTargets,
                  static_cast<uint32_t>(original.RTVFormats[0]),
                  static_cast<uint32_t>(original.DSVFormat),
                  original.SampleDesc.Count, original.SampleDesc.Quality,
                  static_cast<uint32_t>(original.PrimitiveTopologyType),
                  original.InputLayout.NumElements,
                  original.pRootSignature ? 1u : 0u);
    const UINT inputCount = std::min(original.InputLayout.NumElements, 8u);
    for (UINT i = 0; i < inputCount; ++i) {
        const D3D12_INPUT_ELEMENT_DESC& input =
            original.InputLayout.pInputElementDescs[i];
        MCLA_LOG_WARN("PC-PSO-FAIL-INPUT #{} index={} semantic={}{} format={} "
                      "slot={} offset={} class={} step={}",
                      n, i, input.SemanticName ? input.SemanticName : "",
                      input.SemanticIndex, static_cast<uint32_t>(input.Format),
                      input.InputSlot, input.AlignedByteOffset,
                      static_cast<uint32_t>(input.InputSlotClass),
                      input.InstanceDataStepRate);
    }

    std::vector<DxcRuntime::SignatureParameter> vsInputs, vsOutputs;
    std::vector<DxcRuntime::SignatureParameter> psInputs, psOutputs;
    std::string vsError, psError;
    const bool vsSignatureOk =
        dxc.ReflectSignature(vsDxil, vsInputs, vsOutputs, vsError);
    const bool psSignatureOk =
        dxc.ReflectSignature(psDxil, psInputs, psOutputs, psError);
    MCLA_LOG_WARN("PC-PSO-SIGNATURE #{} vsOk={} vsInputs={} vsOutputs={} "
                  "psOk={} psInputs={} psOutputs={} vsError={} psError={}",
                  n, vsSignatureOk ? 1u : 0u, JoinSignature(vsInputs),
                  JoinSignature(vsOutputs), psSignatureOk ? 1u : 0u,
                  JoinSignature(psInputs), JoinSignature(psOutputs),
                  vsError.empty() ? "none" : vsError,
                  psError.empty() ? "none" : psError);

    auto probe = [&](const char* variant,
                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
        Microsoft::WRL::ComPtr<ID3D12PipelineState> testPso;
        const HRESULT hr =
            device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&testPso));
        MCLA_LOG_WARN("PC-PSO-PROBE #{} variant={} hr=0x{:08X} created={}",
                      n, variant, static_cast<uint32_t>(hr),
                      testPso ? 1u : 0u);
    };

    PipelineState baseline = {};
    baseline.sampleCount = original.SampleDesc.Count;
    ApplyBaselineD3D12State(baseline);

    auto desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    probe("baseline-raster", desc);
    desc = original;
    desc.BlendState = baseline.d3d12.blend;
    probe("baseline-blend", desc);
    desc = original;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    probe("baseline-depth", desc);
    desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    desc.BlendState = baseline.d3d12.blend;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    probe("baseline-states", desc);
    desc = original;
    desc.InputLayout = {nullptr, 0};
    probe("empty-input-layout", desc);

    constexpr char kProbeVs[] =
        "struct V { float4 p : SV_Position; float4 t1 : TEXCOORD1; };"
        "V main(uint id : SV_VertexID) { V o; o.p=float4(0,0,0,1); "
        "o.t1=0; return o; }";
    constexpr char kProbeVsExtraOutput[] =
        "struct V { float4 p : SV_Position; float4 t0 : TEXCOORD0; "
        "float4 t1 : TEXCOORD1; };"
        "V main(uint id : SV_VertexID) { V o; o.p=float4(0,0,0,1); "
        "o.t0=0; o.t1=0; return o; }";
    constexpr char kProbeVsReorderedExtraOutput[] =
        "struct V { float4 p : SV_Position; float4 t1 : TEXCOORD1; "
        "float4 t0 : TEXCOORD0; };"
        "V main(uint id : SV_VertexID) { V o; o.p=float4(0,0,0,1); "
        "o.t1=0; o.t0=0; return o; }";
    constexpr char kProbePs[] =
        "float4 main() : SV_Target0 { return float4(1,0,1,1); }";
    constexpr char kProbePsWithUnusedInput[] =
        "float4 main(float4 p : SV_Position, float4 t0 : TEXCOORD0, "
        "float4 t1 : TEXCOORD1) : SV_Target0 { return t1; }";
    std::vector<uint8_t> probeVs, probeVsExtraOutput,
        probeVsReorderedExtraOutput, probePs, probePsWithUnusedInput;
    std::string compileError;
    const bool probeVsCompiled = dxc.Compile(
        kProbeVs, "main", DxcRuntime::kVertexProfile, probeVs, compileError, false);
    if (!probeVsCompiled) {
        MCLA_LOG_WARN("PC-PSO-PROBE #{} variant=simple-vs-compile failed={}",
                      n, compileError);
        return;
    }
    if (!dxc.Compile(kProbeVsExtraOutput, "main", DxcRuntime::kVertexProfile,
                     probeVsExtraOutput, compileError, false)) {
        MCLA_LOG_WARN("PC-PSO-PROBE #{} variant=simple-vs-extra-output-compile "
                      "failed={}",
                      n, compileError);
        return;
    }
    if (!dxc.Compile(kProbeVsReorderedExtraOutput, "main",
                     DxcRuntime::kVertexProfile,
                     probeVsReorderedExtraOutput, compileError, false)) {
        MCLA_LOG_WARN("PC-PSO-PROBE #{} variant=reordered-extra-output-vs-compile "
                      "failed={}",
                      n, compileError);
        return;
    }
    const bool probePsCompiled = dxc.Compile(
        kProbePs, "main", DxcRuntime::kPixelProfile, probePs, compileError, false);
    if (!probePsCompiled) {
        MCLA_LOG_WARN("PC-PSO-PROBE #{} variant=simple-ps-compile failed={}",
                      n, compileError);
        return;
    }
    if (!dxc.Compile(kProbePsWithUnusedInput, "main",
                     DxcRuntime::kPixelProfile, probePsWithUnusedInput,
                     compileError, false)) {
        MCLA_LOG_WARN("PC-PSO-PROBE #{} variant=extra-input-ps-compile failed={}",
                      n, compileError);
        return;
    }

    desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    desc.BlendState = baseline.d3d12.blend;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    desc.VS = {probeVs.data(), probeVs.size()};
    desc.PS = {probePs.data(), probePs.size()};
    desc.InputLayout = {nullptr, 0};
    probe("simple-shader-pair", desc);

    desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    desc.BlendState = baseline.d3d12.blend;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    desc.PS = {probePs.data(), probePs.size()};
    probe("guest-vs-simple-ps", desc);

    desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    desc.BlendState = baseline.d3d12.blend;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    desc.VS = {probeVs.data(), probeVs.size()};
    desc.InputLayout = {nullptr, 0};
    probe("simple-vs-guest-ps", desc);

    std::vector<DxcRuntime::SignatureParameter> extraVsInputs, extraVsOutputs;
    std::string extraVsError;
    const bool extraVsSignatureOk = dxc.ReflectSignature(
        probeVsExtraOutput, extraVsInputs, extraVsOutputs, extraVsError);
    MCLA_LOG_WARN("PC-PSO-PROBE-SIGNATURE #{} variant=simple-vs-extra-output "
                  "ok={} outputs={} error={}",
                  n, extraVsSignatureOk ? 1u : 0u,
                  JoinSignature(extraVsOutputs),
                  extraVsError.empty() ? "none" : extraVsError);
    desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    desc.BlendState = baseline.d3d12.blend;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    desc.VS = {probeVsExtraOutput.data(), probeVsExtraOutput.size()};
    desc.InputLayout = {nullptr, 0};
    probe("simple-vs-extra-output-guest-ps", desc);

    std::vector<DxcRuntime::SignatureParameter> reorderedVsInputs,
        reorderedVsOutputs;
    std::string reorderedVsError;
    const bool reorderedVsSignatureOk = dxc.ReflectSignature(
        probeVsReorderedExtraOutput, reorderedVsInputs, reorderedVsOutputs,
        reorderedVsError);
    MCLA_LOG_WARN("PC-PSO-PROBE-SIGNATURE #{} "
                  "variant=reordered-extra-output-vs ok={} outputs={} error={}",
                  n, reorderedVsSignatureOk ? 1u : 0u,
                  JoinSignature(reorderedVsOutputs),
                  reorderedVsError.empty() ? "none" : reorderedVsError);
    desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    desc.BlendState = baseline.d3d12.blend;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    desc.VS = {probeVsReorderedExtraOutput.data(),
               probeVsReorderedExtraOutput.size()};
    desc.InputLayout = {nullptr, 0};
    probe("reordered-extra-output-vs-guest-ps", desc);

    std::vector<DxcRuntime::SignatureParameter> extraPsInputs, extraPsOutputs;
    std::string extraPsError;
    const bool extraPsSignatureOk = dxc.ReflectSignature(
        probePsWithUnusedInput, extraPsInputs, extraPsOutputs, extraPsError);
    MCLA_LOG_WARN("PC-PSO-PROBE-SIGNATURE #{} variant=unused-extra-ps-input "
                  "ok={} inputs={} error={}",
                  n, extraPsSignatureOk ? 1u : 0u,
                  JoinSignature(extraPsInputs),
                  extraPsError.empty() ? "none" : extraPsError);
    desc = original;
    desc.RasterizerState = baseline.d3d12.raster;
    desc.BlendState = baseline.d3d12.blend;
    desc.DepthStencilState = baseline.d3d12.depthStencil;
    desc.PS = {probePsWithUnusedInput.data(), probePsWithUnusedInput.size()};
    probe("guest-vs-unused-extra-ps-input", desc);
}

void LogPsoCreateFailed(HRESULT hr, size_t vsDxilBytes, size_t psDxilBytes,
                        size_t gsDxilBytes, bool wantGeomStage,
                        const std::vector<std::string>& unproduced,
                        const std::vector<DxcRuntime::ResourceBinding>& vsBindings,
                        const std::vector<DxcRuntime::ResourceBinding>& psBindings,
                        const StageSemantics& vsOut, const StageSemantics& psIn) {
    static std::atomic<uint32_t> s_psoFail{0};
    const uint32_t n = s_psoFail.fetch_add(1) + 1;
    if (!(n <= 4 || (n % 200) == 0)) return;
    char hrText[16] = {};
    std::snprintf(hrText, sizeof(hrText), "0x%08lX", static_cast<unsigned long>(hr));
    MCLA_LOG_WARN("PC-PSO-CREATE-FAILED #{}: hr={} vsDxil={} psDxil={} gsDxil={} "
                  "geomStage={} psInputs={} vsOutputs={} unproduced={} "
                  "vsBindings={} psBindings={} -- "
                  "CreateGraphicsPipelineState rejected the pipeline after "
                  "successful shader compilation. unproduced is a name-only "
                  "signature check, not a complete diagnosis; use "
                  "PC-PSO-D3D12-INFO for debug-layer details when available.",
                  n, hrText, vsDxilBytes, psDxilBytes,
                  wantGeomStage ? gsDxilBytes : 0, wantGeomStage ? 1 : 0,
                  JoinNames(psIn.names), JoinNames(vsOut.names),
                  JoinNames(unproduced), JoinBindings(vsBindings),
                  JoinBindings(psBindings));
}

std::atomic<int64_t> g_pcCompileNs{0}, g_pcCompileMaxNs{0}, g_pcWaitNs{0}, g_pcWaitMaxNs{0};
std::atomic<uint32_t> g_pcCompiles{0}, g_pcWaits{0}, g_pcNonGeomFallbacks{0}, g_pcDeferred{0};
int64_t PcNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
void PcAdd(std::atomic<int64_t>& sum, std::atomic<int64_t>& mx, std::atomic<uint32_t>& n, int64_t ns) {
    sum.fetch_add(ns, std::memory_order_relaxed);
    n.fetch_add(1, std::memory_order_relaxed);
    int64_t c = mx.load(std::memory_order_relaxed);
    while (ns > c && !mx.compare_exchange_weak(c, ns, std::memory_order_relaxed)) {}
}

}

std::string PerfPsoRow() {
    const uint32_t nc = g_pcCompiles.exchange(0), nw = g_pcWaits.exchange(0);
    const uint32_t nf = g_pcNonGeomFallbacks.exchange(0), nd = g_pcDeferred.exchange(0);
    const int64_t cns = g_pcCompileNs.exchange(0), cmx = g_pcCompileMaxNs.exchange(0);
    const int64_t wns = g_pcWaitNs.exchange(0), wmx = g_pcWaitMaxNs.exchange(0);
    return "psoWorker[compiles=" + std::to_string(nc) + " totMs=" + std::to_string(cns / 1000000) +
           " maxMs=" + std::to_string(cmx / 1000000) + "] psoWait[n=" + std::to_string(nw) +
           " totMs=" + std::to_string(wns / 1000000) + " maxMs=" + std::to_string(wmx / 1000000) +
           "] nonGeomFallback=" + std::to_string(nf) + " psoDeferred=" + std::to_string(nd) + " ";
}

static bool CompileDxilCached(const DxcRuntime& dxc, const std::string& hlsl, const char* profile,
                              std::vector<uint8_t>& dxil, std::string& error) {
    static std::atomic<uint32_t> s_mcscHits{0};
    static std::atomic<uint32_t> s_dxilDiskHits{0};
    static std::atomic<uint32_t> s_dxcCompiles{0};
    static std::atomic<uint32_t> s_dxcFailures{0};

    auto LogStats = [](uint32_t total) {
        if (total <= 4 || total % 200 == 0) {
            MCLA_LOG_INFO("[SHADER-CACHE-STATS] total={} mcsc_hits={} dxil_disk_hits={} dxc_compiles={} dxc_failed={}",
                          total, s_mcscHits.load(std::memory_order_relaxed),
                          s_dxilDiskHits.load(std::memory_order_relaxed),
                          s_dxcCompiles.load(std::memory_order_relaxed),
                          s_dxcFailures.load(std::memory_order_relaxed));
        }
    };

    if (dxc.TryLookupPrecompiledDxil(hlsl, "main", profile, true, dxil)) {
        const uint32_t hits = s_mcscHits.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint32_t total = hits + s_dxilDiskHits.load(std::memory_order_relaxed) +
                               s_dxcCompiles.load(std::memory_order_relaxed);
        LogStats(total);
        return true;
    }

    static const bool s_noDxilDiskCache = [] {
        const char* e1 = std::getenv("MCLA_NO_DXIL_DISK_CACHE");
        const char* e2 = std::getenv("MCLA_NO_DXIL_CACHE");
        return (e1 && e1[0] == '1') || (e2 && e2[0] == '1');
    }();

    uint64_t h = 14695981039346656037ull;
    for (const char* c = profile; *c; ++c) h = (h ^ uint8_t(*c)) * 1099511628211ull;
    for (const char c : hlsl) h = (h ^ uint8_t(c)) * 1099511628211ull;
    const uint64_t len = hlsl.size(), h2 = std::hash<std::string>{}(hlsl);
    const std::string path = ResolveDxilCachePath(h, profile);

    if (!s_noDxilDiskCache) {
        if (std::ifstream in{path, std::ios::binary}) {
            uint64_t hdr[3] = {};
            if (in.read(reinterpret_cast<char*>(hdr), sizeof hdr) && hdr[0] == 0x31434C4958440000ull &&
                hdr[1] == len && (hdr[2] == h2 || hdr[2] == HashShaderBytecode(hlsl))) {
                dxil.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                if (!dxil.empty()) {
                    const uint32_t hits = s_dxilDiskHits.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (hits <= 2 || hits % 500 == 0) {
                        MCLA_LOG_INFO("DXIL-CACHE hit#{} {}", hits, path);
                    }
                    const uint32_t total = s_mcscHits.load(std::memory_order_relaxed) + hits +
                                           s_dxcCompiles.load(std::memory_order_relaxed);
                    LogStats(total);
                    return true;
                }
            }
        }
    }

    const bool compiled = dxc.Compile(hlsl, "main", profile, dxil, error, true, false);
    if (!compiled) {
        s_dxcFailures.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const uint32_t compiles = s_dxcCompiles.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t total = s_mcscHits.load(std::memory_order_relaxed) +
                           s_dxilDiskHits.load(std::memory_order_relaxed) + compiles;
    LogStats(total);

    if (!s_noDxilDiskCache) {
        std::error_code ec;
        const std::filesystem::path parentDir = std::filesystem::path(path).parent_path();
        if (!parentDir.empty()) std::filesystem::create_directories(parentDir, ec);
        const std::string tmp = fmt::format("{}.{}.{}.tmp", path, GetCurrentProcessId(), GetCurrentThreadId());
        {
            std::ofstream out{tmp, std::ios::binary | std::ios::trunc};
            const uint64_t hdr[3] = {0x31434C4958440000ull, len, h2};
            out.write(reinterpret_cast<const char*>(hdr), sizeof hdr);
            out.write(reinterpret_cast<const char*>(dxil.data()), static_cast<std::streamsize>(dxil.size()));
            if (!out) return true;
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec) std::filesystem::remove(tmp, ec);
    }
    return true;
}

void PipelineCache::WorkerLoop(Microsoft::WRL::ComPtr<ID3D12Device> device,
                               Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature) {  mcla::diag::NameThisThread("pso-worker");

    DxcRuntime dxc;
    bool dxcLoaded = false;

    bool dxcDead = false;

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        ++activeWorkers_;
    }

    while (true) {
        CompileTask task;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCv_.wait(lock, [this] { return stopWorker_ || !taskQueue_.empty(); });
            if (stopWorker_ && taskQueue_.empty()) {

                --activeWorkers_;
                return;
            }
            if (taskQueue_.empty()) continue;
            task = std::move(taskQueue_.front());
            taskQueue_.pop();
        }

        struct FinishCompileTask {
            PipelineCache* self;
            PipelineKey key;
            int64_t t0;
            ~FinishCompileTask() {
                PcAdd(g_pcCompileNs, g_pcCompileMaxNs, g_pcCompiles, PcNowNs() - t0);
                std::lock_guard<std::mutex> lock(self->queueMutex_);
                self->inflightFutures_.erase(key);
            }
        } finishTask{this, task.key, PcNowNs()};

        auto failTask = [&](uint32_t reason, const char* detail, bool cacheFailure = true) {
            RefuseOnce(task.key, reason, "pipeline_cache.cpp:WorkerLoop", detail);
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (cacheFailure) RecordFailedKeyLocked(task.key);
            }
            task.promise.set_value(nullptr);
        };

        if (!device) {
            failTask(kRefuseNoDevice, "worker has no ID3D12Device (StartWorker device was null)", false);
            continue;
        }
        if (!rootSignature) {

            failTask(kRefuseNoRootSignature,
                     "StartWorker was given no root signature; refusing to fabricate one");
            continue;
        }

        if (task.vsHlsl.empty()) {
            failTask(kRefuseEmptyHlsl, "no translated HLSL for a stage");
            continue;
        }
        if (task.inputLayout.empty()) {
            failTask(kRefuseEmptyInputLayout, "no input layout for a VS-bearing pipeline");
            continue;
        }
        if (task.key.refuseMask != kRefuseNone) {
            failTask(task.key.refuseMask, "key carries a refusal from ComputePipelineKey");
            continue;
        }
        if (HashInputLayout(task.inputLayout) != task.key.inputLayoutHash) {

            failTask(kRefuseLayoutDeclHashMismatch,
                     "input layout changed after ComputePipelineKeyForLayout");
            continue;
        }

        if (!dxcLoaded && !dxcDead) {
            std::string usedDir, error;
            if (!dxc.Load("", usedDir, error)) {
                dxcDead = true;
                dxcUnavailable_.store(true, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(statsMutex_);
                    ++stats_.dxcUnavailable;
                }

                std::fprintf(stderr,
                             "PipelineCache: FATAL no DXC runtime -- %s. New pipelines cannot "
                             "compile until the worker restarts with a valid DXC pair. Set "
                             "MCLA_DXC_DIR to a directory holding dxil.dll + dxcompiler.dll, "
                             "or place them beside mcla.exe (see dxc_runtime.h).\n",
                             error.c_str());
                std::fflush(stderr);
                failTask(kRefuseNoDevice, "DXC runtime unavailable (see the FATAL line above)", false);
                continue;
            }
            dxcLoaded = true;
            std::fprintf(stderr, "PipelineCache: DXC runtime loaded from %s\n", usedDir.c_str());
        }
        if (dxcDead) {
            failTask(kRefuseNoDevice, "DXC runtime unavailable (latched)", false);
            continue;
        }

        std::vector<uint8_t> vsDxil, psDxil;
        std::string error;

        if (!CompileDxilCached(dxc, task.vsHlsl, DxcRuntime::kVertexProfile, vsDxil, error)) {
            {
                std::lock_guard<std::mutex> lock(statsMutex_);
                ++stats_.compileFailures;
            }
            RefuseOnce(task.key, kRefuseEmptyHlsl, "pipeline_cache.cpp:WorkerLoop(vs)",
                       error.c_str());
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                RecordFailedKeyLocked(task.key);
            }
            task.promise.set_value(nullptr);
            continue;
        }

        {
            static const uint64_t s_dumpPsHash = [] {
                const char* e = std::getenv("MCLA_DUMP_PS_HASH");
                return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
            }();
            if (s_dumpPsHash != 0 && task.key.psHash == s_dumpPsHash) {
                static std::mutex dumpMutex;
                std::lock_guard<std::mutex> lock(dumpMutex);
                std::error_code ec; std::filesystem::create_directories("ps_hlsl", ec);
                char fn[128];
                std::snprintf(fn, sizeof fn, "ps_hlsl/%016llX.ps.hlsl",
                              (unsigned long long)task.key.psHash);
                std::ofstream(fn) << task.psHlsl;
                std::snprintf(fn, sizeof fn, "ps_hlsl/%016llX.vs.hlsl",
                              (unsigned long long)task.key.psHash);
                std::ofstream(fn) << task.vsHlsl;
            }
        }
        {
            static const bool s_dumpShaders = [] {
                const char* e = std::getenv("MCLA_DUMP_SHADERS");
                return e && e[0] == '1';
            }();
            if (s_dumpShaders) {
                static std::mutex s_g4m; static std::set<size_t> s_g4seen;
                const size_t hk = std::hash<std::string>{}(task.vsHlsl + task.psHlsl);
                bool fresh = false;
                { std::lock_guard<std::mutex> lk(s_g4m); if (s_g4seen.size() < 200) fresh = s_g4seen.insert(hk).second; }
                if (fresh) {
                    std::error_code ec; std::filesystem::create_directories("shaders", ec);
                    const std::string base = fmt::format("shaders/pair_{:016X}", static_cast<uint64_t>(hk));
                    std::ofstream(base + "_vs.hlsl") << task.vsHlsl;
                    std::ofstream(base + "_ps.hlsl") << task.psHlsl;
                }
            }
        }
        if (!task.psHlsl.empty() &&
            !CompileDxilCached(dxc, task.psHlsl, DxcRuntime::kPixelProfile, psDxil, error)) {
            {
                std::lock_guard<std::mutex> lock(statsMutex_);
                ++stats_.compileFailures;
            }
            RefuseOnce(task.key, kRefuseEmptyHlsl, "pipeline_cache.cpp:WorkerLoop(ps)",
                       error.c_str());
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                RecordFailedKeyLocked(task.key);
            }
            task.promise.set_value(nullptr);
            continue;
        }

        std::vector<DxcRuntime::ResourceBinding> vsRes, psRes;
        if (!dxc.ReflectBindings(vsDxil, vsRes, error) ||
            (!psDxil.empty() && !dxc.ReflectBindings(psDxil, psRes, error))) {
            std::fprintf(stderr, "PipelineCache: reflection failed: %s\n", error.c_str());
        }
        std::vector<ConstantBankBinding> bindings;
        uint32_t resourceRefusal = kRefuseNone;
        uint32_t badReg = 0, badSpace = 0, maxTexReg = 0;
        uint32_t activeSamplerMask = 0;
        for (const std::vector<DxcRuntime::ResourceBinding>* stage : {&vsRes, &psRes}) {
            for (const auto& res : *stage) {
                if (res.type == DxcRuntime::kSitSampler) {
                    if (res.space_ == 0 && res.register_ < 32u) {
                        activeSamplerMask |= (1u << res.register_);
                    }
                    static const bool s_guestSamplers = [] {
                        const char* e = std::getenv("MCLA_TEMP_GUEST_SAMPLER");
                        return !(e != nullptr && e[0] == '0');
                    }();
                    const uint32_t samplerLimit = s_guestSamplers ? kShaderSamplerCount : (kShaderSamplerRegister + 1u);
                    if (res.register_ >= samplerLimit || res.space_ != 0) {
                        resourceRefusal |= kRefuseSamplerRegister;
                        badReg = res.register_;
                        badSpace = res.space_;
                    }
                    continue;
                }
                if (res.type == DxcRuntime::kSitCbuffer) {
                    const ConstantBankBinding b =
                            ResolveConstantBankBinding(DxcRuntime::CbvBinding{
                                res.register_, res.space_, res.byteSize, res.firstVariableRegister});
                    if (!b.valid) {
                        resourceRefusal |= kRefuseNoRootSignature;
                    } else {
                        bindings.push_back(b);
                    }
                    continue;
                }

                if (res.type == DxcRuntime::kSitTexture ||
                    res.type == DxcRuntime::kSitStructuredBuffer ||
                    res.type == DxcRuntime::kSitByteAddressBuffer) {

                    if (res.type == DxcRuntime::kSitByteAddressBuffer && res.space_ == 1 && res.register_ == 0)
                        continue;
                    maxTexReg = std::max(maxTexReg, res.register_);
                    if (res.space_ != 0 || res.register_ >= kShaderTextureSlotCount) {
                        resourceRefusal |= kRefuseOverTextureSlots;
                        badReg = res.register_; badSpace = res.space_;
                    }
                }
            }
        }
        if (maxTexReg >= 16u)
            MCLA_LOG_WARN("PSO-TEX-HIGH-SLOT vs={:016X} ps={:016X} maxTexRegister={} refused={}",
                          task.key.vsHash, task.key.psHash, maxTexReg, resourceRefusal != kRefuseNone ? 1 : 0);
        if (resourceRefusal != kRefuseNone) {
            static char s_detail[160];
            const char regPrefix = (resourceRefusal & kRefuseSamplerRegister) &&
                                           !(resourceRefusal & kRefuseOverTextureSlots)
                                       ? 's'
                                       : 't';
            std::snprintf(s_detail, sizeof(s_detail),
                          "reflected resource is outside the shared root signature (t0..t%u, b0, s0..s%u / s0): register %c%u space %u",
                          kShaderTextureSlotCount - 1u, kShaderSamplerCount - 1u, regPrefix, badReg, badSpace);
            failTask(resourceRefusal, s_detail);
            continue;
        }

        {
            static std::atomic<uint32_t> s_sigDiag{0};
            const uint32_t sd = s_sigDiag.fetch_add(1) + 1;
            if (sd <= 4) {
                std::vector<DxcRuntime::SignatureParameter> vsIn, vsOut, psIn, psOut;
                std::string sigErr;
                const bool vsSigOk = dxc.ReflectSignature(vsDxil, vsIn, vsOut, sigErr);
                const bool psSigOk = dxc.ReflectSignature(psDxil, psIn, psOut, sigErr);
                MCLA_LOG_WARN("PC-PSO-SIG #{} keyVsHash={:016X} vsSigOk={} vsIn=[{}] vsOut=[{}] "
                              "psSigOk={} psIn=[{}] psOut=[{}] vsHasVsuv={} psHasUvvis={}",
                              sd, task.key.vsHash, vsSigOk ? 1u : 0u,
                              JoinSignature(vsIn), JoinSignature(vsOut),
                              psSigOk ? 1u : 0u, JoinSignature(psIn),
                              JoinSignature(psOut),
                              task.vsHlsl.find("0.9922") != std::string::npos ? 1u : 0u,
                              task.psHlsl.find("frac(r0") != std::string::npos ? 1u : 0u);
            }
        }

        if (bindings.empty()) {
            bindings.push_back(ResolveConstantBankBinding(
                DxcRuntime::CbvBinding{kShaderConstantRootRegister, 0, 0, 0}));
        }

        std::vector<uint8_t> gsDxil;
        const bool wantGeomStage = task.key.state.geometryStage != kGeomStageNone;
        if (wantGeomStage) {

            if (!geometryStageSupported_) {
                static std::atomic<uint32_t> s_noGs = {};
                const uint32_t n = s_noGs.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0)
                    MCLA_LOG_WARN("PC-RECT-GS-UNSUPPORTED #{}: this device was "
                                  "measured below the feature level a geometry "
                                  "stage requires (11_0), so the rectangle draw is "
                                  "REFUSED, not drawn unexpanded",
                                  n);
                failTask(kRefuseGeometryStageUnsupported,
                         "pipeline_cache.cpp:WorkerLoop(gs): device measured "
                         "without geometry-stage support");
                continue;
            }
            if (task.key.state.geometryStage != kGeomStageRectangleList) {

                failTask(kRefuseGeometryStageUnsupported,
                         "pipeline_cache.cpp:WorkerLoop(gs): unknown geometry stage");
                continue;
            }
            const std::string gsHlsl =
                BuildRectangleGeometryShaderHlsl(task.vsHlsl,
                                                 "pipeline_cache.cpp:WorkerLoop(gs)");
            if (gsHlsl.empty()) {
                {
                    std::lock_guard<std::mutex> lock(statsMutex_);
                    ++stats_.geomStageUnbuildable;
                }
                failTask(kRefuseGeometryShaderUnbuildable,
                         "pipeline_cache.cpp:WorkerLoop(gs): stage HLSL not derivable "
                         "from the translated VS output signature");
                continue;
            }
            std::string gsError;

            if (!dxc.Compile(gsHlsl, "main", kGeometryProfile, gsDxil, gsError, true)) {
                {
                    std::lock_guard<std::mutex> lock(statsMutex_);
                    ++stats_.geomStageCompileFailed;
                }
                {
                    static std::atomic<uint32_t> s_gsFail = {};
                    const uint32_t n = s_gsFail.fetch_add(1) + 1;
                    if (n <= 4 || (n % 200) == 0)
                        MCLA_LOG_WARN("PC-RECT-GS-COMPILE-FAILED #{}: {} "
                                      "(-- profile {})",
                                      n, gsError, kGeometryProfile);
                }
                failTask(kRefuseGeometryShaderUnbuildable,
                         "pipeline_cache.cpp:WorkerLoop(gs): stage did not compile");
                continue;
            }
        }

        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
        const PipelineState& st = task.key.state;
        {

            psoDesc.pRootSignature = rootSignature.Get();
            psoDesc.VS = { vsDxil.data(), vsDxil.size() };
            psoDesc.PS = { psDxil.empty() ? nullptr : psDxil.data(), psDxil.size() };

            if (wantGeomStage) {
                psoDesc.GS = { gsDxil.data(), gsDxil.size() };
            }
            psoDesc.InputLayout = { task.inputLayout.data(),
                                    static_cast<UINT>(task.inputLayout.size()) };
            switch (st.topology) {
                case 1:  psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; break;
                case 2:  psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT; break;
                default: psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; break;
            }

            UINT numRt = 0;
            for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                psoDesc.RTVFormats[i] = static_cast<DXGI_FORMAT>(st.targetFormats[i]);
                if (psoDesc.RTVFormats[i] != DXGI_FORMAT_UNKNOWN) numRt = i + 1;
            }
            const bool depthOnlyNoPs =
                (numRt == 0) &&
                (static_cast<DXGI_FORMAT>(st.depthStencilFormat) != DXGI_FORMAT_UNKNOWN) &&
                task.psHlsl.empty();
            if (numRt == 0 && !depthOnlyNoPs) {

                RefuseOnce(task.key, kRefusePsoCreateFailed, "pipeline_cache.cpp:WorkerLoop(pso)",
                           "key names no render target format: every entry of "
                           "D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT is "
                           "DXGI_FORMAT_UNKNOWN, so the PSO would declare zero RTs");
                {
                    std::lock_guard<std::mutex> lock(queueMutex_);
                    RecordFailedKeyLocked(task.key);
                }
                task.promise.set_value(nullptr);
                continue;
            }
            psoDesc.NumRenderTargets = numRt;
            psoDesc.DSVFormat = static_cast<DXGI_FORMAT>(st.depthStencilFormat);
            psoDesc.SampleDesc.Count = st.sampleCount ? st.sampleCount : 1;
            psoDesc.SampleMask = UINT_MAX;
            psoDesc.RasterizerState = st.d3d12.raster;
            psoDesc.BlendState = st.d3d12.blend;
            if (task.psHlsl.empty())
                for (auto& rt : psoDesc.BlendState.RenderTarget) rt.RenderTargetWriteMask = 0;
            psoDesc.DepthStencilState = st.d3d12.depthStencil;
            if (psoDesc.DSVFormat == DXGI_FORMAT_UNKNOWN &&
                psoDesc.DepthStencilState.DepthEnable) {

                RefuseOnce(task.key, kRefusePsoCreateFailed, "pipeline_cache.cpp:WorkerLoop(pso)",
                           "key state has DepthEnable=TRUE with DSVFormat="
                           "DXGI_FORMAT_UNKNOWN, which D3D12 forbids; DerivePipelineState "
                           "folds this together, so the state was hand-built");
                {
                    std::lock_guard<std::mutex> lock(queueMutex_);
                    RecordFailedKeyLocked(task.key);
                }
                task.promise.set_value(nullptr);
                continue;
            }

            Microsoft::WRL::ComPtr<ID3D12InfoQueue> infoQueue;
            (void)device.As(&infoQueue);
            const UINT64 firstInfoQueueMessage =
                infoQueue
                    ? infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter()
                    : 0;
            HRESULT hr = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso));
            if (FAILED(hr) || !pso) {
                {
                    std::lock_guard<std::mutex> lock(statsMutex_);
                    ++stats_.compileFailures;

                    if (wantGeomStage) ++stats_.geomStageCompileFailed;
                }

                const StageSemantics vsOut = CollectSemantics(task.vsHlsl, true);
                const StageSemantics psIn = CollectSemantics(task.psHlsl, false);

                const std::vector<std::string> unproduced =
                    UnproducedPixelInputs(vsOut, psIn);
                ProbeFailedPsoDescriptor(device.Get(), dxc, psoDesc,
                                         vsDxil, psDxil);
                LogPsoCreateFailed(hr, vsDxil.size(), psDxil.size(), gsDxil.size(),
                                   wantGeomStage, unproduced, vsRes, psRes,
                                   vsOut, psIn);
                LogPsoDebugMessages(infoQueue.Get(), firstInfoQueueMessage);

                char detail[768] = {};
                if (unproduced.empty()) {
                    std::snprintf(detail, sizeof(detail),
                                  "CreateGraphicsPipelineState failed hr=0x%08lX; the "
                                  "VS output set and the PS input set both read as "
                                  "linkable, so the link is not the cause and the "
                                  "descriptor or the device is -- see "
                                  "PC-PSO-CREATE-FAILED",
                                  static_cast<unsigned long>(hr));
                } else {
                    std::snprintf(detail, sizeof(detail),
                                  "CreateGraphicsPipelineState failed hr=0x%08lX; "
                                  "pixel-shader input(s) with no producing output: "
                                  "%s (psInputs=%s vsOutputs=%s). Read "
                                  "PC-PSO-CREATE-FAILED",
                                  static_cast<unsigned long>(hr),
                                  JoinNames(unproduced).c_str(),
                                  JoinNames(psIn.names).c_str(),
                                  JoinNames(vsOut.names).c_str());
                }
                RefuseOnce(task.key, kRefusePsoCreateFailed,
                           "pipeline_cache.cpp:WorkerLoop(pso)", detail);
                {
                    std::lock_guard<std::mutex> lock(queueMutex_);
                    RecordFailedKeyLocked(task.key);
                }
                task.promise.set_value(nullptr);
                continue;
            }
        }

        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            if (st.flags & kStateFlagUnmeasuredDepth) ++stats_.unmeasuredDepthState;
            if (st.flags & kStateFlagUnmeasuredBlend) ++stats_.unmeasuredBlendState;

            if (wantGeomStage) ++stats_.geomStageCreated;
        }

        Insert(task.key, pso, activeSamplerMask, PrewarmSource::kLive);
        task.promise.set_value(pso);
        const int64_t readyNs = task.queuedAtNs ? PcNowNs() : 0;
        const bool saved = AppendPsoDescription(task, vsDxil, psDxil, gsDxil, vsRes, psRes,
                                                bindings, psoDesc, rootSignatureHash_);
        if (readyNs) {
            const int64_t persistedNs = PcNowNs();
            if (persistedNs - task.queuedAtNs >= 16000000) {
                MCLA_LOG_ERROR("PERF-PSO-READY key={:016X} queueUs={} compileUs={} persistUs={} saved={}",
                               HashPipelineKey(task.key), (finishTask.t0 - task.queuedAtNs) / 1000,
                               (readyNs - finishTask.t0) / 1000, (persistedNs - readyNs) / 1000, saved);
            }
        }
    }
}

constexpr int kRectGsMaxVertexCount = 6;

static_assert(kRectGsMaxVertexCount <= 1024,
              "rectangle GS emits more vertices than the D3D12 required ceiling");

namespace {

void RefuseGeometryShader(const char* caller, const char* what, uint32_t mask) {
    static std::atomic<uint32_t> s_unbuildable = {};
    const uint32_t n = s_unbuildable.fetch_add(1) + 1;
    if (n <= 8 || (n % 200) == 0)
        MCLA_LOG_WARN("PC-RECT-GS-REFUSED #{} [{}] {}: no geometry stage will be "
                      "bound for this pipeline; the rectangle draw is refused, "
                      "not drawn unexpanded",
                      n, caller ? caller : "?", what);
    (void)mask;
}
}

std::string BuildRectangleGeometryShaderHlsl(std::string_view vsHlsl,
                                             const char* caller) {

    std::vector<uint32_t> interp;
    bool sawPosition = false;
    {
        static constexpr const char* kPos = "out float4 oPos : SV_Position";
        sawPosition = vsHlsl.find(kPos) != std::string_view::npos;
        static constexpr const char* kPrefix = "out float4 oTexCoord";
        size_t pos = 0;
        while (true) {
            const size_t hit = vsHlsl.find(kPrefix, pos);
            if (hit == std::string_view::npos) break;

            size_t p = hit + std::strlen(kPrefix);
            uint32_t n = 0;
            bool digits = false;
            while (p < vsHlsl.size() && vsHlsl[p] >= '0' && vsHlsl[p] <= '9') {
                n = n * 10u + static_cast<uint32_t>(vsHlsl[p] - '0');
                ++p;
                digits = true;
            }
            if (!digits) {
                RefuseGeometryShader(caller, "oTexCoord export with no index",
                                     kRefuseGeometryShaderUnbuildable);
                return std::string();
            }

            const std::string want = " : TEXCOORD" + std::to_string(n);
            if (vsHlsl.compare(p, want.size(), want) != 0) {
                RefuseGeometryShader(caller, "interpolator semantic is not TEXCOORD<n>",
                                     kRefuseGeometryShaderUnbuildable);
                return std::string();
            }
            for (uint32_t prior : interp) {
                if (prior == n) {
                    RefuseGeometryShader(caller, "duplicate interpolator index",
                                         kRefuseGeometryShaderUnbuildable);
                    return std::string();
                }
            }
            interp.push_back(n);
            pos = p;
        }
    }
    if (!sawPosition) {

        RefuseGeometryShader(caller, "translated VS declares no `out float4 oPos : SV_Position`",
                             kRefuseGeometryShaderUnbuildable);
        return std::string();
    }

    std::string h;
    h.reserve(2048 + interp.size() * 96);
    h +=
        "// F-653: the Xenos rectangle-list expansion, ported from the reference's\n"
        "// own direct3d-12 fallback. Every term below cites where it comes from.\n"
        "//\n"
        "// The reference builds this with a DXBC geometry shader. Where its TWO\n"
        "// transcriptions of this stage disagree -- the d3d12 one at\n"
        "// pipeline_cache.cc:2550-2695 and the vulkan one at\n"
        "// vulkan/pipeline_cache.cc:1406-1669 -- the terms below follow the\n"
        "// VULKAN one, and the block that differs says so at the line. One\n"
        "// structural difference is forced by D3D12 and is named where it\n"
        "// occurs:\n"
        "// difference is forced by D3D12 and is named where it occurs:\n"
        "//   - the reference's OUTPUT TOPOLOGY is a Triangle STRIP of 4\n"
        "//     (pipeline_cache.cc:2302-2303, kTriangleStrip and\n"
        "//     max_output_vertex_count = 4). D3D12 exposes streams rather than a\n"
        "//     strip topology, so this emits into a TriangleStream and closes the\n"
        "//     strip with os.RestartStrip() after the last append, which is the\n"
        "//     direct port of the reference's OpCutStream (pipeline_cache.cc:2694).\n"
        "//     Four appends in one strip: two triangles, (s0,s1,s2) and\n"
        "//     (s2,s1,s3), where s0..s2 are the three guest vertices in the\n"
        "//     order the longest-edge selection below chooses.\n"
        "//     kRectGsMaxVertexCount above is still 6, a legal cap for four appends\n"
        "//     and a mismatch against the reference's 4 -- reported, not changed,\n"
        "//     so this edit moves the rasterisation and nothing else.\n"
        "//\n"
        "// NOT PORTED, AND NOT INVENTED -- both are the reference conditioning on\n"
        "// state this project does not carry, so both are no-ops here rather than\n"
        "// guesses:\n"
        "//   - the point-coordinate output the reference writes 0.0 into\n"
        "//     (pipeline_cache.cc:2632-2634, 2665-2667), gated on\n"
        "//     key.has_point_coordinates. That key field is the guest's\n"
        "//     point-size/kill export 63, which this project's translator\n"
        "//     suppresses outright (shader_translator.cpp:755, \"The 63 write has\n"
        "//     no color output and is suppressed below\"), so the branch is not\n"
        "//     reachable and nothing stands in for it.\n"
        "//   - the clip/cull distance copies (pipeline_cache.cc:2638-2647,\n"
        "//     2675-2692) and the cull test (:2413-2435). This project's\n"
        "//     translated signatures carry no SV_ClipDistance/SV_CullDistance at\n"
        "//     all (shader_translator.cpp:676-681 emits only position and the\n"
        "//     TEXCOORD interpolators), so input_clip_distance_count is 0 and\n"
        "//     those loops are empty in the reference too.\n"
        "struct GSIn {\n"
        "    float4 pos : SV_Position;\n";
    for (uint32_t n : interp)
        h += "    float4 i" + std::to_string(n) + " : TEXCOORD" + std::to_string(n) + ";\n";
    h +=
        "};\n"
        "// GSOut's semantics are the VS's OUTPUT semantics verbatim, which is what\n"
        "// keeps the stage transparent: today the VS output links straight to the\n"
        "// PS input, and a stage that emitted any other name would move the link\n"
        "// from one hop to two and could fail with no diagnostic.\n"
        "struct GSOut {\n"
        "    float4 pos : SV_Position;\n";
    for (uint32_t n : interp)
        h += "    float4 o" + std::to_string(n) + " : TEXCOORD" + std::to_string(n) + ";\n";
    h += "};\n";
    h += "[maxvertexcount(" + std::to_string(kRectGsMaxVertexCount) + ")]\n";
    h += "void main(triangle GSIn v[3], inout TriangleStream<GSOut> os) {\n";
    h +=
        "    // Input is a TRIANGLE of 3 vertices -- pipeline_cache.cc:2300-2301\n"
        "    // (`input_primitive = dxbc::Primitive::kTriangle`,\n"
        "    // `input_primitive_vertex_count = 3`). A rectangle is 3 guest\n"
        "    // vertices; the 4th is generated. primitive_processor.cc:452's\n"
        "    // `primitive_count /= 3` is the console side agreeing.\n"
        "\n"
        "    // Discard the WHOLE primitive if any input position is NaN:\n"
        "    // pipeline_cache.cc:2401-2411. The reference tests it as\n"
        "    // `pos != pos` (OpNE of a register with itself, :2404-2405), which is\n"
        "    // true for every non-NaN and false for NaN, then ORs the results\n"
        "    // together and returns. `isnan` is the same predicate spelled\n"
        "    // directly. The reference's own comment notes NaN may also stand in\n"
        "    // for emulated vertex killing.\n"
        "    if (any(isnan(v[0].pos)) || any(isnan(v[1].pos)) || any(isnan(v[2].pos)))\n"
        "        return;\n"
        "\n"
        "    // Squared lengths of the three edges, into the reference's r0.xyz.\n"
        "    // vulkan/pipeline_cache.cc:1435-1471 reads component 0 and\n"
        "    // component 1 of each edge, which is what dot(e.xy, e.xy) below\n"
        "    // reproduces; the .xyz subtraction yields the same value, the\n"
        "    // swizzle only ever selecting the two components dot() reduces.\n"
        "    //     d12 = ||12||^2   from v2 - v1\n"
        "    //     d20 = ||20||^2   from v0 - v2\n"
        "    //     d01 = ||01||^2   from v1 - v0\n"
        "    // d3d12/pipeline_cache.cc:2579-2595 uses three DIFFERENT component\n"
        "    // pairs -- .xy for edge 12, .yz for 20, .zw for 01 -- because\n"
        "    // OpDP2 reduces components 0 and 1 of whatever its source swizzle\n"
        "    // selected (dxbc.h:1614-1617), so its r0.y and r0.z are NOT these\n"
        "    // numbers. With the guest\'s z=0, w=1 the two sets differ. See the\n"
        "    // note on that below.\n"
        "    float3 e12 = v[2].pos.xyz - v[1].pos.xyz;\n"
        "    float3 e20 = v[0].pos.xyz - v[2].pos.xyz;\n"
        "    float3 e01 = v[1].pos.xyz - v[0].pos.xyz;\n"
        "    float d12 = dot(e12.xy, e12.xy);\n"
        "    float d20 = dot(e20.xy, e20.xy);\n"
        "    float d01 = dot(e01.xy, e01.xy);\n"
        "\n"
        "    // The longest-edge selection. The predicate is the reference's own\n"
        "    // stated meaning: the comment at d3d12/pipeline_cache.cc:2558 says\n"
        "    // \"12 is the longest edge, strip 0123\", :2564 \"20 is the longest\n"
        "    // edge, strip 1203\", :2570 \"01 is the longest edge, strip 2013\".\n"
        "    // vulkan/pipeline_cache.cc:1479-1492 implements exactly that, as\n"
        "    // FOrdGreaterThan(edge12, edge20) && FOrdGreaterThan(edge12,\n"
        "    // edge01) -> 0, else FOrdGreaterThan(edge20, edge01) -> 1 else 2, and\n"
        "    // :1493-1505 rotates it into the other two slots.\n"
        "    //\n"
        "    // F-653 CORRECTION 2026-10-04. Two changes, and the SECOND is the\n"
        "    // one that decides the shape. `order` is now CONSUMED, and the\n"
        "    // comparison is now the vulkan one. Both were measured in the same\n"
        "    // untracked reference snapshot (.research/, gitignored, 0 files in\n"
        "    // HEAD, no recorded provenance), and the two d3d12/vulkan\n"
        "    // transcriptions of this stage disagree:\n"
        "    //\n"
        "    //  1. The d3d12 selection is DEAD. Written to r0.xyz at :2610 and\n"
        "    //     :2619-2620; the LAST line in the whole case (:2550-2695) that\n"
        "    //     touches r0 at all is :2619, so nothing in :2621-2695 reads\n"
        "    //     it. The emit loop indexes with the LITERAL i,\n"
        "    //     `dxbc::Index(0, i)` (:2626), and the fourth vertex is built\n"
        "    //     from the literal 0/1/2 (:2669-2673).\n"
        "    //  2. That d3d12 chain also INVERTS its own comment. :2599-2600\n"
        "    //     computes r0.w = (r0.y < r0.x) = (20 > 12) and :2602-2603\n"
        "    //     r0.x = (r0.z < r0.x) = (01 > 12), so :2605-2606 ANDs them\n"
        "    //     into \"12 is longest\" -- but that is 12 SHORTER than both,\n"
        "    //     the opposite of the comment it implements, and its else\n"
        "    //     arm (:2615-2620) swaps the other two cases as well. So that\n"
        "    //     chain cannot be taken as the statement of the predicate. It\n"
        "    //     is also silent in practice: it is dead, and because it is dead\n"
        "    //     nobody saw the inversion. Its agreement on any one input is\n"
        "    //     incidental -- on the measured draw below it does land on\n"
        "    //     (1,2,0), but it lands on (2,0,1)-needing orders wrongly too\n"
        "    //     (harness negative control).\n"
        "    //  3. The vulkan chain is not inverted and is not dead, and it\n"
        "    //     carries the identical comment block word for word\n"
        "    //     (:1407-1428 vs :2551-2572). So the comment, not the d3d12\n"
        "    //     chain, is the reference\'s own statement of this predicate,\n"
        "    //     and that is what the terms below follow.\n"
        "    //\n"
        "    // EDGE-LENGTH COMPONENTS, because the two files differ here too and\n"
        "    //     it matters for the numbers quoted below. d3d12 takes three\n"
        "    //     DIFFERENT component pairs -- .xy for edge 12, .yz for 20, .zw\n"
        "    //     for 01 (:2579-2595, with OpDP2 reducing components 0 and 1 per\n"
        "    //     dxbc.h:1614-1617); vulkan takes .x and .y for all three\n"
        "    //     (:1443-1461). With the guest\'s z=0, w=1 those give different\n"
        "    //     numbers, so this stage uses VULKAN\'s, matching the terms above.\n"
        "    //\n"
        "    // WHY IT DECIDES THE SHAPE. A rectangle\'s corners satisfy\n"
        "    // A + D = B + C, so which corner is v0 decides whether -v0 + v1 + v2\n"
        "    // closes the fourth corner or shears the quad. With the guest\'s\n"
        "    // MEASURED corners (build/w712.log:7913, VS-INPUT-STREAM #1)\n"
        "    // v0=(-0.5,-0.5) v1=(639.5,-0.5) v2=(639.5,359.5):\n"
        "    //     d12 = 360^2      = 129600\n"
        "    //     d20 = 640^2+360^2 = 539200   <- the longest, so the\n"
        "    //                                diagonal is 20\n"
        "    //     d01 = 640^2      = 409600\n"
        "    // first = 1, so order = (1,2,0) and\n"
        "    //     -v[order.x] + v[order.y] + v[order.z] = -v1 + v2 + v0\n"
        "    //         = (-0.5, 359.5)\n"
        "    // the rectangle\'s fourth corner. The literal 0/1/2 gave\n"
        "    // -v0 + v1 + v2 = (1279.5, 359.5): a parallelogram of the SAME\n"
        "    // AREA and twice the width, which is what w712.log recorded --\n"
        "    // changedPx=230400 and changedRows=360 already right, changedCols=\n"
        "    // 1278 instead of 640.\n"
        "    //\n"
        "    // No constant was moved to get that, and no edge length was\n"
        "    // rescaled: d12/d20/d01 above are dot(e.xy, e.xy) exactly as they\n"
        "    // were before this change. Only the comparison direction and the\n"
        "    // use of the result differ. Harness, which executes THIS emitted\n"
        "    // HLSL rather than a copy of it:\n"
        "    // %TEMP%\\opencode\\gs_rect_harness.py\n"
        "    bool twelveLongest = (d12 > d20) && (d12 > d01);\n"
        "    int first = twelveLongest ? 0 : ((d20 > d01) ? 1 : 2);\n"
        "    int3 order = int3(first, (first + 1) % 3, (first + 2) % 3);\n"
        "\n"
        "    // The fourth vertex: v3 = -v[order.x] + v[order.y] + v[order.z].\n"
        "    // The formula is pipeline_cache.cc:2669-2673 (OpAdd -v0+v1, then\n"
        "    // OpAdd that +v2) and vulkan/pipeline_cache.cc:1609-1627, which is\n"
        "    // the same linear combination over the SAME indices the vulkan\n"
        "    // select chain produced; the d3d12 file applies it to the literals\n"
        "    // 0/1/2 (:2670, :2671, :2673) because its selection is dead. This is\n"
        "    // also the same value as the comment's \"v3 = v0 + (v1 - v0) +\n"
        "    // (v2 - v0)\" at :2559.\n"
        "    // The same linear combination is applied to every interpolator, in\n"
        "    // the reference's r1 scratch register, :2655-2664.\n"
        "    GSOut o3;\n"
        "    o3.pos = v[order.y].pos - v[order.x].pos + v[order.z].pos;\n";
    for (uint32_t n : interp)
        h += "    o3.o" + std::to_string(n) + " = v[order.y].i" + std::to_string(n) +
             " - v[order.x].i" + std::to_string(n) + " + v[order.z].i" +
             std::to_string(n) + ";\n";
    h +=
        "\n"

        "    //\n"
        "    // Each output is built FIELD BY FIELD rather than by assigning the input\n"
        "    // vertex to an output variable. That is not a style choice: GSIn and GSOut\n"
        "    // are distinct struct types and HLSL does NOT implicitly convert between\n"
        "    // them even when their members are identical, so `o = v[0]; ostream.Append(o)`\n"
        "    // is a compile error (\"cannot implicitly convert from 'GSIn' to 'GSOut'\").\n"
        "    // Measured, not assumed: this was written the short way first and the dxc\n"
        "    // check rejected it at every Append site.\n"
        "    GSOut t;\n";

    static constexpr const char* kEmitIndex[4] = {"order.x", "order.y",
                                                  "order.z", nullptr};
    for (int k = 0; k < 4; ++k) {
        const char* idx = kEmitIndex[k];
        if (idx == nullptr) {
            h += "    os.Append(o3);\n";
        } else {
            h += "    t.pos = v[" + std::string(idx) + "].pos;\n";
            for (uint32_t n : interp)
                h += "    t.o" + std::to_string(n) + " = v[" + idx + "].i" +
                     std::to_string(n) + ";\n";
            h += "    os.Append(t);\n";
        }

        if (k == 3)
            h += "    os.RestartStrip();\n";
    }
    h += "}\n";
    return h;
}

void PipelineCache::RecordFailedKeyLocked(const PipelineKey& key) {
    if (failedKeys_.count(key)) return;
    if (failedOrder_.size() >= kMaxFailedKeys && !failedOrder_.empty()) {
        failedKeys_.erase(failedOrder_.front());
        failedOrder_.erase(failedOrder_.begin());
    }
    failedKeys_.insert(key);
    failedOrder_.push_back(key);
    failedCount_.store(static_cast<uint32_t>(failedKeys_.size()), std::memory_order_release);
    failedGeneration_.fetch_add(1, std::memory_order_release);
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> PipelineCache::GetOrCompile(
    const PipelineKey& key,
    const std::string& vsHlsl,
    const std::string& psHlsl,
    const std::vector<D3D12_INPUT_ELEMENT_DESC>& inputLayout,
    const char* caller,
    bool* outCarriesGeometryStage,
    bool isGuestDraw,
    bool* outMapHit,
    bool* outNegativeHit,
    long minimumWaitMs) {
    if (outMapHit) *outMapHit = false;
    if (outNegativeHit) *outNegativeHit = false;

    if (outCarriesGeometryStage) *outCarriesGeometryStage = false;

    statLookups_.fetch_add(1, std::memory_order_relaxed);

    if (key.refuseMask != kRefuseNone) {
        RefuseOnce(key, key.refuseMask, caller,
                   "the key itself says this pipeline cannot be built honestly");
        return nullptr;
    }

    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    {
        std::lock_guard<std::mutex> lock(mapMutex_);
        auto it = map_.find(key);
        static const bool s_noPsoCache = [] { const char* e = std::getenv("MCLA_NO_PSOCACHE"); return e && e[0] == '1'; }();
        if (it != map_.end() && !s_noPsoCache) {
            pso = it->second;
            if (pso) {
                statHits_.fetch_add(1, std::memory_order_relaxed);

                if (outCarriesGeometryStage) {
                    *outCarriesGeometryStage =
                        (key.state.geometryStage == kGeomStageRectangleList);
                }
                if (outMapHit) *outMapHit = true;
                const auto prewarm = prewarmSources_.find(key);
                if (prewarm != prewarmSources_.end()) {
                    const uint64_t n = g_psoCacheCounters.prewarmHits.fetch_add(
                        1, std::memory_order_relaxed) + 1;
                    if (ShouldLogPsoCensus(n)) {
                        MCLA_LOG_INFO("PC-PSO-PREWARM-HIT #{} key={:016X} source={} totalHits={} "
                                      "prewarmFailed={} persistFailed={} -- no psoWait",
                                      n, HashPipelineKey(key),
                                      prewarm->second == PrewarmSource::kSeed ? "seed"
                                          : prewarm->second == PrewarmSource::kVinylPack ? "vinyl" : "user", n,
                                      g_psoCacheCounters.prewarmFailed.load(),
                                      g_psoCacheCounters.persistFailed.load());
                    }
                    if (prewarm->second == PrewarmSource::kVinylPack) {
                        static std::mutex s_vinylHitMutex;
                        static std::unordered_set<uint64_t> s_vinylHitSeen;
                        bool firstVinylHit = false;
                        {
                            std::lock_guard<std::mutex> vlock(s_vinylHitMutex);
                            firstVinylHit = s_vinylHitSeen.insert(HashPipelineKey(key)).second;
                        }
                        if (firstVinylHit)
                            MCLA_LOG_INFO("PC-PSO-VINYL-HIT #0 key={:016X} -- prewarmed vinyl-bake PSO used",
                                          HashPipelineKey(key));
                    }
                }
                return pso;
            }

            map_.erase(it);
            generation_.fetch_add(1, std::memory_order_release);
        }
    }

    statMisses_.fetch_add(1, std::memory_order_relaxed);

    if (failedCount_.load(std::memory_order_acquire) != 0) {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (failedKeys_.count(key)) {
            if (outNegativeHit) *outNegativeHit = true;
            return nullptr;
        }
    }

    if (vsHlsl.empty()) {
        RefuseOnce(key, kRefuseEmptyHlsl, caller,
                   "no translated HLSL; a PSO cannot be compiled from nothing");
        return nullptr;
    }
    if (inputLayout.empty()) {
        RefuseOnce(key, kRefuseEmptyInputLayout, caller,
                   "empty input layout for a pipeline that consumes a VS");
        return nullptr;
    }
    if (HashInputLayout(inputLayout) != key.inputLayoutHash) {
        RefuseOnce(key, kRefuseLayoutDeclHashMismatch, caller,
                   "the layout does not match PipelineKey::inputLayoutHash");
        return nullptr;
    }
    if (!device_) {
        RefuseOnce(key, kRefuseNoDevice, caller, "PipelineCache::StartWorker was never called");
        return nullptr;
    }
    if (!rootSignature_) {
        RefuseOnce(key, kRefuseNoRootSignature, caller,
                   "no root signature: the worker cannot know what the draw will bind");
        return nullptr;
    }

    static const bool skipWithoutDxc = [] {
        const char* rollback = std::getenv("MCLA_NO_PSO_REFUSAL_SHORTCIRCUIT");
        const char* coldFallback = std::getenv("MCLA_NO_PSO_COLD_TEST_REFUSAL");
        const char* nonGeomFallback = std::getenv("MCLA_PSO_NONGEOM_FALLBACK");
        return !(rollback && rollback[0] == '1') &&
               !(coldFallback && coldFallback[0] == '1') &&
               !(nonGeomFallback && nonGeomFallback[0] == '1');
    }();
    if (skipWithoutDxc && dxcUnavailable_.load(std::memory_order_acquire)) {
        const uint64_t skipped = dxcLatchedSkips_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (skipped <= 4 || skipped % 100000 == 0) {
            MCLA_LOG_ERROR("PC-PSO-DXC-LATCHED #{} -- missing DXC; skipping cold compile request", skipped);
        }
        return nullptr;
    }

    if (isGuestDraw) {
        static std::atomic<uint32_t> s_testPsoGuestDraws{0};
        const uint32_t tp = s_testPsoGuestDraws.fetch_add(1) + 1;
        if (tp <= 16 || (tp % 100) == 0) {
            MCLA_LOG_WARN("PC-TESTPSO-GUEST #{} key={} (cold miss: real PSO queued; "
                          "fixed test PSO is not an authorised cold-draw fallback)",
                          tp, key.vsHash);
        }
    }

    std::shared_future<Microsoft::WRL::ComPtr<ID3D12PipelineState>> myFuture;
    bool queuedByMe = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        const auto existing = inflightFutures_.find(key);
        if (existing == inflightFutures_.end() && inflightFutures_.size() >= kMaxInflight) {
            {
                std::lock_guard<std::mutex> slock(statsMutex_);
                ++stats_.saturated;
            }
            RefuseOnce(key, kRefuseQueueSaturated, caller,
                       "compile queue saturated (kMaxInflight=256); no task queued");
            return nullptr;
        }
        if (existing != inflightFutures_.end()) {
            myFuture = existing->second;
            std::lock_guard<std::mutex> slock(statsMutex_);
            ++stats_.inFlightDuplicate;
        } else {
            CompileTask task;
            task.key = key;
            task.vsHlsl = vsHlsl;
            task.psHlsl = psHlsl;
            task.inputLayout = inputLayout;
            myFuture = task.promise.get_future().share();
            queuedByMe = true;
            inflightFutures_.emplace(key, myFuture);
            static const bool traceStages = [] {
                const char* stages = std::getenv("MCLA_PERF_STAGES");
                const char* legacy = std::getenv("MCLA_TEMP_PERF_STAGES");
                return (stages && stages[0] == '1') || (legacy && legacy[0] == '1');
            }();
            if (traceStages) task.queuedAtNs = PcNowNs();
            taskQueue_.push(std::move(task));
            queueCv_.notify_one();
            std::lock_guard<std::mutex> slock(statsMutex_);
            ++stats_.queued;
        }
    }

    if (!queuedByMe && !myFuture.valid()) {
        std::lock_guard<std::mutex> lock(mapMutex_);
        auto it = map_.find(key);
        if (it != map_.end()) {
            if (outCarriesGeometryStage) {
                *outCarriesGeometryStage = (key.state.geometryStage == kGeomStageRectangleList);
            }
            return it->second;
        }
    }

    return WaitForGeomStagePso(key, caller, myFuture,
                               outCarriesGeometryStage, queuedByMe, minimumWaitMs);
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> PipelineCache::WaitForGeomStagePso(
    const PipelineKey& key, const char* caller,
    const std::shared_future<Microsoft::WRL::ComPtr<ID3D12PipelineState>>& fut,
    bool* outCarriesGeometryStage, bool queuedByMe, long minimumWaitMs) {
    if (outCarriesGeometryStage) *outCarriesGeometryStage = false;

    static std::atomic<uint32_t> s_coldRefusals{0};
    static const bool s_allowColdTestFallback = [] {
        const char* e = std::getenv("MCLA_NO_PSO_COLD_TEST_REFUSAL");
        return e && e[0] == '1';
    }();
    const auto getFallback = [this] {
        std::lock_guard<std::mutex> lock(fallbackMutex_);
        return fallbackPso_;
    };
    auto refuseCold = [&](const char* reason) {
        if (s_allowColdTestFallback && key.state.geometryStage == kGeomStageNone)
            return getFallback();
        const uint32_t n = s_coldRefusals.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4 || (n % 200) == 0) {
            MCLA_LOG_WARN("PC-PSO-COLD-REFUSED #{} key={:016X} reason={} total={} "
                          "-- no real PSO; fixed test PSO refused",
                          n, HashPipelineKey(key), reason, n);
        }
        return Microsoft::WRL::ComPtr<ID3D12PipelineState>{};
    };

    static const bool s_nonGeomWait = [] {

        const char* e = std::getenv("MCLA_PSO_NONGEOM_FALLBACK");
        return !(e && e[0] == '1');
    }();
    if (!s_nonGeomWait && key.state.geometryStage == kGeomStageNone) {
        g_pcNonGeomFallbacks.fetch_add(1, std::memory_order_relaxed);
        return getFallback();
    }

    if (!fut.valid()) {
        if (key.state.geometryStage == kGeomStageNone)
            return refuseCold("no-inflight-future");
        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            ++stats_.geomStageWaitFailed;
        }
        RefuseOnce(key, kRefuseGeometryStageUnsupported, caller,
                   "geometry-stage key with no in-flight compile to wait for; "
                   "refused rather than drawn against the GS-less fallback");
        return nullptr;
    }

    bool workerAlive = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        workerAlive = activeWorkers_ != 0;
    }
    if (!workerAlive) {
        if (key.state.geometryStage == kGeomStageNone)
            return refuseCold("worker-not-alive");
        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            ++stats_.geomStageWaitFailed;
        }
        RefuseOnce(key, kRefuseGeometryStageUnsupported, caller,
                   "the compile worker is not running, so this geometry-stage PSO "
                   "will never arrive; refused rather than drawn against the "
                   "GS-less fallback");
        return nullptr;
    }

    static const long s_waitMs = [] {
        const char* e = std::getenv("MCLA_PSO_WAIT_MS");
        return e && *e ? std::strtol(e, nullptr, 10) : 2L;
    }();
    const bool blocking = s_waitMs >= kGeomStageWaitTimeoutMs;
    const long waitMs = blocking ? kGeomStageWaitTimeoutMs :
        std::max(minimumWaitMs, queuedByMe ? s_waitMs : 0L);
    const int64_t waitT0 = PcNowNs();
    auto status = fut.wait_for(std::chrono::milliseconds(waitMs));
    const int64_t waitT1 = PcNowNs();
    PcAdd(g_pcWaitNs, g_pcWaitMaxNs, g_pcWaits, waitT1 - waitT0);
    if (status != std::future_status::ready && !blocking) {
        struct DeferEnt { int64_t first = 0, last = 0; uint32_t n = 0; };
        static std::mutex s_deferMutex;
        static std::unordered_map<uint64_t, DeferEnt> s_defer;
        static uint64_t s_deferTotal = 0;
        static int64_t s_maxSpanNs = 0;
        static uint32_t s_maxPerKey = 0;
        g_pcDeferred.fetch_add(1, std::memory_order_relaxed);
        const uint64_t kh = HashPipelineKey(key);
        std::lock_guard<std::mutex> dl(s_deferMutex);
        DeferEnt& d = s_defer[kh];
        const bool newKey = d.n == 0;
        if (newKey) d.first = waitT1;
        d.last = waitT1;
        ++d.n;
        ++s_deferTotal;
        s_maxSpanNs = std::max(s_maxSpanNs, d.last - d.first);
        s_maxPerKey = std::max(s_maxPerKey, d.n);
        if ((newKey && s_defer.size() <= 400) || (s_deferTotal % 500) == 0)
            MCLA_LOG_ERROR("PSO-DEFER key={:016X} geomStage={} keys={} deferredDraws={} maxPerKey={} maxSpanMs={} "
                           "-- PSO still compiling, draw skipped this time (off: MCLA_PSO_WAIT_MS=2000)",
                           kh, key.state.geometryStage == kGeomStageNone ? 0 : 1, s_defer.size(), s_deferTotal,
                           s_maxPerKey, s_maxSpanNs / 1000000);
        return Microsoft::WRL::ComPtr<ID3D12PipelineState>{};
    }
    if (status != std::future_status::ready) {
        static std::atomic<uint32_t> s_waitTimeout{0};
        const uint32_t n = s_waitTimeout.fetch_add(1) + 1;
        if (n <= 4 || (n % 200) == 0)
            MCLA_LOG_WARN("PC-PSO-WAIT-TIMEOUT #{}: waited {} ms for the "
                          "PSO of key={:016X} and it did not "
                          "arrive. The draw is REFUSED, not drawn against the "
                          "fallback. This is a new marker.",
                          n, static_cast<long>(kGeomStageWaitTimeoutMs),
                          static_cast<unsigned long long>(HashPipelineKey(key)));
        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            ++stats_.geomStageWaitFailed;
        }
        return key.state.geometryStage == kGeomStageNone
                   ? refuseCold("wait-timeout")
                   : Microsoft::WRL::ComPtr<ID3D12PipelineState>{};
    }

    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso = fut.get();
    if (!pso) {

        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            ++stats_.geomStageWaitFailed;
        }
        return key.state.geometryStage == kGeomStageNone
                   ? refuseCold("worker-refused")
                   : Microsoft::WRL::ComPtr<ID3D12PipelineState>{};
    }

    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        ++stats_.geomStageWaited;
    }
    if (outCarriesGeometryStage) {
        *outCarriesGeometryStage = (key.state.geometryStage == kGeomStageRectangleList);
    }
    return pso;
}

void PipelineCache::SetFallbackPipeline(Microsoft::WRL::ComPtr<ID3D12PipelineState> fallback) {
    std::lock_guard<std::mutex> lock(fallbackMutex_);
    fallbackPso_ = fallback;
}

void PipelineCache::Insert(const PipelineKey& key, Microsoft::WRL::ComPtr<ID3D12PipelineState> pso,
                           uint32_t samplerMask, PrewarmSource source) {
    if (!pso) {
        std::lock_guard<std::mutex> lock(statsMutex_);
        ++stats_.nullInsertRejected;
        return;
    }

    std::lock_guard<std::mutex> lock(mapMutex_);

    if (map_.count(key)) return;
    if (order_.size() >= maxEntries_ && !order_.empty()) {
        const PipelineKey& oldest = order_.front();
        map_.erase(oldest);
        generation_.fetch_add(1, std::memory_order_release);
        samplerMasks_.erase(oldest);
        prewarmSources_.erase(oldest);
        order_.erase(order_.begin());
    }

    map_.emplace(key, std::move(pso));
    samplerMasks_.emplace(key, samplerMask);
    if (source != PrewarmSource::kLive) prewarmSources_.emplace(key, source);
    order_.push_back(key);
    generation_.fetch_add(1, std::memory_order_release);
}

PipelineCacheStats PipelineCache::Stats() const {
    PipelineCacheStats out;
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        out = stats_;
    }
    out.lookups = statLookups_.load(std::memory_order_relaxed);
    out.hits = statHits_.load(std::memory_order_relaxed);
    out.misses = statMisses_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(mapMutex_);
        out.size = static_cast<uint32_t>(map_.size());
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        out.inflight = static_cast<uint32_t>(inflightFutures_.size());
    }
    return out;
}

uint32_t PipelineCache::SamplerMaskFor(const PipelineKey& key) const {
    std::lock_guard<std::mutex> lock(mapMutex_);
    auto it = samplerMasks_.find(key);
    if (it == samplerMasks_.end()) return 0u;
    return it->second;
}

}
