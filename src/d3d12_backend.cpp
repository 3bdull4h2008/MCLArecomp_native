#include "diag_threads.h"
#include "d3d12_backend.h"
#include <dxgi1_6.h>
#include "gpu_native/gnh_p2.h"
#include "renderer/precompiled_shaders.h"
#include "renderer/test_shaders.h"
#include "renderer/vertex_decode.h"
#include "renderer/pipeline_cache.h"
#include "renderer/resource_cache.h"
#include "renderer/shader_translator.h"
#include "renderer/texture_decode.h"
#include "renderer/mod_textures.h"
#include "gpu_cp.h"
#include "guest_memory.h"
#include "ppc_config.h"
#include "ppc_context.h"
#include "kernel/memory.h"
#include "logging.h"
#include "common/cvar.h"

#include "render_thread.h"

#include <limits>
#include <cmath>
#include <charconv>

#include <cstdio>
#include <string>
#include <vector>

#include <algorithm>
#include <set>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <thread>
static bool MclaEnvFlagOn(const char* name) {
    const char* e = std::getenv(name);
    return e && e[0] == '1';
}
static bool TempPerfStagesEnabled() {
    static const bool v = [] {
        const char* e = std::getenv("MCLA_TEMP_PERF_STAGES");
        const char* p = std::getenv("MCLA_PERF_STAGES");
        return (e && e[0] == '1') || (p && p[0] == '1');
    }();
    return v;
}

struct HdrPaperWhiteSetting {
    float requested;
    float applied;
    const char* source;
};

static HdrPaperWhiteSetting ResolveHdrPaperWhiteValue(const char* e) {
    if (!e || !e[0]) return HdrPaperWhiteSetting{0.0f, 250.0f, "default"};
    float v = 0.0f;
    const char* end = e + std::strlen(e);
    const auto parsed = std::from_chars(e, end, v);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return HdrPaperWhiteSetting{-1.0f, 250.0f, "invalid"};
    if (!std::isfinite(v)) return HdrPaperWhiteSetting{v, 250.0f, "invalid"};
    if (v == 0.0f) return HdrPaperWhiteSetting{0.0f, 250.0f, "default"};
    if (v < 80.0f || v > 480.0f) return HdrPaperWhiteSetting{v, 250.0f, "out-of-range"};
    return HdrPaperWhiteSetting{v, v, "env"};
}

static HdrPaperWhiteSetting ResolveHdrPaperWhite() {
    static const HdrPaperWhiteSetting s =
        ResolveHdrPaperWhiteValue(std::getenv("MCLA_HDR_PAPER_WHITE"));
    return s;
}

static std::string HdrPqScaleLiteral(float nits) {
    char buf[32];
    const auto out = std::to_chars(buf, buf + sizeof buf, nits / 10000.0f,
                                   std::chars_format::general, 6);
    if (out.ec != std::errc{}) return "0.025";
    return std::string(buf, out.ptr);
}

static bool PerfFramesOnly() {
    static const bool v = [] {
        const char* frames = std::getenv("MCLA_PERF_FRAMES");
        const char* legacy = std::getenv("MCLA_FPS_ONLY");
        return (frames && frames[0] == '1') || (legacy && legacy[0] == '1');
    }();
    return v;
}
namespace mcla::native { void PerfOnPresent(int64_t executeUs, int64_t presentUs); }
static thread_local int64_t g_dcLast = 0;
static int64_t g_dcAcc[10] = {};

static int64_t g_tbAcc[7] = {};
static uint64_t g_tbMissWhy[5] = {};
static const bool g_dcFrameEnabled = [] {
    const char* value = std::getenv("MCLA_PERF_DRAW_FRAMES");
    return value && value[0] == '1';
}();
enum class BindPhase : size_t {
    Resolve, Commit, Import, Sampler, Root, TextureResource, UploadSetup, UploadFill, CopyCommands,
    AllocationInfo, HeapRange, HeapCreate, PlacedTexture, CommittedTexture, Count
};
static std::atomic<int64_t> g_bindFrameNs[static_cast<size_t>(BindPhase::Count)]{};
static std::atomic<uint64_t> g_uploadLayoutHits{0}, g_uploadLayoutMisses{0};
static void BindFrameCharge(BindPhase phase, int64_t elapsed) {
    if (g_dcFrameEnabled) g_bindFrameNs[static_cast<size_t>(phase)].fetch_add(elapsed, std::memory_order_relaxed);
}
static std::atomic<uint32_t> g_nullSrvSite[2048] = {};
static bool NullSrvTraceOn() {
    static const bool on = MclaEnvFlagOn("MCLA_FRAME_TRACE");
    return on;
}
static int64_t DcNowNs() {
    return TempPerfStagesEnabled()
        ? std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()
        : 0;
}
static int64_t g_dcMissNs = 0, g_dcHashNs = 0, g_dcExpandNs = 0; static uint64_t g_dcMiss = 0, g_dcMissBytes = 0, g_dcHashBytes = 0;
static const mcla::native::TextureCache* g_dcCache = nullptr;
static uint64_t g_dcMissNew = 0, g_dcMissSame = 0, g_dcMissChanged = 0;
static std::atomic<uint64_t> g_dcUpBytes{0}, g_dcBarriers{0}, g_dcSrv{0}, g_dcDraws{0}, g_dcDropped{0};
static std::atomic<uint64_t> g_occDrawMono{0};
static std::atomic<uint64_t> g_prepExpandUsed{0}, g_renderExpand{0};
static std::unordered_map<uint32_t, uint64_t> g_occBeginDraws;
static std::atomic<uint64_t> s_texSetHits{0};
static std::atomic<uint64_t> s_texSetMisses{0};
static std::atomic<uint64_t> s_cbTableHits{0};
static std::atomic<uint64_t> s_cbTableUploads{0};

static bool PixProbeEnabled() {
    static const bool v = MclaEnvFlagOn("MCLA_PIXPROBE");
    return v;
}
static bool PixProbeCompareEnabled() {
    static const bool enabled = MclaEnvFlagOn("MCLA_PIXPROBE_COMPARE");
    return enabled;
}

static constexpr std::array<std::array<uint32_t, 2>, 3> kPixProbeComparePoints{{{80, 560}, {800, 500}, {1140, 240}}};
static constexpr uint64_t kPixProbeCompareStride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;

static const auto& PixProbeComparePoints() {
    static const auto points = [] {
        const char* cursor = std::getenv("MCLA_PIXPROBE_COMPARE_POINTS");
        if (!cursor || !*cursor) return kPixProbeComparePoints;
        const char* end = cursor + std::strlen(cursor);
        auto result = kPixProbeComparePoints;
        for (size_t i = 0; i < result.size(); ++i) {
            const auto x = std::from_chars(cursor, end, result[i][0]);
            if (x.ec != std::errc{} || x.ptr == end || *x.ptr != ',' || result[i][0] >= 1280u) break;
            const auto y = std::from_chars(x.ptr + 1, end, result[i][1]);
            if (y.ec != std::errc{} || result[i][1] >= 720u) break;
            if (i + 1u == result.size()) {
                if (y.ptr == end) return result;
                break;
            }
            if (y.ptr == end || *y.ptr != ';') break;
            cursor = y.ptr + 1;
        }
        MCLA_LOG_ERROR("PIXPROBE-COMPARE invalid points, expected three x,y pairs separated by semicolons");
        return kPixProbeComparePoints;
    }();
    return points;
}

enum class PixProbePass { kBoth = 0, k3d = 1, kPost = 2 };
static PixProbePass PixProbePassMode() {
    static const PixProbePass m = [] {
        const char* e = std::getenv("MCLA_PIXPROBE_PASS");
        if (e && (std::strcmp(e, "3d") == 0 || std::strcmp(e, "3D") == 0)) return PixProbePass::k3d;
        if (e && std::strcmp(e, "post") == 0) return PixProbePass::kPost;
        return PixProbePass::kBoth;
    }();
    return m;
}
static void PixProbeXY(uint32_t& outX, uint32_t& outY) {
    static const uint32_t s_px = [] {
        const char* e = std::getenv("MCLA_PIXPROBE_X");
        return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 110u;
    }();
    static const uint32_t s_py = [] {
        const char* e = std::getenv("MCLA_PIXPROBE_Y");
        return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 420u;
    }();
    outX = s_px;
    outY = s_py;
}
static uint64_t s_pixprobePsHash = 0;
static uint64_t s_pixprobePsProgHash = 0;
static uint64_t s_pixprobeDrawSeq = 0;
static uint32_t s_pixprobeStagedSlots[32] = {};

struct PixprobeTex {
    uint32_t slot = 0, base = 0, fmt = 0, w = 0, h = 0;
    uint32_t packed = 0, mips = 0, swz = 0, gamma = 0;
};
static PixprobeTex s_pixprobeTex[16] = {};
static uint32_t s_pixprobeTexCount = 0;
static bool s_pixprobeCurSamplesSceneColor = false;

static PixprobeTex s_pixprobeMemoTex[16] = {};
static uint32_t s_pixprobeMemoTexCount = 0;
static uint32_t s_pixprobeMemoStagedSlots[32] = {};
static bool s_pixprobeMemoSamplesSceneColor = false;
static uint64_t s_pixprobeMemoFrameBegins = 0;

struct Pixprobe3dSnapshot {
    bool valid = false;
    uint64_t psHash = 0;
    uint64_t psProgHash = 0;
    uint64_t drawSeq = 0;
    uint32_t rtBase = 0;
    uint32_t rtW = 0, rtH = 0;
    uint32_t primVerts = 0;
    bool indexed = false;
    bool hasDsv = false;
    uint32_t stagedSlots[32] = {};
    PixprobeTex tex[16] = {};
    uint32_t texCount = 0;
};
struct Pixprobe3dRingEntry {
    uint64_t psProgHash = 0;
    uint64_t psHash = 0;
    uint64_t lastDrawSeq = 0;
    uint32_t draws = 0;
    uint32_t texCount = 0;
    uint32_t firstTexBase = 0;
};
static Pixprobe3dSnapshot s_pixprobe3d{};
static constexpr uint32_t kPixprobe3dRingCap = 8;
static Pixprobe3dRingEntry s_pixprobe3dRing[kPixprobe3dRingCap] = {};
static uint32_t s_pixprobe3dRingCount = 0;
static uint32_t s_pixprobeFrame3dCount = 0;
static bool s_pixprobe3dRbCapturedThisFrame = false;
static uint32_t s_pixprobe3dRbSlot = 0;
static uint32_t s_pixprobeCompareMask = 0;
static uint32_t s_pixprobeCompareDest = 0;

static float PixProbeHalfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            uint32_t m = mant;
            int e = -14;
            while ((m & 0x0400u) == 0u) { m <<= 1; --e; }
            m &= 0x03FFu;
            bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

static std::atomic<int> g_f9State{0};
static std::atomic<float> g_f9ReqU{0.0f}, g_f9ReqV{0.0f};
static float g_f9BbX = 0, g_f9BbY = 0;
static float g_f9U = 0, g_f9V = 0;
static constexpr uint32_t kF9RbSlots = 16384, kF9RbSlotBytes = 512;
static uint32_t g_f9RbUsed = 0;

static constexpr uint32_t kReflCensusMaxRecs = 8, kReflCensusTexels = 9;
static constexpr uint32_t kReflCensusPerBase = 3;
static constexpr uint32_t kReflCensusInvalidFlushClose = 1;
static constexpr uint32_t kReflCensusInvalidPresentClose = 2;
static constexpr uint32_t kReflCensusInvalidSignal = 3;
static constexpr uint32_t kReflCensusInvalidAbandon = 4;
static constexpr uint32_t kReflCensusInvalidBeginFrame = 5;
static const char* ReflCensusInvalidName(uint32_t r) {
    switch (r) {
    case kReflCensusInvalidFlushClose: return "main-list-flush-close-failed";
    case kReflCensusInvalidPresentClose: return "main-list-present-close-failed";
    case kReflCensusInvalidSignal: return "final-signal-failed";
    case kReflCensusInvalidAbandon: return "main-list-abandoned";
    case kReflCensusInvalidBeginFrame: return "main-list-discarded-before-begin";
    default: return "unknown";
    }
}
static constexpr uint32_t kReflCensusTexelStride = 512;
static constexpr uint32_t kReflCensusRecBytes = kReflCensusTexels * kReflCensusTexelStride;
static constexpr float kReflCensusUV[kReflCensusTexels][2] = {
    {0.125f, 0.125f}, {0.5f, 0.125f}, {0.875f, 0.125f},
    {0.125f, 0.5f},   {0.5f, 0.5f},   {0.875f, 0.5f},
    {0.125f, 0.875f}, {0.5f, 0.875f}, {0.875f, 0.875f},
};
static bool ReflCensusEnabled() {
    static const bool s_on = MclaEnvFlagOn("MCLA_REFL_CENSUS");
    return s_on;
}

static constexpr uint64_t kReflShadowPs = 0xB39B5011564315FCull;
static constexpr uint32_t kReflShadowSlot = 15u;
static constexpr uint32_t kReflShadowLogicalW = 1280u;
static constexpr uint32_t kReflShadowLogicalH = 1280u;
static constexpr uint32_t kReflShadowRejectNoResource = 1;
static constexpr uint32_t kReflShadowRejectNotDepth = 2;
static constexpr uint32_t kReflShadowRejectLogicalDims = 3;
static constexpr uint32_t kReflShadowRejectFormat = 4;
static constexpr uint32_t kReflShadowRejectView = 5;
static constexpr uint32_t kReflShadowRejectPlane = 6;
static constexpr uint32_t kReflShadowRejectResDesc = 7;
static constexpr uint32_t kReflShadowRejectResFlags = 8;
static constexpr uint32_t kReflShadowRejectResSample = 9;
static constexpr uint32_t kReflShadowRejectScaledDims = 10;
static constexpr uint32_t kReflShadowRejectMipChain = 11;
static constexpr uint32_t kReflShadowRejectState = 12;
static constexpr uint32_t kReflShadowRejectReadback = 13;
static constexpr uint32_t kReflShadowRejectResRT = 14;
static const char* ReflShadowRejectName(uint32_t r) {
    switch (r) {
    case kReflShadowRejectNoResource: return "no-command-list-or-resolved-resource";
    case kReflShadowRejectNotDepth: return "resolved-is-not-depth-mirror";
    case kReflShadowRejectLogicalDims: return "logical-dims-not-1280x1280";
    case kReflShadowRejectFormat: return "resolved-or-srv-format-not-r32-float";
    case kReflShadowRejectView: return "srv-not-2d-mip0";
    case kReflShadowRejectPlane: return "srv-plane-slice-not-zero";
    case kReflShadowRejectResDesc: return "resource-not-r32-float-2d-mip0";
    case kReflShadowRejectResFlags: return "resource-has-depth-stencil-flags";
    case kReflShadowRejectResSample: return "resource-not-single-sample-single-plane";
    case kReflShadowRejectScaledDims: return "scaled-dims-do-not-match-logical";
    case kReflShadowRejectMipChain: return "resolved-from-mip-chain";
    case kReflShadowRejectState: return "tracked-state-not-shader-readable";
    case kReflShadowRejectReadback: return "readback-buffer-create-failed";
    case kReflShadowRejectResRT: return "resource-missing-render-target-flag";
    default: return "unknown";
    }
}
static bool ReflShadowEnabled() {
    static const bool s_on = [] {
        const char* e = std::getenv("MCLA_F9_SHADOW_INPUT");
        return e && e[0] == '1' && ReflCensusEnabled();
    }();
    return s_on;
}

static bool F9GarageT13Enabled() {
    static const bool s_on = MclaEnvFlagOn("MCLA_F9_GARAGE_T13");
    return s_on;
}

static uint32_t F9GarageBaseSlot() {
    return kReflCensusMaxRecs + (ReflShadowEnabled() ? 1u : 0u);
}

static constexpr uint32_t kReflCensusMissLogCap = 8;
static constexpr uint32_t kReflCensusMissTuple = 1;
static constexpr uint32_t kReflCensusMissPsUnknown = 2;
static constexpr uint32_t kReflCensusMissResource = 3;
static constexpr uint32_t kReflCensusMissCap = 4;

struct ReflCensusTuple {
    uint32_t base;
    uint64_t psProgramHash;
    uint32_t shaderSlot;
};

static constexpr ReflCensusTuple kReflCensusTuples[] = {
    {0x1C774000u, 0x2D0C570285CC284Eu, 4u},
    {0x1C774000u, 0x41272354F945C0A6u, 2u},
    {0x1F2A0000u, 0x87749C94CAE25EC4u, 0u},
    {0x1F2A0000u, 0xC5DDD0AF1C9CEFF3u, 1u},
};
static constexpr uint32_t kReflCensusTupleCount = sizeof(kReflCensusTuples) / sizeof(kReflCensusTuples[0]);

static bool ReflCensusTargeted() {
    static const bool s_on = MclaEnvFlagOn("MCLA_REFL_CENSUS_TARGETED");
    return s_on && ReflCensusEnabled();
}

static bool ReflCensusTupleVerified(uint32_t base, uint64_t psProgramHash, uint32_t shaderSlot) {
    if (psProgramHash == 0) return false;
    for (uint32_t i = 0; i < kReflCensusTupleCount; ++i) {
        const ReflCensusTuple& t = kReflCensusTuples[i];
        if (t.base == base && t.psProgramHash == psProgramHash && t.shaderSlot == shaderSlot) return true;
    }
    return false;
}

static uint64_t ReflCensusMissKey(uint32_t base, uint64_t psProgramHash, uint32_t shaderSlot, uint32_t reason) {
    uint64_t h = 1469598103934665603ull;
    h = (h ^ base) * 1099511628211ull;
    h = (h ^ psProgramHash) * 1099511628211ull;
    h = (h ^ static_cast<uint64_t>(shaderSlot)) * 1099511628211ull;
    h = (h ^ static_cast<uint64_t>(reason)) * 1099511628211ull;
    return h;
}

static constexpr uint16_t kF9SmpLegacy = 0x0001u;
static constexpr uint16_t kF9SmpTable = 0x0002u;
static constexpr uint16_t kF9SmpSingle = 0x0004u;
static constexpr uint16_t kF9SmpInternOk = 0x0008u;
static constexpr uint16_t kF9SmpNeutral = 0x0010u;
static constexpr uint16_t kF9SmpHeapMatch = 0x0020u;
static constexpr uint16_t kF9SmpRootMatch = 0x0040u;
static constexpr uint16_t kF9SmpPrecompiled = 0x0080u;
static constexpr uint16_t kF9SmpSingleRoot = 0x0100u;
struct F9SmpProv {
    uint16_t flags = 0;
    uint32_t ownerHeapIndex = UINT32_MAX;
    uint64_t ownerBase = 0, ownerHandle = 0, rootTable = 0, ownerHeap = 0, boundHeap = 0;
    uint8_t s13State = 0;
    uint64_t s13Rec = 0;
    uint8_t s15State = 0;
    uint64_t s15Rec = 0;
    uint32_t ownerDescSize = 0;
};
static constexpr uint32_t kF9S13Slot = 13u;
static constexpr uint64_t kF9S13Present = 1ull << 63;
static constexpr uint32_t kF9S13FilterMax = 0x1D5u;
static constexpr uint8_t kF9S13NotRecorded = 0;
static constexpr uint8_t kF9S13ConfirmedGuest = 1;
static constexpr uint8_t kF9S13ConfirmedNeutralFill = 2;
static constexpr uint8_t kF9S13ConfirmedNeutralBlock = 3;
static constexpr uint8_t kF9S13OwnerUnconfirmed = 4;
static constexpr uint8_t kF9S13RecordAbsent = 5;
static constexpr uint8_t kF9S13LegacySingleRoot = 6;
static constexpr uint8_t kF9S13Precompiled = 7;
static constexpr uint8_t kF9S13InternFailed = 8;
static constexpr uint8_t kF9S13Invalid = 9;
static constexpr uint8_t kF9S13LayerGuest = 1;
static constexpr uint8_t kF9S13LayerNeutralFill = 2;
static constexpr uint8_t kF9S13LayerNeutralBlock = 3;
static uint64_t F9SmpRecPack(uint32_t slot, uint32_t layer, uint32_t heapIdx, uint32_t block, uint32_t filter,
                              uint32_t addressU, uint32_t addressV) {
    if (slot >= 32u || layer < kF9S13LayerGuest || layer > kF9S13LayerNeutralBlock ||
        heapIdx >= 4u || block >= 1024u || filter > kF9S13FilterMax ||
        addressU < 1u || addressU > 5u || addressV < 1u || addressV > 5u)
        return 0;
    return kF9S13Present | (static_cast<uint64_t>(layer) << 60) |
           (static_cast<uint64_t>(heapIdx) << 58) |
           (static_cast<uint64_t>(block) << 48) |
           (static_cast<uint64_t>(filter) << 39) |
           (static_cast<uint64_t>(addressU) << 36) |
           (static_cast<uint64_t>(addressV) << 33) | static_cast<uint64_t>(slot);
}
static bool F9SmpRecUnpack(uint32_t slot, uint64_t p, uint32_t heapIdx, uint32_t block, uint32_t& layer,
                           uint32_t& filter, uint32_t& addressU, uint32_t& addressV) {
    if (slot >= 32u || (p & kF9S13Present) == 0u || (p & 0xFFu) != static_cast<uint64_t>(slot)) return false;
    if (static_cast<uint32_t>((p >> 58) & 3u) != heapIdx) return false;
    if (static_cast<uint32_t>((p >> 48) & 0x3FFu) != block) return false;
    const uint32_t l = static_cast<uint32_t>((p >> 60) & 7u);
    const uint32_t f = static_cast<uint32_t>((p >> 39) & 0x1FFu);
    const uint32_t au = static_cast<uint32_t>((p >> 36) & 7u);
    const uint32_t av = static_cast<uint32_t>((p >> 33) & 7u);
    if (l < kF9S13LayerGuest || l > kF9S13LayerNeutralBlock) return false;
    if (f > kF9S13FilterMax) return false;
    if (au < 1u || au > 5u || av < 1u || av > 5u) return false;
    layer = l; filter = f; addressU = au; addressV = av;
    return true;
}
static uint64_t F9S13Pack(uint32_t layer, uint32_t heapIdx, uint32_t block, uint32_t filter,
                          uint32_t addressU, uint32_t addressV) {
    return F9SmpRecPack(kF9S13Slot, layer, heapIdx, block, filter, addressU, addressV);
}
static bool F9S13Unpack(uint64_t p, uint32_t heapIdx, uint32_t block, uint32_t& layer, uint32_t& filter,
                        uint32_t& addressU, uint32_t& addressV) {
    return F9SmpRecUnpack(kF9S13Slot, p, heapIdx, block, layer, filter, addressU, addressV);
}
static constexpr uint32_t kF9S15Slot = kReflShadowSlot;
static uint64_t F9S15Pack(uint32_t layer, uint32_t heapIdx, uint32_t block, uint32_t filter,
                          uint32_t addressU, uint32_t addressV) {
    return F9SmpRecPack(kF9S15Slot, layer, heapIdx, block, filter, addressU, addressV);
}
static bool F9S15Unpack(uint64_t p, uint32_t heapIdx, uint32_t block, uint32_t& layer, uint32_t& filter,
                        uint32_t& addressU, uint32_t& addressV) {
    return F9SmpRecUnpack(kF9S15Slot, p, heapIdx, block, layer, filter, addressU, addressV);
}
static const char* F9S13StateName(uint8_t s) {
    switch (s) {
    case kF9S13NotRecorded: return "not-recorded-this-draw";
    case kF9S13ConfirmedGuest: return "confirmed-guest-descriptor";
    case kF9S13ConfirmedNeutralFill: return "confirmed-neutral-fill";
    case kF9S13ConfirmedNeutralBlock: return "confirmed-neutral-block";
    case kF9S13OwnerUnconfirmed: return "recorded-owner-unconfirmed";
    case kF9S13RecordAbsent: return "record-absent";
    case kF9S13LegacySingleRoot: return "legacy-single-root-sig-not-bound";
    case kF9S13Precompiled: return "precompiled-path-outside-record";
    case kF9S13InternFailed: return "intern-failed";
    case kF9S13Invalid: return "owner-or-record-bounds-invalid";
    default: return "unknown";
    }
}
static const char* F9S13LayerName(uint32_t l) {
    switch (l) {
    case kF9S13LayerGuest: return "guest-descriptor";
    case kF9S13LayerNeutralFill: return "neutral-fill";
    case kF9S13LayerNeutralBlock: return "neutral-block";
    default: return "unknown";
    }
}
static const char* F9S13AddressName(uint32_t m) {
    switch (m) {
    case D3D12_TEXTURE_ADDRESS_MODE_WRAP: return "WRAP";
    case D3D12_TEXTURE_ADDRESS_MODE_MIRROR: return "MIRROR";
    case D3D12_TEXTURE_ADDRESS_MODE_CLAMP: return "CLAMP";
    case D3D12_TEXTURE_ADDRESS_MODE_BORDER: return "BORDER";
    case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE: return "MIRROR_ONCE";
    default: return "other";
    }
}
static const char* F9S13FilterName(uint32_t f) {
    switch (f) {
    case D3D12_FILTER_MIN_MAG_MIP_POINT: return "MIN_MAG_MIP_POINT";
    case D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR: return "MIN_MAG_POINT_MIP_LINEAR";
    case D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT: return "MIN_POINT_MAG_LINEAR_MIP_POINT";
    case D3D12_FILTER_MIN_POINT_MAG_MIP_LINEAR: return "MIN_POINT_MAG_MIP_LINEAR";
    case D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT: return "MIN_LINEAR_MAG_MIP_POINT";
    case D3D12_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR: return "MIN_LINEAR_MAG_POINT_MIP_LINEAR";
    case D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT: return "MIN_MAG_LINEAR_MIP_POINT";
    case D3D12_FILTER_MIN_MAG_MIP_LINEAR: return "MIN_MAG_MIP_LINEAR";
    case D3D12_FILTER_MIN_MAG_ANISOTROPIC_MIP_POINT: return "MIN_MAG_ANISOTROPIC_MIP_POINT";
    case D3D12_FILTER_ANISOTROPIC: return "ANISOTROPIC";
    case D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT: return "COMPARISON_MIN_MAG_MIP_POINT";
    case D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR: return "COMPARISON_MIN_MAG_MIP_LINEAR";
    case D3D12_FILTER_COMPARISON_MIN_MAG_ANISOTROPIC_MIP_POINT: return "COMPARISON_MIN_MAG_ANISOTROPIC_MIP_POINT";
    case D3D12_FILTER_COMPARISON_ANISOTROPIC: return "COMPARISON_ANISOTROPIC";
    default: return "other";
    }
}
struct F9SmpVerdict {
    const char* sampler = "unknown";
    const char* why = "not-recorded";
};
static const char* F9SmpSourceName(const F9SmpProv& p) {
    if ((p.flags & kF9SmpPrecompiled) != 0u) return "precompiled-path";
    if ((p.flags & kF9SmpTable) != 0u) return "guest-sampler-table";
    if ((p.flags & kF9SmpSingle) != 0u) return "guest-sampler-single";
    if ((p.flags & kF9SmpLegacy) != 0u) return "none-this-draw";
    return "not-recorded";
}
static F9SmpVerdict F9SmpClassify(const F9SmpProv& p) {
    F9SmpVerdict v;
    if ((p.flags & kF9SmpPrecompiled) != 0u) {
        v.why = "precompiled-pipeline-path-binds-outside-this-record";
        return v;
    }
    if ((p.flags & kF9SmpLegacy) == 0u) return v;
    if ((p.flags & (kF9SmpTable | kF9SmpSingle)) == 0u) {
        v.why = "no-sampler-owner-recorded-for-this-draw";
        return v;
    }
    if ((p.flags & kF9SmpInternOk) == 0u) {
        v.why = "sampler-owner-intern-failed";
        return v;
    }
    if ((p.flags & kF9SmpSingleRoot) != 0u) {
        v.why = "root-signature-sampler-range-1-not-guest-table";
        return v;
    }
    if ((p.flags & kF9SmpHeapMatch) == 0u) {
        v.why = "bound-sampler-heap-differs-from-owner-heap";
        return v;
    }
    if ((p.flags & kF9SmpRootMatch) == 0u) {
        v.why = "expected-root-signature-or-owner-table-not-confirmed";
        return v;
    }
    if ((p.flags & kF9SmpNeutral) != 0u) {
        if (p.ownerBase != 0) {
            v.why = "neutral-fallback-with-nonzero-owner-base";
            return v;
        }
        v.sampler = "neutral-block0-min-mag-mip-linear-clamp";
        v.why = "neutral-fallback-heap-start-block-descriptor13";
        return v;
    }
    if ((p.flags & kF9SmpSingle) != 0u) {
        v.sampler = "neutral-slot13-of-guest-single-table";
        v.why = "single-guest-sampler-interned-with-mask-1-so-slot13-is-neutral-fill";
        return v;
    }
    if (p.s13State == kF9S13ConfirmedNeutralFill) {
        v.sampler = "neutral-fill-slot13-of-owner-block";
        v.why = "slot13-not-in-guest-mask-so-created-descriptor-is-neutral-fill-see-s13eff";
        return v;
    }
    if (p.s13State == kF9S13ConfirmedNeutralBlock) {
        v.sampler = "neutral-block0-min-mag-mip-linear-clamp";
        v.why = "neutral-fallback-heap-start-block-descriptor13-see-s13eff";
        return v;
    }
    if (p.s13State == kF9S13ConfirmedGuest) {
        v.sampler = "guest-table-slot13-descriptor-recorded";
        v.why = "created-s13-descriptor-recorded-heap-root-confirmed-see-s13eff";
        return v;
    }
    if (p.s13State == kF9S13RecordAbsent) {
        v.why = "owner-block-matched-slot13-record-absent";
        return v;
    }
    if (p.s13State == kF9S13Invalid) {
        v.why = "owner-or-slot13-record-bounds-invalid";
        return v;
    }
    v.sampler = "guest-table-slot13-filter-unknown";
    v.why = "owner-block-matched-effective-slot13-descriptor-unrecorded";
    return v;
}

static constexpr uint32_t kF9ShadowProdAbsent = 0;
static constexpr uint32_t kF9ShadowProdResolved = 1;
static constexpr uint32_t kF9ShadowProdMemo = 2;
struct F9ShadowProducer {
    uint32_t state = kF9ShadowProdAbsent;
    uint32_t slotSeen = 0;
    uint32_t resolveKey = 0;
    uint32_t chainKey = UINT32_MAX;
    uint64_t writeOrder = 0;
    uint64_t chainOrder = 0;
};
static thread_local F9ShadowProducer t_f9ShadowProducer;

struct F9Draw {
    uint32_t psSource = 0;
    uint64_t seq = 0, vsHash = 0, psHash = 0, psBank = 0, vsBank = 0;
    uint64_t commandOrder = 0;
    int32_t psConst = -1;
    float uvC255Y = 0.0f;
    uint32_t uvC255Bits = 0;
    uint8_t uvFlags = 0;
    uint32_t prim = 0, verts = 0, rtBase = 0, rtW = 0, rtH = 0, samples = 1, hx = 0, hy = 0;
    uint32_t blend = 0, mask = 0, depth = 0, stencilRef = 0, rbSlot = UINT32_MAX, bpp = 0;
    uint32_t garageStatus = 0;
    int32_t garageSample = -1;
    float t13C63Z = 0.0f, t13C253Y = 0.0f, t13C253Z = 0.0f;
    uint8_t t13Flags = 0;
    F9SmpProv smp;
    uint64_t vbKey = 0, cachedIbGpu = 0;
    uint32_t ibBytes = 0, ifmt = 0, vstride = 0, startIdx = 0;
    int32_t baseVtx = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool indexed = false, guestRt = false, hasDsv = false;
    D3D12_VIEWPORT vp{};
    D3D12_RECT sc{};
    F9ShadowProducer shadow;
    std::string tex;
};
static std::vector<F9Draw> g_f9Draws;
static std::mutex g_f9HlslMu;
static std::unordered_map<uint64_t, std::vector<std::string>> g_f9Hlsl;
static uint32_t g_f9SourceCount = 0;
struct F9ClearNote {
    uint64_t drawSeq = 0, f9Events = 0, commandOrder = 0;
    uint32_t commandSeq = 0, base = 0, rectCount = 0, targetW = 0, targetH = 0;
    bool resolveClear = false;
    D3D12_RECT rect[8] = {};
    float rgba[4] = {};
};
static constexpr uint32_t kF9ClearNoteCap = 16;
static F9ClearNote g_f9ClearNotes[kF9ClearNoteCap];
static uint32_t g_f9ClearNoteCount = 0;
static uint32_t g_f9ClearNoteDropped = 0;
static void F9NoteColorClear(bool resolveClear, uint32_t base, uint64_t drawSeq, uint64_t commandOrder,
                             uint32_t commandSeq, uint32_t targetW, uint32_t targetH,
                             const D3D12_RECT* rects, uint32_t rectCount, const float* rgba) {
    if (base != 1024u) return;
    if (g_f9ClearNoteCount >= kF9ClearNoteCap) { ++g_f9ClearNoteDropped; return; }
    F9ClearNote& n = g_f9ClearNotes[g_f9ClearNoteCount++];
    n.resolveClear = resolveClear;
    n.base = base;
    n.drawSeq = drawSeq;
    n.f9Events = static_cast<uint64_t>(g_f9Draws.size());
    n.commandOrder = commandOrder;
    n.commandSeq = commandSeq;
    n.targetW = targetW;
    n.targetH = targetH;
    n.rectCount = rects ? (rectCount < 8u ? rectCount : 8u) : 0u;
    for (uint32_t i = 0; i < n.rectCount; ++i) n.rect[i] = rects[i];
    for (uint32_t i = 0; i < 4u; ++i) n.rgba[i] = rgba[i];
}

static constexpr uint32_t kF9PsConstReg[] = {26, 43, 56, 62, 63, 64, 65, 66, 67,
    82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99,
    100, 101, 102, 103, 105, 252, 253, 254, 255};
static constexpr uint32_t kF9PsConstRegs = std::size(kF9PsConstReg);
static constexpr uint32_t kF9PsConstSnapCap = 32;
struct F9PsConst {
    uint64_t psProg = 0, psBank = 0;
    uint64_t firstSeq = 0, lastSeq = 0, firstCmd = 0, lastCmd = 0;
    uint32_t bankBytes = 0, usableRegs = 0, draws = 0;
    bool bankNull = false, truncated = false;
    float f[kF9PsConstRegs][4] = {};
};
static F9PsConst g_f9PsConst[kF9PsConstSnapCap];
static uint32_t g_f9PsConstCount = 0;
static uint32_t g_f9PsConstOmitted = 0;
namespace mcla::native {
static bool F9PsConstantsEnabled();
static const std::vector<uint64_t>& F9PsTargetList();
static bool F9PsSelected(uint64_t psProg);
static int32_t F9PsConstCapture(const void* bank, uint32_t bankSize, uint64_t psProg, uint64_t psBank,
                                uint64_t seq, uint64_t cmd);
}

static constexpr uint64_t kF9UvDiagVs = 0x28529D81D7075FFAu;
static constexpr uint64_t kF9UvDiagPs = 0xE43C50A42D2C48F3u;
static constexpr uint32_t kF9UvDiagReg = 255u;
static constexpr uint32_t kF9UvDiagReportCap = 32;
static constexpr uint8_t kF9UvEligible = 0x01u;
static constexpr uint8_t kF9UvBankNull = 0x02u;
static constexpr uint8_t kF9UvZeroFill = 0x04u;
static constexpr uint8_t kF9UvTruncated = 0x08u;
static constexpr uint8_t kF9UvYFinite = 0x10u;
static constexpr uint8_t kF9T13Pair = 0x01u;
static constexpr uint8_t kF9T13C63 = 0x02u;
static constexpr uint8_t kF9T13C253 = 0x04u;
static constexpr uint8_t kF9T13Finite = 0x08u;
static constexpr uint32_t kF9GarageStatusSampled = 1;
static constexpr uint32_t kF9GarageStatusMemo = 2;
static constexpr uint32_t kF9GarageStatusMissing = 3;
static constexpr uint32_t kF9GarageStatusUnresolved = 4;
static constexpr uint32_t kF9GarageStatusRejected = 5;
static constexpr uint32_t kF9GarageStatusOob = 6;
static constexpr uint32_t kF9GarageStatusReadbackFail = 7;
static constexpr uint32_t kF9GarageStatusCapped = 8;
static constexpr uint32_t kF9GarageStatusDedup = 9;
static constexpr uint32_t kF9GarageStatusDuplicateT13 = 10;
static constexpr uint32_t kF9GarageStatusNoTable = 11;
static constexpr uint32_t kF9GarageStatusHazard = 12;
static const char* F9GarageStatusName(uint32_t s) {
    switch (s) {
    case kF9GarageStatusSampled: return "sampled";
    case kF9GarageStatusMemo: return "memo-no-actual-srv";
    case kF9GarageStatusMissing: return "t13-not-bound";
    case kF9GarageStatusUnresolved: return "t13-not-a-resolved-rt";
    case kF9GarageStatusRejected: return "resource-rejected";
    case kF9GarageStatusOob: return "neighbors-out-of-bounds";
    case kF9GarageStatusReadbackFail: return "readback-buffer-create-failed";
    case kF9GarageStatusCapped: return "sample-cap";
    case kF9GarageStatusDedup: return "dedup-associated";
    case kF9GarageStatusDuplicateT13: return "duplicate-t13";
    case kF9GarageStatusNoTable: return "table-not-committed-or-fallback";
    case kF9GarageStatusHazard: return "sampled-is-active-rt";
    default: return "unknown";
    }
}
namespace mcla::native {
static void F9UvDiagNote(F9Draw& d, const void* vsBank, uint32_t bankSize, uint64_t vsProg, uint64_t psProg,
                         const D3D12_VIEWPORT& vp);
static bool F9UvProject(const F9Draw& d, double& ndcX, double& ndcY, double& u, double& v,
                        uint32_t dimW = 0, uint32_t dimH = 0);
static void F9T13ConstNote(F9Draw& d, const void* psBank, uint32_t bankSize, uint64_t vsProg, uint64_t psProg);
}

static std::atomic<bool> s_noLastColourFileCached{false};
static void RefreshNoLastColour() {

    static std::atomic<uint64_t> lastMs{0};
    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    uint64_t prev = lastMs.load(std::memory_order_relaxed);
    if (now >= prev + 250u && lastMs.compare_exchange_strong(prev, now)) {
        std::error_code ec;
        s_noLastColourFileCached.store(std::filesystem::exists("no_lastcolour", ec), std::memory_order_relaxed);
    }
}
static bool NoLastColour() {
    static const bool envOff = MclaEnvFlagOn("MCLA_NO_LASTCOLOUR");
    return envOff || s_noLastColourFileCached.load(std::memory_order_relaxed);
}
static bool FoliageBindEnabled() {
    static const bool v = MclaEnvFlagOn("MCLA_FOLIAGE_BIND");
    return v;
}

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

extern thread_local bool t_inSafeExcept;
void MclaSetGuestAspect(float aspect);
void MclaFeProbeTick();

bool MclaGameplayHudRecent();

MCLA_CVAR_STRING(mcla_widescreen, "auto", "Display",
                 "Hor+ widescreen: auto (on when the window is not 16:9) | on | off");

static std::atomic<int> s_wsMode{-1};
static std::atomic<float> s_wsScanAspect{0.0f};

static int WidescreenModeFrom(std::string_view v) {
    if (v == "on" || v == "true" || v == "1") return 1;
    if (v == "off" || v == "false" || v == "0") return 0;
    return 2;
}

static struct WidescreenCvarRegistrar {
    WidescreenCvarRegistrar() {
        mcla::cvar::CVarSystem::Instance().AddChangeCallback(
            "mcla_widescreen", [](std::string_view, std::string_view v) {
                s_wsMode.store(WidescreenModeFrom(v), std::memory_order_relaxed);
            });
    }
} g_widescreenCvarRegistrar;

static bool WidescreenOn(uint32_t swapW, uint32_t swapH) {
    int mode = s_wsMode.load(std::memory_order_relaxed);
    if (mode < 0) {
        mode = WidescreenModeFrom(std::string(mcla::cvar::CVarSystem::Instance().GetString("mcla_widescreen")));
        s_wsMode.store(mode, std::memory_order_relaxed);
    }
    if (mode != 2) return mode == 1;
    if (swapW == 0 || swapH == 0) return false;
    const float a = static_cast<float>(swapW) / static_cast<float>(swapH);
    return std::fabs(a - 16.0f / 9.0f) > 0.02f * (16.0f / 9.0f);
}

static std::atomic<int> s_anisoSetting{-1};

static struct AnisoCvarRegistrar {
    AnisoCvarRegistrar() {
        mcla::cvar::CVarSystem::Instance().AddChangeCallback(
            "mcla_anisotropic_filter", [](std::string_view, std::string_view v) {
                s_anisoSetting.store(std::atoi(std::string(v).c_str()), std::memory_order_relaxed);
            });
    }
} g_anisoCvarRegistrar;

static void ApplyHostAnisotropy() {
    int v = s_anisoSetting.load(std::memory_order_relaxed);
    if (v < 0) {
        v = std::max(0, mcla::cvar::CVarSystem::Instance().GetInt("mcla_anisotropic_filter"));
        s_anisoSetting.store(v, std::memory_order_relaxed);
    }
    static int s_applied = -1;
    if (v == s_applied) return;
    s_applied = v;
    mcla::native::SetHostAnisotropy(static_cast<uint32_t>(std::clamp(v, 0, 16)));
    MCLA_LOG_ERROR("ANISO: host anisotropic filter {} (0 = game decides)", v);
}

static bool WidescreenShellOff() {
    static const bool off = [] { const char* e = std::getenv("MCLA_WIDESCREEN_SHELL"); return e && e[0] == '0'; }();
    return off;
}

static float ScanAspectOr(float a) {
    const float s = s_wsScanAspect.load(std::memory_order_relaxed);
    return s > 0.0f ? s : a;
}

MCLA_CVAR_INT(mcla_d3d12_msaa_line_guard, -1, "Renderer",
              "AMD MSAA line guard: -1=auto (AMD 0x1002), 0=off, 1=force");

MCLA_CVAR_STRING(mcla_aspect_ratio, "auto", "Display",
                 "Guest picture aspect: auto (16:9), 16:9, 43:18");

namespace {

std::atomic<float> s_wave3LiveAspect{-1.0f};
float AspectFromSetting(std::string_view v) {
    static const bool s_noUltrawide = MclaEnvFlagOn("MCLA_NO_ULTRAWIDE");
    if (s_noUltrawide) return 16.0f / 9.0f;
    if (v == "auto") return 0.0f;
    if (v == "32:9") return 32.0f / 9.0f;
    if (v == "21:9") return 21.0f / 9.0f;
    if (v == "43:18") return 43.0f / 18.0f;
    if (v == "16:10") return 16.0f / 10.0f;
    if (v == "4:3") return 4.0f / 3.0f;
    if (v == "16:9") return 16.0f / 9.0f;
    if (!v.empty()) {
        const size_t colon = v.find(':');
        if (colon != std::string_view::npos && colon > 0 && colon + 1 < v.size()) {
            std::string lhs(v.substr(0, colon));
            std::string rhs(v.substr(colon + 1));
            const float num = std::strtof(lhs.c_str(), nullptr);
            const float den = std::strtof(rhs.c_str(), nullptr);
            if (num > 0.0f && den > 0.0f && std::isfinite(num / den)) {
                return std::clamp(num / den, 0.4f, 5.0f);
            }
        }
        std::string s(v);
        const float f = std::strtof(s.c_str(), nullptr);
        if (f > 0.4f && f <= 5.0f && std::isfinite(f)) return f;
    }
    return 16.0f / 9.0f;
}
struct AspectCvarCallbackRegistrar {
    AspectCvarCallbackRegistrar() {
        mcla::cvar::CVarSystem::Instance().AddChangeCallback(
            "mcla_aspect_ratio", [](std::string_view, std::string_view v) {
                s_wave3LiveAspect.store(AspectFromSetting(v), std::memory_order_relaxed);
            });
    }
} g_aspectCvarCallbackRegistrar;
}

#include <psapi.h>
#include <chrono>

static uint64_t MaxResolveAgeFrames() {
    static const uint64_t v = [] { const char* e = std::getenv("MCLA_TEXRACE_MAXAGE"); if (!e) return ~uint64_t(0); const unsigned long x = std::strtoul(e, nullptr, 10); return x ? uint64_t(x) : ~uint64_t(0); }();
    return v;
}

static bool AllocatorLifetimeFixEnabled() {
    static const bool enabled = !MclaEnvFlagOn("MCLA_NO_ALLOCATOR_LIFETIME_FIX");
    return enabled;
}

static bool SamplerOwnerFixEnabled() {
    static const bool enabled = !MclaEnvFlagOn("MCLA_NO_SAMPLER_OWNER_FIX");
    return enabled;
}

static bool ResolvedOrderFixEnabled() {
    static const bool enabled = [] {
        const char* e = std::getenv("MCLA_NO_RESOLVED_ORDER_FIX");
        return AllocatorLifetimeFixEnabled() && !(e && e[0] == '1');
    }();
    return enabled;
}

static bool ResolveOrderAccepts(uint64_t lastWriteOrder, uint64_t drawOrder) {
    return !ResolvedOrderFixEnabled() || drawOrder == 0 || lastWriteOrder == 0 || lastWriteOrder <= drawOrder;
}

namespace mcla::native { extern std::atomic<size_t> g_memUntileBytes, g_memVsCache, g_memPsCache; }
namespace mcla::native {

static std::atomic<uint64_t> s_sdlWindowFlags{0};
void SetSdlWindowFlags(uint64_t flags) { s_sdlWindowFlags.store(flags, std::memory_order_relaxed); }
uint64_t GetSdlWindowFlags() { return s_sdlWindowFlags.load(std::memory_order_relaxed); }

namespace {

static D3D12Backend g_d3d12Backend;

static_assert(static_cast<uint32_t>(native::kD3D12AddressModeWrap) ==
                  D3D12_TEXTURE_ADDRESS_MODE_WRAP, "texture_decode.h address enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12AddressModeMirror) ==
                  D3D12_TEXTURE_ADDRESS_MODE_MIRROR, "texture_decode.h address enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12AddressModeClamp) ==
                  D3D12_TEXTURE_ADDRESS_MODE_CLAMP, "texture_decode.h address enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12AddressModeBorder) ==
                  D3D12_TEXTURE_ADDRESS_MODE_BORDER, "texture_decode.h address enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12AddressModeMirrorOnce) ==
                  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, "texture_decode.h address enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12FilterMinMagMipPoint) ==
                  D3D12_FILTER_MIN_MAG_MIP_POINT, "texture_decode.h filter enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12FilterAnisotropic) == D3D12_FILTER_ANISOTROPIC,
              "texture_decode.h filter enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12FilterComparisonMinMagMipPoint) ==
                  D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT, "texture_decode.h filter enum drift");
static_assert(static_cast<uint32_t>(native::kD3D12FilterComparisonAnisotropic) ==
                  D3D12_FILTER_COMPARISON_ANISOTROPIC, "texture_decode.h filter enum drift");

#ifdef MCLA_ASSERT_TEXTURE_DECODE_TABLE
static_assert(native::kD3D12FilterMinMagMipLinear == D3D12_FILTER_MIN_MAG_MIP_LINEAR,
              "texture_decode.h:503 D3D12_FILTER_MIN_MAG_MIP_LINEAR is 0x034, d3d12.h:3548 says 0x15");
static_assert(native::kD3D12FilterMinMagPointMipLinear ==
                  D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR,
              "texture_decode.h:507 D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR is 0x038, d3d12.h:3542 says 0x01");
static_assert(native::kD3D12FilterMinPointMagMipLinear == D3D12_FILTER_MIN_POINT_MAG_MIP_LINEAR,
              "texture_decode.h:506 is 0x03C, d3d12.h:3544 says 0x05");
static_assert(native::kD3D12FilterMinPointMagMipPoint == D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT,
              "texture_decode.h:508 name/0x030 does not exist; d3d12.h:3543 D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT = 0x04");
static_assert(native::kD3D12FilterMinLinearMagMipLinear == D3D12_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR,
              "texture_decode.h:509 is 0x044, d3d12.h:3546 says 0x11");
static_assert(native::kD3D12FilterMinLinearMagMipPoint == D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT,
              "texture_decode.h:510 is 0x020, d3d12.h:3545 says 0x10");
static_assert(native::kD3D12FilterComparisonMinMagMipLinear ==
                  D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR,
              "texture_decode.h:512 is 0x0B4, d3d12.h:3558 says 0x95");
static_assert(native::kD3D12ComparisonFuncNever == D3D12_COMPARISON_FUNC_NEVER,
              "texture_decode.h:514 is 0, d3d12.h:1587 says 1 (0 is COMPARE_FUNC_NONE)");
static_assert(native::kD3D12ComparisonFuncAlways == D3D12_COMPARISON_FUNC_ALWAYS,
              "texture_decode.h:515 is 7, d3d12.h:1594 says 8 (the whole run is off by one)");
#endif

bool IsLegalD3D12Filter(uint32_t filter) {
    switch (filter) {
        case D3D12_FILTER_MIN_MAG_MIP_POINT:
        case D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_MIN_POINT_MAG_MIP_LINEAR:
        case D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT:
        case D3D12_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_MIN_MAG_MIP_LINEAR:
        case D3D12_FILTER_MIN_MAG_ANISOTROPIC_MIP_POINT:
        case D3D12_FILTER_ANISOTROPIC:
        case D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT:
        case D3D12_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_COMPARISON_MIN_POINT_MAG_MIP_LINEAR:
        case D3D12_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT:
        case D3D12_FILTER_COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR:
        case D3D12_FILTER_COMPARISON_MIN_MAG_ANISOTROPIC_MIP_POINT:
        case D3D12_FILTER_COMPARISON_ANISOTROPIC:
        case D3D12_FILTER_MINIMUM_MIN_MAG_MIP_POINT:
        case D3D12_FILTER_MINIMUM_MIN_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_MINIMUM_MIN_POINT_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_MINIMUM_MIN_POINT_MAG_MIP_LINEAR:
        case D3D12_FILTER_MINIMUM_MIN_LINEAR_MAG_MIP_POINT:
        case D3D12_FILTER_MINIMUM_MIN_LINEAR_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_MINIMUM_MIN_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_MINIMUM_MIN_MAG_MIP_LINEAR:
        case D3D12_FILTER_MINIMUM_MIN_MAG_ANISOTROPIC_MIP_POINT:
        case D3D12_FILTER_MINIMUM_ANISOTROPIC:
        case D3D12_FILTER_MAXIMUM_MIN_MAG_MIP_POINT:
        case D3D12_FILTER_MAXIMUM_MIN_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_MAXIMUM_MIN_POINT_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_MAXIMUM_MIN_POINT_MAG_MIP_LINEAR:
        case D3D12_FILTER_MAXIMUM_MIN_LINEAR_MAG_MIP_POINT:
        case D3D12_FILTER_MAXIMUM_MIN_LINEAR_MAG_POINT_MIP_LINEAR:
        case D3D12_FILTER_MAXIMUM_MIN_MAG_LINEAR_MIP_POINT:
        case D3D12_FILTER_MAXIMUM_MIN_MAG_MIP_LINEAR:
        case D3D12_FILTER_MAXIMUM_MIN_MAG_ANISOTROPIC_MIP_POINT:
        case D3D12_FILTER_MAXIMUM_ANISOTROPIC:
            return true;
        default:
            return false;
    }
}

struct HostFormatFootprint {
    DXGI_FORMAT format;
    uint32_t blockWidth;
    uint32_t blockHeight;
    uint32_t bytesPerBlock;
};
constexpr HostFormatFootprint kHostFormatTable[] = {
    { DXGI_FORMAT_R8G8B8A8_UNORM,     1, 1,  4 },
    { DXGI_FORMAT_B8G8R8A8_UNORM,     1, 1,  4 },
    { DXGI_FORMAT_R8_UNORM,           1, 1,  1 },
    { DXGI_FORMAT_R8G8_UNORM,         1, 1,  2 },
    { DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1,  8 },

    { DXGI_FORMAT_R11G11B10_FLOAT,    1, 1,  4 },
    { DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 16 },
    { DXGI_FORMAT_BC1_UNORM,          4, 4,  8 },
    { DXGI_FORMAT_BC1_UNORM_SRGB,     4, 4,  8 },
    { DXGI_FORMAT_BC2_UNORM,          4, 4, 16 },
    { DXGI_FORMAT_BC2_UNORM_SRGB,     4, 4, 16 },
    { DXGI_FORMAT_BC3_UNORM,          4, 4, 16 },
    { DXGI_FORMAT_BC3_UNORM_SRGB,     4, 4, 16 },
    { DXGI_FORMAT_BC4_UNORM,          4, 4,  8 },
    { DXGI_FORMAT_BC5_UNORM,          4, 4, 16 },
    { DXGI_FORMAT_R32G32_FLOAT,       1, 1,  8 },
    { DXGI_FORMAT_R32_FLOAT,          1, 1,  4 },
    { DXGI_FORMAT_R32_UINT,           1, 1,  4 },
    { DXGI_FORMAT_R16G16B16A16_UNORM, 1, 1,  8 },
    { DXGI_FORMAT_R16G16_FLOAT,       1, 1,  4 },
    { DXGI_FORMAT_R16G16_UNORM,       1, 1,  4 },
    { DXGI_FORMAT_R16_FLOAT,          1, 1,  2 },
    { DXGI_FORMAT_R16_UNORM,          1, 1,  2 },
    { DXGI_FORMAT_R10G10B10A2_UNORM,  1, 1,  4 },
};

constexpr uint32_t kHostFormatTableCount =
    static_cast<uint32_t>(sizeof(kHostFormatTable) / sizeof(kHostFormatTable[0]));

const HostFormatFootprint* FindHostFormat(DXGI_FORMAT format) {
    for (uint32_t i = 0; i < kHostFormatTableCount; ++i) {
        if (kHostFormatTable[i].format == format) return &kHostFormatTable[i];
    }
    return nullptr;
}

inline uint32_t BlocksFor(uint32_t texels, uint32_t blockTexels) {
    if (blockTexels <= 1) return texels;
    return (texels + blockTexels - 1) / blockTexels;
}

struct TexFmtCensus {
    std::atomic<uint64_t> count[64] = {};
    std::atomic<uint64_t> bytes[64] = {};
    std::atomic<uint64_t> non4[64] = {};
    std::atomic<uint64_t> signedBind[64] = {};
    std::atomic<uint64_t> gammaBind[64] = {};
    std::atomic<uint32_t> mode[64] = {};
    std::atomic<uint64_t> total{0};
};
TexFmtCensus g_texFmtCensus;

bool TexFmtCensusOn() {
    static const bool on = MclaEnvFlagOn("MCLA_TEX_IMP_DIAG");
    return on;
}

void NoteTexFmtBind(uint32_t xenosFormat, bool signedView, bool gammaView) {
    if (!TexFmtCensusOn()) return;
    const uint32_t f = xenosFormat & 63u;
    if (signedView) g_texFmtCensus.signedBind[f].fetch_add(1, std::memory_order_relaxed);
    if (gammaView) g_texFmtCensus.gammaBind[f].fetch_add(1, std::memory_order_relaxed);
}

void NoteTexFmtImport(uint32_t xenosFormat, uint32_t mode, uint64_t uploadBytes, uint32_t w, uint32_t h) {
    if (!TexFmtCensusOn()) return;
    TexFmtCensus& c = g_texFmtCensus;
    const uint32_t f = xenosFormat & 63u;
    c.count[f].fetch_add(1, std::memory_order_relaxed);
    c.bytes[f].fetch_add(uploadBytes, std::memory_order_relaxed);
    c.mode[f].store(mode, std::memory_order_relaxed);
    if (((w | h) & 3u) != 0u) c.non4[f].fetch_add(1, std::memory_order_relaxed);
    const uint64_t n = c.total.fetch_add(1, std::memory_order_relaxed) + 1u;
    if ((n % 500u) != 0u) return;
    std::string line;
    char buf[192];
    for (uint32_t i = 0; i < 64u; ++i) {
        const uint64_t cnt = c.count[i].load(std::memory_order_relaxed);
        if (cnt == 0) continue;
        std::snprintf(buf, sizeof buf, " [%u %s mode=%u n=%llu upMB=%.1f non4=%llu signed=%llu gamma=%llu]",
                      i, native::TextureFormatName(i), c.mode[i].load(std::memory_order_relaxed),
                      static_cast<unsigned long long>(cnt),
                      static_cast<double>(c.bytes[i].load(std::memory_order_relaxed)) / 1048576.0,
                      static_cast<unsigned long long>(c.non4[i].load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(c.signedBind[i].load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(c.gammaBind[i].load(std::memory_order_relaxed)));
        line += buf;
    }
    MCLA_LOG_ERROR("TEX-FMT-CENSUS imports={} bc={}{}", n, native::BcUploadEnabled() ? 1 : 0, line);
}

bool BcVerifyOn() {
    static const bool on = MclaEnvFlagOn("MCLA_BC_UPLOAD_VERIFY");
    return on;
}

uint32_t BcVerifyLimit() {
    static const uint32_t n = [] {
        const char* e = std::getenv("MCLA_BC_UPLOAD_VERIFY_N");
        return (e && *e) ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : 64u;
    }();
    return n;
}

std::atomic<uint32_t> g_bcVerifyStarted[64] = {};
std::atomic<uint64_t> g_bcVerifyTex{0}, g_bcVerifyLevels{0}, g_bcVerifyBadLevels{0}, g_bcVerifyBadTexels{0};

bool BcVerifyLevel(const native::TextureImportPlan& plan, uint32_t level, uint32_t mipW, uint32_t mipH,
                   uint32_t blocksX, uint32_t blocksY, uint64_t srcPitch, const uint8_t* src,
                   uint32_t srcBytes, const uint8_t* dst, uint64_t dstPitch, DXGI_FORMAT footprintFmt) {
    native::TextureImportPlan vp = plan;
    vp.mode = native::TextureUploadMode::CpuExpand;
    vp.importDxgiFormat = plan.xenosFormat == 59u ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    vp.blocksX = blocksX;
    vp.blocksY = blocksY;
    vp.arraySize = 1;
    vp.linearByteSize = static_cast<uint32_t>(srcPitch * blocksY);
    const uint32_t texelBytes = plan.xenosFormat == 59u ? 1u : 4u;
    std::vector<uint8_t> gathered(static_cast<size_t>(srcPitch * blocksY));
    for (uint32_t y = 0; y < blocksY; ++y)
        std::memcpy(gathered.data() + static_cast<size_t>(y) * srcPitch, dst + static_cast<size_t>(y) * dstPitch,
                    static_cast<size_t>(srcPitch));
    std::vector<uint8_t> oldPx, newPx;
    const bool okOld = native::ExpandTextureToImportBytes(vp, src, srcBytes, oldPx, nullptr);
    const bool okNew = native::ExpandTextureToImportBytes(vp, gathered.data(), static_cast<uint32_t>(gathered.size()), newPx, nullptr);
    const bool fmtOk = static_cast<uint32_t>(footprintFmt) == plan.nativeDxgiFormat ||
                       static_cast<uint32_t>(footprintFmt) + 1u == plan.nativeDxgiFormat;
    uint64_t bad = 0;
    uint32_t firstX = 0, firstY = 0;
    if (okOld && okNew) {
        const size_t stride = static_cast<size_t>(blocksX) * 4u * texelBytes;
        for (uint32_t y = 0; y < mipH; ++y) {
            for (uint32_t x = 0; x < mipW; ++x) {
                const size_t o = static_cast<size_t>(y) * stride + static_cast<size_t>(x) * texelBytes;
                if (std::memcmp(oldPx.data() + o, newPx.data() + o, texelBytes) != 0) {
                    if (bad == 0) { firstX = x; firstY = y; }
                    ++bad;
                }
            }
        }
    }
    g_bcVerifyLevels.fetch_add(1, std::memory_order_relaxed);
    const bool good = okOld && okNew && fmtOk && bad == 0;
    if (!good) {
        g_bcVerifyBadTexels.fetch_add(bad, std::memory_order_relaxed);
        const uint64_t nb = g_bcVerifyBadLevels.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (nb <= 32u)
            MCLA_LOG_ERROR("BC-VERIFY-MISMATCH #{} fmt={} {} mip={} {}x{} okOld={} okNew={} fmtOk={} fp={} bad={} first=({},{})",
                           nb, plan.xenosFormat, plan.formatName, level, mipW, mipH, okOld ? 1 : 0, okNew ? 1 : 0,
                           fmtOk ? 1 : 0, static_cast<uint32_t>(footprintFmt), bad, firstX, firstY);
    }
    return good;
}

constexpr uint32_t kMaxCountedPrimTypes = 32;
uint64_t g_primTypeRefusals[kMaxCountedPrimTypes] = {};
uint64_t g_primTypeRefusalOther = 0;
uint64_t g_textureImportRefusals[32] = {};
uint64_t g_textureImportRefusalOther = 0;
uint64_t g_resolveRefusals = 0;
uint64_t g_samplerRefusals = 0;
uint64_t g_textureBindRefusals = 0;
uint64_t g_layoutRefusals = 0;

uint64_t g_textureImportPlans = 0;
uint64_t g_textureImportOk = 0;
uint64_t g_textureImportBackendRefusals[static_cast<uint32_t>(
    D3D12Backend::TextureBackendRefusal::kCount)] = {};

constexpr uint64_t kRefuseLogFirst = 8;
constexpr uint64_t kRefuseLogEvery = 200;
inline bool ShouldLogRefusal(uint64_t n) {
    return n <= kRefuseLogFirst || (n % kRefuseLogEvery) == 0;
}

static void PublishClipDisableExtent(const char* site, uint32_t extentX,
                                     uint32_t extentY, uint64_t drawsIssued) {
    static std::atomic<uint64_t> s_publications{0};
    const uint64_t n = s_publications.fetch_add(1, std::memory_order_relaxed) + 1;

    renderer::ClipDisableRescaleConstants before{};
    const bool validBefore = renderer::QueryClipDisableRescale(&before);

    const bool accepted = renderer::SetClipDisableViewportExtent(extentX, extentY);

    renderer::ClipDisableRescaleConstants after{};
    const bool validAfter = renderer::QueryClipDisableRescale(&after);

    if (!accepted || !validAfter) {

        MCLA_LOG_ERROR(
            "CLIPEXTENT-PUBLISHED #{} site={} extent={}x{} accepted={} "
            "validBefore={} validAfter={} drawsAtPublish={} "
            "ndcScale=({},{},{}) ndcOffset=({},{},{}) -- REFUSED: no usable "
            "extent was installed, so a vertex shader translated from here on "
            "bakes the identity form. Nothing was substituted for the zero.",
            n, site, extentX, extentY, accepted ? 1 : 0, validBefore ? 1 : 0,
            validAfter ? 1 : 0, drawsIssued, after.scaleX, after.scaleY,
            after.scaleZ, after.offsetX, after.offsetY, after.offsetZ);
        return;
    }

    if (!ShouldLogRefusal(n)) return;
    MCLA_LOG_INFO(
        "CLIPEXTENT-PUBLISHED #{} site={} extent={}x{} accepted={} "
        "validBefore={} validAfter={} drawsAtPublish={} "
        "ndcScale=({},{},{}) ndcOffset=({},{},{})",
        n, site, extentX, extentY, accepted ? 1 : 0, validBefore ? 1 : 0,
        validAfter ? 1 : 0, drawsIssued, after.scaleX, after.scaleY,
        after.scaleZ, after.offsetX, after.offsetY, after.offsetZ);
}

constexpr float kPlaceholderBackBufferClear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

static const bool g_p0BlackProbe = [] {
    const char* e = std::getenv("MCLA_P0_BLACK_PROBE");
    return e != nullptr && e[0] == '1';
}();
static const bool g_p0BlackProbeAll = [] {
    const char* e = std::getenv("MCLA_P0_BLACK_PROBE_ALL");
    return e != nullptr && e[0] == '1';
}();

static __declspec(noinline) bool TryOMSetRenderTargets(
    ID3D12GraphicsCommandList* list, UINT numRtvs,
    const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single,
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsv, unsigned long* codeOut) {

    const bool prevSafeExcept = t_inSafeExcept;
    t_inSafeExcept = true;
    __try {
        list->OMSetRenderTargets(numRtvs, rtvs, single, dsv);
        t_inSafeExcept = prevSafeExcept;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t_inSafeExcept = prevSafeExcept;
        *codeOut = static_cast<unsigned long>(GetExceptionCode());
        return false;
    }
}
static std::atomic<uint32_t> s_omsetFaults{0};
static std::atomic<bool> s_omsetLatchLogged{false};
}

static void InvalidateDrawCaches();

static bool s_heapsBound = false;
static ID3D12RootSignature* s_boundRootSig = nullptr;
static ID3D12PipelineState* s_boundPso = nullptr;
static int32_t s_boundStencilRef = -1;
static std::atomic<uint32_t> g_stencilDraws{0}, g_stencilRefSets{0};
static D3D12_PRIMITIVE_TOPOLOGY s_boundTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
static D3D12_GPU_DESCRIPTOR_HANDLE s_boundSrvTableGpu = {};
static D3D12_GPU_DESCRIPTOR_HANDLE s_boundSamplerTableGpu = {};
static D3D12_GPU_VIRTUAL_ADDRESS s_boundCbGpu = 0;
static D3D12_GPU_VIRTUAL_ADDRESS s_boundPsGpu = 0;
static size_t s_uploadPeakBytes = 0;
static void InvalidateBoundState() {
    s_heapsBound = false;
    s_boundRootSig = nullptr;
    s_boundPso = nullptr;
    s_boundStencilRef = -1;
    s_boundTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    s_boundSrvTableGpu = {};
    s_boundSamplerTableGpu = {};
    s_boundCbGpu = 0;
    s_boundPsGpu = 0;
}

D3D12Backend* GetD3D12Backend() {
    return &g_d3d12Backend;
}

bool D3D12Backend::MapXenosPrimType(uint32_t primType, D3D_PRIMITIVE_TOPOLOGY& out,
                                    bool hasGeometryStage) {
    switch (primType) {
        case 0x01: {

            static std::atomic<uint64_t> s_points{0};
            const uint64_t n = s_points.fetch_add(1, std::memory_order_relaxed) + 1;
            if (ShouldLogRefusal(n))
                MCLA_LOG_WARN("PC-POINTLIST #{} drawn as raw 1px points (no sprite expansion)", n);
            out = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; return true;
        }
        case 0x02: out = D3D_PRIMITIVE_TOPOLOGY_LINELIST;      return true;
        case 0x03: out = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;     return true;
        case 0x04: out = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;  return true;
        case 0x05: out = D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN;   return true;
        case 0x06: out = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; return true;

        case 0x08:
            if (hasGeometryStage) {
                out = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
                return true;
            }
            break;

        default: break;
    }

    const uint64_t n = (primType < kMaxCountedPrimTypes)
                           ? ++g_primTypeRefusals[primType]
                           : ++g_primTypeRefusalOther;
    if (ShouldLogRefusal(n)) {

        MCLA_LOG_WARN("D3D12Backend: prim_type 0x{:02X} unmappable, refused #{} "
                      "(total={}) -- the TOPOLOGY is not the problem: D3D12 has "
                      "exactly the topology the reference uses for this "
                      "prim_type (TRIANGLELIST, d3d12_command_processor.cc:"
                      "2307-2310). The blocker is that the PSO in hand carries "
                      "NO geometry stage, so the rectangle's 4th vertex would "
                      "never be generated and TRIANGLELIST would draw ONE of "
                      "its TWO triangles. The stage is built and compiled by "
                      "PipelineCache for a key that names kGeomStageRectangleList "
                      "(hasGeometryStage, above); it is bound only when "
                      "GetOrCompile returns THAT PSO. Counted separately in the "
                      "cache: PC-RECT-OFFERED (asked), geomStageCreated (built), "
                      "and PipelineCache::Stats().geomStageWaited/geomStageWaitFailed",
                      primType, n, PrimTypeRefusalTotal());
    }
    return false;
}

uint64_t D3D12Backend::PrimTypeRefusalCount(uint32_t primType) {
    return primType < kMaxCountedPrimTypes ? g_primTypeRefusals[primType]
                                           : g_primTypeRefusalOther;
}

uint64_t D3D12Backend::PrimTypeRefusalTotal() {
    uint64_t total = g_primTypeRefusalOther;
    for (uint32_t i = 0; i < kMaxCountedPrimTypes; ++i) total += g_primTypeRefusals[i];
    return total;
}

D3D12Backend::D3D12Backend() = default;

D3D12Backend::~D3D12Backend() {
    Shutdown();
}

bool D3D12Backend::PrecachePipelines() {
    auto backend = std::make_unique<D3D12Backend>();
    if (!backend->CreateDevice() || !backend->CreateTestRootSignature()) return false;
    return backend->m_pipelineCache.Precache(backend->m_device, backend->m_rootSignature);
}

bool D3D12Backend::Initialize(HWND hwnd, uint32_t width, uint32_t height) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);

    if (m_initialized) return true;
    auto& cv = mcla::cvar::CVarSystem::Instance();
    uint64_t softMb = static_cast<uint64_t>(std::max(256, cv.GetInt("mcla_texture_cache_soft_mb")));
    uint64_t hardMb = static_cast<uint64_t>(std::max(256, cv.GetInt("mcla_texture_cache_hard_mb")));
    m_textureCache.SetBudgets(softMb << 20, hardMb << 20);
    MCLA_LOG_INFO("TEXTURE-CACHE-BUDGET soft={}MB hard={}MB", softMb, hardMb);
    auto p0Sink = [](const std::string& row) { MCLA_LOG_INFO("{}", row); };
    p0_audit::Global().Initialize(p0Sink);
    if (p0_audit::Global().Enabled(p0_audit::kMaskFixture))
        p0_audit::RunBuiltInFixtures(p0Sink);
    mcla::diag::RegisterGrowth("d3d12-backend", [this] {
        return fmt::format("texCache n={} MB={} resCache n={} pso n={} texPoolSlots={} poolFree={} srvStagingNext={} srvFree={} frameUploadRes={} rtCache={} dsCache={} resolved={} resolvedAlt={} resolvedLastColour={} retiredTargets={} resourceStates={} texProbes={} fbHost={}MB stencilDraws={} stencilRefSets={}",
            m_textureCache.Size(), m_textureCache.ResidentBytes() >> 20, m_resourceCache.Size(), m_pipelineCache.Size(),
            m_texturePoolSlots.size(), m_texturePoolFree.size(), m_srvStagingNext, m_srvStagingFree.size(), m_frameUploadResources.size(),
            m_rtCache.size(), m_dsCache.size(), m_resolved.size(), m_resolvedAlt.size(), m_resolvedLastColour.size(), m_retiredTargets.size(),
            m_resourceStates.size(), m_texProbes.size(), m_fbHost.size() >> 20, g_stencilDraws.load(), g_stencilRefSets.load());
    });
    if (!hwnd) {
        MCLA_LOG_ERROR("D3D12Backend: Null HWND passed to Initialize");
        return false;
    }

    m_hwnd = hwnd;
    m_width = (width > 0) ? width : 1280;
    m_height = (height > 0) ? height : 720;
    m_isMinimized = false;

    PublishClipDisableExtent("init", m_width, m_height, m_cachePipelineDraws);

    MCLA_LOG_INFO("D3D12Backend: Initializing backend for HWND 0x{:X} ({}x{})",
                reinterpret_cast<uintptr_t>(hwnd), m_width, m_height);
    DWORD winThread = GetWindowThreadProcessId(hwnd, nullptr);
    DWORD curThread = GetCurrentThreadId();
    MCLA_LOG_INFO("D3D12Backend: window owner thread={} calling thread={} {}",
                winThread, curThread, winThread == curThread ? "(MATCH)" : "(MISMATCH)");
    {
        char cls[256] = {};
        GetClassNameA(hwnd, cls, 256);
        MCLA_LOG_INFO("D3D12Backend: window class='{}' visible={}",
                    cls, IsWindowVisible(hwnd) ? 1 : 0);
    }

    if (!CreateDevice()) return false;
    if (!CreateCommandObjects()) return false;
    if (!CreateCopyQueue()) return false;
    if (!CreateSwapChain(hwnd, m_width, m_height)) return false;
    if (!CreateRenderTargets()) return false;
    if (!CreateSyncObjects()) return false;
    if (!CreateUploadHeap()) return false;
    if (!CreateTestRootSignature()) return false;

    if (!CreatePrecompiledRootSignature()) {
        MCLA_LOG_WARN("D3D12Backend: precompiled root signature unavailable; "
                      "pre-compiled shaders will not be substitutable yet");
    }
    if (!CreatePrecompiledDescriptorHeaps()) {
        MCLA_LOG_WARN("D3D12Backend: precompiled descriptor heaps unavailable; "
                      "pre-compiled shaders will not be substitutable yet");
    }
    if (!CreatePrecompiledSharedConstantsBuffer()) {
        MCLA_LOG_WARN("D3D12Backend: precompiled SharedConstants buffer unavailable; "
                      "pre-compiled shaders will not be substitutable yet");
    }
    if (!CreatePrecompiledTestPipeline()) {
        MCLA_LOG_WARN("D3D12Backend: precompiled test PSO unavailable; "
                      "pre-compiled shaders will not be substitutable yet");
    }
    if (!CreateTestPipeline()) return false;
    if (!CreateStaticIndexBuffer()) return false;
    if (!CreateSrvHeap()) return false;
    if (!CreateStagingSrvHeap()) return false;
    if (!CreateSamplerHeap()) return false;

    {
        uint32_t offender = 0;
        if (!native::VerifyResolvableColumnMatchesXeniaColorFormat(&offender)) {
            MCLA_LOG_ERROR("D3D12Backend: format table isResolvable disagrees with Xenia "
                           "ColorFormat at xenosFormat {} ({}) -- resolve refusals are untrusted",
                           offender, native::TextureFormatName(offender));
        }
    }

    if (!EnsureMipGenPipeline()) {
        MCLA_LOG_ERROR("D3D12Backend: mipgen PSO warm-up failed at init; GenerateMipmaps will "
                       "refuse every mip chain until this is fixed");
    }

    m_pipelineCache.StartWorker(m_device, m_rootSignature);
    m_pipelineCache.SetFallbackPipeline(m_testPipeline);

    const char* aspectEnv = std::getenv("MCLA_ASPECT_RATIO");
    m_graphicsSettings.guestAspectRatio = AspectFromSetting(
        (aspectEnv && aspectEnv[0]) ? std::string_view(aspectEnv)
                                    : std::string_view(mcla::cvar::CVarSystem::Instance().GetString("mcla_aspect_ratio")));
    if (const char* hudEnv = std::getenv("MCLA_HUD_SCALE"); hudEnv && hudEnv[0]) {
        const float hs = std::strtof(hudEnv, nullptr);
        if (hs >= 0.5f && hs <= 1.5f && std::isfinite(hs)) {
            m_graphicsSettings.hudScale = hs;
        }
    }
    MCLA_LOG_INFO("P1-ASPECT aspect={:.4f} hudScale={:.2f} (off: MCLA_NO_ULTRAWIDE=1)",
                  m_graphicsSettings.guestAspectRatio, m_graphicsSettings.hudScale);

    const int msaaGuardMode =
        mcla::cvar::CVarSystem::Instance().GetInt("mcla_d3d12_msaa_line_guard");
    m_msaaLineGuardEnabled =
        (msaaGuardMode == 1) || (msaaGuardMode < 0 && m_adapterVendorId == 0x1002u);
    MCLA_LOG_INFO("MSAA-LINE-GUARD vendor=0x{:04X} mode={} active={} "
                  "guardPSOs=NONE rtSamples=1 drawsDiverted=0",
                  m_adapterVendorId, msaaGuardMode,
                  m_msaaLineGuardEnabled ? 1 : 0);

    const char* warmUpload = std::getenv("MCLA_PREWARM_TEX_UPLOAD");
    const char* noPlacedTextures = std::getenv("MCLA_NO_PLACED_TEX");
    if (warmUpload && warmUpload[0] == '1' && (!noPlacedTextures || noPlacedTextures[0] != '1')) {
        for (unsigned i = 0; i < 2; ++i) {
            if (!AddTexUploadChunk(kTexUploadChunkBytes)) break;
        }
    }
    m_initialized = true;
    MCLA_LOG_INFO("D3D12Backend: Successfully initialized D3D12 native renderer skeleton + Phase 3 test pipeline");
    return true;
}

bool D3D12Backend::CreateDevice() {
    UINT dxgiFactoryFlags = 0;
    bool debugLayerRequested = false;
    bool infoQueueRequested = false;

    {
        char debugLayerSetting[2] = {};
        const DWORD debugLayerSettingSize = GetEnvironmentVariableA(
            "MCLA_D3D12_DEBUG_LAYER", debugLayerSetting,
            static_cast<DWORD>(sizeof(debugLayerSetting)));
#if !defined(NDEBUG)
        constexpr bool kDebugLayerEnabledByDefault = true;
#else
        constexpr bool kDebugLayerEnabledByDefault = false;
#endif

        char infoQueueSetting[2] = {};
        const DWORD infoQueueSettingSize = GetEnvironmentVariableA(
            "MCLA_D3D12_INFOQUEUE", infoQueueSetting,
            static_cast<DWORD>(sizeof(infoQueueSetting)));
        infoQueueRequested =
            (infoQueueSettingSize == 1 && infoQueueSetting[0] == '1');
        debugLayerRequested =
            kDebugLayerEnabledByDefault || infoQueueRequested ||
            (debugLayerSettingSize == 1 && debugLayerSetting[0] == '1');
        if (debugLayerRequested) {
            Microsoft::WRL::ComPtr<ID3D12Debug> debugController;
            const HRESULT debugHr =
                D3D12GetDebugInterface(IID_PPV_ARGS(&debugController));
            if (SUCCEEDED(debugHr)) {
                debugController->EnableDebugLayer();
                dxgiFactoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
                MCLA_LOG_INFO("D3D12Backend: Direct3D 12 Debug Layer enabled");
            } else {
                MCLA_LOG_WARN(
                    "D3D12Backend: debug layer requested but "
                    "D3D12GetDebugInterface failed with hr=0x{:08X}",
                    static_cast<uint32_t>(debugHr));
            }
        }
    }

    HRESULT hr = CreateDXGIFactory2(dxgiFactoryFlags, IID_PPV_ARGS(&m_factory));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateDXGIFactory2 failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> hardwareAdapter;
    bool adapterSelected = false;
    for (UINT adapterIndex = 0; SUCCEEDED(m_factory->EnumAdapters1(adapterIndex, &hardwareAdapter)); ++adapterIndex) {
        DXGI_ADAPTER_DESC1 desc;
        hardwareAdapter->GetDesc1(&desc);

        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        if (SUCCEEDED(D3D12CreateDevice(hardwareAdapter.Get(), D3D_FEATURE_LEVEL_11_0, _uuidof(ID3D12Device), nullptr))) {

            m_adapterVendorId = desc.VendorId;
            char descBuf[128] = {};
            size_t converted = 0;
            wcstombs_s(&converted, descBuf, sizeof(descBuf) - 1, desc.Description, _TRUNCATE);
            MCLA_LOG_INFO("D3D12Backend: Selected GPU adapter: {}", descBuf);
            adapterSelected = true;
            break;
        }
    }

    if (!adapterSelected) {

        MCLA_LOG_WARN("D3D12Backend: No hardware D3D12 adapter found, attempting WARP software adapter");
        hardwareAdapter = nullptr;
        m_factory->EnumWarpAdapter(IID_PPV_ARGS(&hardwareAdapter));
        if (hardwareAdapter) {
            DXGI_ADAPTER_DESC1 warpDesc{};
            hardwareAdapter->GetDesc1(&warpDesc);
            m_adapterVendorId = warpDesc.VendorId;
        }
    }

    if (!hardwareAdapter) {
        MCLA_LOG_ERROR("D3D12Backend: No D3D12-capable adapter (hardware or WARP) available");
        return false;
    }

    constexpr D3D_FEATURE_LEVEL kRequestedFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    hr = D3D12CreateDevice(hardwareAdapter.Get(), kRequestedFeatureLevel, IID_PPV_ARGS(&m_device));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: D3D12CreateDevice failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    if (debugLayerRequested) {
        const HRESULT iqHr = m_device.As(&m_infoQueue);
        if (SUCCEEDED(iqHr) && m_infoQueue) {
            m_infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
            m_infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
            m_infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, FALSE);
            m_infoQueue->ClearStoredMessages();
            m_infoQueue->AddApplicationMessage(
                D3D12_MESSAGE_SEVERITY_INFO, "MCLA info-queue self-test");
            const uint64_t selfN = m_infoQueue->GetNumStoredMessages();
            alignas(8) uint8_t selfBuf[1024];
            SIZE_T selfLen = 0;
            const HRESULT selfHr = m_infoQueue->GetMessage(
                0u, reinterpret_cast<D3D12_MESSAGE*>(selfBuf), &selfLen);
            m_infoQueue->ClearStoredMessages();
            MCLA_LOG_ERROR("D3D12-INFOQUEUE-SELFTEST stored={} getHr=0x{:08X} "
                           "len={} -- 1 means the queue really arms and "
                           "0 means the debug layer is a no-op on this machine",
                           selfN, static_cast<uint32_t>(selfHr),
                           static_cast<unsigned long long>(selfLen));
        } else {
            MCLA_LOG_WARN("D3D12Backend: debug layer on but ID3D12InfoQueue "
                          "unavailable hr=0x{:08X}", static_cast<uint32_t>(iqHr));
        }
    }

    if (debugLayerRequested && m_infoQueue) {
        Microsoft::WRL::ComPtr<ID3D12InfoQueue1> iq1;
        if (SUCCEEDED(m_infoQueue.As(&iq1))) {
            DWORD cookie = 0;
            const HRESULT cbHr = iq1->RegisterMessageCallback(
                [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id,
                   LPCSTR desc, void*) {

                    static std::atomic<uint8_t> perId[4096]{};
                    const uint32_t slot = static_cast<uint32_t>(id) & 4095u;
                    if (sev <= D3D12_MESSAGE_SEVERITY_ERROR && perId[slot].fetch_add(1) < 3)
                        MCLA_LOG_ERROR("D3D12-DEBUGLAYER sev={} id={} {}", static_cast<int>(sev),
                                       static_cast<int>(id), desc ? desc : "");
                },
                D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
            MCLA_LOG_INFO("D3D12Backend: InfoQueue1 message callback hr=0x{:08X}",
                          static_cast<uint32_t>(cbHr));
        }
    }

    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel = {};
    shaderModel.HighestShaderModel = D3D_SHADER_MODEL_6_0;
    const HRESULT shaderModelHr = m_device->CheckFeatureSupport(
        D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel));
    if (SUCCEEDED(shaderModelHr)) {
        m_caps.shaderModel = static_cast<uint32_t>(shaderModel.HighestShaderModel);
        MCLA_LOG_INFO("D3D12Backend: shader model capability query requested=0x{:X} "
                      "highestSupported=0x{:X}",
                      static_cast<uint32_t>(D3D_SHADER_MODEL_6_0),
                      static_cast<uint32_t>(shaderModel.HighestShaderModel));
    } else {
        MCLA_LOG_WARN("D3D12Backend: shader model capability query failed "
                      "hr=0x{:08X}",
                      static_cast<uint32_t>(shaderModelHr));
    }
    ProbeDeviceCapabilities();

    {
        const D3D_FEATURE_LEVEL actual = kRequestedFeatureLevel;
        m_featureLevel = actual;
        const bool gsCapable = actual >= D3D_FEATURE_LEVEL_11_0;
        m_geometryStageSupported = gsCapable;

        m_pipelineCache.SetGeometryStageSupported(gsCapable);
        MCLA_LOG_INFO("D3D12Backend: feature level 0x{:04X} ({}) geometry-stage "
                      "capable = {} -- F-653",
                      static_cast<uint32_t>(actual),
                      actual == D3D_FEATURE_LEVEL_12_0 ? "12.0"
                      : actual == D3D_FEATURE_LEVEL_11_1 ? "11.1"
                      : actual == D3D_FEATURE_LEVEL_11_0 ? "11.0"
                      : actual == D3D_FEATURE_LEVEL_10_1 ? "10.1"
                      : actual == D3D_FEATURE_LEVEL_10_0 ? "10.0"
                                                         : "9.x",
                      gsCapable ? "yes" : "NO (rectangle draws will refuse)");
    }

    return true;
}

uint32_t D3D12Backend::ConfiguredMtWorkerCount() {
    static const uint32_t s_workers = []() -> uint32_t {
        const char* noMt = std::getenv("MCLA_NO_MT_BURSTS");
        if (noMt && noMt[0] == '1') return 1u;
        auto parseCount = [](const char* e, uint32_t& out) -> bool {
            if (!e || !e[0]) return false;
            char* end = nullptr;
            const unsigned long v = std::strtoul(e, &end, 10);
            if (end == e) return false;
            out = (v <= 1) ? 1u : std::min<uint32_t>(static_cast<uint32_t>(v), kMaxMtRecorders);
            return true;
        };
        uint32_t n = 1;
        if (parseCount(std::getenv("MCLA_MT_WORKERS"), n)) return n;
        return 1u;
    }();
    return s_workers;
}

bool D3D12Backend::UploadPersistentGeo(uint64_t key, uint64_t contentHash,
                                       const void* data, uint32_t sizeBytes,
                                       D3D12_RESOURCE_STATES targetState,
                                       D3D12_GPU_VIRTUAL_ADDRESS& outGpuVa,
                                       std::vector<uint64_t>* outEvictedKeys) {
    outGpuVa = 0;
    if (outEvictedKeys) outEvictedKeys->clear();
    if (key == 0 || !data || sizeBytes == 0 || sizeBytes > (64u << 20)) return false;
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_device || !m_commandList || !m_mainListOpen) return false;

    auto existing = m_persistentGeoCache.find(key);
    if (existing != m_persistentGeoCache.end()) {
        if (existing->second.resource && existing->second.contentHash == contentHash &&
            existing->second.sizeBytes == sizeBytes) {
            existing->second.lastUsedSeq = ++m_persistentGeoUseSeq;
            outGpuVa = existing->second.gpuVa;
            return true;
        }
        RetirePersistentGeo(existing->second);
        m_persistentGeoBytes -= existing->second.sizeBytes;
        m_persistentGeoCache.erase(existing);
    }

    static const bool s_legacyGeo = MclaEnvFlagOn("MCLA_NO_PLACED_GEO");
    const auto overBudget = [&] {
        return !m_persistentGeoCache.empty() &&
               (m_persistentGeoCache.size() >= kMaxPersistentGeoEntries ||
                m_persistentGeoBytes + sizeBytes > kMaxPersistentGeoBytes);
    };
    if (!s_legacyGeo && overBudget()) {
        std::vector<std::pair<uint64_t, uint64_t>> byAge;
        byAge.reserve(m_persistentGeoCache.size());
        for (const auto& [k, e] : m_persistentGeoCache) byAge.emplace_back(e.lastUsedSeq, k);
        const size_t batch = std::min(byAge.size(), std::max<size_t>(1, byAge.size() / 16));
        std::nth_element(byAge.begin(), byAge.begin() + (batch - 1), byAge.end());
        std::sort(byAge.begin(), byAge.begin() + batch);
        for (size_t i = 0; i < batch; ++i) {
            auto victim = m_persistentGeoCache.find(byAge[i].second);
            if (outEvictedKeys) outEvictedKeys->push_back(victim->first);
            RetirePersistentGeo(victim->second);
            m_persistentGeoBytes -= victim->second.sizeBytes;
            m_persistentGeoCache.erase(victim);
        }
    }
    while (overBudget()) {
        auto victim = m_persistentGeoCache.begin();
        for (auto it = m_persistentGeoCache.begin(); it != m_persistentGeoCache.end(); ++it) {
            if (it->second.lastUsedSeq < victim->second.lastUsedSeq) victim = it;
        }
        if (outEvictedKeys) outEvictedKeys->push_back(victim->first);
        RetirePersistentGeo(victim->second);
        m_persistentGeoBytes -= victim->second.sizeBytes;
        m_persistentGeoCache.erase(victim);
    }

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = sizeBytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Microsoft::WRL::ComPtr<ID3D12Resource> res;
    PersistentGeoEntry ent;
    if (!s_legacyGeo) {
        const uint64_t placedSize = (uint64_t(sizeBytes) + D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1) &
                                    ~uint64_t(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1);
        uint32_t hi = UINT32_MAX;
        uint64_t off = 0;
        if (AllocateTextureHeapRange(placedSize, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, hi, off, true)) {
            if (SUCCEEDED(m_device->CreatePlacedResource(m_geoHeaps[hi & ~kGeoHeapBit].heap.Get(), off, &rd,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&res))) && res) {
                ent.heapIndex = hi;
                ent.heapOffset = off;
                ent.heapSize = placedSize;
            } else {
                res.Reset();
                FreeTextureHeapRange(hi, off, placedSize);
            }
        }
    }
    if (!res && (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&res))) || !res)) {
        return false;
    }

    ID3D12Resource* uploadRes = nullptr;
    uint8_t* uploadCpu = nullptr;
    uint64_t uploadOffset = 0;
    if (!AllocateTexUploadSlice(sizeBytes, uploadRes, uploadCpu, uploadOffset) || !uploadRes || !uploadCpu) {
        ent.resource = res;
        RetirePersistentGeo(ent);
        return false;
    }
    std::memcpy(uploadCpu, data, sizeBytes);
    m_commandList->CopyBufferRegion(res.Get(), 0, uploadRes, uploadOffset, sizeBytes);

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = targetState;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);

    ent.gpuVa = res->GetGPUVirtualAddress();
    ent.resource = res;
    ent.contentHash = contentHash;
    ent.sizeBytes = sizeBytes;
    ent.lastUsedSeq = ++m_persistentGeoUseSeq;
    m_persistentGeoBytes += sizeBytes;
    outGpuVa = ent.gpuVa;
    m_persistentGeoCache.emplace(key, std::move(ent));
    return outGpuVa != 0;
}

void D3D12Backend::RetirePersistentGeo(PersistentGeoEntry& e) {
    if (e.resource) RetireTarget(std::move(e.resource));
    if (e.heapIndex != UINT32_MAX) {
        m_retiredPlacedRanges.push_back({ UINT64_MAX, e.heapIndex, e.heapOffset, e.heapSize });
        e.heapIndex = UINT32_MAX;
    }
}

void D3D12Backend::ReleasePersistentGeo(uint64_t key) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    auto it = m_persistentGeoCache.find(key);
    if (it == m_persistentGeoCache.end()) return;
    RetirePersistentGeo(it->second);
    m_persistentGeoBytes -= it->second.sizeBytes;
    m_persistentGeoCache.erase(it);
}

static std::atomic<uint32_t> s_frameSrvRingCursor{0};

bool D3D12Backend::CreateCommandObjects() {
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    HRESULT hr = m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_commandQueue));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCommandQueue failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    for (uint32_t i = 0; i < kBufferCount; ++i) {
        hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_commandAllocators[i]));
        if (FAILED(hr)) {
            MCLA_LOG_ERROR("D3D12Backend: CreateCommandAllocator[{}] failed with hr=0x{:08X}", i, static_cast<uint32_t>(hr));
            return false;
        }
    }

    hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_commandAllocators[0].Get(), nullptr, IID_PPV_ARGS(&m_commandList));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCommandList failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    m_commandList->Close();
    m_mainListOpen = false;

    {
        const uint32_t n = ConfiguredMtWorkerCount();
        m_mtRecorderCount = n;
        const uint32_t ringCap = SrvRingTablesPerFrame();
        static const bool s_noSrvRingExpand = MclaEnvFlagOn("MCLA_NO_SRV_RING_EXPAND");
        if (m_mtRecorderCount > 1) {
            if (!s_noSrvRingExpand) {

                m_mainSrvRingTables = ringCap;
                m_mtSrvRingTablesPerRecorder = ringCap;
                for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
                    m_mtSrvRingBase[r] = 0;
                    m_mtSrvRingOffset[r] = 0;
                    m_mtRecorderState[r] = DrawRecorder{};
                    m_mtRecorderState[r].index = r;
                    for (uint32_t f = 0; f < kBufferCount; ++f) {
                        hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_mtAllocators[f][r]));
                        if (FAILED(hr)) {
                            MCLA_LOG_ERROR("D3D12Backend: CreateCommandAllocator MT[f={} r={}] failed hr=0x{:08X}", f, r, static_cast<uint32_t>(hr));
                            m_mtRecorderCount = 1;
                            m_mainSrvRingTables = ringCap;
                            m_mtSrvRingTablesPerRecorder = ringCap;
                            return true;
                        }
                    }
                    hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_mtAllocators[0][r].Get(), nullptr, IID_PPV_ARGS(&m_mtCommandLists[r]));
                    if (FAILED(hr)) {
                        MCLA_LOG_ERROR("D3D12Backend: CreateCommandList MT[r={}] failed hr=0x{:08X}", r, static_cast<uint32_t>(hr));
                        m_mtRecorderCount = 1;
                        m_mainSrvRingTables = ringCap;
                        m_mtSrvRingTablesPerRecorder = ringCap;
                        return true;
                    }
                    m_mtCommandLists[r]->Close();
                    m_mtRecorderState[r].list = m_mtCommandLists[r].Get();
                    m_mtRecorderState[r].listOpen = false;
                }
                MCLA_LOG_INFO("D3D12Backend: SRV ring expand active: dynamic cursor over full ringCap={} tables/frame (W={}, main srvTables={}, worker srvTables={})",
                              ringCap, m_mtRecorderCount, m_mainSrvRingTables, m_mtSrvRingTablesPerRecorder);
            } else {

                m_mtSrvRingTablesPerRecorder = ringCap / (m_mtRecorderCount + 1);
                m_mainSrvRingTables = ringCap - m_mtRecorderCount * m_mtSrvRingTablesPerRecorder;
                for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
                    m_mtSrvRingBase[r] = m_mainSrvRingTables + r * m_mtSrvRingTablesPerRecorder;
                    m_mtSrvRingOffset[r] = 0;
                    m_mtRecorderState[r] = DrawRecorder{};
                    m_mtRecorderState[r].index = r;
                    for (uint32_t f = 0; f < kBufferCount; ++f) {
                        hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_mtAllocators[f][r]));
                        if (FAILED(hr)) {
                            MCLA_LOG_ERROR("D3D12Backend: CreateCommandAllocator MT[f={} r={}] failed hr=0x{:08X}", f, r, static_cast<uint32_t>(hr));
                            m_mtRecorderCount = 1;
                            m_mainSrvRingTables = ringCap;
                            m_mtSrvRingTablesPerRecorder = ringCap;
                            return true;
                        }
                    }
                    hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_mtAllocators[0][r].Get(), nullptr, IID_PPV_ARGS(&m_mtCommandLists[r]));
                    if (FAILED(hr)) {
                        MCLA_LOG_ERROR("D3D12Backend: CreateCommandList MT[r={}] failed hr=0x{:08X}", r, static_cast<uint32_t>(hr));
                        m_mtRecorderCount = 1;
                        m_mainSrvRingTables = ringCap;
                        m_mtSrvRingTablesPerRecorder = ringCap;
                        return true;
                    }
                    m_mtCommandLists[r]->Close();
                    m_mtRecorderState[r].list = m_mtCommandLists[r].Get();
                    m_mtRecorderState[r].listOpen = false;
                }
                MCLA_LOG_INFO("D3D12Backend: MT recorders enabled W={} (main srvTables={}, worker srvTables={})",
                              m_mtRecorderCount, m_mainSrvRingTables, m_mtSrvRingTablesPerRecorder);
            }
        } else {
            m_mainSrvRingTables = ringCap;
            m_mtSrvRingTablesPerRecorder = ringCap;
            MCLA_LOG_INFO("D3D12Backend: MT workers disabled (W=1, main srvTables={})", m_mainSrvRingTables);
        }
    }
    return true;
}

bool D3D12Backend::CreateCopyQueue() {
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;

    HRESULT hr = m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_copyQueue));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCopyQueue failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&m_copyAllocator));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCopyAllocator failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, m_copyAllocator.Get(), nullptr, IID_PPV_ARGS(&m_copyCommandList));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCopyCommandList failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    m_copyCommandList->Close();

    MCLA_LOG_INFO("D3D12Backend: Copy queue created (type=COPY)");
    return true;
}

bool D3D12Backend::CreateSwapChain(HWND hwnd, uint32_t width, uint32_t height) {
    const uint32_t requestedW = width, requestedH = height;

    const char* dispMode = std::getenv("MCLA_DISPLAY_MODE");
    static const bool s_smallFsSwap = [] {
        const char* opt = std::getenv("MCLA_SMALL_FS_SWAP");
        return opt && opt[0] == '1';
    }();
    if (s_smallFsSwap) { width = 1280; height = 720; }
    m_swapW = width;
    m_swapH = height;
    MCLA_LOG_ERROR("FS-DISPLAY-FIX swapchain mode={} small={} backbuffer={}x{}",
                   dispMode ? dispMode : "(default)", s_smallFsSwap ? 1 : 0, width, height);
    const char* hdrEnv = std::getenv("MCLA_HDR");
    const bool wantHdr = (hdrEnv && hdrEnv[0] == '1');
    m_swapChainFormat = wantHdr ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    m_hdrActive = false;

    DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
    swapChainDesc.BufferCount = kBufferCount;
    swapChainDesc.Width = width;
    swapChainDesc.Height = height;
    swapChainDesc.Format = m_swapChainFormat;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swapChainDesc.SampleDesc.Count = 1;
    {
        Microsoft::WRL::ComPtr<IDXGIFactory5> f5;
        BOOL allow = FALSE;
        if (SUCCEEDED(m_factory.As(&f5)) &&
            SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
            m_tearingSupported = allow != FALSE;
        if (m_tearingSupported) swapChainDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        const char* e = std::getenv("MCLA_VSYNC");
        m_graphicsSettings.vsync = e && e[0] == '1';
        MCLA_LOG_INFO("D3D12Backend: tearing={} vsync={}", m_tearingSupported ? 1 : 0, m_graphicsSettings.vsync ? 1 : 0);
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
    HRESULT hr = m_factory->CreateSwapChainForHwnd(
        m_commandQueue.Get(),
        hwnd,
        &swapChainDesc,
        nullptr,
        nullptr,
        &swapChain);

    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateSwapChainForHwnd failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    hr = swapChain.As(&m_swapChain);
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: Query IDXGISwapChain3 interface failed");
        return false;
    }
    m_caps.tearingSupported = m_tearingSupported;
    ProbeDisplayCapabilities();
    const HdrPaperWhiteSetting paperWhite = ResolveHdrPaperWhite();
    if (wantHdr) {
        if (m_caps.hdr10SwapChainSupport &&
            SUCCEEDED(m_swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020))) {
            m_hdrActive = true;
            MCLA_LOG_INFO("P2-HDR10 active=1 format=R10G10B10A2_UNORM colorSpace=G2084_P2020 maxNits={:.0f} "
                          "paperWhiteRequested={:.0f} paperWhiteApplied={:.0f} paperWhiteSource={} pqScale={}",
                          m_caps.hdrMaxLuminance, paperWhite.requested, paperWhite.applied,
                          paperWhite.source, HdrPqScaleLiteral(paperWhite.applied));
        } else {
            m_hdrActive = false;
            m_swapChainFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            (void)m_swapChain->ResizeBuffers(kBufferCount, width, height, m_swapChainFormat,
                                             m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
            MCLA_LOG_INFO("P2-HDR10 active=0 fallback=SDR_R8G8B8A8 (hdr10Swap={}) "
                          "paperWhiteRequested={:.0f} paperWhiteApplied={:.0f} paperWhiteSource={}",
                          m_caps.hdr10SwapChainSupport ? 1 : 0, paperWhite.requested,
                          paperWhite.applied, paperWhite.source);
        }
    } else {
        MCLA_LOG_INFO("P2-HDR10 active=0 requested=0 (MCLA_HDR unset) paperWhiteRequested={:.0f} "
                      "paperWhiteApplied={:.0f} paperWhiteSource={}",
                      paperWhite.requested, paperWhite.applied, paperWhite.source);
    }
    if (wantHdr && std::strcmp(paperWhite.source, "env") != 0 && std::strcmp(paperWhite.source, "default") != 0) {
        MCLA_LOG_WARN("P2-HDR10 paperWhite ignored requested={:.0f} applied={:.0f} source={} range=80..480",
                      paperWhite.requested, paperWhite.applied, paperWhite.source);
    }

    static const bool s_tryExclusiveFs = [] {
        const char* mode = std::getenv("MCLA_DISPLAY_MODE");
        const char* off = std::getenv("MCLA_NO_EXCLUSIVE_FS");
        return mode && std::strcmp(mode, "fullscreen") == 0 && !(off && off[0] == '1');
    }();
    constexpr uint64_t kSdlWindowFullscreen = 0x1;
    const uint64_t sdlFlags = GetSdlWindowFlags();
    if (s_tryExclusiveFs) {
        HRESULT fsHr = m_swapChain->SetFullscreenState(TRUE, nullptr);
        const HRESULT resizeHr = SUCCEEDED(fsHr)
            ? m_swapChain->ResizeBuffers(kBufferCount, width, height, m_swapChainFormat,
                                         m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0)
            : E_ABORT;
        BOOL active = FALSE;
        Microsoft::WRL::ComPtr<IDXGIOutput> actualOut;
        HRESULT getHr = m_swapChain->GetFullscreenState(&active, actualOut.GetAddressOf());

        uint32_t actualW = SUCCEEDED(getHr) ? width : 0u;
        uint32_t actualH = SUCCEEDED(getHr) ? height : 0u;
        (void)actualOut;
        MCLA_LOG_ERROR("FULLSCREEN-STATE requested=exclusive setHr=0x{:08X} resizeHr=0x{:08X} active={} getHr=0x{:08X} "
                       "req={}x{} backbuffer={}x{} actual={}x{} sdlFlags=0x{:X} sdlFullscreen={}",
                       static_cast<uint32_t>(fsHr), static_cast<uint32_t>(resizeHr), active ? 1 : 0, static_cast<uint32_t>(getHr),
                       requestedW, requestedH, width, height, actualW, actualH,
                       sdlFlags, (sdlFlags & kSdlWindowFullscreen) ? 1 : 0);
    } else {
        MCLA_LOG_ERROR("FULLSCREEN-STATE requested=none (mode={} or MCLA_NO_EXCLUSIVE_FS=1) "
                       "req={}x{} backbuffer={}x{} sdlFlags=0x{:X} sdlFullscreen={}",
                       dispMode ? dispMode : "(default)", requestedW, requestedH, width, height,
                       sdlFlags, (sdlFlags & kSdlWindowFullscreen) ? 1 : 0);
    }

    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();

    ResetBufferLedger("CreateSwapChain");
    return true;
}

bool D3D12Backend::CreateRenderTargets() {
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = kBufferCount;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

    HRESULT hr = m_device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateDescriptorHeap (RTV) failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    m_rtvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle(m_rtvHeap->GetCPUDescriptorHandleForHeapStart());

    for (uint32_t i = 0; i < kBufferCount; ++i) {
        hr = m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_renderTargets[i]));
        if (FAILED(hr)) {
            MCLA_LOG_ERROR("D3D12Backend: GetBuffer[{}] failed with hr=0x{:08X}", i, static_cast<uint32_t>(hr));
            return false;
        }
        m_device->CreateRenderTargetView(m_renderTargets[i].Get(), nullptr, rtvHandle);
        rtvHandle.ptr += m_rtvDescriptorSize;
    }

    return true;
}

static uint32_t RenderScale() {
    static const uint32_t s = [] {
        const char* e = std::getenv("MCLA_RENDER_SCALE");
        const unsigned long v = e ? std::strtoul(e, nullptr, 10) : 1ul;
        const uint32_t r = (v >= 1ul && v <= 3ul) ? static_cast<uint32_t>(v) : 1u;
        if (r > 1u) MCLA_LOG_INFO("RENDER-SCALE {}x: host render targets/depth/resolves are {}x guest size", r, r);
        return r;
    }();
    return s;
}

static bool ResolvedMipsDisabled() {
    static const bool s = MclaEnvFlagOn("MCLA_NO_RESOLVED_MIPS");
    return s;
}

void D3D12Backend::GuestRenderTargetRefused(const char* why, uint32_t hr) {
    const uint64_t n = ++m_guestRtRefusals;
    if (ShouldLogRefusal(n)) {
        MCLA_LOG_WARN(
            "GUEST-RT-REFUSED #{} why={} hr=0x{:08X} -- the guest's render target "
            "was NOT used and the guest's draws went into the swap-chain back "
            "buffer exactly as they did before this existed. hr=0xFFFFFFFF means "
            "the refusal was not an HRESULT (no D3D12 call was made). totals "
            "refusals={} created={} resolves={}",
            static_cast<uint32_t>(n), why, hr,
            m_guestRtRefusals,
            m_guestRtCreated,
            m_guestRtResolves);
    }
}

#define TEMP_RMCHK(where) do { static bool s_rm = false; if (!s_rm && m_device) {     const HRESULT rmr = m_device->GetDeviceRemovedReason(); if (rmr != S_OK) { s_rm = true;     MCLA_LOG_ERROR("TEMP-RMCHK first removed at {} reason=0x{:08X} retired={} drawsThisFrame={} binds={}",         where, static_cast<uint32_t>(rmr), m_retiredTargets.size(), m_drawsThisFrame, m_textureBindPasses); } } } while (0)

void D3D12Backend::RetireTarget(Microsoft::WRL::ComPtr<ID3D12Pageable> res) {
    if (!res) return;
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> asRes;
        if (SUCCEEDED(res.As(&asRes))) m_resourceStates.erase(asRes.Get());
    }

    m_retiredTargets.emplace_back(UINT64_MAX, std::move(res));
}

void D3D12Backend::PruneRetiredTargets() {
    if (!m_fence) return;
    if (m_retiredTargets.empty() && m_retiredPlacedRanges.empty() && m_texUploadChunks.empty()) return;
    const uint64_t done = m_fence->GetCompletedValue();
    std::erase_if(m_retiredTargets, [done](const auto& r) { return r.first <= done; });
    for (size_t i = 0; i < m_retiredPlacedRanges.size(); ) {
        if (m_retiredPlacedRanges[i].fenceValue <= done) {
            FreeTextureHeapRange(m_retiredPlacedRanges[i].heapIndex,
                                 m_retiredPlacedRanges[i].offset,
                                 m_retiredPlacedRanges[i].size);
            m_retiredPlacedRanges[i] = m_retiredPlacedRanges.back();
            m_retiredPlacedRanges.pop_back();
        } else {
            ++i;
        }
    }
    for (auto& chunk : m_texUploadChunks) {
        if (!chunk.inCurrentFrame && chunk.fenceValue <= done) {
            chunk.used = 0;
        }
    }
}

void D3D12Backend::ActivateGuestRt(GuestRtEntry& e) {
    const bool changed = (m_activeRt != &e) || (m_guestRt.Get() != e.res.Get());
    if (m_activeRt && m_activeRt != &e) SyncActiveRtState();
    m_activeRt = &e;
    m_guestRt = e.res;
    m_guestRtW = e.w;
    m_guestRtH = e.h;
    m_guestRtFormat = e.fmt;
    m_guestRtv = e.rtv;

    if (changed) {
        m_guestRtState = e.state;
        m_guestRtDrawn = e.drawn;
    }
    m_guestRtValid = true;
    if (changed) {
        m_boundTargetsValid = false;
        InvalidateDrawCaches();
        BumpRtPassEpoch();
    }
}

bool D3D12Backend::EnsureGuestRenderTarget(uint32_t width, uint32_t height,
                                           DXGI_FORMAT format, uint64_t key) {
    if (!m_device || width == 0 || height == 0 ||
        format == DXGI_FORMAT_UNKNOWN) {
        GuestRenderTargetRefused("bad-geometry");
        return false;
    }
    if (key == 0)
        key = (1ull << 63) | (uint64_t(format) << 40) | (uint64_t(width) << 16) | height;
    GuestRtEntry* ent = nullptr;
    {
        auto it = m_rtCache.find(key);
        if (it != m_rtCache.end()) {
            ent = &it->second;
            if (ent->res && ent->w == width && ent->fmt == format && ent->h >= height) {
                ActivateGuestRt(*ent);
                return true;
            }

            if (ent->h > height) height = ent->h;
        } else if (m_rtCache.size() >= kMaxGuestRt) {
            GuestRenderTargetRefused("rt-cache-full");
            return false;
        }
    }

    D3D12_HEAP_PROPERTIES props = {};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = uint64_t(width) * RenderScale();
    desc.Height = height * RenderScale();
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    desc.Format = format;

    Microsoft::WRL::ComPtr<ID3D12Resource> rt;
    HRESULT hr = m_device->CreateCommittedResource(
        &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&rt));
    if (FAILED(hr) || !rt) {

        GuestRenderTargetRefused("create-failed", static_cast<uint32_t>(hr));
        return false;
    }
    {
        static std::atomic<uint32_t> s_rtNewLog{0};
        const uint32_t rn = s_rtNewLog.fetch_add(1) + 1;
        if (rn <= 12u) {
            const D3D12_RESOURCE_DESC made = rt->GetDesc();
            MCLA_LOG_INFO("GUEST-RT-CREATE #{} key={:X} guest={}x{} host={}x{} scale={}", rn, key,
                          width, height, static_cast<uint32_t>(made.Width), made.Height, RenderScale());
        }
    }

    if (!m_guestRtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.NumDescriptors = kMaxGuestRt + kMaxGuestNullRtvs;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HRESULT hhr = m_device->CreateDescriptorHeap(
            &heapDesc, IID_PPV_ARGS(&m_guestRtvHeap));
        if (FAILED(hhr) || !m_guestRtvHeap) {
            GuestRenderTargetRefused("rtv-heap-failed");
            return false;
        }
    }

    if (!ent) {
        ent = &m_rtCache[key];
        ent->slot = static_cast<uint32_t>(m_rtCache.size() - 1);
    } else if (ent->res) {
        if (ent == m_activeRt) SyncActiveRtState();
        RetireTarget(ent->res);
        MCLA_LOG_INFO("TEMP-RT-CACHE grow key={:X} {}x{} -> {}x{}", key, ent->w, ent->h, width, height);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = m_guestRtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<size_t>(ent->slot) * m_rtvDescriptorSize;
        m_device->CreateRenderTargetView(rt.Get(), nullptr, h);
        ent->rtv = h;
    }

    if (m_srvHeap) {
        D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
        srvCpu.ptr += static_cast<size_t>(kGuestRtSrvSlot) * m_srvDescriptorSize;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = rt->GetDesc().Format;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels = 1;
        ResetStaticSrvDedupe();
        m_device->CreateShaderResourceView(rt.Get(), &srvDesc, srvCpu);

        m_guestRtSrvGpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
        m_guestRtSrvGpu.ptr += static_cast<size_t>(kGuestRtSrvSlot) * m_srvDescriptorSize;
        m_guestRtSrvValid = true;
    }
    ent->res = rt;
    ent->w = width;
    ent->h = height;
    ent->fmt = format;
    ent->state = D3D12_RESOURCE_STATE_COMMON;
    ent->stateAtFrameStart = D3D12_RESOURCE_STATE_COMMON;
    ent->drawn = false;
    ent->lastClearList = 0;
    ActivateGuestRt(*ent);
    m_boundTargetsValid = false;
    InvalidateDrawCaches();
    BumpRtPassEpoch();
    const uint64_t n = ++m_guestRtCreated;
    {
        const mcla::gpu::CpGuestRenderTarget gt = mcla::gpu::CpGuestRenderTargetInfo();
        MCLA_LOG_INFO(
            "GUEST-RT-CREATED #{} {}x{} dxgiFormat={} -- the guest's render "
            "target (the console's EDRAM). It is sized and formatted from the "
            "guest's OWN Xenos registers; the guest's draws go into it and the "
            "resolve copies it into the scan-out surface. The registers it was "
            "built from: RB_SURFACE_INFO pitch={} (msaa_samples={}) "
            "RB_COLOR_INFO color_format={} (dxgi={}) "
            "PA_SC_SCREEN_SCISSOR_BR br_y={}. totals created={} resolves={} "
            "refusals={}",
            static_cast<uint32_t>(n), width, height,
            static_cast<uint32_t>(format),
            gt.surfacePitch, gt.msaaSamples, gt.colorFormat,
            static_cast<uint32_t>(format), gt.scissorBrY,
            m_guestRtCreated,
            m_guestRtResolves,
            m_guestRtRefusals);
    }
    return true;
}

bool D3D12Backend::EnsureGuestDepthStencil(uint32_t width, uint32_t height,
                                           DXGI_FORMAT format, uint64_t key) {
    if (!m_device || width == 0 || height == 0 || format == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    if (key == 0)
        key = (1ull << 63) | (uint64_t(format) << 40) | (uint64_t(width) << 16) | height;
    GuestDsEntry* ent = nullptr;
    auto activate = [&](GuestDsEntry& e) {
        const bool changed = m_activeDs != &e || m_guestDepth.Get() != e.res.Get();
        m_activeDs = &e;
        m_guestDepth = e.res;
        m_guestDepthW = e.w;
        m_guestDepthH = e.h;
        m_guestDepthFormat = e.fmt;
        m_guestDsv = e.dsv;
        m_guestDepthValid = true;
        if (changed) { m_boundTargetsValid = false; InvalidateDrawCaches(); BumpRtPassEpoch(); }
    };
    {
        auto it = m_dsCache.find(key);
        if (it != m_dsCache.end()) {
            ent = &it->second;
            if (ent->res && ent->w == width && ent->fmt == format && ent->h >= height) {
                activate(*ent);
                return true;
            }
            if (ent->h > height) height = ent->h;
        } else if (m_dsCache.size() >= kMaxGuestRt / 2) {

            static std::atomic<uint64_t> s_dsFull{0};
            const uint64_t n = s_dsFull.fetch_add(1, std::memory_order_relaxed) + 1;
            if (ShouldLogRefusal(n))
                MCLA_LOG_WARN("GUEST-DS-REFUSED #{} why=ds-cache-full cap={} w={} h={} fmt={}",
                              n, kMaxGuestRt / 2, width, height, static_cast<unsigned>(format));
            return false;
        }
    }

    D3D12_HEAP_PROPERTIES props = {};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = uint64_t(width) * RenderScale();
    desc.Height = height * RenderScale();
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;

    desc.Format = format == DXGI_FORMAT_D24_UNORM_S8_UINT ? DXGI_FORMAT_R24G8_TYPELESS
                : format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ? DXGI_FORMAT_R32G8X24_TYPELESS : format;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE clearVal = {};
    clearVal.Format = format;
    clearVal.DepthStencil.Depth = 1.0f;
    clearVal.DepthStencil.Stencil = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> ds;
    HRESULT hr = m_device->CreateCommittedResource(
        &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        &clearVal, IID_PPV_ARGS(&ds));
    if (FAILED(hr) || !ds) {
        MCLA_LOG_WARN("D3D12Backend: EnsureGuestDepthStencil create failed hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    if (!m_guestDsvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.NumDescriptors = kMaxGuestRt / 2;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HRESULT hhr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_guestDsvHeap));
        if (FAILED(hhr) || !m_guestDsvHeap) {
            return false;
        }
    }

    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = format;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
    dsvDesc.Texture2D.MipSlice = 0;

    if (!ent) {
        ent = &m_dsCache[key];
        ent->slot = static_cast<uint32_t>(m_dsCache.size() - 1);
    } else if (ent->res) {
        RetireTarget(ent->res);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = m_guestDsvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<size_t>(ent->slot) * m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        m_device->CreateDepthStencilView(ds.Get(), &dsvDesc, h);
        ent->dsv = h;
    }
    ent->res = ds;
    ent->w = width;
    ent->h = height;
    ent->fmt = format;
    ent->lastClearList = 0;
    ent->hasPendingClear = false;
    ent->pendingClearZ = 1.0f;
    ent->pendingClearStencil = 0;
    ent->pendingClearFlags = static_cast<D3D12_CLEAR_FLAGS>(0);
    ent->isMirrored = native::DepthCompareMirrored();
    activate(*ent);
    m_boundTargetsValid = false;
    InvalidateDrawCaches();
    BumpRtPassEpoch();
    SetTrackedState(ds.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    MCLA_LOG_INFO("D3D12Backend: created guest depth-stencil buffer {}x{} dxgi={}", width, height, static_cast<uint32_t>(format));
    if (format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
        static std::atomic<uint64_t> s_d32{0};
        const uint64_t dn = s_d32.fetch_add(1) + 1;
        if (dn <= 8 || (dn % 500) == 0) MCLA_LOG_WARN("D32-DEPTH-ON #{} float24 depth surface {}x{} key={:X} -> D32_FLOAT_S8X24_UINT (off: unset MCLA_D32_DEPTH)", dn, width, height, key);
    }
    return true;
}

bool D3D12Backend::EnsureBlitPipeline() {
    if (m_blitPipeline && m_blitRootSignature) return true;
    if (!m_device) return false;

    if (!m_blitRootSignature) {
        D3D12_DESCRIPTOR_RANGE srvRange = {};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER rootParam = {};
        rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rootParam.DescriptorTable.NumDescriptorRanges = 1;
        rootParam.DescriptorTable.pDescriptorRanges = &srvRange;
        rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC samplerDesc = {};
        samplerDesc.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplerDesc.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplerDesc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplerDesc.MipLODBias = 0.0f;
        samplerDesc.MaxAnisotropy = 1;
        samplerDesc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        samplerDesc.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        samplerDesc.MinLOD = 0.0f;
        samplerDesc.MaxLOD = D3D12_FLOAT32_MAX;
        samplerDesc.ShaderRegister = 0;
        samplerDesc.RegisterSpace = 0;
        samplerDesc.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 1;
        rootDesc.pParameters = &rootParam;
        rootDesc.NumStaticSamplers = 1;
        rootDesc.pStaticSamplers = &samplerDesc;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &sigBlob, &errBlob);
        if (FAILED(hr)) {
            MCLA_LOG_ERROR("D3D12Backend: EnsureBlitPipeline SerializeRootSignature failed hr=0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }
        hr = m_device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&m_blitRootSignature));
        if (FAILED(hr)) {
            MCLA_LOG_ERROR("D3D12Backend: EnsureBlitPipeline CreateRootSignature failed hr=0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }
    }

    const char* vsHlsl =
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VSOut main(uint id : SV_VertexID) {\n"
        "    VSOut o;\n"
        "    o.uv = float2((id << 1) & 2, id & 2);\n"
        "    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
        "    return o;\n"
        "}\n";

    const std::string pqScale = HdrPqScaleLiteral(ResolveHdrPaperWhite().applied);
    const std::string psHlsl = m_hdrActive
        ? std::string("Texture2D g_tex : register(t0);\n"
          "SamplerState g_sampler : register(s0);\n"
          "static const float kPqScale = ") + pqScale + ";\n" +
          "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
          "float3 SrgbToHdr10Pq(float3 srgb) {\n"
          "    float3 lin709 = pow(max(srgb, 0.0), 2.2);\n"
          "    float3 lin2020 = float3(\n"
          "        0.627404 * lin709.r + 0.329283 * lin709.g + 0.043313 * lin709.b,\n"
          "        0.069097 * lin709.r + 0.919540 * lin709.g + 0.011362 * lin709.b,\n"
          "        0.016391 * lin709.r + 0.088013 * lin709.g + 0.895595 * lin709.b);\n"
          "    float3 y = max(lin2020 * kPqScale, 0.0);\n"
          "    float3 ym1 = pow(y, 0.1593017578125);\n"
          "    return pow((0.8359375 + 18.8515625 * ym1) / (1.0 + 18.6875 * ym1), 78.84375);\n"
          "}\n"
          "float4 main(VSOut i) : SV_Target {\n"
          "    float4 c = g_tex.Sample(g_sampler, i.uv);\n"
          "    return float4(SrgbToHdr10Pq(c.rgb), c.a);\n"
          "}\n"
        : std::string("Texture2D g_tex : register(t0);\n"
          "SamplerState g_sampler : register(s0);\n"
          "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
          "float4 main(VSOut i) : SV_Target {\n"
          "    return g_tex.Sample(g_sampler, i.uv);\n"
          "}\n");

    renderer::DxcRuntime dxc;
    std::string usedDir, error;
    if (!dxc.Load("", usedDir, error)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureBlitPipeline failed to load DXC runtime: {}", error);
        return false;
    }

    std::vector<uint8_t> vsBlob, psBlob;
    if (!dxc.Compile(vsHlsl, "main", "vs_6_0", vsBlob, error)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureBlitPipeline VS compilation failed: {}", error);
        return false;
    }
    if (!dxc.Compile(psHlsl, "main", "ps_6_0", psBlob, error)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureBlitPipeline PS compilation failed: {}", error);
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_blitRootSignature.Get();
    psoDesc.VS = { vsBlob.data(), vsBlob.size() };
    psoDesc.PS = { psBlob.data(), psBlob.size() };
    psoDesc.InputLayout = { nullptr, 0 };
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.RTVFormats[0] = m_swapChainFormat;
    psoDesc.NumRenderTargets = 1;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = FALSE;
    psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
    psoDesc.BlendState.IndependentBlendEnable = FALSE;
    psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.DepthStencilState.StencilEnable = FALSE;

    HRESULT hr = m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_blitPipeline));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureBlitPipeline CreateGraphicsPipelineState failed hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    MCLA_LOG_INFO("D3D12Backend: blit pipeline created successfully");
    return true;
}

bool D3D12Backend::GammaLutActive() {
    static const bool s_off = MclaEnvFlagOn("MCLA_NO_GAMMA_LUT");
    if (s_off) return false;
    uint32_t lut[256];
    return mcla::gpu::CpGammaLut256(lut) != 0;
}

bool D3D12Backend::EnsureGammaLutPipeline() {
    if (m_gammaLutPso) return true;
    if (!m_device || !EnsureBlitPipeline()) return false;
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1;
    rp[0].DescriptorTable.pDescriptorRanges = &srvRange;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = {};
    rd.NumParameters = 2; rd.pParameters = rp;
    Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1_0, &sig, &err)) ||
        FAILED(m_device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&m_gammaLutRootSig)))) {
        MCLA_LOG_ERROR("GAMMA-LUT root signature failed");
        return false;
    }

    const char* vsHlsl =
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VSOut main(uint id : SV_VertexID) { VSOut o; o.uv = float2((id << 1) & 2, id & 2);\n"
        "  o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0); return o; }\n";
    const std::string pqScale = HdrPqScaleLiteral(ResolveHdrPaperWhite().applied);
    const std::string psHlsl = m_hdrActive
        ? std::string("Texture2D g_tex : register(t0);\n"
          "cbuffer Lut : register(b0) { uint4 g_lut[64]; };\n"
          "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
          "uint E(uint i) { return g_lut[i >> 2][i & 3]; }\n"
          "static const float kPqScale = ") + pqScale + ";\n" +
          "float3 SrgbToHdr10Pq(float3 srgb) {\n"
          "  float3 lin709 = pow(max(srgb, 0.0), 2.2);\n"
          "  float3 lin2020 = float3(\n"
          "    0.627404 * lin709.r + 0.329283 * lin709.g + 0.043313 * lin709.b,\n"
          "    0.069097 * lin709.r + 0.919540 * lin709.g + 0.011362 * lin709.b,\n"
          "    0.016391 * lin709.r + 0.088013 * lin709.g + 0.895595 * lin709.b);\n"
          "  float3 y = max(lin2020 * kPqScale, 0.0);\n"
          "  float3 ym1 = pow(y, 0.1593017578125);\n"
          "  return pow((0.8359375 + 18.8515625 * ym1) / (1.0 + 18.6875 * ym1), 78.84375);\n"
          "}\n"
          "float4 main(VSOut i) : SV_Target {\n"
          "  uint w, h; g_tex.GetDimensions(w, h);\n"
          "  float4 c = g_tex.Load(int3(min(uint2(i.uv * float2(w, h)), uint2(w - 1, h - 1)), 0));\n"
          "  uint3 x = uint3(saturate(c.rgb) * 255.0 + 0.5);\n"
          "  float3 s = float3(float((E(x.r) >> 20) & 1023u), float((E(x.g) >> 10) & 1023u), float(E(x.b) & 1023u)) / 1023.0;\n"
          "  return float4(SrgbToHdr10Pq(s), 1.0);\n"
          "}\n"
        : std::string("Texture2D g_tex : register(t0);\n"
          "cbuffer Lut : register(b0) { uint4 g_lut[64]; };\n"
          "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
          "uint E(uint i) { return g_lut[i >> 2][i & 3]; }\n"
          "float4 main(VSOut i) : SV_Target {\n"
          "  uint w, h; g_tex.GetDimensions(w, h);\n"
          "  float4 c = g_tex.Load(int3(min(uint2(i.uv * float2(w, h)), uint2(w - 1, h - 1)), 0));\n"
          "  uint3 x = uint3(saturate(c.rgb) * 255.0 + 0.5);\n"
          "  return float4(float((E(x.r) >> 20) & 1023u), float((E(x.g) >> 10) & 1023u), float(E(x.b) & 1023u), 1023.0) / 1023.0;\n"
          "}\n");
    renderer::DxcRuntime dxc;
    std::string usedDir, error;
    std::vector<uint8_t> vsBlob, psBlob;
    if (!dxc.Load("", usedDir, error) || !dxc.Compile(vsHlsl, "main", "vs_6_0", vsBlob, error) ||
        !dxc.Compile(psHlsl, "main", "ps_6_0", psBlob, error)) {
        MCLA_LOG_ERROR("GAMMA-LUT shader compile failed: {}", error);
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = m_gammaLutRootSig.Get();
    pd.VS = { vsBlob.data(), vsBlob.size() };
    pd.PS = { psBlob.data(), psBlob.size() };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.RTVFormats[0] = m_swapChainFormat;
    pd.NumRenderTargets = 1;
    pd.SampleDesc.Count = 1;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_gammaLutPso)))) {
        MCLA_LOG_ERROR("GAMMA-LUT PSO failed");
        return false;
    }
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 1024ull * kBufferCount; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 IID_PPV_ARGS(&m_gammaLutCb))) ||
        FAILED(m_gammaLutCb->Map(0, nullptr, reinterpret_cast<void**>(&m_gammaLutCbMap)))) {
        m_gammaLutPso.Reset();
        MCLA_LOG_ERROR("GAMMA-LUT constant buffer failed");
        return false;
    }
    return true;
}

bool D3D12Backend::BlitGuestRenderTargetToScanout() {
    if (!m_guestRtValid || !m_guestRt || !m_commandList || !m_guestRtSrvValid) return false;
    if (m_width == 0 || m_height == 0 || m_guestRtW == 0 || m_guestRtH == 0) return false;
    ID3D12Resource* back = m_renderTargets[m_frameIndex].Get();
    if (!back) return false;

    if (!EnsureBlitPipeline()) {
        GuestRenderTargetRefused("blit-pipeline-failed");
        return false;
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
        srvCpu.ptr += static_cast<size_t>(kGuestRtSrvSlot) * m_srvDescriptorSize;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = m_guestRt->GetDesc().Format;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        ResetStaticSrvDedupe();
        m_device->CreateShaderResourceView(m_guestRt.Get(), &sd, srvCpu);
    }

    D3D12_RESOURCE_BARRIER barriers[2] = {};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = m_guestRt.Get();
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = back;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(2, barriers);

    D3D12_CPU_DESCRIPTOR_HANDLE backRtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    backRtv.ptr += static_cast<size_t>(m_frameIndex) * m_rtvDescriptorSize;

    unsigned long blitOmsetCode = 0;
    if (!TryOMSetRenderTargets(m_commandList.Get(), 1, &backRtv, FALSE, nullptr,
                               &blitOmsetCode)) {
        static std::atomic<uint32_t> s_blitOmsetFaults{0};
        const uint32_t fn =
            s_blitOmsetFaults.fetch_add(1, std::memory_order_relaxed) + 1;
        const HRESULT removed =
            m_device ? m_device->GetDeviceRemovedReason() : E_FAIL;
        if (fn <= 8 || (fn % 200) == 0) {
            MCLA_LOG_ERROR(
                "BLIT-OMSET-FAULT #{} code=0x{:08X} frameIndex={} presented={} "
                "lastPresentHr={:08X} deviceRemoved=0x{:08X}",
                fn, static_cast<unsigned>(blitOmsetCode), m_frameIndex,
                m_presentedFrames, static_cast<uint32_t>(m_lastPresentHr),
                static_cast<uint32_t>(removed));
        }
        return false;
    }
    m_boundTargetsValid = false;
    InvalidateDrawCaches();

    MclaFeProbeTick();
    ApplyHostAnisotropy();
    const bool ws = WidescreenOn(m_swapW, m_swapH);
    const bool shell = ws && !WidescreenShellOff() && !MclaGameplayHudRecent();
    const float wsAspect = shell ? 16.0f / 9.0f : GuestAspectRatio();
    MclaSetGuestAspect(ws ? wsAspect : 16.0f / 9.0f);
    s_wsScanAspect.store(ws ? wsAspect : 0.0f, std::memory_order_relaxed);
    static bool s_wsLogged = false, s_shellLogged = false;
    if (ws != s_wsLogged || shell != s_shellLogged) {
        s_wsLogged = ws;
        s_shellLogged = shell;
        MCLA_LOG_ERROR("WIDESCREEN: active={} shell={} aspect={:.4f} window={}x{}", ws ? 1 : 0, shell ? 1 : 0,
                       ws ? wsAspect : 0.0f, m_swapW, m_swapH);
    }
    D3D12_VIEWPORT vp = m_graphicsSettings.aspectCorrection
        ? GetAspectCorrectViewport(ws ? wsAspect
                                      : static_cast<float>(m_guestRtW) / static_cast<float>(m_guestRtH))
        : D3D12_VIEWPORT{ 0.0f, 0.0f, static_cast<float>(m_swapW), static_cast<float>(m_swapH), 0.0f, 1.0f };
    m_commandList->RSSetViewports(1, &vp);

    D3D12_RECT rc = { 0, 0, static_cast<LONG>(m_swapW), static_cast<LONG>(m_swapH) };
    m_commandList->RSSetScissorRects(1, &rc);

    if (m_srvHeap && m_samplerHeap) {
        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get(), m_samplerHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 2, heaps);
    } else if (m_srvHeap) {
        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 1, heaps);
    }

    if (GammaLutActive() && EnsureGammaLutPipeline() && m_frameIndex < kBufferCount) {
        uint32_t lut[256];
        const uint32_t gen = mcla::gpu::CpGammaLut256(lut);
        std::memcpy(m_gammaLutCbMap + 1024u * m_frameIndex, lut, sizeof(lut));
        static uint32_t s_loggedGen = 0;
        if (gen != s_loggedGen && s_loggedGen < 4u) {
            s_loggedGen = gen;
            std::string row;
            for (uint32_t k : {0u, 1u, 2u, 4u, 8u, 16u, 32u, 48u, 64u, 96u, 128u, 160u, 192u, 224u, 255u})
                row += fmt::format(" [{}]={}/{}/{}", k, (lut[k] >> 20) & 1023u, (lut[k] >> 10) & 1023u, lut[k] & 1023u);
            MCLA_LOG_WARN("GAMMA-LUT applied gen={} r/g/b of 1023:{}", gen, row);
        }
        m_commandList->SetGraphicsRootSignature(m_gammaLutRootSig.Get());
        m_commandList->SetGraphicsRootDescriptorTable(0, m_guestRtSrvGpu);
        m_commandList->SetGraphicsRootConstantBufferView(1, m_gammaLutCb->GetGPUVirtualAddress() + 1024u * m_frameIndex);
        m_commandList->SetPipelineState(m_gammaLutPso.Get());
    } else {
        m_commandList->SetGraphicsRootSignature(m_blitRootSignature.Get());
        m_commandList->SetGraphicsRootDescriptorTable(0, m_guestRtSrvGpu);
        m_commandList->SetPipelineState(m_blitPipeline.Get());
    }
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_commandList->DrawInstanced(3, 1, 0, 0);

    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(2, barriers);

    if (m_rootSignature) {
        m_commandList->SetGraphicsRootSignature(m_rootSignature.Get());
    }
    if (m_srvHeap && m_samplerHeap) {
        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get(), m_samplerHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 2, heaps);
    } else if (m_srvHeap) {
        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 1, heaps);
    }

    static uint32_t s_blitCount = 0;
    if (++s_blitCount <= 8 || (s_blitCount % 200) == 0) {
        MCLA_LOG_ERROR("BLIT-GUEST-RT-SCANOUT #{} {}x{} -> {}x{}",
                       s_blitCount, m_guestRtW, m_guestRtH, m_width, m_height);
    }

    return true;
}

bool D3D12Backend::ApplyResolveExpBias(ID3D12Resource* res, DXGI_FORMAT fmt, int32_t bias, int32_t x, int32_t y, int32_t w, int32_t h) {
    static Microsoft::WRL::ComPtr<ID3D12RootSignature> s_rs;
    static Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> s_heap;
    static std::map<DXGI_FORMAT, Microsoft::WRL::ComPtr<ID3D12PipelineState>> s_pso;
    static std::vector<uint8_t> s_vs, s_ps;
    static std::atomic<uint32_t> s_n{0};
    const uint32_t n = s_n.fetch_add(1) + 1;
    if (!res || w <= 0 || h <= 0) return false;
    if (!s_rs) {
        std::string dir, err;
        renderer::DxcRuntime dxc;
        const char* vs = "float4 main(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0); }\n";
        const char* ps = "float4 main() : SV_Target { return float4(0, 0, 0, 0); }\n";
        if (!dxc.Load("", dir, err) || !dxc.Compile(vs, "main", "vs_6_0", s_vs, err) || !dxc.Compile(ps, "main", "ps_6_0", s_ps, err)) {
            MCLA_LOG_ERROR("EXPBIAS-PASS shader compile failed: {}", err);
            return false;
        }
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        Microsoft::WRL::ComPtr<ID3DBlob> blob, eb;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &eb)) ||
            FAILED(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s_rs)))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.NumDescriptors = 1; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_heap)))) { s_rs.Reset(); return false; }
    }
    auto& pso = s_pso[fmt];
    if (!pso) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = s_rs.Get();
        pd.VS = { s_vs.data(), s_vs.size() };
        pd.PS = { s_ps.data(), s_ps.size() };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.RTVFormats[0] = fmt; pd.NumRenderTargets = 1;
        pd.SampleDesc.Count = 1; pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        auto& b = pd.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = D3D12_BLEND_ZERO; b.DestBlend = D3D12_BLEND_BLEND_FACTOR; b.BlendOp = D3D12_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D12_BLEND_ZERO; b.DestBlendAlpha = D3D12_BLEND_BLEND_FACTOR; b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) {
            MCLA_LOG_ERROR("EXPBIAS-PASS PSO create failed fmt={}", static_cast<uint32_t>(fmt));
            return false;
        }
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = s_heap->GetCPUDescriptorHandleForHeapStart();
    m_device->CreateRenderTargetView(res, nullptr, rtv);
    D3D12_RESOURCE_BARRIER bar = {};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = res;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &bar);
    const float f = std::ldexp(1.0f, bias);
    const float bf[4] = { f, f, f, f };
    const D3D12_VIEWPORT vp = { float(x), float(y), float(w), float(h), 0.0f, 1.0f };
    const D3D12_RECT sc = { x, y, x + w, y + h };
    m_commandList->SetGraphicsRootSignature(s_rs.Get());
    m_commandList->SetPipelineState(pso.Get());
    m_commandList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    m_commandList->OMSetBlendFactor(bf);
    m_commandList->RSSetViewports(1, &vp);
    m_commandList->RSSetScissorRects(1, &sc);
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->DrawInstanced(3, 1, 0, 0);
    std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &bar);
    m_boundTargetsValid = false;
    InvalidateDrawCaches();
    if (n <= 8 || (n % 500) == 0) MCLA_LOG_WARN("EXPBIAS-PASS #{} bias={} factor={} rect=({},{} {}x{}) fmt={}", n, bias, f, x, y, w, h, static_cast<uint32_t>(fmt));
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::EnsureGuestNullRtv(DXGI_FORMAT fmt) {
    if (!m_device) return {};
    if (!m_guestRtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.NumDescriptors = kMaxGuestRt + kMaxGuestNullRtvs;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_guestRtvHeap))) || !m_guestRtvHeap) {
            return {};
        }
    }
    const DXGI_FORMAT targetFmt = (fmt != DXGI_FORMAT_UNKNOWN) ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    for (uint32_t i = 0; i < kMaxGuestNullRtvs; ++i) {
        if (m_guestNullRtvs[i].ptr != 0 && m_guestNullRtvFmts[i] == targetFmt) {
            return m_guestNullRtvs[i];
        }
        if (m_guestNullRtvs[i].ptr == 0) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = m_guestRtvHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<size_t>(kMaxGuestRt + i) * m_rtvDescriptorSize;
            D3D12_RENDER_TARGET_VIEW_DESC nullDesc = {};
            nullDesc.Format = targetFmt;
            nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            m_device->CreateRenderTargetView(nullptr, &nullDesc, h);
            m_guestNullRtvFmts[i] = targetFmt;
            m_guestNullRtvs[i] = h;
            return h;
        }
    }
    return m_guestNullRtvs[0];
}

bool D3D12Backend::MirrorDepthResolvePass(ID3D12Resource* src, ID3D12Resource* dst, uint32_t w, uint32_t h,
                                          uint32_t dstX, uint32_t dstY, bool clearDst, bool stencilToColour,
                                          bool invertDepth) {
    static constexpr uint32_t kMirrorSrvSlots = 256u;
    if (!src || !dst || !w || !h) return false;
    const uint32_t modeIdx = stencilToColour ? 1u : (invertDepth ? 0u : 2u);
    Microsoft::WRL::ComPtr<ID3D12PipelineState>& pso = m_mirrorPsoModes[modeIdx];
    if (!pso) {
        std::string dir, err;
        renderer::DxcRuntime dxc;
        const char* vs = "float4 main(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0); }\n";
        const char* ps = (modeIdx == 1)
            ? "cbuffer DstOff : register(b0) { uint2 dstOff; };\nTexture2D<uint2> t : register(t0);\nfloat4 main(float4 p : SV_Position) : SV_Target { return (t.Load(int3(int2(p.xy) - int2(dstOff), 0)).y / 255.0).xxxx; }\n"
            : (modeIdx == 0
                ? "cbuffer DstOff : register(b0) { uint2 dstOff; };\nTexture2D<float> t : register(t0);\nfloat main(float4 p : SV_Position) : SV_Target { return 1.0 - t.Load(int3(int2(p.xy) - int2(dstOff), 0)); }\n"
                : "cbuffer DstOff : register(b0) { uint2 dstOff; };\nTexture2D<float> t : register(t0);\nfloat main(float4 p : SV_Position) : SV_Target { return t.Load(int3(int2(p.xy) - int2(dstOff), 0)); }\n");
        if (!dxc.Load("", dir, err) || (m_mirrorVsBytes.empty() && !dxc.Compile(vs, "main", "vs_6_0", m_mirrorVsBytes, err)) ||
            (m_mirrorPsBytes[modeIdx].empty() && !dxc.Compile(ps, "main", "ps_6_0", m_mirrorPsBytes[modeIdx], err))) {
            MCLA_LOG_ERROR("DEPTH-MIRROR-PASS shader compile failed: {}", err);
            return false;
        }
        D3D12_DESCRIPTOR_RANGE rg = {};
        rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg.NumDescriptors = 1; rg.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER rp[2] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &rg;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[1].Constants.ShaderRegister = 0; rp[1].Constants.Num32BitValues = 2;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 2; rd.pParameters = rp;
        Microsoft::WRL::ComPtr<ID3DBlob> blob, eb;
        if (!m_mirrorRootSig && (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &eb)) ||
            FAILED(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_mirrorRootSig))))) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = m_mirrorRootSig.Get();
        pd.VS = { m_mirrorVsBytes.data(), m_mirrorVsBytes.size() };
        pd.PS = { m_mirrorPsBytes[modeIdx].data(), m_mirrorPsBytes[modeIdx].size() };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.RTVFormats[0] = stencilToColour ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_FLOAT; pd.NumRenderTargets = 1;
        pd.SampleDesc.Count = 1; pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) {
            MCLA_LOG_ERROR("DEPTH-MIRROR-PASS PSO create failed (mode={})", modeIdx);
            return false;
        }
    }

    if (!m_mirrorSrvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.NumDescriptors = kMirrorSrvSlots; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_mirrorSrvHeap)))) return false;
        m_mirrorSrvCursor = 0;
    }
    if (!m_mirrorRtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.NumDescriptors = 1; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_mirrorRtvHeap)))) return false;
    }
    uint32_t srvSlot = m_mirrorSrvCursor;
    if (srvSlot >= kMirrorSrvSlots) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.NumDescriptors = kMirrorSrvSlots; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> freshHeap;
        if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&freshHeap))) || !freshHeap) return false;
        RetireTarget(std::move(m_mirrorSrvHeap));
        m_mirrorSrvHeap = std::move(freshHeap);
        srvSlot = 0;
    }
    m_mirrorSrvCursor = srvSlot + 1u;
    const UINT srvInc = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = m_mirrorSrvHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<size_t>(srvSlot) * srvInc;
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = m_mirrorSrvHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srvSlot) * srvInc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    const bool srcD32 = src->GetDesc().Format == DXGI_FORMAT_R32G8X24_TYPELESS;
    sd.Format = stencilToColour ? (srcD32 ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT)
                                : (srcD32 ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
    sd.Texture2D.PlaneSlice = stencilToColour ? 1u : 0u;
    m_device->CreateShaderResourceView(src, &sd, srvCpu);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_mirrorRtvHeap->GetCPUDescriptorHandleForHeapStart();
    m_device->CreateRenderTargetView(dst, nullptr, rtv);
    ID3D12DescriptorHeap* heaps[] = { m_mirrorSrvHeap.Get() };
    SetDescriptorHeapsObserved(m_commandList.Get(), 1, heaps);
    m_commandList->SetGraphicsRootSignature(m_mirrorRootSig.Get());
    m_commandList->SetPipelineState(pso.Get());
    m_commandList->SetGraphicsRootDescriptorTable(0, srvGpu);
    const uint32_t dstOff[2] = { dstX, dstY };
    m_commandList->SetGraphicsRoot32BitConstants(1, 2, dstOff, 0);
    m_commandList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    if (clearDst) {
        const float zbg[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        m_commandList->ClearRenderTargetView(rtv, zbg, 0, nullptr);
    }
    const D3D12_VIEWPORT vp = { float(dstX), float(dstY), float(w), float(h), 0.0f, 1.0f };
    const D3D12_RECT sc = { LONG(dstX), LONG(dstY), LONG(dstX + w), LONG(dstY + h) };
    m_commandList->RSSetViewports(1, &vp);
    m_commandList->RSSetScissorRects(1, &sc);
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->DrawInstanced(3, 1, 0, 0);
    if (m_srvHeap && m_samplerHeap) {
        ID3D12DescriptorHeap* hs[] = { m_srvHeap.Get(), m_samplerHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 2, hs);
    } else if (m_srvHeap) {
        ID3D12DescriptorHeap* hs[] = { m_srvHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 1, hs);
    }
    m_boundTargetsValid = false;
    InvalidateBoundState();
    InvalidateDrawCaches();
    return true;
}

bool D3D12Backend::ResolveGuestRenderTarget() {
    if (!m_guestRtValid || !m_guestRtDrawn || !m_commandList) return false;
    if (m_width == 0 || m_height == 0 || m_guestRtW == 0 || m_guestRtH == 0) return false;
    ID3D12Resource* back = m_renderTargets[m_frameIndex].Get();
    if (!back) {
        GuestRenderTargetRefused("no-scanout-surface");
        return false;
    }

    const DXGI_FORMAT scanoutFormat = m_swapChainFormat;
    if (RenderScale() == 1 && m_guestRtW == m_width && m_guestRtH == m_height && m_guestRtFormat == scanoutFormat && !GammaLutActive()) {
        D3D12_RESOURCE_BARRIER barriers[2] = {};
        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[0].Transition.pResource = m_guestRt.Get();
        barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[1].Transition.pResource = back;
        barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        (++g_dcBarriers, m_commandList)->ResourceBarrier(2, barriers);

        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = back;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = m_guestRt.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        m_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

        barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        (++g_dcBarriers, m_commandList)->ResourceBarrier(2, barriers);
    } else {
        if (!BlitGuestRenderTargetToScanout()) {
            return false;
        }
    }

    NoteBufferWrite("guest-rt-resolve");
    m_guestRtDrawn = false;
    BumpRtPassEpoch();

    const uint64_t n = ++m_guestRtResolves;
    const mcla::gpu::CpGuestRenderTarget gt = mcla::gpu::CpGuestRenderTargetInfo();
    if (n <= 8 || (n % 200) == 0) {
        MCLA_LOG_ERROR(
            "GUEST-RT-RESOLVE #{} src=guest-rt {}x{} dxgiFormat={} -> "
            "dst=scanout {}x{} changedPx={} modalRgba=({},{},{},{}) "
            "modalCount={} -- the guest's render target reached "
            "the scan-out surface. changedPx is the number of NON-MODAL pixels "
            "the last post-draw readback measured IN THE GUEST RENDER TARGET "
            "(the same count the D3D12-DRAW-PIXEL row prints): it is the "
            "evidence that what was copied was not blank, and it lags the "
            "resolve by one frame because the readback's buffer can only be "
            "mapped after the present that executed the copy. The guest's own "
            "copy registers at this moment: "
            "RB_COPY_CONTROL={:08X} RB_COPY_DEST_BASE={:08X} "
            "RB_COPY_DEST_PITCH={:08X} RB_COPY_DEST_INFO={:08X} "
            "RB_MODECONTROL={:08X} (edramMode={}) RB_SURFACE_INFO pitch={}. "
            "The guest's copy DESTINATION is an address in the guest's own "
            "memory; this host's scan-out surface is the window's back buffer, "
            "so the copy lands in a different object than the guest asked for "
            "-- that difference is named here rather than hidden. "
            "RB_COPY_DEST_PITCH decodes (registers.h:887-897, 14 bits each) as "
            "pitch={} height={}, i.e. the console's front buffer is {}x{}; it "
            "is a TILED 2D surface (xenia xenos.h:911-915: the EDRAM copy "
            "produces a tiled 2D texture), so this host does not write it: a "
            "linear write there would not be the console's bytes.",
            static_cast<uint32_t>(n), m_guestRtW, m_guestRtH,
            static_cast<uint32_t>(m_guestRtFormat), m_width, m_height,
            m_guestRtChangedPx,
            static_cast<unsigned>(m_guestRtModalRgba & 0xFFu),
            static_cast<unsigned>((m_guestRtModalRgba >> 8) & 0xFFu),
            static_cast<unsigned>((m_guestRtModalRgba >> 16) & 0xFFu),
            static_cast<unsigned>((m_guestRtModalRgba >> 24) & 0xFFu),
            m_guestRtModalCount,
            gt.copyControl, gt.copyDestBase, gt.copyDestPitch, gt.copyDestInfo,
            gt.edramMode, gt.edramMode, gt.surfacePitch,
            static_cast<uint32_t>(gt.copyDestPitch & 0x3FFFu),
            static_cast<uint32_t>((gt.copyDestPitch >> 16) & 0x3FFFu),
            static_cast<uint32_t>(gt.copyDestPitch & 0x3FFFu),
            static_cast<uint32_t>((gt.copyDestPitch >> 16) & 0x3FFFu));
    }
    return true;
}

bool D3D12Backend::CreateSyncObjects() {
    HRESULT hr = m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateFence failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    m_fenceCompletedLB = 0;

    m_fenceValues[m_frameIndex] = 0;
    m_currentFenceValue = 0;

    m_fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) {
        MCLA_LOG_ERROR("D3D12Backend: CreateEvent failed");
        return false;
    }

    return true;
}

bool D3D12Backend::CreateUploadHeap() {

    constexpr size_t kUploadSize = 864ull * 1024 * 1024;

    D3D12_HEAP_PROPERTIES props = {};
    props.Type = D3D12_HEAP_TYPE_UPLOAD;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kUploadSize;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT hr = m_device->CreateCommittedResource(
        &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&m_uploadHeap));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCommittedResource(upload) failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    m_uploadCapacity = kUploadSize;

    m_uploadRegionSize = (kUploadSize / kBufferCount) & ~static_cast<size_t>(255);
    if (m_mtRecorderCount > 1) {
        m_mtUploadSubRegionSize = (m_uploadRegionSize / (m_mtRecorderCount + 1)) & ~static_cast<size_t>(255);
        m_mainUploadRegionSize = (m_uploadRegionSize - m_mtRecorderCount * m_mtUploadSubRegionSize) & ~static_cast<size_t>(255);
    } else {
        m_mtUploadSubRegionSize = m_uploadRegionSize;
        m_mainUploadRegionSize = m_uploadRegionSize;
    }
    m_uploadOffset = 0; ++m_uploadEpoch;
    m_uploadMap = nullptr;
    hr = m_uploadHeap->Map(0, nullptr, reinterpret_cast<void**>(&m_uploadMap));
    if (FAILED(hr) || !m_uploadMap) {
        MCLA_LOG_ERROR("D3D12Backend: upload heap Map failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    MCLA_LOG_INFO("D3D12Backend: created {} MiB upload arena", kUploadSize / (1024 * 1024));
    return true;
}

bool D3D12Backend::CreateStaticIndexBuffer() {

    const uint16_t indices[6] = { 0, 1, 2, 0, 2, 3 };
    constexpr uint32_t kIndexBytes = sizeof(indices);

    D3D12_HEAP_PROPERTIES props = {};
    props.Type = D3D12_HEAP_TYPE_UPLOAD;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kIndexBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT hr = m_device->CreateCommittedResource(
        &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&m_staticIndexBuffer));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCommittedResource(static ib) failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    void* mapped = nullptr;
    hr = m_staticIndexBuffer->Map(0, nullptr, &mapped);
    if (FAILED(hr) || !mapped) {
        MCLA_LOG_ERROR("D3D12Backend: static index buffer Map failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    std::memcpy(mapped, indices, kIndexBytes);
    m_staticIndexBuffer->Unmap(0, nullptr);

    const uint64_t ibGpu = m_staticIndexBuffer->GetGPUVirtualAddress();
    const ResourceKey ibKey = { ResourceKind::Buffer, 0 ,
                                kIndexBytes, DXGI_FORMAT_R16_UINT, 1 };
    m_resourceCache.Insert(ibKey, ResourceEntry{ ibGpu, 1, false });
    m_stats.cacheMisses++;

    MCLA_LOG_INFO("D3D12Backend: static index buffer cached ({} bytes, gpu=0x{:X})", kIndexBytes, ibGpu);
    return true;
}

uint8_t* D3D12Backend::MapUpload(size_t size, size_t alignment, D3D12_GPU_VIRTUAL_ADDRESS& gpu) {
    if (!m_uploadMap || size == 0) return nullptr;
    if (alignment == 0) alignment = 256;

    m_uploadOffset = (m_uploadOffset + alignment - 1) & ~(alignment - 1);
    const size_t mainCap = m_mainUploadRegionSize ? m_mainUploadRegionSize : m_uploadRegionSize;
    if (m_uploadOffset + size > mainCap) {
        MCLA_LOG_WARN("D3D12Backend: upload arena region exhausted (need {} bytes, {} free of {}); frame draw dropped",
                    size, mainCap - m_uploadOffset, mainCap);
        return nullptr;
    }

    const size_t regionBase = static_cast<size_t>(m_frameIndex) * m_uploadRegionSize;
    gpu = m_uploadHeap->GetGPUVirtualAddress() + regionBase + m_uploadOffset;
    uint8_t* dst = m_uploadMap + regionBase + m_uploadOffset;
    m_uploadOffset += size;
    m_stats.uploadsBytes += size;
    if (m_uploadOffset > s_uploadPeakBytes) s_uploadPeakBytes = m_uploadOffset;
    m_stats.bytesThisFrame += size;
    return dst;
}

uint8_t* D3D12Backend::MapUpload(size_t size, size_t alignment, D3D12_GPU_VIRTUAL_ADDRESS& gpu, DrawRecorder& rec) {

    if (!m_uploadMap || size == 0) return nullptr;
    if (alignment == 0) alignment = 256;
    const size_t subSize = rec.uploadSubRegionSize ? rec.uploadSubRegionSize : m_uploadRegionSize;
    rec.uploadOffset = (rec.uploadOffset + alignment - 1) & ~(alignment - 1);
    if (rec.uploadOffset + size > subSize) {
        MCLA_LOG_WARN("D3D12Backend: MT upload sub-region exhausted (rec={} need {} free {} of {}); draw dropped",
                      rec.index, size, subSize - rec.uploadOffset, subSize);
        return nullptr;
    }
    const size_t base = rec.uploadRegionBase + rec.uploadOffset;
    gpu = m_uploadHeap->GetGPUVirtualAddress() + base;
    uint8_t* dst = m_uploadMap + base;
    rec.uploadOffset += size;
    rec.uploadsBytes += size;
    rec.bytesThisFrame += size;
    return dst;
}

bool D3D12Backend::CreateSrvHeap() {
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};

    m_srvHeapDescriptorCount = SrvHeapDescriptorCount();
    heapDesc.NumDescriptors = m_srvHeapDescriptorCount;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    HRESULT hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_srvHeap));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateDescriptorHeap (CBV/SRV/UAV) failed with hr=0x{:08X}",
                     static_cast<uint32_t>(hr));
        return false;
    }
    m_srvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = {};
    nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullSrv.Texture2D.MipLevels = 1;
    ResetStaticSrvDedupe();
    for (uint32_t i = 0; i < m_srvHeapDescriptorCount; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h(m_srvHeap->GetCPUDescriptorHandleForHeapStart());
        h.ptr += static_cast<size_t>(i) * m_srvDescriptorSize;
        m_device->CreateShaderResourceView(nullptr, &nullSrv, h);
    }
    return true;
}

bool D3D12Backend::CreateStagingSrvHeap() {
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.NumDescriptors = kSrvStagingHeapSize;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

    HRESULT hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_srvStagingHeap));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateStagingSrvHeap failed hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    m_srvStagingNext = 2;
    m_srvStagingFree.clear();
    m_deferredStagingSrvFree.clear();
    m_srvTableEpoch = 1;
    m_mainSrvTableCache.Clear();
    for (auto& c : m_mtSrvTableCaches) c.Clear();
    SrvPersistClear();

    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = {};
    nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullSrv.Texture2D.MipLevels = 1;
    m_device->CreateShaderResourceView(nullptr, &nullSrv, m_srvStagingHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_SHADER_RESOURCE_VIEW_DESC whiteSrv = {};
    whiteSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    whiteSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    whiteSrv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
    whiteSrv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE hWhite = m_srvStagingHeap->GetCPUDescriptorHandleForHeapStart();
    hWhite.ptr += m_srvDescriptorSize;
    m_device->CreateShaderResourceView(nullptr, &whiteSrv, hWhite);
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::StagingSrvCpu(uint32_t slot) const {
    D3D12_CPU_DESCRIPTOR_HANDLE h = m_srvStagingHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<size_t>(slot) * m_srvDescriptorSize;
    return h;
}

uint32_t D3D12Backend::AcquireStagingSrvSlot() {
    if (!m_srvStagingHeap) return UINT32_MAX;
    if (!m_srvStagingFree.empty()) {
        const uint32_t s = m_srvStagingFree.back();
        m_srvStagingFree.pop_back();
        if (s < m_srvSlotGen.size()) ++m_srvSlotGen[s];
        return s;
    }
    if (m_srvStagingNext < kSrvStagingHeapSize) {
        const uint32_t s = m_srvStagingNext++;
        if (s < m_srvSlotGen.size()) ++m_srvSlotGen[s];
        return s;
    }
    return UINT32_MAX;
}

void D3D12Backend::ReleaseStagingSrvSlot(uint32_t slot) {
    if (slot == 0 || slot >= kSrvStagingHeapSize) return;
    if (slot < m_srvSlotGen.size()) ++m_srvSlotGen[slot];
    m_srvStagingFree.push_back(slot);
}

uint32_t D3D12Backend::GetOrCreateResidentStagingSrv(ResidentTexture* rt, const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc) {
    if (!m_srvStagingHeap || !rt || !rt->texture) return UINT32_MAX;
    for (const auto& entry : rt->stagingSrvs) {
        if (std::memcmp(&entry.desc, &srvDesc, sizeof(srvDesc)) == 0) {
            return entry.slot;
        }
    }
    const uint32_t slot = AcquireStagingSrvSlot();
    if (slot == UINT32_MAX) return UINT32_MAX;
    (++g_dcSrv, m_device)->CreateShaderResourceView(rt->texture.Get(), &srvDesc, StagingSrvCpu(slot));
    ResidentTexture::StagingSrv s;
    s.desc = srvDesc;
    s.slot = slot;
    rt->stagingSrvs.push_back(s);
    return slot;
}

uint32_t D3D12Backend::GetOrCreateResolvedStagingSrv(ResolvedTex& rt, const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc) {
    if (!m_srvStagingHeap || !rt.res) return UINT32_MAX;

    const uint32_t fmtU32 = static_cast<uint32_t>(srvDesc.Format) | (srvDesc.Shader4ComponentMapping << 8);
    if (rt.srvStagingSlot != UINT32_MAX && rt.srvStagingRes == rt.res.Get() && rt.srvStagingFmt == fmtU32) {
        return rt.srvStagingSlot;
    }
    if (rt.srvStagingSlot == UINT32_MAX) {
        rt.srvStagingSlot = AcquireStagingSrvSlot();
        if (rt.srvStagingSlot == UINT32_MAX) return UINT32_MAX;
    }
    (++g_dcSrv, m_device)->CreateShaderResourceView(rt.res.Get(), &srvDesc, StagingSrvCpu(rt.srvStagingSlot));
    if (rt.srvStagingSlot < m_srvSlotGen.size()) ++m_srvSlotGen[rt.srvStagingSlot];
    rt.srvStagingRes = rt.res.Get();
    rt.srvStagingFmt = fmtU32;
    AdvanceSrvTableEpoch();
    return rt.srvStagingSlot;
}

bool D3D12Backend::ResolvedMipsCopyLevel(ResMipChain& c, uint32_t l, ResolvedTex& s, ID3D12GraphicsCommandList* cl,
                                         uint64_t commandOrder) {
    if (!c.created || !c.tex.res || !s.res || !cl || l >= c.levels) return false;
    static std::atomic<uint64_t> s_cn{0};
    const D3D12_RESOURCE_DESC cd = c.tex.res->GetDesc(), sd = s.res->GetDesc();
    if (sd.Format != cd.Format || sd.Width != std::max<UINT64>(1, cd.Width >> l) || sd.Height != std::max<UINT>(1u, cd.Height >> l)) {
        InvalidateResMipLevel(c, l);
        const uint64_t n = s_cn.fetch_add(1) + 1;
        if (n <= 8 || (n % 5000) == 0)
            MCLA_LOG_WARN("RESOLVED-MIPS-COPY-SKIP #{} parent={:08X} level={} src {}x{} fmt={} want {}x{} fmt={}", n, c.base[0], l,
                          sd.Width, sd.Height, uint32_t(sd.Format), std::max<UINT64>(1, cd.Width >> l), std::max<UINT>(1u, cd.Height >> l), uint32_t(cd.Format));
        return false;
    }
    if (!BarrierBoundResolvedWrite(c.base[0], commandOrder, "mip-copy")) return false;
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT nb = 0;
    auto tr = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        b[nb] = {};
        b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[nb].Transition.pResource = res;
        b[nb].Transition.StateBefore = from;
        b[nb].Transition.StateAfter = to;
        b[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ++nb;
    };
    const D3D12_RESOURCE_STATES sPrev = s.state;
    if (c.tex.state != D3D12_RESOURCE_STATE_COPY_DEST) tr(c.tex.res.Get(), c.tex.state, D3D12_RESOURCE_STATE_COPY_DEST);
    if (sPrev != D3D12_RESOURCE_STATE_COPY_SOURCE) tr(s.res.Get(), sPrev, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (nb) cl->ResourceBarrier(nb, b);
    D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
    dl.pResource = c.tex.res.Get(); dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = l;
    sl.pResource = s.res.Get(); sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    nb = 0;
    tr(c.tex.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (sPrev != D3D12_RESOURCE_STATE_COPY_SOURCE) tr(s.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, sPrev);
    cl->ResourceBarrier(nb, b);
    c.tex.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const bool wasFull = c.filledMask == c.fullMask;
    c.filledMask |= (1u << l);
    c.filledEpoch[l] = m_mainSegmentEpoch;
    if (!wasFull && c.filledMask == c.fullMask) AdvanceSrvTableEpoch();
    const uint64_t n = s_cn.fetch_add(1) + 1;
    if (n <= 12 || (n % 5000) == 0)
        MCLA_LOG_WARN("RESOLVED-MIPS-COPY #{} parent={:08X} level={}/{} {}x{} filled={:X}/{:X}", n, c.base[0], l, c.levels,
                      uint32_t(sd.Width), sd.Height, c.filledMask, c.fullMask);
    if (s.lastWriteOrder > c.tex.lastWriteOrder) c.tex.lastWriteOrder = s.lastWriteOrder;
    return true;
}

void D3D12Backend::AuditResolvedBarrier(bool ok, uint32_t key, uint64_t commandOrder, const char* kind) {
    if (!p0_audit::Global().Enabled(p0_audit::kMaskResolved)) return;
    p0_audit::P0ResolvedSnapshot snapshot;
    snapshot.commandOrder = commandOrder;
    snapshot.candidateKey = snapshot.winnerKey = key;
    snapshot.candidateKnown = true;
    snapshot.metadataKnown = true;
    snapshot.barrierAttempted = true;
    snapshot.barrierFailure = !ok;
    snapshot.stagedResult = ok ? "barrier-ok" : "barrier-failed";
    p0_audit::Global().Emit(p0_audit::kMaskResolved, "RESOLVED", p0_audit::ClassifyResolved(snapshot), {
        {"commandOrder", std::to_string(commandOrder)}, {"key", p0_audit::Hex(key, 8)},
        {"barrier", "1"}, {"kind", kind}, {"ok", ok ? "1" : "0"},
    });
}

bool D3D12Backend::BarrierBoundResolvedWrite(uint32_t key, uint64_t commandOrder, const char* kind) {
    if (!ResolvedOrderFixEnabled()) return true;
    bool bound = false;
    const auto primary = m_resolved.find(key);
    if (primary != m_resolved.end() && primary->second.boundSinceFlush) bound = true;
    const auto alt = m_resolvedAlt.find(key);
    if (alt != m_resolvedAlt.end())
        for (const ResolvedTex& texture : alt->second) bound = bound || texture.boundSinceFlush;
    const auto mip = m_resMips.find(key);
    if (mip != m_resMips.end() && mip->second.tex.boundSinceFlush) bound = true;
    if (!bound) return true;
    bool anyMtPending = false;
    if (m_mtRecorderCount > 1) {
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            if (m_mtRecorderState[r].drawIssued) {
                anyMtPending = true;
                break;
            }
        }
    }
    if (anyMtPending) {
        if (!FlushActiveCommandLists()) {
            AuditResolvedBarrier(false, key, commandOrder, kind);
            return false;
        }
        for (auto& kv : m_resolved) kv.second.boundSinceFlush = false;
        for (auto& kv : m_resolvedAlt)
            for (ResolvedTex& texture : kv.second) texture.boundSinceFlush = false;
        for (auto& kv : m_resMips) kv.second.tex.boundSinceFlush = false;
    } else {
        auto primaryMut = m_resolved.find(key);
        if (primaryMut != m_resolved.end()) primaryMut->second.boundSinceFlush = false;
        auto altMut = m_resolvedAlt.find(key);
        if (altMut != m_resolvedAlt.end())
            for (ResolvedTex& texture : altMut->second) texture.boundSinceFlush = false;
        auto mipMut = m_resMips.find(key);
        if (mipMut != m_resMips.end()) mipMut->second.tex.boundSinceFlush = false;
    }
    AuditResolvedBarrier(true, key, commandOrder, kind);
    return true;
}

D3D12Backend::ResMipChain* D3D12Backend::ResolvedMipsFind(uint32_t gb, ResolvedTex& b, uint32_t mipAddr,
        uint32_t mipMax, ID3D12GraphicsCommandList* cl, uint64_t drawOrder, uint64_t& pendingOrder) {
    if (!mipAddr || !m_device || !b.res || b.isDepth || b.w == 0 || b.h == 0) return nullptr;
    uint32_t fit = 1;
    for (uint32_t d = std::max(b.w, b.h); d > 1; d >>= 1) ++fit;
    const uint32_t levels = std::min<uint32_t>(std::min<uint32_t>(mipMax + 1u, fit), 13u);
    if (levels < 2) return nullptr;
    auto it = m_resMips.find(gb);
    if (it != m_resMips.end()) {
        ResMipChain& o = it->second;
        if (o.mipAddr != mipAddr || o.levels < levels || o.tex.w != b.w   || o.tex.h != b.h || o.tex.fmt != b.fmt) {
            if (!cl) return nullptr;
            if (o.tex.boundSinceFlush) return nullptr;
            if (o.tex.srvStagingSlot != UINT32_MAX) ReleaseStagingSrvSlot(o.tex.srvStagingSlot);
            if (o.tex.res) RetireTarget(o.tex.res);
            m_resMips.erase(it);
            AdvanceSrvTableEpoch();
            it = m_resMips.end();
        }
    }
    if (it == m_resMips.end()) {
        if (!cl) return nullptr;
        ResMipChain& n = m_resMips[gb];
        n.mipAddr = mipAddr; n.levels = levels; n.base[0] = gb; n.fullMask = (1u << levels) - 1u;
        n.tex.w = b.w; n.tex.h = b.h; n.tex.fmt = b.fmt; n.tex.srvFmt = b.fmt;
        m_resMipOwner[gb] = (uint64_t(gb) << 8) | 0u;
        it = m_resMips.find(gb);
    }
    ResMipChain& c = it->second;
    if (c.bad) return nullptr;
    const auto levelTex = [&](uint32_t base) -> ResolvedTex* {
        const auto lc = m_resolvedLastColour.find(base);
        if (lc == m_resolvedLastColour.end()) return nullptr;
        const auto r = m_resolved.find(lc->second);
        return r == m_resolved.end() || !ResolveOrderAccepts(r->second.lastWriteOrder, drawOrder)
            ? nullptr : &r->second;
    };
    if (cl && !c.created && (c.attempts++ < 8 || (c.attempts & 63u) == 0)) {

        bool all = true;
        for (uint32_t l = 1; l < c.levels; ++l) {
            if (c.base[l]) continue;
            const uint32_t lw = std::max(1u, b.w >> l), lh = std::max(1u, b.h >> l);
            const uint32_t lo = l == 1 ? mipAddr : c.base[l - 1] + 1u;
            uint32_t best = 0;
            for (const auto& kv : m_resolvedLastColour) {
                if (kv.first < lo || kv.first >= mipAddr + 0x200000u || kv.first == gb || (best && kv.first >= best)) continue;
                const ResolvedTex* r = levelTex(kv.first);
                if (r && r->res && r->valid && !r->isDepth && r->w == lw && r->h == lh && r->fmt == b.fmt) best = kv.first;
            }
            if (!best) { all = false; break; }
            c.base[l] = best;
            m_resMipOwner[best] = (uint64_t(gb) << 8) | l;
        }
        if (all) {
            const UINT rs = RenderScale();
            D3D12_RESOURCE_DESC d = {};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = uint64_t(b.w) * rs; d.Height = b.h * rs; d.DepthOrArraySize = 1; d.MipLevels = static_cast<UINT16>(c.levels);
            d.Format = b.fmt; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            for (uint32_t l = 1; l < c.levels; ++l)
                if (std::max<UINT64>(1, d.Width >> l) != uint64_t(std::max(1u, b.w >> l)) * rs || std::max<UINT>(1u, d.Height >> l) != std::max(1u, b.h >> l) * rs) c.bad = true;
            D3D12_HEAP_PROPERTIES hp = {};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            Microsoft::WRL::ComPtr<ID3D12Resource> r;
            if (!c.bad && SUCCEEDED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r))) && r) {
                c.tex.res = r; c.tex.state = D3D12_RESOURCE_STATE_COMMON; c.tex.stateAtFrameStart = c.tex.state; c.tex.valid = true;
                c.created = true;
                MCLA_LOG_WARN("RESOLVED-MIPS-CREATE base={:08X} {}x{} levels={} fmt={} mipBases={:08X},{:08X},{:08X} scale={}", gb, b.w, b.h, c.levels,
                              uint32_t(b.fmt), c.base[1], c.levels > 2 ? c.base[2] : 0u, c.levels > 3 ? c.base[3] : 0u, rs);
            } else {
                c.bad = true;
                MCLA_LOG_WARN("RESOLVED-MIPS-CREATE-FAILED base={:08X} {}x{} levels={} (mip-size mismatch at scale {} or device error)", gb, b.w, b.h, c.levels, rs);
            }
        }
    }
    if (!c.created) return nullptr;
    if (cl) {
        for (uint32_t l = 0; l < c.levels; ++l) {
            if (c.filledMask & (1u << l)) continue;
            ResolvedTex* s = l == 0 ? &b : levelTex(c.base[l]);
            if (s && s->valid && s->res && !ResolvedMipsCopyLevel(c, l, *s, cl, drawOrder)) return nullptr;
        }
    }
    if (c.filledMask != c.fullMask) return nullptr;
    if (ResolveOrderAccepts(c.tex.lastWriteOrder, drawOrder)) return &c;
    if (pendingOrder == 0 || c.tex.lastWriteOrder < pendingOrder)
        pendingOrder = c.tex.lastWriteOrder;
    return nullptr;
}

bool D3D12Backend::GuestSamplerTableEnabled() {
    static const bool s_on = [] {
        const char* e = std::getenv("MCLA_TEMP_GUEST_SAMPLER");
        return !(e && e[0] == '0');
    }();
    return s_on;
}

static D3D12_SAMPLER_DESC NeutralSamplerDesc() {
    D3D12_SAMPLER_DESC neutral = {};
    neutral.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    neutral.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    neutral.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    neutral.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    neutral.MipLODBias = 0.0f;
    neutral.MaxAnisotropy = 1;
    neutral.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;

    neutral.BorderColor[0] = 0.0f;
    neutral.BorderColor[1] = 0.0f;
    neutral.BorderColor[2] = 0.0f;
    neutral.BorderColor[3] = 0.0f;
    neutral.MinLOD = 0.0f;
    neutral.MaxLOD = D3D12_FLOAT32_MAX;
    return neutral;
}

bool D3D12Backend::CreateSamplerHeap() {
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.NumDescriptors = kSamplerHeapSize;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    HRESULT hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_samplerHeap));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateDescriptorHeap (Sampler) failed with hr=0x{:08X}",
                     static_cast<uint32_t>(hr));
        return false;
    }
    m_samplerDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    m_activeSamplerHeapIdx = 0;
    m_samplerHeapSwitched = false;
    for (uint32_t i = 0; i < kSamplerHeapCount * kMaxSamplerBlocks; ++i) {
        m_f9S13Desc[i].store(0, std::memory_order_relaxed);
        m_f9S15Desc[i].store(0, std::memory_order_relaxed);
    }

    {
        const D3D12_SAMPLER_DESC neutral = NeutralSamplerDesc();
        const uint32_t neutralCount = GuestSamplerTableEnabled() ? renderer::kShaderSamplerCount : 1u;
        for (uint32_t h = 0; h < kSamplerHeapCount; ++h) {
            if (h == 0) {
                m_samplerHeaps[0].heap = m_samplerHeap;
            } else {
                HRESULT hrExtra = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_samplerHeaps[h].heap));
                if (FAILED(hrExtra)) {
                    MCLA_LOG_WARN("D3D12Backend: CreateDescriptorHeap (Sampler extra heap {}) failed hr=0x{:08X}",
                                  h, static_cast<uint32_t>(hrExtra));
                    m_samplerHeaps[h].heap.Reset();
                    continue;
                }
            }
            for (uint32_t i = 0; i < neutralCount; ++i) {
                D3D12_CPU_DESCRIPTOR_HANDLE slot(m_samplerHeaps[h].heap->GetCPUDescriptorHandleForHeapStart());
                slot.ptr += static_cast<SIZE_T>(i) * m_samplerDescriptorSize;
                m_device->CreateSampler(&neutral, slot);
            }
            if (F9GarageT13Enabled() && neutralCount > kF9S13Slot) {
                m_f9S13Desc[h * kMaxSamplerBlocks].store(
                    F9S13Pack(kF9S13LayerNeutralBlock, h, 0u, static_cast<uint32_t>(neutral.Filter),
                              static_cast<uint32_t>(neutral.AddressU), static_cast<uint32_t>(neutral.AddressV)),
                    std::memory_order_relaxed);
            }
            if (ReflShadowEnabled() && neutralCount > kF9S15Slot) {
                m_f9S15Desc[h * kMaxSamplerBlocks].store(
                    F9S15Pack(kF9S13LayerNeutralBlock, h, 0u, static_cast<uint32_t>(neutral.Filter),
                              static_cast<uint32_t>(neutral.AddressU), static_cast<uint32_t>(neutral.AddressV)),
                    std::memory_order_relaxed);
            }
            m_samplerHeaps[h].heapOffset = neutralCount;
            m_samplerHeaps[h].blockIndex.clear();
            m_samplerHeaps[h].blocks.fill({});
            m_samplerHeaps[h].blockIndex.emplace(0, 0);
        }
        m_samplerHeapOffset = neutralCount;
        m_guestSamplerIndex.clear();
        m_samplerTableGpu = m_samplerHeap->GetGPUDescriptorHandleForHeapStart();
        MCLA_LOG_INFO("D3D12Backend: Created sampler descriptor heap ({} descriptors x {} heaps, {} neutral at 0, tableMode={})",
                      kSamplerHeapSize, kSamplerHeapCount, neutralCount, GuestSamplerTableEnabled() ? 1 : 0);
    }
    return true;
}

void D3D12Backend::SetDescriptorHeapsObserved(ID3D12GraphicsCommandList* cl, UINT count,
                                              ID3D12DescriptorHeap* const* heaps) {
    cl->SetDescriptorHeaps(count, heaps);
    DrawRecorder* recorder = nullptr;
    bool mainList = false;
    if (cl == m_commandList.Get()) {
        mainList = true;
    } else {
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            if (m_mtRecorderState[r].list == cl) { recorder = &m_mtRecorderState[r]; break; }
        }
    }
    if (!mainList && !recorder) return;
    ID3D12DescriptorHeap* sampler = nullptr;
    for (UINT i = 0; i < count; ++i) {
        ID3D12DescriptorHeap* heap = heaps[i];
        if (heap == m_precompiledSamplerHeap.Get()) { sampler = heap; break; }
        for (uint32_t h = 0; h < kSamplerHeapCount; ++h) {
            if (heap == m_samplerHeaps[h].heap.Get()) { sampler = heap; break; }
        }
        if (sampler) break;
    }
    if (mainList) {
        m_mainDescriptorHeapsSet = true;
        m_mainBoundSamplerHeap = sampler;
    } else {
        recorder->descriptorHeapsSet = true;
        recorder->boundSamplerHeap = sampler;
    }
}

ID3D12DescriptorHeap* D3D12Backend::BoundSamplerHeapForList(ID3D12GraphicsCommandList* cl) const {
    if (cl == m_commandList.Get()) return m_mainBoundSamplerHeap;
    for (uint32_t r = 0; r < m_mtRecorderCount; ++r)
        if (m_mtRecorderState[r].list == cl) return m_mtRecorderState[r].boundSamplerHeap;
    return nullptr;
}

void D3D12Backend::AuditSampler(const p0_audit::P0SamplerOwner& owner, ID3D12GraphicsCommandList* cl,
                               uint32_t recorderIndex, uint64_t commandOrder) {
    if (!p0_audit::Global().Enabled(p0_audit::kMaskSampler)) return;
    p0_audit::P0SamplerSnapshot snapshot;
    snapshot.owner = owner;
    snapshot.commandOrder = commandOrder;
    snapshot.recorder = recorderIndex;
    if (cl == m_commandList.Get()) {
        snapshot.descriptorHeapsSet = m_mainDescriptorHeapsSet;
        snapshot.boundHeap = m_mainBoundSamplerHeap;
    } else {
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            if (m_mtRecorderState[r].list == cl) {
                snapshot.descriptorHeapsSet = m_mtRecorderState[r].descriptorHeapsSet;
                snapshot.boundHeap = m_mtRecorderState[r].boundSamplerHeap;
                snapshot.recorder = r;
                break;
            }
        }
    }
    p0_audit::Global().Emit(p0_audit::kMaskSampler, "SAMPLER", p0_audit::ClassifySampler(snapshot), {
        {"commandOrder", std::to_string(commandOrder)}, {"recorder", std::to_string(snapshot.recorder)},
        {"ownerHeap", p0_audit::Hex(reinterpret_cast<uintptr_t>(owner.heap), 16)},
        {"boundHeap", p0_audit::Hex(reinterpret_cast<uintptr_t>(snapshot.boundHeap), 16)},
        {"heapIndex", std::to_string(owner.heapIndex)}, {"base", std::to_string(owner.base)},
        {"handle", p0_audit::Hex(owner.handle, 16)}, {"descriptorSize", std::to_string(owner.descriptorSize)},
        {"descriptorCount", std::to_string(owner.descriptorCount)}, {"internOk", std::to_string(owner.internOk ? 1 : 0)},
        {"neutralFallback", std::to_string(owner.neutralFallback ? 1 : 0)},
    });
}

void D3D12Backend::AuditPsoRtv(const p0_audit::P0PsoRtvSnapshot& snapshot, uint32_t recorder) {
    if (!p0_audit::Global().Enabled(p0_audit::kMaskPsoRtv)) return;
    const uint32_t slots = std::max<uint32_t>({1u, snapshot.psoCount, snapshot.rtvCount});
    for (uint32_t slot = 0; slot < slots; ++slot) {
        uint8_t rtvKnownMask = 0;
        for (uint32_t i = 0; i < snapshot.rtvCount && i < snapshot.rtvSlotKnown.size(); ++i)
            if (snapshot.rtvSlotKnown[i]) rtvKnownMask |= static_cast<uint8_t>(1u << i);
        std::vector<p0_audit::Detail> details = {
            {"commandOrder", std::to_string(snapshot.commandOrder)}, {"recorder", std::to_string(recorder)},
            {"slot", std::to_string(slot)}, {"psoKnown", std::to_string(snapshot.psoKnown ? 1 : 0)},
            {"psoCount", std::to_string(snapshot.psoCount)}, {"psoMask", p0_audit::Hex(snapshot.psoMask, 2)},
            {"rtvCount", std::to_string(snapshot.rtvCount)}, {"rtvMask", p0_audit::Hex(snapshot.rtvMask, 2)},
            {"rtvFormatsKnown", std::to_string(snapshot.rtvFormatsKnown ? 1 : 0)},
            {"rtvKnownMask", p0_audit::Hex(rtvKnownMask, 2)},
            {"depthOnly", std::to_string(snapshot.depthOnly ? 1 : 0)},
            {"psoFmt", std::to_string(snapshot.psoFormats[slot])},
            {"rtvFmt", std::to_string(snapshot.rtvFormats[slot])},
        };
        p0_audit::Global().Emit(p0_audit::kMaskPsoRtv, "PSO-RTV", p0_audit::ClassifyPsoRtv(snapshot), details);
    }
}

bool D3D12Backend::CreateDecodedTexture(const uint8_t* linearPixels, uint32_t width,
                                        uint32_t height, uint32_t dxgiFormat) {

    switch (static_cast<DXGI_FORMAT>(dxgiFormat)) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8_UNORM:
            break;
        default:
            ++g_textureImportRefusalOther;
            ++g_textureImportBackendRefusals[static_cast<uint32_t>(
                TextureBackendRefusal::LegacyUnsupportedDxgi)];
            MCLA_LOG_ERROR("D3D12Backend: CreateDecodedTexture(legacy) unsupported dxgi format {}",
                           dxgiFormat);
            return false;
    }
    if (!linearPixels || width == 0 || height == 0) {

        ++g_textureImportRefusalOther;
        ++g_textureImportBackendRefusals[static_cast<uint32_t>(
            TextureBackendRefusal::LegacyBadArgs)];
        MCLA_LOG_ERROR("D3D12Backend: CreateDecodedTexture(legacy) refused: pixels={} {}x{}",
                       linearPixels ? "present" : "NULL", width, height);
        return false;
    }

    TextureImportDesc imp = {};
    native::TextureImportPlan plan = {};
    plan.ok = true;
    plan.mode = native::TextureUploadMode::ScalarCopy;
    plan.nativeDxgiFormat = dxgiFormat;
    plan.importDxgiFormat = dxgiFormat;
    plan.blockWidth = 1;
    plan.blockHeight = 1;
    plan.texelBytes = (dxgiFormat == DXGI_FORMAT_R8_UNORM) ? 1u : 4u;
    plan.blockBytes = plan.texelBytes;
    plan.blocksX = width;
    plan.blocksY = height;
    plan.formatName = "legacy-scalar";
    plan.linearByteSize = static_cast<uint32_t>(width) * height * plan.texelBytes;

    imp.plan = &plan;
    imp.mipPayloads[0] = linearPixels;
    imp.mipBytes[0] = plan.linearByteSize;
    imp.mipCount = 1;
    imp.width = width;
    imp.height = height;
    imp.srvSlot = kTexture2DSlot;
    return CreateDecodedTexture(imp);
}

bool D3D12Backend::AllocateTextureHeapRange(uint64_t size, uint64_t alignment,
                                            uint32_t& heapIndexOut, uint64_t& offsetOut, bool buffers) {
    if (!m_device || size == 0 || size > kTextureHeapMaxPlacedSize) return false;
    if (alignment == 0) alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    static const bool prefetchTextureHeap = [] {
        const char* value = std::getenv("MCLA_PREFETCH_TEXTURE_HEAP");
        return value && value[0] == '1';
    }();
    const auto heapDesc = [buffers] {
        D3D12_HEAP_DESC desc{};
        desc.SizeInBytes = kTextureHeapSize;
        desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        desc.Flags = buffers ? D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        return desc;
    };
    std::vector<TextureHeap>& heaps = buffers ? m_geoHeaps : m_textureHeaps;
    auto tryFind = [&](uint32_t startHeap) -> bool {
        for (uint32_t hi = startHeap; hi < static_cast<uint32_t>(heaps.size()); ++hi) {
            TextureHeap& heap = heaps[hi];
            for (auto it = heap.freeRanges.begin(); it != heap.freeRanges.end(); ++it) {
                const uint64_t rangeStart = it->first;
                const uint64_t rangeEnd = rangeStart + it->second;
                const uint64_t aligned = (rangeStart + alignment - 1) & ~(alignment - 1);
                if (aligned >= rangeStart && aligned <= rangeEnd && size <= (rangeEnd - aligned)) {
                    const uint64_t prefix = aligned - rangeStart;
                    const uint64_t suffix = rangeEnd - (aligned + size);
                    const uint64_t suffixStart = aligned + size;
                    if (prefix > 0) {
                        it->second = prefix;
                        if (suffix > 0) heap.freeRanges.emplace_hint(std::next(it), suffixStart, suffix);
                    } else if (suffix > 0) {
                        const auto after = std::next(it);
                        auto remainder = heap.freeRanges.extract(it);
                        remainder.key() = suffixStart;
                        remainder.mapped() = suffix;
                        heap.freeRanges.insert(after, std::move(remainder));
                    } else {
                        heap.freeRanges.erase(it);
                    }
                    heap.used += size;
                    heapIndexOut = buffers ? (hi | kGeoHeapBit) : hi;
                    offsetOut = aligned;
                    if (prefetchTextureHeap && !buffers && !m_pendingTextureHeap.valid() &&
                        hi + 1 == heaps.size() && heap.used >= kTextureHeapSize - kTextureHeapMaxPlacedSize) {
                        try {
                            m_pendingTextureHeap = std::async(std::launch::async, [device = m_device, desc = heapDesc()] {
                                Microsoft::WRL::ComPtr<ID3D12Heap> heap;
                                if (FAILED(device->CreateHeap(&desc, IID_PPV_ARGS(&heap)))) heap.Reset();
                                return heap;
                            });
                        } catch (const std::system_error&) {
                        }
                    }
                    return true;
                }
            }
        }
        return false;
    };
    if (tryFind(0)) return true;
    if (!m_retiredPlacedRanges.empty()) {
        PruneRetiredTargets();
        if (tryFind(0)) return true;
    }
    if (size > kTextureHeapSize || alignment > kTextureHeapSize) return false;
    TextureHeap nh;
    const bool traceHeap = !buffers && g_dcFrameEnabled && TempPerfStagesEnabled();
    const bool prefetchReady = !buffers && m_pendingTextureHeap.valid() &&
        m_pendingTextureHeap.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    if (prefetchReady) nh.heap = m_pendingTextureHeap.get();
    const bool usedPrefetch = nh.heap != nullptr;
    HRESULT hr = S_OK;
    if (!nh.heap) {
        const D3D12_HEAP_DESC hd = heapDesc();
        const auto heapStart = traceHeap ? DcNowNs() : 0;
        hr = m_device->CreateHeap(&hd, IID_PPV_ARGS(&nh.heap));
        if (traceHeap) BindFrameCharge(BindPhase::HeapCreate, DcNowNs() - heapStart);
    }
    if (FAILED(hr) || !nh.heap) {
        static bool s_logged = false;
        if (!s_logged) {
            s_logged = true;
            MCLA_LOG_WARN("D3D12Backend: placed texture CreateHeap(256MB) failed hr=0x{:08X}; "
                          "falling back to committed textures",
                          static_cast<uint32_t>(hr));
        }
        return false;
    }
    nh.freeRanges.emplace(0, kTextureHeapSize);
    if (traceHeap) MCLA_LOG_ERROR("TEX-PLACED-HEAP count={} prefetched={}", heaps.size() + 1, usedPrefetch);
    const uint32_t newIdx = static_cast<uint32_t>(heaps.size());
    heaps.push_back(std::move(nh));
    return tryFind(newIdx);
}

void D3D12Backend::FreeTextureHeapRange(uint32_t heapIndex, uint64_t offset, uint64_t size) {
    std::vector<TextureHeap>& heaps = (heapIndex & kGeoHeapBit) ? m_geoHeaps : m_textureHeaps;
    heapIndex &= ~kGeoHeapBit;
    if (heapIndex >= heaps.size() || size == 0) return;
    TextureHeap& heap = heaps[heapIndex];
    heap.used = (heap.used >= size) ? (heap.used - size) : 0;
    auto [it, inserted] = heap.freeRanges.emplace(offset, size);
    if (!inserted) {
        it->second = std::max(it->second, size);
    }
    auto next = std::next(it);
    if (next != heap.freeRanges.end() && it->first + it->second == next->first) {
        it->second += next->second;
        heap.freeRanges.erase(next);
    }
    if (it != heap.freeRanges.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second == it->first) {
            prev->second += it->second;
            heap.freeRanges.erase(it);
        }
    }
}

bool D3D12Backend::AllocateTexUploadSlice(uint64_t totalBytes, ID3D12Resource*& outResource,
                                          uint8_t*& outCpuPtr, uint64_t& outOffset) {
    if (!m_device || totalBytes == 0) return false;
    uint64_t done = 0;
    bool haveFenceValue = false;
    auto tryChunks = [&]() -> bool {
        for (auto& chunk : m_texUploadChunks) {
            if (!chunk.buffer || !chunk.mapped) continue;
            if (!chunk.inCurrentFrame) {
                if (!haveFenceValue) {
                    done = m_fence ? m_fence->GetCompletedValue() : 0;
                    haveFenceValue = true;
                }
                if (chunk.fenceValue <= done) chunk.used = 0;
            }
            const uint64_t aligned = (chunk.used + (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)) &
                                     ~uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
            if (aligned <= chunk.capacity && totalBytes <= chunk.capacity - aligned) {
                chunk.used = aligned + totalBytes;
                chunk.inCurrentFrame = true;
                outResource = chunk.buffer.Get();
                outCpuPtr = chunk.mapped + aligned;
                outOffset = aligned;
                return true;
            }
        }
        return false;
    };
    if (tryChunks()) return true;

    static const bool growUploadChunks = [] {
        const char* value = std::getenv("MCLA_TEX_UPLOAD_GROW_CHUNKS");
        return value && value[0] == '1';
    }();
    const uint64_t normalCapacity = std::max(kTexUploadChunkBytes, totalBytes);
    uint64_t capacity = normalCapacity;
    if (growUploadChunks) {
        const size_t steps = 1 + std::min<size_t>(m_texUploadChunks.size(), 2);
        capacity = std::max(normalCapacity, kTexUploadChunkBytes * steps);
    }
    if (!AddTexUploadChunk(capacity) &&
        (capacity == normalCapacity || !AddTexUploadChunk(normalCapacity))) return false;
    auto& chunk = m_texUploadChunks.back();
    chunk.used = totalBytes;
    chunk.inCurrentFrame = true;
    outResource = chunk.buffer.Get();
    outCpuPtr = chunk.mapped;
    outOffset = 0;
    return true;
}

bool D3D12Backend::AddTexUploadChunk(uint64_t capacity) {
    const bool trace = g_dcFrameEnabled && TempPerfStagesEnabled();
    const auto start = trace ? DcNowNs() : 0;
    D3D12_HEAP_PROPERTIES upProps = {};
    upProps.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufDesc = {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = capacity;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    TexUploadChunk nc;
    nc.capacity = capacity;
    HRESULT hr = m_device->CreateCommittedResource(
        &upProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&nc.buffer));
    if (FAILED(hr) || !nc.buffer) return false;
    void* mapped = nullptr;
    hr = nc.buffer->Map(0, nullptr, &mapped);
    if (FAILED(hr) || !mapped) return false;
    nc.mapped = static_cast<uint8_t*>(mapped);
    m_texUploadChunks.push_back(std::move(nc));
    if (trace) {
        MCLA_LOG_ERROR("TEX-UPLOAD-CHUNK count={} bytes={} init={} createMapUs={}",
                       m_texUploadChunks.size(), capacity, !m_initialized, (DcNowNs() - start) / 1000);
    }
    return true;
}

bool D3D12Backend::CreateDecodedTexture(const TextureImportDesc& desc) {
    return CreateDecodedTexture(desc, m_commandList.Get(), true);
}

bool D3D12Backend::CreateDecodedTexture(const TextureImportDesc& desc, ID3D12GraphicsCommandList* recordCl, bool allowMipgen) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_srvHeap) return false;
    ID3D12GraphicsCommandList* cl = recordCl ? recordCl : m_commandList.Get();
    if (!cl) return false;

    const native::TextureImportPlan& plan = *desc.plan;

    const uint64_t planNo = ++g_textureImportPlans;
    if (ShouldLogRefusal(planNo)) {
        MCLA_LOG_INFO("TEX-IMPORT #{} fmt={} {} dxgi={} mode={} {}x{} mips={} blockB={} ok={} "
                      "refusal={} slot={}",
                      planNo, plan.xenosFormat, plan.formatName,
                      plan.importDxgiFormat ? plan.importDxgiFormat : plan.nativeDxgiFormat,
                      (uint32_t)plan.mode, desc.width, desc.height, desc.mipCount,
                      plan.blockBytes, plan.ok ? 1 : 0,
                      native::TextureRefusalName(plan.refusal), desc.srvSlot);
    }

    if (!plan.ok) {
        const uint64_t n = ++g_textureImportRefusals[static_cast<uint32_t>(plan.refusal)];
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_ERROR("D3D12Backend: texture import refused #{} reason={} (xenosFmt={} {} "
                           "tiling) -- NULL SRV bound at slot {}",
                           n, native::TextureRefusalName(plan.refusal), plan.xenosFormat,
                           plan.formatName, desc.srvSlot);
        }
        return false;
    }

    const DXGI_FORMAT format = static_cast<DXGI_FORMAT>(
        plan.importDxgiFormat ? plan.importDxgiFormat : plan.nativeDxgiFormat);
    const HostFormatFootprint* fp = FindHostFormat(format);
    if (static_cast<uint32_t>(format) == 0 || !fp) {
        const uint64_t n = ++g_textureImportRefusalOther;
        ++g_textureImportBackendRefusals[static_cast<uint32_t>(
            TextureBackendRefusal::NoHostFormat)];
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_ERROR("D3D12Backend: texture import refused #{} reason=NoHostFormat: "
                           "plan wants dxgiFormat {} (native={} xenosFmt={} {}), which is not "
                           "in the backend import table -- NULL SRV bound at slot {}",
                           n, static_cast<uint32_t>(format), plan.nativeDxgiFormat,
                           plan.xenosFormat, plan.formatName,
                           desc.srvSlot);
        }
        return false;
    }
    if (desc.width == 0 || desc.height == 0) {
        ++g_textureImportRefusalOther;
        ++g_textureImportBackendRefusals[static_cast<uint32_t>(TextureBackendRefusal::ZeroExtent)];
        MCLA_LOG_ERROR("D3D12Backend: texture import refused: zero extent ({}x{})", desc.width,
                       desc.height);
        return false;
    }

    static const bool s_noCpuExpandMips = MclaEnvFlagOn("MCLA_NO_CPUEXPAND_MIPS");
    const bool clampCpuExpandMips =
        (plan.mode == native::TextureUploadMode::CpuExpand && desc.mipCount > 1 && s_noCpuExpandMips);
    const uint32_t mipCount = clampCpuExpandMips ? 1u : desc.mipCount;
    if (mipCount == 0 || mipCount > native::kTextureMaxMips) {
        ++g_textureImportRefusalOther;
        ++g_textureImportBackendRefusals[static_cast<uint32_t>(
            TextureBackendRefusal::MipCountOutOfRange)];
        MCLA_LOG_ERROR("D3D12Backend: texture import refused: mipCount {} outside 1..{}",
                       mipCount, native::kTextureMaxMips);
        return false;
    }
    if (mipCount > 1 && desc.generateMipChain) {
        ++g_textureImportRefusalOther;
        ++g_textureImportBackendRefusals[static_cast<uint32_t>(
            TextureBackendRefusal::MipChainAndGenerate)];
        MCLA_LOG_ERROR("D3D12Backend: texture import refused: {} mips AND generateMipChain; the "
                       "chain is either supplied or generated, never both", mipCount);
        return false;
    }
    if (mipCount > 1) {

        for (uint32_t i = 0; i < mipCount; ++i) {
            if (!desc.mipPayloads[i] || desc.mipBytes[i] == 0) {
                ++g_textureImportRefusalOther;
                ++g_textureImportBackendRefusals[static_cast<uint32_t>(
                    TextureBackendRefusal::MipLevelHasNoPayload)];
                MCLA_LOG_ERROR("D3D12Backend: texture import refused: mip {} of {} has no payload "
                               "(the chain was declared but not supplied)",
                               i, mipCount);
                return false;
            }
        }
    }
    if (desc.mipPayloads[0] == nullptr || desc.mipBytes[0] == 0) {
        ++g_textureImportRefusalOther;
        ++g_textureImportBackendRefusals[static_cast<uint32_t>(
            TextureBackendRefusal::MipZeroHasNoPayload)];
        MCLA_LOG_ERROR("D3D12Backend: texture import refused: mip 0 has no payload");
        return false;
    }
    if (desc.srvSlot >= m_srvHeapDescriptorCount) {
        ++g_textureImportRefusalOther;
        ++g_textureImportBackendRefusals[static_cast<uint32_t>(
            TextureBackendRefusal::SrvSlotOutOfRange)];
        MCLA_LOG_ERROR("D3D12Backend: texture import refused: SRV slot {} outside 0..{}",
                       desc.srvSlot, m_srvHeapDescriptorCount - 1);
        return false;
    }

    const uint8_t* level0 = desc.mipPayloads[0];
    uint32_t level0Bytes = desc.mipBytes[0];
    uint32_t mipExpandedOff[native::kTextureMaxMips] = {};
    uint32_t mipExpandedBytes[native::kTextureMaxMips] = {};
    bool mipExpandedInScratch[native::kTextureMaxMips] = {};
    if (plan.mode == native::TextureUploadMode::CpuExpand) {
        if (!desc.payloadAlreadyExpanded) {
            native::TextureRefusal expandRefusal = native::TextureRefusal::None;
            if (!native::ExpandTextureToImportBytes(plan, level0, level0Bytes, m_importScratch,
                                                    &expandRefusal)) {
                const uint64_t n = ++g_textureImportRefusals[static_cast<uint32_t>(expandRefusal)];
                if (ShouldLogRefusal(n)) {
                    MCLA_LOG_ERROR("D3D12Backend: texture expand refused #{} reason={} (xenosFmt={} "
                                   "{} payload={}B) -- NULL SRV bound at slot {}",
                                   n, native::TextureRefusalName(expandRefusal), plan.xenosFormat,
                                   plan.formatName, level0Bytes, desc.srvSlot);
                }
                return false;
            }
            level0 = m_importScratch.data();
            level0Bytes = static_cast<uint32_t>(m_importScratch.size());
        }

        if (mipCount > 1 && !desc.generateMipChain) {
            m_importMipScratch.clear();
            for (uint32_t i = 1; i < mipCount; ++i) {
                const uint32_t mipW = std::max<uint32_t>(1u, desc.width >> i);
                const uint32_t mipH = std::max<uint32_t>(1u, desc.height >> i);
                native::TextureImportPlan mipPlan = plan;
                mipPlan.blocksX = BlocksFor(mipW, plan.blockWidth);
                mipPlan.blocksY = BlocksFor(mipH, plan.blockHeight);
                mipPlan.linearByteSize = static_cast<uint32_t>(
                    uint64_t(mipPlan.blocksX) * mipPlan.blocksY * plan.blockBytes * mipPlan.arraySize);
                native::TextureRefusal expandRefusal = native::TextureRefusal::None;
                if (desc.expMipPayloads[i]) {
                    m_importMipLevelTmp.assign(desc.expMipPayloads[i], desc.expMipPayloads[i] + desc.expMipBytes[i]);
                } else if (!native::ExpandTextureToImportBytes(mipPlan, desc.mipPayloads[i], desc.mipBytes[i],
                                                        m_importMipLevelTmp, &expandRefusal)) {
                    const uint64_t n = ++g_textureImportRefusals[static_cast<uint32_t>(expandRefusal)];
                    if (ShouldLogRefusal(n)) {
                        MCLA_LOG_ERROR("D3D12Backend: texture mip {} expand refused #{} reason={} "
                                       "(xenosFmt={} {} {}x{} payload={}B) -- NULL SRV at slot {}",
                                       i, n, native::TextureRefusalName(expandRefusal),
                                       plan.xenosFormat, plan.formatName, mipW, mipH,
                                       desc.mipBytes[i], desc.srvSlot);
                    }
                    return false;
                }
                const uint32_t expandedW = mipPlan.blocksX * plan.blockWidth;
                const uint64_t expandedStride = static_cast<uint64_t>(expandedW) * fp->bytesPerBlock;
                const uint64_t tightRowBytes = static_cast<uint64_t>(mipW) * fp->bytesPerBlock;
                const uint64_t tightTotal = tightRowBytes * mipH;
                const uint64_t minExpandedBytes =
                    (mipH > 0) ? (static_cast<uint64_t>(mipH - 1u) * expandedStride + tightRowBytes) : 0ull;
                if (m_importMipLevelTmp.size() < minExpandedBytes) {
                    ++g_textureImportRefusalOther;
                    MCLA_LOG_ERROR("D3D12Backend: texture mip {} expanded buffer short ({}B < {}B)",
                                   i, m_importMipLevelTmp.size(), minExpandedBytes);
                    return false;
                }
                const uint32_t off = static_cast<uint32_t>(m_importMipScratch.size());
                m_importMipScratch.resize(static_cast<size_t>(off) + static_cast<size_t>(tightTotal));
                uint8_t* dstMip = m_importMipScratch.data() + off;
                if (expandedStride == tightRowBytes) {
                    std::memcpy(dstMip, m_importMipLevelTmp.data(), static_cast<size_t>(tightTotal));
                } else {
                    for (uint32_t y = 0; y < mipH; ++y) {
                        std::memcpy(dstMip + static_cast<size_t>(y) * tightRowBytes,
                                    m_importMipLevelTmp.data() + static_cast<size_t>(y) * expandedStride,
                                    static_cast<size_t>(tightRowBytes));
                    }
                }
                mipExpandedOff[i] = off;
                mipExpandedBytes[i] = static_cast<uint32_t>(tightTotal);
                mipExpandedInScratch[i] = true;
            }
        }
    } else if (plan.mode == native::TextureUploadMode::Refused) {
        const uint64_t n = ++g_textureImportRefusals[static_cast<uint32_t>(plan.refusal)];
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_ERROR("D3D12Backend: texture import refused #{}: plan.mode == Refused "
                           "(reason={}) -- NULL SRV bound at slot {}",
                           n, native::TextureRefusalName(plan.refusal), desc.srvSlot);
        }
        return false;
    }

    D3D12_HEAP_PROPERTIES defProps = {};
    defProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    defProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    defProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC texDesc = {};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = desc.width;
    texDesc.Height = desc.height;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = mipCount;
    texDesc.SampleDesc.Count = 1;
    texDesc.Format = format;

    if (!desc.generateMipChain) {
        switch (format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM: texDesc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; break;
            case DXGI_FORMAT_BC1_UNORM: texDesc.Format = DXGI_FORMAT_BC1_TYPELESS; break;
            case DXGI_FORMAT_BC2_UNORM: texDesc.Format = DXGI_FORMAT_BC2_TYPELESS; break;
            case DXGI_FORMAT_BC3_UNORM: texDesc.Format = DXGI_FORMAT_BC3_TYPELESS; break;
            default: break;
        }
    }
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    if (desc.generateMipChain) {
        texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }

    static const bool s_noPlacedTex = MclaEnvFlagOn("MCLA_NO_PLACED_TEX");

    static const bool s_cacheTextureUploadLayouts = [] {
        const char* value = std::getenv("MCLA_TEXTURE_UPLOAD_LAYOUT_CACHE");
        return value && value[0] == '1';
    }();
    TextureUploadLayout* layout = nullptr;
    if (s_cacheTextureUploadLayouts) {
        const uint64_t layoutKey = uint64_t(desc.width) * 0x9E3779B185EBCA87ull ^
                                   uint64_t(desc.height) * 0xC2B2AE3D27D4EB4Full ^
                                   uint64_t(texDesc.Format) * 0x165667B19E3779F9ull ^
                                   uint64_t(mipCount) * 0x85EBCA77C2B2AE63ull ^ texDesc.Flags;
        layout = &m_textureUploadLayouts[(layoutKey ^ (layoutKey >> 32)) % m_textureUploadLayouts.size()];
        if (layout->width != desc.width || layout->height != desc.height ||
            layout->format != texDesc.Format || layout->mipCount != mipCount || layout->flags != texDesc.Flags) {
            layout->width = desc.width;
            layout->height = desc.height;
            layout->format = texDesc.Format;
            layout->mipCount = mipCount;
            layout->flags = texDesc.Flags;
            layout->allocation = {};
            layout->bytes = 0;
        }
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    uint32_t placedHeapIndex = UINT32_MAX;
    uint64_t placedHeapOffset = 0;
    uint64_t placedHeapSize = 0;
    HRESULT hr = E_FAIL;

    const bool traceImport = g_dcFrameEnabled && TempPerfStagesEnabled();
    const int64_t resourceStart = traceImport ? DcNowNs() : 0;
    if (!s_noPlacedTex) {
        D3D12_RESOURCE_ALLOCATION_INFO allocInfo = layout ? layout->allocation : D3D12_RESOURCE_ALLOCATION_INFO{};
        if (allocInfo.SizeInBytes == 0) {
            const auto infoStart = traceImport ? DcNowNs() : 0;
            allocInfo = m_device->GetResourceAllocationInfo(0, 1, &texDesc);
            if (traceImport) BindFrameCharge(BindPhase::AllocationInfo, DcNowNs() - infoStart);
            if (layout) layout->allocation = allocInfo;
        }
        const auto rangeStart = traceImport ? DcNowNs() : 0;
        const bool hasRange = allocInfo.SizeInBytes > 0 && allocInfo.SizeInBytes <= kTextureHeapMaxPlacedSize &&
            AllocateTextureHeapRange(allocInfo.SizeInBytes, allocInfo.Alignment, placedHeapIndex, placedHeapOffset);
        if (traceImport) BindFrameCharge(BindPhase::HeapRange, DcNowNs() - rangeStart);
        if (hasRange) {
            const auto placedStart = traceImport ? DcNowNs() : 0;
            hr = m_device->CreatePlacedResource(
                m_textureHeaps[placedHeapIndex].heap.Get(), placedHeapOffset,
                &texDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture));
            if (traceImport) BindFrameCharge(BindPhase::PlacedTexture, DcNowNs() - placedStart);
            if (FAILED(hr) || !texture) {
                FreeTextureHeapRange(placedHeapIndex, placedHeapOffset, allocInfo.SizeInBytes);
                placedHeapIndex = UINT32_MAX;
                placedHeapOffset = 0;
            } else {
                placedHeapSize = allocInfo.SizeInBytes;
            }
        }
    }

    if (!texture) {
        const auto committedStart = traceImport ? DcNowNs() : 0;
        hr = m_device->CreateCommittedResource(
            &defProps, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&texture));
        if (traceImport) BindFrameCharge(BindPhase::CommittedTexture, DcNowNs() - committedStart);
    }
    const int64_t uploadStart = traceImport ? DcNowNs() : 0;
    if (traceImport) BindFrameCharge(BindPhase::TextureResource, uploadStart - resourceStart);
    if (FAILED(hr) || !texture) {
        ++g_textureImportRefusalOther;

        static bool s_removedReasonLogged = false;
        if (!s_removedReasonLogged) {
            s_removedReasonLogged = true;
            const HRESULT reason = m_device ? m_device->GetDeviceRemovedReason() : E_FAIL;
            MCLA_LOG_ERROR("D3D12Backend: DEVICE-REMOVED-REASON #1 hr=0x{:08X} "
                           "removedReason=0x{:08X} -- reason={} (S_OK: the device "
                           "was NEVER removed; 0x887A0005 here is a creation-path "
                           "failure reporting the device-removed code)",
                           static_cast<uint32_t>(hr), static_cast<uint32_t>(reason),
                           reason == S_OK ? "DEVICE_OK" : "DEVICE_REALLY_REMOVED");
        }
        MCLA_LOG_ERROR("D3D12Backend: texture import refused: CreateCommittedResource "
                       "{}x{}x{} mips fmt={} failed hr=0x{:08X}",
                       desc.width, desc.height, mipCount, static_cast<uint32_t>(format),
                       static_cast<uint32_t>(hr));
        return false;
    }

    auto releaseUnusedPlaced = [&]() {
        if (placedHeapIndex != UINT32_MAX) {
            texture.Reset();
            FreeTextureHeapRange(placedHeapIndex, placedHeapOffset, placedHeapSize);
            placedHeapIndex = UINT32_MAX;
            placedHeapOffset = 0;
            placedHeapSize = 0;
        }
    };

    SetTrackedState(texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[native::kTextureMaxMips] = {};
    const UINT numFootprints = desc.generateMipChain ? 1u : mipCount;
    const bool layoutHit = layout && layout->bytes != 0 && layout->bytes != UINT64_MAX;
    UINT64 totalBytes = 0;
    if (layoutHit) {
        totalBytes = layout->bytes;
        std::copy_n(layout->footprints, numFootprints, footprints);
    } else {
        m_device->GetCopyableFootprints(&texDesc, 0, numFootprints, 0, footprints,
                                        nullptr, nullptr, &totalBytes);
        if (layout && totalBytes != 0 && totalBytes != UINT64_MAX) {
            layout->bytes = totalBytes;
            std::copy_n(footprints, numFootprints, layout->footprints);
        }
    }
    if (traceImport) (layoutHit ? g_uploadLayoutHits : g_uploadLayoutMisses).fetch_add(1, std::memory_order_relaxed);

    if (!m_inFrame) {
        if (!BeginFrame()) {
            releaseUnusedPlaced();
            return false;
        }
    }

    if (totalBytes == 0 || totalBytes == UINT64_MAX) {
        releaseUnusedPlaced();
        ++g_textureImportRefusalOther;
        MCLA_LOG_ERROR("D3D12Backend: texture import refused: GetCopyableFootprints returned {} "
                       "bytes for {}x{} mips={}",
                       totalBytes, desc.width, desc.height, numFootprints);

        AbandonFrame("texture-import:zero-footprint");
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    ID3D12Resource* uploadRes = nullptr;
    uint8_t* uploadCpuBase = nullptr;
    uint64_t uploadSliceOffset = 0;
    if (!s_noPlacedTex && AllocateTexUploadSlice(totalBytes, uploadRes, uploadCpuBase, uploadSliceOffset)) {

    } else {
        D3D12_HEAP_PROPERTIES upProps = {};
        upProps.Type = D3D12_HEAP_TYPE_UPLOAD;
        upProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        upProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

        D3D12_RESOURCE_DESC bufDesc = {};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = totalBytes;
        bufDesc.Height = 1;
        bufDesc.DepthOrArraySize = 1;
        bufDesc.MipLevels = 1;
        bufDesc.SampleDesc.Count = 1;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        hr = m_device->CreateCommittedResource(&upProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&staging));
        if (FAILED(hr)) {
            releaseUnusedPlaced();
            ++g_textureImportRefusalOther;
            MCLA_LOG_ERROR("D3D12Backend: texture import refused: staging ({}B) failed hr=0x{:08X}",
                           static_cast<uint32_t>(totalBytes), static_cast<uint32_t>(hr));
            return false;
        }

        void* mapped = nullptr;
        hr = staging->Map(0, nullptr, &mapped);
        if (FAILED(hr) || !mapped) {
            releaseUnusedPlaced();
            ++g_textureImportRefusalOther;
            MCLA_LOG_ERROR("D3D12Backend: texture import refused: staging Map failed hr=0x{:08X}",
                           static_cast<uint32_t>(hr));
            return false;
        }
        uploadRes = staging.Get();
        uploadCpuBase = static_cast<uint8_t*>(mapped);
        uploadSliceOffset = 0;
    }

    const int64_t fillStart = traceImport ? DcNowNs() : 0;
    if (traceImport) BindFrameCharge(BindPhase::UploadSetup, fillStart - uploadStart);
    uint64_t copyLevels = 0;
    const bool bcVerify = BcVerifyOn() && plan.mode == native::TextureUploadMode::DirectBlockCopy &&
                          native::BcUploadsNatively(plan.xenosFormat, desc.width, desc.height) &&
                          g_bcVerifyStarted[plan.xenosFormat & 63u].fetch_add(1, std::memory_order_relaxed) < BcVerifyLimit();
    bool bcVerifyGood = true;
    if (!desc.generateMipChain) {
        for (uint32_t i = 0; i < mipCount; ++i) {
            const uint32_t mipW = std::max<uint32_t>(1, desc.width >> i);
            const uint32_t mipH = std::max<uint32_t>(1, desc.height >> i);
            const uint32_t blocksX = BlocksFor(mipW, fp->blockWidth);
            const uint32_t blocksY = BlocksFor(mipH, fp->blockHeight);
            const uint64_t srcPitch =
                static_cast<uint64_t>(blocksX) * fp->bytesPerBlock;
            const uint8_t* src = desc.mipPayloads[i];
            uint32_t srcBytes = desc.mipBytes[i];
            uint64_t srcRowStride = srcPitch;
            if (i == 0 && level0 != desc.mipPayloads[0]) {
                src = level0;
                srcBytes = level0Bytes;
            }
            if (i == 0 && plan.mode == native::TextureUploadMode::CpuExpand && plan.blockWidth > 1u) {
                const uint64_t expandedW =
                    static_cast<uint64_t>(BlocksFor(mipW, plan.blockWidth)) * plan.blockWidth;
                const uint64_t expandedStride = expandedW * fp->bytesPerBlock;
                if (expandedStride > srcPitch) srcRowStride = expandedStride;
            } else if (mipExpandedInScratch[i]) {
                src = m_importMipScratch.data() + mipExpandedOff[i];
                srcBytes = mipExpandedBytes[i];
            }

            const uint64_t need = (blocksY > 0 && srcRowStride > srcPitch)
                ? ((static_cast<uint64_t>(blocksY - 1u) * srcRowStride) + srcPitch)
                : (srcPitch * blocksY);
            if (srcBytes < need) {
                if (staging) staging->Unmap(0, nullptr);
                releaseUnusedPlaced();
                ++g_textureImportRefusalOther;
                ++g_textureImportBackendRefusals[static_cast<uint32_t>(
                    TextureBackendRefusal::ShortPayload)];
                MCLA_LOG_ERROR("D3D12Backend: texture import refused: mip {} payload {}B < "
                               "{} rows x {}B pitch = {}B needed",
                               i, srcBytes, blocksY, srcPitch, need);
                return false;
            }
            uint8_t* dst = uploadCpuBase + footprints[i].Offset;
            const UINT64 dstPitch = footprints[i].Footprint.RowPitch;

            static uint32_t s_payloadDiag = 0;
            const uint32_t pd = ++s_payloadDiag;
            if ((pd <= 6 || (pd % 200) == 0) && spdlog::should_log(spdlog::level::info)) {
                uint32_t nonzero = 0, dwords = srcBytes / 4;
                const uint32_t* sp = reinterpret_cast<const uint32_t*>(src);
                for (uint32_t w = 0; w < dwords; ++w) if (sp[w] != 0) ++nonzero;
                {
                    MCLA_LOG_INFO("PAYLOAD-CONTENT #{} {}x{} fmt={} bytes={} "
                                  "nonzeroDwords={}/{} first32={:08X} {:08X} "
                                  "{:08X} {:08X}",
                                  pd, desc.width, desc.height,
                                  static_cast<uint32_t>(format), srcBytes,
                                  nonzero, dwords,
                                  dwords > 0 ? sp[0] : 0u,
                                  dwords > 1 ? sp[1] : 0u,
                                  dwords > 2 ? sp[2] : 0u,
                                  dwords > 3 ? sp[3] : 0u);

                    if (desc.width == 256 && desc.height == 256 && dwords == 65536) {
                        char bands[9] = {};
                        for (int b = 0; b < 8; ++b) {
                            uint32_t bnz = 0;
                            for (uint32_t r = b * 32; r < (uint32_t)(b + 1) * 32; ++r) {
                                for (uint32_t x = 0; x < 256; ++x) {
                                    if (sp[r * 256 + x] != 0) { bnz = 1; break; }
                                }
                                if (bnz) break;
                            }
                            bands[b] = bnz ? 'X' : '.';
                        }
                        bands[8] = 0;
                        MCLA_LOG_INFO("PAYLOAD-ROWMAP #{} 256x256 bands32={} "
                                      "(each char = 32 rows, X=has-nonzero)",
                                      pd, bands);

                        for (int gy = 0; gy < 16; ++gy) {
                            char row[17] = {};
                            for (int gx = 0; gx < 16; ++gx) {
                                uint32_t hit = 0;
                                for (uint32_t r = gy * 16; r < (uint32_t)(gy + 1) * 16 && !hit; ++r) {
                                    for (uint32_t x = gx * 16; x < (uint32_t)(gx + 1) * 16; ++x) {
                                        if (sp[r * 256 + x] != 0) { hit = 1; break; }
                                    }
                                }
                                row[gx] = hit ? 'X' : '.';
                            }
                            row[16] = 0;
                            MCLA_LOG_INFO("PAYLOAD-GRID #{} gy={} {}", pd, gy, row);
                        }
                    }
                }
            }
            for (uint32_t y = 0; y < blocksY; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * dstPitch,
                            src + static_cast<size_t>(y) * srcRowStride,
                            static_cast<size_t>(srcPitch));
            }
            if (bcVerify)
                bcVerifyGood &= BcVerifyLevel(plan, i, mipW, mipH, blocksX, blocksY, srcPitch, src, srcBytes,
                                              dst, dstPitch, footprints[i].Footprint.Format);

            ++copyLevels;
        }
    }
    if (bcVerify) {
        const uint64_t vt = g_bcVerifyTex.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (vt <= 4u || (vt % 32u) == 0u || !bcVerifyGood)
            MCLA_LOG_ERROR("BC-VERIFY textures={} levels={} badLevels={} badTexels={} last fmt={} {}x{} mips={} ok={}",
                           vt, g_bcVerifyLevels.load(), g_bcVerifyBadLevels.load(), g_bcVerifyBadTexels.load(),
                           plan.xenosFormat, desc.width, desc.height, mipCount, bcVerifyGood ? 1 : 0);
    }
    if (staging) staging->Unmap(0, nullptr);

    const int64_t copyStart = traceImport ? DcNowNs() : 0;
    if (traceImport) BindFrameCharge(BindPhase::UploadFill, copyStart - fillStart);
    for (uint32_t i = 0; i < copyLevels; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
        dstLoc.pResource = texture.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = i;
        D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
        srcLoc.pResource = uploadRes;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = footprints[i];
        srcLoc.PlacedFootprint.Offset += uploadSliceOffset;
        cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    }

    TEMP_RMCHK("import-post-copy");
    if (copyLevels == mipCount && mipCount > 0) {
        TransitionResource(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                           D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, cl);
    }
    if (traceImport) BindFrameCharge(BindPhase::CopyCommands, DcNowNs() - copyStart);

    if (desc.generateMipChain && allowMipgen) {
        if (!GenerateMipmaps(texture.Get(), mipCount)) {
            RetireTarget(std::move(texture));
            if (placedHeapIndex != UINT32_MAX) {
                m_retiredPlacedRanges.push_back({ UINT64_MAX, placedHeapIndex,
                                                  placedHeapOffset, placedHeapSize });
            }
            if (staging) RetireTarget(std::move(staging));
            ++g_textureImportRefusalOther;
            ++g_textureImportBackendRefusals[static_cast<uint32_t>(
                TextureBackendRefusal::MipgenFailed)];
            MCLA_LOG_ERROR("D3D12Backend: texture import: mipgen failed for {}x{} chain of {} "
                           "levels; mip 0 is resident, the rest are undefined",
                           desc.width, desc.height, mipCount);
            return false;
        }
    }

    if (!desc.outTexture || desc.outSrvGpu) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = format;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels = mipCount;

        D3D12_CPU_DESCRIPTOR_HANDLE srvHandle(m_srvHeap->GetCPUDescriptorHandleForHeapStart());
        srvHandle.ptr += static_cast<size_t>(desc.srvSlot) * m_srvDescriptorSize;
        TEMP_RMCHK("import-pre-srv");
        ResetStaticSrvDedupe();
        m_device->CreateShaderResourceView(texture.Get(), &srvDesc, srvHandle);
        TEMP_RMCHK("import-post-srv");
        m_decodedTextureSrvGpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
        m_decodedTextureSrvGpu.ptr += static_cast<size_t>(desc.srvSlot) * m_srvDescriptorSize;
    }

    if (desc.outHeapIndex) *desc.outHeapIndex = placedHeapIndex;
    if (desc.outHeapOffset) *desc.outHeapOffset = placedHeapOffset;
    if (desc.outHeapSize) *desc.outHeapSize = placedHeapSize;
    if (desc.outTexture) {
        *desc.outTexture = texture;
        if (staging) RetireTarget(std::move(staging));
    } else {
        RetireTarget(std::move(m_decodedTexture));
        if (m_decodedTextureHeapIndex != UINT32_MAX) {
            m_retiredPlacedRanges.push_back({ UINT64_MAX, m_decodedTextureHeapIndex,
                                              m_decodedTextureHeapOffset, m_decodedTextureHeapSize });
        }
        RetireTarget(std::move(m_decodedTextureUpload));
        m_decodedTexture = texture;
        m_decodedTextureHeapIndex = placedHeapIndex;
        m_decodedTextureHeapOffset = placedHeapOffset;
        m_decodedTextureHeapSize = placedHeapSize;
        m_decodedTextureUpload = staging;
    }

    if (desc.outSrvGpu) *desc.outSrvGpu = m_decodedTextureSrvGpu;

    const uint64_t n = ++g_textureImportOk;
    NoteTexFmtImport(plan.xenosFormat, static_cast<uint32_t>(plan.mode), totalBytes, desc.width, desc.height);
    static const bool s_texImpDiag = MclaEnvFlagOn("MCLA_TEX_IMP_DIAG");
    if (s_texImpDiag && desc.mipPayloads[0] && desc.mipBytes[0]) {
        uint64_t ih = 1469598103934665603ull;
        const size_t hn = std::min<size_t>(256u, desc.mipBytes[0]);
        for (size_t i = 0; i < hn; ++i) {
            ih ^= desc.mipPayloads[0][i];
            ih *= 1099511628211ull;
        }
        if (n <= 500 || (n % 100) == 0)
            MCLA_LOG_INFO("TEX-IMP-DIAG #{} ih={:016X} {}x{} fmt={} bytes={}",
                          n, ih, desc.width, desc.height,
                          plan.xenosFormat, desc.mipBytes[0]);
    }
    if (n <= kRefuseLogFirst || (n % kRefuseLogEvery) == 0) {
        MCLA_LOG_INFO("TEX-IMPORT #{} fmt={} {} dxgi={} mode={} {}x{} mips={} blockB={}",
            n, plan.xenosFormat, plan.formatName, static_cast<uint32_t>(format),
            (uint32_t)plan.mode, desc.width, desc.height, plan.mipCount, plan.blockBytes);
    }

    static std::atomic<uint64_t> s_texImpLog{0};
    if (const uint64_t ti = ++s_texImpLog; ti <= 200 || (ti % 100) == 0)
    MCLA_LOG_INFO("D3D12Backend: texture imported {}x{} mips={} fmt={} ({}B/block) slot=t{}",
                  desc.width, desc.height, mipCount, static_cast<uint32_t>(format),
                  fp->bytesPerBlock, desc.srvSlot);
    return true;
}

uint32_t D3D12Backend::AcquireTexturePoolSlot() {
    if (!m_texturePoolFree.empty()) {
        const uint32_t idx = m_texturePoolFree.back();
        m_texturePoolFree.pop_back();
        m_texturePoolByHandle[idx] = &m_texturePoolSlots[idx];

        ++m_texturePoolSlots[idx].gen;
        return idx + 1;
    }
    const size_t oldCapacity = m_texturePoolSlots.capacity();
    m_texturePoolSlots.emplace_back();
    ++m_texturePoolSlots.back().gen;
    m_texturePoolByHandle.push_back(&m_texturePoolSlots.back());

    if (m_texturePoolSlots.capacity() != oldCapacity) {
        for (size_t i = 0; i < m_texturePoolSlots.size(); ++i) {
            if (m_texturePoolByHandle[i] != nullptr)
                m_texturePoolByHandle[i] = &m_texturePoolSlots[i];
        }
    }
    return static_cast<uint32_t>(m_texturePoolSlots.size());
}

void D3D12Backend::ReleaseTexturePoolSlot(uint64_t handle) {
    if (handle == 0 || handle > m_texturePoolByHandle.size()) return;
    const uint32_t idx = static_cast<uint32_t>(handle - 1);
    m_texturePoolByHandle[idx] = nullptr;
    ++m_texturePoolSlots[idx].gen;
    if (!m_texturePoolSlots[idx].stagingSrvs.empty()) {
        for (const auto& s : m_texturePoolSlots[idx].stagingSrvs) {
            if (s.slot != 0 && s.slot < kSrvStagingHeapSize) {
                if (s.slot < m_srvSlotGen.size()) ++m_srvSlotGen[s.slot];
                m_deferredStagingSrvFree.push_back(s.slot);
            }
        }
        m_texturePoolSlots[idx].stagingSrvs.clear();
    }

    RetireTarget(std::move(m_texturePoolSlots[idx].texture));
    if (m_texturePoolSlots[idx].heapIndex != UINT32_MAX) {
        m_retiredPlacedRanges.push_back({ UINT64_MAX,
                                          m_texturePoolSlots[idx].heapIndex,
                                          m_texturePoolSlots[idx].heapOffset,
                                          m_texturePoolSlots[idx].heapSize });
        m_texturePoolSlots[idx].heapIndex = UINT32_MAX;
        m_texturePoolSlots[idx].heapOffset = 0;
        m_texturePoolSlots[idx].heapSize = 0;
    }
    RetireTarget(std::move(m_texturePoolSlots[idx].upload));
    m_texturePoolFree.push_back(idx);
}

struct FrameTextureMemo {
    uint64_t epoch = 0;
    uint8_t descriptorBytes[24];
    uint32_t handle;
    uint32_t dxgiFormat;
    uint32_t mipCount = 1;
    uint64_t gen = 0;
    uint64_t contentId = 0;
    uint32_t modW = 0;
    uint32_t modH = 0;
};
static constexpr uint32_t kFrameTextureMemoSlots = 1024;
static FrameTextureMemo s_frameTextures[kFrameTextureMemoSlots];
static uint64_t s_frameTextureEpoch = 1;

static inline uint32_t HashFrameTexDesc(const uint8_t* descriptorBytes) {
    uint64_t w0, w1, w2;
    std::memcpy(&w0, descriptorBytes + 0, 8);
    std::memcpy(&w1, descriptorBytes + 8, 8);
    std::memcpy(&w2, descriptorBytes + 16, 8);
    uint64_t h = 14695981039346656037ull;
    h ^= w0; h *= 1099511628211ull;
    h ^= w1; h *= 1099511628211ull;
    h ^= w2; h *= 1099511628211ull;
    return static_cast<uint32_t>((h ^ (h >> 32)) & (kFrameTextureMemoSlots - 1u));
}

static const FrameTextureMemo* FindFrameTexture(const uint8_t* descriptorBytes, uint64_t contentId = 0,
                                                uint32_t mipCount = 0, bool hasPayload = false) {
    if (contentId == 0 && hasPayload) return nullptr;
    const FrameTextureMemo& m = s_frameTextures[HashFrameTexDesc(descriptorBytes)];
    if (m.epoch != s_frameTextureEpoch) return nullptr;
    if (std::memcmp(m.descriptorBytes, descriptorBytes, 24) != 0) return nullptr;
    if (contentId != 0 && m.contentId != contentId) return nullptr;
    if (mipCount != 0 && m.mipCount != mipCount) return nullptr;
    return &m;
}

static void RecordFrameTexture(const uint8_t* descriptorBytes, uint32_t handle,
                               uint32_t dxgiFormat, uint64_t gen, uint64_t contentId,
                               uint32_t mipCount, uint32_t modW = 0, uint32_t modH = 0) {
    FrameTextureMemo& m = s_frameTextures[HashFrameTexDesc(descriptorBytes)];
    m.epoch = s_frameTextureEpoch;
    std::memcpy(m.descriptorBytes, descriptorBytes, 24);
    m.handle = handle;
    m.dxgiFormat = dxgiFormat;
    m.mipCount = mipCount;
    m.gen = gen;
    m.contentId = contentId;
    m.modW = modW;
    m.modH = modH;
}

void D3D12Backend::ClearFrameTextures() {
    ++s_frameTextureEpoch;
    if (s_frameTextureEpoch == 0) {
        for (auto& m : s_frameTextures) m.epoch = 0;
        s_frameTextureEpoch = 1;
    }
}

uint32_t D3D12Backend::ResolveGuestTexturesToStaging(
    const GuestTextureEntry* entries, uint32_t count,
    ID3D12GraphicsCommandList* uploadCl, bool allowMipgen,
    uint32_t (&outStagedSlots)[kShaderTextureSlotCount],
    uint64_t& outTableHash, std::vector<FallbackSrv>* outFallbackSrvs,
    uint64_t commandOrder, bool* outUsedResolvedRt,
    uint32_t* outResolvedKeys, uint64_t* outResolvedWriteOrders,
    uint64_t* outResolvedContentGens, uint64_t* outResolvedPendingOrders,
    uint8_t* outResolvedFallbackFlags, uint64_t psProgramHash,
    F9T13Bind* outF9T13, uint32_t* outResolvedChainKeys, uint64_t* outResolvedChainOrders) {
    if (count > kMaxGuestTextureDescriptors) count = kMaxGuestTextureDescriptors;
    if (outUsedResolvedRt) *outUsedResolvedRt = false;
    if (outResolvedKeys) {
        for (uint32_t i = 0; i < count; ++i) outResolvedKeys[i] = 0;
    }
    if (outResolvedWriteOrders) {
        for (uint32_t i = 0; i < count; ++i) outResolvedWriteOrders[i] = 0;
    }
    if (outResolvedContentGens) {
        for (uint32_t i = 0; i < count; ++i) outResolvedContentGens[i] = 0;
    }
    if (outResolvedPendingOrders) {
        for (uint32_t i = 0; i < count; ++i) outResolvedPendingOrders[i] = 0;
    }
    if (outResolvedFallbackFlags) {
        for (uint32_t i = 0; i < count; ++i) outResolvedFallbackFlags[i] = 0;
    }
    if (outResolvedChainKeys) {
        for (uint32_t i = 0; i < count; ++i) outResolvedChainKeys[i] = UINT32_MAX;
    }
    if (outResolvedChainOrders) {
        for (uint32_t i = 0; i < count; ++i) outResolvedChainOrders[i] = 0;
    }
    for (uint32_t s = 0; s < kShaderTextureSlotCount; ++s) outStagedSlots[s] = 0;
    outTableHash = 0;
    if (outFallbackSrvs) outFallbackSrvs->clear();
    if (!m_srvHeap || !m_device) return 0;
    if (count == 0 || entries == nullptr) return 0;
    if (uploadCl && uploadCl == m_commandList.Get() && !m_mainListOpen) return 0;

    uint32_t bound = 0;
    ++m_textureBindPasses;
    const bool capturePixProbe = PixProbeEnabled() && (outFallbackSrvs != &m_stage2FallbackSrvs);
    if (capturePixProbe) {
        s_pixprobeTexCount = 0;
        s_pixprobeCurSamplesSceneColor = false;
    }
    uint32_t (&stagedSlots)[kShaderTextureSlotCount] = outStagedSlots;
    std::vector<FallbackSrv> localFallbackSrvs;
    std::vector<FallbackSrv>& fallbackSrvs = outFallbackSrvs ? *outFallbackSrvs : localFallbackSrvs;

    if (m_textureBindPasses <= 4 || (m_textureBindPasses % 500) == 0) {

        MCLA_LOG_INFO("BIND-PHASE #{} entries={} count={}",
                      m_textureBindPasses, static_cast<const void*>(entries), count);
    }

    for (uint32_t e = 0; e < count; ++e) {
        const GuestTextureEntry& entry = entries[e];
        const uint64_t drawOrder = entry.drawOrder != 0 ? entry.drawOrder : commandOrder;

        const bool gammaView = [&] {
            const uint8_t* b = entry.descriptorBytes;
            const uint32_t d0 = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
            return ((d0 >> 2) & 63u) == 63u;
        }();

        const bool signedView = [&] {
            const uint8_t* b = entry.descriptorBytes;
            const uint32_t d0 = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
            return ((d0 >> 2) & 63u) == 21u;
        }();

        const auto viewFormat = [&](uint32_t dxgi) -> DXGI_FORMAT {
            switch (dxgi) {
                case 27u: case 28u: case 29u:
                    return gammaView ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                                     : (signedView ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_R8G8B8A8_UNORM);
                case 70u: case 71u: case 72u: return gammaView ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
                case 73u: case 74u: case 75u: return gammaView ? DXGI_FORMAT_BC2_UNORM_SRGB : DXGI_FORMAT_BC2_UNORM;
                case 76u: case 77u: case 78u: return gammaView ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
                default: return static_cast<DXGI_FORMAT>(dxgi);
            }
        };

        const uint32_t idx = entry.descriptorIndex;
        const uint32_t slot = idx;

        {
            const bool oddIdx = (idx >= kShaderTextureSlotCount);
            const bool oddPtr = (entry.mipPayloads[0] != nullptr &&
                                 (entry.mipPayloads[0] < reinterpret_cast<const uint8_t*>(0x100000u) ||
                                  entry.mipBytes[0] == 0 || entry.mipBytes[0] > 16777216u));

            const bool oddType = ((entry.descriptorBytes[3] & 3u) != 2u);
            if (oddIdx || oddPtr || oddType) {
                MCLA_LOG_ERROR("BIND-ODD pass={} e={} idx={} slot={} pay={} bytes={} mips={} "
                               "d0={:02X}{:02X}{:02X}{:02X} oddIdx={} oddPtr={} oddType={}",
                               m_textureBindPasses, e, idx, slot,
                               static_cast<const void*>(entry.mipPayloads[0]),
                               entry.mipBytes[0], entry.mipCount,
                               entry.descriptorBytes[0], entry.descriptorBytes[1],
                               entry.descriptorBytes[2], entry.descriptorBytes[3],
                               oddIdx ? 1 : 0, oddPtr ? 1 : 0, oddType ? 1 : 0);
            }
        }
        static std::atomic<uint64_t> s_bindEntryLog{0};
        if ((m_textureBindPasses <= 4 || (m_textureBindPasses % 500) == 0) && ShouldLogRefusal(++s_bindEntryLog)) {
            MCLA_LOG_INFO("BIND-ENTRY pass={} e={} idx={} slot={} pay={} bytes={} mips={} d0={:02X}{:02X}{:02X}{:02X}",
                          m_textureBindPasses, e, idx, slot,
                          static_cast<const void*>(entry.mipPayloads[0]),
                          entry.mipBytes[0], entry.mipCount,
                          entry.descriptorBytes[0], entry.descriptorBytes[1],
                          entry.descriptorBytes[2], entry.descriptorBytes[3]);
        }

        auto writeNullSrv = [&](bool whiteFallback = false, int site = __builtin_LINE()) {
            if (idx < kShaderTextureSlotCount) {
                stagedSlots[idx] = whiteFallback ? 1u : 0u;
            }
            if (NullSrvTraceOn()) g_nullSrvSite[static_cast<uint32_t>(site) & 2047u].fetch_add(1, std::memory_order_relaxed);
        };

        if (idx >= kShaderTextureSlotCount) {

            const uint64_t n = ++g_textureBindRefusals;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: t{} refused #{}: root signature binds t0..t{} only "
                               "(heap holds {} slots); NULL SRV at slot {}",
                               idx, n, kShaderTextureSlotCount - 1, m_srvHeapDescriptorCount, slot);
            }
            writeNullSrv();
            continue;
        }

        native::GuestTextureDesc gtd = {};
        if (!native::DecodeGuestTextureDescriptor(entry.descriptorBytes, gtd)) {
            const uint64_t n = ++g_textureBindRefusals;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: t{} descriptor refused #{}: {} -- NULL SRV at slot {}",
                               idx, n, gtd.refusal ? gtd.refusal : "decode-failed", slot);
            }
            writeNullSrv();
            continue;
        }

        const auto guestMapping = [&](uint32_t dxgi) -> UINT {
            const bool rgbaOrBc = dxgi == 28u || dxgi == 29u || dxgi == 71u || dxgi == 72u || dxgi == 74u || dxgi == 75u || dxgi == 77u || dxgi == 78u;
            const bool hostSwz = (dxgi == 61u || dxgi == 49u || dxgi == 80u);
            if (!rgbaOrBc && !hostSwz) return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            const uint8_t* b = entry.descriptorBytes;
            const uint32_t d3 = (uint32_t(b[12]) << 24) | (uint32_t(b[13]) << 16) | (uint32_t(b[14]) << 8) | b[15];
            const uint32_t swz = (d3 >> 1) & 0xFFFu;
            uint32_t c[4];
            for (uint32_t i = 0; i < 4; ++i) {
                const uint32_t v = (swz >> (3 * i)) & 7u;
                if (v >= 4u) c[i] = v & 5u;
                else c[i] = v <= 5u ? v : i;
                if (hostSwz && v < 4u) c[i] = (dxgi == 49u && v != 0u) ? 1u : 0u;
            }
            struct SwizProbeCfg { bool on; uint32_t slot; uint32_t c[4]; };
            static const SwizProbeCfg s_probe = [] {
                SwizProbeCfg cfg{false, 0u, {0u, 1u, 2u, 3u}};
                const char* e = std::getenv("MCLA_SWIZ_PROBE");
                if (!e || !e[0]) return cfg;
                char* end = nullptr;
                const unsigned long slot = std::strtoul(e, &end, 10);
                if (!end || *end != ':') return cfg;
                const char* p = end + 1;
                for (uint32_t i = 0; i < 4u; ++i) {
                    const char ch = p[i];
                    if (ch < '0' || ch > '5') return SwizProbeCfg{false, 0u, {0u, 1u, 2u, 3u}};
                    cfg.c[i] = static_cast<uint32_t>(ch - '0');
                }
                cfg.on = true;
                cfg.slot = static_cast<uint32_t>(slot);
                return cfg;
            }();
            if (s_probe.on && entry.descriptorIndex == s_probe.slot) {
                for (uint32_t i = 0; i < 4u; ++i) c[i] = s_probe.c[i];
                static std::atomic<uint64_t> s_pn{0};
                const uint64_t pn = s_pn.fetch_add(1, std::memory_order_relaxed) + 1u;
                if (pn <= 8u || (pn % 5000u) == 0u)
                    MCLA_LOG_WARN("SWIZ-PROBE #{} slot={} fmt={} base={:08X} guestSwz={:03X} "
                                  "forced={},{},{},{}",
                                  pn, entry.descriptorIndex, dxgi,
                                  ((uint32_t(b[4]) << 24) | (uint32_t(b[5]) << 16) |
                                   (uint32_t(b[6]) << 8) | b[7]) & 0xFFFFF000u,
                                  swz, c[0], c[1], c[2], c[3]);
            }
            return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(c[0], c[1], c[2], c[3]);
        };

        {

            const uint32_t gb = ((uint32_t(entry.descriptorBytes[4]) << 24) | (uint32_t(entry.descriptorBytes[5]) << 16) |
                                 (uint32_t(entry.descriptorBytes[6]) << 8) | uint32_t(entry.descriptorBytes[7])) & 0xFFFFF000u;
            const uint32_t fetchFmt = entry.descriptorBytes[7] & 0x3Fu;
            const bool isBlockCompressed = (fetchFmt == 18u || fetchFmt == 19u || fetchFmt == 20u);
            const bool wantsDepth = fetchFmt == 22u || fetchFmt == 23u;
            uint32_t colourKey = gb;
            const char* selectionPriority = "none";
            const char* selectionSource = "none";
            const uint64_t resolveMaxAge = MaxResolveAgeFrames();
            const bool resolveAgePolicyEnabled = resolveMaxAge != ~uint64_t(0);
            static const bool s_strictDim = MclaEnvFlagOn("MCLA_RBIND_DIM_MATCH");
            static const bool s_strictVinylDim = MclaEnvFlagOn("MCLA_VINYL_STRICT_RESOLVE_DIM");
            const auto p4DimsMatch = [&](const ResolvedTex& rt) {
                if (rt.w == gtd.width && rt.h == gtd.height) return true;
                if (rt.w == 640u && rt.h == 720u && gtd.width == 1280u && gtd.height == 720u) return false;
                const bool vinylFetch = fetchFmt == 6u && gtd.width == gtd.height &&
                                        (gtd.width == 512u || gtd.width == 1024u);
                if (s_strictVinylDim && vinylFetch && rt.vinylBaseAtlas) {
                    static std::atomic<uint32_t> rejected{0};
                    if (rejected.fetch_add(1, std::memory_order_relaxed) < 12u) {
                        MCLA_LOG_ERROR("VINYL-RESOLVE-DIM rejected base={:08X} fetch={}x{} resolve={}x{}",
                                       gb, gtd.width, gtd.height, rt.w, rt.h);
                    }
                    return false;
                }
                return !s_strictDim;
            };
            static const bool s_resolvedPageEpoch = MclaEnvFlagOn("MCLA_RESOLVED_PAGE_EPOCH");
            const auto isGuestPageClean = [&](const ResolvedTex& rt) -> bool {
                if (!s_resolvedPageEpoch || !rt.hasGuestPageEpoch || !mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire)) return true;
                const uint32_t pg = gb >> 12;
                if (pg >= mcla::kernel::kGuestPageCount) return true;
                return mcla::kernel::g_guestPageEpoch[pg].load(std::memory_order_acquire) == rt.guestPageEpoch;
            };

            const uint32_t pref = wantsDepth ? 0u : ((fetchFmt == 2u || fetchFmt == 6u) ? 28u :
                                  (fetchFmt == 26u || fetchFmt == 29u || fetchFmt == 32u) ? 10u : 0u);
            const auto isColorDxgi = [](uint32_t f) {
                return f == 10u || f == 28u || f == 24u || f == 11u;
            };
            const auto colourCompatible = [&](uint32_t f) {
                if (pref == 0u || f == pref) return true;
                return isColorDxgi(pref) && isColorDxgi(f);
            };
            uint64_t resolvePendingOrder = 0;
            const auto acceptResolveOrder = [&](const ResolvedTex& rt) {
                if (ResolveOrderAccepts(rt.lastWriteOrder, drawOrder)) return true;
                if (rt.valid && rt.res &&
                    (resolvePendingOrder == 0 || rt.lastWriteOrder < resolvePendingOrder))
                    resolvePendingOrder = rt.lastWriteOrder;
                return false;
            };

            const auto preferSize = [&](uint32_t key, bool wantDepth) -> bool {
                auto pi = m_resolved.find(key);
                if (pi == m_resolved.end() || pi->second.isDepth != wantDepth) return false;
                auto ai = m_resolvedAlt.find(key);
                if (pi->second.w == gtd.width && pi->second.h == gtd.height) {
                    if (!ResolvedOrderFixEnabled() || drawOrder == 0 || ai == m_resolvedAlt.end())
                        return false;
                    if (pi->second.lastWriteOrder == 0 || !pi->second.valid || !pi->second.res)
                        return false;
                    const bool primaryFuture = pi->second.lastWriteOrder > drawOrder;
                    const auto altUsable = [&](const ResolvedTex& rt) {
                        if (!rt.valid || !rt.res || rt.isDepth != wantDepth) return false;
                        if (rt.w != gtd.width || rt.h != gtd.height) return false;
                        if (rt.fmt != pi->second.fmt || rt.srvFmt != pi->second.srvFmt) return false;
                        if (!isGuestPageClean(rt)) return false;
                        return wantDepth ||
                               m_presentedFrames - rt.lastPresent <= MaxResolveAgeFrames();
                    };
                    if (!primaryFuture) {
                        if (!isGuestPageClean(pi->second)) return false;
                        if (!wantDepth &&
                            m_presentedFrames - pi->second.lastPresent > MaxResolveAgeFrames())
                            return false;
                    }
                    ResolvedTex* best = nullptr;
                    for (ResolvedTex& alt : ai->second) {
                        if (!altUsable(alt)) continue;
                        if (!acceptResolveOrder(alt)) continue;
                        if (alt.lastWriteOrder == 0) continue;
                        if (best == nullptr || alt.lastWriteOrder > best->lastWriteOrder) best = &alt;
                    }
                    if (best == nullptr) return false;
                    if (!primaryFuture) {
                        if (best->lastWriteOrder <= pi->second.lastWriteOrder) return false;
                    } else {
                        acceptResolveOrder(pi->second);
                    }
                    std::swap(pi->second, *best);
                    AdvanceSrvTableEpoch();
                    return true;
                }
                if (ai == m_resolvedAlt.end()) return false;
                for (ResolvedTex& alt : ai->second) {
                    if (alt.valid && alt.res && alt.isDepth == wantDepth &&
                        alt.w == gtd.width && alt.h == gtd.height && acceptResolveOrder(alt)) {
                        std::swap(pi->second, alt);
                        AdvanceSrvTableEpoch();
                        return true;
                    }
                }
                return false;
            };
            bool colourMatched = false;
            const auto isFreshColour = [&](auto it) {
                return it != m_resolved.end() && it->second.valid && it->second.res && !it->second.isDepth &&
                       isGuestPageClean(it->second) &&
                       (m_presentedFrames - it->second.lastPresent <= MaxResolveAgeFrames()) &&
                       acceptResolveOrder(it->second);
            };
            if (!wantsDepth && !isBlockCompressed) {

                if (pref != 0u) {
                    const uint32_t pk = gb | (pref << 2);
                    const bool primaryAlt = preferSize(pk, false);
                    auto pm = m_resolved.find(pk);
                    const bool dimAgree = pm != m_resolved.end() &&
                        pm->second.w == gtd.width && pm->second.h == gtd.height;
                    if (isFreshColour(pm) && dimAgree) {
                        colourKey = pk;
                        colourMatched = true;
                        selectionPriority = "1";
                        selectionSource = primaryAlt ? "alt" : "primary";
                    }
                }

                if (!colourMatched && !NoLastColour()) {
                    auto lc = m_resolvedLastColour.find(gb);
                    if (lc != m_resolvedLastColour.end()) {
                        const bool lastColourAlt = preferSize(lc->second, false);
                        auto it = m_resolved.find(lc->second);
                        const bool fmtAgree = it != m_resolved.end() &&
                            colourCompatible(static_cast<uint32_t>(it->second.fmt));
                        const bool dimAgree = it != m_resolved.end() &&
                            it->second.w == gtd.width && it->second.h == gtd.height;
                        if (isFreshColour(it) && dimAgree && fmtAgree) {
                            colourKey = lc->second;
                            colourMatched = true;
                            selectionPriority = "2";
                            selectionSource = lastColourAlt ? "alt" : "last-colour";
                        }
                    }
                }

                if (!colourMatched && isColorDxgi(pref)) {
                    for (uint32_t cf : { 10u, 28u, 24u, 11u }) {
                        const uint32_t ck = gb | (cf << 2);
                        const bool fallbackAlt = preferSize(ck, false);
                        auto cit = m_resolved.find(ck);
                        if (isFreshColour(cit) && cit->second.w == gtd.width && cit->second.h == gtd.height) {
                            colourKey = ck;
                            colourMatched = true;
                            selectionPriority = "3";
                            selectionSource = fallbackAlt ? "alt" : "primary";
                            break;
                        }
                    }
                }

                static const bool s_noP4 = MclaEnvFlagOn("MCLA_NO_RBIND_P4");
                if (!colourMatched && !NoLastColour() && !s_noP4) {
                    auto lc = m_resolvedLastColour.find(gb);
                    if (lc != m_resolvedLastColour.end()) {
                        const bool p4LastAlt = preferSize(lc->second, false);
                        auto it = m_resolved.find(lc->second);
                        if (isFreshColour(it) && p4DimsMatch(it->second) &&
                            colourCompatible(static_cast<uint32_t>(it->second.fmt))) {
                            colourKey = lc->second;
                            colourMatched = true;
                            selectionPriority = "4";
                            selectionSource = p4LastAlt ? "alt" : "last-colour";
                        }
                    }
                    if (!colourMatched) {
                        for (uint32_t cf : { 10u, 28u, 24u, 11u }) {
                            const uint32_t ck = gb | (cf << 2);
                            const bool p4Alt = preferSize(ck, false);
                            auto cit = m_resolved.find(ck);
                            if (isFreshColour(cit) && p4DimsMatch(cit->second)) {
                                colourKey = ck;
                                colourMatched = true;
                                selectionPriority = "4";
                                selectionSource = p4Alt ? "alt" : "primary";
                                break;
                            }
                        }
                    }
                    if (colourMatched) {
                        static std::atomic<uint64_t> s_p4{0};
                        static std::set<uint64_t> s_p4Seen;
                        auto pit = m_resolved.find(colourKey);
                        const uint64_t pn = s_p4.fetch_add(1) + 1;
                        if (pit != m_resolved.end() && s_p4Seen.size() < 128 &&
                            s_p4Seen.insert((uint64_t(gb) << 20) ^ (uint64_t(pit->second.w) << 8) ^ fetchFmt).second)
                            MCLA_LOG_WARN("RBIND-P4 #{} base={:08X} fetchFmt={} fetch={}x{} -> resolve fmt={} {}x{} dimMismatch={} (off: MCLA_NO_RBIND_P4=1)",
                                          pn, gb, fetchFmt, gtd.width, gtd.height, uint32_t(pit->second.fmt), pit->second.w, pit->second.h,
                                          (pit->second.w != gtd.width || pit->second.h != gtd.height) ? 1 : 0);
                    }
                }
            }
            if (wantsDepth) {
                selectionPriority = "depth";
                if (std::strcmp(selectionSource, "none") == 0) selectionSource = "primary";
            }
            const bool finalAlt = preferSize(wantsDepth ? (gb | 1u) : colourKey, wantsDepth);
            if (finalAlt) selectionSource = "alt";
            auto rit = isBlockCompressed ? m_resolved.end() : m_resolved.find(wantsDepth ? (gb | 1u) : colourKey);
            if (!wantsDepth && !colourMatched)
                rit = m_resolved.end();
            ResolvedTex* observedResolved = rit != m_resolved.end() ? &rit->second : nullptr;
            uint32_t observedResolveKey = rit != m_resolved.end() ? rit->first : (wantsDepth ? (gb | 1u) : colourKey);
            const bool resolveOrderEligible = observedResolved == nullptr ||
                acceptResolveOrder(*observedResolved);
            if (!resolveOrderEligible) rit = m_resolved.end();
            if (rit != m_resolved.end() && !isGuestPageClean(rit->second))
                rit = m_resolved.end();
            if (rit != m_resolved.end() && !wantsDepth && m_presentedFrames - rit->second.lastPresent > MaxResolveAgeFrames())
                rit = m_resolved.end();
            {
                static std::set<uint64_t> s_seen;
                if (mcla::log::DebugProbes() && s_seen.size() < 300) {
                    const bool known = rit != m_resolved.end() || m_resolvedLastColour.count(gb) || m_resolved.count(gb);
                    const int hit = rit != m_resolved.end() && rit->second.valid && rit->second.res ? 1 : (rit != m_resolved.end() ? 2 : 0);
                    if (known && s_seen.insert((uint64_t(gb) << 16) | (fetchFmt << 4) | uint64_t(hit)).second)
                        MCLA_LOG_ERROR("TEMP-RBIND2 base={:08X} fetchFmt={} {}x{} hit={} key={:08X} hostFmt={} srvFmt={} {}x{} rt={}",
                                       gb, fetchFmt, gtd.width, gtd.height, hit, wantsDepth ? (gb | 1u) : colourKey,
                                       rit != m_resolved.end() ? uint32_t(rit->second.fmt) : 0u,
                                       rit != m_resolved.end() ? uint32_t(rit->second.srvFmt) : 0u,
                                       rit != m_resolved.end() ? rit->second.w : 0u, rit != m_resolved.end() ? rit->second.h : 0u,
                                       m_activeRt ? int(m_activeRt->base) : -1);
                }
            }
            const bool fmtOk = wantsDepth || pref == 0u ||
                (rit != m_resolved.end() && !rit->second.isDepth &&
                 colourCompatible(static_cast<uint32_t>(rit->second.fmt)));
            const bool dimOk = wantsDepth || colourMatched || rit == m_resolved.end() ||
                (rit->second.w == gtd.width && rit->second.h == gtd.height);
            const bool resolvedSelected = rit != m_resolved.end() && rit->second.valid && rit->second.res && fmtOk && dimOk;
            const uint32_t requestedResolveKey = wantsDepth ? (gb | 1u) : colourKey;
            const bool resolveCandidateKnown = observedResolved != nullptr || resolvePendingOrder != 0 ||
                m_resolvedLastColour.count(gb) || m_resolved.count(gb);
            static const bool s_texSelProbe = std::getenv("MCLA_TEX_SEL_PROBE") != nullptr;
            if (s_texSelProbe && gb == 0x1F148000u) {
                static std::atomic<uint32_t> s_texSel{0};
                const uint32_t sn = s_texSel.fetch_add(1) + 1;
                if (sn <= 200u || (sn % 64u) == 0u) {
                    const ResolvedTex* sel = (rit != m_resolved.end()) ? &rit->second : nullptr;
                    MCLA_LOG_WARN("TEX-SEL-1F148000 #{} prio={} src={} matched={} key={:08X} sel={} w={} h={} lw={} lp={} presented={}",
                                  sn, selectionPriority, selectionSource, colourMatched ? 1 : 0, colourKey,
                                  sel ? 1 : 0, sel ? sel->w : 0u, sel ? sel->h : 0u,
                                  sel ? sel->lastWriteOrder : 0ull, sel ? sel->lastPresent : 0ull,
                                  m_presentedFrames);
                }
            }
            if (outUsedResolvedRt && resolveCandidateKnown) *outUsedResolvedRt = true;
            if (resolveCandidateKnown) {
                if (outResolvedKeys) outResolvedKeys[e] = resolvedSelected ? rit->first : 0;
                if (outResolvedWriteOrders) outResolvedWriteOrders[e] = resolvedSelected ? rit->second.lastWriteOrder : 0;
                if (outResolvedContentGens) outResolvedContentGens[e] = resolvedSelected ? rit->second.contentGen : 0;
                if (outResolvedPendingOrders) outResolvedPendingOrders[e] = resolvePendingOrder;
                if (outResolvedFallbackFlags) outResolvedFallbackFlags[e] = resolvedSelected ? 0u : 1u;
            }
            const auto emitResolvedAudit = [&](bool selected, const char* stagedResult) {
                if (!p0_audit::Global().Enabled(p0_audit::kMaskResolved) || !resolveCandidateKnown) return;
                const auto lastColour = m_resolvedLastColour.find(gb);
                p0_audit::P0ResolvedSnapshot snapshot;
                snapshot.commandOrder = commandOrder;
                snapshot.drawOrder = drawOrder;
                snapshot.lastWriteOrder = observedResolved != nullptr ? observedResolved->lastWriteOrder : 0;
                snapshot.orderEligible = resolveOrderEligible;
                snapshot.slot = idx;
                snapshot.candidateKey = requestedResolveKey;
                snapshot.winnerKey = observedResolveKey;
                snapshot.priority = selectionPriority;
                snapshot.source = selectionSource;
                snapshot.selected = selected;
                snapshot.candidateKnown = true;
                snapshot.metadataKnown = observedResolved != nullptr;
                snapshot.agePolicyEnabled = resolveAgePolicyEnabled;
                snapshot.ageLimitFrames = resolveMaxAge;
                snapshot.frameUnderflow = observedResolved != nullptr && m_presentedFrames < observedResolved->lastPresent;
                snapshot.ageFrames = observedResolved != nullptr && !snapshot.frameUnderflow
                    ? m_presentedFrames - observedResolved->lastPresent : 0;
                snapshot.formatCompatible = observedResolved != nullptr &&
                    (wantsDepth ? observedResolved->isDepth
                                : (pref == 0u || (!observedResolved->isDepth &&
                                   colourCompatible(static_cast<uint32_t>(observedResolved->fmt)))));
                snapshot.formatExact = observedResolved != nullptr &&
                    (wantsDepth ? observedResolved->isDepth
                                : (pref == 0u || observedResolved->fmt == static_cast<DXGI_FORMAT>(pref)));
                snapshot.winnerIsLastColour = wantsDepth ||
                    (lastColour != m_resolvedLastColour.end() && lastColour->second == observedResolveKey);
                snapshot.depthFetch = wantsDepth;
                snapshot.fetchWidth = gtd.width;
                snapshot.fetchHeight = gtd.height;
                snapshot.resolvedWidth = observedResolved != nullptr ? observedResolved->w : 0;
                snapshot.resolvedHeight = observedResolved != nullptr ? observedResolved->h : 0;
                snapshot.fetchFormat = fetchFmt;
                snapshot.resolvedFormat = observedResolved != nullptr ? static_cast<uint32_t>(observedResolved->fmt) : 0;
                snapshot.stagedResult = stagedResult;
                p0_audit::Global().Emit(p0_audit::kMaskResolved, "RESOLVED", p0_audit::ClassifyResolved(snapshot), {
                    {"commandOrder", std::to_string(commandOrder)}, {"drawOrder", std::to_string(drawOrder)},
                    {"lastWriteOrder", std::to_string(snapshot.lastWriteOrder)},
                    {"orderEligible", std::to_string(resolveOrderEligible ? 1 : 0)},
                    {"slot", std::to_string(idx)},
                    {"candidateKey", p0_audit::Hex(requestedResolveKey, 8)},
                    {"winnerKey", p0_audit::Hex(snapshot.winnerKey, 8)},
                    {"priority", selectionPriority}, {"source", selectionSource},
                    {"selected", std::to_string(selected ? 1 : 0)}, {"metadataKnown", std::to_string(snapshot.metadataKnown ? 1 : 0)},
                    {"agePolicy", std::to_string(resolveAgePolicyEnabled ? 1 : 0)}, {"ageLimit", std::to_string(snapshot.ageLimitFrames)},
                    {"ageFrames", std::to_string(snapshot.ageFrames)}, {"frameUnderflow", std::to_string(snapshot.frameUnderflow ? 1 : 0)},
                    {"formatExact", std::to_string(snapshot.formatExact ? 1 : 0)}, {"formatCompatible", std::to_string(snapshot.formatCompatible ? 1 : 0)},
                    {"winnerIsLastColour", std::to_string(snapshot.winnerIsLastColour ? 1 : 0)}, {"depthFetch", std::to_string(snapshot.depthFetch ? 1 : 0)},
                    {"fetch", std::to_string(gtd.width) + "x" + std::to_string(gtd.height)},
                    {"resolved", std::to_string(snapshot.resolvedWidth) + "x" + std::to_string(snapshot.resolvedHeight)},
                    {"fetchFmt", std::to_string(fetchFmt)},
                    {"resolvedFmt", std::to_string(snapshot.resolvedFormat)}, {"staged", stagedResult},
                });
            };
            if (resolvedSelected) {
                D3D12_SHADER_RESOURCE_VIEW_DESC rsd = {};
                rsd.Format = rit->second.srvFmt != DXGI_FORMAT_UNKNOWN ? rit->second.srvFmt : rit->second.fmt;
                rsd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                rsd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                {

                    static const bool s_off = MclaEnvFlagOn("MCLA_NO_RESOLVED_SWZ");
                    const uint8_t* b = entry.descriptorBytes;
                    const uint32_t d3 = (uint32_t(b[12]) << 24) | (uint32_t(b[13]) << 16) | (uint32_t(b[14]) << 8) | b[15];
                    const uint32_t swz = (d3 >> 1) & 0xFFFu;

                    static const bool s_noRrrr = MclaEnvFlagOn("MCLA_NO_DEPTH_RRRR");
                    const bool k8Scalar = (fetchFmt == 2u) || (wantsDepth && !s_noRrrr);
                    const bool guestSwap = !wantsDepth && rit->second.destSwap;
                    const uint32_t k8Src = guestSwap ? 2u : 0u;
                    uint32_t c[4]; bool forced = false;
                    for (uint32_t i = 0; i < 4; ++i) {
                        const uint32_t v = (swz >> (3 * i)) & 7u;
                        const uint32_t colourComponent = guestSwap && (v == 0u || v == 2u) ? (v ^ 2u) : v;
                        const uint32_t s = v >= 4u ? (v & 5u)
                                          : (k8Scalar ? k8Src : (wantsDepth ? i : colourComponent));
                        c[i] = s;
                        forced |= (v >= 4u) || k8Scalar || s != i;
                    }
                    if (!s_off && forced) rsd.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(c[0], c[1], c[2], c[3]);

                    static const int s_dc = [] { const char* e = std::getenv("MCLA_DEPTH_SRV_CONST"); return (e && (e[0] == '0' || e[0] == '1')) ? e[0] - '0' : -1; }();
                    static const uint32_t s_dcBase = [] { const char* e = std::getenv("MCLA_DEPTH_SRV_CONST"); const char* p = e ? std::strchr(e, ',') : nullptr; return p ? static_cast<uint32_t>(std::strtoul(p + 1, nullptr, 16)) & 0x1FFFFFFFu : 0u; }();
                    if (s_dc >= 0 && (wantsDepth || s_dcBase != 0u) && (s_dcBase == 0u || (gb & 0x1FFFFFFFu) == s_dcBase)) {
                        const UINT k = s_dc ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
                        rsd.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(k, k, k, k);
                        static std::atomic<uint32_t> s_dcn{0};
                        if (s_dcn.fetch_add(1) < 8) MCLA_LOG_WARN("SHADOW-CONST base={:08X} fetchFmt={} value={} swz={:03X}", gb, fetchFmt, s_dc, swz);
                    }
                }
                ResolvedTex* srvTex = &rit->second;
                if (outUsedResolvedRt) *outUsedResolvedRt = true;
                ResMipChain* mipChain = nullptr;
                rsd.Texture2D.MipLevels = 1;
                if (gtd.mipMaxLevel > 0 && !wantsDepth && !ResolvedMipsDisabled()) {
                    const uint8_t* mb = entry.descriptorBytes;
                    const uint32_t md5 = (uint32_t(mb[20]) << 24) | (uint32_t(mb[21]) << 16) | (uint32_t(mb[22]) << 8) | mb[23];
                    mipChain = ResolvedMipsFind(gb, rit->second, (md5 >> 12) << 12, gtd.mipMaxLevel,
                                                allowMipgen ? uploadCl : nullptr, drawOrder, resolvePendingOrder);
                    if (!mipChain && uploadCl && uploadCl == m_commandList.Get() && !m_mainListOpen) {
                        for (uint32_t s = 0; s < kShaderTextureSlotCount; ++s) outStagedSlots[s] = 0;
                        outTableHash = 0;
                        if (outFallbackSrvs) outFallbackSrvs->clear();
                        if (outUsedResolvedRt) *outUsedResolvedRt = false;
                        if (outF9T13) *outF9T13 = F9T13Bind{};
                        return 0;
                    }
                    if (outResolvedPendingOrders) outResolvedPendingOrders[e] = resolvePendingOrder;
                    if (mipChain) {
                        srvTex = &mipChain->tex; rsd.Texture2D.MipLevels = mipChain->levels;
                        if (outResolvedChainKeys) outResolvedChainKeys[e] = gb;
                        if (outResolvedChainOrders) outResolvedChainOrders[e] = mipChain->tex.lastWriteOrder;
                    }
                }
                const uint32_t stagingSlot = GetOrCreateResolvedStagingSrv(*srvTex, rsd);
                if (stagingSlot != UINT32_MAX) {
                    stagedSlots[idx] = stagingSlot;
                } else {
                    fallbackSrvs.push_back({ idx, srvTex->res.Get(), rsd });
                }
                if (ResolvedOrderFixEnabled()) srvTex->boundSinceFlush = true;
                if (outF9T13 && outF9T13->present && e == outF9T13->entryIndex && idx == 13u) {
                    outF9T13->resolved = true;
                    outF9T13->mipChain = mipChain != nullptr;
                    outF9T13->resolveKey = rit->first;
                    outF9T13->writeOrder = srvTex->lastWriteOrder;
                    outF9T13->logicalW = srvTex->w;
                    outF9T13->logicalH = srvTex->h;
                    outF9T13->stagedSlot = stagingSlot;
                    outF9T13->usedFallback = stagingSlot == UINT32_MAX;
                    outF9T13->res = srvTex->res;
                    outF9T13->srv = rsd;
                    outF9T13->stateBefore = srvTex->state;
                    outF9T13->isDepth = srvTex->isDepth;
                }
                if (mipChain) selectionSource = "mip";
                if (ReflCensusEnabled() && g_f9State.load(std::memory_order_relaxed) == 2 &&
                    m_mainListOpen && uploadCl == m_commandList.Get()) {
                    ReflCensusCapture(gb, rit->first, *srvTex, rsd, idx, stagingSlot, drawOrder,
                                      commandOrder, selectionPriority, selectionSource, mipChain != nullptr,
                                      psProgramHash, uploadCl);
                    if (ReflShadowEnabled())
                        ReflCensusCaptureShadow(gb, rit->first, *srvTex, rsd, idx, stagingSlot, drawOrder,
                                                commandOrder, selectionPriority, selectionSource,
                                                mipChain != nullptr, psProgramHash, uploadCl);
                }
                emitResolvedAudit(true, stagingSlot != UINT32_MAX ? "staged" : "fallback-srv");
                ++bound;
                if (capturePixProbe && !wantsDepth && rit->second.w >= 640u && rit->second.h >= 360u) {
                    s_pixprobeCurSamplesSceneColor = true;
                }
                static std::atomic<uint64_t> s_rb{0};
                const uint64_t rn = s_rb.fetch_add(1) + 1;
                if (rn <= 16 || (rn % 5000) == 0)
                    MCLA_LOG_WARN("TEMP-RESOLVED-BIND #{} base={:08X} idx={} {}x{} fmt={} resolvesSoFar={}", rn, gb, idx,
                                  rit->second.w, rit->second.h, static_cast<uint32_t>(rit->second.fmt), rit->second.resolves);
                if (gtd.mipMaxLevel > 0) {
                    static std::atomic<uint64_t> s_rma{0};
                    const uint64_t an = s_rma.fetch_add(1) + 1;
                    if (an <= 8 || (an % 5000) == 0)
                        MCLA_LOG_WARN("RESOLVED-MIPS-ASSEMBLED #{} base={:08X} {}x{} mipMax={} packed={} assembled={} levels={} filled={:X}/{:X} (off: MCLA_NO_RESOLVED_MIPS=1)",
                                      an, gb, rit->second.w, rit->second.h, gtd.mipMaxLevel, gtd.packedMips ? 1 : 0, mipChain ? 1 : 0,
                                      mipChain ? mipChain->levels : 0u, mipChain ? mipChain->filledMask : 0u, mipChain ? mipChain->fullMask : 0u);
                }
                {
                    static std::set<uint64_t> s_seen;
                    if (s_seen.size() < 256) {
                        const uint8_t* db = entry.descriptorBytes;
                        int32_t fa = static_cast<int32_t>(((uint32_t(db[12]) << 24 | uint32_t(db[13]) << 16 | uint32_t(db[14]) << 8 | db[15]) >> 13) & 0x3Fu);
                        if (fa >= 32) fa -= 64;
                        if (s_seen.insert((uint64_t(gb) << 16) | (uint16_t(rit->second.expBias) << 8) | uint8_t(fa)).second)
                            MCLA_LOG_WARN("EXPADJ-CENSUS base={:08X} resolveBias={} fetchAdjust={} net={}", gb, rit->second.expBias, fa, rit->second.expBias + fa);
                    }
                }
                continue;
            }
            emitResolvedAudit(false, "rejected");
        }
        const bool is3D = gtd.dimension == native::GuestTextureDimension::ThreeD;
        if (gtd.expAdjust != 0) {
            static std::atomic<uint64_t> s_ea{0};
            const uint64_t en = s_ea.fetch_add(1, std::memory_order_relaxed) + 1;
            if (en <= 16 || (en % 20000) == 0)
                MCLA_LOG_WARN("EXPADJ-CPU #{} xenosFmt={} {}x{} expAdjust={} (not applied)", en, static_cast<uint32_t>(gtd.xenosFormat),
                              gtd.width, gtd.height, gtd.expAdjust);
        }
        {

            static std::atomic<uint64_t> s_dimN[4]{};
            static std::atomic<uint64_t> s_dimTot{0};
            const uint32_t di2 = static_cast<uint32_t>(gtd.dimension) & 3u;
            const uint64_t dn2 = s_dimN[di2].fetch_add(1, std::memory_order_relaxed) + 1;
            const uint64_t tot = s_dimTot.fetch_add(1, std::memory_order_relaxed) + 1;
            if (gtd.dimension != native::GuestTextureDimension::TwoDOrStacked && (dn2 <= 4 || (dn2 % 20000) == 0))
                MCLA_LOG_WARN("TEXDIM-CENSUS dim={} (0=1D 2=3D 3=Cube) #{} {}x{}x{} xenosFmt={} -> bound as Texture2D", di2, dn2, gtd.width, gtd.height, gtd.depthOrArraySize, static_cast<uint32_t>(gtd.xenosFormat));
            if (tot == 1 || (tot % 50000) == 0)
                MCLA_LOG_WARN("TEXDIM-TOTAL n={} dim0(1D)={} dim1(2D)={} dim2(3D)={} dim3(Cube)={}", tot,
                              s_dimN[0].load(), s_dimN[1].load(), s_dimN[2].load(), s_dimN[3].load());
        }
        const bool isDepthStencil = gtd.dimension == native::GuestTextureDimension::TwoDOrStacked &&
                                    gtd.stacked && gtd.depth > 1;
        native::TextureImportPlan plan = native::PlanTextureImport(
            gtd.xenosFormat, gtd.width, gtd.height, gtd.depthOrArraySize, gtd.mipMaxLevel,
            gtd.endianness, gtd.tiled, gtd.packedMips, is3D, isDepthStencil);
        if (!plan.ok) {
            const uint64_t n = ++g_textureImportRefusals[static_cast<uint32_t>(plan.refusal)];
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: t{} import refused #{}: {} (xenosFmt={} {} "
                               "{}x{}) -- NULL SRV at slot {}",
                               idx, n, native::TextureRefusalName(plan.refusal), plan.xenosFormat,
                               plan.formatName, gtd.width, gtd.height, slot);
            }
            writeNullSrv();
            continue;
        }

        NoteTexFmtBind(plan.xenosFormat, signedView, gammaView);
        uint32_t mipCount = (entry.mipCount != 0) ? entry.mipCount : plan.mipCount;
        if (mipCount > 1 && entry.contentId == 0) mipCount = 1;

        const auto bindResident = [&](uint32_t handle, uint32_t dxgiFormat) {
            ResidentTexture* const rtPtr = m_texturePoolByHandle[handle - 1];
            ID3D12Resource* const res = rtPtr->texture.Get();
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Format = static_cast<DXGI_FORMAT>(dxgiFormat);

            if (res && rtPtr->resourceFormat != DXGI_FORMAT_R24G8_TYPELESS)
                srvDesc.Format = rtPtr->resourceFormat;
            srvDesc.Format = viewFormat(static_cast<uint32_t>(srvDesc.Format));
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Shader4ComponentMapping = guestMapping(static_cast<uint32_t>(srvDesc.Format));
            srvDesc.Texture2D.MipLevels = res ? rtPtr->mipLevels : 1u;
            static const bool s_mipMinFix = !MclaEnvFlagOn("MCLA_NO_MIP_MINLEVEL_FIX");
            if (s_mipMinFix && gtd.mipMinLevel > 0u) {
                srvDesc.Texture2D.ResourceMinLODClamp = static_cast<float>(gtd.mipMinLevel);
            }
            const uint32_t stagingSlot = GetOrCreateResidentStagingSrv(rtPtr, srvDesc);
            if (stagingSlot != UINT32_MAX) {
                stagedSlots[idx] = stagingSlot;
            } else {
                fallbackSrvs.push_back({ idx, res, srvDesc });
            }
            ++bound;
        };
        static const bool s_noFrameMemo = MclaEnvFlagOn("MCLA_TEMP_NO_FRAMEMEMO");
        if (const FrameTextureMemo* memo = s_noFrameMemo ? nullptr : FindFrameTexture(entry.descriptorBytes, entry.contentId, mipCount, entry.mipPayloads[0] != nullptr)) {
            if (memo->handle != 0 && memo->handle <= m_texturePoolByHandle.size() &&
                m_texturePoolByHandle[memo->handle - 1] != nullptr &&
                m_texturePoolByHandle[memo->handle - 1]->texture) {

                const bool genOk = memo->gen == m_texturePoolByHandle[memo->handle - 1]->gen;
                const ResidentTexture& memoRt = *m_texturePoolByHandle[memo->handle - 1];
                const bool modDims = memo->modW != 0 && memoRt.width == memo->modW && memoRt.height == memo->modH;
                const bool dimsFmtOk = ((memoRt.width == gtd.width && memoRt.height == gtd.height) || modDims) &&
                                       memoRt.xenosFormat == static_cast<uint32_t>(gtd.xenosFormat);
                static const bool s_noFrameMemoInvalidateFix = MclaEnvFlagOn("MCLA_NO_FRAMEMEMO_INVALIDATE_FIX");
                const bool validMemo = genOk && (s_noFrameMemoInvalidateFix ? true : dimsFmtOk);
                {
                    static std::atomic<uint64_t> s_hit{0}, s_mism{0};
                    const uint64_t h = s_hit.fetch_add(1, std::memory_order_relaxed) + 1;
                    const uint64_t m = validMemo ? 0 : s_mism.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (h <= 32 || (h % 100000) == 0 || (m && (m <= 32 || (m % 100000) == 0)))
                        MCLA_LOG_WARN("TEMP-MEMO-IDENT hit={} validMemo={} genOk={} dimsFmtOk={} handle={} memoGen={} slotGen={} want={}x{} fmt={} have={}x{} fmt={}",
                                      h, validMemo ? 1 : 0, genOk ? 1 : 0, dimsFmtOk ? 1 : 0, memo->handle, memo->gen,
                                      m_texturePoolByHandle[memo->handle - 1]->gen, gtd.width, gtd.height,
                                      static_cast<uint32_t>(gtd.xenosFormat),
                                      m_texturePoolByHandle[memo->handle - 1]->width,
                                      m_texturePoolByHandle[memo->handle - 1]->height,
                                      m_texturePoolByHandle[memo->handle - 1]->xenosFormat);
                }

                if (!validMemo) {

                } else {
                    bindResident(memo->handle, memo->dxgiFormat);
                    continue;
                }
            }
        }

        const uint8_t* payload = entry.mipPayloads[0];
        uint32_t payloadBytes = entry.mipBytes[0];

        {
            static const uint32_t s_dumpTexBase = [] {
                const char* e = std::getenv("MCLA_DUMP_TEX_BASE");
                return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
            }();
            static bool s_dumpedTex = false;
            static const int s_dumpTexSlot = [] {
                const char* e = std::getenv("MCLA_DUMP_TEX_SLOT");
                return e && *e ? std::atoi(e) : -1;
            }();
            if (payload != nullptr && payloadBytes > 0 &&
                ((s_dumpTexBase != 0 && !s_dumpedTex &&
                  (gtd.baseAddress & 0xFFFFF000u) == (s_dumpTexBase & 0xFFFFF000u)) ||
                 (s_dumpTexSlot >= 0 && static_cast<int>(idx) == s_dumpTexSlot && !s_dumpedTex))) {
                std::error_code ec; std::filesystem::create_directories("texdump", ec);
                char fn[128];
                std::snprintf(fn, sizeof fn, "texdump/%08X.bin", s_dumpTexBase);
                if (std::FILE* f = std::fopen(fn, "wb")) {
                    const uint32_t hdr[3] = { gtd.width, gtd.height, gtd.xenosFormat };
                    std::fwrite(hdr, 1, sizeof hdr, f);
                    std::fwrite(payload, 1, payloadBytes, f);
                    std::fclose(f);
                    s_dumpedTex = true;
                    MCLA_LOG_WARN("DUMP-TEX base={:08X} fmt={} {}x{} bytes={}",
                                  gtd.baseAddress, gtd.xenosFormat, gtd.width,
                                  gtd.height, payloadBytes);
                }
            }
        }

        if (payload != nullptr &&
            (payload < reinterpret_cast<const uint8_t*>(0x100000u) || payloadBytes > 67108864u)) {
            const uint64_t n = ++g_textureBindRefusals;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: t{} refused #{}: wild payload ptr={} bytes={} -- NULL SRV at slot {}",
                               idx, n, static_cast<const void*>(payload), payloadBytes, slot);
            }
            writeNullSrv();
            continue;
        }

        const uint8_t* rawPayload = entry.mipPayloads[0];
        uint32_t rawPayloadBytes = entry.mipBytes[0];
        if (payload == nullptr || payloadBytes == 0) {
            const uint64_t n = ++g_textureBindRefusals;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: t{} refused #{}: no untiled payload from the "
                               "producer ({}x{}) -- NULL SRV at slot {}",
                               idx, n, gtd.width, gtd.height, slot);
            }
            writeNullSrv();
            continue;
        }

        const bool useContentId = entry.contentId != 0;
        bool cacheHit = false;
        static std::unordered_set<uint64_t> s_refusedIds;
        if (useContentId && !s_refusedIds.empty() && s_refusedIds.count(entry.contentId)) {
            writeNullSrv();
            continue;
        }
        const auto fillIdKey = [&](TextureCacheKey& k) {
            k = {};
            k.contentHash = entry.contentId;
            k.guestAddress = gtd.baseAddress;
            k.payloadBytes = rawPayloadBytes;
            k.xenosFormat = plan.xenosFormat;
            k.importDxgiFormat = plan.importDxgiFormat ? plan.importDxgiFormat : plan.nativeDxgiFormat;
            k.width = gtd.width;
            k.height = gtd.height;
            k.depthOrArraySize = 1;
            k.mipCount = mipCount;
            k.hostFlags = 0x40000000u;
            k.dataVersion = 0;
        };
        if (useContentId) {
            TextureCacheKey idKey;
            fillIdKey(idKey);
            TextureCacheEntry idHit = {};
            if (m_textureCache.Find(idKey, idHit) && idHit.residency != TextureResidency::Absent &&
                idHit.handle != 0 && idHit.handle <= m_texturePoolByHandle.size() &&
                m_texturePoolByHandle[idHit.handle - 1] != nullptr &&
                m_texturePoolByHandle[idHit.handle - 1]->texture) {
                cacheHit = true;
                bindResident(idHit.handle, idKey.importDxgiFormat);
                RecordFrameTexture(entry.descriptorBytes, idHit.handle, idKey.importDxgiFormat,
                                   m_texturePoolByHandle[idHit.handle - 1]->gen, entry.contentId, mipCount);
                continue;
            }
        }
        static const bool s_modEarly = !MclaEnvFlagOn("MCLA_NO_MOD_EARLY");
        if (useContentId && s_modEarly) {
            if (const auto earlyOv = renderer::ModTextureManager::Instance().FindOverride(entry.contentId, gtd.baseAddress)) {
                TextureCacheKey ek = {};
                ek.contentHash = entry.contentId;
                ek.guestAddress = gtd.baseAddress;
                ek.payloadBytes = static_cast<uint32_t>(earlyOv->rgba.size());
                ek.xenosFormat = plan.xenosFormat;
                ek.importDxgiFormat = static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
                ek.width = earlyOv->width;
                ek.height = earlyOv->height;
                ek.depthOrArraySize = 1;
                ek.mipCount = 1u;
                ek.hostFlags = 1u;
                ek.dataVersion = 0;
                TextureCacheEntry eh = {};
                if (m_textureCache.Find(ek, eh) && eh.residency != TextureResidency::Absent &&
                    eh.handle != 0 && eh.handle <= m_texturePoolByHandle.size() &&
                    m_texturePoolByHandle[eh.handle - 1] != nullptr &&
                    m_texturePoolByHandle[eh.handle - 1]->texture) {
                    bindResident(eh.handle, ek.importDxgiFormat);
                    RecordFrameTexture(entry.descriptorBytes, eh.handle, ek.importDxgiFormat,
                                       m_texturePoolByHandle[eh.handle - 1]->gen, entry.contentId, 1u,
                                       earlyOv->width, earlyOv->height);
                    continue;
                }
            }
        }
        static const bool s_texBindDiag = MclaEnvFlagOn("MCLA_TEXBIND_DIAG");
        if (s_texBindDiag) {
            static std::atomic<uint64_t> s_tbd{0};
            const uint64_t q = ++s_tbd;
            if (q <= 500 || (q % 100) == 0) {
                uint64_t d0 = 0, d1 = 0, d2 = 0;
                std::memcpy(&d0, entry.descriptorBytes, 8);
                std::memcpy(&d1, entry.descriptorBytes + 8, 8);
                std::memcpy(&d2, entry.descriptorBytes + 16, 8);
                uint64_t ph = 1469598103934665603ull;
                if (entry.mipPayloads[0]) {
                    const size_t hn = std::min<size_t>(256u, entry.mipBytes[0]);
                    for (size_t i = 0; i < hn; ++i) {
                        ph ^= entry.mipPayloads[0][i];
                        ph *= 1099511628211ull;
                    }
                }
                MCLA_LOG_INFO("TEXBIND-DIAG #{} cid={} use={} hit={} base={:08X} {}x{} fmt={} mips={} ph={:016X} d={:016X}{:016X}{:016X}",
                              q, entry.contentId, useContentId ? 1 : 0, cacheHit ? 1 : 0,
                              gtd.baseAddress, gtd.width, gtd.height, gtd.xenosFormat, mipCount,
                              ph, d0, d1, d2);
            }
        }
        const int64_t dcE0 = DcNowNs();
        struct DcEx { int64_t t; ~DcEx() { if (TempPerfStagesEnabled()) g_dcExpandNs += DcNowNs() - t; } } dcEx{dcE0};
        if (plan.mode == native::TextureUploadMode::CpuExpand) {
            (entry.expPayloads[0] ? g_prepExpandUsed : g_renderExpand).fetch_add(1, std::memory_order_relaxed);
            const uint64_t pu = g_prepExpandUsed.load(std::memory_order_relaxed);
            const uint64_t re = g_renderExpand.load(std::memory_order_relaxed);
            if (((pu + re) % 2000u) == 0u)
                MCLA_LOG_ERROR("TEX-EXPAND-SITE prep={} render={} (off: MCLA_NO_PREP_EXPAND=1)", pu, re);
        }
        if (plan.mode == native::TextureUploadMode::CpuExpand && entry.expPayloads[0]) {
            payload = entry.expPayloads[0];
            payloadBytes = entry.expBytes[0];
        } else if (plan.mode == native::TextureUploadMode::CpuExpand) {
            native::TextureRefusal expandRefusal = native::TextureRefusal::None;
            if (!native::ExpandTextureToImportBytes(plan, payload, payloadBytes, m_importScratch,
                                                    &expandRefusal)) {
                const uint64_t n = ++g_textureImportRefusals[static_cast<uint32_t>(expandRefusal)];
                if (ShouldLogRefusal(n)) {
                    MCLA_LOG_ERROR("D3D12Backend: t{} expand refused #{}: {} ({}B) -- NULL SRV at "
                                   "slot {}",
                                   idx, n, native::TextureRefusalName(expandRefusal), payloadBytes,
                                   slot);
                }
                writeNullSrv();
                continue;
            }
            payload = m_importScratch.data();
            payloadBytes = static_cast<uint32_t>(m_importScratch.size());
        }

            if (payload != nullptr && payloadBytes > 0) {
                static int s_enableHaloFix = -1;
                if (s_enableHaloFix < 0) {
                    const char* halo = std::getenv("MCLA_HALO_FIX");
                    s_enableHaloFix = (halo && halo[0] == '1') ? 1 : 0;
                }
                uint32_t haloFixed = 0;
                uint8_t minA = 255, maxA = 0;
                uint32_t whiteTransp = 0;

                const bool doHaloScan = s_enableHaloFix == 1 && plan.mode != native::TextureUploadMode::DirectBlockCopy;
                for (uint32_t k = 0; doHaloScan && k + 3 < payloadBytes; k += 4) {
                    if (payload[k+3] < minA) minA = payload[k+3];
                    if (payload[k+3] > maxA) maxA = payload[k+3];
                    if (payload[k] == 255 && payload[k+1] == 255 &&
                        payload[k+2] == 255 && payload[k+3] == 0) {
                        ++whiteTransp;
                        if (s_enableHaloFix == 1) {
                            const_cast<uint8_t*>(payload)[k] = 0;
                            const_cast<uint8_t*>(payload)[k+1] = 0;
                            const_cast<uint8_t*>(payload)[k+2] = 0;
                            ++haloFixed;
                        }
                    }
                }

                static std::atomic<uint32_t> s_haloDiagRows{0};
                const uint32_t hdN =
                    s_haloDiagRows.fetch_add(1, std::memory_order_relaxed) + 1u;
                if (hdN <= kRefuseLogFirst || (hdN % kRefuseLogEvery) == 0u) {
                    MCLA_LOG_WARN("HALO-DIAG guest={:08X} {}x{} bytes={} minA={} maxA={} whiteTransp={} fixed={}",
                                  gtd.baseAddress, gtd.width, gtd.height, payloadBytes, minA, maxA, whiteTransp, haloFixed);
                }
                if (haloFixed > 0) {
                    static std::atomic<uint32_t> s_haloFixRows{0};
                    const uint32_t hfN =
                        s_haloFixRows.fetch_add(1, std::memory_order_relaxed) + 1u;
                    if (hfN <= kRefuseLogFirst || (hfN % kRefuseLogEvery) == 0u) {
                        MCLA_LOG_WARN("HALO-FIX #{} fixed {} white-transparent pixels", hfN, haloFixed);
                    }
                }
            }

        const int64_t dcH0 = (!useContentId && TempPerfStagesEnabled()) ? DcNowNs() : 0;
        const uint64_t contentHash = useContentId ? entry.contentId : HashTextureContent(payload, payloadBytes);
        if (!useContentId && TempPerfStagesEnabled()) { g_dcHashNs += DcNowNs() - dcH0; g_dcHashBytes += payloadBytes; }
        const auto modOv = renderer::ModTextureManager::Instance().FindOverride(contentHash, gtd.baseAddress);
        if (modOv) {
            static std::unordered_set<uint64_t> s_modReplacedLogged;
            if (s_modReplacedLogged.insert(contentHash).second) {
                MCLA_LOG_INFO("MOD-TEX: replaced hash={:016X} ({}x{})", contentHash, modOv->width, modOv->height);
            }
        } else {
            renderer::ModTextureManager::Instance().MaybeDumpTexture(
                contentHash, gtd.baseAddress, gtd.width, gtd.height,
                payload, payloadBytes,
                plan.importDxgiFormat ? plan.importDxgiFormat : plan.nativeDxgiFormat);
        }
        TextureCacheKey key = {};
        key.contentHash = contentHash;
        key.guestAddress = gtd.baseAddress;
        key.payloadBytes = modOv ? static_cast<uint32_t>(modOv->rgba.size()) : payloadBytes;
        key.xenosFormat = plan.xenosFormat;
        key.importDxgiFormat = modOv ? static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM)
                                     : (plan.importDxgiFormat ? plan.importDxgiFormat : plan.nativeDxgiFormat);
        key.width = modOv ? modOv->width : gtd.width;
        key.height = modOv ? modOv->height : gtd.height;
        key.depthOrArraySize = 1;
        key.mipCount = modOv ? 1u : mipCount;
        key.hostFlags = modOv ? 1u : 0u;
        key.dataVersion = 0;
        if (useContentId && !modOv) fillIdKey(key);

        TextureCacheEntry hit = {};
        if (m_textureCache.Find(key, hit) && hit.residency != TextureResidency::Absent &&
            hit.handle != 0 && hit.handle <= m_texturePoolByHandle.size() &&
            m_texturePoolByHandle[hit.handle - 1] != nullptr &&
            m_texturePoolByHandle[hit.handle - 1]->texture) {
            bindResident(hit.handle, key.importDxgiFormat);
            RecordFrameTexture(entry.descriptorBytes, hit.handle, key.importDxgiFormat,
                               m_texturePoolByHandle[hit.handle - 1]->gen, entry.contentId, key.mipCount,
                               modOv ? modOv->width : 0u, modOv ? modOv->height : 0u);
            continue;
        }

        native::TextureImportPlan modPlan = {};
        TextureImportDesc imp = {};
        if (modOv) {
            modPlan.ok = true;
            modPlan.mode = native::TextureUploadMode::ScalarCopy;
            modPlan.nativeDxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            modPlan.importDxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            modPlan.blockWidth = 1;
            modPlan.blockHeight = 1;
            modPlan.texelBytes = 4;
            modPlan.blockBytes = 4;
            modPlan.blocksX = modOv->width;
            modPlan.blocksY = modOv->height;
            modPlan.formatName = "mod-rgba8";
            modPlan.linearByteSize = static_cast<uint32_t>(modOv->rgba.size());
            imp.plan = &modPlan;
            imp.mipPayloads[0] = modOv->rgba.data();
            imp.mipBytes[0] = modPlan.linearByteSize;
            imp.mipCount = 1;
            imp.width = modOv->width;
            imp.height = modOv->height;
        } else {
            imp.plan = &plan;
            if (plan.mode == native::TextureUploadMode::CpuExpand) {
                imp.mipPayloads[0] = payload;
                imp.mipBytes[0] = payloadBytes;
                imp.payloadAlreadyExpanded = true;
            } else {
                imp.mipPayloads[0] = rawPayload;
                imp.mipBytes[0] = rawPayloadBytes;
            }
            imp.mipCount = mipCount;
            for (uint32_t i = 1; i < mipCount; ++i) {
                imp.mipPayloads[i] = entry.mipPayloads[i];
                imp.mipBytes[i] = entry.mipBytes[i];
                imp.expMipPayloads[i] = entry.expPayloads[i];
                imp.expMipBytes[i] = entry.expBytes[i];
            }
            imp.width = gtd.width;
            imp.height = gtd.height;
        }
        imp.srvSlot = slot;

        Microsoft::WRL::ComPtr<ID3D12Resource> resident;
        uint32_t impHeapIdx = UINT32_MAX;
        uint64_t impHeapOffset = 0;
        uint64_t impHeapSize = 0;
        imp.outTexture = &resident;
        imp.outHeapIndex = &impHeapIdx;
        imp.outHeapOffset = &impHeapOffset;
        imp.outHeapSize = &impHeapSize;
        ++g_dcMiss; g_dcMissBytes += payloadBytes; g_dcCache = &m_textureCache;
        if (TempPerfStagesEnabled()) {
            static std::unordered_map<uint64_t, uint64_t> s_lastContent;
            const uint64_t mk = (uint64_t(gtd.baseAddress) << 24) ^ (uint64_t(gtd.width) << 12) ^ gtd.height ^ (uint64_t(plan.xenosFormat) << 50) ^ (uint64_t(rawPayloadBytes) << 32);
            auto lit = s_lastContent.find(mk);
            if (lit == s_lastContent.end()) { ++g_dcMissNew; if (s_lastContent.size() < 200000) s_lastContent[mk] = contentHash; }
            else if (lit->second == contentHash) ++g_dcMissSame;
            else { ++g_dcMissChanged; lit->second = contentHash; }
        }
        if (NullSrvTraceOn() && m_presentedFrames >= 2000u && m_presentedFrames < 3200u)
            MCLA_LOG_ERROR("TEX-IMPORT presented={} base={:08X} {}x{} fmt={} bytes={} cid={:016X} mtRec={} slot={}",
                           m_presentedFrames, gtd.baseAddress, gtd.width, gtd.height, plan.xenosFormat, payloadBytes,
                           entry.contentId, uploadCl != m_commandList.Get() ? 1 : 0, slot);
        const int64_t dcM0 = DcNowNs();
        const bool dcOk = CreateDecodedTexture(imp, uploadCl, allowMipgen);
        if (TempPerfStagesEnabled()) {
            const int64_t elapsed = DcNowNs() - dcM0;
            g_dcMissNs += elapsed;
            BindFrameCharge(BindPhase::Import, elapsed);
        }
        if (!dcOk || !resident) {

            if (useContentId) { if (s_refusedIds.size() > 4096) s_refusedIds.clear(); s_refusedIds.insert(entry.contentId); }
            writeNullSrv();
            continue;
        }

        const uint64_t handle = AcquireTexturePoolSlot();
        if (handle == 0 || handle > m_texturePoolByHandle.size() ||
            m_texturePoolByHandle[handle - 1] == nullptr) {
            RetireTarget(std::move(resident));
            if (impHeapIdx != UINT32_MAX) {
                m_retiredPlacedRanges.push_back({ UINT64_MAX, impHeapIdx, impHeapOffset, impHeapSize });
            }
            writeNullSrv();
            continue;
        }
        ResidentTexture& rt = *m_texturePoolByHandle[handle - 1];
        rt.texture = resident;
        rt.heapIndex = impHeapIdx;
        rt.heapOffset = impHeapOffset;
        rt.heapSize = impHeapSize;

        rt.width = key.width;
        rt.height = key.height;
        const D3D12_RESOURCE_DESC resourceDesc = resident->GetDesc();
        rt.mipLevels = resourceDesc.MipLevels;
        rt.resourceFormat = resourceDesc.Format;
        rt.xenosFormat = plan.xenosFormat;

        TextureCacheEntry ent = {};
        ent.handle = handle;
        ent.uploadedVersion = 0;
        ent.descriptorIndex = slot;
        uint64_t accountedBytes = impHeapSize;
        if (accountedBytes == 0) {
            for (uint32_t m = 0; m < key.mipCount; ++m) {
                accountedBytes += imp.mipBytes[m];
            }
            accountedBytes = (accountedBytes + 65535ull) & ~65535ull;
            if (accountedBytes == 0) accountedBytes = key.payloadBytes;
        }
        ent.residentBytes = static_cast<uint32_t>(std::min<uint64_t>(accountedBytes, UINT32_MAX));
        ent.payloadBytes = key.payloadBytes;
        ent.residency = TextureResidency::Resident;
        ent.inFlight = false;

        std::vector<TextureCache::EvictedTexture> evicted = m_textureCache.Insert(key, ent);
        if (!evicted.empty()) {
            ++m_texUploadEpoch;
            for (const TextureCache::EvictedTexture& v : evicted) {
                ReleaseTexturePoolSlot(v.entry.handle);
            }
        }
        bindResident(static_cast<uint32_t>(handle), key.importDxgiFormat);
        RecordFrameTexture(entry.descriptorBytes, static_cast<uint32_t>(handle), key.importDxgiFormat,
                           rt.gen, entry.contentId, mipCount, modOv ? modOv->width : 0u, modOv ? modOv->height : 0u);
    }

    if (FoliageBindEnabled() &&
        (m_cachePipelineDraws <= 20 || (m_cachePipelineDraws % 100) == 0)) {
        std::string slots;
        for (uint32_t e = 0; e < count; ++e) {
            const GuestTextureEntry& ge = entries[e];
            const uint8_t* b = ge.descriptorBytes;
            const uint32_t d1 = (uint32_t(b[4]) << 24) | (uint32_t(b[5]) << 16) |
                                (uint32_t(b[6]) << 8) | uint32_t(b[7]);
            const uint32_t d3 = (uint32_t(b[12]) << 24) | (uint32_t(b[13]) << 16) |
                                (uint32_t(b[14]) << 8) | uint32_t(b[15]);
            const uint32_t idx = ge.descriptorIndex;
            char t[96];
            std::snprintf(t, sizeof t, "%st%u=%08X/f%02X/s%03X/r%u", e ? ";" : "",
                          idx, d1 & 0xFFFFF000u, d1 & 0x3Fu, (d3 >> 1) & 0xFFFu,
                          idx < kShaderTextureSlotCount ? stagedSlots[idx] : 0u);
            slots.append(t);
        }
        MCLA_LOG_ERROR("FOLIAGE-BIND pass={} drawSeq={} psHash={:016X} pcapDrawSeq={} "
                       "pixprobeOn={} cnt={} slots=[{}] -- psHash/pcapDrawSeq need MCLA_PIXPROBE=1; "
                       "drawSeq is m_cachePipelineDraws (always live); join to TEMP-TEXBIND ps=/tex= "
                       "and to TREE-GATE by foliage-draw order",
                       m_textureBindPasses, static_cast<uint64_t>(m_cachePipelineDraws),
                       s_pixprobePsHash, s_pixprobeDrawSeq,
                       PixProbeEnabled() ? 1 : 0, count, slots.c_str());
    }

    uint64_t tableHash = 14695981039346656037ull;
    for (uint32_t s = 0; s < kShaderTextureSlotCount; ++s) {
        tableHash ^= stagedSlots[s];
        tableHash *= 1099511628211ull;
    }
    outTableHash = tableHash;
    return bound;
}

void D3D12Backend::GatherStagedGens(const uint32_t (&stagedSlots)[kShaderTextureSlotCount],
                                    uint32_t (&outGens)[kShaderTextureSlotCount]) {
    for (uint32_t s = 0; s < kShaderTextureSlotCount; ++s) {
        const uint32_t slot = stagedSlots[s];
        outGens[s] = (slot < m_srvSlotGen.size()) ? m_srvSlotGen[slot] : 0u;
    }
}

void D3D12Backend::DiagCountDraw(uint32_t guestBase, bool colorWrites) {
    if (!m_diagEnabled) return;
    ++m_diagDrawn;
    if (!colorWrites) return;
    if (guestBase == 0x400u) ++m_diagWorldDraws;
    else if (guestBase == 0x1A0u) ++m_diagLightDraws;
}

void D3D12Backend::SrvPersistClear() {
    m_srvPersistPending.clear();
    m_srvPersistPending.reserve(kSrvPersistTables);
    for (auto& e : m_srvPersist) {
        e.valid = false;
        e.keyHash = 0;
        e.lastUseFence = 0;
        e.tableIdx = 0;
    }
    if (m_srvSlotGen.size() != kSrvStagingHeapSize) m_srvSlotGen.assign(kSrvStagingHeapSize, 0u);
    else std::fill(m_srvSlotGen.begin(), m_srvSlotGen.end(), 0u);
}

void D3D12Backend::FillSrvTable(uint32_t tableBaseSlot,
                                const uint32_t (&stagedSlots)[kShaderTextureSlotCount]) {
    D3D12_CPU_DESCRIPTOR_HANDLE dstStart(m_srvHeap->GetCPUDescriptorHandleForHeapStart());
    dstStart.ptr += static_cast<size_t>(tableBaseSlot) * m_srvDescriptorSize;
    if (m_srvStagingHeap) {
        D3D12_CPU_DESCRIPTOR_HANDLE srcHandles[kShaderTextureSlotCount];
        for (uint32_t s = 0; s < kShaderTextureSlotCount; ++s) {
            srcHandles[s] = StagingSrvCpu(stagedSlots[s]);
        }
        const UINT dstRangeSize = kShaderTextureSlotCount;
        m_device->CopyDescriptors(1, &dstStart, &dstRangeSize,
                                  kShaderTextureSlotCount, srcHandles, nullptr,
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = {};
        nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullSrv.Texture2D.MipLevels = 1;
        for (uint32_t s = 0; s < kShaderTextureSlotCount; ++s) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = dstStart;
            h.ptr += static_cast<size_t>(s) * m_srvDescriptorSize;
            m_device->CreateShaderResourceView(nullptr, &nullSrv, h);
        }
    }
    m_srvTableRebuilds.fetch_add(1, std::memory_order_relaxed);
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::SrvPersistTry(
    const uint32_t (&stagedSlots)[kShaderTextureSlotCount], uint64_t tableHash,
    bool* outHit, bool* outBuilt) {
    if (outHit) *outHit = false;
    if (outBuilt) *outBuilt = false;
    if (!m_srvHeap || !m_device || !m_srvStagingHeap) return {};
    if (m_srvSlotGen.size() != kSrvStagingHeapSize) return {};
    uint32_t gens[kShaderTextureSlotCount] = {};
    GatherStagedGens(stagedSlots, gens);
    const uint32_t set = static_cast<uint32_t>(tableHash ^ (tableHash >> 32)) & (kSrvPersistSets - 1u);
    SrvPersistEntry* ways = &m_srvPersist[static_cast<size_t>(set) * kSrvPersistWays];
    auto markPending = [this](SrvPersistEntry& entry, uint32_t index) {
        if (entry.lastUseFence != UINT64_MAX) {
            entry.lastUseFence = UINT64_MAX;
            m_srvPersistPending.push_back(index);
        }
    };
    SrvPersistEntry* victim = nullptr;
    for (uint32_t w = 0; w < kSrvPersistWays; ++w) {
        SrvPersistEntry& e = ways[w];
        if (!e.valid) {
            if (!victim) victim = &e;
            continue;
        }
        if (e.keyHash != tableHash) continue;
        if (std::memcmp(e.slotVers, stagedSlots, sizeof(stagedSlots)) != 0) continue;
        if (std::memcmp(e.slotGens, gens, sizeof(gens)) != 0) continue;
        markPending(e, e.tableIdx);
        m_srvPersistHits.fetch_add(1, std::memory_order_relaxed);
        if (outHit) *outHit = true;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += static_cast<size_t>(SrvPersistBaseSlot() + e.tableIdx * kShaderTextureSlotCount) *
                   m_srvDescriptorSize;
        return gpu;
    }
    if (!victim) {
        const uint64_t completed = m_fence ? m_fence->GetCompletedValue() : 0ull;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t w = 0; w < kSrvPersistWays; ++w) {
            SrvPersistEntry& e = ways[w];
            if (e.valid && e.lastUseFence <= completed && e.lastUseFence < oldest) {
                oldest = e.lastUseFence;
                victim = &e;
            }
        }
    }
    if (!victim) {
        m_srvPersistFull.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    const uint32_t tableIdx = static_cast<uint32_t>(victim - m_srvPersist);
    FillSrvTable(SrvPersistBaseSlot() + tableIdx * kShaderTextureSlotCount, stagedSlots);
    victim->keyHash = tableHash;
    std::memcpy(victim->slotVers, stagedSlots, sizeof(stagedSlots));
    std::memcpy(victim->slotGens, gens, sizeof(gens));
    markPending(*victim, tableIdx);
    victim->tableIdx = tableIdx;
    victim->valid = true;
    m_srvPersistBuilds.fetch_add(1, std::memory_order_relaxed);
    if (outBuilt) *outBuilt = true;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<size_t>(SrvPersistBaseSlot() + tableIdx * kShaderTextureSlotCount) *
               m_srvDescriptorSize;
    return gpu;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::CommitSrvTableFromStaging(
    const uint32_t (&stagedSlots)[kShaderTextureSlotCount], uint64_t tableHash,
    DrawRecorder* rec, const std::vector<FallbackSrv>* fallbackSrvs,
    uint32_t boundCount, uint64_t* outCacheHits, bool* outClamped) {
    if (outClamped) *outClamped = false;
    if (!m_srvHeap || !m_device) return {};
    const uint32_t frameSlot = (m_frameIndex < kBufferCount) ? m_frameIndex : 0u;
    const uint32_t globalRingCap = SrvRingTablesPerFrame();
    const bool mtRec = (rec != nullptr);
    const bool noFallbacks = (!fallbackSrvs || fallbackSrvs->empty());
    SrvTableCache& cache = (mtRec && rec->index < kMaxMtRecorders)
                             ? m_mtSrvTableCaches[rec->index]
                             : m_mainSrvTableCache;
    static_assert((kSrvTableCacheSlots & (kSrvTableCacheSlots - 1u)) == 0u,
                  "kSrvTableCacheSlots must be a power of two");
    const uint32_t cacheIdx =
        static_cast<uint32_t>((tableHash ^ (tableHash >> 32)) & (kSrvTableCacheSlots - 1u));
    SrvTableCacheEntry& ce = cache.entries[cacheIdx];
    static const bool s_noSrvCache = std::getenv("MCLA_NO_SRV_TABLE_CACHE") != nullptr;
    bool genMatch = false;
    if (!s_noSrvCache && noFallbacks && ce.valid && ce.epoch == m_srvTableEpoch &&
        ce.frameSlot == frameSlot && ce.keyHash == tableHash &&
        std::memcmp(ce.slotVers, stagedSlots, sizeof(stagedSlots)) == 0) {
        uint32_t gens[kShaderTextureSlotCount] = {};
        GatherStagedGens(stagedSlots, gens);
        genMatch = (std::memcmp(ce.slotGens, gens, sizeof(gens)) == 0);
        if (!genMatch) {
            m_srvGenStale.fetch_add(1, std::memory_order_relaxed);
            ce.valid = false;
        }
    }
    if (genMatch) {
        if (mtRec) rec->srvTableGpu = ce.gpu; else m_currentSrvTableGpu = ce.gpu;
        m_srvTableCacheHits.fetch_add(1, std::memory_order_relaxed);
        if (outCacheHits) *outCacheHits += boundCount;
        else if (!mtRec) m_stats.cacheHits += boundCount;
        return ce.gpu;
    }

    static const bool s_srvPersistOptIn = std::getenv("MCLA_SRV_TABLE_PERSIST") != nullptr;
    static const bool s_noSrvPersist = std::getenv("MCLA_NO_SRV_TABLE_PERSIST") != nullptr;
    if (s_srvPersistOptIn && !s_noSrvPersist && !mtRec && noFallbacks) {
        bool pHit = false, pBuilt = false;
        const D3D12_GPU_DESCRIPTOR_HANDLE pgpu = SrvPersistTry(stagedSlots, tableHash, &pHit, &pBuilt);
        if (pgpu.ptr != 0) {
            m_currentSrvTableGpu = pgpu;
            if (outCacheHits) *outCacheHits += boundCount;
            else m_stats.cacheHits += boundCount;
            return pgpu;
        }
    }

    static const bool s_noSrvRingExpand = MclaEnvFlagOn("MCLA_NO_SRV_RING_EXPAND");
    uint32_t tableIdx = 0;
    bool clamped = false;
    uint32_t ringSliceCap = 0;
    if (!s_noSrvRingExpand) {
        ringSliceCap = globalRingCap;
        const uint32_t rawIdx = s_frameSrvRingCursor.fetch_add(1, std::memory_order_relaxed);
        clamped = (rawIdx >= ringSliceCap);
        tableIdx = !clamped ? rawIdx : (ringSliceCap ? (ringSliceCap - 1u) : 0u);
        if (mtRec) rec->srvRingOffset = rawIdx + 1;
        else m_srvRingOffset = rawIdx + 1;
    } else {
        uint32_t& ringOffsetRef = mtRec ? rec->srvRingOffset : m_srvRingOffset;
        ringSliceCap = mtRec ? rec->srvRingTables
                             : (m_mainSrvRingTables ? m_mainSrvRingTables : globalRingCap);
        const uint32_t ringSliceBase = mtRec ? rec->srvRingBase : 0u;
        clamped = (ringOffsetRef >= ringSliceCap);
        const uint32_t ringIdxLocal = !clamped
                                     ? ringOffsetRef++
                                     : (ringSliceCap ? (ringSliceCap - 1u) : 0u);
        tableIdx = ringSliceBase + ringIdxLocal;
    }

    if (clamped && ringSliceCap > 0) {
        if (mtRec) {
            ++rec->srvRingClampedCount;
        } else {
            ++m_srvRingClampPassesFrame;
            if (!m_srvRingFrameHadClamp) {
                m_srvRingFrameHadClamp = true;
                ++m_srvRingClampedFrames;
            }
        }
        static std::atomic<uint32_t> s_ringClamp{0};
        const uint32_t n = s_ringClamp.fetch_add(1) + 1;
        if (n <= 3 || (n % 500) == 0)
            MCLA_LOG_ERROR("SRV-RING-CLAMP #{} frame bind passes exceeded {} tables/frame{}; "
                           "extra passes alias the last table (silent texture corruption)",
                           n, ringSliceCap, mtRec ? " (mt-recorder)" : "");
    }

    const uint32_t tableBaseSlot =
        kSrvHeapBaseCount +
        (frameSlot * globalRingCap + tableIdx) * kShaderTextureSlotCount;
    FillSrvTable(tableBaseSlot, stagedSlots);
    if (fallbackSrvs) {
        D3D12_CPU_DESCRIPTOR_HANDLE dstStart(m_srvHeap->GetCPUDescriptorHandleForHeapStart());
        dstStart.ptr += static_cast<size_t>(tableBaseSlot) * m_srvDescriptorSize;
        for (const FallbackSrv& fb : *fallbackSrvs) {
            D3D12_CPU_DESCRIPTOR_HANDLE hRing = dstStart;
            hRing.ptr += static_cast<size_t>(fb.idx) * m_srvDescriptorSize;
            (++g_dcSrv, m_device)->CreateShaderResourceView(fb.res, &fb.desc, hRing);
        }
    }

    D3D12_GPU_DESCRIPTOR_HANDLE tableGpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    tableGpu.ptr += static_cast<size_t>(tableBaseSlot) * m_srvDescriptorSize;
    if (mtRec) rec->srvTableGpu = tableGpu; else m_currentSrvTableGpu = tableGpu;
    if (!clamped && noFallbacks) {
        ce.epoch = m_srvTableEpoch;
        ce.frameSlot = frameSlot;
        ce.keyHash = tableHash;
        std::memcpy(ce.slotVers, stagedSlots, sizeof(stagedSlots));
        GatherStagedGens(stagedSlots, ce.slotGens);
        ce.gpu = tableGpu;
        ce.valid = true;
    }

    if (clamped && outClamped) *outClamped = true;
    if (outCacheHits) *outCacheHits += boundCount;
    else if (!mtRec) m_stats.cacheHits += boundCount;
    return tableGpu;
}

extern std::atomic<bool> g_moviePhase;

uint32_t D3D12Backend::TexBindSetSlots() {
    static const uint32_t v = [] {
        const char* e = std::getenv("MCLA_TEXBIND_SETS");
        const unsigned long n = e ? std::strtoul(e, nullptr, 10) : 0ul;
        if (n < 64ul || (n & (n - 1ul)) != 0ul) return D3D12Backend::kTexBindSetWays;
        return static_cast<uint32_t>(n > D3D12Backend::kTexBindSetMaxWays ? D3D12Backend::kTexBindSetMaxWays : n);
    }();
    return v;
}

uint32_t D3D12Backend::BindGuestTextures(const GuestTextureEntry* entries, uint32_t count, DrawRecorder* rec) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    return BindGuestTexturesUnlocked(entries, count, rec);
}

uint32_t D3D12Backend::BindGuestTexturesUnlocked(const GuestTextureEntry* entries, uint32_t count, DrawRecorder* rec,
                                                  uint64_t commandOrder, uint64_t psProgramHash, F9T13Bind* f9T13) {
    if (f9T13) *f9T13 = F9T13Bind{};
    if (ReflShadowEnabled()) t_f9ShadowProducer = F9ShadowProducer{};
    if (!m_srvHeap || !m_device) return 0;
    if (count > kMaxGuestTextureDescriptors) count = kMaxGuestTextureDescriptors;
    if (count == 0 || entries == nullptr) return 0;
    if (f9T13) {
        for (uint32_t i = 0; i < count; ++i) {
            if (entries[i].descriptorIndex != 13u) continue;
            f9T13->present = true;
            f9T13->entryIndex = i;
            ++f9T13->entries;
        }
        f9T13->overwritten = f9T13->entries > 1u;
    }

    static const bool s_faceTex = MclaEnvFlagOn("MCLA_FACE_TEX");
    if (s_faceTex && g_moviePhase.load(std::memory_order_relaxed)) {
        static std::unordered_set<uint64_t> s_seenTex;
        for (uint32_t i = 0; i < count; ++i) {
            native::GuestTextureDesc gd{};
            if (!native::DecodeGuestTextureDescriptor(entries[i].descriptorBytes, gd)) continue;
            const uint64_t key = (uint64_t(gd.baseAddress) << 24) ^
                                 (uint64_t(gd.xenosFormat) << 16) ^
                                 (uint64_t(gd.width) << 4) ^ gd.height;
            if (s_seenTex.size() >= 4096 || !s_seenTex.insert(key).second) continue;
            MCLA_LOG_ERROR("FACE-TEX base={:08X} fmt={} {}x{} depth={} stacked={} tiled={} "
                           "packed={} swz={:03X} clampU={} clampV={} mips={}",
                           gd.baseAddress, gd.xenosFormat, gd.width, gd.height,
                           gd.depthOrArraySize, gd.stacked ? 1 : 0, gd.tiled ? 1 : 0,
                           gd.packedMips ? 1 : 0, gd.swizzle,
                           static_cast<unsigned>(gd.clampU), static_cast<unsigned>(gd.clampV),
                           gd.mipMaxLevel);
        }
    }

    if (!m_inFrame) {
        if (!BeginFrame()) return 0;
    }

    const bool mtRec = (rec != nullptr);
    if (!mtRec && !m_mainListOpen) return 0;
    if (!mtRec) ++m_srvRingPassesFrame;

    static const bool s_noTexBindSkip = MclaEnvFlagOn("MCLA_NO_TEXBIND_SKIP");

    static const bool s_noTexSet = MclaEnvFlagOn("MCLA_NO_TEXSET");
    static const bool s_legacySetSize = MclaEnvFlagOn("MCLA_NO_EXPANDED_TEXSET");
    TexBindMemo* memoP = mtRec ? &rec->texBindMemo : &m_mainTexBindMemo;
    if (!mtRec && !s_noTexSet && !PixProbeEnabled()) {
        uint64_t h = 0xcbf29ce484222325ull ^ count;
        for (uint32_t i = 0; i < count; ++i)
            h = ((h ^ entries[i].contentId) * 0x100000001b3ull ^ entries[i].descriptorIndex) * 0x9E3779B97F4A7C15ull;
        const uint32_t setSlots = TexBindSetSlots();
        if (m_texBindSet.size() != setSlots) m_texBindSet.assign(setSlots, TexBindMemo{});
        const uint32_t setMask = s_legacySetSize ? 31u : (setSlots - 1u);
        memoP = &m_texBindSet[(h >> 32) & setMask];
    }
    TexBindMemo& memo = *memoP;
    uint32_t shadowEntry = UINT32_MAX;
    if (ReflShadowEnabled() && psProgramHash == kReflShadowPs &&
        g_f9State.load(std::memory_order_relaxed) == 2) {
        for (uint32_t i = 0; i < count; ++i) {
            if (entries[i].descriptorIndex != kReflShadowSlot) continue;
            if (shadowEntry != UINT32_MAX) {
                shadowEntry = UINT32_MAX;
                break;
            }
            shadowEntry = i;
        }
    }
    const auto f9ShadowProducerNote = [](uint32_t state, uint32_t key, uint64_t order,
                                        uint32_t chainKey, uint64_t chainOrder) {
        if (key == 0 && chainKey == UINT32_MAX) return;
        t_f9ShadowProducer.state = state;
        t_f9ShadowProducer.resolveKey = key;
        t_f9ShadowProducer.chainKey = chainKey;
        t_f9ShadowProducer.writeOrder = chainKey != UINT32_MAX ? chainOrder : order;
        t_f9ShadowProducer.chainOrder = chainOrder;
    };
    const auto f9ShadowMemoNote = [&]() {
        if (shadowEntry == UINT32_MAX) return;
        const TexBindMemoSlot& s = memo.slots[shadowEntry];
        f9ShadowProducerNote(kF9ShadowProdMemo, s.resolvedKey, s.resolvedWriteOrder,
                             s.resolvedChainKey, s.resolvedChainOrder);
    };
    const auto f9MemoNote = [&]() {
        if (!f9T13 || !f9T13->present || !memo.usesResolvedRt ||
            f9T13->entryIndex >= kMaxPreparedTextureSlots) return;
        const uint32_t rk = memo.slots[f9T13->entryIndex].resolvedKey;
        if (rk == 0) return;
        f9T13->memoHit = true;
        f9T13->resolveKey = rk;
        f9T13->writeOrder = memo.slots[f9T13->entryIndex].resolvedChainKey != UINT32_MAX
                                ? memo.slots[f9T13->entryIndex].resolvedChainOrder
                                : memo.slots[f9T13->entryIndex].resolvedWriteOrder;
    };
    const uint64_t rtEpoch = m_rtPassEpoch.load(std::memory_order_acquire);
    const bool resolveStateChanged = memo.rtPassEpoch != rtEpoch ||
        (memo.usesResolvedRt && memo.resolveGen != m_resolveGeneration);
    bool resolvedOk = memo.rtPassEpoch == rtEpoch || memo.resolvedMapSize == m_resolved.size();
    if (resolvedOk && memo.resolvedFallback &&
        (resolveStateChanged || memo.resolvedMapSize != m_resolved.size())) {
        resolvedOk = false;
    }
    if (resolvedOk && memo.valid && memo.count == count && memo.usesResolvedRt &&
        memo.srvTableEpoch == m_srvTableEpoch) {
        for (uint32_t i = 0; i < count; ++i) {
            const TexBindMemoSlot& slot = memo.slots[i];
            const uint64_t entryOrder = entries[i].drawOrder != 0 ? entries[i].drawOrder : commandOrder;
            if ((slot.resolvedPendingOrder != 0 && ResolveOrderAccepts(slot.resolvedPendingOrder, entryOrder)) ||
                (slot.resolvedKey != 0 && !ResolveOrderAccepts(slot.resolvedWriteOrder, entryOrder))) {
                resolvedOk = false;
                break;
            }
            if (slot.resolvedChainKey != UINT32_MAX) {
                const auto mc = m_resMips.find(slot.resolvedChainKey);
                if (mc == m_resMips.end() || !mc->second.created || !mc->second.tex.res ||
                    mc->second.filledMask != mc->second.fullMask ||
                    mc->second.tex.lastWriteOrder != slot.resolvedChainOrder ||
                    !ResolveOrderAccepts(slot.resolvedChainOrder, entryOrder)) {
                    resolvedOk = false;
                    break;
                }
            }
            if (!resolveStateChanged || slot.resolvedKey == 0) continue;
            const uint32_t rk = slot.resolvedKey;
            auto rit = m_resolved.find(rk);
            if (rit == m_resolved.end() || !rit->second.valid || !rit->second.res ||
                rit->second.lastWriteOrder != slot.resolvedWriteOrder ||
                rit->second.contentGen != slot.resolvedContentGen) {
                resolvedOk = false;
                break;
            }
        }
    }
    static const bool s_noCrossFrameTexBind = MclaEnvFlagOn("MCLA_NO_CROSSFRAME_TEXBIND");
    const bool sameFrame = (memo.frameBegins == m_beginFrameBegins && memo.frameIndex == m_frameIndex && memo.srvTableGpu.ptr != 0);
    static const bool s_texBindXFrameForce = [] {
        const char* e = std::getenv("MCLA_TEXBIND_XFRAME_FORCE");
        return e != nullptr && e[0] == '1';
    }();
    const bool crossFrameEligible = s_texBindXFrameForce
        ? (!sameFrame && memo.valid)
        : (!sameFrame && !s_noCrossFrameTexBind && !PixProbeEnabled() && memo.hasStaged);
    if (!s_noTexBindSkip && memo.valid &&
        (sameFrame || crossFrameEligible) &&
        memo.srvTableEpoch == m_srvTableEpoch &&
        resolvedOk &&
        memo.count == count) {
        bool match = true;
        for (uint32_t i = 0; i < count; ++i) {
            const GuestTextureEntry& e = entries[i];
            const TexBindMemoSlot& m = memo.slots[i];
            if (e.descriptorIndex != m.descriptorIndex ||
                e.mipCount != m.mipCount ||
                e.contentId != m.contentId ||
                (e.contentId == 0 && e.mipPayloads[0] != nullptr)) {
                match = false;
                break;
            }
            uint64_t e0, e1, e2, m0w, m1w, m2w;
            std::memcpy(&e0, e.descriptorBytes, 8);
            std::memcpy(&e1, e.descriptorBytes + 8, 8);
            std::memcpy(&e2, e.descriptorBytes + 16, 8);
            std::memcpy(&m0w, m.descriptorBytes, 8);
            std::memcpy(&m1w, m.descriptorBytes + 8, 8);
            std::memcpy(&m2w, m.descriptorBytes + 16, 8);
            if (((e0 ^ m0w) | (e1 ^ m1w) | (e2 ^ m2w)) != 0) {
                match = false;
                break;
            }
        }
        if (match) {
            if (sameFrame) {
                if (resolveStateChanged) {
                    memo.rtPassEpoch = rtEpoch;
                    memo.resolvedMapSize = m_resolved.size();
                    memo.resolveGen = m_resolveGeneration;
                }
                if (mtRec) {
                    rec->srvTableGpu = memo.srvTableGpu;
                    rec->cacheHits += memo.boundCount;
                } else {
                    m_currentSrvTableGpu = memo.srvTableGpu;
                    m_stats.cacheHits += memo.boundCount;
                    if (PixProbeEnabled() && s_pixprobeMemoFrameBegins == m_beginFrameBegins) {
                        std::memcpy(s_pixprobeStagedSlots, s_pixprobeMemoStagedSlots, sizeof(s_pixprobeStagedSlots));
                        s_pixprobeTexCount = s_pixprobeMemoTexCount;
                        for (uint32_t i = 0; i < s_pixprobeMemoTexCount; ++i) {
                            s_pixprobeTex[i] = s_pixprobeMemoTex[i];
                        }
                        s_pixprobeCurSamplesSceneColor = s_pixprobeMemoSamplesSceneColor;
                    }
                }
                if (!mtRec) {
                    ++g_tbAcc[5];
                    s_texSetHits.fetch_add(1, std::memory_order_relaxed);
                }
                f9MemoNote();
                f9ShadowMemoNote();
                return memo.boundCount;
            }
            const bool timeCommit = !mtRec && TempPerfStagesEnabled();
            const int64_t cfT0 = timeCommit ? DcNowNs() : 0;
            bool cfClamped = false;
            const D3D12_GPU_DESCRIPTOR_HANDLE cfGpu = CommitSrvTableFromStaging(
                memo.stagedSlots, memo.tableHash, rec, nullptr, memo.boundCount,
                mtRec ? &rec->cacheHits : nullptr, &cfClamped);
            if (timeCommit) {
                const int64_t elapsed = DcNowNs() - cfT0;
                g_tbAcc[2] += elapsed;
                BindFrameCharge(BindPhase::Commit, elapsed);
            }
            if (!cfClamped && cfGpu.ptr != 0) {
                if (f9T13 && f9T13->present) {
                    f9T13->tableClamped = false;
                    f9T13->tableCommitted = true;
                }
                memo.frameBegins = m_beginFrameBegins;
                memo.frameIndex = m_frameIndex;
                memo.rtPassEpoch = rtEpoch;
                memo.resolvedMapSize = m_resolved.size();
                memo.resolveGen = m_resolveGeneration;
                memo.srvTableGpu = cfGpu;
                if (!mtRec) {
                    ++g_tbAcc[5];
                    s_texSetHits.fetch_add(1, std::memory_order_relaxed);
                }
                f9MemoNote();
                f9ShadowMemoNote();
                return memo.boundCount;
            }
        }
    }
    if (!mtRec) {
        ++g_tbAcc[6];
        s_texSetMisses.fetch_add(1, std::memory_order_relaxed);
        const int why = !memo.valid ? 0 : (memo.frameBegins != m_beginFrameBegins || memo.frameIndex != m_frameIndex) ? 1
                      : memo.srvTableEpoch != m_srvTableEpoch ? 2 : !resolvedOk ? 3 : 4;
        ++g_tbMissWhy[why];
    }
    const bool timeBind = !mtRec && TempPerfStagesEnabled();
    const int64_t tbT0 = timeBind ? DcNowNs() : 0;

    uint32_t stagedSlots[kShaderTextureSlotCount] = {};
    uint64_t tableHash = 0;
    std::vector<FallbackSrv> localFallbackSrvs;
    std::vector<FallbackSrv>& fallbackSrvs = mtRec ? localFallbackSrvs : m_mainFallbackSrvs;
    fallbackSrvs.clear();
    ID3D12GraphicsCommandList* uploadCl = rec ? rec->list : m_commandList.Get();
    bool usedResolvedRt = false;
    uint32_t resolvedKeys[kMaxPreparedTextureSlots] = {};
    uint64_t resolvedWriteOrders[kMaxPreparedTextureSlots] = {};
    uint64_t resolvedContentGens[kMaxPreparedTextureSlots] = {};
    uint64_t resolvedPendingOrders[kMaxPreparedTextureSlots] = {};
    uint8_t resolvedFallbackFlags[kMaxPreparedTextureSlots] = {};
    uint32_t resolvedChainKeys[kMaxPreparedTextureSlots] = {};
    uint64_t resolvedChainOrders[kMaxPreparedTextureSlots] = {};
    const uint32_t bound = ResolveGuestTexturesToStaging(
        entries, count, uploadCl, !mtRec, stagedSlots, tableHash, &fallbackSrvs, commandOrder, &usedResolvedRt,
        resolvedKeys, resolvedWriteOrders, resolvedContentGens, resolvedPendingOrders, resolvedFallbackFlags,
        psProgramHash, f9T13, resolvedChainKeys, resolvedChainOrders);
    if (!mtRec && !m_mainListOpen) {
        fallbackSrvs.clear();
        memo.Invalidate();
        if (f9T13) *f9T13 = F9T13Bind{};
        return 0;
    }
    bool resolvedFallback = false;
    for (uint32_t i = 0; i < count; ++i) resolvedFallback |= resolvedFallbackFlags[i] != 0;

    if (PixProbeEnabled() && !mtRec) {
        for (uint32_t s = 0; s < 32; ++s) s_pixprobeStagedSlots[s] = stagedSlots[s];
        s_pixprobeTexCount = 0;
        for (uint32_t i = 0; i < count && s_pixprobeTexCount < 16; ++i) {
            native::GuestTextureDesc gd{};
            if (!native::DecodeGuestTextureDescriptor(entries[i].descriptorBytes, gd)) continue;
            PixprobeTex& t = s_pixprobeTex[s_pixprobeTexCount++];
            t.slot = entries[i].descriptorIndex;
            t.base = gd.baseAddress; t.fmt = gd.xenosFormat;
            t.w = gd.width; t.h = gd.height;
            t.packed = gd.packedMips ? 1u : 0u;
            t.mips = gd.mipMaxLevel; t.swz = gd.swizzle;
            const uint8_t* b = entries[i].descriptorBytes;
            const uint32_t d0 = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
            t.gamma = (((d0 >> 2) & 63u) == 63u) ? 1u : 0u;
        }
        std::memcpy(s_pixprobeMemoStagedSlots, s_pixprobeStagedSlots, sizeof(s_pixprobeStagedSlots));
        s_pixprobeMemoTexCount = s_pixprobeTexCount;
        for (uint32_t i = 0; i < s_pixprobeTexCount; ++i) {
            s_pixprobeMemoTex[i] = s_pixprobeTex[i];
        }
        s_pixprobeMemoSamplesSceneColor = s_pixprobeCurSamplesSceneColor;
        s_pixprobeMemoFrameBegins = m_beginFrameBegins;
    }
    bool clamped = false;
    const int64_t tbT1 = timeBind ? DcNowNs() : 0;
    const D3D12_GPU_DESCRIPTOR_HANDLE tableGpu = CommitSrvTableFromStaging(
        stagedSlots, tableHash, rec, &fallbackSrvs, bound,
        mtRec ? &rec->cacheHits : nullptr, &clamped);
    if (timeBind) {
        const int64_t resolve = tbT1 - tbT0;
        const int64_t commit = DcNowNs() - tbT1;
        g_tbAcc[1] += resolve;
        g_tbAcc[2] += commit;
        BindFrameCharge(BindPhase::Resolve, resolve);
        BindFrameCharge(BindPhase::Commit, commit);
    }
    if (f9T13 && f9T13->present) {
        f9T13->tableClamped = clamped;
        f9T13->tableCommitted = tableGpu.ptr != 0 && !clamped;
    }
    if (shadowEntry != UINT32_MAX && !clamped && tableGpu.ptr != 0) {
        f9ShadowProducerNote(kF9ShadowProdResolved, resolvedKeys[shadowEntry], resolvedWriteOrders[shadowEntry],
                             resolvedChainKeys[shadowEntry], resolvedChainOrders[shadowEntry]);
    }
    if (!s_noTexBindSkip && !clamped && tableGpu.ptr != 0) {
        memo.valid = true;
        memo.hasStaged = fallbackSrvs.empty();
        memo.usesResolvedRt = usedResolvedRt;
        memo.resolvedFallback = resolvedFallback;
        memo.resolvedMapSize = m_resolved.size();
        memo.resolveGen = m_resolveGeneration;
        memo.frameBegins = m_beginFrameBegins;
        memo.frameIndex = m_frameIndex;
        memo.srvTableEpoch = m_srvTableEpoch;
        memo.rtPassEpoch = rtEpoch;
        memo.texUploadEpoch = m_texUploadEpoch;
        memo.count = count;
        memo.boundCount = bound;
        memo.tableHash = tableHash;
        memo.srvTableGpu = tableGpu;
        if (memo.hasStaged) {
            std::memcpy(memo.stagedSlots, stagedSlots, sizeof(stagedSlots));
        }
        for (uint32_t i = 0; i < count; ++i) {
            memo.slots[i].descriptorIndex = entries[i].descriptorIndex;
            memo.slots[i].mipCount = entries[i].mipCount;
            memo.slots[i].contentId = entries[i].contentId;
            memo.slots[i].resolvedKey = resolvedKeys[i];
            memo.slots[i].resolvedChainKey = resolvedChainKeys[i];
            memo.slots[i].resolvedWriteOrder = resolvedWriteOrders[i];
            memo.slots[i].resolvedContentGen = resolvedContentGens[i];
            memo.slots[i].resolvedPendingOrder = resolvedPendingOrders[i];
            memo.slots[i].resolvedChainOrder = resolvedChainOrders[i];
            std::memcpy(memo.slots[i].descriptorBytes, entries[i].descriptorBytes, 24);
        }
    } else {
        memo.Invalidate();
    }
    return bound;
}

void D3D12Backend::BindDecodedTexture() {
    BindDecodedTextureInternal(m_commandList.Get(), m_currentSrvTableGpu, s_heapsBound,
                               m_samplerTableGpu, s_boundSrvTableGpu, s_boundSamplerTableGpu,
                               s_boundRootSig);
}

void D3D12Backend::BindDecodedTexture(ID3D12GraphicsCommandList* cl, D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpuIn, bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE samplerTableGpu) {
    D3D12_GPU_DESCRIPTOR_HANDLE dummySrv = {};
    D3D12_GPU_DESCRIPTOR_HANDLE dummySmp = {};
    BindDecodedTextureInternal(cl, srvTableGpuIn, heapsBound, samplerTableGpu,
                               dummySrv, dummySmp, nullptr);
}

static bool SamplerHeapFixEnabled() {
    static const bool s_on = !MclaEnvFlagOn("MCLA_NO_SAMPLER_HEAP_FIX");
    return s_on;
}

void D3D12Backend::BindDecodedTextureInternal(ID3D12GraphicsCommandList* cl,
                                              D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpuIn,
                                              bool& heapsBound,
                                              D3D12_GPU_DESCRIPTOR_HANDLE samplerTableGpu,
                                              D3D12_GPU_DESCRIPTOR_HANDLE& boundSrvTableGpu,
                                              D3D12_GPU_DESCRIPTOR_HANDLE& boundSamplerTableGpu,
                                              ID3D12RootSignature* boundRootSig,
                                              const p0_audit::P0SamplerOwner* expectedOwner) {
    if (!m_srvHeap || !cl) return;
    static const bool s_noTexBindSkip = MclaEnvFlagOn("MCLA_NO_TEXBIND_SKIP");

    ID3D12DescriptorHeap* activeSmp = (SamplerHeapFixEnabled() && m_samplerHeaps[m_activeSamplerHeapIdx].heap)
        ? m_samplerHeaps[m_activeSamplerHeapIdx].heap.Get()
        : m_samplerHeap.Get();
    const bool ownerFix = SamplerOwnerFixEnabled() && expectedOwner && expectedOwner->internOk;
    if (ownerFix) activeSmp = static_cast<ID3D12DescriptorHeap*>(expectedOwner->heap);
    const bool ownerMismatch = ownerFix && BoundSamplerHeapForList(cl) != activeSmp;
    if (m_srvHeap && activeSmp) {
        if (!heapsBound || ownerMismatch) {
            ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get(), activeSmp };
            SetDescriptorHeapsObserved(cl, 2, heaps);
            heapsBound = true;
            boundSrvTableGpu = {};
            boundSamplerTableGpu = {};
        }
    } else if (m_srvHeap) {
        SetDescriptorHeapsObserved(cl, 1, m_srvHeap.GetAddressOf());
        heapsBound = false;
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpu =
        (srvTableGpuIn.ptr != 0) ? srvTableGpuIn
                                 : m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    if (s_noTexBindSkip || !heapsBound || boundRootSig != m_rootSignature.Get() ||
        boundSrvTableGpu.ptr != srvTableGpu.ptr) {
        cl->SetGraphicsRootDescriptorTable(0, srvTableGpu);
        boundSrvTableGpu = srvTableGpu;
    }

    if (m_samplerHeap) {
        const D3D12_GPU_DESCRIPTOR_HANDLE smpGpu =
            (samplerTableGpu.ptr != 0) ? samplerTableGpu
                                       : (activeSmp ? activeSmp->GetGPUDescriptorHandleForHeapStart()
                                                    : D3D12_GPU_DESCRIPTOR_HANDLE{});
        if (s_noTexBindSkip || !heapsBound || boundRootSig != m_rootSignature.Get() ||
            boundSamplerTableGpu.ptr != smpGpu.ptr) {
            cl->SetGraphicsRootDescriptorTable(1, smpGpu);
            boundSamplerTableGpu = smpGpu;
        }
    }
}

static D3D12_SAMPLER_DESC ToD3D12SamplerDesc(const native::HostSamplerDesc& h) {
    D3D12_SAMPLER_DESC sd = {};
    sd.Filter = static_cast<D3D12_FILTER>(h.filter);
    sd.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(h.addressU);
    sd.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(h.addressV);
    sd.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(h.addressW);
    sd.MipLODBias = h.mipLodBias;
    sd.MaxAnisotropy = h.maxAnisotropy;
    sd.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(h.comparisonFunc);
    for (UINT c = 0; c < 4; ++c) sd.BorderColor[c] = h.borderColor[c];
    sd.MinLOD = h.minLod;
    sd.MaxLOD = h.maxLod;
    return sd;
}

static bool GuestSamplerLegal(const native::HostSamplerDesc& s) {
    return IsLegalD3D12Filter(s.filter) &&
           (s.comparisonFunc == 0 ||
            static_cast<uint32_t>(s.comparisonFunc) == static_cast<uint32_t>(D3D12_COMPARISON_FUNC_NONE));
}

bool D3D12Backend::BindGuestSamplerTable(const native::HostSamplerDesc* table, uint32_t mask) {
    return BindGuestSamplerTableInternal(table, mask, m_commandList.Get(), s_heapsBound,
                                         m_samplerTableGpu, s_boundSamplerTableGpu, s_boundRootSig);
}

bool D3D12Backend::InternGuestSamplerTable(const native::HostSamplerDesc* table, uint32_t mask,
                                           D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                                           p0_audit::P0SamplerOwner& ownerOut,
                                           uint32_t activeMask) {
    ownerOut = {};
    if (!m_samplerHeap || !m_device) return false;
    if (SamplerHeapFixEnabled() && activeMask != 0) {
        mask &= activeMask;
    }
    uint32_t legal = 0;
    if (table && mask != 0) {
        for (uint32_t i = 0; i < kSamplerBlockSize; ++i) {
            if (!(mask & (1u << i))) continue;
            if (!GuestSamplerLegal(table[i])) {
                const uint64_t n = ++g_samplerRefusals;
                if (ShouldLogRefusal(n))
                    MCLA_LOG_ERROR("D3D12Backend: guest sampler table slot {} refused: filter 0x{:X} "
                                   "comparisonFunc {}; slot stays neutral", i, table[i].filter, table[i].comparisonFunc);
                continue;
            }
            legal |= 1u << i;
        }
    }

    ID3D12DescriptorHeap* activeHeap = m_samplerHeaps[m_activeSamplerHeapIdx].heap
        ? m_samplerHeaps[m_activeSamplerHeapIdx].heap.Get()
        : m_samplerHeap.Get();

    if (legal == 0) {
        samplerTableGpuOut = activeHeap->GetGPUDescriptorHandleForHeapStart();
        ownerOut.heap = activeHeap;
        ownerOut.heapIndex = m_activeSamplerHeapIdx;
        ownerOut.base = 0;
        ownerOut.handle = samplerTableGpuOut.ptr;
        ownerOut.heapBaseGpu = samplerTableGpuOut.ptr;
        ownerOut.descriptorSize = m_samplerDescriptorSize;
        ownerOut.descriptorCount = kSamplerBlockSize;
        ownerOut.heapDescriptorCount = activeHeap->GetDesc().NumDescriptors;
        ownerOut.internOk = true;
        ownerOut.neutralFallback = true;
        return true;
    }

    uint64_t key = 14695981039346656037ull ^ legal;
    for (uint32_t i = 0; i < kSamplerBlockSize; ++i) {
        if (!(legal & (1u << i))) continue;
        key *= 1099511628211ull;
        key ^= (static_cast<uint64_t>(i) << 56) ^ table[i].hash;
    }
    if (key == 0) key = 1;

    struct FastSamplerCacheEntry {
        uint64_t key = 0;
        uint32_t heapIdx = UINT32_MAX;
        uint64_t frameBegins = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = {};
        p0_audit::P0SamplerOwner owner{};
    };
    static constexpr uint32_t kFastSamplerSlots = 256;
    static thread_local FastSamplerCacheEntry s_fastSamplerCache[kFastSamplerSlots];
    const uint32_t fIdx = static_cast<uint32_t>((key ^ (key >> 32)) & (kFastSamplerSlots - 1u));
    FastSamplerCacheEntry& fce = s_fastSamplerCache[fIdx];
    if (fce.key == key && fce.heapIdx == m_activeSamplerHeapIdx &&
        fce.frameBegins == m_beginFrameBegins && fce.gpu.ptr != 0) {
        samplerTableGpuOut = fce.gpu;
        ownerOut = fce.owner;
        return true;
    }

    uint32_t waitHeap = UINT32_MAX;
    uint32_t waitVictim = UINT32_MAX;
    uint64_t waitSmallestFence = UINT64_MAX;
    uint64_t completed = 0;
    bool queried = false;
    auto tryAllocOrRecycle = [&](uint32_t heapIdx) -> uint32_t {
        auto& sh = m_samplerHeaps[heapIdx];
        if (sh.heapOffset + kSamplerBlockSize <= kSamplerHeapSize) {
            uint32_t b = sh.heapOffset / kSamplerBlockSize;
            sh.heapOffset += kSamplerBlockSize;
            return b;
        }
        if (!m_fence) return UINT32_MAX;
        if (!queried) {
            completed = m_fence->GetCompletedValue();
            queried = true;
        }
        uint32_t doneVictim = UINT32_MAX;
        uint64_t doneOldestFrame = UINT64_MAX;
        if (completed == UINT64_MAX) return UINT32_MAX;
        for (uint32_t b = 1u; b < kMaxSamplerBlocks; ++b) {
            const SamplerBlockSlot& sb = sh.blocks[b];
            if (sb.lastBeginFrame == m_beginFrameBegins) continue;
            if (sb.fenceValue != UINT64_MAX && sb.fenceValue <= completed) {
                if (sb.lastBeginFrame < doneOldestFrame) {
                    doneOldestFrame = sb.lastBeginFrame;
                    doneVictim = b;
                }
            } else if (sb.fenceValue != UINT64_MAX) {
                if (sb.fenceValue < waitSmallestFence) {
                    waitSmallestFence = sb.fenceValue;
                    waitHeap = heapIdx;
                    waitVictim = b;
                }
            }
        }
        if (doneVictim != UINT32_MAX) {
            sh.blockIndex.erase(sh.blocks[doneVictim].key);
            return doneVictim;
        }
        return UINT32_MAX;
    };

    uint32_t base = 0;
    bool ok = true;
    SamplerHeapInstance* curHeap = &m_samplerHeaps[m_activeSamplerHeapIdx];
    if (!curHeap->heap) {
        m_activeSamplerHeapIdx = 0;
        curHeap = &m_samplerHeaps[0];
    }

    auto it = curHeap->blockIndex.find(key);
    if (it != curHeap->blockIndex.end()) {
        base = it->second;
        const uint32_t blk = base / kSamplerBlockSize;
        if (blk < kMaxSamplerBlocks) {
            curHeap->blocks[blk].lastBeginFrame = m_beginFrameBegins;
            curHeap->blocks[blk].fenceValue = UINT64_MAX;
        }
    } else {
        uint32_t targetBlk = UINT32_MAX;
        uint32_t chosen = m_activeSamplerHeapIdx;
        bool reused = false;
        const uint32_t count = SamplerHeapFixEnabled() ? kSamplerHeapCount : 1u;
        for (uint32_t step = 0; step < count; ++step) {
            const uint32_t idx = (m_activeSamplerHeapIdx + step) % kSamplerHeapCount;
            auto& heap = m_samplerHeaps[idx];
            if (!heap.heap) continue;
            if (step != 0) {
                auto existing = heap.blockIndex.find(key);
                if (existing != heap.blockIndex.end()) {
                    chosen = idx;
                    base = existing->second;
                    auto& slot = heap.blocks[base / kSamplerBlockSize];
                    slot.lastBeginFrame = m_beginFrameBegins;
                    slot.fenceValue = UINT64_MAX;
                    reused = true;
                    break;
                }
            }
            targetBlk = tryAllocOrRecycle(idx);
            if (targetBlk != UINT32_MAX) {
                chosen = idx;
                break;
            }
        }
        if (!reused && targetBlk == UINT32_MAX && waitHeap != UINT32_MAX && m_fence && m_fenceEvent) {
            uint64_t done = m_fence->GetCompletedValue();
            if (done < waitSmallestFence &&
                SUCCEEDED(m_fence->SetEventOnCompletion(waitSmallestFence, m_fenceEvent)) &&
                WaitForSingleObject(m_fenceEvent, INFINITE) == WAIT_OBJECT_0) {
                done = m_fence->GetCompletedValue();
            }
            if (done != UINT64_MAX && done >= waitSmallestFence) {
                if (done > m_fenceCompletedLB) m_fenceCompletedLB = done;
                chosen = waitHeap;
                targetBlk = waitVictim;
                auto& heap = m_samplerHeaps[chosen];
                heap.blockIndex.erase(heap.blocks[targetBlk].key);
            }
        }
        if (chosen != m_activeSamplerHeapIdx) {
            m_activeSamplerHeapIdx = chosen;
            curHeap = &m_samplerHeaps[chosen];
            m_samplerHeap = curHeap->heap;
            m_samplerHeapSwitched = true;
        }

        if (!reused && targetBlk < kMaxSamplerBlocks) {
            base = targetBlk * kSamplerBlockSize;
            const D3D12_SAMPLER_DESC neutral = NeutralSamplerDesc();
            const D3D12_CPU_DESCRIPTOR_HANDLE heapCpu = curHeap->heap->GetCPUDescriptorHandleForHeapStart();
            for (uint32_t i = 0; i < kSamplerBlockSize; ++i) {
                D3D12_CPU_DESCRIPTOR_HANDLE dst = heapCpu;
                dst.ptr += static_cast<SIZE_T>(base + i) * m_samplerDescriptorSize;
                if (legal & (1u << i)) {
                    const D3D12_SAMPLER_DESC sd = ToD3D12SamplerDesc(table[i]);
                    m_device->CreateSampler(&sd, dst);
                    if (i == kF9S13Slot && F9GarageT13Enabled())
                        m_f9S13Desc[m_activeSamplerHeapIdx * kMaxSamplerBlocks + targetBlk].store(
                            F9S13Pack(kF9S13LayerGuest, m_activeSamplerHeapIdx, targetBlk,
                                      static_cast<uint32_t>(sd.Filter), static_cast<uint32_t>(sd.AddressU),
                                      static_cast<uint32_t>(sd.AddressV)),
                            std::memory_order_relaxed);
                    if (i == kF9S15Slot && ReflShadowEnabled())
                        m_f9S15Desc[m_activeSamplerHeapIdx * kMaxSamplerBlocks + targetBlk].store(
                            F9S15Pack(kF9S13LayerGuest, m_activeSamplerHeapIdx, targetBlk,
                                      static_cast<uint32_t>(sd.Filter), static_cast<uint32_t>(sd.AddressU),
                                      static_cast<uint32_t>(sd.AddressV)),
                            std::memory_order_relaxed);
                } else {

                    m_device->CreateSampler(&neutral, dst);
                    if (i == kF9S13Slot && F9GarageT13Enabled())
                        m_f9S13Desc[m_activeSamplerHeapIdx * kMaxSamplerBlocks + targetBlk].store(
                            F9S13Pack(kF9S13LayerNeutralFill, m_activeSamplerHeapIdx, targetBlk,
                                      static_cast<uint32_t>(neutral.Filter), static_cast<uint32_t>(neutral.AddressU),
                                      static_cast<uint32_t>(neutral.AddressV)),
                            std::memory_order_relaxed);
                    if (i == kF9S15Slot && ReflShadowEnabled())
                        m_f9S15Desc[m_activeSamplerHeapIdx * kMaxSamplerBlocks + targetBlk].store(
                            F9S15Pack(kF9S13LayerNeutralFill, m_activeSamplerHeapIdx, targetBlk,
                                      static_cast<uint32_t>(neutral.Filter), static_cast<uint32_t>(neutral.AddressU),
                                      static_cast<uint32_t>(neutral.AddressV)),
                            std::memory_order_relaxed);
                }
            }
            curHeap->blocks[targetBlk] = { key, m_beginFrameBegins, UINT64_MAX };
            curHeap->blockIndex.emplace(key, base);
            D3D12_GPU_DESCRIPTOR_HANDLE reusedGpu = curHeap->heap->GetGPUDescriptorHandleForHeapStart();
            reusedGpu.ptr += static_cast<SIZE_T>(base) * m_samplerDescriptorSize;
            if (s_boundSamplerTableGpu.ptr == reusedGpu.ptr) s_boundSamplerTableGpu = {};
        } else if (!reused) {
            const uint64_t n = ++g_samplerRefusals;
            if (ShouldLogRefusal(n))
                MCLA_LOG_ERROR("D3D12Backend: no safe sampler block ({} entries per heap); "
                               "fetch-constant sampler table refused, neutral block bound", kSamplerHeapSize);
            ok = false;
        }
    }

    if (m_activeSamplerHeapIdx == 0) {
        m_samplerHeapOffset = curHeap->heapOffset;
    }

    samplerTableGpuOut = curHeap->heap->GetGPUDescriptorHandleForHeapStart();
    samplerTableGpuOut.ptr += static_cast<SIZE_T>(base) * m_samplerDescriptorSize;
    ownerOut.heap = curHeap->heap.Get();
    ownerOut.heapIndex = m_activeSamplerHeapIdx;
    ownerOut.base = base;
    ownerOut.handle = samplerTableGpuOut.ptr;
    ownerOut.heapBaseGpu = curHeap->heap->GetGPUDescriptorHandleForHeapStart().ptr;
    ownerOut.descriptorSize = m_samplerDescriptorSize;
    ownerOut.descriptorCount = kSamplerBlockSize;
    ownerOut.heapDescriptorCount = curHeap->heap->GetDesc().NumDescriptors;
    ownerOut.internOk = ok;
    ownerOut.neutralFallback = !ok;
    if (ok) {
        fce.key = key;
        fce.heapIdx = m_activeSamplerHeapIdx;
        fce.frameBegins = m_beginFrameBegins;
        fce.gpu = samplerTableGpuOut;
        fce.owner = ownerOut;
    }
    return ok;
}

bool D3D12Backend::BindGuestSamplerTable(const native::HostSamplerDesc* table, uint32_t mask, ID3D12GraphicsCommandList* cl, bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut) {
    if (cl == m_commandList.Get()) {
        return BindGuestSamplerTableInternal(table, mask, cl, heapsBound, samplerTableGpuOut,
                                             s_boundSamplerTableGpu, s_boundRootSig);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE dummyBound = {};
    return BindGuestSamplerTableInternal(table, mask, cl, heapsBound, samplerTableGpuOut,
                                         dummyBound, nullptr);
}

bool D3D12Backend::BindGuestSamplerTableInternal(const native::HostSamplerDesc* table, uint32_t mask,
                                                 ID3D12GraphicsCommandList* cl, bool& heapsBound,
                                                 D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                                                 D3D12_GPU_DESCRIPTOR_HANDLE& boundSamplerTableGpu,
                                                 ID3D12RootSignature* boundRootSig,
                                                 uint32_t activeMask,
                                                 D3D12_GPU_DESCRIPTOR_HANDLE* boundSrvTableGpu,
                                                 uint64_t commandOrder,
                                                 p0_audit::P0SamplerOwner* ownerOut) {
    if (!m_samplerHeap || !cl) return false;
    p0_audit::P0SamplerOwner owner;
    const bool ok = InternGuestSamplerTable(table, mask, samplerTableGpuOut, owner, activeMask);
    if (ownerOut) *ownerOut = owner;
    static const bool s_noTexBindSkip = MclaEnvFlagOn("MCLA_NO_TEXBIND_SKIP");
    const bool wasHeapsBound = heapsBound;
    const bool ownerFix = SamplerOwnerFixEnabled() && owner.internOk;
    bool needHeapRebind = !heapsBound || m_samplerHeapSwitched ||
        (ownerFix && BoundSamplerHeapForList(cl) != owner.heap);
    ID3D12DescriptorHeap* activeSamplerHeap = (ownerFix)
        ? static_cast<ID3D12DescriptorHeap*>(owner.heap)
        : (m_samplerHeaps[m_activeSamplerHeapIdx].heap
            ? m_samplerHeaps[m_activeSamplerHeapIdx].heap.Get()
            : m_samplerHeap.Get());
    if (m_srvHeap) {
        if (needHeapRebind) {
            ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get(), activeSamplerHeap };
            SetDescriptorHeapsObserved(cl, 2, heaps);
            heapsBound = true;
            boundSamplerTableGpu = {};
            if (boundSrvTableGpu) {
                *boundSrvTableGpu = {};
            }
            s_boundSrvTableGpu = {};
            m_samplerHeapSwitched = false;
            static std::atomic<uint32_t> s_swLog{0};
            const uint32_t swN = s_swLog.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (swN <= 8u || (swN % 100u) == 0u) {
                MCLA_LOG_INFO("SAMPLER-HEAP-SWITCH #{} switched to heap {} (new descriptor heap bound on command list)",
                              swN, m_activeSamplerHeapIdx);
            }
        }
    } else {
        if (needHeapRebind) {
            SetDescriptorHeapsObserved(cl, 1, &activeSamplerHeap);
            heapsBound = false;
            boundSamplerTableGpu = {};
            if (boundSrvTableGpu) {
                *boundSrvTableGpu = {};
            }
            s_boundSrvTableGpu = {};
            m_samplerHeapSwitched = false;
        }
    }
    if (heapsBound && boundRootSig == m_rootSignature.Get()) {
        if (s_noTexBindSkip || !wasHeapsBound ||
            boundSamplerTableGpu.ptr != samplerTableGpuOut.ptr) {
            cl->SetGraphicsRootDescriptorTable(1, samplerTableGpuOut);
            boundSamplerTableGpu = samplerTableGpuOut;
        }
    } else {
        boundSamplerTableGpu = {};
    }
    if (ok) AuditSampler(owner, cl, 0, commandOrder);
    return ok;
}

bool D3D12Backend::BindGuestSampler(const native::HostSamplerDesc& hostSampler) {
    return BindGuestSamplerInternal(hostSampler, m_commandList.Get(), s_heapsBound,
                                    m_samplerTableGpu, s_boundSamplerTableGpu, s_boundRootSig);
}

bool D3D12Backend::InternGuestSampler(const native::HostSamplerDesc& hostSampler,
                                      D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                                      p0_audit::P0SamplerOwner& ownerOut) {
    ownerOut = {};
    if (GuestSamplerTableEnabled() || SamplerOwnerFixEnabled()) {
        native::HostSamplerDesc singleTab[renderer::kShaderSamplerCount] = {};
        singleTab[0] = hostSampler;
        return InternGuestSamplerTable(singleTab, 1u, samplerTableGpuOut, ownerOut);
    }
    if (!m_samplerHeap || !m_device) return false;

    if (!IsLegalD3D12Filter(hostSampler.filter)) {
        const uint64_t n = ++g_samplerRefusals;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_ERROR("D3D12Backend: guest sampler refused #{}: filter 0x{:X} is not a "
                           "D3D12_FILTER (texture_decode.h:503-517 has not been reconciled with "
                           "d3d12.h:3541-3600); refusing rather than binding a wrong filter",
                           n, hostSampler.filter);
        }
        return false;
    }

    if (hostSampler.comparisonFunc != 0 &&
        static_cast<uint32_t>(hostSampler.comparisonFunc) !=
            static_cast<uint32_t>(D3D12_COMPARISON_FUNC_NONE)) {
        const uint64_t n = ++g_samplerRefusals;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_ERROR("D3D12Backend: guest sampler refused #{}: comparisonFunc {} is not "
                           "verifiable against d3d12.h:1586-1594 (texture_decode.h:514-515 is "
                           "off by one); a non-comparison sampler is refused, not guessed",
                           n, hostSampler.comparisonFunc);
        }
        return false;
    }

    uint32_t index = 0;
    auto it = m_guestSamplerIndex.find(hostSampler.hash);
    if (it != m_guestSamplerIndex.end()) {
        index = it->second;
        samplerTableGpuOut = m_samplerHeap->GetGPUDescriptorHandleForHeapStart();
        samplerTableGpuOut.ptr += static_cast<SIZE_T>(index) * m_samplerDescriptorSize;
    } else {
        if (m_samplerHeapOffset >= kSamplerHeapSize) {
            const uint64_t n = ++g_samplerRefusals;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: sampler heap exhausted at {} entries; refused guest "
                               "sampler #{} filter=0x{:X} addr={}/{} aniso={}",
                               kSamplerHeapSize, n, hostSampler.filter, hostSampler.addressU,
                               hostSampler.addressV, hostSampler.maxAnisotropy);
            }
            return false;
        }
        index = m_samplerHeapOffset++;
        m_guestSamplerIndex.emplace(hostSampler.hash, index);

        D3D12_SAMPLER_DESC sd = {};
        sd.Filter = static_cast<D3D12_FILTER>(hostSampler.filter);
        sd.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(hostSampler.addressU);
        sd.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(hostSampler.addressV);
        sd.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(hostSampler.addressW);
        sd.MipLODBias = hostSampler.mipLodBias;
        sd.MaxAnisotropy = hostSampler.maxAnisotropy;
        sd.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(hostSampler.comparisonFunc);

        for (UINT c = 0; c < 4; ++c) sd.BorderColor[c] = hostSampler.borderColor[c];
        sd.MinLOD = hostSampler.minLod;
        sd.MaxLOD = hostSampler.maxLod;

        D3D12_CPU_DESCRIPTOR_HANDLE cpu(m_samplerHeap->GetCPUDescriptorHandleForHeapStart());
        cpu.ptr += static_cast<SIZE_T>(index) * m_samplerDescriptorSize;
        m_device->CreateSampler(&sd, cpu);

        samplerTableGpuOut = m_samplerHeap->GetGPUDescriptorHandleForHeapStart();
        samplerTableGpuOut.ptr += static_cast<SIZE_T>(index) * m_samplerDescriptorSize;
    }
    ownerOut.heap = m_samplerHeap.Get();
    ownerOut.heapIndex = m_activeSamplerHeapIdx;
    for (uint32_t h = 0; h < kSamplerHeapCount; ++h) {
        if (m_samplerHeaps[h].heap.Get() == m_samplerHeap.Get()) { ownerOut.heapIndex = h; break; }
    }
    ownerOut.base = index;
    ownerOut.handle = samplerTableGpuOut.ptr;
    ownerOut.heapBaseGpu = m_samplerHeap->GetGPUDescriptorHandleForHeapStart().ptr;
    ownerOut.descriptorSize = m_samplerDescriptorSize;
    ownerOut.descriptorCount = 1;
    ownerOut.heapDescriptorCount = m_samplerHeap->GetDesc().NumDescriptors;
    ownerOut.internOk = true;
    ownerOut.neutralFallback = false;
    return true;
}

bool D3D12Backend::BindGuestSampler(const native::HostSamplerDesc& hostSampler, ID3D12GraphicsCommandList* cl, bool& heapsBound, D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut) {
    if (cl == m_commandList.Get()) {
        return BindGuestSamplerInternal(hostSampler, cl, heapsBound, samplerTableGpuOut,
                                        s_boundSamplerTableGpu, s_boundRootSig);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE dummyBound = {};
    return BindGuestSamplerInternal(hostSampler, cl, heapsBound, samplerTableGpuOut,
                                    dummyBound, nullptr);
}

bool D3D12Backend::BindGuestSamplerInternal(const native::HostSamplerDesc& hostSampler,
                                            ID3D12GraphicsCommandList* cl, bool& heapsBound,
                                            D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuOut,
                                            D3D12_GPU_DESCRIPTOR_HANDLE& boundSamplerTableGpu,
                                            ID3D12RootSignature* boundRootSig,
                                            uint64_t commandOrder,
                                            p0_audit::P0SamplerOwner* ownerOut) {
    if (!m_samplerHeap || !cl) return false;
    p0_audit::P0SamplerOwner owner;
    if (!InternGuestSampler(hostSampler, samplerTableGpuOut, owner)) return false;
    if (ownerOut) *ownerOut = owner;

    static const bool s_noTexBindSkip = MclaEnvFlagOn("MCLA_NO_TEXBIND_SKIP");
    const bool wasHeapsBound = heapsBound;
    const bool ownerFix = SamplerOwnerFixEnabled() && owner.internOk;
    ID3D12DescriptorHeap* activeSamplerHeap = ownerFix ? static_cast<ID3D12DescriptorHeap*>(owner.heap) : m_samplerHeap.Get();
    const bool needHeapRebind = !heapsBound ||
        (ownerFix && BoundSamplerHeapForList(cl) != activeSamplerHeap);

    if (m_srvHeap) {
        if (needHeapRebind) {
            ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get(), activeSamplerHeap };
            SetDescriptorHeapsObserved(cl, 2, heaps);
            heapsBound = true;
        }
    } else {
        if (needHeapRebind) SetDescriptorHeapsObserved(cl, 1, &activeSamplerHeap);
        heapsBound = false;
    }
    if (heapsBound && boundRootSig == m_rootSignature.Get()) {
        if (s_noTexBindSkip || !wasHeapsBound ||
            boundSamplerTableGpu.ptr != samplerTableGpuOut.ptr) {
            cl->SetGraphicsRootDescriptorTable(1, samplerTableGpuOut);
            boundSamplerTableGpu = samplerTableGpuOut;
        }
    } else {
        boundSamplerTableGpu = {};
    }
    AuditSampler(owner, cl, 0, commandOrder);
    return true;
}

bool D3D12Backend::CreateTestRootSignature() {

    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = kShaderTextureSlotCount;
    srvRange.BaseShaderRegister = 0;
    srvRange.RegisterSpace = 0;
    srvRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE samplerRange = {};
    samplerRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samplerRange.NumDescriptors = GuestSamplerTableEnabled() ? renderer::kShaderSamplerCount : 1u;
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

    D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
    rootDesc.NumParameters = _countof(rootParams);
    rootDesc.pParameters = rootParams;

    rootDesc.NumStaticSamplers = 0;
    rootDesc.pStaticSamplers = nullptr;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    Microsoft::WRL::ComPtr<ID3DBlob> signatureBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errorBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                             &signatureBlob, &errorBlob);
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: D3D12SerializeRootSignature failed with hr=0x{:08X} "
                       "(root params: 0=t0..t3, 1=s0 sampler table, 2=b0 CBV)",
                       static_cast<uint32_t>(hr));
        return false;
    }

    hr = m_device->CreateRootSignature(0, signatureBlob->GetBufferPointer(),
                                       signatureBlob->GetBufferSize(),
                                       IID_PPV_ARGS(&m_rootSignature));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateRootSignature failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    return true;
}

bool D3D12Backend::CreatePrecompiledRootSignature() {

    constexpr uint32_t kUnbounded = 0xFFFFFFFFu;

    D3D12_DESCRIPTOR_RANGE1 ranges[4] = {};

    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kUnbounded;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[0].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;

    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[1].NumDescriptors = kUnbounded;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].RegisterSpace = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;

    ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[2].NumDescriptors = kUnbounded;
    ranges[2].BaseShaderRegister = 0;
    ranges[2].RegisterSpace = 2;
    ranges[2].OffsetInDescriptorsFromTableStart = 0;
    ranges[2].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;

    ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    ranges[3].NumDescriptors = kUnbounded;
    ranges[3].BaseShaderRegister = 0;
    ranges[3].RegisterSpace = 3;
    ranges[3].OffsetInDescriptorsFromTableStart = 0;
    ranges[3].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;

    D3D12_ROOT_PARAMETER1 rootParams[7] = {};
    for (int i = 0; i < 4; i++) {
        rootParams[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rootParams[i].DescriptorTable.NumDescriptorRanges = 1;
        rootParams[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        rootParams[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }

    rootParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParams[4].Descriptor.ShaderRegister = 0;
    rootParams[4].Descriptor.RegisterSpace = 4;
    rootParams[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    rootParams[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParams[5].Descriptor.ShaderRegister = 1;
    rootParams[5].Descriptor.RegisterSpace = 4;
    rootParams[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    rootParams[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParams[6].Descriptor.ShaderRegister = 2;
    rootParams[6].Descriptor.RegisterSpace = 4;
    rootParams[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC1 rootDesc = {};
    rootDesc.NumParameters = _countof(rootParams);
    rootDesc.pParameters = rootParams;
    rootDesc.NumStaticSamplers = 0;
    rootDesc.pStaticSamplers = nullptr;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versionedDesc = {};
    versionedDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    versionedDesc.Desc_1_1 = rootDesc;

    Microsoft::WRL::ComPtr<ID3DBlob> signatureBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errorBlob;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&versionedDesc, &signatureBlob, &errorBlob);
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreatePrecompiledRootSignature serialize failed "
                       "hr=0x{:08X}", static_cast<uint32_t>(hr));
        if (errorBlob) {
            MCLA_LOG_ERROR("  {}", static_cast<const char*>(errorBlob->GetBufferPointer()));
        }
        return false;
    }

    hr = m_device->CreateRootSignature(0, signatureBlob->GetBufferPointer(),
                                       signatureBlob->GetBufferSize(),
                                       IID_PPV_ARGS(&m_precompiledRootSignature));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreatePrecompiledRootSignature create failed "
                       "hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    MCLA_LOG_INFO("D3D12Backend: precompiled root signature created "
                  "(t0/space0..2, s0/space3, b0..b2/space4)");
    return true;
}

bool D3D12Backend::CreatePrecompiledDescriptorHeaps() {

    {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.NumDescriptors = kPrecompiledSrvHeapSize;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

        HRESULT hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_precompiledSrvHeap));
        if (FAILED(hr)) {
            MCLA_LOG_ERROR("D3D12Backend: CreateDescriptorHeap (precompiled CBV/SRV/UAV) "
                           "failed hr=0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }
        m_precompiledSrvDescriptorSize =
            m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = {};
        nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullSrv.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE base = m_precompiledSrvHeap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < kPrecompiledSrvHeapSize; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = base;
            h.ptr += static_cast<size_t>(i) * m_precompiledSrvDescriptorSize;
            m_device->CreateShaderResourceView(nullptr, &nullSrv, h);
        }
    }

    {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.NumDescriptors = kPrecompiledSamplerHeapSize;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

        HRESULT hr = m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_precompiledSamplerHeap));
        if (FAILED(hr)) {
            MCLA_LOG_ERROR("D3D12Backend: CreateDescriptorHeap (precompiled Sampler) "
                           "failed hr=0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }
        m_precompiledSamplerDescriptorSize =
            m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

        D3D12_SAMPLER_DESC neutral = {};
        neutral.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        neutral.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        neutral.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        neutral.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        neutral.MipLODBias = 0.0f;
        neutral.MaxAnisotropy = 1;
        neutral.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        neutral.BorderColor[0] = 0.0f;
        neutral.BorderColor[1] = 0.0f;
        neutral.BorderColor[2] = 0.0f;
        neutral.BorderColor[3] = 0.0f;
        neutral.MinLOD = 0.0f;
        neutral.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_CPU_DESCRIPTOR_HANDLE slot0(m_precompiledSamplerHeap->GetCPUDescriptorHandleForHeapStart());
        m_device->CreateSampler(&neutral, slot0);
    }

    MCLA_LOG_INFO("D3D12Backend: precompiled descriptor heaps created "
                  "(SRV {} (null-filled), Sampler {} (slot0 neutral))",
                  kPrecompiledSrvHeapSize, kPrecompiledSamplerHeapSize);
    return true;
}

bool D3D12Backend::CreatePrecompiledSharedConstantsBuffer() {

    constexpr size_t kSharedConstantsSize = 512;

    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
    heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heapProps.CreationNodeMask = 1;
    heapProps.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = kSharedConstantsSize;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    HRESULT hr = m_device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE,
                                                  &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&m_precompiledSharedConstantsBuffer));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateCommittedResource (precompiled SharedConstants) "
                       "failed hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    D3D12_RANGE readRange = { 0, 0 };
    hr = m_precompiledSharedConstantsBuffer->Map(0, &readRange,
                                                reinterpret_cast<void**>(&m_precompiledSharedConstantsMap));
    if (FAILED(hr) || m_precompiledSharedConstantsMap == nullptr) {
        MCLA_LOG_ERROR("D3D12Backend: Map (precompiled SharedConstants) failed "
                       "hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    memset(m_precompiledSharedConstantsMap, 0, kSharedConstantsSize);
    m_precompiledSharedConstantsGpu = m_precompiledSharedConstantsBuffer->GetGPUVirtualAddress();

    MCLA_LOG_INFO("D3D12Backend: precompiled SharedConstants buffer created "
                  "({} bytes, GPU VA 0x{:X})", kSharedConstantsSize,
                  static_cast<unsigned long long>(m_precompiledSharedConstantsGpu));
    return true;
}

bool D3D12Backend::CreatePrecompiledTestPipeline() {

    using namespace mcla::renderer;

    PrecompiledShaderView vsView{}, psView{};
    const uint64_t vsHash = 0x54D610C6CFDFA7D1ull;
    const uint64_t psHash = 0x7F80F81B7D9D6C81ull;

    if (!FindPrecompiledShader(vsHash, vsView) || !vsView.dxil || vsView.dxilSize == 0) {
        MCLA_LOG_WARN("D3D12Backend: precompiled test PSO: VS hash 0x{:016X} not in cache",
                      vsHash);
        return false;
    }
    if (!FindPrecompiledShader(psHash, psView) || !psView.dxil || psView.dxilSize == 0) {
        MCLA_LOG_WARN("D3D12Backend: precompiled test PSO: PS hash 0x{:016X} not in cache",
                      psHash);
        return false;
    }

    D3D12_INPUT_ELEMENT_DESC inputElements[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_precompiledRootSignature.Get();
    psoDesc.VS = { vsView.dxil, vsView.dxilSize };
    psoDesc.PS = { psView.dxil, psView.dxilSize };
    psoDesc.InputLayout = { inputElements, _countof(inputElements) };
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

    psoDesc.RTVFormats[0] = m_swapChainFormat;
    psoDesc.NumRenderTargets = 1;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleMask = UINT_MAX;

    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;

    psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
    psoDesc.BlendState.IndependentBlendEnable = FALSE;
    for (UINT i = 0; i < 8; ++i) {
        psoDesc.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.DepthStencilState.StencilEnable = FALSE;

    HRESULT hr = m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_precompiledTestPipeline));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateGraphicsPipelineState(precompiled) failed "
                       "hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    MCLA_LOG_INFO("D3D12Backend: precompiled test PSO created (VS 0x{:016X}, PS 0x{:016X})",
                  vsHash, psHash);

    const uint64_t drawVsHash = 0x015E705A375C3C99ull;
    PrecompiledShaderView drawVsView{};
    if (FindPrecompiledShader(drawVsHash, drawVsView) && drawVsView.dxil && drawVsView.dxilSize > 0) {
        D3D12_INPUT_ELEMENT_DESC drawInputElements[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 1, DXGI_FORMAT_R8G8B8A8_UNORM,     0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC drawPsoDesc = psoDesc;
        drawPsoDesc.VS = { drawVsView.dxil, drawVsView.dxilSize };
        drawPsoDesc.InputLayout = { drawInputElements, _countof(drawInputElements) };

        drawPsoDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
        drawPsoDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
        drawPsoDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        drawPsoDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        drawPsoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        drawPsoDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        drawPsoDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;

        HRESULT dhr = m_device->CreateGraphicsPipelineState(&drawPsoDesc, IID_PPV_ARGS(&m_precompiledDrawPipeline));
        if (SUCCEEDED(dhr)) {
            MCLA_LOG_INFO("D3D12Backend: precompiled draw PSO created (VS 0x{:016X}, PS 0x{:016X}, alpha-blend enabled)",
                          drawVsHash, psHash);
        } else {
            MCLA_LOG_WARN("D3D12Backend: CreateGraphicsPipelineState(precompiled draw) failed hr=0x{:08X}",
                          static_cast<uint32_t>(dhr));
        }
    }
    return true;
}

void D3D12Backend::UpdatePrecompiledSharedConstants(const uint32_t* indices, size_t count) {
    if (!m_precompiledSharedConstantsMap || !indices || count == 0) return;

    size_t copyCount = (count > 64) ? 64 : count;
    memcpy(m_precompiledSharedConstantsMap, indices, copyCount * sizeof(uint32_t));
}

bool D3D12Backend::BindPrecompiledDrawResources(ID3D12GraphicsCommandList* cmdList) {
    if (!cmdList || !m_precompiledRootSignature || !m_precompiledSrvHeap ||
        !m_precompiledSamplerHeap || m_precompiledSharedConstantsGpu == 0) {
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = {
        m_precompiledSrvHeap.Get(),
        m_precompiledSamplerHeap.Get()
    };
    SetDescriptorHeapsObserved(cmdList, _countof(heaps), heaps);

    cmdList->SetGraphicsRootSignature(m_precompiledRootSignature.Get());
    InvalidateBoundState();

    D3D12_GPU_DESCRIPTOR_HANDLE srvStart = m_precompiledSrvHeap->GetGPUDescriptorHandleForHeapStart();
    cmdList->SetGraphicsRootDescriptorTable(0, srvStart);
    cmdList->SetGraphicsRootDescriptorTable(1, srvStart);
    cmdList->SetGraphicsRootDescriptorTable(2, srvStart);

    D3D12_GPU_DESCRIPTOR_HANDLE samplerStart = m_precompiledSamplerHeap->GetGPUDescriptorHandleForHeapStart();
    cmdList->SetGraphicsRootDescriptorTable(3, samplerStart);

    cmdList->SetGraphicsRootConstantBufferView(6, m_precompiledSharedConstantsGpu);

    static bool s_loggedBindOnce = false;
    if (!s_loggedBindOnce) {
        s_loggedBindOnce = true;
        MCLA_LOG_INFO("D3D12Backend: BindPrecompiledDrawResources successfully set root signature, descriptor tables (params 0..3), and SharedConstants CBV (param 6)");
    }
    return true;
}

bool D3D12Backend::CreateTestPipeline() {

    D3D12_INPUT_ELEMENT_DESC inputElements[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = { GetTestVsBlob(), GetTestVsBlobSize() };
    psoDesc.PS = { GetTestPsBlob(), GetTestPsBlobSize() };
    psoDesc.InputLayout = { inputElements, _countof(inputElements) };
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

    psoDesc.RTVFormats[0] = m_swapChainFormat;
    psoDesc.NumRenderTargets = 1;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleMask = UINT_MAX;

    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;

    psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
    psoDesc.BlendState.IndependentBlendEnable = FALSE;
    for (UINT i = 0; i < 8; ++i) {
        psoDesc.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.DepthStencilState.StencilEnable = FALSE;

    HRESULT hr = m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_testPipeline));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateGraphicsPipelineState(test) failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    MCLA_LOG_INFO("D3D12Backend: Phase 3 test pipeline created (DXIL {} vs / {} ps bytes)",
                GetTestVsBlobSize(), GetTestPsBlobSize());
    return true;
}

bool D3D12Backend::CreateMipGenPipeline() {

    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1;
    srvRange.BaseShaderRegister = 0;
    srvRange.RegisterSpace = 0;
    srvRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE uavRange = {};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1;
    uavRange.BaseShaderRegister = 0;
    uavRange.RegisterSpace = 0;
    uavRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER rootParams[3] = {};
    rootParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParams[0].DescriptorTable.NumDescriptorRanges = 1;
    rootParams[0].DescriptorTable.pDescriptorRanges = &srvRange;
    rootParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParams[1].Descriptor.ShaderRegister = 0;
    rootParams[1].Descriptor.RegisterSpace = 0;
    rootParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    rootParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParams[2].DescriptorTable.NumDescriptorRanges = 1;
    rootParams[2].DescriptorTable.pDescriptorRanges = &uavRange;
    rootParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
    rootDesc.NumParameters = _countof(rootParams);
    rootDesc.pParameters = rootParams;
    rootDesc.NumStaticSamplers = 0;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    Microsoft::WRL::ComPtr<ID3DBlob> signatureBlob, errorBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                             &signatureBlob, &errorBlob);
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: MipGen SerializeRootSignature failed hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    hr = m_device->CreateRootSignature(0, signatureBlob->GetBufferPointer(),
                                       signatureBlob->GetBufferSize(),
                                       IID_PPV_ARGS(&m_mipGenRootSignature));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: MipGen CreateRootSignature failed hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    MCLA_LOG_INFO("D3D12Backend: MipGen root signature created");
    return true;
}

bool D3D12Backend::EnsureMipGenPipeline() {
    if (m_mipGenPipeline) return true;
    if (!m_device) return false;

    if (!m_mipGenRootSignature && !CreateMipGenPipeline()) return false;

    const char* csHlsl = GetMipGenCsHlsl();
    if (!csHlsl || !*csHlsl) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureMipGenPipeline missing CS HLSL source");
        return false;
    }

    renderer::DxcRuntime dxc;
    std::string usedDir, error;
    if (!dxc.Load("", usedDir, error)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureMipGenPipeline failed to load DXC runtime: {}", error);
        return false;
    }

    std::vector<uint8_t> csBlob;
    if (!dxc.Compile(csHlsl, "main", "cs_6_0", csBlob, error)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureMipGenPipeline CS compilation failed: {}", error);
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_mipGenRootSignature.Get();
    psoDesc.CS = { csBlob.data(), csBlob.size() };
    psoDesc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

    HRESULT hr = m_device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&m_mipGenPipeline));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureMipGenPipeline CreateComputePipelineState failed hr=0x{:08X}",
                       static_cast<uint32_t>(hr));
        return false;
    }
    MCLA_LOG_INFO("D3D12Backend: MipGen compute pipeline created (CS blob {} bytes)", csBlob.size());
    return true;
}

bool D3D12Backend::GenerateMipmaps(ID3D12Resource* texture, uint32_t mipLevels) {
    if (!texture || mipLevels <= 1) {
        MCLA_LOG_WARN("D3D12Backend: GenerateMipmaps invalid args (texture={}, mipLevels={})",
                    texture != nullptr, mipLevels);
        return false;
    }

    D3D12_RESOURCE_DESC desc = texture->GetDesc();
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
        MCLA_LOG_ERROR("D3D12Backend: GenerateMipmaps texture lacks ALLOW_UNORDERED_ACCESS flag");
        return false;
    }
    if (desc.MipLevels < mipLevels) {
        MCLA_LOG_ERROR("D3D12Backend: GenerateMipmaps texture has {} mips, requested {}",
                     desc.MipLevels, mipLevels);
        return false;
    }

    if (!m_mipGenPipeline && !EnsureMipGenPipeline()) {
        MCLA_LOG_ERROR("D3D12Backend: GenerateMipmaps refused: no mipgen PSO (init warm-up failed)");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srvUavHeapDesc = {};
    srvUavHeapDesc.NumDescriptors = mipLevels * 2;
    srvUavHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvUavHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvUavHeap;
    HRESULT hr = m_device->CreateDescriptorHeap(&srvUavHeapDesc, IID_PPV_ARGS(&srvUavHeap));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: GenerateMipmaps CreateDescriptorHeap failed hr=0x{:08X}",
                     static_cast<uint32_t>(hr));
        return false;
    }

    uint32_t descriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> srvHandles(mipLevels);
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> uavHandles(mipLevels);

    D3D12_CPU_DESCRIPTOR_HANDLE srvStart = srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE uavStart;
    uavStart.ptr = srvStart.ptr + static_cast<SIZE_T>(mipLevels) * descriptorSize;

    for (uint32_t i = 0; i < mipLevels; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = desc.Format;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = i;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;

        D3D12_CPU_DESCRIPTOR_HANDLE srvHandle = srvStart;
        srvHandle.ptr += static_cast<SIZE_T>(i) * descriptorSize;
        m_device->CreateShaderResourceView(texture, &srvDesc, srvHandle);
        srvHandles[i] = srvHandle;

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
        uavDesc.Format = desc.Format;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = i;
        uavDesc.Texture2D.PlaneSlice = 0;

        D3D12_CPU_DESCRIPTOR_HANDLE uavHandle = uavStart;
        uavHandle.ptr += static_cast<SIZE_T>(i) * descriptorSize;
        m_device->CreateUnorderedAccessView(texture, nullptr, &uavDesc, uavHandle);
        uavHandles[i] = uavHandle;
    }

    if (!WaitForCurrentFrameGpu()) return false;

    if (!m_inFrame) {
        if (!BeginFrame()) return false;
    }

    for (uint32_t i = 1; i < mipLevels; ++i) {
        uint32_t srcMip = i - 1;
        uint32_t dstMip = i;

        uint32_t srcWidth = std::max<uint32_t>(1, desc.Width >> srcMip);
        uint32_t srcHeight = std::max<uint32_t>(1, desc.Height >> srcMip);
        uint32_t dstWidth = std::max<uint32_t>(1, desc.Width >> dstMip);
        uint32_t dstHeight = std::max<uint32_t>(1, desc.Height >> dstMip);

        if (!m_inFrame) {
            if (!BeginFrame()) return false;
        }

        TransitionResource(texture, D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, srcMip);
        TransitionResource(texture, D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dstMip);

        m_commandList->SetPipelineState(m_mipGenPipeline.Get());
        m_commandList->SetComputeRootSignature(m_mipGenRootSignature.Get());

        ID3D12DescriptorHeap* mipGenHeaps[] = { srvUavHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 1, mipGenHeaps);
        InvalidateBoundState();

        D3D12_GPU_DESCRIPTOR_HANDLE srvGpuHandle = srvUavHeap->GetGPUDescriptorHandleForHeapStart();
        srvGpuHandle.ptr += static_cast<SIZE_T>(srcMip) * descriptorSize;
        m_commandList->SetComputeRootDescriptorTable(0, srvGpuHandle);

        D3D12_GPU_DESCRIPTOR_HANDLE uavGpuHandle = srvUavHeap->GetGPUDescriptorHandleForHeapStart();
        uavGpuHandle.ptr += static_cast<SIZE_T>(mipLevels + dstMip) * descriptorSize;
        m_commandList->SetComputeRootDescriptorTable(1, uavGpuHandle);

        struct MipGenParams {
            uint32_t srcWidth;
            uint32_t srcHeight;
            uint32_t dstWidth;
            uint32_t dstHeight;
            uint32_t srcMipLevel;
            uint32_t padding[3];
        } params = { srcWidth, srcHeight, dstWidth, dstHeight, srcMip, {0, 0, 0} };

        m_commandList->SetComputeRoot32BitConstants(1, sizeof(MipGenParams) / 4, &params, 0);

        uint32_t dispatchX = (dstWidth + 7) / 8;
        uint32_t dispatchY = (dstHeight + 7) / 8;
        m_commandList->Dispatch(dispatchX, dispatchY, 1);

        D3D12_RESOURCE_BARRIER uavBarrier = {};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = texture;
        (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &uavBarrier);

        TransitionResource(texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, dstMip);
    }

    for (uint32_t i = 0; i < mipLevels; ++i) {
        TransitionResource(texture, D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                           i);
    }

    if (m_srvHeap && m_samplerHeap) {
        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get(), m_samplerHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 2, heaps);
    } else if (m_srvHeap) {
        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get() };
        SetDescriptorHeapsObserved(m_commandList.Get(), 1, heaps);
    }

    InvalidateBoundState();
    RetireTarget(std::move(srvUavHeap));
    MCLA_LOG_INFO("D3D12Backend: Generated {} mip levels for texture", mipLevels);
    return true;
}

bool D3D12Backend::CreatePipelineFromDxil(const std::vector<uint8_t>& vsDxil,
                                          const std::vector<uint8_t>& psDxil,
                                          const std::vector<D3D12_INPUT_ELEMENT_DESC>& inputLayout,
                                          const renderer::PipelineState& state,
                                          Microsoft::WRL::ComPtr<ID3D12PipelineState>& outPso) {
    if (vsDxil.empty() || psDxil.empty()) {
        MCLA_LOG_ERROR("D3D12Backend: CreatePipelineFromDxil: empty DXIL blob");
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = { vsDxil.data(), vsDxil.size() };
    psoDesc.PS = { psDxil.data(), psDxil.size() };
    psoDesc.InputLayout = { inputLayout.data(), static_cast<UINT>(inputLayout.size()) };
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

    for (uint32_t i = 0; i < renderer::kMaxRenderTargets; ++i) {
        if (state.targetFormats[i] != 0) {
            psoDesc.RTVFormats[i] = static_cast<DXGI_FORMAT>(state.targetFormats[i]);
        }
    }
    psoDesc.NumRenderTargets = 1;
    psoDesc.SampleDesc.Count = state.sampleCount;
    psoDesc.SampleMask = UINT_MAX;

    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;

    psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
    psoDesc.BlendState.IndependentBlendEnable = FALSE;
    for (UINT i = 0; i < 8; ++i) {
        psoDesc.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.DepthStencilState.StencilEnable = FALSE;

    HRESULT hr = m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&outPso));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: CreateGraphicsPipelineState(translated) failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    MCLA_LOG_INFO("D3D12Backend: Live pipeline created from DXIL (VS={} bytes, PS={} bytes)", vsDxil.size(), psDxil.size());
    return true;
}

bool D3D12Backend::DrawTestMeshedTriangle(uint32_t frame) {

    const float t = static_cast<float>(frame) * 0.1f;
    const float cr = (std::sin(t) + 1.0f) * 0.5f;
    const float cg = (std::sin(t + 2.0f) + 1.0f) * 0.5f;
    const float cb = (std::sin(t + 4.0f) + 1.0f) * 0.5f;

    struct TestVertex { float pos[3]; float color[4]; };
    const TestVertex vertices[4] = {
        { { -0.8f, -0.8f, 0.0f }, { cr, cg, cb, 1.0f } },
        { {  0.8f, -0.8f, 0.0f }, { cg, cb, cr, 1.0f } },
        { {  0.8f,  0.8f, 0.0f }, { cb, cr, cg, 1.0f } },
        { { -0.8f,  0.8f, 0.0f }, { cr, cb, cg, 1.0f } },
    };
    const uint16_t indices[6] = { 0, 1, 2, 0, 2, 3 };

    DynamicMeshDesc desc = {};
    desc.vertexBytes = vertices;
    desc.vertexBytesSize = sizeof(vertices);
    desc.vertexStride = sizeof(TestVertex);
    desc.vertexCount = 4;
    desc.indexed = true;
    desc.indexFormat = DXGI_FORMAT_R16_UINT;
    desc.indexCount = 6;

    const ResourceKey ibKey = { ResourceKind::Buffer, 0 ,
                                sizeof(indices), DXGI_FORMAT_R16_UINT, 1 };
    ResourceEntry ibEntry;
    if (m_resourceCache.Find(ibKey, ibEntry)) {
        desc.cachedIndexGpu = ibEntry.handle;
        desc.cachedIndexBytesSize = sizeof(indices);
        m_stats.cacheHits++;
    } else {

        desc.indexBytes = indices;
        desc.indexBytesSize = sizeof(indices);
        m_stats.cacheMisses++;
    }

    const bool ok = DrawDynamicMeshWithPipeline(desc, m_testPipeline.Get());
    if (frame <= 3) {
        MCLA_LOG_INFO("D3D12Backend: DrawTestMeshedTriangle frame={} present_hr=0x{:08X}",
                    frame, static_cast<uint32_t>(m_lastPresentHr));
    }
    return ok;
}

bool D3D12Backend::DrawDynamicMesh(const DynamicMeshDesc& desc) {
    (void)desc;
    const uint64_t n = ++m_noPipelineBypassRefusals;
    if (ShouldLogRefusal(n)) {
        MCLA_LOG_WARN("D3D12Backend: DrawDynamicMesh refused #{} -- F-653: this "
                      "entry no longer resolves to the test PSO. A draw with no "
                      "pipeline is a refusal, not a substitution. Callers that "
                      "want the test PSO must pass it explicitly; guest draws must "
                      "pass a cache PSO.",
                      n);
    }
    return false;
}

void D3D12Backend::RecordSilentDrawReturn(const char* gate, uint32_t a,
                                          uint32_t b, uint32_t c) {
    const uint64_t n = ++m_silentDrawReturns;
    if (!ShouldLogRefusal(n)) {
        return;
    }
    MCLA_LOG_INFO("D3D12-DRAW-RETURN #{} gate={} a={} b={} c={} returned=false -- "
                  "a/b/c are the refusing gate's own inputs, copied verbatim at the "
                  "call site and not interpreted; device-not-initialised passes "
                  "none (0 where meaningless), no-vertex-data passes "
                  "(vertexBytes!=0, vertexBytesSize, vertexCount), no-index-data "
                  "passes (indexed, indexBytesSize, indexCount). Counted on every "
                  "refusal, printed for the first 8 and every 200th.",
                  n, gate, a, b, c);
}

static bool s_drawIssuedOnList = false;

uint64_t D3D12Backend::HashConstantBank(const void* guestBytes, uint32_t guestSize) {

    constexpr uint64_t kOffset = 14695981039346656037ull;
    constexpr uint64_t kPrime = 1099511628211ull;
    constexpr size_t kBank = 4096;
    uint64_t h = kOffset;
    const uint8_t* p = static_cast<const uint8_t*>(guestBytes);
    const size_t avail = (p && guestSize > 0) ? (std::min<size_t>(guestSize, kBank)) : 0;

    static const bool s_fast = !MclaEnvFlagOn("MCLA_NO_FASTBANKHASH");
    if (s_fast) {
        alignas(8) uint8_t pad[kBank];
        const uint8_t* src = p;
        if (avail != kBank) {
            if (avail) std::memcpy(pad, p, avail);
            std::memset(pad + avail, 0, kBank - avail);
            src = pad;
        }
        uint64_t l[4] = {kOffset, kOffset ^ 0x9E3779B97F4A7C15ull, kOffset ^ 0xBF58476D1CE4E5B9ull, kOffset ^ 0x94D049BB133111EBull};
        for (size_t i = 0; i < kBank; i += 32) {
            for (size_t k = 0; k < 4; ++k) {
                uint64_t w;
                std::memcpy(&w, src + i + k * 8, 8);
                l[k] = (l[k] ^ w) * kPrime;
                l[k] ^= l[k] >> 29;
            }
        }
        for (size_t k = 0; k < 4; ++k) { h = (h ^ l[k]) * kPrime; h ^= h >> 29; }
        return h;
    }

    if (avail == kBank) {
        for (size_t i = 0; i < kBank; i += 8) {
            uint64_t w;
            std::memcpy(&w, p + i, 8);
            h = (h ^ w) * kPrime;
            h ^= h >> 29;
        }
        return h;
    }
    alignas(8) uint8_t buf[kBank];
    if (avail) std::memcpy(buf, p, avail);
    std::memset(buf + avail, 0, kBank - avail);
    for (size_t i = 0; i < kBank; i += 8) {
        uint64_t w;
        std::memcpy(&w, buf + i, 8);
        h = (h ^ w) * kPrime;
        h ^= h >> 29;
    }
    return h;
}

static uint64_t FnvaBankHash4096(const void* guestBytes, uint32_t guestSize) {

    constexpr size_t kBank = 4096;
    static const bool s_noBankMemo = MclaEnvFlagOn("MCLA_TEMP_NO_CBCACHE");
    if (s_noBankMemo || !guestBytes || guestSize < kBank) return D3D12Backend::HashConstantBank(guestBytes, guestSize);
    struct Entry { const void* key = nullptr; uint64_t hash = 0; alignas(64) uint8_t bytes[kBank]; };
    static thread_local Entry tab[4];
    static thread_local uint32_t next = 0;
    for (Entry& e : tab) {
        if (e.key == guestBytes && std::memcmp(e.bytes, guestBytes, kBank) == 0) return e.hash;
    }
    Entry* slot = nullptr;
    for (Entry& e : tab) if (e.key == guestBytes) { slot = &e; break; }
    if (!slot) slot = &tab[next++ & 3u];
    slot->hash = D3D12Backend::HashConstantBank(guestBytes, guestSize);
    std::memcpy(slot->bytes, guestBytes, kBank);
    slot->key = guestBytes;
    return slot->hash;
}

uint64_t D3D12Backend::HashConstantBankMemo(const void* guestBytes, uint32_t guestSize) {
    return FnvaBankHash4096(guestBytes, guestSize);
}

struct ConstBankCacheEntry {
    bool valid = false;
    uint64_t frameIndex = UINT64_MAX;
    uint64_t hash = 0;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    renderer::ConstantBankPack pack{};
    bool zeroPath = false;
    std::array<uint8_t, 4096> cpuBytes{};
};

struct ConstBankEntry {
    bool valid = false;
    uint64_t frameIndex = UINT64_MAX;
    uint64_t hash = 0;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    renderer::ConstantBankPack pack{};
    bool zeroPath = false;
};
static constexpr uint32_t kConstBankTableSize = 256;
static constexpr uint32_t kConstBankTableMaxSize = 2048;
static ConstBankEntry s_cbBankTable[kConstBankTableMaxSize]{};
static ConstBankEntry s_psBankTable[kConstBankTableMaxSize]{};

static uint32_t ConstBankTableMask() {
    static const uint32_t m = [] {
        const char* e = std::getenv("MCLA_CB_TABLE_SLOTS");
        const unsigned long n = e ? std::strtoul(e, nullptr, 10) : 0ul;
        if (n < 16ul || (n & (n - 1ul)) != 0ul) return kConstBankTableSize - 1u;
        return static_cast<uint32_t>((n > kConstBankTableMaxSize ? kConstBankTableMaxSize : n) - 1ul);
    }();
    return m;
}

static ConstBankCacheEntry s_cbBankCache{};
static ConstBankCacheEntry s_psBankCache{};

static bool s_viewportValid = false;
static D3D12_VIEWPORT s_lastViewport{};
static D3D12_RECT s_lastScissor{};

static void InvalidateDrawCaches() {
    InvalidateBoundState();
    s_cbBankCache = ConstBankCacheEntry{};
    s_psBankCache = ConstBankCacheEntry{};
    std::memset(s_cbBankTable, 0, sizeof(ConstBankEntry) * (ConstBankTableMask() + 1u));
    std::memset(s_psBankTable, 0, sizeof(ConstBankEntry) * (ConstBankTableMask() + 1u));
    s_viewportValid = false;
    s_lastViewport = D3D12_VIEWPORT{};
    s_lastScissor = D3D12_RECT{};
}

static float GuestDepthClearToFloat(uint32_t depthClear, uint32_t depthInfo) {
    const uint32_t d = depthClear >> 8;
    if (((depthInfo >> 16) & 1u) == 0u) return static_cast<float>(d) / 16777215.0f;
    if (!d) return 0.0f;
    uint32_t mantissa = d & 0xFFFFFu, exponent = d >> 20;
    if (!exponent) {
        uint32_t lz = 0;
        while (!(mantissa & 0x100000u)) { mantissa <<= 1; ++lz; }
        exponent = uint32_t(1 - int32_t(lz));
        mantissa &= 0xFFFFFu;
    }
    const uint32_t bits = ((exponent + 112u) << 23) | (mantissa << 3);
    float f; std::memcpy(&f, &bits, 4);
    return std::clamp(f, 0.0f, 1.0f);
}

static uint64_t BmpEvery() {
    static const uint64_t s = [] { const char* e = std::getenv("MCLA_BMP_EVERY"); const uint64_t v = e ? std::strtoull(e, nullptr, 10) : 0; return v ? v : 25ull; }();
    return s;
}

static uint64_t BmpEveryMs() {
    static const uint64_t s = [] {
        const char* e = std::getenv("MCLA_BMP_EVERY_MS");
        return e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    return s;
}

static uint64_t BmpSkip() {
    static const uint64_t s = [] {
        const char* e = std::getenv("MCLA_BMP_SKIP");
        return e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    return s;
}

static float DrawPathClearValue() { return mcla::gnh::LastGuestZClear(); }
static float MirrorDepth(float v) { return DepthCompareMirrored() ? 1.0f - v : v; }

static bool StdZShadowFixEnabled() {
    static const bool s_enabled = []() {
        const char* e = std::getenv("MCLA_NO_STDZ_SHADOW_FIX");
        return !(e && e[0] == '1');
    }();
    return s_enabled;
}

static float DrawClearForDesc(bool valid, uint32_t depthClear, uint32_t depthInfo) {
    if (!valid) return DrawPathClearValue();
    const float v = GuestDepthClearToFloat(depthClear, depthInfo);
    return (std::isfinite(v) && v >= 0.0f && v <= 1.0f) ? v : DrawPathClearValue();
}

static uint32_t BmpMax() {
    static const uint32_t s = [] { const char* e = std::getenv("MCLA_BMP_MAX"); const unsigned long v = e ? std::strtoul(e, nullptr, 10) : 0; return v ? static_cast<uint32_t>(v) : 24u; }();
    return s;
}

static bool ViewportEquals(const D3D12_VIEWPORT& a, const D3D12_VIEWPORT& b) {
    return a.TopLeftX == b.TopLeftX && a.TopLeftY == b.TopLeftY && a.Width == b.Width &&
           a.Height == b.Height && a.MinDepth == b.MinDepth && a.MaxDepth == b.MaxDepth;
}

static bool ScissorEquals(const D3D12_RECT& a, const D3D12_RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

static void ComputeDrawViewportAndScissor(bool intoGuestRt, uint32_t targetW, uint32_t targetH,
                                          const D3D12Backend::DynamicMeshDesc& desc,
                                          const D3D12Backend::GraphicsSettings& gs,
                                          uint32_t bbW, uint32_t bbH,
                                          const D3D12_VIEWPORT& aspectVp,
                                          D3D12_VIEWPORT& viewport, D3D12_RECT& scissor) {
    if (intoGuestRt) {
        viewport = { 0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f };
        scissor = { 0, 0, static_cast<LONG>(targetW), static_cast<LONG>(targetH) };
        if (desc.guestVpValid) {
            viewport = { desc.guestVpX, desc.guestVpY, desc.guestVpW, desc.guestVpH, desc.guestVpMinZ, desc.guestVpMaxZ };
            scissor.left = std::max<LONG>(0, static_cast<LONG>(desc.guestVpX));
            scissor.top = std::max<LONG>(0, static_cast<LONG>(desc.guestVpY));
            scissor.right = std::min<LONG>(static_cast<LONG>(targetW), static_cast<LONG>(desc.guestVpX + desc.guestVpW));
            scissor.bottom = std::min<LONG>(static_cast<LONG>(targetH), static_cast<LONG>(desc.guestVpY + desc.guestVpH));
            if (scissor.right <= scissor.left || scissor.bottom <= scissor.top)
                scissor = { 0, 0, static_cast<LONG>(targetW), static_cast<LONG>(targetH) };
        } else if (desc.clipExtW && desc.clipExtH) {
            viewport = { 0.0f, 0.0f, static_cast<float>(desc.clipExtW), static_cast<float>(desc.clipExtH), 0.0f, 1.0f };
        }
        if (desc.winScissorValid) {
            D3D12_RECT w = scissor;
            w.left = std::max(w.left, static_cast<LONG>(desc.winScissorL));
            w.top = std::max(w.top, static_cast<LONG>(desc.winScissorT));
            w.right = std::min(w.right, static_cast<LONG>(desc.winScissorR));
            w.bottom = std::min(w.bottom, static_cast<LONG>(desc.winScissorB));
            if (w.right > w.left && w.bottom > w.top) scissor = w;
        }

        if (const LONG S = static_cast<LONG>(RenderScale()); S > 1) {
            viewport.TopLeftX *= S; viewport.TopLeftY *= S; viewport.Width *= S; viewport.Height *= S;
            scissor.left *= S; scissor.top *= S; scissor.right *= S; scissor.bottom *= S;
        }
    } else if (gs.aspectCorrection) {
        viewport = aspectVp;
        scissor.left = static_cast<LONG>(viewport.TopLeftX);
        scissor.top = static_cast<LONG>(viewport.TopLeftY);
        scissor.right = static_cast<LONG>(viewport.TopLeftX + viewport.Width);
        scissor.bottom = static_cast<LONG>(viewport.TopLeftY + viewport.Height);
    } else {
        viewport = { 0.0f, 0.0f, static_cast<float>(bbW), static_cast<float>(bbH), 0.0f, 1.0f };
        scissor = { 0, 0, static_cast<LONG>(bbW), static_cast<LONG>(bbH) };
    }
}

static bool BindOrUploadConstantBanks(D3D12Backend& be, const D3D12Backend::DynamicMeshDesc& desc,
                                      uint64_t cbHash, uint64_t psHash,
                                      ID3D12GraphicsCommandList* cl,
                                      D3D12Backend::DrawRecorder* rec,
                                      uint64_t frameIndex, bool hasUploadMap,
                                      bool intoGuestRt, bool hasActiveRt,
                                      bool emitMainLogsAndProbes,
                                      uint32_t* constBankDrawsMainOut,
                                      uint64_t psProgHash = 0) {
    static const bool s_noCbHoist = [] { const char* e = std::getenv("MCLA_NO_CB_HOIST"); const char* e2 = std::getenv("MCLA_TEMP_NO_CBCACHE"); return (e && e[0] == '1') || (e2 && e2[0] == '1'); }();
    static const bool s_noCbTable = MclaEnvFlagOn("MCLA_NO_CB_TABLE");
    bool& cbValidRef = rec ? rec->cbValid : s_cbBankCache.valid;
    uint64_t& cbFrameRef = rec ? rec->cbFrameIndex : s_cbBankCache.frameIndex;
    uint64_t& cbHashRef = rec ? rec->cbHash : s_cbBankCache.hash;
    D3D12_GPU_VIRTUAL_ADDRESS& cbGpuRef = rec ? rec->cbGpu : s_cbBankCache.gpu;
    renderer::ConstantBankPack& cbPackRef = rec ? rec->cbPack : s_cbBankCache.pack;

    bool& psValidRef = rec ? rec->psValid : s_psBankCache.valid;
    uint64_t& psFrameRef = rec ? rec->psFrameIndex : s_psBankCache.frameIndex;
    uint64_t& psHashRef = rec ? rec->psHash : s_psBankCache.hash;
    D3D12_GPU_VIRTUAL_ADDRESS& psGpuRef = rec ? rec->psGpu : s_psBankCache.gpu;
    bool& psZeroRef = rec ? rec->psZeroPath : s_psBankCache.zeroPath;

    const uint32_t cbSlot = static_cast<uint32_t>((cbHash ^ (cbHash >> 16)) & ConstBankTableMask());
    const uint32_t psSlot = static_cast<uint32_t>((psHash ^ (psHash >> 16)) & ConstBankTableMask());

    bool cbHit = !s_noCbHoist && (cbValidRef &&
                        cbFrameRef == frameIndex &&
                        cbHashRef == cbHash && cbGpuRef != 0 &&
                        hasUploadMap);
    if (!cbHit && !s_noCbHoist && !s_noCbTable && !rec && hasUploadMap) {
        const ConstBankEntry& ent = s_cbBankTable[cbSlot];
        if (ent.valid && ent.frameIndex == frameIndex && ent.hash == cbHash && ent.gpu != 0) {
            cbGpuRef = ent.gpu;
            cbPackRef = ent.pack;
            cbHashRef = cbHash;
            cbFrameRef = frameIndex;
            cbValidRef = true;
            cbHit = true;
            s_cbTableHits.fetch_add(1, std::memory_order_relaxed);
        }
    }

    bool psHit = !s_noCbHoist && (psValidRef &&
                        psFrameRef == frameIndex &&
                        psHashRef == psHash && psGpuRef != 0 &&
                        hasUploadMap);
    if (!psHit && !s_noCbHoist && !s_noCbTable && !rec && hasUploadMap) {
        const ConstBankEntry& ent = s_psBankTable[psSlot];
        if (ent.valid && ent.frameIndex == frameIndex && ent.hash == psHash && ent.gpu != 0) {
            psGpuRef = ent.gpu;
            psHashRef = psHash;
            psFrameRef = frameIndex;
            psZeroRef = ent.zeroPath;
            psValidRef = true;
            psHit = true;
            s_cbTableHits.fetch_add(1, std::memory_order_relaxed);
        }
    }
    D3D12_GPU_VIRTUAL_ADDRESS cbGpu = 0;
    uint8_t* cbDst = nullptr;
    renderer::ConstantBankPack pack{};
    if (cbHit) {
        cbGpu = cbGpuRef;
        pack = cbPackRef;
    } else {
        cbDst = rec ? be.MapUpload(renderer::kShaderConstantBankBytes, 256, cbGpu, *rec)
                    : be.MapUpload(renderer::kShaderConstantBankBytes, 256, cbGpu);
        if (cbDst) {
            if (desc.guestConstBytes != nullptr && desc.guestConstBytesSize > 0) {
                pack = renderer::PackXenosConstantBank(
                    static_cast<const uint8_t*>(desc.guestConstBytes),
                    desc.guestConstBytesSize, cbDst, renderer::kShaderConstantBankBytes);
            } else {
                std::memset(cbDst, 0, renderer::kShaderConstantBankBytes);
            }
        }
    }
    if (!cbHit && !cbDst) {
        return false;
    }

    if (!cbHit && cbDst) {
        cbValidRef = true;
        cbFrameRef = frameIndex;
        cbHashRef = cbHash;
        cbGpuRef = cbGpu;
        cbPackRef = pack;
        if (!rec && !s_noCbTable) {
            ConstBankEntry& ent = s_cbBankTable[cbSlot];
            ent.valid = true;
            ent.frameIndex = frameIndex;
            ent.hash = cbHash;
            ent.gpu = cbGpu;
            ent.pack = pack;
            ent.zeroPath = false;
        }
        s_cbTableUploads.fetch_add(1, std::memory_order_relaxed);
    }
    if (rec) {
        ++rec->constBankDraws;
    } else if (constBankDrawsMainOut) {
        const uint32_t n = ++(*constBankDrawsMainOut);
        if (emitMainLogsAndProbes && (n <= 8 || (n % 200) == 0)) {
            MCLA_LOG_DEBUG(
                "CONST-BANK #{} src={} regs={} guestBytes={} zeroFilled={} "
                "truncated={} ok={}",
                n, desc.guestConstBytes != nullptr ? "guest" : "ZEROS",
                pack.registersPacked, desc.guestConstBytesSize,
                pack.zeroFilledBytes, pack.truncated ? 1 : 0, pack.ok ? 1 : 0);
            if (n == 1 && pack.ok && pack.registersPacked > 12 && cbDst) {
                float c[16];
                std::memcpy(c, cbDst + 8u * 16u, sizeof(c));
                MCLA_LOG_DEBUG(
                    "CONST-BANK-VALUES #1 "
                    "c8 =({:.4f},{:.4f},{:.4f},{:.4f}) "
                    "c9 =({:.4f},{:.4f},{:.4f},{:.4f}) "
                    "c10=({:.4f},{:.4f},{:.4f},{:.4f}) "
                    "c11=({:.4f},{:.4f},{:.4f},{:.4f})",
                    c[0],c[1],c[2],c[3], c[4],c[5],c[6],c[7],
                    c[8],c[9],c[10],c[11], c[12],c[13],c[14],c[15]);
            }
        }
    }

    D3D12_GPU_VIRTUAL_ADDRESS psGpu = 0;
    uint8_t* psDst = nullptr;
    bool psHaveGpu = false;
    static std::atomic<uint32_t> s_psZero{0};
    if (psHit) {
        psGpu = psGpuRef;
        psHaveGpu = true;
        if (psZeroRef) {
            const uint32_t z = s_psZero.fetch_add(1) + 1;
            if (z <= 4 || (z % 1000u) == 0u)
                MCLA_LOG_ERROR("F932-PS-BANK-ZERO #{} (no pixel bank from the producer)", z);
        }
    } else {
        psDst = rec ? be.MapUpload(renderer::kShaderConstantBankBytes, 256, psGpu, *rec)
                    : be.MapUpload(renderer::kShaderConstantBankBytes, 256, psGpu);
        if (psDst) {
            bool zeroPath = false;
            if (desc.guestPsConstBytes != nullptr && desc.guestPsConstBytesSize > 0) {
                (void)renderer::PackXenosConstantBank(
                    static_cast<const uint8_t*>(desc.guestPsConstBytes),
                    desc.guestPsConstBytesSize, psDst, renderer::kShaderConstantBankBytes);

                static const uint64_t s_rawPsProg = [] {
                    const char* e = std::getenv("MCLA_DUMP_PS_BANK_PROG");
                    return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
                }();
                static std::atomic<uint32_t> s_rawN{0};
                if (s_rawPsProg != 0 && psProgHash == s_rawPsProg && s_rawN.load() < 4) {
                    char rfn[160];
                    std::snprintf(rfn, sizeof rfn, "psbank/RAW_%02u_%016llX.bin",
                                  s_rawN.load(), (unsigned long long)psProgHash);
                    if (std::FILE* f = std::fopen(rfn, "wb")) {
                        std::fwrite(desc.guestPsConstBytes, 1,
                                    desc.guestPsConstBytesSize, f);
                        std::fclose(f);
                        s_rawN.fetch_add(1);
                    }
                }
            }

            {
                static const bool s_dumpPsBank = MclaEnvFlagOn("MCLA_DUMP_PS_BANK");
                static std::atomic<uint32_t> s_psDumpN{0};
                const uint32_t psDumpN = s_psDumpN.load(std::memory_order_relaxed);
                static const uint64_t s_dumpPsProg = [] {
                    const char* e = std::getenv("MCLA_DUMP_PS_BANK_PROG");
                    return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
                }();
                if (s_dumpPsBank && psDst != nullptr &&
                    ((s_dumpPsProg != 0 && psProgHash == s_dumpPsProg) ||
                     (s_dumpPsProg == 0 && g_moviePhase.load(std::memory_order_relaxed))) &&
                    psDumpN < 64) {
                    std::error_code ec; std::filesystem::create_directories("psbank", ec);
                    char fn[160];
                    std::snprintf(fn, sizeof fn, "psbank/bank_%02u_%016llX.bin",
                                  psDumpN, (unsigned long long)psHash);
                    if (std::FILE* f = std::fopen(fn, "wb")) {
                        std::fwrite(psDst, 1, renderer::kShaderConstantBankBytes, f);
                        std::fclose(f);
                        s_psDumpN.fetch_add(1);
                        MCLA_LOG_WARN("DUMP-PSBANK n={} bankHash={:016X} bytes={} guestSrc={}",
                                      psDumpN, psHash, renderer::kShaderConstantBankBytes,
                                      desc.guestPsConstBytesSize);
                    }
                }
            }
            if (desc.guestPsConstBytes == nullptr || desc.guestPsConstBytesSize == 0) {
                std::memset(psDst, 0, renderer::kShaderConstantBankBytes);
                zeroPath = true;
                const uint32_t z = s_psZero.fetch_add(1) + 1;
                if (z <= 4 || (z % 1000u) == 0u)
                    MCLA_LOG_ERROR("F932-PS-BANK-ZERO #{} (no pixel bank from the producer)", z);
            }
            if (emitMainLogsAndProbes && intoGuestRt && hasActiveRt && !zeroPath) {
                static std::atomic<uint32_t> s_pc{0};
                const uint32_t q = s_pc.fetch_add(1) + 1;
                if (q <= 24 || (q % 2000) == 0) {
                    const float* f = reinterpret_cast<const float*>(psDst);
                    uint32_t nzc = 0;
                    for (uint32_t k = 0; k < 256; ++k) nzc += (f[k*4]!=0.f||f[k*4+1]!=0.f||f[k*4+2]!=0.f||f[k*4+3]!=0.f);
                    MCLA_LOG_WARN("TEMP-PS-CONST-PROBE #{} nonZeroRegs={}/256 c0=({:.3f},{:.3f},{:.3f},{:.3f}) c1=({:.3f},{:.3f},{:.3f},{:.3f}) c2=({:.3f},{:.3f},{:.3f},{:.3f}) c3=({:.3f},{:.3f},{:.3f},{:.3f}) c15=({:.3f},{:.3f},{:.3f},{:.3f})",
                        q, nzc, f[0],f[1],f[2],f[3], f[4],f[5],f[6],f[7], f[8],f[9],f[10],f[11], f[12],f[13],f[14],f[15], f[60],f[61],f[62],f[63]);
                }
            }
            psHaveGpu = true;
            psValidRef = true;
            psFrameRef = frameIndex;
            psHashRef = psHash;
            psGpuRef = psGpu;
            psZeroRef = zeroPath;
            if (!rec && !s_noCbTable) {
                ConstBankEntry& ent = s_psBankTable[psSlot];
                ent.valid = true;
                ent.frameIndex = frameIndex;
                ent.hash = psHash;
                ent.gpu = psGpu;
                ent.pack = {};
                ent.zeroPath = zeroPath;
            }
            s_cbTableUploads.fetch_add(1, std::memory_order_relaxed);

            static const bool s_dumpPsBankSnap = MclaEnvFlagOn("MCLA_DUMP_PS_BANK");
            if (s_dumpPsBankSnap && psDst != nullptr) {
                uint8_t* snap = rec ? rec->psCpuBytes.data() : s_psBankCache.cpuBytes.data();
                std::memcpy(snap, psDst, renderer::kShaderConstantBankBytes);
            }
        }
    }

    {
        static const uint64_t s_dumpPsProg2 = [] {
            const char* e = std::getenv("MCLA_DUMP_PS_BANK_PROG");
            return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
        }();
        static const bool s_dumpPsBank2 = MclaEnvFlagOn("MCLA_DUMP_PS_BANK");
        static std::atomic<uint32_t> s_psDumpN2{0};
        static std::atomic<uint32_t> s_psProgLog{0};
        if (s_dumpPsBank2 && g_moviePhase.load(std::memory_order_relaxed) &&
            (s_psProgLog.fetch_add(1) % 500) == 0) {
            MCLA_LOG_WARN("PSPROG-OBSERVE prog={:016X} bankHash={:016X}", psProgHash, psHash);
        }
        if (s_dumpPsBank2 && s_dumpPsProg2 != 0 && psProgHash == s_dumpPsProg2 &&
            psHaveGpu && s_psDumpN2.load(std::memory_order_relaxed) < 8) {

            static std::array<uint8_t, 4096> s_targetBank{};
            s_targetBank = (rec ? rec->psCpuBytes : s_psBankCache.cpuBytes);
            char fn[160];
            std::snprintf(fn, sizeof fn, "psbank/PROG_%02u_%016llX.bin",
                          s_psDumpN2.load(std::memory_order_relaxed),
                          (unsigned long long)psProgHash);
            if (std::FILE* f = std::fopen(fn, "wb")) {
                std::fwrite(s_targetBank.data(), 1, renderer::kShaderConstantBankBytes, f);
                std::fclose(f);
                const uint32_t n = s_psDumpN2.fetch_add(1) + 1;
                MCLA_LOG_WARN("DUMP-PROGBANK n={} prog={:016X} bankHash={:016X} zeroPath={}",
                              n, psProgHash, psHash, psZeroRef);
            }
        }
    }

    static const bool s_noRootCbvCache = MclaEnvFlagOn("MCLA_NO_ROOT_CBV_CACHE");
    D3D12_GPU_VIRTUAL_ADDRESS& boundCbGpuRef = rec ? rec->boundCbGpu : s_boundCbGpu;
    D3D12_GPU_VIRTUAL_ADDRESS& boundPsGpuRef = rec ? rec->boundPsGpu : s_boundPsGpu;

    if (!desc.usePrecompiledPipeline) {
        if (s_noRootCbvCache || boundCbGpuRef != cbGpu) {
            cl->SetGraphicsRootConstantBufferView(2, cbGpu);
            boundCbGpuRef = cbGpu;
        }
        if (psHaveGpu && (s_noRootCbvCache || boundPsGpuRef != psGpu)) {
            cl->SetGraphicsRootConstantBufferView(3, psGpu);
            boundPsGpuRef = psGpu;
        }
    } else {
        be.BindPrecompiledDrawResources(cl);
        cl->SetGraphicsRootConstantBufferView(4, cbGpu);
        cl->SetGraphicsRootConstantBufferView(5, psHaveGpu ? psGpu : cbGpu);
        boundCbGpuRef = 0;
        boundPsGpuRef = 0;
    }
    return true;
}

std::atomic<uint64_t> g_dcCapBytes{0};
static const char* const kDcNames[10] = {"lock","fencewait","upload","beginframe","rt","viewport+ia","const","pso+state","texbind","draw+tail"};
static std::atomic<int64_t> g_dcFrameNs[10]{};
static void DcMark(int i) {
    if (!TempPerfStagesEnabled()) return;
    const int64_t now = DcNowNs();
    const int64_t elapsed = now - g_dcLast;
    g_dcLast = now;
    g_dcAcc[i] += elapsed;
    if (g_dcFrameEnabled) g_dcFrameNs[i].fetch_add(elapsed, std::memory_order_relaxed);
}

std::string TempDcFrameRow(bool slow) {
    if (!g_dcFrameEnabled) return {};
    std::string row;
    if (slow) row = " drawCpu[";
    for (size_t i = 0; i < std::size(kDcNames); ++i) {
        const int64_t elapsed = g_dcFrameNs[i].exchange(0, std::memory_order_relaxed);
        if (slow) {
            if (i != 0) row += ' ';
            row += std::string(kDcNames[i]) + '=' + std::to_string(elapsed / 1000) + "us";
        }
    }
    if (slow) row += ']';
    constexpr const char* bindNames[] = {"resolve", "commit", "importInsideResolve", "sampler", "root",
                                         "textureResource", "uploadSetup", "uploadFill", "copyCommands",
                                         "allocationInfo", "heapRange", "heapCreateInsideRange", "placedTexture", "committedTexture"};
    static_assert(std::size(bindNames) == std::size(g_bindFrameNs));
    if (slow) row += " bindCpu[";
    for (size_t i = 0; i < std::size(bindNames); ++i) {
        const int64_t elapsed = g_bindFrameNs[i].exchange(0, std::memory_order_relaxed);
        if (slow) {
            if (i != 0) row += ' ';
            row += std::string(bindNames[i]) + '=' + std::to_string(elapsed / 1000) + "us";
        }
    }
    if (slow) row += ']';
    return row;
}
std::string TempDcTimersRow() {
    std::string r = "tb[bind=" + std::to_string(g_tbAcc[0] / 1000) + "us resolve=" + std::to_string(g_tbAcc[1] / 1000) +
        "us commit=" + std::to_string(g_tbAcc[2] / 1000) + "us sampler=" + std::to_string(g_tbAcc[3] / 1000) +
        "us decoded=" + std::to_string(g_tbAcc[4] / 1000) + "us memoHit=" + std::to_string(g_tbAcc[5]) +
        " memoMiss=" + std::to_string(g_tbAcc[6]) + " missWhy=" + std::to_string(g_tbMissWhy[0]) + "/" + std::to_string(g_tbMissWhy[1]) + "/" +
        std::to_string(g_tbMissWhy[2]) + "/" + std::to_string(g_tbMissWhy[3]) + "/" + std::to_string(g_tbMissWhy[4]) + "] dc[";
    for (auto& v : g_tbMissWhy) v = 0;
    for (auto& v : g_tbAcc) v = 0;
    for (int i = 0; i < 10; ++i) { r += std::string(kDcNames[i]) + "=" + std::to_string(g_dcAcc[i] / 1000) + "us "; g_dcAcc[i] = 0; }
    r += "texMiss=" + std::to_string(g_dcMiss) + "/" + std::to_string(g_dcMissBytes) + "B/" + std::to_string(g_dcMissNs / 1000000) + "ms hash=" + std::to_string(g_dcHashBytes) + "B/" + std::to_string(g_dcHashNs / 1000000) + "ms afterId=" + std::to_string(g_dcExpandNs / 1000000) + "ms ";
    r += "uploadLayout=" + std::to_string(g_uploadLayoutHits.exchange(0, std::memory_order_relaxed)) +
         "/" + std::to_string(g_uploadLayoutMisses.exchange(0, std::memory_order_relaxed)) + " ";
    if (g_dcCache) { const auto st = g_dcCache->Stats(); r += "cache[entries=" + std::to_string(st.entries) + " resMB=" + std::to_string(st.residentBytes >> 20) + " evict=" + std::to_string(st.evictions) + " pinSkip=" + std::to_string(st.pinnedSkips) + " budgetRej=" + std::to_string(st.budgetRejects) + " hits=" + std::to_string(st.hits) + " lookups=" + std::to_string(st.lookups) + "] "; }
    r += "missNew/Same/Changed=" + std::to_string(g_dcMissNew) + "/" + std::to_string(g_dcMissSame) + "/" + std::to_string(g_dcMissChanged) + " ";
    g_dcMissNew = g_dcMissSame = g_dcMissChanged = 0;
    g_dcMiss = g_dcMissBytes = g_dcHashBytes = 0; g_dcMissNs = g_dcHashNs = g_dcExpandNs = 0;
    r += "upBytes=" + std::to_string(g_dcUpBytes.exchange(0)) + " capBytes=" + std::to_string(g_dcCapBytes.exchange(0)) +
         " barriers=" + std::to_string(g_dcBarriers.exchange(0)) + " srvCreates=" + std::to_string(g_dcSrv.exchange(0)) +
         " draws=" + std::to_string(g_dcDraws.exchange(0)) + " dropped=" + std::to_string(g_dcDropped.exchange(0)) + "]";
    return r;
}
static uint32_t GuestPassHeight(const D3D12Backend::DynamicMeshDesc& desc) {
    const uint32_t rawBottom = (desc.rtScissorBr >> 16) & 0x7FFFu;
    if (rawBottom > 0 && rawBottom <= 4096u) return rawBottom;
    if ((desc.rtSurfaceInfo & 0x3FFFu) == 1040u && (desc.rtColorInfo & 0x7FFu) == 0u &&
        desc.winScissorValid && desc.winScissorL == 0 && desc.winScissorT == 0 &&
        desc.winScissorR == 1024 && desc.winScissorB == 1024) return 1024u;
    return 720u;
}

void D3D12Backend::ComputeGuestPassKeys(const DynamicMeshDesc& desc,
                                        uint64_t& outRtKey, uint64_t& outDsKey,
                                        uint32_t& outGuestH) const {
    static const int s_directScanout = [] {
        const char* e = std::getenv("MCLA_DIRECT_BACKBUFFER");
        return (e && e[0] == '1') ? 1 : 0;
    }();
    outRtKey = 0;
    outDsKey = 0;
    outGuestH = 0;
    if (s_directScanout == 1 || !desc.hasRt) return;
    const uint32_t guestW = desc.rtSurfaceInfo & 0x3FFFu;
    const uint32_t msaa = (desc.rtSurfaceInfo >> 16) & 3u;
    const uint32_t guestH = GuestPassHeight(desc);
    outGuestH = guestH;
    outDsKey = (1ull << 62) | (uint64_t(desc.rtDepthInfo & 0x7FFu) << 32) |
               (uint64_t(guestW) << 16) | ((desc.rtDepthInfo >> 16) & 1u);
    if (desc.rtCount == 0 || desc.rtActiveMask == 0) {
        outRtKey = (1ull << 61);
        return;
    }
    const uint32_t guestColorFormat = (desc.rtColorInfo >> 16) & 0xFu;
    const uint32_t guestDxgiRaw = MapXenosColorFormatToDxgi(guestColorFormat);
    const DXGI_FORMAT guestDxgi = static_cast<DXGI_FORMAT>(guestDxgiRaw);
    if (guestW == 0 || guestDxgi == DXGI_FORMAT_UNKNOWN) {
        return;
    }
    uint64_t k = (1ull << 62) | (uint64_t(desc.rtColorInfo & 0x7FFu) << 32) |
                 (uint64_t(guestW) << 16) | (uint64_t(msaa) << 8) |
                 uint64_t(guestDxgiRaw & 0xFFu);
    if (desc.rtCount > 1u || desc.rtActiveMask != 1u) {
        uint64_t mrtHash = 14695981039346656037ull;
        auto mix = [&](uint64_t v) { mrtHash ^= v; mrtHash *= 1099511628211ull; };
        mix(desc.rtCount);
        mix(desc.rtActiveMask);
        for (uint32_t i = 0; i < 4u; ++i) {
            if (desc.rtActiveMask & (1u << i)) mix(desc.rtColorInfoMrt[i]);
        }
        k ^= (mrtHash & 0x00FFFFFFFFFFFFFFull);
    }
    outRtKey = k;
}

void D3D12Backend::ResolveGuestPassTargets(const DynamicMeshDesc& desc, ID3D12GraphicsCommandList* cl,
                                           uint32_t overrideMinH, GuestPassTargets& out) {
    out = GuestPassTargets{};
    m_drawsIntoGuestRt = false;
    m_hadBackBufferDraw = false;

    static const bool s_noPassMemo = MclaEnvFlagOn("MCLA_NO_PASS_MEMO");
    static const int s_directScanout = [] {
        const char* e = std::getenv("MCLA_DIRECT_BACKBUFFER");
        return (e && e[0] == '1') ? 1 : 0;
    }();

    const uint8_t effectiveRtCount = (desc.hasRt && desc.rtCount <= 4u) ? desc.rtCount : 1u;
    const uint8_t effectiveMask = desc.hasRt ? desc.rtActiveMask : 1u;
    const uint64_t passEpoch = m_rtPassEpoch.load(std::memory_order_acquire);
    uint64_t mrtA0 = 0, mrtA1 = 0, mrtB0 = 0, mrtB1 = 0;
    std::memcpy(&mrtA0, m_passMemo.rtColorInfoMrt, 8);
    std::memcpy(&mrtA1, m_passMemo.rtColorInfoMrt + 2, 8);
    std::memcpy(&mrtB0, desc.rtColorInfoMrt, 8);
    std::memcpy(&mrtB1, desc.rtColorInfoMrt + 2, 8);
    const bool mrtAgree = ((mrtA0 == mrtB0) && (mrtA1 == mrtB1));
    if (!s_noPassMemo && s_directScanout != 1 && desc.hasRt && overrideMinH == 0 &&
        m_passMemo.valid &&
        m_passMemo.rtPassEpoch == passEpoch &&
        m_passMemo.beginFrameBegins == m_beginFrameBegins &&
        m_passMemo.rtColorInfo == desc.rtColorInfo &&
        m_passMemo.rtDepthInfo == desc.rtDepthInfo &&
        m_passMemo.rtSurfaceInfo == desc.rtSurfaceInfo &&
        m_passMemo.rtCount == effectiveRtCount &&
        m_passMemo.rtActiveMask == effectiveMask &&
        mrtAgree &&
        m_passMemo.targets.intoGuestRt &&
        (!m_passMemo.targets.hasDsv || (m_activeDs && m_activeDs->lastClearList == m_beginFrameBegins)) &&
        (!StdZShadowFixEnabled() || !m_activeDs || (!m_activeDs->hasPendingClear && m_activeDs->isMirrored == desc.depthMirrored))) {
        bool mrtAllReady = true;
        if (effectiveRtCount == 0) {
            mrtAllReady = (m_activeDs != nullptr);
        } else {
            for (uint32_t i = 0; i < effectiveRtCount; ++i) {
                if (!(effectiveMask & (1u << i))) continue;
                GuestRtEntry* e = m_passMemo.targets.rtEntries[i];
                if (!e || !e->res || e->lastClearList != m_beginFrameBegins ||
                    e->state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                    mrtAllReady = false;
                    break;
                }
            }
        }
        const uint32_t reqH = GuestPassHeight(desc);
        if (mrtAllReady && reqH <= m_passMemo.targets.targetH) {
            out = m_passMemo.targets;
            m_drawsIntoGuestRt = true;
            m_guestRtDrawn = true;
            MayWriteBackBuffer(FrameOwner::Draw);
            for (uint32_t i = 0; i < effectiveRtCount; ++i) {
                if ((effectiveMask & (1u << i)) && out.rtEntries[i]) {
                    ++out.rtEntries[i]->draws;
                    ++out.rtEntries[i]->drawsSinceClear;
                    out.rtEntries[i]->lastDrawPresent = m_presentedFrames + 1;
                }
            }
            if (m_activeDs) ++m_activeDs->draws;
            if ((++m_rtTabDraws % 100000) == 0) LogRtCacheTable();
            if (cl == m_commandList.Get()) {
                const bool isShadow = !out.intoGuestRt || out.rtvCount == 0;
                const bool isMain3d = !isShadow && out.rtEntries[0] &&
                    out.rtEntries[0]->w >= 1280u && out.rtEntries[0]->h >= 720u &&
                    out.rtEntries[0]->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
                TransitionGpuPass(isShadow ? TsPassBucket::Shadow : (isMain3d ? TsPassBucket::Main3D : TsPassBucket::PostFx));
            }
            return;
        }
    }

    ID3D12Resource* drawTarget = m_renderTargets[m_frameIndex].Get();
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle(m_rtvHeap->GetCPUDescriptorHandleForHeapStart());
    rtvHandle.ptr += static_cast<size_t>(m_frameIndex) * m_rtvDescriptorSize;

    mcla::gpu::CpGuestRenderTarget gt = mcla::gpu::CpGuestRenderTargetInfo();
    if (desc.hasRt) {
        gt.surfacePitch = desc.rtSurfaceInfo & 0x3FFFu;
        gt.msaaSamples = (desc.rtSurfaceInfo >> 16) & 3u;
        gt.scissorBrY = (desc.rtScissorBr >> 16) & 0x7FFFu;
    }
    const uint32_t guestW = gt.surfacePitch;
    const uint32_t guestH = desc.hasRt ? GuestPassHeight(desc)
        : ((gt.scissorBrY > 0 && gt.scissorBrY <= 4096u) ? gt.scissorBrY
           : ((m_guestRtValid && m_guestRtH) ? m_guestRtH : 720u));
    const uint32_t effectiveH = (overrideMinH > guestH) ? overrideMinH : guestH;

    uint32_t colorVal = 0;
    uint32_t colorPresent = 0;
    const uint32_t colorIdx = mcla::gpu::kCpRegRbColorInfo;
    (void)mcla::gpu::CpReadGuestRegisters(&colorIdx, 1u, &colorVal, &colorPresent);
    if (desc.hasRt) {
        colorVal = (desc.rtColorInfoMrt[0] != 0) ? desc.rtColorInfoMrt[0] : desc.rtColorInfo;
        colorPresent = 1;
    }
    const bool colorStated = colorPresent != 0u;
    const uint32_t guestColorFormat = (colorVal >> 16) & 0xFu;
    const uint32_t guestDxgiRaw = MapXenosColorFormatToDxgi(guestColorFormat);
    const DXGI_FORMAT guestDxgi = static_cast<DXGI_FORMAT>(guestDxgiRaw);

    const uint64_t rtKey = desc.hasRt
        ? ((1ull << 62) | (uint64_t(colorVal & 0x7FFu) << 32) |
           (uint64_t(guestW) << 16) | (uint64_t(gt.msaaSamples) << 8) |
           uint64_t(guestDxgiRaw & 0xFFu))
        : 0ull;

    const bool depthOnlyGuestPass = (s_directScanout != 1 && desc.hasRt && effectiveRtCount == 0 && guestW > 0);
    GuestRtEntry* slotEntries[4] = {};
    if (s_directScanout == 1) {
        GuestRenderTargetRefused("draws-target-scanout-directly");
        m_hadBackBufferDraw = true;
    } else if (guestW == 0) {
        GuestRenderTargetRefused("guest-stated-no-pitch");
    } else if (depthOnlyGuestPass) {
        m_drawsIntoGuestRt = true;
        out.rtvCount = 0;
        out.rtActiveMask = 0;
        drawTarget = nullptr;
        rtvHandle = {};
    } else if (!colorStated) {
        GuestRenderTargetRefused("guest-stated-no-color-info");
    } else if ((effectiveMask & 1u) && guestDxgi == DXGI_FORMAT_UNKNOWN) {
        GuestRenderTargetRefused("guest-color-format-unmapped");
    } else {
        bool primaryOk = true;
        uint32_t resolvedRtvCount = 0;
        DXGI_FORMAT slotFmts[4] = {};
        for (int s = static_cast<int>(effectiveRtCount) - 1; s >= 0; --s) {
            const uint32_t slot = static_cast<uint32_t>(s);
            if (!(effectiveMask & (1u << slot))) {
                out.drawTargets[slot] = nullptr;
                out.rtvHandles[slot] = {};
                out.rtEntries[slot] = nullptr;
                out.passRtKeys[slot] = 0;
                out.rtvFormats[slot] = DXGI_FORMAT_UNKNOWN;
                continue;
            }
            const uint32_t cInfo = (slot == 0) ? colorVal : desc.rtColorInfoMrt[slot];
            const uint32_t cFmt = (cInfo >> 16) & 0xFu;
            const uint32_t cDxgiRaw = MapXenosColorFormatToDxgi(cFmt);
            const DXGI_FORMAT cDxgi = static_cast<DXGI_FORMAT>(cDxgiRaw);
            slotFmts[slot] = cDxgi;
            const uint64_t slotKey = desc.hasRt
                ? ((1ull << 62) | (uint64_t(cInfo & 0x7FFu) << 32) |
                   (uint64_t(guestW) << 16) | (uint64_t(gt.msaaSamples) << 8) |
                   uint64_t(cDxgiRaw & 0xFFu))
                : 0ull;
            if (cDxgi == DXGI_FORMAT_UNKNOWN || !EnsureGuestRenderTarget(guestW, effectiveH, cDxgi, slotKey)) {
                if (slot == 0) { primaryOk = false; break; }
                out.drawTargets[slot] = nullptr;
                out.rtvHandles[slot] = {};
                out.rtEntries[slot] = nullptr;
                out.passRtKeys[slot] = 0;
                out.rtvFormats[slot] = DXGI_FORMAT_UNKNOWN;
                continue;
            }
            slotEntries[slot] = m_activeRt;
            out.drawTargets[slot] = m_guestRt.Get();
            out.rtvHandles[slot] = m_guestRtv;
            out.rtEntries[slot] = m_activeRt;
            out.passRtKeys[slot] = slotKey;
            out.rtvFormats[slot] = m_guestRtFormat;
            resolvedRtvCount = std::max(resolvedRtvCount, slot + 1u);
            if (slot > 0 && m_activeRt && m_activeRt->res) {
                if (m_activeRt->state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                    D3D12_RESOURCE_BARRIER bMrt = {};
                    bMrt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    bMrt.Transition.pResource = m_activeRt->res.Get();
                    bMrt.Transition.StateBefore = m_activeRt->state;
                    bMrt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    bMrt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    (++g_dcBarriers, cl)->ResourceBarrier(1, &bMrt);
                    m_activeRt->state = D3D12_RESOURCE_STATE_RENDER_TARGET;
                }
                if (m_activeRt->lastClearList != m_beginFrameBegins) {
                    if (g_p0BlackProbe && m_activeRt->lastDrawPresent == m_presentedFrames + 1) ++m_bfWipeAfterDraw;
                    m_activeRt->lastClearList = m_beginFrameBegins;
                    m_activeRt->drawsSinceClear = 0;
                    cl->ClearRenderTargetView(m_activeRt->rtv, kPlaceholderBackBufferClear, 0, nullptr);
                }
            }
        }
        if (primaryOk && resolvedRtvCount > 0) {
            for (uint32_t s = 0; s < resolvedRtvCount; ++s) {
                if (out.rtvHandles[s].ptr == 0) {
                    const DXGI_FORMAT nullFmt = (s < 4u && slotFmts[s] != DXGI_FORMAT_UNKNOWN)
                                                ? slotFmts[s]
                                                : DXGI_FORMAT_R8G8B8A8_UNORM;
                    out.rtvHandles[s] = EnsureGuestNullRtv(nullFmt);
                }
            }
            if (slotEntries[0] != nullptr) {
                drawTarget = slotEntries[0]->res.Get();
                rtvHandle = slotEntries[0]->rtv;
                if (m_activeRt != slotEntries[0]) ActivateGuestRt(*slotEntries[0]);
            } else {
                for (uint32_t s = 0; s < effectiveRtCount; ++s) {
                    if (slotEntries[s] && slotEntries[s]->res) {
                        drawTarget = slotEntries[s]->res.Get();
                        rtvHandle = slotEntries[s]->rtv;
                        if (m_activeRt != slotEntries[s]) ActivateGuestRt(*slotEntries[s]);
                        break;
                    }
                }
            }
            if (guestW != m_width || effectiveH != m_height) {
                static uint32_t s_logNot1to1 = 0;
                if (++s_logNot1to1 <= 4) {
                    MCLA_LOG_INFO("GUEST-RT-SCALING: guest {}x{} scaling to scanout {}x{} dxgi={}",
                                  guestW, effectiveH, m_width, m_height, static_cast<uint32_t>(guestDxgi));
                }
            }
            out.rtvCount = resolvedRtvCount;
            out.rtActiveMask = effectiveMask;
            m_drawsIntoGuestRt = true;
        }
    }

    if (!depthOnlyGuestPass && drawTarget) {
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = drawTarget;
        barrier.Transition.StateBefore =
            m_drawsIntoGuestRt ? m_guestRtState : D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (!m_drawsIntoGuestRt || m_guestRtState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            (++g_dcBarriers, cl)->ResourceBarrier(1, &barrier);
            if (m_drawsIntoGuestRt) m_guestRtState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        {
            static uint32_t s_barDiag = 0;
            const uint32_t bd = ++s_barDiag;
            const bool recorded =
                barrier.Transition.StateBefore != D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (m_drawsIntoGuestRt && (recorded || bd <= 6 || (bd % 500) == 0)) {
                MCLA_LOG_INFO("GUEST-RT-BARRIER #{} state={} recorded={}",
                              bd, static_cast<unsigned>(barrier.Transition.StateBefore),
                              recorded ? 1 : 0);
            }
        }
    }

    MayWriteBackBuffer(FrameOwner::Draw);

    const uint32_t targetW = depthOnlyGuestPass ? guestW : (m_drawsIntoGuestRt ? m_guestRtW : m_width);
    const uint32_t targetH = depthOnlyGuestPass ? effectiveH : (m_drawsIntoGuestRt ? m_guestRtH : m_height);
    const uint64_t dsKey = (desc.hasRt && m_drawsIntoGuestRt)
        ? ((1ull << 62) | (uint64_t(desc.rtDepthInfo & 0x7FFu) << 32) |
           (uint64_t(targetW) << 16) | ((desc.rtDepthInfo >> 16) & 1u))
        : 0ull;
    EnsureGuestDepthStencil(
        targetW, std::max(targetH, overrideMinH), GuestDepthDxgiFormat(desc.hasRt, desc.rtDepthInfo), dsKey);

    const bool bfDrewThisFrame =
        g_p0BlackProbe && m_activeRt && m_activeRt->lastDrawPresent == m_presentedFrames + 1;
    if (m_drawsIntoGuestRt && (depthOnlyGuestPass || m_activeRt)) {
        if (!depthOnlyGuestPass && m_activeRt) {
            if (overrideMinH == 0) {
                for (uint32_t s = 0; s < out.rtvCount && s < 4u; ++s) {
                    if (out.rtEntries[s]) {
                        ++out.rtEntries[s]->draws;
                        ++out.rtEntries[s]->drawsSinceClear;
                        out.rtEntries[s]->lastDrawPresent = m_presentedFrames + 1;
                    }
                }
            }
            if (m_activeRt->lastClearList != m_beginFrameBegins) {
                if (bfDrewThisFrame) ++m_bfWipeAfterDraw;
                m_activeRt->lastClearList = m_beginFrameBegins;
                {
                    static std::atomic<uint32_t> s_ac{0};
                    const uint32_t q = s_ac.fetch_add(1) + 1;
                    if (m_activeRt->base == 1024 && (q <= 40 || (q % 100) == 0))
                        MCLA_LOG_WARN("TEMP-RT-AUTOCLEAR #{} base={} list={} wipedDraws={} totalDraws={}", q, m_activeRt->base,
                                      m_beginFrameBegins, m_activeRt->drawsSinceClear, m_activeRt->draws);
                }
                m_activeRt->drawsSinceClear = 0;
                cl->ClearRenderTargetView(rtvHandle, kPlaceholderBackBufferClear, 0, nullptr);
            }
        }
        if (m_guestDepthValid && m_activeDs) {
            if (StdZShadowFixEnabled()) {
                m_activeDs->isMirrored = desc.depthMirrored;
                if (m_activeDs->hasPendingClear) {
                    const float finalZ = m_activeDs->isMirrored ? MirrorDepth(m_activeDs->pendingClearZ) : m_activeDs->pendingClearZ;
                    SetTrackedState(m_activeDs->res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    cl->ClearDepthStencilView(
                        m_activeDs->dsv, static_cast<D3D12_CLEAR_FLAGS>(m_activeDs->pendingClearFlags), finalZ, m_activeDs->pendingClearStencil, 0, nullptr);
                    m_activeDs->hasPendingClear = false;
                    static std::atomic<uint32_t> s_logStdz{0};
                    const uint32_t lcount = s_logStdz.fetch_add(1) + 1;
                    if (lcount <= 24 || (lcount % 4000) == 0) {
                        MCLA_LOG_INFO("STDZ-SHADOW-FIX #{} flush-draw ds={}x{} mirrored={} rawZ={:.3f} finalZ={:.3f} fmt={}",
                                      lcount, m_activeDs->w, m_activeDs->h, m_activeDs->isMirrored ? 1 : 0,
                                      m_activeDs->pendingClearZ, finalZ, static_cast<uint32_t>(m_activeDs->fmt));
                    }
                }
            }
            if (m_activeDs->lastClearList != m_beginFrameBegins) {
                m_activeDs->lastClearList = m_beginFrameBegins;
                const float rawZ = DrawClearForDesc(desc.guestDepthClearValid, desc.guestDepthClear, desc.hasRt ? desc.rtDepthInfo : 0u);
                const float cz = (StdZShadowFixEnabled() && !desc.depthMirrored) ? rawZ : MirrorDepth(rawZ);
                cl->ClearDepthStencilView(
                    m_guestDsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, cz,
                    desc.guestDepthClearValid ? static_cast<UINT8>(desc.guestDepthClear & 0xFFu) : UINT8(0), 0, nullptr);
            }
        }
        if (overrideMinH == 0 && m_activeDs) ++m_activeDs->draws;
        if (overrideMinH == 0 && (++m_rtTabDraws % 100000) == 0) LogRtCacheTable();
    } else if (!m_batchDrawFrames || !m_batchDrawFrameHasDraw) {
        cl->ClearRenderTargetView(rtvHandle, kPlaceholderBackBufferClear, 0, nullptr);
        if (m_guestDepthValid) {
            cl->ClearDepthStencilView(
                m_guestDsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, MirrorDepth(DrawPathClearValue()), 0, 0, nullptr);
        }
        out.rtvCount = 1;
        out.rtActiveMask = 1;
        out.drawTargets[0] = drawTarget;
        out.rtvHandles[0] = rtvHandle;
    } else {
        out.rtvCount = 1;
        out.rtActiveMask = 1;
        out.drawTargets[0] = drawTarget;
        out.rtvHandles[0] = rtvHandle;
    }
    if (!depthOnlyGuestPass && out.rtvCount == 1 && !out.drawTargets[0]) {
        out.drawTargets[0] = drawTarget;
        out.rtvHandles[0] = rtvHandle;
        out.rtEntries[0] = m_drawsIntoGuestRt ? m_activeRt : nullptr;
    }
    {
        static uint32_t s_clearDiag = 0;
        const uint32_t cd = ++s_clearDiag;
        if (cd <= 4 || (cd % 500) == 0) {
            D3D12_CPU_DESCRIPTOR_HANDLE bbRtv(m_rtvHeap->GetCPUDescriptorHandleForHeapStart());
            bbRtv.ptr += static_cast<size_t>(m_frameIndex) * m_rtvDescriptorSize;
            MCLA_LOG_INFO("CLEAR-TARGET #{} intoGuestRt={} isGuestRtv={} isBackRtv={} "
                          "guestRtv={:X} backRtv={:X} used={:X}",
                          cd, m_drawsIntoGuestRt ? 1 : 0,
                          (rtvHandle.ptr == m_guestRtv.ptr) ? 1 : 0,
                          (rtvHandle.ptr == bbRtv.ptr) ? 1 : 0,
                          static_cast<unsigned>(m_guestRtv.ptr & 0xFFFFFFFFu),
                          static_cast<unsigned>(bbRtv.ptr & 0xFFFFFFFFu),
                          static_cast<unsigned>(rtvHandle.ptr & 0xFFFFFFFFu));
        }
    }
    if (m_drawsIntoGuestRt) m_guestRtDrawn = true;
    if (!m_drawsIntoGuestRt) {
        NoteBufferWrite("draw-path-clear");
    }

    static const int s_noDsv = [] {
        const char* e = std::getenv("MCLA_NO_DSV");
        return (e && e[0] == '1') ? 1 : 0;
    }();
    const bool hasDsv = (m_guestDepthValid && s_noDsv == 0);
    if (drawTarget) {
        const D3D12_RESOURCE_DESC backDesc = drawTarget->GetDesc();
        out.boundRtvFormat = backDesc.Format;
        const bool first = (m_boundRtvFormat == 0);
        m_boundRtvFormat = static_cast<uint32_t>(backDesc.Format);
        const uint32_t rf = ++m_rtvFormatRows;
        if (first || ShouldLogRefusal(rf)) {
            MCLA_LOG_INFO("D3D12-RTV-FORMAT bound={} (0x{:08X}) from the {}; the "
                          "PSO's RTVFormats[0] is set by the GUEST's "
                          "RB_COLOR_INFO, NOT by this value -- pair with "
                          "CP-COLORFMT-BOUND. A disagreement rasterizes nothing "
                          "without an error.",
                          static_cast<uint32_t>(backDesc.Format),
                          static_cast<uint32_t>(backDesc.Format),
                          m_drawsIntoGuestRt ? "GUEST'S RENDER TARGET"
                                             : "swapchain back buffer");
        }
    }

    out.intoGuestRt = m_drawsIntoGuestRt;
    out.drawTarget = drawTarget;
    out.rtvHandle = rtvHandle;
    out.hasDsv = hasDsv;
    out.dsvHandle = hasDsv ? m_guestDsv : D3D12_CPU_DESCRIPTOR_HANDLE{};
    out.targetW = targetW;
    out.targetH = targetH;
    out.passRtKey = rtKey;
    out.passDsKey = dsKey;
    out.passH = std::max(targetH, effectiveH);
    bool memoOk = (!s_noPassMemo && s_directScanout != 1 && desc.hasRt && overrideMinH == 0 &&
                   out.intoGuestRt &&
                   (!out.hasDsv || (m_activeDs && m_activeDs->lastClearList == m_beginFrameBegins)));
    if (memoOk && !depthOnlyGuestPass) {
        if (!m_activeRt || m_guestRtState != D3D12_RESOURCE_STATE_RENDER_TARGET) memoOk = false;
        for (uint32_t s = 0; s < out.rtvCount && memoOk; ++s) {
            if (!(out.rtActiveMask & (1u << s))) continue;
            if (!out.rtEntries[s] || out.rtEntries[s]->lastClearList != m_beginFrameBegins ||
                out.rtEntries[s]->state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                memoOk = false;
            }
        }
    }
    if (memoOk) {
        m_passMemo.valid = true;
        m_passMemo.rtPassEpoch = m_rtPassEpoch.load(std::memory_order_acquire);
        m_passMemo.beginFrameBegins = m_beginFrameBegins;
        m_passMemo.rtColorInfo = desc.rtColorInfo;
        m_passMemo.rtDepthInfo = desc.rtDepthInfo;
        m_passMemo.rtSurfaceInfo = desc.rtSurfaceInfo;
        m_passMemo.rtCount = static_cast<uint8_t>(out.rtvCount);
        m_passMemo.rtActiveMask = out.rtActiveMask;
        std::memcpy(m_passMemo.rtColorInfoMrt, desc.rtColorInfoMrt, sizeof(desc.rtColorInfoMrt));
        m_passMemo.targets = out;
        if (out.rtvCount == 1u) {
            m_passMemo.rtvKey = static_cast<uint64_t>(out.rtvHandles[0].ptr ? out.rtvHandles[0].ptr : out.rtvHandle.ptr);
        } else {
            uint64_t k = 14695981039346656037ull ^ out.rtvCount;
            for (uint32_t i = 0; i < out.rtvCount && i < 4u; ++i) {
                k *= 1099511628211ull;
                k ^= static_cast<uint64_t>(out.rtvHandles[i].ptr);
            }
            m_passMemo.rtvKey = k;
        }
        m_passMemo.dsvKey = out.hasDsv ? static_cast<uint64_t>(out.dsvHandle.ptr) : 0u;
    } else {
        m_passMemo.valid = false;
        m_passMemo.rtvKey = 0;
        m_passMemo.dsvKey = 0;
    }
    if (cl == m_commandList.Get()) {
        const bool isShadow = depthOnlyGuestPass || !out.intoGuestRt || out.rtvCount == 0;
        const bool isMain3d = !isShadow && out.rtEntries[0] &&
            out.rtEntries[0]->w >= 1280u && out.rtEntries[0]->h >= 720u &&
            out.rtEntries[0]->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
        TransitionGpuPass(isShadow ? TsPassBucket::Shadow : (isMain3d ? TsPassBucket::Main3D : TsPassBucket::PostFx));
    }
}

bool D3D12Backend::BeginBurstSession() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized) return false;
    if (!WaitForCurrentFrameGpu()) return false;
    if (!m_inFrame && !BeginFrame()) return false;
    return true;
}

bool D3D12Backend::BeginPreparedPass(const DynamicMeshDesc& desc, uint32_t overrideMinH) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!BeginBurstSession()) return false;
    ResolveGuestPassTargets(desc, m_commandList.Get(), overrideMinH, m_activePassTargets);
    return m_activePassTargets.intoGuestRt;
}

bool D3D12Backend::PrepareDrawStage2(PreparedDraw& prep) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_inFrame || !m_mainListOpen || !m_activePassTargets.intoGuestRt) {
        prep.forceMainThread = true;
        return false;
    }
    if (s_omsetFaults.load(std::memory_order_relaxed) >= 32u) {
        prep.forceMainThread = true;
        return false;
    }
    {

        static const bool s_noOccMain = MclaEnvFlagOn("MCLA_NO_OCC_MAIN");
        if (!s_noOccMain && !m_activeOccSlots.empty()) {
            static std::atomic<uint32_t> s_occMain{0};
            const uint32_t n = s_occMain.fetch_add(1) + 1;
            if (n <= 8 || (n % 2000) == 0)
                MCLA_LOG_WARN("OCC-FORCE-MAIN #{} active_queries={} (draw kept on main list inside a query)", n, m_activeOccSlots.size());
            prep.forceMainThread = true;
            return false;
        }
    }

    prep.intoGuestRt = m_activePassTargets.intoGuestRt;
    prep.rtvHandle = m_activePassTargets.rtvHandle;
    prep.rtvCount = m_activePassTargets.rtvCount;
    for (uint32_t i = 0; i < 4u; ++i) {
        prep.rtvHandles[i] = (i < prep.rtvCount) ? m_activePassTargets.rtvHandles[i] : D3D12_CPU_DESCRIPTOR_HANDLE{};
    }
    prep.hasDsv = m_activePassTargets.hasDsv;
    prep.dsvHandle = m_activePassTargets.dsvHandle;
    prep.targetW = m_activePassTargets.targetW;
    prep.targetH = m_activePassTargets.targetH;
    {
        uint64_t rtk = 14695981039346656037ull ^ prep.rtvCount;
        for (uint32_t i = 0; i < prep.rtvCount && i < 4u; ++i) {
            rtk *= 1099511628211ull;
            rtk ^= static_cast<uint64_t>(prep.rtvHandles[i].ptr);
        }
        prep.rtvBindKey = (prep.rtvCount == 1u) ? static_cast<uint64_t>(prep.rtvHandles[0].ptr) : rtk;
    }
    prep.dsvBindKey = prep.hasDsv ? static_cast<uint64_t>(prep.dsvHandle.ptr) : 0ull;
    prep.boundRtvFormat = m_activePassTargets.boundRtvFormat;
    prep.boundRtvMask = m_activePassTargets.rtActiveMask;
    for (uint32_t i = 0; i < 4u && i < prep.boundRtvFormats.size(); ++i)
        prep.boundRtvFormats[i] = static_cast<uint32_t>(m_activePassTargets.rtvFormats[i]);

    prep.hasSampler = false;
    prep.resolvedSamplerGpu = {};
    prep.samplerOwner = {};
    if (GuestSamplerTableEnabled() && prep.desc.hasGuestSamplerTable) {
        uint32_t activeMask = prep.desc.activeSamplerMask;
        if (activeMask == 0 && prep.desc.guestTextures && prep.desc.guestTextureCount > 0) {
            for (uint32_t ti = 0; ti < prep.desc.guestTextureCount; ++ti) {
                if (prep.desc.guestTextures[ti].mipPayloads[0] != nullptr || prep.desc.guestTextures[ti].contentId != 0) {
                    activeMask |= (1u << prep.desc.guestTextures[ti].descriptorIndex);
                }
            }
        }
        (void)InternGuestSamplerTable(prep.desc.guestSamplerTable, prep.desc.guestSamplerMask,
                                      prep.resolvedSamplerGpu, prep.samplerOwner, activeMask);
        prep.hasSampler = (prep.resolvedSamplerGpu.ptr != 0);
    } else if (prep.desc.hasGuestSampler) {
        prep.hasSampler = InternGuestSampler(prep.desc.guestSampler, prep.resolvedSamplerGpu, prep.samplerOwner);
    }

    prep.stagedSlots.fill(0);
    prep.srvTableHash = 0;
    prep.boundTexCount = 0;
    prep.hasFallbackSrvs = false;
    prep.bindTextures = (prep.desc.guestTextures != nullptr && prep.desc.guestTextureCount > 0);
    if (prep.bindTextures) {
        ++m_srvRingPassesFrame;
        m_stage2FallbackSrvs.clear();
        uint32_t rawSlots[kShaderTextureSlotCount] = {};
        prep.boundTexCount = ResolveGuestTexturesToStaging(
            prep.desc.guestTextures, prep.desc.guestTextureCount, m_commandList.Get(), true,
            rawSlots, prep.srvTableHash, &m_stage2FallbackSrvs, prep.commandOrder,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, prep.desc.psProgramHash);
        if (!m_mainListOpen) {
            prep.stagedSlots.fill(0);
            prep.boundTexCount = 0;
            prep.hasFallbackSrvs = false;
            prep.stage2Ready = false;
            prep.forceMainThread = true;
            m_stage2FallbackSrvs.clear();
            return false;
        }
        for (uint32_t s = 0; s < kShaderTextureSlotCount; ++s) {
            prep.stagedSlots[s] = rawSlots[s];
        }
        prep.hasFallbackSrvs = !m_stage2FallbackSrvs.empty();
    }

    prep.stage2Ready = !prep.hasFallbackSrvs;
    return true;
}

void D3D12Backend::FoldMtRecorderStats() {
    if (m_mtRecorderCount <= 1) return;
    for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
        DrawRecorder& st = m_mtRecorderState[r];
        if (st.drawsIssued > 0) {
            m_stats.drawsIssued += st.drawsIssued;
            m_drawsThisFrame += static_cast<uint32_t>(st.drawsIssued);
            if (m_batchDrawFrames) m_batchDrawFrameHasDraw = true;
        }
        if (st.uploadsBytes > 0) {
            m_stats.uploadsBytes += st.uploadsBytes;
            m_stats.bytesThisFrame += st.bytesThisFrame;
        }
        m_stats.cacheHits += st.cacheHits;
        m_cachePipelineDraws += st.cachePipelineDraws;
        m_psoBoundDraws += st.psoBoundDraws;
        m_constBankDraws += static_cast<uint32_t>(st.constBankDraws);
        m_omSetCalls += st.omSetCalls;
        m_omSetSkips += st.omSetSkips;
        if (st.srvRingClampedCount > 0) {
            m_srvRingClampPassesFrame += st.srvRingClampedCount;
            if (!m_srvRingFrameHadClamp) {
                m_srvRingFrameHadClamp = true;
                ++m_srvRingClampedFrames;
            }
        }
        if (st.drewIntoGuestRt) {
            m_drawsIntoGuestRt = true;
            m_guestRtDrawn = true;
        }
        if (st.wroteBackBuffer) {
            NoteBufferWrite("draw");
        }
        st.ResetFrameAccumulators();
        st.ResetListBindState();
    }
}

bool D3D12Backend::FlushActiveCommandLists() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_inFrame || !m_commandQueue || !m_commandList) {
        return false;
    }

    if (!m_activeOccSlots.empty()) {
        static std::atomic<uint32_t> s_os{0};
        const uint32_t on = s_os.fetch_add(1) + 1;
        if (on <= 8 || (on % 500) == 0)
            MCLA_LOG_WARN("OCC-SPLIT #{} active={}", on, m_activeOccSlots.size());
    }
    std::vector<ID3D12CommandList*> execLists;
    execLists.reserve(1 + kMaxMtRecorders);
    bool mainSubmitted = false;

    if (m_mainListOpen) {
        if (m_tsEnabled && m_frameIndex < kBufferCount && m_tsFrameStartRecorded[m_frameIndex] && m_tsQueryHeap) {
            const uint32_t cursor = m_tsCursor[m_frameIndex];
            if (cursor < kTsSlotsPerFrame - 1u) {
                const uint32_t base = m_frameIndex * kTsSlotsPerFrame;
                m_commandList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + cursor);
                m_tsSpanBucket[m_frameIndex][cursor] = static_cast<uint8_t>(kTsBucketCount);
                m_tsCursor[m_frameIndex] = cursor + 1u;
            } else {
                m_tsFrameStartRecorded[m_frameIndex] = false;
            }
        }
        CloseActiveOcclusionQueriesBeforeClose();
        const HRESULT hr = m_commandList->Close();
        m_mainListOpen = false;
        if (FAILED(hr)) {
            MCLA_LOG_ERROR("MT-FLUSH-MAIN-CLOSE-FAILED hr=0x{:08X}", static_cast<uint32_t>(hr));
            if (ReflCensusEnabled() || F9GarageT13Enabled()) ReflCensusInvalidateActive(kReflCensusInvalidFlushClose);
            if (m_mtRecorderCount > 1) {
                for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
                    if (m_mtCommandLists[r] && m_mtRecorderState[r].listOpen) {
                        (void)m_mtCommandLists[r]->Close();
                        m_mtRecorderState[r].listOpen = false;
                    }
                    m_mtRecorderState[r].ResetFrameAccumulators();
                    m_mtRecorderState[r].ResetListBindState();
                }
            }
            InvalidateUnsubmittedResolvedTextures();
            return false;
        }
        execLists.push_back(m_commandList.Get());
        mainSubmitted = true;
    }

    if (m_mtRecorderCount > 1) {
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            DrawRecorder& st = m_mtRecorderState[r];
            if (!m_mtCommandLists[r] || !st.listOpen) continue;
            const HRESULT hr = m_mtCommandLists[r]->Close();
            st.listOpen = false;
            if (FAILED(hr)) {
                MCLA_LOG_ERROR("MT-FLUSH-REC-CLOSE-FAILED rec={} hr=0x{:08X}", r, static_cast<uint32_t>(hr));
            } else if (st.drawIssued) {
                execLists.push_back(m_mtCommandLists[r].Get());
            }
        }
        FoldMtRecorderStats();
    }

    const bool submitted = !execLists.empty();
    uint64_t flushTargetFence = 0;
    uint64_t flushCompletedBefore = 0;
    bool flushFenceKnown = false;
    bool flushSubmissionFenced = false;
    if (submitted) {
        m_commandQueue->ExecuteCommandLists(static_cast<UINT>(execLists.size()), execLists.data());
        if (mainSubmitted) {
            m_submittedResolveGeneration = m_resolveGeneration;
            m_submittedMainSegmentEpoch = m_mainSegmentEpoch;
        }
        m_guestRtStateAtFrameStart = m_guestRtState;
        SyncActiveRtState();
        for (auto& kv : m_rtCache) kv.second.stateAtFrameStart = kv.second.state;
        for (auto& kv : m_resolved) kv.second.stateAtFrameStart = kv.second.state;
        for (auto& kv : m_resMips) {
            kv.second.tex.stateAtFrameStart = kv.second.tex.state;
            kv.second.writeOrderAtListStart = kv.second.tex.lastWriteOrder;
        }
        for (auto& kv : m_resolvedAlt) {
            for (ResolvedTex& r : kv.second) r.stateAtFrameStart = r.state;
        }

        bool hasUnfencedOcc = false;
        for (const auto& q : m_pendingOccQueries) {
            if (q.fenceValue == UINT64_MAX) { hasUnfencedOcc = true; break; }
        }
        bool hasUnfencedSampler = false;
        for (uint32_t h = 0; h < kSamplerHeapCount; ++h) {
            for (const auto& sb : m_samplerHeaps[h].blocks) {
                if (sb.fenceValue == UINT64_MAX) { hasUnfencedSampler = true; break; }
            }
            if (hasUnfencedSampler) break;
        }
        static const bool s_noAllocPool = MclaEnvFlagOn("MCLA_NO_ALLOC_POOL");
        const bool useAllocPool = !s_noAllocPool;
        flushFenceKnown = m_fence != nullptr;
        if (AllocatorLifetimeFixEnabled() && !useAllocPool) {
            if (!m_fence) {
                MCLA_LOG_ERROR("ALLOC-LIFETIME-FIX signal unavailable; allocator resets refused");
                if (p0_audit::Global().Enabled(p0_audit::kMaskAllocator))
                    p0_audit::Global().Emit(p0_audit::kMaskAllocator, "ALLOCATOR",
                        p0_audit::Verdict::Attention("allocator-signal-unavailable", "signal-failed"),
                        {{"kind", "flush-main"}, {"frameIndex", std::to_string(m_frameIndex)}});
                return false;
            }
            ++m_currentFenceValue;
            flushTargetFence = m_currentFenceValue;
            const HRESULT signalHr = m_commandQueue->Signal(m_fence.Get(), flushTargetFence);
            if (FAILED(signalHr)) {
                MCLA_LOG_ERROR("ALLOC-LIFETIME-FIX signal failed hr=0x{:08X}; allocator resets refused",
                               static_cast<uint32_t>(signalHr));
                if (p0_audit::Global().Enabled(p0_audit::kMaskAllocator))
                    p0_audit::Global().Emit(p0_audit::kMaskAllocator, "ALLOCATOR",
                        p0_audit::Verdict::Attention("allocator-signal-failed", "signal-failed"),
                        {{"kind", "flush-main"}, {"frameIndex", std::to_string(m_frameIndex)},
                         {"hresult", p0_audit::Hex(static_cast<uint32_t>(signalHr), 8)}});
                return false;
            }
            flushCompletedBefore = m_fence->GetCompletedValue();
            if (flushCompletedBefore < flushTargetFence) {
                const HRESULT eventHr = m_fence->SetEventOnCompletion(flushTargetFence, m_fenceEvent);
                if (FAILED(eventHr)) {
                    MCLA_LOG_ERROR("ALLOC-LIFETIME-FIX SetEventOnCompletion failed hr=0x{:08X}; allocator resets refused",
                                   static_cast<uint32_t>(eventHr));
                    return false;
                }
                if (WaitForSingleObject(m_fenceEvent, INFINITE) != WAIT_OBJECT_0) {
                    MCLA_LOG_ERROR("ALLOC-LIFETIME-FIX fence wait failed; allocator resets refused");
                    return false;
                }
            }
            flushCompletedBefore = m_fence->GetCompletedValue();
            if (flushCompletedBefore < flushTargetFence) {
                MCLA_LOG_ERROR("ALLOC-LIFETIME-FIX fence wait returned below submitted value; allocator resets refused");
                return false;
            }
            if (flushCompletedBefore > m_fenceCompletedLB) m_fenceCompletedLB = flushCompletedBefore;
            flushSubmissionFenced = true;
        } else if ((hasUnfencedOcc || hasUnfencedSampler) && m_fence) {
            ++m_currentFenceValue;
            flushTargetFence = m_currentFenceValue;
            if (SUCCEEDED(m_commandQueue->Signal(m_fence.Get(), flushTargetFence))) {
                flushCompletedBefore = m_fence->GetCompletedValue();
                flushSubmissionFenced = true;
            }
        } else {
            flushTargetFence = m_currentFenceValue;
            flushCompletedBefore = m_fence ? m_fence->GetCompletedValue() : 0;
        }
        if (flushSubmissionFenced) {
            for (auto& q : m_pendingOccQueries) {
                if (q.fenceValue == UINT64_MAX) q.fenceValue = flushTargetFence;
            }
            for (auto& [va, ac] : m_autoClosedOccSlots) {
                if (ac.fenceValue == UINT64_MAX) ac.fenceValue = flushTargetFence;
            }
            for (uint32_t h = 0; h < kSamplerHeapCount; ++h) {
                for (auto& sb : m_samplerHeaps[h].blocks) {
                    if (sb.fenceValue == UINT64_MAX) sb.fenceValue = flushTargetFence;
                }
            }
        }

    }

    const uint32_t frameSlot = (m_frameIndex < kBufferCount) ? m_frameIndex : 0u;
    m_mainDescriptorHeapsSet = false;
    m_mainBoundSamplerHeap = nullptr;
    static const bool s_noAllocPool = MclaEnvFlagOn("MCLA_NO_ALLOC_POOL");
    const bool useAllocPool = submitted && !s_noAllocPool;
    ID3D12CommandAllocator* nextMainAlloc = m_commandAllocators[frameSlot].Get();
    if (useAllocPool && m_device) {
        uint32_t& cur = m_flushMainAllocCursor[frameSlot];
        auto& pool = m_flushMainAllocPool[frameSlot];
        if (cur >= pool.size()) {
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> ca;
            if (SUCCEEDED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) && ca) {
                pool.push_back(std::move(ca));
            }
        }
        if (cur < pool.size() && pool[cur]) {
            nextMainAlloc = pool[cur].Get();
            (void)nextMainAlloc->Reset();
            ++cur;
        }
    }
    const HRESULT rhr = m_commandList->Reset(nextMainAlloc, nullptr);
    if (submitted && p0_audit::Global().Enabled(p0_audit::kMaskAllocator)) {
        p0_audit::P0AllocatorSnapshot snapshot;
        snapshot.kind = "flush-main";
        snapshot.firstHresult = snapshot.finalHresult = static_cast<int32_t>(rhr);
        snapshot.fenceKnown = flushFenceKnown;
        snapshot.submissionFenced = flushSubmissionFenced;
        snapshot.targetFence = flushTargetFence;
        snapshot.completedBefore = flushCompletedBefore;
        snapshot.frameIndex = frameSlot;
        p0_audit::Global().Emit(p0_audit::kMaskAllocator, "ALLOCATOR", p0_audit::ClassifyAllocator(snapshot), {
            {"kind", "flush-main"}, {"frameIndex", std::to_string(frameSlot)},
            {"fix", AllocatorLifetimeFixEnabled() ? "1" : "0"}, {"submittedFence", std::to_string(flushTargetFence)},
            {"completedBefore", std::to_string(flushCompletedBefore)}, {"waited", flushSubmissionFenced ? "1" : "0"},
            {"hresult", p0_audit::Hex(static_cast<uint32_t>(rhr), 8)},
        });
    }
    if (FAILED(rhr)) {
        m_mainListOpen = false;
        m_boundTargetsValid = false;
        InvalidateDrawCaches();
        MCLA_LOG_ERROR("MT-FLUSH-MAIN-RESET-FAILED hr=0x{:08X}", static_cast<uint32_t>(rhr));
        return false;
    }
    m_mainListOpen = true;
    ++m_mainSegmentEpoch;
    m_boundTargetsValid = false;
    InvalidateDrawCaches();
    BumpRtPassEpoch();
    if (m_tsEnabled && m_frameIndex < kBufferCount && m_tsFrameStartRecorded[m_frameIndex] && m_tsQueryHeap) {
        const uint32_t cursor = m_tsCursor[m_frameIndex];
        if (cursor < kTsSlotsPerFrame - 1u) {
            const uint32_t base = m_frameIndex * kTsSlotsPerFrame;
            m_commandList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + cursor);
            m_tsSpanBucket[m_frameIndex][cursor] = static_cast<uint8_t>(m_tsActiveBucket[m_frameIndex]);
            m_tsCursor[m_frameIndex] = cursor + 1u;
        } else {
            m_tsFrameStartRecorded[m_frameIndex] = false;
        }
    }

    if (m_mtRecorderCount > 1) {
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            DrawRecorder& st = m_mtRecorderState[r];
            ID3D12CommandAllocator* nextMtAlloc = m_mtAllocators[frameSlot][r].Get();
            if (useAllocPool && m_device) {
                uint32_t& cur = m_flushMtAllocCursor[frameSlot][r];
                auto& pool = m_flushMtAllocPool[frameSlot][r];
                if (cur >= pool.size()) {
                    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> ca;
                    if (SUCCEEDED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) && ca) {
                        pool.push_back(std::move(ca));
                    }
                }
                if (cur < pool.size() && pool[cur]) {
                    nextMtAlloc = pool[cur].Get();
                    (void)nextMtAlloc->Reset();
                    ++cur;
                }
            }
            if (m_mtCommandLists[r] && nextMtAlloc) {
                const HRESULT mhr = m_mtCommandLists[r]->Reset(nextMtAlloc, nullptr);
                if (submitted && p0_audit::Global().Enabled(p0_audit::kMaskAllocator)) {
                    p0_audit::P0AllocatorSnapshot snapshot;
                    snapshot.kind = "flush-mt";
                    snapshot.recorder = r;
                    snapshot.firstHresult = snapshot.finalHresult = static_cast<int32_t>(mhr);
                    snapshot.fenceKnown = flushFenceKnown;
                    snapshot.submissionFenced = flushSubmissionFenced;
                    snapshot.targetFence = flushTargetFence;
                    snapshot.completedBefore = flushCompletedBefore;
                    snapshot.frameIndex = frameSlot;
                    p0_audit::Global().Emit(p0_audit::kMaskAllocator, "ALLOCATOR", p0_audit::ClassifyAllocator(snapshot), {
                        {"kind", "flush-mt"}, {"recorder", std::to_string(r)}, {"frameIndex", std::to_string(frameSlot)},
                        {"fix", std::to_string(AllocatorLifetimeFixEnabled() ? 1 : 0)},
                        {"submittedFence", std::to_string(flushTargetFence)},
                        {"completedBefore", std::to_string(flushCompletedBefore)},
                        {"waited", std::to_string(flushSubmissionFenced ? 1 : 0)},
                        {"hresult", p0_audit::Hex(static_cast<uint32_t>(mhr), 8)},
                    });
                }
                st.listOpen = SUCCEEDED(mhr);
                if (FAILED(mhr)) {
                    MCLA_LOG_ERROR("MT-FLUSH-REC-RESET-FAILED rec={} hr=0x{:08X}", r, static_cast<uint32_t>(mhr));
                }
            }
            st.ResetListBindState();
        }
    }
    return true;
}

bool D3D12Backend::DrawPreparedStage3(const PreparedDraw& prep, DrawRecorder& rec) {

    ID3D12GraphicsCommandList* cl = rec.list;
    if (!m_initialized || !cl || !rec.listOpen || !prep.pso || !prep.stage2Ready ||
        prep.forceMainThread || prep.desc.usePrecompiledPipeline || !m_uploadMap) {
        rec.failedAbort = true;
        return false;
    }

    const DynamicMeshDesc& desc = prep.desc;
    if (cl == m_commandList.Get()) {
        const bool isShadow = (prep.rtvCount == 0);
        const bool isMain3d = !isShadow && prep.targetW >= 1280u && prep.targetH >= 720u &&
            prep.boundRtvFormats[0] == DXGI_FORMAT_R16G16B16A16_FLOAT;
        TransitionGpuPass(isShadow ? TsPassBucket::Shadow : (isMain3d ? TsPassBucket::Main3D : TsPassBucket::PostFx));
    }
    bool p0OmSetOk = false;
    bool p0PsoSetOk = false;
    std::array<uint32_t, 8> p0EffectiveRtvFormats{};
    std::array<bool, 8> p0EffectiveRtvKnown{};
    const uint32_t streamCount = (desc.streamCount > 0 && desc.streamCount <= 4u) ? desc.streamCount : 1u;
    D3D12_VERTEX_BUFFER_VIEW vbViews[4] = {};
    for (uint32_t s = 0; s < streamCount; ++s) {
        if (desc.residentVbGpu[s] != 0 && desc.residentVbBytes[s] > 0) {
            vbViews[s].BufferLocation = desc.residentVbGpu[s];
            vbViews[s].SizeInBytes = desc.residentVbBytes[s];
            vbViews[s].StrideInBytes = desc.residentVbStride[s]
                                           ? desc.residentVbStride[s]
                                           : ((desc.streamCount > 0) ? desc.streams[s].stride : desc.vertexStride);
            continue;
        }
        const void* srcBytes = (desc.streamCount > 0) ? desc.streams[s].bytes : desc.vertexBytes;
        const uint32_t srcSize = (desc.streamCount > 0) ? desc.streams[s].bytesSize : desc.vertexBytesSize;
        const uint32_t srcStride = (desc.streamCount > 0) ? desc.streams[s].stride : desc.vertexStride;
        if (!srcBytes || srcSize == 0) {
            if (s == 0) { rec.failedAbort = true; return false; }
            vbViews[s] = {};
            continue;
        }
        D3D12_GPU_VIRTUAL_ADDRESS vbGpu = 0;
        uint8_t* vbDst = MapUpload(srcSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, vbGpu, rec);
        if (!vbDst) {
            g_dcDropped.fetch_add(1, std::memory_order_relaxed);
            rec.failedAbort = true;
            return false;
        }
        std::memcpy(vbDst, srcBytes, srcSize);
        g_dcUpBytes.fetch_add(srcSize, std::memory_order_relaxed);
        vbViews[s].BufferLocation = vbGpu;
        vbViews[s].SizeInBytes = srcSize;
        vbViews[s].StrideInBytes = srcStride;
    }

    D3D12_GPU_VIRTUAL_ADDRESS ibGpu = desc.residentIbGpu ? desc.residentIbGpu : desc.cachedIndexGpu;
    uint32_t ibBytesSize = desc.residentIbGpu
                               ? desc.residentIbBytes
                               : (desc.cachedIndexGpu ? desc.cachedIndexBytesSize : desc.indexBytesSize);
    if (desc.indexed && !ibGpu) {
        if (!desc.indexBytes || desc.indexBytesSize == 0) {
            rec.failedAbort = true;
            return false;
        }
        uint8_t* ibDst = MapUpload(desc.indexBytesSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, ibGpu, rec);
        if (!ibDst) {
            g_dcDropped.fetch_add(1, std::memory_order_relaxed);
            rec.failedAbort = true;
            return false;
        }
        std::memcpy(ibDst, desc.indexBytes, desc.indexBytesSize);
        g_dcUpBytes.fetch_add(desc.indexBytesSize, std::memory_order_relaxed);
        ibBytesSize = desc.indexBytesSize;
    }

    p0EffectiveRtvFormats = prep.boundRtvFormats;
    p0EffectiveRtvKnown.fill(false);
    for (uint32_t i = 0; i < prep.rtvCount && i < 4u; ++i) {
        if (!prep.rtvHandles[i].ptr) {
            p0EffectiveRtvFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
            p0EffectiveRtvKnown[i] = true;
        } else {
            p0EffectiveRtvKnown[i] = p0EffectiveRtvFormats[i] != DXGI_FORMAT_UNKNOWN;
        }
    }
    if (!rec.boundTargetsValid || rec.boundRtvKey != prep.rtvBindKey ||
        rec.boundDsvKey != prep.dsvBindKey) {
        const D3D12_CPU_DESCRIPTOR_HANDLE* pDsv = prep.hasDsv ? &prep.dsvHandle : nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE safeRtvs[4] = {};
        if (prep.rtvCount > 0) {
            for (uint32_t i = 0; i < prep.rtvCount && i < 4u; ++i) {
                safeRtvs[i] = prep.rtvHandles[i].ptr ? prep.rtvHandles[i] : EnsureGuestNullRtv(DXGI_FORMAT_R8G8B8A8_UNORM);
            }
        }
        unsigned long omsetCode = 0;
        if (!TryOMSetRenderTargets(cl, prep.rtvCount, prep.rtvCount ? safeRtvs : nullptr,
                                   FALSE, pDsv, &omsetCode)) {
            s_omsetFaults.fetch_add(1, std::memory_order_relaxed);
            rec.failedAbort = true;
            return false;
        }
        ++rec.omSetCalls;
        rec.boundTargetsValid = true;
        rec.boundRtvKey = prep.rtvBindKey;
        rec.boundDsvKey = prep.dsvBindKey;
        p0OmSetOk = true;
    } else {
        ++rec.omSetSkips;
        p0OmSetOk = true;
    }

    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    const D3D12_VIEWPORT aspectVp = (!prep.intoGuestRt && m_graphicsSettings.aspectCorrection)
        ? GetAspectCorrectViewport(ScanAspectOr(GuestAspectRatio())) : D3D12_VIEWPORT{};
    ComputeDrawViewportAndScissor(prep.intoGuestRt, prep.targetW, prep.targetH, desc,
                                  m_graphicsSettings, m_width, m_height, aspectVp, viewport, scissor);
    if (!rec.viewportValid || !ViewportEquals(rec.lastViewport, viewport) ||
        !ScissorEquals(rec.lastScissor, scissor)) {
        cl->RSSetViewports(1, &viewport);
        cl->RSSetScissorRects(1, &scissor);
        rec.lastViewport = viewport;
        rec.lastScissor = scissor;
        rec.viewportValid = true;
    }

    if (rec.boundTopo != desc.topology) {
        cl->IASetPrimitiveTopology(desc.topology);
        rec.boundTopo = desc.topology;
    }
    if (rec.boundVbCount != streamCount ||
        std::memcmp(vbViews, rec.boundVbViews.data(), streamCount * sizeof(D3D12_VERTEX_BUFFER_VIEW)) != 0) {
        cl->IASetVertexBuffers(0, streamCount, vbViews);
        rec.boundVbCount = streamCount;
        std::memcpy(rec.boundVbViews.data(), vbViews, streamCount * sizeof(D3D12_VERTEX_BUFFER_VIEW));
    }

    if (desc.indexed) {
        D3D12_INDEX_BUFFER_VIEW ibView = {};
        ibView.BufferLocation = ibGpu;
        ibView.SizeInBytes = ibBytesSize;
        ibView.Format = desc.indexFormat;
        if (!rec.boundIbValid ||
            rec.boundIbView.BufferLocation != ibView.BufferLocation ||
            rec.boundIbView.SizeInBytes != ibView.SizeInBytes ||
            rec.boundIbView.Format != ibView.Format) {
            cl->IASetIndexBuffer(&ibView);
            rec.boundIbView = ibView;
            rec.boundIbValid = true;
        }
    }

    if (rec.boundRootSig != m_rootSignature.Get()) {
        cl->SetGraphicsRootSignature(m_rootSignature.Get());
        rec.boundRootSig = m_rootSignature.Get();
        rec.boundSrvTableGpu = {};
        rec.boundSamplerTableGpu = {};
        rec.boundCbGpu = 0;
        rec.boundPsGpu = 0;
    }
    if (desc.rawVb && vbViews[0].BufferLocation) {
        cl->SetGraphicsRootShaderResourceView(4, vbViews[0].BufferLocation);
    }

    if (!BindOrUploadConstantBanks(*this, desc, prep.vsConstHash, prep.psConstHash, cl, &rec,
                                   m_beginFrameBegins, m_uploadMap != nullptr,
                                   prep.intoGuestRt, prep.intoGuestRt,
                                   false, nullptr, desc.psProgramHash)) {
        rec.failedAbort = true;
        return false;
    }

    if (rec.boundPso != prep.pso) {
        cl->SetPipelineState(prep.pso);
        rec.boundPso = prep.pso;
    }
    p0PsoSetOk = true;
    if (p0OmSetOk && p0PsoSetOk && p0_audit::Global().Enabled(p0_audit::kMaskPsoRtv)) {
        p0_audit::P0PsoRtvSnapshot snapshot;
        snapshot.commandOrder = prep.commandOrder;
        snapshot.psoKnown = desc.psoRtvKnown;
        snapshot.omSetRenderTargetsOk = p0OmSetOk;
        snapshot.setPipelineStateOk = p0PsoSetOk;
        snapshot.depthOnly = prep.rtvCount == 0 && prep.hasDsv;
        snapshot.psoCount = desc.psoRtvCount;
        snapshot.psoMask = desc.psoRtvMask;
        snapshot.psoFormats = desc.psoRtvFormats;
        snapshot.rtvCount = static_cast<uint8_t>(prep.rtvCount);
        snapshot.rtvMask = prep.boundRtvMask;
        snapshot.rtvFormats = p0EffectiveRtvFormats;
        snapshot.rtvSlotKnown = p0EffectiveRtvKnown;
        AuditPsoRtv(snapshot, rec.index);
    }
    if (desc.stencilOn) {
        g_stencilDraws.fetch_add(1, std::memory_order_relaxed);
        if (rec.boundStencilRef != int32_t(desc.stencilRef)) {
            cl->OMSetStencilRef(desc.stencilRef);
            rec.boundStencilRef = int32_t(desc.stencilRef);
            g_stencilRefSets.fetch_add(1, std::memory_order_relaxed);
        }
    }

    D3D12_GPU_DESCRIPTOR_HANDLE srvTableGpu = {};
    if (prep.bindTextures) {
        bool clamped = false;
        uint32_t rawSlots[kShaderTextureSlotCount] = {};
        std::memcpy(rawSlots, prep.stagedSlots.data(), sizeof(rawSlots));
        srvTableGpu = CommitSrvTableFromStaging(
            rawSlots, prep.srvTableHash, &rec, nullptr,
            prep.boundTexCount, &rec.cacheHits, &clamped);
        (void)clamped;
    } else if (m_srvHeap) {
        srvTableGpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE smpGpu = prep.hasSampler ? prep.resolvedSamplerGpu
                                                               : D3D12_GPU_DESCRIPTOR_HANDLE{};
    BindDecodedTextureInternal(cl, srvTableGpu, rec.heapsBound, smpGpu,
                               rec.boundSrvTableGpu, rec.boundSamplerTableGpu, rec.boundRootSig,
                               &prep.samplerOwner);
    if (prep.hasSampler) AuditSampler(prep.samplerOwner, cl, rec.index, prep.commandOrder);

    if (desc.indexed) {
        cl->DrawIndexedInstanced(desc.indexCount, 1, desc.startIndexLocation,
                                 desc.baseVertexLocation, 0);
    } else {
        cl->DrawInstanced(desc.vertexCount, 1,
                          static_cast<UINT>(desc.baseVertexLocation > 0 ? desc.baseVertexLocation : 0),
                          0);
    }
    DiagCountDraw(desc.rtColorInfo & 0x7FFu, (desc.guestColorMask & 0x7u) != 0u);

    g_dcDraws.fetch_add(1, std::memory_order_relaxed);
    g_occDrawMono.fetch_add(1, std::memory_order_relaxed);
    rec.drawIssued = true;
    ++rec.drawsIssued;
    ++rec.cachePipelineDraws;
    ++rec.psoBoundDraws;
    if (prep.intoGuestRt) rec.drewIntoGuestRt = true;
    else rec.wroteBackBuffer = true;
    return true;
}

bool D3D12Backend::ExecuteFoldedClearRect(const PreparedDraw& prep) {
    if (!prep.foldedClearRect || prep.clearRectCount == 0) return false;
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized) return false;
    if (!WaitForCurrentFrameGpu()) return false;
    if (!m_inFrame && !BeginFrame()) return false;

    GuestPassTargets passTargets;
    ResolveGuestPassTargets(prep.desc, m_commandList.Get(), 0, passTargets);

    const LONG rs = static_cast<LONG>(RenderScale());
    const LONG maxW = static_cast<LONG>(passTargets.targetW) * rs;
    const LONG maxH = static_cast<LONG>(passTargets.targetH) * rs;
    D3D12_RECT scaledRects[8] = {};
    uint32_t validRects = 0;
    for (uint32_t i = 0; i < prep.clearRectCount && i < 8u; ++i) {
        D3D12_RECT r = {
            std::max<LONG>(0, prep.clearRects[i].left * rs),
            std::max<LONG>(0, prep.clearRects[i].top * rs),
            std::min<LONG>(maxW, prep.clearRects[i].right * rs),
            std::min<LONG>(maxH, prep.clearRects[i].bottom * rs)
        };
        if (r.left < r.right && r.top < r.bottom) {
            scaledRects[validRects++] = r;
        }
    }
    if (validRects == 0) return true;

    if ((prep.clearFlags & 1u) != 0u && passTargets.rtvCount > 0) {
        for (uint32_t s = 0; s < passTargets.rtvCount && s < 4u; ++s) {
            if (passTargets.rtvHandles[s].ptr != 0) {
                m_commandList->ClearRenderTargetView(passTargets.rtvHandles[s], prep.clearColor, validRects, scaledRects);
            }
        }
        if (!passTargets.intoGuestRt) NoteBufferWrite("draw");
    }
    if ((prep.clearFlags & 2u) != 0u && passTargets.hasDsv) {
        const float cz = (StdZShadowFixEnabled() && !prep.desc.depthMirrored) ? prep.clearDepth : MirrorDepth(prep.clearDepth);
        m_commandList->ClearDepthStencilView(
            passTargets.dsvHandle, D3D12_CLEAR_FLAG_DEPTH, cz, 0, validRects, scaledRects);
    }

    ++m_stats.drawsIssued;
    ++m_drawsThisFrame;
    if (m_batchDrawFrames) m_batchDrawFrameHasDraw = true;
    static std::atomic<uint64_t> s_clearRectFolded{0};
    const uint64_t cf = s_clearRectFolded.fetch_add(1, std::memory_order_relaxed) + 1;
    if (cf <= 12 || (cf % 1000) == 0) {
        MCLA_LOG_INFO("CLEAR-RECT-FOLDED #{} rects={} flags={:X} col=({:.3f},{:.3f},{:.3f},{:.3f}) depth={:.4f} vs={:016X} ps={:016X} rect0=({},{},{},{})",
                      cf, validRects, prep.clearFlags,
                      prep.clearColor[0], prep.clearColor[1], prep.clearColor[2], prep.clearColor[3],
                      prep.clearDepth, prep.clearVsHash, prep.clearPsHash,
                      scaledRects[0].left, scaledRects[0].top, scaledRects[0].right, scaledRects[0].bottom);
    }
    return true;
}

bool D3D12Backend::DrawDynamicMeshWithPipeline(const DynamicMeshDesc& desc,
                                               ID3D12PipelineState* pipeline,
                                               DrawRecorder* rec) {

    if (TempPerfStagesEnabled()) g_dcLast = DcNowNs();
    ++g_dcDraws;
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    DcMark(0);
    m_drawRefuseLine = 0;
    ID3D12GraphicsCommandList* cl = rec ? rec->list : m_commandList.Get();
    bool p0OmSetOk = false;
    bool p0PsoSetOk = false;
    std::array<uint32_t, 8> p0EffectiveRtvFormats{};
    std::array<bool, 8> p0EffectiveRtvKnown{};

    ID3D12RootSignature*& boundRootSigRef = rec ? rec->boundRootSig : s_boundRootSig;
    ID3D12PipelineState*& boundPsoRef = rec ? rec->boundPso : s_boundPso;
    D3D12_PRIMITIVE_TOPOLOGY& boundTopoRef = rec ? rec->boundTopo : s_boundTopo;
    bool& viewportValidRef = rec ? rec->viewportValid : s_viewportValid;
    D3D12_VIEWPORT& lastViewportRef = rec ? rec->lastViewport : s_lastViewport;
    D3D12_RECT& lastScissorRef = rec ? rec->lastScissor : s_lastScissor;
    bool& drawIssuedRef = rec ? rec->drawIssued : s_drawIssuedOnList;
    if (!m_initialized) {
        RecordSilentDrawReturn("device-not-initialised");
        { m_drawRefuseLine = __LINE__; return false; }
    }

    {
        static std::atomic<uint64_t> s_probeRows{0};
        const uint64_t row = s_probeRows.fetch_add(1) + 1;

        if (ShouldLogRefusal(row)) {
            renderer::ClipDisableRescaleConstants rc;
            const bool haveRc = renderer::QueryClipDisableRescale(&rc);
            const uint32_t stride = desc.vertexStride;
            const uint32_t lanes = stride / 4u;

            const uint32_t scanVerts = desc.vertexCount < 64u ? desc.vertexCount : 64u;
            uint32_t nonFinite = 0;
            uint32_t firstBadVert = 0xFFFFFFFFu;
            uint32_t firstBadLane = 0xFFFFFFFFu;
            float firstVal[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            uint32_t firstBits[4] = {0, 0, 0, 0};
            if (desc.vertexBytes && stride >= 16u) {
                const auto* base = static_cast<const uint8_t*>(desc.vertexBytes);
                for (uint32_t v = 0; v < scanVerts; ++v) {
                    const uint8_t* vp = base + static_cast<size_t>(v) * stride;
                    for (uint32_t l = 0; l < lanes; ++l) {
                        float f;
                        memcpy(&f, vp + static_cast<size_t>(l) * 4u, 4);
                        if (v == 0 && l < 4u) {
                            firstVal[l] = f;
                            uint32_t b;
                            memcpy(&b, vp + static_cast<size_t>(l) * 4u, 4);
                            firstBits[l] = b;
                        }
                        if (!std::isfinite(f)) {
                            ++nonFinite;
                            if (firstBadVert == 0xFFFFFFFFu) {
                                firstBadVert = v;
                                firstBadLane = l;
                            }
                        }
                    }
                }
            }
            MCLA_LOG_TRACE(
                "VS-CLIPSPACE-PROBE #{} vertices={} stride={} floatLanes={} scanned={} "
                "nonFiniteLanes={} firstBadVert={} firstBadLane={} "
                "rescaleValid={} ndcScale=({},{},{}) ndcOffset=({},{},{}) "
                "v0lane0=({},{},{},{}) v0lane0Bits=0x{:08X},0x{:08X},0x{:08X},0x{:08X} "
                "-- values are the guest's, printed as-is: a NaN here is a guest fact, "
                "not clamped or defaulted, and it kills the primitive with no other log line. "
                "READ THIS ROW AS THE INPUT, NOT AS CLIP SPACE: v0lane0 is four lanes of "
                "vertex 0 of the VERTEX BUFFER, byte-for-byte what the input assembler "
                "feeds the vertex stage, so this row says what the pipeline was HANDED and "
                "nothing about what the vertex shader EMITTED. One vertex of four lanes "
                "cannot tell offscreen from degenerate from collinear either; the row below "
                "prints every vertex and every dword of the same bytes",
                row, desc.vertexCount, stride, lanes, scanVerts, nonFinite,
                firstBadVert, firstBadLane,
                static_cast<int>(haveRc),
                rc.scaleX, rc.scaleY, rc.scaleZ, rc.offsetX, rc.offsetY, rc.offsetZ,
                firstVal[0], firstVal[1], firstVal[2], firstVal[3],
                firstBits[0], firstBits[1], firstBits[2], firstBits[3]);
        }
    }

    {

        constexpr uint32_t kVsInputPrintVerts = 6u;
        constexpr uint32_t kVsInputPrintLanes = 9u;
        const uint64_t n = ++m_vsInputStreamRows;
        if (ShouldLogRefusal(n)) {
            const uint32_t stride = desc.vertexStride;
            const uint32_t lanes = stride / 4u;
            const bool haveBytes =
                (desc.vertexBytes != nullptr) && (desc.vertexBytesSize > 0u);
            const uint32_t scanVerts =
                (haveBytes && desc.vertexCount < kVsInputPrintVerts)
                    ? desc.vertexCount
                    : kVsInputPrintVerts;
            const uint32_t printLanes =
                (lanes < kVsInputPrintLanes) ? lanes : kVsInputPrintLanes;
            uint32_t dwordsPrinted = 0;
            uint32_t dwordsOmitted = 0;
            std::string vhex[kVsInputPrintVerts];
            for (uint32_t v = 0; v < scanVerts; ++v) {

                const uint32_t vOff = v * stride;
                uint32_t availLanes = 0;
                if (haveBytes && vOff < desc.vertexBytesSize) {
                    availLanes = (desc.vertexBytesSize - vOff) / 4u;
                }
                const uint32_t take = (availLanes < printLanes) ? availLanes
                                                               : printLanes;
                const auto* vp = haveBytes
                                     ? (static_cast<const uint8_t*>(desc.vertexBytes) +
                                        vOff)
                                     : nullptr;
                vhex[v].reserve(static_cast<size_t>(take) * 9u);
                for (uint32_t l = 0; l < take; ++l) {
                    uint32_t w = 0;
                    std::memcpy(&w, vp + static_cast<size_t>(l) * 4u, 4);
                    char word[9];
                    std::snprintf(word, sizeof(word), "%08x", w);
                    if (l != 0u) {
                        vhex[v].push_back(' ');
                    }
                    vhex[v].append(word, 8);
                }
                dwordsPrinted += take;
                dwordsOmitted += printLanes - take;
            }
            dwordsOmitted += (desc.vertexCount > scanVerts)
                                 ? (desc.vertexCount - scanVerts) *
                                       (printLanes > 0u ? printLanes : 1u)
                                 : 0u;
            const uint32_t vertsOmitted =
                (desc.vertexCount > scanVerts) ? (desc.vertexCount - scanVerts) : 0u;
            MCLA_LOG_DEBUG(
                "VS-INPUT-STREAM #{} prevCacheDraws={} haveBytes={} vertices={} stride={} "
                "floatLanes={} bytes={} vertsPrinted={} vertsOmitted={} "
                "dwordsPrinted={} dwordsOmitted={} v0=[{}] v1=[{}] v2=[{}] v3=[{}] v4=[{}] v5=[{}] "
                "-- the byte image of the vertex buffer this draw binds at slot 0, "
                "every vertex and every dword, host little-endian words after the "
                "guest's own fetch-constant byte-order swap; a float lane is "
                "recoverable by bit_cast and nothing is reformatted, clamped or "
                "defaulted. This is the pipeline's INPUT, not a shader output: a "
                "D3D12 command list has no transform feedback and no "
                "shader-output readback, so no row can report where the geometry "
                "lands after the vertex stage, and none here computes one",
                n, m_cachePipelineDraws, haveBytes ? 1u : 0u, desc.vertexCount,
                stride, lanes, desc.vertexBytesSize, scanVerts, vertsOmitted,
                dwordsPrinted, dwordsOmitted, vhex[0], vhex[1], vhex[2], vhex[3], vhex[4], vhex[5]);
        }
    }
    const bool hasStream0 = (desc.residentVbGpu[0] != 0 && desc.residentVbBytes[0] > 0) ||
                            (desc.streamCount > 0 && desc.streams[0].bytes && desc.streams[0].bytesSize > 0) ||
                            (desc.vertexBytes && desc.vertexBytesSize > 0);
    if (!hasStream0 || desc.vertexCount == 0) {

        RecordSilentDrawReturn("no-vertex-data",
                               desc.vertexBytes ? 1u : (desc.residentVbGpu[0] ? 2u : 0u),
                               desc.vertexBytesSize ? desc.vertexBytesSize : desc.residentVbBytes[0],
                               desc.vertexCount);
        if (g_p0BlackProbe && desc.hasRt) {
            ++m_bfRefused;
            if (desc.xenosPrimType == 8u && desc.indexCount == 6u) ++m_bfRefusedQuad;
            m_bfRefuseWhy |= 1u;
        }
        { m_drawRefuseLine = __LINE__; return false; }
    }

    if (!pipeline) {
        const uint64_t n = ++m_nullPipelineRefusals;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_WARN("D3D12Backend: DrawDynamicMeshWithPipeline refused #{}: no "
                          "pipeline. F-653: the `pipeline ? pipeline : "
                          "m_testPipeline.Get()` fallback is DELETED; a draw with no "
                          "PSO is a refusal, because the test PSO is a specific wrong "
                          "answer (28-byte POSITION float3 + COLOR float4 layout the "
                          "guest never declared), not a safe default.",
                          n);
        }
        if (g_p0BlackProbe && desc.hasRt) {
            ++m_bfRefused;
            if (desc.xenosPrimType == 8u && desc.indexCount == 6u) ++m_bfRefusedQuad;
            m_bfRefuseWhy |= 2u;
        }
        { m_drawRefuseLine = __LINE__; return false; }
    }

    if (pipeline == m_testPipeline.Get()) {
        constexpr uint32_t kLayoutStride = 28;
        if (desc.vertexStride != kLayoutStride) {

            const uint64_t n = ++m_testLayoutStrideRefusals;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_WARN("D3D12Backend: DrawDynamicMesh refused vertex stride "
                              "{} (test layout is {}) #{} -- the guest declared no "
                              "layout to the test PSO; needs a translated PSO",
                              desc.vertexStride, kLayoutStride, n);
            }
            { m_drawRefuseLine = __LINE__; return false; }
        }
    }
    if (desc.indexed && !desc.cachedIndexGpu && !(desc.residentIbGpu && desc.residentIbBytes > 0) &&
        (!desc.indexBytes || desc.indexBytesSize == 0)) {
        RecordSilentDrawReturn("no-index-data", desc.indexed ? 1u : 0u,
                               desc.indexBytesSize, desc.indexCount);
        { m_drawRefuseLine = __LINE__; return false; }
    }
    if (desc.indexed && desc.cachedIndexGpu && desc.cachedIndexBytesSize == 0) {
        MCLA_LOG_WARN("D3D12Backend: DrawDynamicMesh refused cached IB with size 0");
        { m_drawRefuseLine = __LINE__; return false; }
    }

    switch (desc.topology) {

        case D3D_PRIMITIVE_TOPOLOGY_UNDEFINED: {
            const uint64_t n = ++m_topologyUnsetRefusals;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: draw refused #{}: desc.topology is "
                               "UNDEFINED -- the producer never set a topology, so "
                               "the guest's real prim_type is unknown here. NOT a "
                               "patchlist. Producer-side: render_thread.cpp builds "
                               "DynamicMeshDesc desc = {{}} without assigning "
                               "desc.topology.",
                               n);
            }
            { m_drawRefuseLine = __LINE__; return false; }
        }
        case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
        case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST: {

            const uint64_t n = ++g_primTypeRefusalOther;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("D3D12Backend: draw refused #{}: topology {} is a patchlist and "
                               "this PSO has no tessellation domain", n,
                               static_cast<uint32_t>(desc.topology));
            }
            { m_drawRefuseLine = __LINE__; return false; }
        }
        default:
            break;
    }

    if (desc.indexed && (desc.startIndexLocation != 0 || desc.baseVertexLocation != 0)) {
        const uint32_t n = ++m_offsetDraws;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_INFO("D3D12Backend: draw with non-zero offsets #{} startIndex={} baseVertex={} "
                          "topology={} count={}",
                          n, desc.startIndexLocation, desc.baseVertexLocation,
                          static_cast<uint32_t>(desc.topology), desc.indexCount);
        }
    }

    if (!rec) m_stats.bytesThisFrame = 0;

    if (rec && !rec->listOpen) {
        rec->failedAbort = true;
        RecordSilentDrawReturn("rec-list-closed");
        m_drawRefuseLine = __LINE__;
        return false;
    }
    if (!WaitForCurrentFrameGpuUnlocked()) { m_drawRefuseLine = __LINE__; return false; }
    DcMark(1);

    if (!m_inFrame) {
        if (!BeginFrame()) { m_drawRefuseLine = __LINE__; return false; }
    }
    if (!rec && !m_mainListOpen) {
        AbandonFrame("draw:main-list-closed");
        RecordSilentDrawReturn("main-list-closed");
        { m_drawRefuseLine = __LINE__; return false; }
    }
    const uint32_t streamCount = (desc.streamCount > 0 && desc.streamCount <= 4u) ? desc.streamCount : 1u;
    D3D12_VERTEX_BUFFER_VIEW vbViews[4] = {};
    D3D12_GPU_VIRTUAL_ADDRESS vbGpu = 0;
    D3D12_GPU_VIRTUAL_ADDRESS ibGpu = desc.residentIbGpu ? desc.residentIbGpu : desc.cachedIndexGpu;
    const uint32_t effectiveIbSize = desc.residentIbGpu
                                         ? desc.residentIbBytes
                                         : (desc.cachedIndexGpu ? desc.cachedIndexBytesSize : desc.indexBytesSize);
    {
        static const bool s_dedupe = !MclaEnvFlagOn("MCLA_NO_VB_DEDUPE");
        for (uint32_t s = 0; s < streamCount; ++s) {
            if (desc.residentVbGpu[s] != 0 && desc.residentVbBytes[s] > 0) {
                vbViews[s].BufferLocation = desc.residentVbGpu[s];
                vbViews[s].SizeInBytes = desc.residentVbBytes[s];
                vbViews[s].StrideInBytes = desc.residentVbStride[s]
                                               ? desc.residentVbStride[s]
                                               : ((desc.streamCount > 0) ? desc.streams[s].stride : desc.vertexStride);
                if (s == 0) vbGpu = vbViews[0].BufferLocation;
                continue;
            }
            const void* slotBytes = (desc.streamCount > 0) ? desc.streams[s].bytes : desc.vertexBytes;
            const uint32_t slotSize = (desc.streamCount > 0) ? desc.streams[s].bytesSize : desc.vertexBytesSize;
            const uint32_t slotStride = (desc.streamCount > 0) ? desc.streams[s].stride : desc.vertexStride;
            if (!slotBytes || slotSize == 0) {
                if (s == 0) { ++g_dcDropped; m_drawRefuseLine = __LINE__; return false; }
                vbViews[s] = {};
                continue;
            }
            D3D12_GPU_VIRTUAL_ADDRESS slotGpu = 0;
            if (s == 0 && s_dedupe && !rec && desc.vbDedupeKey && streamCount == 1u) {
                if (m_vbDedupe.size() > 65536) m_vbDedupe.clear();
                auto it = m_vbDedupe.find(desc.vbDedupeKey);
                if (it != m_vbDedupe.end() && it->second.first == m_uploadEpoch) slotGpu = it->second.second;
            }
            if (!slotGpu) {
                uint8_t* vbDst = rec ? MapUpload(slotSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, slotGpu, *rec)
                                     : MapUpload(slotSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, slotGpu);
                if (!vbDst) { ++g_dcDropped; m_drawRefuseLine = __LINE__; return false; }
                std::memcpy(vbDst, slotBytes, slotSize);
                g_dcUpBytes += slotSize;
                if (s == 0 && s_dedupe && !rec && desc.vbDedupeKey && streamCount == 1u) {
                    m_vbDedupe[desc.vbDedupeKey] = {m_uploadEpoch, slotGpu};
                }
            }
            vbViews[s].BufferLocation = slotGpu;
            vbViews[s].SizeInBytes = slotSize;
            vbViews[s].StrideInBytes = slotStride;
            if (s == 0) vbGpu = slotGpu;
        }
    }

    if (desc.indexed && !ibGpu) {
        uint8_t* ibDst = rec ? MapUpload(desc.indexBytesSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, ibGpu, *rec)
                         : MapUpload(desc.indexBytesSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, ibGpu);
        if (!ibDst) { m_drawRefuseLine = __LINE__; return false; }
        std::memcpy(ibDst, desc.indexBytes, desc.indexBytesSize);
        g_dcUpBytes += desc.indexBytesSize;
    }
    DcMark(2);
    DcMark(3);

    GuestPassTargets passTargets;
    ResolveGuestPassTargets(desc, cl, 0, passTargets);
    ID3D12Resource* drawTarget = passTargets.drawTarget;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = passTargets.rtvHandle;
    const D3D12_CPU_DESCRIPTOR_HANDLE* pDsv = passTargets.hasDsv ? &passTargets.dsvHandle : nullptr;
    const uint32_t targetW = passTargets.targetW;
    const uint32_t targetH = passTargets.targetH;
    {
        static std::atomic<uint64_t> s_bn{0};
        const uint64_t q = s_bn.fetch_add(1) + 1;
        if (q <= 3 || (q % 50000) == 0)
            MCLA_LOG_WARN("TEMP-3DP-BIND #{} hostRt={:X} {}x{} fmt={} rtvPtr={:X} | depthValid={} hostDepth={:X} {}x{} fmt={} dsvPtr={:X}",
                q, reinterpret_cast<uintptr_t>(m_guestRt.Get()), m_guestRtW, m_guestRtH, static_cast<uint32_t>(m_guestRtFormat),
                static_cast<uint64_t>(rtvHandle.ptr), m_guestDepthValid ? 1 : 0, reinterpret_cast<uintptr_t>(m_guestDepth.Get()),
                m_guestDepthW, m_guestDepthH, static_cast<uint32_t>(m_guestDepthFormat), pDsv ? static_cast<uint64_t>(pDsv->ptr) : 0ull);
    }
    uint64_t rtvKey = 0;
    uint64_t dsvKey = 0;
    if (m_passMemo.valid && m_passMemo.rtvKey != 0 && passTargets.intoGuestRt) {
        rtvKey = m_passMemo.rtvKey;
        dsvKey = m_passMemo.dsvKey;
    } else {
        if (passTargets.rtvCount == 1u) {
            rtvKey = static_cast<uint64_t>(passTargets.rtvHandles[0].ptr ? passTargets.rtvHandles[0].ptr : rtvHandle.ptr);
        } else {
            rtvKey = 14695981039346656037ull ^ passTargets.rtvCount;
            for (uint32_t i = 0; i < passTargets.rtvCount && i < 4u; ++i) {
                rtvKey *= 1099511628211ull;
                rtvKey ^= static_cast<uint64_t>(passTargets.rtvHandles[i].ptr);
            }
        }
        dsvKey = pDsv ? static_cast<uint64_t>(pDsv->ptr) : 0u;
    }
    bool& boundTargetsValidRef = rec ? rec->boundTargetsValid : m_boundTargetsValid;
    uint64_t& boundRtvKeyRef = rec ? rec->boundRtvKey : m_boundRtvKey;
    uint64_t& boundDsvKeyRef = rec ? rec->boundDsvKey : m_boundDsvKey;
    if (boundTargetsValidRef && boundRtvKeyRef == rtvKey &&
        boundDsvKeyRef == dsvKey) {
        ++m_omSetSkips;
        p0OmSetOk = true;
    } else {
    if (s_omsetFaults.load(std::memory_order_relaxed) >= 32u) {
        if (!s_omsetLatchLogged.exchange(true, std::memory_order_relaxed)) {
            MCLA_LOG_ERROR(
                "OMSET-FAULT-LATCHED after 32 faults -- every later draw is "
                "refused WITHOUT calling OMSetRenderTargets; the first 32 "
                "OMSET-FAULT rows carry the arguments and device state");
        }
        if (g_p0BlackProbe && desc.hasRt) {
            ++m_bfRefused;
            if (desc.xenosPrimType == 8u && desc.indexCount == 6u) ++m_bfRefusedQuad;
            m_bfRefuseWhy |= 4u;
        }
        { m_drawRefuseLine = __LINE__; return false; }
    }
    unsigned long omsetCode = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE safeRtvs[4] = {};
    const D3D12_CPU_DESCRIPTOR_HANDLE* rtvArray = nullptr;
    for (uint32_t i = 0; i < p0EffectiveRtvFormats.size(); ++i)
        p0EffectiveRtvFormats[i] = i < 4u ? static_cast<uint32_t>(passTargets.rtvFormats[i]) : 0u;
    p0EffectiveRtvKnown.fill(false);
    if (passTargets.rtvCount > 0) {
        for (uint32_t i = 0; i < passTargets.rtvCount && i < 4u; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = passTargets.rtvHandles[i];
            if (h.ptr == 0 && i == 0 && passTargets.rtvCount == 1u) h = rtvHandle;
            if (h.ptr == 0) {
                p0EffectiveRtvFormats[i] = static_cast<uint32_t>(passTargets.rtvFormats[i]);
                h = EnsureGuestNullRtv(passTargets.rtvFormats[i]);
            }
            p0EffectiveRtvKnown[i] = p0EffectiveRtvFormats[i] != DXGI_FORMAT_UNKNOWN;
            safeRtvs[i] = h;
        }
        rtvArray = safeRtvs;
    }
    if (!TryOMSetRenderTargets(cl, passTargets.rtvCount, rtvArray, FALSE, pDsv,
                               &omsetCode)) {
        const uint32_t fn =
            s_omsetFaults.fetch_add(1, std::memory_order_relaxed) + 1;
        const HRESULT removed =
            m_device ? m_device->GetDeviceRemovedReason() : E_FAIL;
        if (fn <= 8 || (fn % 200) == 0) {
            MCLA_LOG_ERROR(
                "OMSET-FAULT #{} code=0x{:08X} list={} rtv={:X} dsvPtr={} "
                "dsv={:X} dsvHeap={} rtvHeap={} frameIndex={} presented={} "
                "fence={} omCalls={} omSkips={} drawsThisFrame={} maxFrame={} "
                "drawsIssued={} hasDraw={} drewGuestRt={} lastPresentHr={:08X} "
                "deviceRemoved=0x{:08X} drawverts={} drawidx={} indexed={} "
                "stride={} topo={} prim={} psoCache={} texPool={}",
                fn, static_cast<unsigned>(omsetCode),
                static_cast<const void*>(cl),
                static_cast<unsigned>(rtvHandle.ptr & 0xFFFFFFFFu),
                pDsv ? 1 : 0,
                static_cast<unsigned>(pDsv ? (pDsv->ptr & 0xFFFFFFFFu) : 0u),
                static_cast<const void*>(m_guestDsvHeap.Get()),
                static_cast<const void*>(m_rtvHeap.Get()), m_frameIndex,
                m_presentedFrames, m_currentFenceValue, m_omSetCalls,
                m_omSetSkips, m_drawsThisFrame, m_maxDrawsThisFrame,
                m_stats.drawsIssued,
                m_batchDrawFrameHasDraw ? 1 : 0,
                m_drawsIntoGuestRt ? 1 : 0,
                static_cast<uint32_t>(m_lastPresentHr),
                static_cast<uint32_t>(removed),
                desc.vertexCount, desc.indexCount, desc.indexed ? 1 : 0,
                desc.vertexStride, static_cast<unsigned>(desc.topology),
                desc.xenosPrimType, m_pipelineCache.Size(),
                m_texturePoolSlots.size());
            if (m_infoQueue && fn <= 6u) {
                const uint64_t nMsgs = m_infoQueue->GetNumStoredMessages();
                MCLA_LOG_ERROR("D3D12-INFOQUEUE-DUMP stored={} -- first {} shown",
                               nMsgs, nMsgs < 6u ? nMsgs : 6u);
                const uint64_t show = nMsgs < 6u ? nMsgs : 6u;
                for (uint64_t i = 0; i < show; ++i) {
                    alignas(8) uint8_t buf[2048];
                    SIZE_T len = 0;
                    const HRESULT gh = m_infoQueue->GetMessage(
                        static_cast<UINT64>(i), reinterpret_cast<D3D12_MESSAGE*>(buf),
                        &len);
                    if (FAILED(gh) || len < sizeof(D3D12_MESSAGE)) {
                        MCLA_LOG_ERROR("D3D12-INFOQUEUE-GET {} hr=0x{:08X} len={}",
                                       i, static_cast<uint32_t>(gh),
                                       static_cast<unsigned long long>(len));
                        continue;
                    }
                    auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf);
                    const char* descPtr =
                        reinterpret_cast<const char*>(buf) + sizeof(D3D12_MESSAGE);
                    const size_t descLen = len > sizeof(D3D12_MESSAGE)
                        ? len - sizeof(D3D12_MESSAGE) : 0;
                    MCLA_LOG_ERROR(
                        "D3D12-INFOQUEUE-GET {} id={} sev={} desc={}",
                        i, static_cast<unsigned>(msg->ID),
                        static_cast<unsigned>(msg->Severity),
                        std::string(descPtr, descLen).substr(0, 900));
                }
            }
        }
        { m_drawRefuseLine = __LINE__; return false; }
    }
        ++m_omSetCalls;
        boundTargetsValidRef = true;
        boundRtvKeyRef = rtvKey;
        boundDsvKeyRef = dsvKey;
        p0OmSetOk = true;
    }
    {
        static std::atomic<uint32_t> s_targetLogCount{0};
        const uint32_t tlN = s_targetLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
        static std::atomic<uint32_t> s_rectTargetLog{0};
        uint32_t rN = 0;
        if (desc.xenosPrimType == 8u) {
            rN = s_rectTargetLog.fetch_add(1, std::memory_order_relaxed) + 1;
        }
        if (tlN <= 10 || (rN > 0 && (rN <= 20 || (rN % 500) == 0)) || (tlN % 2000) == 0) {
            MCLA_LOG_DEBUG("TEMP-G6-TARGET #{} (rect#{}) drawsIssued={} xenosPrim={} topo={} targetW={} targetH={} target={} rtvValid={} rtFormat={}",
                           tlN, rN, m_stats.drawsIssued, desc.xenosPrimType, static_cast<unsigned>(desc.topology),
                           targetW, targetH,
                           m_drawsIntoGuestRt ? "GUEST_RT" : "SWAPCHAIN_BACKBUFFER",
                           m_guestRtValid ? 1 : 0, static_cast<unsigned>(m_guestRtFormat));
        }
    }

    {

        static bool s_gateNoteLogged = false;
        if (!s_gateNoteLogged) {
            s_gateNoteLogged = true;
            MCLA_LOG_INFO("clip_disable rescale: {}", renderer::kClipDisableRescaleGateNote);
        }
    }

    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    const D3D12_VIEWPORT aspectVp = (!m_drawsIntoGuestRt && m_graphicsSettings.aspectCorrection)
        ? GetAspectCorrectViewport(ScanAspectOr(GuestAspectRatio())) : D3D12_VIEWPORT{};
    ComputeDrawViewportAndScissor(m_drawsIntoGuestRt, targetW, targetH, desc,
                                  m_graphicsSettings, m_width, m_height, aspectVp, viewport, scissor);
    DcMark(4);

    if (viewportValidRef && ViewportEquals(lastViewportRef, viewport) &&
        ScissorEquals(lastScissorRef, scissor)) {

    } else {
        cl->RSSetViewports(1, &viewport);
        cl->RSSetScissorRects(1, &scissor);
        lastViewportRef = viewport;
        lastScissorRef = scissor;
        viewportValidRef = true;
    }

    if (boundTopoRef != desc.topology) { cl->IASetPrimitiveTopology(desc.topology); boundTopoRef = desc.topology; }
    cl->IASetVertexBuffers(0, streamCount, vbViews);

    D3D12_INDEX_BUFFER_VIEW ibView = {};
    if (desc.indexed) {
        ibView.BufferLocation = ibGpu;

        ibView.SizeInBytes = effectiveIbSize;
        ibView.Format = desc.indexFormat;
        cl->IASetIndexBuffer(&ibView);
    }

    D3D12_GPU_DESCRIPTOR_HANDLE& boundSrvTableGpuRef = rec ? rec->boundSrvTableGpu : s_boundSrvTableGpu;
    D3D12_GPU_DESCRIPTOR_HANDLE& boundSamplerTableGpuRef = rec ? rec->boundSamplerTableGpu : s_boundSamplerTableGpu;
    D3D12_GPU_VIRTUAL_ADDRESS& boundCbGpuRef = rec ? rec->boundCbGpu : s_boundCbGpu;
    D3D12_GPU_VIRTUAL_ADDRESS& boundPsGpuRef = rec ? rec->boundPsGpu : s_boundPsGpu;
    if (boundRootSigRef != m_rootSignature.Get()) {
        cl->SetGraphicsRootSignature(m_rootSignature.Get());
        boundRootSigRef = m_rootSignature.Get();
        boundSrvTableGpuRef = {};
        boundSamplerTableGpuRef = {};
        boundCbGpuRef = 0;
        boundPsGpuRef = 0;
    }

    if (desc.rawVb && !desc.usePrecompiledPipeline) cl->SetGraphicsRootShaderResourceView(4, vbGpu);
    DcMark(5);

    const uint64_t cbHash = desc.vsConstPreHash
        ? desc.vsConstPreHash
        : FnvaBankHash4096(desc.guestConstBytes, desc.guestConstBytesSize);
    const uint64_t psHash = desc.psConstPreHash
        ? desc.psConstPreHash
        : FnvaBankHash4096(desc.guestPsConstBytes, desc.guestPsConstBytesSize);
    if (BindOrUploadConstantBanks(*this, desc, cbHash, psHash, cl, rec,
                                  m_beginFrameBegins, m_uploadMap != nullptr,
                                  m_drawsIntoGuestRt, m_activeRt != nullptr,
                                  true, rec ? nullptr : &m_constBankDraws,
                                  desc.psProgramHash)) {
    } else {
        ++g_textureBindRefusals;
        MCLA_LOG_ERROR("D3D12Backend: draw refused: no upload-arena space for the {}B root CBV "
                       "(b0); the shader would read an unbound constant buffer",
                       renderer::kShaderConstantBankBytes);
        AbandonFrame("draw:no-constant-bank");
        { m_drawRefuseLine = __LINE__; return false; }
    }

    DcMark(6);
    ID3D12PipelineState* pso = pipeline;
    if (boundPsoRef != pso) { cl->SetPipelineState(pso); boundPsoRef = pso; }
    p0PsoSetOk = true;
    if (p0OmSetOk && p0PsoSetOk && p0_audit::Global().Enabled(p0_audit::kMaskPsoRtv)) {
        p0_audit::P0PsoRtvSnapshot snapshot;
        snapshot.commandOrder = desc.commandOrder;
        snapshot.psoKnown = desc.psoRtvKnown;
        snapshot.omSetRenderTargetsOk = p0OmSetOk;
        snapshot.setPipelineStateOk = p0PsoSetOk;
        snapshot.depthOnly = passTargets.rtvCount == 0 && passTargets.hasDsv;
        snapshot.psoCount = desc.psoRtvCount;
        snapshot.psoMask = desc.psoRtvMask;
        snapshot.psoFormats = desc.psoRtvFormats;
        snapshot.rtvCount = static_cast<uint8_t>(passTargets.rtvCount);
        snapshot.rtvMask = passTargets.rtActiveMask;
        snapshot.rtvFormats = p0EffectiveRtvFormats;
        snapshot.rtvSlotKnown = p0EffectiveRtvKnown;
        AuditPsoRtv(snapshot, rec ? rec->index : 0u);
    }
    if (desc.stencilOn) {
        int32_t& sr = rec ? rec->boundStencilRef : s_boundStencilRef;
        const uint32_t sn = g_stencilDraws.fetch_add(1, std::memory_order_relaxed) + 1;
        if (sn == 1 || (sn % 2000) == 0)
            MCLA_LOG_WARN("STENCIL-STATS draws_with_stencil={} ref_changes={} lastRef={}", sn, g_stencilRefSets.load(), desc.stencilRef);
        if (sr != int32_t(desc.stencilRef)) {
            cl->OMSetStencilRef(desc.stencilRef);
            sr = int32_t(desc.stencilRef);
            g_stencilRefSets.fetch_add(1, std::memory_order_relaxed);
        }
    }

    {
        static std::atomic<uint64_t> s_psoBoundLog{0};
        const uint64_t bn = s_psoBoundLog.fetch_add(1, std::memory_order_relaxed) + 1;
        ++m_psoBoundDraws;
        if (ShouldLogRefusal(bn)) {
            MCLA_LOG_INFO("PC-PSO-BOUND #{} pso={:p} vertices={} indexed={} "
                          "indexCount={} stride={} -- a non-null cache-produced "
                          "PSO was bound, so one exists. NOT a claim about its "
                          "render targets; pair with CP-COLORFMT-BOUND and "
                          "D3D12-RTV-FORMAT.",
                          bn, static_cast<const void*>(pso), desc.vertexCount,
                          desc.indexed ? 1u : 0u, desc.indexCount,
                          desc.vertexStride);
        }
    }

    ++m_cachePipelineDraws;

    if (PixProbeEnabled()) {
        s_pixprobePsHash = psHash;
        s_pixprobePsProgHash = desc.psProgramHash;
        s_pixprobeDrawSeq = static_cast<uint64_t>(m_cachePipelineDraws);
    }

    drawIssuedRef = false;

    static std::atomic<uint64_t> s_cacheDrawLog{0};
    const uint64_t cdN = s_cacheDrawLog.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ShouldLogRefusal(cdN)) {
        MCLA_LOG_INFO("D3D12Backend: draw #{} issued through a cache-produced PSO "
                      "(not the test PSO) -- F-653; pair with PC-RECT-OFFERED and "
                      "geomStageCreated for the per-variant counts",
                      m_cachePipelineDraws);
    }

    static std::atomic<uint64_t> s_perfCensusDraws{0};
    const uint64_t pcDraw = s_perfCensusDraws.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pcDraw == 1 || (pcDraw % 100000) == 0) {
        MCLA_LOG_WARN("OPT-PERF-CENSUS #{} texSetHits={} texSetMiss={} cbTableHits={} cbUploads={}",
                      pcDraw,
                      s_texSetHits.load(std::memory_order_relaxed),
                      s_texSetMisses.load(std::memory_order_relaxed),
                      s_cbTableHits.load(std::memory_order_relaxed),
                      s_cbTableUploads.load(std::memory_order_relaxed));
    }

    DcMark(7);
    static const bool s_f9Garage = F9GarageT13Enabled();
    F9T13Bind f9T13;
    F9T13Bind* const f9T13Out =
        (s_f9Garage && g_f9State.load(std::memory_order_relaxed) == 2) ? &f9T13 : nullptr;
    const bool traceS13 = f9T13Out && desc.vsProgramHash == kF9UvDiagVs &&
        desc.psProgramHash == kF9UvDiagPs && m_drawsIntoGuestRt && m_activeRt &&
        m_activeRt->base == 0x400u;
    const bool traceS15 = ReflShadowEnabled() && desc.psProgramHash == kReflShadowPs &&
        g_f9State.load(std::memory_order_relaxed) == 2;
    const auto textureBindListClosed = [&]() {
        if (rec ? rec->listOpen : m_mainListOpen) return false;
        if (rec) {
            rec->failedAbort = true;
        } else if (m_inFrame) {
            AbandonFrame("draw:main-list-closed-after-bind");
        }
        RecordSilentDrawReturn(rec ? "rec-list-closed" : "main-list-closed-after-bind");
        m_drawRefuseLine = __LINE__;
        return true;
    };
    F9SmpProv f9Smp;
    if (!desc.usePrecompiledPipeline) {
        const bool timeBind = TempPerfStagesEnabled();
        bool& heapsBoundRef = rec ? rec->heapsBound : s_heapsBound;
        D3D12_GPU_DESCRIPTOR_HANDLE& srvTableGpuRef = rec ? rec->srvTableGpu : m_currentSrvTableGpu;
        D3D12_GPU_DESCRIPTOR_HANDLE& samplerTableGpuRef = rec ? rec->samplerTableGpu : m_samplerTableGpu;
        if (desc.guestTextures && desc.guestTextureCount) {
            static std::atomic<uint32_t> s_tmpWb{0};
            bool wantWbLog = false;
            uint32_t wbIdx = 0;
            uint64_t tmpRef0 = 0;
            if (desc.indexed) {
                wbIdx = s_tmpWb.fetch_add(1) + 1;
                wantWbLog = ((wbIdx - 1) % 1500) == 0 && spdlog::should_log(spdlog::level::warn);
                if (wantWbLog) {
                    for (uint32_t i = 0; i < 32; ++i) tmpRef0 += g_textureImportRefusals[i];
                    tmpRef0 += g_textureBindRefusals;
                }
            }
            const int64_t tbB0 = timeBind ? DcNowNs() : 0;
            const uint32_t tmpBound = BindGuestTexturesUnlocked(desc.guestTextures, desc.guestTextureCount, rec,
                                                                 desc.commandOrder, desc.psProgramHash, f9T13Out);
            if (textureBindListClosed()) return false;
            if (timeBind) g_tbAcc[0] += DcNowNs() - tbB0;
            if (wantWbLog) {
                const uint64_t tmpRef1 = [] { uint64_t t = 0; for (uint32_t i = 0; i < 32; ++i) t += g_textureImportRefusals[i]; return t + g_textureBindRefusals; }();
                std::string ts;
                for (uint32_t i = 0; i < desc.guestTextureCount && i < 8; ++i) {
                    const auto& g = desc.guestTextures[i];
                    ts += fmt::format(" [idx={} d1={:02X}{:02X}{:02X}{:02X} d2={:02X}{:02X}{:02X}{:02X} pay={} bytes={}]", g.descriptorIndex,
                        g.descriptorBytes[4], g.descriptorBytes[5], g.descriptorBytes[6], g.descriptorBytes[7],
                        g.descriptorBytes[8], g.descriptorBytes[9], g.descriptorBytes[10], g.descriptorBytes[11],
                        g.mipPayloads[0] ? 1 : 0, g.mipBytes[0]);
                }
                MCLA_LOG_WARN("TEMP-WORLD-BIND #{} count={} bound={} newRefusals={} indexCount={} srvTableGpu={:X}{}",
                    wbIdx, desc.guestTextureCount, tmpBound, tmpRef1 - tmpRef0, desc.indexCount, srvTableGpuRef.ptr, ts);
            }
        } else if (m_srvHeap) {
            srvTableGpuRef = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
        }
        const int64_t tbS0 = timeBind ? DcNowNs() : 0;
        p0_audit::P0SamplerOwner legacySamplerOwner;
        if (GuestSamplerTableEnabled()) {
            if (desc.hasGuestSamplerTable) {
                uint32_t activeMask = desc.activeSamplerMask;
                if (activeMask == 0 && desc.guestTextures && desc.guestTextureCount > 0) {
                    for (uint32_t ti = 0; ti < desc.guestTextureCount; ++ti) {
                        if (desc.guestTextures[ti].mipPayloads[0] != nullptr || desc.guestTextures[ti].contentId != 0) {
                            activeMask |= (1u << desc.guestTextures[ti].descriptorIndex);
                        }
                    }
                }
                if (!BindGuestSamplerTableInternal(desc.guestSamplerTable, desc.guestSamplerMask, cl,
                                                   heapsBoundRef, samplerTableGpuRef,
                                                   boundSamplerTableGpuRef, boundRootSigRef, activeMask,
                                                   &boundSrvTableGpuRef, desc.commandOrder, &legacySamplerOwner)) {
                    boundSamplerTableGpuRef = {};
                }
            } else if (desc.hasGuestSampler) {
                if (!BindGuestSamplerInternal(desc.guestSampler, cl, heapsBoundRef, samplerTableGpuRef,
                                              boundSamplerTableGpuRef, boundRootSigRef, desc.commandOrder,
                                              &legacySamplerOwner)) {
                    boundSamplerTableGpuRef = {};
                }
            }
        } else if (desc.hasGuestSampler) {
            if (!BindGuestSamplerInternal(desc.guestSampler, cl, heapsBoundRef, samplerTableGpuRef,
                                          boundSamplerTableGpuRef, boundRootSigRef, desc.commandOrder,
                                          &legacySamplerOwner)) {
                boundSamplerTableGpuRef = {};
            }
        }
        const int64_t tbS1 = timeBind ? DcNowNs() : 0;
        BindDecodedTextureInternal(cl, srvTableGpuRef, heapsBoundRef, samplerTableGpuRef,
                                   boundSrvTableGpuRef, boundSamplerTableGpuRef, boundRootSigRef,
                                   &legacySamplerOwner);
        if (traceS13 || traceS15) {
            f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpLegacy);
            if (!GuestSamplerTableEnabled()) f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpSingleRoot);
            if (desc.hasGuestSamplerTable && GuestSamplerTableEnabled())
                f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpTable);
            else if (desc.hasGuestSampler)
                f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpSingle);
            if (legacySamplerOwner.internOk) f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpInternOk);
            if (legacySamplerOwner.neutralFallback) f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpNeutral);
            f9Smp.ownerHeapIndex = legacySamplerOwner.heapIndex;
            f9Smp.ownerBase = legacySamplerOwner.base;
            f9Smp.ownerHandle = legacySamplerOwner.handle;
            f9Smp.ownerHeap = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(legacySamplerOwner.heap));
            f9Smp.boundHeap = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(BoundSamplerHeapForList(cl)));
            f9Smp.rootTable = boundSamplerTableGpuRef.ptr;
            f9Smp.ownerDescSize = legacySamplerOwner.descriptorSize;
            if (legacySamplerOwner.internOk) {
                if (f9Smp.ownerHeap != 0 && f9Smp.ownerHeap == f9Smp.boundHeap)
                    f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpHeapMatch);
                if (heapsBoundRef && boundRootSigRef == m_rootSignature.Get() &&
                    f9Smp.rootTable != 0 && f9Smp.rootTable == f9Smp.ownerHandle)
                    f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpRootMatch);
            }
            if (traceS13) {
                uint8_t s13State = kF9S13NotRecorded;
                uint64_t s13Rec = 0;
                if ((f9Smp.flags & kF9SmpPrecompiled) != 0u) {
                    s13State = kF9S13Precompiled;
                } else if ((f9Smp.flags & kF9SmpLegacy) == 0u ||
                           (f9Smp.flags & (kF9SmpTable | kF9SmpSingle)) == 0u) {
                    s13State = kF9S13NotRecorded;
                } else if ((f9Smp.flags & kF9SmpSingleRoot) != 0u) {
                    s13State = kF9S13LegacySingleRoot;
                } else if ((f9Smp.flags & kF9SmpInternOk) == 0u) {
                    s13State = kF9S13InternFailed;
                } else {
                    const uint32_t s13Heap = legacySamplerOwner.heapIndex;
                    const uint64_t s13Off = legacySamplerOwner.handle >= legacySamplerOwner.heapBaseGpu
                        ? legacySamplerOwner.handle - legacySamplerOwner.heapBaseGpu : UINT64_MAX;
                    const uint64_t s13SlotIdx = legacySamplerOwner.base + kF9S13Slot;
                    const bool s13Bounds =
                        legacySamplerOwner.heap != nullptr && s13Heap < kSamplerHeapCount &&
                        m_samplerHeaps[s13Heap].heap.Get() == legacySamplerOwner.heap &&
                        legacySamplerOwner.descriptorSize != 0u && s13Off != UINT64_MAX &&
                        s13Off % legacySamplerOwner.descriptorSize == 0u &&
                        s13Off / legacySamplerOwner.descriptorSize == legacySamplerOwner.base &&
                        legacySamplerOwner.descriptorCount == kSamplerBlockSize &&
                        s13SlotIdx < legacySamplerOwner.heapDescriptorCount &&
                        legacySamplerOwner.base % kSamplerBlockSize == 0u &&
                        legacySamplerOwner.base / kSamplerBlockSize < kMaxSamplerBlocks;
                    if (!s13Bounds) {
                        s13State = kF9S13Invalid;
                    } else {
                        const uint32_t s13Block = static_cast<uint32_t>(legacySamplerOwner.base / kSamplerBlockSize);
                        const uint64_t raw = m_f9S13Desc[s13Heap * kMaxSamplerBlocks + s13Block].load(
                            std::memory_order_relaxed);
                        uint32_t layer = 0, filter = 0, addrU = 0, addrV = 0;
                        if (!F9S13Unpack(raw, s13Heap, s13Block, layer, filter, addrU, addrV)) {
                            s13State = kF9S13RecordAbsent;
                        } else {
                            s13Rec = raw;
                            const bool confirmed =
                                (f9Smp.flags & (kF9SmpHeapMatch | kF9SmpRootMatch)) ==
                                (kF9SmpHeapMatch | kF9SmpRootMatch);
                            if (!confirmed) s13State = kF9S13OwnerUnconfirmed;
                            else if (layer == kF9S13LayerGuest) s13State = kF9S13ConfirmedGuest;
                            else if (layer == kF9S13LayerNeutralFill) s13State = kF9S13ConfirmedNeutralFill;
                            else s13State = kF9S13ConfirmedNeutralBlock;
                        }
                    }
                }
                f9Smp.s13State = s13State;
                f9Smp.s13Rec = s13Rec;
            }
            if (traceS15) {
                uint8_t s15State = kF9S13NotRecorded;
                uint64_t s15Rec = 0;
                if ((f9Smp.flags & kF9SmpLegacy) == 0u ||
                    (f9Smp.flags & (kF9SmpTable | kF9SmpSingle)) == 0u) {
                    s15State = kF9S13NotRecorded;
                } else if ((f9Smp.flags & kF9SmpSingleRoot) != 0u) {
                    s15State = kF9S13LegacySingleRoot;
                } else if ((f9Smp.flags & kF9SmpInternOk) == 0u) {
                    s15State = kF9S13InternFailed;
                } else if ((f9Smp.flags & kF9SmpSingle) != 0u) {
                    s15State = kF9S13RecordAbsent;
                } else {
                    const uint32_t s15Heap = legacySamplerOwner.heapIndex;
                    const uint64_t s15Off = legacySamplerOwner.handle >= legacySamplerOwner.heapBaseGpu
                        ? legacySamplerOwner.handle - legacySamplerOwner.heapBaseGpu : UINT64_MAX;
                    const uint64_t s15SlotIdx = legacySamplerOwner.base + kF9S15Slot;
                    const bool s15Bounds =
                        legacySamplerOwner.heap != nullptr && s15Heap < kSamplerHeapCount &&
                        m_samplerHeaps[s15Heap].heap.Get() == legacySamplerOwner.heap &&
                        legacySamplerOwner.descriptorSize != 0u && s15Off != UINT64_MAX &&
                        s15Off % legacySamplerOwner.descriptorSize == 0u &&
                        s15Off / legacySamplerOwner.descriptorSize == legacySamplerOwner.base &&
                        legacySamplerOwner.descriptorCount == kSamplerBlockSize &&
                        s15SlotIdx < legacySamplerOwner.heapDescriptorCount &&
                        legacySamplerOwner.base % kSamplerBlockSize == 0u &&
                        legacySamplerOwner.base / kSamplerBlockSize < kMaxSamplerBlocks;
                    if (!s15Bounds) {
                        s15State = kF9S13Invalid;
                    } else {
                        const uint32_t s15Block = static_cast<uint32_t>(legacySamplerOwner.base / kSamplerBlockSize);
                        const uint64_t raw = m_f9S15Desc[s15Heap * kMaxSamplerBlocks + s15Block].load(
                            std::memory_order_relaxed);
                        uint32_t layer = 0, filter = 0, addrU = 0, addrV = 0;
                        if (!F9S15Unpack(raw, s15Heap, s15Block, layer, filter, addrU, addrV)) {
                            s15State = kF9S13RecordAbsent;
                        } else {
                            s15Rec = raw;
                            const bool confirmed =
                                (f9Smp.flags & (kF9SmpHeapMatch | kF9SmpRootMatch)) ==
                                (kF9SmpHeapMatch | kF9SmpRootMatch);
                            if (!confirmed) s15State = kF9S13OwnerUnconfirmed;
                            else if (layer == kF9S13LayerGuest) s15State = kF9S13ConfirmedGuest;
                            else if (layer == kF9S13LayerNeutralFill) s15State = kF9S13ConfirmedNeutralFill;
                            else s15State = kF9S13ConfirmedNeutralBlock;
                        }
                    }
                }
                f9Smp.s15State = s15State;
                f9Smp.s15Rec = s15Rec;
            }
        }
        if (timeBind) {
            const int64_t sampler = tbS1 - tbS0;
            const int64_t root = DcNowNs() - tbS1;
            g_tbAcc[3] += sampler;
            g_tbAcc[4] += root;
            BindFrameCharge(BindPhase::Sampler, sampler);
            BindFrameCharge(BindPhase::Root, root);
        }
    } else {

        if (desc.guestTextures && desc.guestTextureCount) {
            BindGuestTexturesUnlocked(desc.guestTextures, desc.guestTextureCount, rec, desc.commandOrder,
                                      desc.psProgramHash, f9T13Out);
            if (textureBindListClosed()) return false;
        }
        uint32_t indices[16] = {};
        for (uint32_t t = 0; t < desc.guestTextureCount && t < 16; ++t) {
            indices[t] = desc.guestTextures[t].descriptorIndex;
        }
        UpdatePrecompiledSharedConstants(indices, 16);
        if (traceS13) f9Smp.flags = static_cast<uint16_t>(f9Smp.flags | kF9SmpPrecompiled);
        if (traceS15) f9Smp.s15State = kF9S13Precompiled;
    }

    if (PixProbeEnabled() && !rec) {
        if (desc.usePrecompiledPipeline || !desc.guestTextures || desc.guestTextureCount == 0) {
            s_pixprobeTexCount = 0;
            s_pixprobeCurSamplesSceneColor = false;
            std::memset(s_pixprobeStagedSlots, 0, sizeof(s_pixprobeStagedSlots));
        }
        uint32_t px = 0, py = 0;
        PixProbeXY(px, py);
        const LONG srx = static_cast<LONG>(px * RenderScale());
        const LONG sry = static_cast<LONG>(py * RenderScale());
        const bool inScissor = (srx >= scissor.left && srx < scissor.right &&
                                sry >= scissor.top && sry < scissor.bottom);
        const uint32_t primVerts = desc.indexed ? desc.indexCount : desc.vertexCount;
        const bool is3dSceneDraw =
            m_drawsIntoGuestRt &&
            !desc.usePrecompiledPipeline &&
            passTargets.hasDsv &&
            primVerts > 6u &&
            !s_pixprobeCurSamplesSceneColor &&
            inScissor;
        if (is3dSceneDraw) {
            ++s_pixprobeFrame3dCount;
            s_pixprobe3d.valid = true;
            s_pixprobe3d.psHash = psHash;
            s_pixprobe3d.psProgHash = desc.psProgramHash;
            s_pixprobe3d.drawSeq = static_cast<uint64_t>(m_cachePipelineDraws);
            s_pixprobe3d.rtBase = m_activeRt ? m_activeRt->base : 0u;
            s_pixprobe3d.rtW = targetW;
            s_pixprobe3d.rtH = targetH;
            s_pixprobe3d.primVerts = primVerts;
            s_pixprobe3d.indexed = desc.indexed;
            s_pixprobe3d.hasDsv = passTargets.hasDsv;
            std::memcpy(s_pixprobe3d.stagedSlots, s_pixprobeStagedSlots, sizeof(s_pixprobe3d.stagedSlots));
            s_pixprobe3d.texCount = s_pixprobeTexCount;
            for (uint32_t i = 0; i < s_pixprobeTexCount; ++i) {
                s_pixprobe3d.tex[i] = s_pixprobeTex[i];
            }
            const uint32_t firstBase = (s_pixprobeTexCount > 0) ? s_pixprobeTex[0].base : 0u;
            bool ringUpdated = false;
            for (uint32_t i = 0; i < s_pixprobe3dRingCount; ++i) {
                if (s_pixprobe3dRing[i].psProgHash == desc.psProgramHash &&
                    s_pixprobe3dRing[i].psHash == psHash) {
                    s_pixprobe3dRing[i].lastDrawSeq = s_pixprobe3d.drawSeq;
                    ++s_pixprobe3dRing[i].draws;
                    s_pixprobe3dRing[i].texCount = s_pixprobeTexCount;
                    s_pixprobe3dRing[i].firstTexBase = firstBase;
                    ringUpdated = true;
                    break;
                }
            }
            if (!ringUpdated) {
                uint32_t slot = 0;
                if (s_pixprobe3dRingCount < kPixprobe3dRingCap) {
                    slot = s_pixprobe3dRingCount++;
                } else {
                    for (uint32_t k = 1; k < kPixprobe3dRingCap; ++k) {
                        s_pixprobe3dRing[k - 1] = s_pixprobe3dRing[k];
                    }
                    slot = kPixprobe3dRingCap - 1u;
                }
                s_pixprobe3dRing[slot] = { desc.psProgramHash, psHash, s_pixprobe3d.drawSeq,
                                           1u, s_pixprobeTexCount, firstBase };
            }
        }
    }

    DcMark(8);
    DiagCountDraw(m_drawsIntoGuestRt && m_activeRt ? m_activeRt->base : 0u,
                  (desc.guestColorMask & 0x7u) != 0u);
    {
        static const bool s_rtWriterProbe = std::getenv("MCLA_RT416_PROBE") != nullptr;
        if (s_rtWriterProbe && m_drawsIntoGuestRt && m_activeRt && m_activeRt->base == 0x1A0u) {
            static std::atomic<uint32_t> s_w{0};
            const uint32_t wn = s_w.fetch_add(1) + 1;
            if (wn <= 40u || (wn % 64u) == 0u)
                MCLA_LOG_WARN("RT1A0-WRITE #{} frame={} seq={} vs={:016X} ps={:016X} blend={:08X} mask={:08X} depth={:08X} target={}x{}",
                              wn, m_beginFrameBegins, static_cast<uint64_t>(m_cachePipelineDraws),
                              desc.vsProgramHash, desc.psProgramHash, desc.guestBlendControl0,
                              desc.guestColorMask, desc.guestDepthControl, targetW, targetH);
        }
    }
    {
        static std::atomic<uint32_t> s_i{0}, s_n{0};
        const uint32_t c = desc.indexed ? ++s_i : ++s_n;
        if (c <= 4 || (c % (desc.indexed ? 1000u : 20000u)) == 0)
            MCLA_LOG_INFO("TEMP-3D-D3D12 {} #{} cnt={} vp={}x{}", desc.indexed ? "indexed" : "nonindexed", c,
                          desc.indexed ? desc.indexCount : desc.vertexCount, m_width, m_height);
    }

    uint32_t f9Slot = UINT32_MAX, f9X = 0, f9Y = 0;

    static const bool s_f9DepthOnly = MclaEnvFlagOn("MCLA_F9_DEPTHONLY");
    const bool f9DepthOnly = s_f9DepthOnly && !drawTarget && passTargets.hasDsv && m_drawsIntoGuestRt;
    if (g_f9State.load(std::memory_order_relaxed) == 2 && (drawTarget || f9DepthOnly) && g_f9Draws.size() < 20000u) {
        D3D12_RESOURCE_DESC rd{};
        if (drawTarget) rd = drawTarget->GetDesc();
        else { rd.Width = targetW; rd.Height = targetH; rd.SampleDesc.Count = 0; }
        const bool isBb = m_frameIndex < kBufferCount && drawTarget == m_renderTargets[m_frameIndex].Get();

        static const bool s_f9VpFrac = MclaEnvFlagOn("MCLA_F9_VPFRAC");
        const float fx = isBb ? g_f9BbX : s_f9VpFrac ? viewport.TopLeftX + g_f9U * viewport.Width : g_f9U * static_cast<float>(rd.Width);
        const float fy = isBb ? g_f9BbY : s_f9VpFrac ? viewport.TopLeftY + g_f9V * viewport.Height : g_f9V * static_cast<float>(rd.Height);
        const bool inRt = fx >= 0.0f && fy >= 0.0f && fx < static_cast<float>(rd.Width) && fy < static_cast<float>(rd.Height);
        const LONG ix = static_cast<LONG>(fx), iy = static_cast<LONG>(fy);
        if (inRt && fx >= viewport.TopLeftX && fx < viewport.TopLeftX + viewport.Width &&
            fy >= viewport.TopLeftY && fy < viewport.TopLeftY + viewport.Height &&
            ix >= scissor.left && ix < scissor.right && iy >= scissor.top && iy < scissor.bottom) {
            F9Draw d;
            d.seq = static_cast<uint64_t>(m_cachePipelineDraws);
            d.commandOrder = desc.commandOrder;
            d.psSource = desc.f9PsSource;
            d.vsHash = desc.vsProgramHash; d.psHash = desc.psProgramHash; d.psBank = psHash; d.vsBank = cbHash;
            d.prim = desc.xenosPrimType; d.indexed = desc.indexed;
            d.verts = desc.indexed ? desc.indexCount : desc.vertexCount;
            d.vbKey = desc.vbDedupeKey;
            d.cachedIbGpu = static_cast<uint64_t>(desc.cachedIndexGpu);
            d.ibBytes = desc.indexBytesSize;
            d.ifmt = static_cast<uint32_t>(desc.indexFormat);
            d.vstride = desc.vertexStride;
            d.startIdx = desc.startIndexLocation;
            d.baseVtx = desc.baseVertexLocation;
            d.guestRt = m_drawsIntoGuestRt; d.hasDsv = passTargets.hasDsv;
            d.rtBase = f9DepthOnly ? (desc.rtDepthInfo & 0xFFFu) | 0xD0000000u
                                   : (m_drawsIntoGuestRt && m_activeRt) ? m_activeRt->base : 0u;
            d.rtW = static_cast<uint32_t>(rd.Width); d.rtH = rd.Height; d.samples = rd.SampleDesc.Count; d.fmt = rd.Format;
            d.hx = static_cast<uint32_t>(ix); d.hy = static_cast<uint32_t>(iy);
            d.blend = desc.guestBlendControl0; d.mask = desc.guestColorMask; d.depth = desc.guestDepthControl;
            d.stencilRef = desc.stencilRef; d.vp = viewport; d.sc = scissor;
            static const char kSign[4] = {'U', 'S', 'B', 'G'};
            for (uint32_t i = 0; desc.guestTextures && i < desc.guestTextureCount; ++i) {
                native::GuestTextureDesc gd{};
                if (!native::DecodeGuestTextureDescriptor(desc.guestTextures[i].descriptorBytes, gd)) {
                    d.tex += fmt::format("\n      t{} <descriptor did not decode>", desc.guestTextures[i].descriptorIndex);
                    continue;
                }
                DXGI_FORMAT rf = DXGI_FORMAT_UNKNOWN;
                const bool resolved = GetResolvedTexture(gd.baseAddress, nullptr, &rf, desc.commandOrder);
                d.tex += fmt::format("\n      t{} base={:08X} xenosFmt={} {}x{} mips={}..{} sign={}{}{}{} swz={:03X} expAdj={} "
                                     "resolved={}{} lastColourRebind={}",
                                     desc.guestTextures[i].descriptorIndex, gd.baseAddress, gd.xenosFormat, gd.width, gd.height,
                                     gd.mipMinLevel, gd.mipMaxLevel,
                                     kSign[static_cast<uint32_t>(gd.sign[0]) & 3u], kSign[static_cast<uint32_t>(gd.sign[1]) & 3u],
                                     kSign[static_cast<uint32_t>(gd.sign[2]) & 3u], kSign[static_cast<uint32_t>(gd.sign[3]) & 3u],
                                     gd.swizzle, gd.expAdjust, resolved ? 1 : 0,
                                     resolved ? fmt::format("(dxgi={})", static_cast<uint32_t>(rf)) : std::string(),
                                     m_resolvedLastColour.count(gd.baseAddress) ? 1 : 0);
            }
            if (ReflShadowEnabled() && desc.psProgramHash == kReflShadowPs) {
                for (uint32_t i = 0; desc.guestTextures && i < desc.guestTextureCount; ++i) {
                    if (desc.guestTextures[i].descriptorIndex != kReflShadowSlot) continue;
                    d.shadow = t_f9ShadowProducer;
                    d.shadow.slotSeen = 1;
                    break;
                }
            }
            if (F9PsConstantsEnabled() && m_drawsIntoGuestRt && m_activeRt && m_activeRt->base == 0x400u &&
                F9PsSelected(desc.psProgramHash)) {
                d.psConst = F9PsConstCapture(desc.guestPsConstBytes, desc.guestPsConstBytesSize, desc.psProgramHash,
                                             psHash, d.seq, desc.commandOrder);
            }
            F9UvDiagNote(d, desc.guestConstBytes, desc.guestConstBytesSize, desc.vsProgramHash, desc.psProgramHash,
                         viewport);
            F9T13ConstNote(d, desc.guestPsConstBytes, desc.guestPsConstBytesSize, desc.vsProgramHash,
                           desc.psProgramHash);
            d.smp = f9Smp;
            if (f9T13Out) F9GarageT13Capture(cl, d, *f9T13Out, drawTarget);
            if (d.samples == 1u && g_f9RbUsed + 2u <= kF9RbSlots) {
                f9Slot = g_f9RbUsed; g_f9RbUsed += 2u;
                d.rbSlot = f9Slot; f9X = d.hx; f9Y = d.hy;
                F9RecordPixel(cl, drawTarget, f9X, f9Y, f9Slot);
            }
            g_f9Draws.push_back(std::move(d));
        }
    }
    {
        static const char* const clEnv = std::getenv("MCLA_CARLIGHT_TRACE");
        static const char clLevel = (clEnv && clEnv[0] >= '1' && clEnv[0] <= '2') ? clEnv[0] : '\0';
        static const uint64_t clFrames = [] {
            const char* e = std::getenv("MCLA_CARLIGHT_FRAMES");
            return (e && *e) ? std::strtoull(e, nullptr, 10) : 8ull;
        }();
        static const uint64_t clFrom = [] {
            const char* e = std::getenv("MCLA_CARLIGHT_FROM");
            return (e && *e) ? std::strtoull(e, nullptr, 10) : 0ull;
        }();
        static uint64_t clFrame = ~0ull;
        static uint64_t clFrameNo = 0;
        static uint32_t clGuest = 0, clAdd = 0, clMinMax = 0, clAlpha = 0, clAddNoTex = 0, clLines = 0;
        if (clLevel != '\0') {
            const auto inTraceWindow = [&](uint64_t frame) {
                return frame >= clFrom && frame - clFrom < clFrames;
            };
            if (m_frameIndex != clFrame) {
                if (clFrame != ~0ull && (clLevel == '1' || inTraceWindow(clFrameNo))) {
                    MCLA_LOG_WARN("CARLIGHT-FRAME #{} frame={} guestDraws={} additive={} minmax={} "
                                  "alphaBlend={} addNoTex={}",
                                  clFrameNo, clFrame, clGuest, clAdd, clMinMax, clAlpha, clAddNoTex);
                }
                clFrame = m_frameIndex;
                ++clFrameNo;
                clGuest = clAdd = clMinMax = clAlpha = clAddNoTex = clLines = 0;
            }
            const bool window = clLevel == '2' && inTraceWindow(clFrameNo);
            if (m_drawsIntoGuestRt && (clLevel == '1' || window)) {
                ++clGuest;
                const uint32_t ctl = desc.guestBlendControl0;
                const uint32_t cSrc = ctl & 0x1Fu, cOp = (ctl >> 5) & 0x7u, cDst = (ctl >> 8) & 0x1Fu;
                const uint32_t aSrc = (ctl >> 16) & 0x1Fu, aOp = (ctl >> 21) & 0x7u, aDst = (ctl >> 24) & 0x1Fu;
                const bool additive = (cDst == 1u && cOp == 0u);
                const bool minmax = (cOp == 2u || cOp == 3u);
                const bool alphaBlend = (cSrc == 6u && cDst == 7u && cOp == 0u);
                uint32_t t0Base = 0, t0Fmt = 0, t0W = 0, t0H = 0, t0Dxgi = 0;
                bool t0Have = false, t0Resolved = false;
                if (desc.guestTextures && desc.guestTextureCount > 0) {
                    native::GuestTextureDesc gd{};
                    if (native::DecodeGuestTextureDescriptor(desc.guestTextures[0].descriptorBytes, gd)) {
                        t0Have = true; t0Base = gd.baseAddress; t0Fmt = gd.xenosFormat;
                        t0W = gd.width; t0H = gd.height;
                        DXGI_FORMAT rf = DXGI_FORMAT_UNKNOWN;
                        t0Resolved = GetResolvedTexture(t0Base, nullptr, &rf, desc.commandOrder);
                        t0Dxgi = static_cast<uint32_t>(rf);
                    }
                }
                if (additive) { ++clAdd; if (!t0Have) ++clAddNoTex; }
                else if (minmax) ++clMinMax;
                else if (alphaBlend) ++clAlpha;
                if (window || ((additive || minmax) && clLines < 48u)) {
                    ++clLines;
                    D3D12_RESOURCE_DESC cd{};
                    if (drawTarget) cd = drawTarget->GetDesc();
                    const char* kind = additive ? "add" : minmax ? "minmax" : alphaBlend ? "alpha" : "opaque";
                    MCLA_LOG_WARN("CARLIGHT-DRAW frame={} seq={} kind={} prim=0x{:02X} {}{} ps={:016X} "
                                  "rt={:08X} {}x{} fmt={} msaa={} blend={:08X} nextPresent={} order={}",
                                  clFrameNo, static_cast<uint64_t>(m_cachePipelineDraws), kind,
                                  desc.xenosPrimType, desc.indexed ? "idx=" : "vtx=",
                                  desc.indexed ? desc.indexCount : desc.vertexCount, desc.psProgramHash,
                                  (m_activeRt ? m_activeRt->base : 0u), static_cast<uint32_t>(cd.Width),
                                  static_cast<uint32_t>(cd.Height), static_cast<uint32_t>(cd.Format),
                                  cd.SampleDesc.Count, ctl, m_presentedFrames + 1u, desc.commandOrder);
                    MCLA_LOG_WARN("CARLIGHT-STATE c={}-{}-{} a={}-{}-{} mask={:01X} depth={:08X} "
                                  "dsv={} t0={:08X} fmt={} {}x{} resolved={}{}",
                                  cSrc, cOp, cDst, aSrc, aOp, aDst,
                                  desc.guestColorMask, desc.guestDepthControl, passTargets.hasDsv ? 1 : 0,
                                  t0Base, t0Fmt, t0W, t0H, t0Resolved ? 1 : 0,
                                  t0Resolved ? fmt::format("(dxgi={})", t0Dxgi) : std::string());
                }
            }
        }
    }
    {
        static const bool s_vt = std::getenv("MCLA_TEMP_VINYL_TRACE") != nullptr;
        static std::atomic<uint32_t> s_vtn{0};
        static std::atomic<uint32_t> s_vtu{0};
        if (s_vt && desc.guestTextures && !(m_activeRt && (m_activeRt->w == 560u || m_activeRt->w == 1040u))) {
            for (uint32_t ti = 0; ti < desc.guestTextureCount; ++ti) {
                native::GuestTextureDesc gd{};
                if (!native::DecodeGuestTextureDescriptor(desc.guestTextures[ti].descriptorBytes, gd)) continue;
                const uint32_t ba = gd.baseAddress & 0x1FFFFFFFu;
                bool isDest = false;
                for (const auto& d : mcla::native::g_vinylDestBase) isDest |= d.load(std::memory_order_relaxed) == ba;
                if (!isDest && !((ba >= 0x1CDE4000u && ba < 0x1CF3C000u) || (ba >= 0x1D1E4000u && ba < 0x1D33C000u))) continue;
                static std::atomic<uint64_t> s_lastCid{0};
                if (isDest && s_lastCid.exchange(desc.guestTextures[ti].contentId) == desc.guestTextures[ti].contentId) continue;
                if (s_vtu.fetch_add(1) >= 200) break;
                if (isDest) {
                    std::string all;
                    for (uint32_t tj = 0; tj < desc.guestTextureCount; ++tj) {
                        native::GuestTextureDesc g2{};
                        if (native::DecodeGuestTextureDescriptor(desc.guestTextures[tj].descriptorBytes, g2))
                            all += fmt::format(" {}:{:08X}/{}/{}x{}", tj, g2.baseAddress, g2.xenosFormat, g2.width, g2.height);
                    }
                    MCLA_LOG_ERROR("VINYL-USE-TEX ps={:016X} vs={:016X}{}", desc.psProgramHash, desc.vsProgramHash, all);
                }
                DXGI_FORMAT rf = DXGI_FORMAT_UNKNOWN;
                const bool res = GetResolvedTexture(gd.baseAddress, nullptr, &rf, desc.commandOrder);
                MCLA_LOG_ERROR("VINYL-USE list={} dest={} cid={:016X} slot={} fmt={} {}x{} base={:08X} mip={:08X} mips={} res={} dxgi={} ps={:016X} rt={:08X} rtw={}",
                               m_beginFrameBegins, isDest ? 1 : 0, desc.guestTextures[ti].contentId, ti, gd.xenosFormat, gd.width, gd.height, gd.baseAddress, gd.mipAddress, gd.mipMaxLevel, res ? 1 : 0, static_cast<int>(rf),
                               desc.psProgramHash, desc.rtColorInfo, m_activeRt ? m_activeRt->w : 0u);
            }
        }
        if (s_vt && m_drawsIntoGuestRt && m_activeRt && (desc.rtColorInfo & 0x7FFu) == 0u &&
            (m_activeRt->w == 560u || m_activeRt->w == 1040u) && s_vtn.fetch_add(1) < 400) {
            uint32_t t0Base = 0, t0Fmt = 0, t0W = 0, t0H = 0; bool t0Res = false;
            if (desc.guestTextures && desc.guestTextureCount > 0) {
                native::GuestTextureDesc gd{};
                if (native::DecodeGuestTextureDescriptor(desc.guestTextures[0].descriptorBytes, gd)) {
                    t0Base = gd.baseAddress; t0Fmt = gd.xenosFormat; t0W = gd.width; t0H = gd.height;
                    t0Res = GetResolvedTexture(t0Base, nullptr, nullptr, desc.commandOrder);
                }
            }
            MCLA_LOG_ERROR("VINYL-DRAW list={} rtw={} prim=0x{:02X} n={} ps={:016X} vs={:016X} blend={:08X} mask={:X} depth={:08X} dsv={} "
                           "vp={} {:.0f},{:.0f},{:.0f},{:.0f} z={:.2f}-{:.2f} sc={} {},{},{},{} scBr={:08X} ntex={} t0={:08X} fmt={} {}x{} res={} surf={:08X}",
                           m_beginFrameBegins, m_activeRt->w, desc.xenosPrimType, desc.indexed ? desc.indexCount : desc.vertexCount,
                           desc.psProgramHash, desc.vsProgramHash, desc.guestBlendControl0, desc.guestColorMask, desc.guestDepthControl,
                           passTargets.hasDsv ? 1 : 0, desc.guestVpValid ? 1 : 0, desc.guestVpX, desc.guestVpY, desc.guestVpW, desc.guestVpH,
                           desc.guestVpMinZ, desc.guestVpMaxZ, desc.winScissorValid ? 1 : 0, desc.winScissorL, desc.winScissorT,
                           desc.winScissorR, desc.winScissorB, desc.rtScissorBr, desc.guestTextureCount, t0Base, t0Fmt, t0W, t0H,
                           t0Res ? 1 : 0, desc.rtSurfaceInfo);
        }
    }
    if (desc.indexed) {

        cl->DrawIndexedInstanced(desc.indexCount, 1, desc.startIndexLocation,
                                            desc.baseVertexLocation, 0);
    } else {
        cl->DrawInstanced(desc.vertexCount, 1,
                          static_cast<UINT>(desc.baseVertexLocation > 0 ? desc.baseVertexLocation : 0),
                          0);
    }
    if (g_p0BlackProbe && m_drawsIntoGuestRt) {
        ++m_bfGuestRtDraws;
        if (desc.xenosPrimType == 8u && desc.indexCount == 6u) {
            ++m_bfQuadDraws;
            const uint32_t quadBase = m_activeRt ? m_activeRt->base : 0u;
            if (quadBase == 0x2D0u) ++m_bfComposite;
            if (quadBase == 0x2D0u || m_bfQuadDegen == 3u) {
                m_bfQuadBase = quadBase;
                m_bfQuadSeq = static_cast<uint32_t>(m_cachePipelineDraws);
                m_bfQuadDegen = 2u;
                const uint8_t* qb = static_cast<const uint8_t*>(desc.vertexBytes);
                const uint32_t qs = desc.vertexStride;
                if (qb && qs >= 8u && desc.vertexBytesSize >= qs * 3u) {
                    float qp[3][2] = {};
                    for (uint32_t q = 0; q < 3u; ++q) {
                        std::memcpy(&qp[q][0], qb + static_cast<size_t>(q) * qs, 4);
                        std::memcpy(&qp[q][1], qb + static_cast<size_t>(q) * qs + 4u, 4);
                    }
                    const bool qZero = qp[0][0] == 0.0f && qp[0][1] == 0.0f && qp[1][0] == 0.0f &&
                                       qp[1][1] == 0.0f && qp[2][0] == 0.0f && qp[2][1] == 0.0f;
                    const bool qDegen = (qp[1][0] - qp[0][0]) * (qp[2][1] - qp[0][1]) ==
                                        (qp[2][0] - qp[0][0]) * (qp[1][1] - qp[0][1]);
                    m_bfQuadDegen = (qZero || qDegen) ? 1u : 0u;
                    std::memcpy(m_bfQuadPos, qp, sizeof(m_bfQuadPos));
                }
            }
        }
    }
    DcMark(9);
    if (f9Slot != UINT32_MAX) F9RecordPixel(cl, drawTarget, f9X, f9Y, f9Slot + 1u);

    g_occDrawMono.fetch_add(1, std::memory_order_relaxed);
    if (!m_activeOccSlots.empty()) {
        static std::atomic<uint32_t> s_oi{0};
        const uint32_t n = ++s_oi;
        if (n <= 16 || (n % 500) == 0)
            MCLA_LOG_WARN("OCC-DRAW-ISSUED #{} active_queries={} indexed={} count={}", n,
                          m_activeOccSlots.size(), desc.indexed ? 1 : 0,
                          desc.indexed ? desc.indexCount : desc.vertexCount);
    }

    if (rec) {
        rec->drawIssued = true;
        ++rec->drawsIssued;
        if (m_drawsIntoGuestRt) {
            rec->drewIntoGuestRt = true;
        } else {
            rec->wroteBackBuffer = true;
        }
    } else {
        if (m_drawsIntoGuestRt) {
            m_guestRtDrawn = true;
        } else {
            NoteBufferWrite("draw");
        }

        m_stats.drawsIssued++;
        ++m_drawsThisFrame;
    }

    {
        const uint64_t cln = ++m_commandListBoundRows;
        if (ShouldLogRefusal(cln)) {
            const renderer::PipelineCacheStats cst = m_pipelineCache.Stats();
            MCLA_LOG_TRACE(
                "DRAW-COMMANDLIST-BOUND #{} drawsIssued={} pso={:p} "
                "psoIsTestPso={} drawCall=issued "
                "vp=({},{},{},{},{},{}) scissor=({},{},{},{}) "
                "topology={} indexed={} vertexCount={} indexCount={} "
                "startIndex={} baseVertex={} instances=1 "
                "vb=({:016X},{},{}) ibBound={} ib=({:016X},{},{}) "
                "rtvFormat=0x{:08X} "
                "gsOffered={} gsCreated={} gsCompileFailed={} gsUnbuildable={} "
                "gsStageObtained={} gsStageRefused={} cacheHits={} cacheMisses={} "
                "cacheRefusals={} "
                "psoDescReadable=0 inputLayoutReadable=0 "
                "unreadable=DepthEnable,DepthWriteMask,DepthFunc,StencilEnable,"
                "BlendEnable,SrcBlend,DestBlend,RenderTargetWriteMask,CullMode,"
                "FillMode,FrontCounterClockwise,DepthClipEnable,MultisampleEnable,"
                "AntialiasedLineEnable,ConservativeRaster "
                "-- vp/scissor/vb/ib/topology are the exact locals handed to the "
                "command list this draw was recorded on, and vb is in "
                "D3D12_VERTEX_BUFFER_VIEW field order (BufferLocation, "
                "SizeInBytes, StrideInBytes). gs* are this object's own "
                "PipelineCache totals, read after the draw call. psoDescReadable=0 "
                "because the guest draw's pipeline description is built and "
                "consumed in another translation unit and a D3D12 pipeline state "
                "reports none of its own fields; inputLayoutReadable=0 because "
                "input element descriptors are never turned into an input-layout "
                "object in this tree and none is carried into this layer. Both "
                "zeros are absences of an observation, NOT measurements of the "
                "state. Nothing here is forced, defaulted or clamped",
                cln, m_stats.drawsIssued, static_cast<const void*>(pso),
                (pso == m_testPipeline.Get()) ? 1u : 0u,
                viewport.TopLeftX, viewport.TopLeftY, viewport.Width,
                viewport.Height, viewport.MinDepth, viewport.MaxDepth,
                scissor.left, scissor.top, scissor.right, scissor.bottom,
                static_cast<uint32_t>(desc.topology), desc.indexed ? 1u : 0u,
                desc.vertexCount, desc.indexCount, desc.startIndexLocation,
                desc.baseVertexLocation,
                vbViews[0].BufferLocation, vbViews[0].SizeInBytes, vbViews[0].StrideInBytes,
                desc.indexed ? 1u : 0u, ibView.BufferLocation,
                ibView.SizeInBytes, static_cast<uint32_t>(ibView.Format),
                m_boundRtvFormat, renderer::RectangleDrawsOffered(),
                cst.geomStageCreated, cst.geomStageCompileFailed,
                cst.geomStageUnbuildable, cst.geomStageWaited,
                cst.geomStageWaitFailed, cst.hits, cst.misses, cst.refusals);
        }
    }

    drawIssuedRef = true;
    const bool rbRecorded = m_batchDrawFrames ? false : RecordDrawReadback();

    if (!m_drawsIntoGuestRt && !m_batchDrawFrames && !rbRecorded) {
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = drawTarget;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &barrier);
    }

    if (m_batchDrawFrames) {
        m_batchDrawFrameHasDraw = true;
        return true;
    }
    const bool presented = PresentOwnedFrame(FrameOwner::Draw);

    if (rbRecorded) {
        ReportDrawReadback();
    }
    return presented;
}

bool D3D12Backend::EnsureDrawReadback() {
    if (m_readbackDisabled) return false;
    if (m_readbackBuffer && m_readbackW == m_width && m_readbackH == m_height) {
        return true;
    }
    if (!m_device || m_width == 0 || m_height == 0) return false;

    m_readbackBuffer.Reset();

    D3D12_RESOURCE_DESC rbDesc = {};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Format = DXGI_FORMAT_UNKNOWN;
    rbDesc.Width = static_cast<UINT64>(m_width) * m_height * 4u;
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rbDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;

    HRESULT hr = m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                   D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&m_readbackBuffer));
    if (FAILED(hr)) {
        m_readbackBuffer.Reset();
        m_readbackDisabled = true;
        ++m_drawReadbackCreateFailures;
        const uint64_t n = m_drawReadbackCreateFailures;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_WARN("D3D12-DRAW-PIXEL #{} create hr=0x{:08X} -- no pixel value "
                          "will be reported for any draw from now on; this is the "
                          "fifth readback path failing after four measured dead "
                          "ends, and it is counted rather than retried",
                          n, static_cast<uint32_t>(hr));
        }
        return false;
    }
    m_readbackBuffer->SetName(L"mcla-draw-readback");
    m_readbackW = m_width;
    m_readbackH = m_height;

    ID3D12Resource* sampleDescSource =
        (m_drawsIntoGuestRt && m_guestRt)
            ? m_guestRt.Get()
            : m_renderTargets[m_frameIndex].Get();
    D3D12_RESOURCE_DESC backDesc = sampleDescSource
                                        ? sampleDescSource->GetDesc()
                                        : D3D12_RESOURCE_DESC();
    const char* sampleSourceName =
        (m_drawsIntoGuestRt && m_guestRt) ? "guest-rt" : "swapchain-back-buffer";
    UINT numRows = 0;
    UINT64 rowSize = 0, totalBytes = 0;
    m_device->GetCopyableFootprints(&backDesc, 0, 1, 0, &m_readbackFootprint, &numRows,
                                    &rowSize, &totalBytes);
    m_readbackRowPitch = m_readbackFootprint.Footprint.RowPitch;

    const uint64_t n = ++m_drawReadbackCreates;

    const uint32_t backFlags = static_cast<uint32_t>(backDesc.Flags);
    MCLA_LOG_INFO("D3D12-DRAW-PIXEL #{} create hr=0x{:08X} heap=READBACK bytes={} "
                  "rowPitch={} rows={} surface={}x{} flags=0x{:X} -- a "
                  "D3D12_HEAP_TYPE_READBACK buffer IS mappable, which is the one "
                  "thing the DEFAULT, UPLOAD and CUSTOM heaps all refuse. "
                  "F-XXX APPENDED FIELDS: sampleSource={} -- the surface the "
                  "footprint above was taken from, which is the surface this "
                  "readback copies OUT of: the guest's render target when the "
                  "guest's draws land in it, the swap-chain back buffer "
                  "otherwise",
                  n, static_cast<uint32_t>(hr), totalBytes, m_readbackRowPitch,
                  numRows, m_width, m_height, backFlags, sampleSourceName);
    return true;
}

static bool s_readbackCopyAfterDraw = false;
static uint64_t s_readbackDrawSeq = 0;

static uint64_t s_lastSignalledFenceValue = 0;

static uint32_t s_bmpSavedFs = 0;
static uint64_t s_lastBmpFrame = 0;
static std::chrono::steady_clock::time_point s_lastBmpTime{};

static bool IsBmpDumpDue(uint64_t presentedFrames, bool noBound = false) {
    if (!noBound && s_bmpSavedFs >= BmpMax()) {
        return false;
    }
    const uint64_t bmpSkip = BmpSkip();
    if (presentedFrames < bmpSkip) {
        return false;
    }
    if (s_bmpSavedFs == 0) {
        return true;
    }
    const uint64_t bmpEveryMs = BmpEveryMs();
    if (bmpEveryMs != 0) {
        const auto now = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - s_lastBmpTime).count()
                   >= static_cast<int64_t>(bmpEveryMs);
    }
    return presentedFrames >= s_lastBmpFrame + BmpEvery();
}

bool D3D12Backend::RecordDrawReadback() {
    if (m_readbackDisabled) return false;
    if (RenderScale() > 1) return false;

    static const bool s_bmpWanted = MclaEnvFlagOn("MCLA_BMP_DUMP");
    static const bool s_diagReadback = MclaEnvFlagOn("MCLA_CP_READBACK_DIAG");
    if (!s_bmpWanted && !s_diagReadback) return false;

    static const bool s_noBmpBound = MclaEnvFlagOn("MCLA_NO_BMP_READBACK_BOUND");
    static const bool s_noBmpSkipBypassFix = MclaEnvFlagOn("MCLA_NO_BMP_SKIP_BYPASS_FIX");
    const bool bmpBypass = s_bmpWanted && (
        s_noBmpSkipBypassFix
            ? (s_noBmpBound || s_bmpSavedFs < BmpMax())
            : IsBmpDumpDue(m_presentedFrames, s_noBmpBound)
    );
    static bool s_bmpBypassActiveLogged = false;
    if (bmpBypass && !s_bmpBypassActiveLogged) {
        s_bmpBypassActiveLogged = true;
        MCLA_LOG_INFO("D3D12-BMP-BYPASS active at presented={} (skip={} everyMs={} every={})",
                      m_presentedFrames, BmpSkip(), BmpEveryMs(), BmpEvery());
    }
    if (!bmpBypass && m_drawReadbackAttempts >= D3D12Backend::kDrawReadbackMaxReadbacks) {
        if (!m_readbackExhaustedLogged) {
            m_readbackExhaustedLogged = true;
            MCLA_LOG_INFO("D3D12-DRAW-PIXEL exhausted after {} readbacks "
                          "(kDrawReadbackMaxReadbacks={}) -- recording OFF for the "
                          "rest of the process. The bound is deliberate: each "
                          "readback is a GPU->CPU fence wait, and an unbounded "
                          "per-draw wait would be exactly the cost-with-no-"
                          "measurement this path exists to remove",
                          m_drawReadbackAttempts,
                          D3D12Backend::kDrawReadbackMaxReadbacks);
        }
        return false;
    }
    if (!m_commandList || !m_inFrame) return false;
    if (m_frameIndex >= kBufferCount || !m_renderTargets[m_frameIndex]) return false;
    if (!EnsureDrawReadback()) return false;

    ID3D12Resource* sampleSource =
        (m_drawsIntoGuestRt && m_guestRt)
            ? m_guestRt.Get()
            : m_renderTargets[m_frameIndex].Get();
    if (!sampleSource) return false;

    static const bool s_noReadbackFmtGuard = MclaEnvFlagOn("MCLA_NO_READBACK_FORMAT_GUARD");
    if (!s_noReadbackFmtGuard) {
        const D3D12_RESOURCE_DESC srcDesc = sampleSource->GetDesc();
        const auto& fp = m_readbackFootprint.Footprint;
        const UINT64 requiredBytes = m_readbackFootprint.Offset + static_cast<UINT64>(fp.RowPitch) * fp.Height;
        const UINT64 bufBytes = m_readbackBuffer ? m_readbackBuffer->GetDesc().Width : 0;
        if (srcDesc.Format != fp.Format || srcDesc.Width != fp.Width || srcDesc.Height != fp.Height || requiredBytes > bufBytes) {
            static std::atomic<uint32_t> s_skipFmtLogged{0};
            const uint32_t n = s_skipFmtLogged.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 16 || (n % 500) == 0) {
                MCLA_LOG_WARN("D3D12-READBACK-SKIP-FMT #{} srcFmt={} fpFmt={} srcDim={}x{} fpDim={}x{} reqB={} bufB={}",
                              n, static_cast<uint32_t>(srcDesc.Format), static_cast<uint32_t>(fp.Format),
                              srcDesc.Width, srcDesc.Height, fp.Width, fp.Height, requiredBytes, bufBytes);
            }
            return false;
        }
    }

    ++m_drawReadbackAttempts;

    s_readbackCopyAfterDraw = s_drawIssuedOnList;
    s_readbackDrawSeq = static_cast<uint64_t>(m_cachePipelineDraws);

    const D3D12_RESOURCE_STATES sampleState =
        m_drawsIntoGuestRt
            ? D3D12_RESOURCE_STATE_RENDER_TARGET
            : (m_batchDrawFrames ? D3D12_RESOURCE_STATE_PRESENT
                                 : D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = sampleSource;
    b.Transition.StateBefore = sampleState;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);

    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = m_readbackBuffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = m_readbackFootprint;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = sampleSource;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    m_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = sampleState;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);
    if (m_drawsIntoGuestRt) m_guestRtState = sampleState;
    return true;
}

void D3D12Backend::LogRtCacheTable() {
    for (auto& kv : m_rtCache) {
        const auto& e = kv.second;
        MCLA_LOG_WARN("TEMP-RT-CACHE-TAB key={:X} base={} pitch={} msaa={} fmt={} {}x{} draws={} presentSrc={}",
                      kv.first, e.base, e.pitch, e.msaa, static_cast<uint32_t>(e.fmt), e.w, e.h, e.draws,
                      m_presentRt == &e ? 1 : 0);
    }
    for (auto& kv : m_dsCache)
        MCLA_LOG_WARN("TEMP-RT-CACHE-TAB-DS key={:X} {}x{} draws={}", kv.first, kv.second.w, kv.second.h, kv.second.draws);
    for (auto& kv : m_resolved)
        MCLA_LOG_WARN("TEMP-RT-CACHE-TAB-RESOLVED base={:08X} {}x{} fmt={} resolves={}", kv.first, kv.second.w,
                      kv.second.h, static_cast<uint32_t>(kv.second.fmt), kv.second.resolves);
}

DXGI_FORMAT D3D12Backend::GuestDepthDxgiFormat(bool hasRt, uint32_t rtDepthInfo) {
    static const bool on = MclaEnvFlagOn("MCLA_D32_DEPTH");
    return (on && hasRt && ((rtDepthInfo >> 16) & 1u)) ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT;
}

static bool XuvRsDisabled() {
    static const bool s = MclaEnvFlagOn("MCLA_NO_XUV_RS");
    return s;
}

void D3D12Backend::NoteRsResolveBase(uint32_t base) {
    if (RenderScale() <= 1u || XuvRsDisabled() || base == 0) return;
    const uint32_t h = ((base >> 12) * 2654435761u) >> 22;
    uint32_t victim = 0; uint64_t oldest = ~uint64_t(0);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t s = (h + i) & 1023u;
        const uint64_t v = m_rsResolveBases[s].load(std::memory_order_relaxed);
        if (uint32_t(v) == base || v == 0) { victim = s; break; }
        if (v < oldest) { oldest = v; victim = s; }
    }
    m_rsResolveBases[victim].store((uint64_t(m_presentedFrames) << 32) | base, std::memory_order_relaxed);
}

uint32_t D3D12Backend::XuvRsMask(const GuestTextureEntry* entries, uint32_t count, uint32_t& scaleOut) const {
    scaleOut = RenderScale();
    if (scaleOut <= 1u || XuvRsDisabled() || !entries) return 0;
    uint32_t mask = 0;
    for (uint32_t e = 0; e < count && e < kMaxGuestTextureDescriptors; ++e) {
        const uint8_t* d = entries[e].descriptorBytes;
        const uint32_t fmt = d[7] & 0x3Fu;
        if (fmt == 22u || fmt == 23u || entries[e].descriptorIndex >= 32u) continue;
        const uint32_t gb = ((uint32_t(d[4]) << 24) | (uint32_t(d[5]) << 16) | (uint32_t(d[6]) << 8) | uint32_t(d[7])) & 0xFFFFF000u;
        if (gb == 0) continue;
        const uint32_t h = ((gb >> 12) * 2654435761u) >> 22;
        for (uint32_t i = 0; i < 4; ++i) {
            if (uint32_t(m_rsResolveBases[(h + i) & 1023u].load(std::memory_order_relaxed)) == gb) { mask |= 1u << entries[e].descriptorIndex; break; }
        }
    }
    if (mask) {
        static std::atomic<uint64_t> s_n{0};
        const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 6 || (n % 20000) == 0) MCLA_LOG_WARN("XUV-RS-MASK #{} mask={:X} scale={} (off: MCLA_NO_XUV_RS=1)", n, mask, scaleOut);
    }
    return mask;
}

bool D3D12Backend::GetResolvedTexture(uint32_t guestBase, ID3D12Resource** res, DXGI_FORMAT* fmt,
                                      uint64_t drawOrder) const {
    if (m_resolved.empty() && m_resolvedAlt.empty()) return false;
    const auto accept = [&](const ResolvedTex& rt) -> bool {
        if (!rt.valid || !rt.res || !ResolveOrderAccepts(rt.lastWriteOrder, drawOrder)) return false;
        if (!rt.isDepth && m_presentedFrames - rt.lastPresent > MaxResolveAgeFrames()) return false;
        if (res) *res = rt.res.Get();
        if (fmt) *fmt = rt.fmt;
        return true;
    };
    const auto tryKey = [&](uint32_t key) -> bool {
        auto it = m_resolved.find(key);
        if (it != m_resolved.end() && accept(it->second)) return true;
        auto alt = m_resolvedAlt.find(key);
        if (alt != m_resolvedAlt.end()) {
            for (const ResolvedTex& rt : alt->second) {
                if (accept(rt)) return true;
            }
        }
        return false;
    };
    if (auto lc = m_resolvedLastColour.find(guestBase); lc != m_resolvedLastColour.end()) {
        if (tryKey(lc->second)) return true;
    }
    for (uint32_t key : { guestBase | (28u << 2), guestBase | (10u << 2), guestBase | (24u << 2), guestBase | (11u << 2), guestBase, guestBase | 1u }) {
        if (tryKey(key)) return true;
    }
    return false;
}

template <class Fn>
struct ResolveScopeGuard {
    Fn fn;
    bool active = true;
    void End() { if (active) { fn(); active = false; } }
    ~ResolveScopeGuard() { End(); }
};

bool D3D12Backend::ExecuteGuestResolve(const native::ResolveCommand& rc) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_device) return false;
    static uint32_t s_n = 0;
    const uint32_t n = ++s_n;
    auto refuse = [&](const char* why) {
        ++m_rtResolveRefused;
        const uint64_t r = m_rtResolveRefused;
        if (r <= 24 || (r % 500) == 0)
            MCLA_LOG_WARN("TEMP-RESOLVE-REFUSE #{} why={} flags={:X} surf={:08X} color={:08X} depth={:08X} dest={:08X} destPitch={:08X} destInfo={:08X} copyCtl={:08X}",
                          r, why, rc.flags, rc.surfaceInfo, rc.colorInfo, rc.depthInfo, rc.copyDestBase,
                          rc.copyDestPitch, rc.copyDestInfo, rc.copyControl);
        static const bool s_vtr = std::getenv("MCLA_TEMP_VINYL_TRACE") != nullptr;
        static std::atomic<uint32_t> s_vtrn{0};
        if (s_vtr && ((rc.copyDestInfo >> 7) & 0x3Fu) == 6u && rc.copyDestBase >= 0x1CDE4000u && rc.copyDestBase < 0x1D400000u && s_vtrn.fetch_add(1) < 40)
            MCLA_LOG_ERROR("VINYL-REFUSE why={} dest={:08X} destPitch={:08X} surf={:08X} color={:08X} flags={:X}",
                           why, rc.copyDestBase, rc.copyDestPitch, rc.surfaceInfo, rc.colorInfo, rc.flags);
        return false;
    };
    if ((rc.flags & 7u) == 4u) {

        const uint32_t dpitch = rc.surfaceInfo & 0x3FFFu;
        const uint64_t dkey = (1ull << 62) | (uint64_t(rc.depthInfo & 0x7FFu) << 32) | (uint64_t(dpitch) << 16) |
                              ((rc.depthInfo >> 16) & 1u);
        auto di = m_dsCache.find(dkey);
        if (di == m_dsCache.end() || !di->second.res) return refuse("depth-source-never-drawn");
        if (rc.copyDestBase == 0) return refuse("no-dest-base");
        if (!m_inFrame && !BeginFrameForDraw()) return refuse("begin-frame-false");
        const TsPassBucket prevDepthBucket = (m_frameIndex < kBufferCount) ? m_tsActiveBucket[m_frameIndex] : TsPassBucket::PostFx;
        TransitionGpuPass(TsPassBucket::Resolve);
        ResolveScopeGuard passScope{[this, prevDepthBucket]() { TransitionGpuPass(prevDepthBucket); }};
        GuestDsEntry& ds = di->second;

        uint32_t ddw = ds.w, ddh = ds.h;
        {
            const uint32_t gw = rc.copyDestPitch & 0x3FFFu, gh = (rc.copyDestPitch >> 16) & 0x3FFFu;
            if (gw <= 4096u && gh <= 4096u) { ddw = std::max(ds.w, gw); ddh = std::max(ds.h, gh); }
        }

        uint32_t effBase = rc.copyDestBase;
        int32_t effDX = rc.destX, effDY = rc.destY;
        bool aliasedSub = false;
        static const bool s_noDepthSubrect = MclaEnvFlagOn("MCLA_NO_DEPTH_SUBRECT");
        if (!s_noDepthSubrect && (rc.copyDestBase & 0xFFFu) == 0 && !m_resolved.count(rc.copyDestBase | 1u)) {
            const uint32_t pitchPx = rc.copyDestPitch & 0x3FFFu;
            const uint32_t tpr = (pitchPx + 31u) >> 5;

            static const bool s_oldMatch = MclaEnvFlagOn("MCLA_NO_CASCADE_ROW2");
            for (const auto& kv : m_resolved) {
                const ResolvedTex& par = kv.second;
                if (!(kv.first & 1u) || !par.res || !par.isDepth || tpr == 0 || ((par.w + 31u) >> 5) != tpr) continue;
                if (s_oldMatch && (par.w != ddw || par.h != ddh)) continue;
                const uint32_t pb = kv.first & ~1u;
                if (rc.copyDestBase <= pb) continue;
                const uint32_t t = (rc.copyDestBase - pb) >> 12;
                const uint32_t sx = (t % tpr) * 32u, sy = (t / tpr) * 32u;
                if (sy >= par.h || sx >= par.w) continue;
                if (s_oldMatch && (sx + ds.w > ddw || sy + ds.h > ddh)) continue;
                effBase = pb; effDX = rc.destX + static_cast<int32_t>(sx); effDY = rc.destY + static_cast<int32_t>(sy);

                static const bool s_noDp = MclaEnvFlagOn("MCLA_NO_SHADOW_DESTPOINT");
                if (!s_noDp) {
                    if (rc.destX >= static_cast<int32_t>(sx) && rc.destX - static_cast<int32_t>(sx) < 32) effDX = rc.destX;
                    if (rc.destY >= static_cast<int32_t>(sy) && rc.destY - static_cast<int32_t>(sy) < 32) effDY = rc.destY;
                }
                ddw = par.w; ddh = par.h;
                aliasedSub = true;
                static std::atomic<uint32_t> s_al{0};
                const uint32_t an = s_al.fetch_add(1) + 1;
                if (an <= 4 || (an % 2000) == 0)
                    MCLA_LOG_WARN("DEPTH-SUBRECT-ALIAS #{} dest={:08X} -> parent={:08X} at ({},{}) src {}x{} in {}x{}", an, rc.copyDestBase, pb, sx, sy, ds.w, ds.h, ddw, ddh);
                break;
            }
        }
        const uint32_t depthKey = effBase | 1u;
        if (m_resolved.size() >= 256 && !m_resolved.count(depthKey)) return refuse("resolved-cache-full");
        ResolvedTex& dd = m_resolved[depthKey];
        static const bool s_mirrorResolve = DepthCompareMirrored() && !(std::getenv("MCLA_OLD_DEPTH_RESOLVE") && std::getenv("MCLA_OLD_DEPTH_RESOLVE")[0] == '1');
        const bool dsD32 = ds.res->GetDesc().Format == DXGI_FORMAT_R32G8X24_TYPELESS;
        const DXGI_FORMAT wantDdFmt = s_mirrorResolve ? DXGI_FORMAT_R32_FLOAT : (dsD32 ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS);
        if (dd.res && (!dd.isDepth || dd.w != ddw || dd.h != ddh || dd.fmt != wantDdFmt)) {
            auto& altVec = m_resolvedAlt[depthKey];
            bool swapped = false;
            for (ResolvedTex& alt : altVec) {
                if (alt.res && alt.isDepth && alt.w == ddw && alt.h == ddh &&
                    alt.fmt == wantDdFmt) {
                    std::swap(dd, alt);
                    swapped = true;
                    break;
                }
            }
            if (!swapped) {
                if (altVec.size() >= kMaxResolvedAltPerKey) {
                    if (altVec.front().srvStagingSlot != UINT32_MAX) {
                        ReleaseStagingSrvSlot(altVec.front().srvStagingSlot);
                        altVec.front().srvStagingSlot = UINT32_MAX;
                    }
                    if (altVec.front().res) RetireTarget(altVec.front().res);
                    altVec.erase(altVec.begin());
                }
                altVec.push_back(std::move(dd));
                dd = ResolvedTex{};
            }
        }
        dd.lastPresent = m_presentedFrames;
        if (mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire) &&
            (effBase >> 12) < mcla::kernel::kGuestPageCount) {
            dd.guestPageEpoch = mcla::kernel::g_guestPageEpoch[effBase >> 12].load(std::memory_order_acquire);
            dd.hasGuestPageEpoch = true;
        } else {
            dd.hasGuestPageEpoch = false;
        }
        bool ddFresh = false;
        if (!dd.res || !dd.isDepth || dd.w != ddw || dd.h != ddh || dd.fmt != wantDdFmt) {
            if (dd.res) RetireTarget(dd.res);
            D3D12_HEAP_PROPERTIES hp = {};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d = {};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = uint64_t(ddw) * RenderScale(); d.Height = ddh * RenderScale(); d.DepthOrArraySize = 1; d.MipLevels = 1;
            d.Format = wantDdFmt;
            if (s_mirrorResolve) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            Microsoft::WRL::ComPtr<ID3D12Resource> r;
            const HRESULT hr = m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
            if (FAILED(hr) || !r) { dd.res.Reset(); dd.valid = false; return refuse("depth-dest-create-failed"); }
            dd.res = r; dd.w = ddw; dd.h = ddh; dd.fmt = d.Format;
            dd.contentGen = 0;
            dd.srvFmt = s_mirrorResolve ? DXGI_FORMAT_R32_FLOAT : (dsD32 ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R24_UNORM_X8_TYPELESS); dd.isDepth = true;
            dd.state = D3D12_RESOURCE_STATE_COMMON; dd.stateAtFrameStart = dd.state;
            ddFresh = true;
            MCLA_LOG_WARN("TEMP-RESOLVE-DEPTH-DEST-NEW base={:08X} {}x{} (src {}x{}) guestDestPitch={:08X} guestDestInfo={:08X}",
                          rc.copyDestBase, ddw, ddh, ds.w, ds.h, rc.copyDestPitch, rc.copyDestInfo);
        }
        const UINT rs = RenderScale();

        uint32_t cw = ds.w, ch = ds.h;
        if (aliasedSub || ddw > ds.w || ddh > ds.h) {
            if (rc.hasRect && rc.rect[2] > rc.rect[0] && rc.rect[3] > rc.rect[1]) {
                cw = std::min<uint32_t>(cw, uint32_t(rc.rect[2] - rc.rect[0]));
                ch = std::min<uint32_t>(ch, uint32_t(rc.rect[3] - rc.rect[1]));
            }
            if (effDX > 0 && uint32_t(effDX) < ddw) cw = std::min<uint32_t>(cw, ddw - uint32_t(effDX));
            if (effDY > 0 && uint32_t(effDY) < ddh) ch = std::min<uint32_t>(ch, ddh - uint32_t(effDY));
        }
        const UINT ddx = (effDX > 0 && static_cast<uint32_t>(effDX) + cw <= ddw) ? static_cast<UINT>(effDX) * rs : 0u;
        const UINT ddy = (effDY > 0 && static_cast<uint32_t>(effDY) + ch <= ddh) ? static_cast<UINT>(effDY) * rs : 0u;
        static const bool s_noSkipRedundantResolve = MclaEnvFlagOn("MCLA_NO_SKIP_REDUNDANT_RESOLVE");
        const bool depthHasClears = (rc.flags & 0x200u) != 0;
        const bool isSplitDepthTile = aliasedSub || ddw > ds.w || ddh > ds.h || ddx > 0 || ddy > 0 || cw < ds.w || ch < ds.h;
        const bool canSkipDepthCopy = !s_noSkipRedundantResolve && !isSplitDepthTile &&
            (ds.lastResolveFrame == m_beginFrameBegins) &&
            (ds.draws == ds.lastResolveDraws) && (ds.lastResolveDestBase == rc.copyDestBase) &&
            dd.contentGen != 0 && dd.contentGen == ds.lastResolveGen &&
            dd.valid && dd.res;
        if (ddw >= 1280u && ddh >= 720u) {
            static std::atomic<uint32_t> s_bigDepth{0};
            const uint32_t bn = s_bigDepth.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (bn <= 4000u)
                MCLA_LOG_WARN("P0-BIG-DEPTH-RESOLVE #{} ds({}x{}) copy={}x{} at ({},{}) into={:08X} {}x{} aliased={} split={} skip={} flags={:X}",
                              bn, ds.w, ds.h, cw, ch, ddx, ddy, rc.copyDestBase, ddw, ddh,
                              aliasedSub ? 1 : 0, isSplitDepthTile ? 1 : 0, canSkipDepthCopy ? 1 : 0, rc.flags);
        }
        bool depthResolveRecorded = true;
        bool depthResolveInvert = false;
        if (!canSkipDepthCopy) {
            if (s_mirrorResolve) {
                if (StdZShadowFixEnabled() && ds.hasPendingClear) {
                    SetTrackedState(ds.res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    m_commandList->ClearDepthStencilView(ds.dsv, ds.pendingClearFlags, ds.pendingClearZ,
                                                         ds.pendingClearStencil, 0, nullptr);
                    ds.hasPendingClear = false;
                    ds.isMirrored = false;
                }
                D3D12_RESOURCE_BARRIER mb[2] = {};
                auto mtr = [&](int i, ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                    mb[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    mb[i].Transition.pResource = res; mb[i].Transition.StateBefore = from; mb[i].Transition.StateAfter = to;
                    mb[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                };
                mtr(0, ds.res.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                mtr(1, dd.res.Get(), dd.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(2, mb);
                const bool needClear = !aliasedSub && (ddFresh || ddw > ds.w || ddh > ds.h);
                const bool invertDepth = StdZShadowFixEnabled() ? ds.isMirrored : true;
                depthResolveInvert = invertDepth;
                const bool ok = MirrorDepthResolvePass(ds.res.Get(), dd.res.Get(), cw * rs, ch * rs, ddx, ddy, needClear, false, invertDepth);
                depthResolveRecorded = ok;
                mtr(0, ds.res.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                mtr(1, dd.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(2, mb);
                static std::atomic<uint32_t> s_mn{0};
                const uint32_t mc = s_mn.fetch_add(1) + 1;
                if (mc <= 8 || (mc % 500) == 0) MCLA_LOG_ERROR("DEPTH-MIRROR-RESOLVE #{} ok={} base={:08X} {}x{} copy={}x{} at ({},{}) into={:08X} {}x{} invert={}", mc, ok ? 1 : 0, rc.copyDestBase, ds.w, ds.h, cw, ch, ddx, ddy, effBase, ddw, ddh, invertDepth ? 1 : 0);
            } else {
                D3D12_RESOURCE_BARRIER db[2] = {};
                UINT dn = 0;
                auto dtr = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                    db[dn] = {};
                    db[dn].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    db[dn].Transition.pResource = res;
                    db[dn].Transition.StateBefore = from;
                    db[dn].Transition.StateAfter = to;
                    db[dn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    ++dn;
                };
                dtr(ds.res.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                if (dd.state != D3D12_RESOURCE_STATE_COPY_DEST) dtr(dd.res.Get(), dd.state, D3D12_RESOURCE_STATE_COPY_DEST);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(dn, db);
                dn = 0;
                D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
                dl.pResource = dd.res.Get(); dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                sl.pResource = ds.res.Get(); sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                if (ddw == ds.w && ddh == ds.h && ddx == 0 && ddy == 0) {
                    if (dd.fmt == ds.fmt) {
                        m_commandList->CopyResource(dd.res.Get(), ds.res.Get());
                    } else {
                        m_commandList->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
                    }
                } else {
                    const D3D12_BOX dbox = { 0u, 0u, 0u, cw * rs, ch * rs, 1u };
                    m_commandList->CopyTextureRegion(&dl, ddx, ddy, 0, &sl, &dbox);
                }
                dtr(ds.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                dtr(dd.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(dn, db);
            }
            dd.contentGen = ++m_resolveGeneration;
            if (depthResolveRecorded) {
                ds.lastResolveFrame = m_beginFrameBegins;
                ds.lastResolveDraws = ds.draws;
                ds.lastResolveDestBase = rc.copyDestBase;
                ds.lastResolveGen = isSplitDepthTile ? 0 : dd.contentGen;
            }
        }
        dd.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (depthResolveRecorded) {
            dd.valid = true;
            ++dd.resolves;
            if (!canSkipDepthCopy || depthHasClears) {
                dd.lastWriteOrder = rc.commandOrder ? rc.commandOrder : static_cast<uint64_t>(n);
            }
            ++m_rtResolvesExec;
        } else {
            dd.valid = false;
            AdvanceSrvTableEpoch();
        }

        if (ReflShadowEnabled() && g_f9State.load(std::memory_order_relaxed) == 2 && g_f9Draws.size() < 20000u) {
            F9Draw d;
            d.seq = static_cast<uint64_t>(m_cachePipelineDraws);
            d.prim = 0xFFu;
            d.rtBase = rc.copyDestBase;
            d.rtW = ddw;
            d.rtH = ddh;
            d.guestRt = true;
            d.commandOrder = rc.commandOrder;
            d.tex = fmt::format("\n      DEPTH-RESOLVE dest={:08X} eff={:08X} {}x{} from ds {}x{} copy={}x{} at ({},{}) "
                                "mode={} invert={} recorded={} skip={} aliased={} split={} clears={} flags={:X} "
                                "lastWrite={}",
                                rc.copyDestBase, effBase, ddw, ddh, ds.w, ds.h, cw, ch, ddx, ddy,
                                s_mirrorResolve ? "mirror" : "copy",
                                (s_mirrorResolve && depthResolveInvert) ? 1 : 0,
                                depthResolveRecorded ? 1 : 0, canSkipDepthCopy ? 1 : 0,
                                aliasedSub ? 1 : 0, isSplitDepthTile ? 1 : 0, depthHasClears ? 1 : 0,
                                rc.flags, static_cast<unsigned long long>(dd.lastWriteOrder));
            g_f9Draws.push_back(std::move(d));
        }

        static const bool s_noStencilTex = !MclaEnvFlagOn("MCLA_STENCIL_TEX");
        if (!s_noStencilTex && ((rc.copyDestInfo >> 7) & 0x3Fu) == 6u && !aliasedSub &&
            (m_resolved.size() < 256 || m_resolved.count(rc.copyDestBase | (28u << 2)))) {
            const uint32_t sk = rc.copyDestBase | (28u << 2);
            ResolvedTex& st = m_resolved[sk];
            const auto fits = [&](const ResolvedTex& t) {
                return t.res && !t.isDepth && t.w == ddw && t.h == ddh && t.fmt == DXGI_FORMAT_R8G8B8A8_UNORM && t.rtFlag;
            };
            if (st.res && !fits(st)) {
                auto& altVec = m_resolvedAlt[sk];
                bool swapped = false;
                for (ResolvedTex& alt : altVec)
                    if (fits(alt)) { std::swap(st, alt); swapped = true; break; }
                if (!swapped) {
                    if (altVec.size() >= kMaxResolvedAltPerKey) {
                        if (altVec.front().srvStagingSlot != UINT32_MAX) {
                            ReleaseStagingSrvSlot(altVec.front().srvStagingSlot);
                            altVec.front().srvStagingSlot = UINT32_MAX;
                        }
                        if (altVec.front().res) RetireTarget(altVec.front().res);
                        altVec.erase(altVec.begin());
                    }
                    altVec.push_back(std::move(st));
                    st = ResolvedTex{};
                }
            }
            bool stFresh = false;
            if (!st.res) {
                D3D12_HEAP_PROPERTIES hp = {};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC d = {};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = uint64_t(ddw) * rs; d.Height = ddh * rs; d.DepthOrArraySize = 1; d.MipLevels = 1;
                d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
                d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                Microsoft::WRL::ComPtr<ID3D12Resource> r;
                if (SUCCEEDED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                                nullptr, IID_PPV_ARGS(&r))) && r) {
                    st.res = r; st.w = ddw; st.h = ddh; st.fmt = st.srvFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
                    st.contentGen = 0;
                    st.isDepth = false; st.rtFlag = true;
                    st.state = D3D12_RESOURCE_STATE_COMMON; st.stateAtFrameStart = st.state;
                    stFresh = true;
                }
            }
            if (st.res) {
                D3D12_RESOURCE_BARRIER sb[2] = {};
                auto str = [&](int i, ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                    sb[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    sb[i].Transition.pResource = res; sb[i].Transition.StateBefore = from; sb[i].Transition.StateAfter = to;
                    sb[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                };
                str(0, ds.res.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                str(1, st.res.Get(), st.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(st.state == D3D12_RESOURCE_STATE_RENDER_TARGET ? 1 : 2, sb);
                const bool ok = MirrorDepthResolvePass(ds.res.Get(), st.res.Get(), cw * rs, ch * rs, ddx, ddy,
                                                       stFresh || ddw > ds.w || ddh > ds.h, true);
                str(0, ds.res.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                str(1, st.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(2, sb);
                st.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                st.contentGen = ++m_resolveGeneration;
                st.valid = ok;
                if (ok) {
                    st.lastPresent = m_presentedFrames;
                    ++st.resolves;
                    st.lastWriteOrder = rc.commandOrder ? rc.commandOrder : static_cast<uint64_t>(n);
                    st.expBias = 0;
                    st.destFormat = 6u;
                    st.destSwap = (rc.copyDestInfo & (1u << 24)) != 0u;
                    m_resolvedLastColour[rc.copyDestBase] = sk;
                } else {
                    AdvanceSrvTableEpoch();
                }
                static std::atomic<uint32_t> s_stn{0};
                const uint32_t sn = s_stn.fetch_add(1) + 1;
                if (sn <= 4 || (sn % 2000) == 0)
                    MCLA_LOG_WARN("STENCIL-TEX #{} ok={} dest={:08X} {}x{} copy={}x{} destInfo={:08X} (off: MCLA_NO_STENCIL_TEX=1)",
                                  sn, ok ? 1 : 0, rc.copyDestBase, ddw, ddh, cw, ch, rc.copyDestInfo);
            }
        }
        if (rc.flags & 0x200u) {
            ds.lastResolveDraws = UINT64_MAX;
            const float rawZ = GuestDepthClearToFloat(rc.depthClear, rc.depthInfo);
            if (StdZShadowFixEnabled()) {
                ds.hasPendingClear = true;
                ds.pendingClearZ = rawZ;
                ds.pendingClearStencil = static_cast<UINT8>(rc.depthClear & 0xFFu);
                ds.pendingClearFlags = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
                ds.lastClearList = m_beginFrameBegins;
            } else {
                const float z = MirrorDepth(rawZ);
                m_commandList->ClearDepthStencilView(ds.dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, z,
                                                     static_cast<UINT8>(rc.depthClear & 0xFFu), 0, nullptr);
            }
        }
        if (n <= 40 || (n % 1000) == 0)
            MCLA_LOG_WARN("TEMP-RESOLVE-DEPTH #{} dsKey={:X} {}x{} -> dest={:08X} flags={:X} execTotal={}", n, dkey,
                          ds.w, ds.h, rc.copyDestBase, rc.flags, m_rtResolvesExec);
        if (!canSkipDepthCopy || depthHasClears) BumpRtPassEpoch();
        passScope.End();
        return depthResolveRecorded ? true : refuse("depth-mirror-recording-failed");
    }
    const uint32_t pitch = rc.surfaceInfo & 0x3FFFu;
    const uint32_t msaa = (rc.surfaceInfo >> 16) & 3u;
    const uint32_t dxgiRaw = MapXenosColorFormatToDxgi((rc.colorInfo >> 16) & 0xFu);
    if (pitch == 0 || dxgiRaw == 0) return refuse("bad-source-geometry");
    const uint64_t key = (1ull << 62) | (uint64_t(rc.colorInfo & 0x7FFu) << 32) | (uint64_t(pitch) << 16) |
                         (uint64_t(msaa) << 8) | uint64_t(dxgiRaw & 0xFFu);
    auto it = m_rtCache.find(key);
    if (it == m_rtCache.end() || !it->second.res) return refuse("source-rt-never-drawn");
    GuestRtEntry& src = it->second;
    src.base = rc.colorInfo & 0x7FFu; src.pitch = pitch; src.msaa = msaa;
    {
        static const bool s_vt = std::getenv("MCLA_TEMP_VINYL_TRACE") != nullptr;
        if (s_vt && (rc.copyDestPitch & 0x3FFFu) == 512u && ((rc.copyDestPitch >> 16) & 0x3FFFu) == 512u) {
            static std::atomic<uint32_t> s_n{0};
            if (s_n.fetch_add(1) < 6) {
                MCLA_LOG_ERROR("VINYL-TRACE resolve dest={:08X} key={:X} pitch={} colorInfo={:08X} surf={:08X} list={} rect={} {},{},{},{}",
                               rc.copyDestBase, key, pitch, rc.colorInfo, rc.surfaceInfo, m_beginFrameBegins, rc.hasRect ? 1 : 0,
                               rc.rect[0], rc.rect[1], rc.rect[2], rc.rect[3]);
                for (auto& kv : m_rtCache)
                    if (((kv.first >> 32) & 0x7FFu) == (rc.colorInfo & 0x7FFu) || kv.second.lastClearList == m_beginFrameBegins)
                        MCLA_LOG_ERROR("VINYL-TRACE   rt key={:X} {}x{} fmt={} draws={} sinceClear={} lastClear={} drawPresent={}",
                                       kv.first, kv.second.w, kv.second.h, static_cast<int>(kv.second.fmt), kv.second.draws,
                                       kv.second.drawsSinceClear, kv.second.lastClearList, kv.second.lastDrawPresent);
            }
        }
    }

    int32_t x1 = 0, y1 = 0, x2 = static_cast<int32_t>(src.w), y2 = static_cast<int32_t>(src.h);
    if (rc.hasRect) { x1 = rc.rect[0]; y1 = rc.rect[1]; x2 = rc.rect[2]; y2 = rc.rect[3]; }
    x1 = std::clamp<int32_t>(x1, 0, static_cast<int32_t>(src.w));
    x2 = std::clamp<int32_t>(x2, 0, static_cast<int32_t>(src.w));
    y1 = std::clamp<int32_t>(y1, 0, static_cast<int32_t>(src.h));
    y2 = std::clamp<int32_t>(y2, 0, static_cast<int32_t>(src.h));
    if (x2 <= x1 || y2 <= y1) return refuse("empty-rect");
    uint32_t dw = rc.copyDestPitch & 0x3FFFu, dh = (rc.copyDestPitch >> 16) & 0x3FFFu;
    if (dw == 0 || dh == 0) { dw = static_cast<uint32_t>(x2 - x1); dh = static_cast<uint32_t>(y2 - y1); }
    const int32_t dx = std::max(rc.destX, 0), dy = std::max(rc.destY, 0);
    if (dx >= static_cast<int32_t>(dw) || dy >= static_cast<int32_t>(dh)) return refuse("dest-point-outside");
    x2 = std::min<int32_t>(x2, x1 + static_cast<int32_t>(dw) - dx);
    y2 = std::min<int32_t>(y2, y1 + static_cast<int32_t>(dh) - dy);
    {

        const uint32_t written = static_cast<uint32_t>(dx + (x2 - x1));
        if (written < dw && dw == ((written + 31u) & ~31u)) dw = written;
    }
    if (rc.copyDestBase == 0) return refuse("no-dest-base");

    if (!m_inFrame && !BeginFrameForDraw()) return refuse("begin-frame-false");
    const TsPassBucket prevColorBucket = (m_frameIndex < kBufferCount) ? m_tsActiveBucket[m_frameIndex] : TsPassBucket::PostFx;
    TransitionGpuPass(TsPassBucket::Resolve);
    ResolveScopeGuard passScope{[this, prevColorBucket]() { TransitionGpuPass(prevColorBucket); }};

    const uint32_t colourKey = rc.copyDestBase | ((dxgiRaw & 0xFFu) << 2);
    if (m_resolved.size() >= 256 && !m_resolved.count(colourKey)) return refuse("resolved-cache-full");
    ResolvedTex& dst = m_resolved[colourKey];

    static const bool s_noExpBias = MclaEnvFlagOn("MCLA_TEMP_NO_EXPBIAS");
    int32_t resolveBias = static_cast<int32_t>((rc.copyDestInfo >> 16) & 0x3Fu);
    if (resolveBias >= 32) resolveBias -= 64;

    const int32_t rtBias = (int32_t(rc.colorInfo << 6) >> 26);
    const int32_t netBias = resolveBias + rtBias;
    const bool wantBias = netBias != 0 && !s_noExpBias;
    if (dst.res && (dst.isDepth || dst.w != dw || dst.h != dh || dst.fmt != static_cast<DXGI_FORMAT>(dxgiRaw) || (wantBias && !dst.rtFlag))) {

        auto& altVec = m_resolvedAlt[colourKey];
        bool swapped = false;
        for (ResolvedTex& alt : altVec) {
            if (alt.res && !alt.isDepth && alt.w == dw && alt.h == dh &&
                alt.fmt == static_cast<DXGI_FORMAT>(dxgiRaw) && (!wantBias || alt.rtFlag)) {
                std::swap(dst, alt);
                swapped = true;
                break;
            }
        }
        if (!swapped) {
            if (altVec.size() >= kMaxResolvedAltPerKey) {
                if (altVec.front().srvStagingSlot != UINT32_MAX) {
                    ReleaseStagingSrvSlot(altVec.front().srvStagingSlot);
                    altVec.front().srvStagingSlot = UINT32_MAX;
                }
                if (altVec.front().res) RetireTarget(altVec.front().res);
                altVec.erase(altVec.begin());
            }
            altVec.push_back(std::move(dst));
            dst = ResolvedTex{};
        }
    }
    dst.lastPresent = m_presentedFrames;
    if (mcla::kernel::g_writeWatchActive.load(std::memory_order_acquire) &&
        (rc.copyDestBase >> 12) < mcla::kernel::kGuestPageCount) {
        dst.guestPageEpoch = mcla::kernel::g_guestPageEpoch[rc.copyDestBase >> 12].load(std::memory_order_acquire);
        dst.hasGuestPageEpoch = true;
    } else {
        dst.hasGuestPageEpoch = false;
    }
    NoteRsResolveBase(rc.copyDestBase);
    if (!dst.res || dst.isDepth || dst.w != dw || dst.h != dh || dst.fmt != static_cast<DXGI_FORMAT>(dxgiRaw) || (wantBias && !dst.rtFlag)) {
        if (dst.res) RetireTarget(dst.res);
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = uint64_t(dw) * RenderScale(); d.Height = dh * RenderScale(); d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = static_cast<DXGI_FORMAT>(dxgiRaw);
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (wantBias) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        Microsoft::WRL::ComPtr<ID3D12Resource> r;
        const HRESULT hr = m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                             D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
        if (FAILED(hr) || !r) { dst.res.Reset(); dst.valid = false; return refuse("dest-create-failed"); }
        dst.rtFlag = wantBias;
        dst.res = r; dst.w = dw; dst.h = dh; dst.fmt = static_cast<DXGI_FORMAT>(dxgiRaw);
        dst.contentGen = 0;
        dst.srvFmt = dst.fmt; dst.isDepth = false;
        dst.state = D3D12_RESOURCE_STATE_COMMON; dst.stateAtFrameStart = dst.state;
        MCLA_LOG_WARN("TEMP-RESOLVE-DEST-NEW base={:08X} {}x{} dxgi={} guestDestInfo={:08X}", rc.copyDestBase, dw, dh,
                      dxgiRaw, rc.copyDestInfo);
    }
    {
        dst.expBias = resolveBias;
        dst.destFormat = static_cast<uint8_t>((rc.copyDestInfo >> 7) & 0x3Fu);
        dst.destSwap = (rc.copyDestInfo & (1u << 24)) != 0u;
        const uint32_t sourcePitch = rc.surfaceInfo & 0x3FFFu;
        dst.vinylBaseAtlas = dst.destFormat == 6u && rc.colorInfo == 0u && dw == dh &&
                             ((dw == 512u && sourcePitch == 560u) ||
                              (dw == 1024u && sourcePitch == 1040u));
        static std::set<uint64_t> s_biasSeen;
        if (s_biasSeen.size() < 512 && s_biasSeen.insert((uint64_t(rc.copyDestBase) << 8) | uint8_t(resolveBias)).second)
            MCLA_LOG_WARN("RESOLVE-EXP-BIAS dest={:08X} bias={} (rtBias={} net={} {}) destInfo={:08X} srcFmt={} rtColorExpBias={}",
                          rc.copyDestBase, resolveBias, rtBias, netBias, wantBias ? "applied" : "not applied", rc.copyDestInfo,
                          (rc.colorInfo >> 16) & 0xFu, rtBias);
    }

    static const bool s_noSkipRedundantResolve = MclaEnvFlagOn("MCLA_NO_SKIP_REDUNDANT_RESOLVE");
    const bool colorHasClears = (rc.flags & 0x300u) != 0;
    const bool isSplitTile = (y1 > 0 || dy > 0 || y2 < static_cast<int32_t>(dh)) ||
        (x1 > 0 || dx > 0 || x2 < static_cast<int32_t>(dw));
    const bool tileComplete = (dy + (y2 - y1)) >= static_cast<int32_t>(dh) || y2 >= static_cast<int32_t>(dh);
    const bool canSkipColorCopy = !s_noSkipRedundantResolve && !wantBias && !isSplitTile &&
        (src.lastResolveFrame == m_beginFrameBegins) &&
        (src.draws == src.lastResolveDraws) && (src.lastResolveDestBase == rc.copyDestBase) &&
        dst.contentGen != 0 && dst.contentGen == src.lastResolveGen &&
        dst.valid && dst.res;
    D3D12_RESOURCE_STATES& srcState = RtStateRef(src);
    bool colourCopyFailed = false;
    if (!canSkipColorCopy) {
        D3D12_RESOURCE_BARRIER b[2] = {};
        UINT nb = 0;
        auto tr = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            b[nb] = {};
            b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[nb].Transition.pResource = res;
            b[nb].Transition.StateBefore = from;
            b[nb].Transition.StateAfter = to;
            b[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            ++nb;
        };
        if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE) tr(src.res.Get(), srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (dst.state != D3D12_RESOURCE_STATE_COPY_DEST) tr(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_COPY_DEST);
        if (nb) (++g_dcBarriers, m_commandList)->ResourceBarrier(nb, b);
        nb = 0;
        const UINT rs = RenderScale();
        if (x1 == 0 && y1 == 0 && dx == 0 && dy == 0 &&
            static_cast<uint32_t>(x2) == src.w && static_cast<uint32_t>(y2) == src.h &&
            dw == src.w && dh == src.h && dst.fmt == src.fmt) {
            m_commandList->CopyResource(dst.res.Get(), src.res.Get());
        } else {
            D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
            dl.pResource = dst.res.Get(); dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.pResource = src.res.Get(); sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_BOX box = { static_cast<UINT>(x1) * rs, static_cast<UINT>(y1) * rs, 0, static_cast<UINT>(x2) * rs, static_cast<UINT>(y2) * rs, 1 };
            m_commandList->CopyTextureRegion(&dl, static_cast<UINT>(dx) * rs, static_cast<UINT>(dy) * rs, 0, &sl, &box);
        }
        dst.contentGen = ++m_resolveGeneration;

        static const bool s_noMemoFlush = MclaEnvFlagOn("MCLA_TEMP_NO_RESOLVE_MEMO_FLUSH");
        if (!s_noMemoFlush) ClearFrameTextures();

        const bool compareScene = PixProbeCompareEnabled() && RenderScale() == 1 &&
            m_presentedFrames >= BmpSkip() && src.base == 1024u &&
            (rc.copyDestBase == 0x1A874000u || rc.copyDestBase == 0x1A4DC000u) &&
            src.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT && dw == 1280u && dh == 720u &&
            src.w >= dw && src.h >= dh && src.res->GetDesc().SampleDesc.Count == 1;
        uint32_t compareMask = 0;
        if (compareScene && (s_pixprobeCompareDest == 0 || rc.copyDestBase == s_pixprobeCompareDest)) {
            const auto& points = PixProbeComparePoints();
            for (size_t i = 0; i < points.size(); ++i) {
                const auto [x, y] = points[i];
                const int32_t sx = x1 + static_cast<int32_t>(x) - dx;
                const int32_t sy = y1 + static_cast<int32_t>(y) - dy;
                if (sx >= x1 && sx < x2 && sy >= y1 && sy < y2) compareMask |= 1u << i;
            }
            compareMask &= ~s_pixprobeCompareMask;
        }
        if ((compareMask || (PixProbeEnabled() && PixProbePassMode() != PixProbePass::kPost &&
                             s_pixprobe3d.valid && m_activeRt == &src && src.msaa == 0 &&
                             dw >= 640u && dh >= 360u && !s_pixprobe3dRbCapturedThisFrame)) &&
            m_frameIndex < kBufferCount) {
            uint32_t px = 0, py = 0;
            PixProbeXY(px, py);
            if (px < src.w && py < src.h) {
                D3D12_RESOURCE_DESC pxDesc = {};
                pxDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                pxDesc.Width = 1; pxDesc.Height = 1; pxDesc.DepthOrArraySize = 1; pxDesc.MipLevels = 1;
                pxDesc.Format = src.fmt; pxDesc.SampleDesc.Count = 1;
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT pxFp = {};
                UINT64 pxTotal = 0;
                m_device->GetCopyableFootprints(&pxDesc, 0, 1, 0, &pxFp, nullptr, nullptr, &pxTotal);
                const UINT sampleCount = compareMask ? static_cast<UINT>(std::size(kPixProbeComparePoints)) : 1u;
                const UINT64 allocBytes = (sampleCount - 1u) * kPixProbeCompareStride +
                    std::max<UINT64>(pxTotal, kPixProbeCompareStride);
                auto& rbBuf = m_pixprobe3dRb[m_frameIndex];
                if (!rbBuf || rbBuf->GetDesc().Width < allocBytes) {
                    D3D12_HEAP_PROPERTIES hpRb = {};
                    hpRb.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC bdRb = {};
                    bdRb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bdRb.Width = allocBytes; bdRb.Height = 1; bdRb.DepthOrArraySize = 1; bdRb.MipLevels = 1;
                    bdRb.SampleDesc.Count = 1; bdRb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    if (rbBuf) RetireTarget(rbBuf);
                    rbBuf.Reset();
                    (void)m_device->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &bdRb,
                                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf));
                }
                if (rbBuf && pxTotal > 0) {
                    D3D12_TEXTURE_COPY_LOCATION plDst = {};
                    plDst.pResource = rbBuf.Get();
                    plDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    plDst.PlacedFootprint = pxFp;
                    D3D12_TEXTURE_COPY_LOCATION plSrc = {};
                    plSrc.pResource = src.res.Get();
                    plSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    for (UINT i = 0; i < sampleCount; ++i) {
                        if (compareMask && !(compareMask & (1u << i))) continue;
                        const UINT sx = compareMask ? static_cast<UINT>(x1 + static_cast<int32_t>(PixProbeComparePoints()[i][0]) - dx) : px * rs;
                        const UINT sy = compareMask ? static_cast<UINT>(y1 + static_cast<int32_t>(PixProbeComparePoints()[i][1]) - dy) : py * rs;
                        plDst.PlacedFootprint.Offset = i * kPixProbeCompareStride;
                        const D3D12_BOX pbox = { sx, sy, 0u, sx + 1u, sy + 1u, 1u };
                        m_commandList->CopyTextureRegion(&plDst, 0, 0, 0, &plSrc, &pbox);
                    }
                    if (compareMask) {
                        s_pixprobeCompareMask |= compareMask;
                        s_pixprobeCompareDest = rc.copyDestBase;
                        static bool logged = false;
                        if (!logged) {
                            logged = true;
                            MCLA_LOG_INFO("PIXPROBE-COMPARE armed present={} dest={:08X} guestMsaa={} rect={},{},{},{}",
                                          m_presentedFrames, rc.copyDestBase, src.msaa, x1, y1, x2, y2);
                        }
                    }
                    m_pixprobe3dRbPending[m_frameIndex] = true;
                    m_pixprobe3dRbFmt[m_frameIndex] = src.fmt;
                    m_pixprobe3dRbBase[m_frameIndex] = src.base;
                    m_pixprobe3dRbX[m_frameIndex] = px;
                    m_pixprobe3dRbY[m_frameIndex] = py;
                    s_pixprobe3dRbCapturedThisFrame = true;
                    s_pixprobe3dRbSlot = m_frameIndex;
                }
            }
        }
        if (wantBias && !ApplyResolveExpBias(dst.res.Get(), dst.fmt, netBias, dx * int32_t(rs), dy * int32_t(rs), (x2 - x1) * int32_t(rs), (y2 - y1) * int32_t(rs)))
            colourCopyFailed = true;

        if (!colourCopyFailed) {
            ++dst.resolves;
            dst.lastWriteOrder = rc.commandOrder ? rc.commandOrder : static_cast<uint64_t>(n);
        }
        static const bool s_rbDiag = [] { const char* e = std::getenv("MCLA_CP_READBACK_DIAG"); const char* b = std::getenv("MCLA_SCENE_BMP"); return (e && e[0] == '1') || (b && b[0] == '1'); }();
        static const bool s_radarRb = MclaEnvFlagOn("MCLA_TEMP_RESOLVE_RB");
        const uint64_t rbCount = (isSplitTile && tileComplete && dst.resolves >= 2) ? (dst.resolves / 2) : dst.resolves;
        const bool sample = !colourCopyFailed && s_rbDiag && RenderScale() == 1 && tileComplete && !m_rsRbPending && !dst.isDepth && (rbCount == 1 || rbCount == 40 || (rbCount % 600) == 0 || ((rc.copyDestBase == 0x194EC000u || rc.copyDestBase == 0x1E098000u || (dst.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT && dw == 1280 && dh == 720)) && (rbCount % 25) == 0) || (rc.copyDestBase == 0x1E115000u && (rbCount % 10) == 0) || (s_radarRb && ((dw == 220 && dh == 220) || (dw == 128 && dh == 128 && (dst.resolves % 20) == 1)))) && (dw >= 128 || rc.copyDestBase == 0x1E115000u);
        if (sample) {
            D3D12_RESOURCE_DESC dd = dst.res->GetDesc();
            UINT64 total = 0;
            m_device->GetCopyableFootprints(&dd, 0, 1, 0, &m_rsRbFp, &m_rsRbRows, &m_rsRbRowSize, &total);
            if (!m_rsRb || m_rsRbSize < total) {
                D3D12_HEAP_PROPERTIES hp = {};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC bd = {};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (m_rsRb) RetireTarget(m_rsRb);
                m_rsRb.Reset();
                if (SUCCEEDED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_rsRb))))
                    m_rsRbSize = total;
            }
            if (m_rsRb && m_rsRbSize >= total) {
                tr(dst.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(nb, b);
                nb = 0;
                D3D12_TEXTURE_COPY_LOCATION bl = {};
                bl.pResource = m_rsRb.Get(); bl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; bl.PlacedFootprint = m_rsRbFp;
                D3D12_TEXTURE_COPY_LOCATION sl2 = {};
                sl2.pResource = dst.res.Get(); sl2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                m_commandList->CopyTextureRegion(&bl, 0, 0, 0, &sl2, nullptr);
                tr(dst.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                (++g_dcBarriers, m_commandList)->ResourceBarrier(nb, b);
                nb = 0;
                m_rsRbPending = true; m_rsRbBase = rc.copyDestBase; m_rsRbW = dw; m_rsRbH = dh; m_rsRbFmt = dst.fmt;
                m_rsRbIdx = n;
            }
        }

        tr(dst.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        tr(src.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        (++g_dcBarriers, m_commandList)->ResourceBarrier(nb, b);
        dst.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        srcState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (!colourCopyFailed && !m_resMipOwner.empty() && !ResolvedMipsDisabled()) {
            const auto ow = m_resMipOwner.find(rc.copyDestBase);
            if (ow != m_resMipOwner.end()) {
                const auto pc = m_resMips.find(static_cast<uint32_t>(ow->second >> 8));
                const uint32_t lv = static_cast<uint32_t>(ow->second & 0xFFu);
                if (pc != m_resMips.end() && pc->second.created && lv < pc->second.levels && pc->second.base[lv] == rc.copyDestBase) {
                    static const bool s_noStaleMipFix = MclaEnvFlagOn("MCLA_NO_STALE_MIP_FIX");
                    bool stale = false;
                    if (!s_noStaleMipFix && pc->second.tex.res && dst.res) {
                        const D3D12_RESOURCE_DESC cd = pc->second.tex.res->GetDesc(), sd = dst.res->GetDesc();
                        stale = sd.Format != cd.Format || sd.Width != std::max<UINT64>(1, cd.Width >> lv) ||
                                sd.Height != std::max<UINT>(1u, cd.Height >> lv);
                    }
                    if (stale) {
                        InvalidateResMipLevel(pc->second, lv);
                        static std::atomic<uint32_t> s_stale{0};
                        const uint32_t sn = s_stale.fetch_add(1) + 1;
                        if (sn <= 8 || (sn % 1000) == 0)
                            MCLA_LOG_ERROR("RESOLVED-MIPS-STALE #{} parent={:08X} level={} dest={:08X} {}x{}: chain kept for the sampler to rebuild, resolve not refused",
                                           sn, pc->first, lv, rc.copyDestBase, dw, dh);
                    } else if (!ResolvedMipsCopyLevel(pc->second, lv, dst, m_commandList.Get(), rc.commandOrder)) {
                        InvalidateResMipLevel(pc->second, lv);
                        if (dst.contentGen != 0 && dst.contentGen <= m_submittedResolveGeneration) {
                            m_resolvedLastColour[rc.copyDestBase] = colourKey;
                            dst.valid = true;
                            BumpRtPassEpoch();
                        }
                        return refuse("mip-barrier-failed");
                    }
                }
            }
        }
        if (!colourCopyFailed) {
            src.lastResolveFrame = m_beginFrameBegins;
            src.lastResolveDraws = src.draws;
            src.lastResolveDestBase = rc.copyDestBase;
            src.lastResolveGen = isSplitTile || wantBias ? 0 : dst.contentGen;
        }
    } else {
        ++dst.resolves;
    }
    const UINT rs = RenderScale();

    if (rc.flags & 0x100u) {
        src.lastResolveDraws = UINT64_MAX;
        float col[4] = {0.f, 0.f, 0.f, 0.f};

        const uint32_t guestFmt = (rc.colorInfo >> 16) & 0xFu;
        static const bool s_no7e3Clear = MclaEnvFlagOn("MCLA_NO_7E3_CLEAR");
        if (static_cast<DXGI_FORMAT>(dxgiRaw) == DXGI_FORMAT_R8G8B8A8_UNORM)
            for (int i = 0; i < 4; ++i) col[i] = static_cast<float>((rc.colorClear[0] >> (8 * i)) & 0xFFu) / 255.0f;
        else if (!s_no7e3Clear && (guestFmt == 3u || guestFmt == 12u)) {

            auto f7e3 = [](uint32_t v) -> float {
                v &= 0x3FFu;
                if (!v) return 0.0f;
                uint32_t m = v & 0x7Fu, e = v >> 7;
                if (!e) { const uint32_t lz = static_cast<uint32_t>(__builtin_clz(m)) - 24u; e = 1u - lz; m = (m << lz) & 0x7Fu; }
                const uint32_t bits = ((e + 124u) << 23) | (m << 16);
                float f; std::memcpy(&f, &bits, 4); return f;
            };
            for (int i = 0; i < 3; ++i) col[i] = f7e3(rc.colorClear[0] >> (10 * i));
            col[3] = static_cast<float>((rc.colorClear[0] >> 30) & 3u) / 3.0f;
            static std::atomic<uint32_t> s_c7{0};
            const uint32_t c7 = s_c7.fetch_add(1) + 1;
            if (c7 <= 4 || (c7 % 2000) == 0)
                MCLA_LOG_INFO("RESOLVE-CLEAR-7E3 #{} fmt={} clr={:08X} -> ({:.4f},{:.4f},{:.4f},{:.3f})", c7, guestFmt, rc.colorClear[0], col[0], col[1], col[2], col[3]);
        } else if (rc.colorClear[0] | rc.colorClear[1]) {
            static std::atomic<uint32_t> s_cn{0};
            const uint32_t cn = s_cn.fetch_add(1) + 1;
            if (cn <= 8 || (cn % 500) == 0)
                MCLA_LOG_WARN("RESOLVE-CLEAR-UNDECODED #{} dxgi={} fmt={} clr={:08X}/{:08X} (cleared to 0)", cn, dxgiRaw, guestFmt, rc.colorClear[0], rc.colorClear[1]);
        }
        const D3D12_RECT cr = { x1 * LONG(rs), y1 * LONG(rs), x2 * LONG(rs), y2 * LONG(rs) };
        m_commandList->ClearRenderTargetView(src.rtv, col, 1, &cr);
        if (g_f9State.load(std::memory_order_relaxed) == 2)
            F9NoteColorClear(true, src.base, static_cast<uint64_t>(m_cachePipelineDraws), rc.commandOrder, rc.seq,
                             src.w, src.h, &cr, 1u, col);
    }
    if (rc.flags & 0x200u) {
        const uint64_t dkey = (1ull << 62) | (uint64_t(rc.depthInfo & 0x7FFu) << 32) | (uint64_t(pitch) << 16) |
                              ((rc.depthInfo >> 16) & 1u);
        auto di = m_dsCache.find(dkey);
        if (di != m_dsCache.end() && di->second.res) {
            di->second.lastResolveDraws = UINT64_MAX;
            const float rawZ = GuestDepthClearToFloat(rc.depthClear, rc.depthInfo);
            if (StdZShadowFixEnabled()) {
                di->second.hasPendingClear = true;
                di->second.pendingClearZ = rawZ;
                di->second.pendingClearStencil = static_cast<UINT8>(rc.depthClear & 0xFFu);
                di->second.pendingClearFlags = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
                di->second.lastClearList = m_beginFrameBegins;
            } else {
                const float z = MirrorDepth(rawZ);
                const D3D12_RECT dcr = {
                    x1 * LONG(rs), y1 * LONG(rs),
                    std::min<LONG>(x2 * LONG(rs), LONG(di->second.w * rs)),
                    std::min<LONG>(y2 * LONG(rs), LONG(di->second.h * rs))
                };
                if (dcr.right > dcr.left && dcr.bottom > dcr.top) {
                    m_commandList->ClearDepthStencilView(di->second.dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                                                         z, static_cast<UINT8>(rc.depthClear & 0xFFu), 1, &dcr);
                }
            }
        }
    }
    if (src.base == 1024 && m_edWorld0 == 0) m_edWorld0 = m_presentedFrames;
    if (src.base == 1024) {
        static std::atomic<uint32_t> s_ro{0};
        const uint32_t q = s_ro.fetch_add(1) + 1;
        if (q <= 40 || (q % 100) == 0)
            MCLA_LOG_WARN("TEMP-RT-RESOLVE-ORDER #{} base=1024 list={} lastClearList={} drawsSinceClear={} totalDraws={} clearFlags={:X} dest={:08X}",
                          q, m_beginFrameBegins, src.lastClearList, src.drawsSinceClear, src.draws, rc.flags, rc.copyDestBase);
        src.drawsSinceClear = 0;
    }
    if (colourCopyFailed) {
        dst.valid = false;
        AdvanceSrvTableEpoch();
        BumpRtPassEpoch();
        passScope.End();
        return refuse("exp-bias-pass-failed");
    }
    m_resolvedLastColour[rc.copyDestBase] = colourKey;
    dst.valid = true;
    ++m_rtResolvesExec;

    if (dw >= 1280 && dh >= 720) m_presentRt = &src;
    if (dw >= 1280u && dh >= 720u) {
        static std::atomic<uint32_t> s_bigResolve{0};
        const uint32_t bn = s_bigResolve.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (bn <= 4000u)
            MCLA_LOG_WARN("P0-BIG-RESOLVE #{} src(base={} {}x{}) rect=({},{},{},{}) -> dest={:08X} {}x{} at ({},{}) skip={} split={} flags={:X}",
                          bn, src.base, src.w, src.h, x1, y1, x2, y2, rc.copyDestBase, dw, dh, dx, dy,
                          canSkipColorCopy ? 1 : 0, isSplitTile ? 1 : 0, rc.flags);
    }
    if (n <= 24 || (n % 1000) == 0)
        MCLA_LOG_WARN("TEMP-RESOLVE #{} src(base={} pitch={} msaa={} fmt={} {}x{}) rect=({},{},{},{}) -> dest={:08X} {}x{} at ({},{}) destInfo={:08X} copyCtl={:08X} flags={:X} execTotal={}",
                      n, src.base, pitch, msaa, dxgiRaw, src.w, src.h, x1, y1, x2, y2, rc.copyDestBase, dw, dh, dx, dy,
                      rc.copyDestInfo, rc.copyControl, rc.flags, m_rtResolvesExec);
    if (g_f9State.load(std::memory_order_relaxed) == 2 && g_f9Draws.size() < 20000u) {
        F9Draw d;
        d.seq = static_cast<uint64_t>(m_cachePipelineDraws); d.prim = 0xFFu; d.rtBase = src.base; d.rtW = src.w; d.rtH = src.h;
        d.commandOrder = rc.commandOrder;
        d.guestRt = true;
        d.tex = fmt::format("\n      RESOLVE src(base={:X} fmt={} msaa={}) rect=({},{},{},{}) -> dest={:08X} {}x{} destInfo={:08X} expBias={} flags={:X}",
                            src.base, dxgiRaw, msaa, x1, y1, x2, y2, rc.copyDestBase, dw, dh, rc.copyDestInfo,
                            int32_t(rc.copyDestInfo << 10) >> 26, rc.flags);
        g_f9Draws.push_back(std::move(d));
    }
    if (!canSkipColorCopy || colorHasClears) BumpRtPassEpoch();
    passScope.End();

    static const bool s_noResolveReadback = MclaEnvFlagOn("MCLA_NO_RESOLVE_READBACK");
    static const bool s_vinylL0Trace = MclaEnvFlagOn("MCLA_VINYL_L0_TRACE");
    const uint32_t destFmt = (rc.copyDestInfo >> 7) & 0x3Fu;
    static std::atomic<uint32_t> s_vinylL0Samples{0};
    const bool traceVinylL0 = s_vinylL0Trace && dw == 1024u && dh == 1024u && destFmt == 6u &&
                              s_vinylL0Samples.fetch_add(1, std::memory_order_relaxed) < 32u;
    uint32_t l0BytesWritten = 0;
    if (traceVinylL0) {
        MCLA_LOG_ERROR("VINYL-L0-GATE seq={} ticket={} dest={:08X} rect={},{},{},{} point={},{} complete={} depth={} readback={}",
                       rc.seq, rc.rbTicket, rc.copyDestBase, x1, y1, x2, y2, dx, dy, tileComplete,
                       dst.isDepth, !s_noResolveReadback && mcla::native::VinylReadbackOn());
    }
    {
        static const bool s_vt = std::getenv("MCLA_TEMP_VINYL_TRACE") != nullptr;
        static std::atomic<uint32_t> s_vrb{0};
        if (s_vt && dw == 512u && dh == 512u && ((rc.copyDestInfo >> 7) & 0x3Fu) == 6u && s_vrb.fetch_add(1) < 30)
            MCLA_LOG_ERROR("VINYL-RBGATE dest={:08X} tile={} destFmt={} depth={} dx={} dy={} rect={},{},{},{} list={}",
                           rc.copyDestBase, tileComplete ? 1 : 0, (rc.copyDestInfo >> 7) & 0x3Fu, dst.isDepth ? 1 : 0,
                           dx, dy, x1, y1, x2, y2, m_beginFrameBegins);
    }
    if (!s_noResolveReadback && tileComplete && !dst.isDepth && m_device && m_commandList && m_commandQueue && m_fence) {
        struct ResolveReadbackRule {
            const char* name;
            uint32_t baseMin;
            uint32_t baseMax;
            uint32_t w;
            uint32_t h;
            uint32_t xenosFmt;
            DXGI_FORMAT dxgiFmt;
            uint32_t bpp;
            bool relToVinylBase;
        };
        static constexpr ResolveReadbackRule kResolveReadbackRules[] = {
            { "vinyl-base",      0x00000000u, 0xFFFFFFFFu, 512u, 512u,  6u, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, false },
            { "vinyl-mips",      0x00100000u, 0x00157FFFu,   0u,   0u,  6u, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, true },
            { "vinyl-l0",        0x00000000u, 0xFFFFFFFFu, 1024u, 1024u, 6u, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, false },
            { "rain-vs11aad997", 0x0561F000u, 0x0563FFFFu, 128u, 128u, 37u, DXGI_FORMAT_R32G32_FLOAT,   8u, false },
        };
        static uint32_t s_vinylBase = 0;
        static const bool s_vinylRb = mcla::native::VinylReadbackOn();
        const uint32_t destEndian = rc.copyDestInfo & 0x7u;
        for (const auto& rule : kResolveReadbackRules) {
            const uint32_t key = rule.relToVinylBase ? rc.copyDestBase - s_vinylBase : rc.copyDestBase;
            if ((!s_vinylRb && rule.xenosFmt == 6u) || (rule.relToVinylBase && s_vinylBase == 0u) || key < rule.baseMin || key > rule.baseMax ||
                (rule.w && dw != rule.w) || (rule.h && dh != rule.h) || destFmt != rule.xenosFmt) {
                continue;
            }
            if (&rule == &kResolveReadbackRules[0]) s_vinylBase = rc.copyDestBase;
            const auto rbT0 = std::chrono::steady_clock::now();
            ID3D12Resource* src1xRes = dst.res.Get();
            bool converted = false;
            if (RenderScale() != 1u || dst.fmt != rule.dxgiFmt) {
                if (EnsureResolveConvertPso(rule.dxgiFmt)) {
                    const bool needNew1x = (!m_resolve1xTex || m_resolve1xW != dw || m_resolve1xH != dh || m_resolve1xFmt != rule.dxgiFmt);
                    if (needNew1x) {
                        if (m_resolve1xTex) RetireTarget(m_resolve1xTex);
                        m_resolve1xTex.Reset();
                        D3D12_HEAP_PROPERTIES hp1 = {};
                        hp1.Type = D3D12_HEAP_TYPE_DEFAULT;
                        D3D12_RESOURCE_DESC rd1 = {};
                        rd1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                        rd1.Width = dw;
                        rd1.Height = dh;
                        rd1.DepthOrArraySize = 1;
                        rd1.MipLevels = 1;
                        rd1.Format = rule.dxgiFmt;
                        rd1.SampleDesc.Count = 1;
                        rd1.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                        rd1.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                        if (SUCCEEDED(m_device->CreateCommittedResource(&hp1, D3D12_HEAP_FLAG_NONE, &rd1,
                                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                        IID_PPV_ARGS(&m_resolve1xTex))) && m_resolve1xTex) {
                            m_resolve1xW = dw;
                            m_resolve1xH = dh;
                            m_resolve1xFmt = rule.dxgiFmt;
                        }
                    }
                    if (m_resolve1xTex && m_resolve1xRtvHeap && m_resolve1xSrvHeap) {
                        D3D12_CPU_DESCRIPTOR_HANDLE rtvH = m_resolve1xRtvHeap->GetCPUDescriptorHandleForHeapStart();
                        m_device->CreateRenderTargetView(m_resolve1xTex.Get(), nullptr, rtvH);
                        D3D12_SHADER_RESOURCE_VIEW_DESC srvD = {};
                        srvD.Format = dst.fmt;
                        srvD.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        srvD.Texture2D.MipLevels = 1;
                        m_device->CreateShaderResourceView(dst.res.Get(), &srvD,
                                                           m_resolve1xSrvHeap->GetCPUDescriptorHandleForHeapStart());

                        D3D12_RESOURCE_BARRIER convBar = {};
                        convBar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        convBar.Transition.pResource = m_resolve1xTex.Get();
                        convBar.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                        convBar.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                        convBar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &convBar);

                        ID3D12DescriptorHeap* heaps1[] = { m_resolve1xSrvHeap.Get() };
                        SetDescriptorHeapsObserved(m_commandList.Get(), 1, heaps1);
                        m_commandList->SetGraphicsRootSignature(m_blitRootSignature.Get());
                        m_commandList->SetPipelineState(
                            (rule.dxgiFmt == DXGI_FORMAT_R32G32_FLOAT) ? m_resolveConvPsoRg32f.Get() : m_resolveConvPsoRgba8.Get());
                        m_commandList->SetGraphicsRootDescriptorTable(0, m_resolve1xSrvHeap->GetGPUDescriptorHandleForHeapStart());
                        m_commandList->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
                        const D3D12_VIEWPORT vp1 = { 0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh), 0.0f, 1.0f };
                        const D3D12_RECT sc1 = { 0, 0, static_cast<LONG>(dw), static_cast<LONG>(dh) };
                        m_commandList->RSSetViewports(1, &vp1);
                        m_commandList->RSSetScissorRects(1, &sc1);
                        m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        m_commandList->DrawInstanced(3, 1, 0, 0);

                        convBar.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                        convBar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &convBar);
                        InvalidateBoundState();
                        m_boundTargetsValid = false;
                        InvalidateDrawCaches();
                        src1xRes = m_resolve1xTex.Get();
                        converted = true;
                    }
                }
            }
            if (src1xRes && (converted || (RenderScale() == 1u && dst.fmt == rule.dxgiFmt))) {
                const D3D12_RESOURCE_DESC srcDesc1x = src1xRes->GetDesc();
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp1x = {};
                UINT rows1x = 0;
                UINT64 rowSize1x = 0, total1x = 0;
                m_device->GetCopyableFootprints(&srcDesc1x, 0, 1, 0, &fp1x, &rows1x, &rowSize1x, &total1x);
                if (total1x > 0 && (!m_resolveRbBuf || m_resolveRbBufSize < total1x)) {
                    if (m_resolveRbBuf) RetireTarget(m_resolveRbBuf);
                    m_resolveRbBuf.Reset();
                    D3D12_HEAP_PROPERTIES rhp = {};
                    rhp.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC rbd = {};
                    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    rbd.Width = total1x;
                    rbd.Height = 1;
                    rbd.DepthOrArraySize = 1;
                    rbd.MipLevels = 1;
                    rbd.SampleDesc.Count = 1;
                    rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    if (SUCCEEDED(m_device->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd,
                                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                    IID_PPV_ARGS(&m_resolveRbBuf))) && m_resolveRbBuf) {
                        m_resolveRbBufSize = total1x;
                    }
                }
                if (m_resolveRbBuf && m_resolveRbBufSize >= total1x) {
                    if (!converted) {
                        D3D12_RESOURCE_BARRIER rbb = {};
                        rbb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        rbb.Transition.pResource = src1xRes;
                        rbb.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                        rbb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        rbb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &rbb);
                    }
                    D3D12_TEXTURE_COPY_LOCATION bl1 = {};
                    bl1.pResource = m_resolveRbBuf.Get();
                    bl1.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    bl1.PlacedFootprint = fp1x;
                    D3D12_TEXTURE_COPY_LOCATION sl1 = {};
                    sl1.pResource = src1xRes;
                    sl1.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    m_commandList->CopyTextureRegion(&bl1, 0, 0, 0, &sl1, nullptr);

                    D3D12_RESOURCE_BARRIER rbbBack = {};
                    rbbBack.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    rbbBack.Transition.pResource = src1xRes;
                    rbbBack.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    rbbBack.Transition.StateAfter = converted ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    rbbBack.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &rbbBack);

                    if (FlushActiveCommandLists()) {
                        ++m_currentFenceValue;
                        if (SUCCEEDED(m_commandQueue->Signal(m_fence.Get(), m_currentFenceValue))) {
                            if (m_fence->GetCompletedValue() < m_currentFenceValue && m_fenceEvent) {
                                m_fence->SetEventOnCompletion(m_currentFenceValue, m_fenceEvent);
                                LARGE_INTEGER w0, w1, wf;
                                QueryPerformanceCounter(&w0);
                                WaitForSingleObject(m_fenceEvent, INFINITE);
                                QueryPerformanceCounter(&w1); QueryPerformanceFrequency(&wf);
                                static std::atomic<uint32_t> s_rw{0};
                                static std::atomic<uint64_t> s_rwUs{0};
                                const uint64_t us = static_cast<uint64_t>((w1.QuadPart - w0.QuadPart) * 1000000 / wf.QuadPart);
                                const uint64_t totUs = s_rwUs.fetch_add(us) + us;
                                const uint32_t rwn = s_rw.fetch_add(1) + 1;
                                if (rwn <= 4 || (rwn % 200) == 0)
                                    MCLA_LOG_WARN("RESOLVE-RB-WAIT #{} rule={} base={:08X} waited_us={} total_us={}", rwn, rule.name, rc.copyDestBase, us, totUs);
                            }
                            if (m_currentFenceValue > m_fenceCompletedLB) m_fenceCompletedLB = m_currentFenceValue;
                            void* mapped = nullptr;
                            const D3D12_RANGE rr = { 0, static_cast<SIZE_T>(total1x) };
                            if (SUCCEEDED(m_resolveRbBuf->Map(0, &rr, &mapped)) && mapped) {
                                std::vector<uint8_t> linear(static_cast<size_t>(dw) * dh * rule.bpp);
                                const uint32_t rowBytes = dw * rule.bpp;
                                const auto* srcPtr = static_cast<const uint8_t*>(mapped);
                                for (uint32_t y = 0; y < dh; ++y) {
                                    std::memcpy(linear.data() + static_cast<size_t>(y) * rowBytes,
                                                srcPtr + static_cast<size_t>(y) * fp1x.Footprint.RowPitch,
                                                rowBytes);
                                }
                                const D3D12_RANGE wr = { 0, 0 };
                                m_resolveRbBuf->Unmap(0, &wr);
                                {
                                    static const bool s_vt = std::getenv("MCLA_TEMP_VINYL_TRACE") != nullptr;
                                    static std::atomic<uint32_t> s_vs{0};
                                    if (s_vt && dw == 512u && dh == 512u && s_vs.fetch_add(1) < 40) {
                                        uint32_t nz[4] = {}, mx[4] = {};
                                        uint64_t sum[4] = {};
                                        for (size_t i = 0; i + 3 < linear.size(); i += 4)
                                            for (int c = 0; c < 4; ++c) {
                                                const uint8_t v = linear[i + c];
                                                nz[c] += v != 0; sum[c] += v; mx[c] = std::max<uint32_t>(mx[c], v);
                                            }
                                        const double px = static_cast<double>(linear.size() / 4);
                                        MCLA_LOG_ERROR("VINYL-STATS dest={:08X} nz={}/{}/{}/{} max={}/{}/{}/{} mean={:.1f}/{:.1f}/{:.1f}/{:.1f}",
                                                       rc.copyDestBase, nz[0], nz[1], nz[2], nz[3], mx[0], mx[1], mx[2], mx[3],
                                                       sum[0] / px, sum[1] / px, sum[2] / px, sum[3] / px);
                                    }
                                }

                                if (destEndian >= 1u && destEndian <= 3u) {
                                    ConvertTextureEndianness(destEndian, linear.data(),
                                                             static_cast<uint32_t>(linear.size()), 4u);
                                }
                                const uint32_t pitchTex = std::max(dw, (rc.copyDestPitch & 0x3FFFu));
                                const uint32_t alignedPitch = (pitchTex + 31u) & ~31u;
                                const uint32_t alignedH = (dh + 31u) & ~31u;
                                const uint32_t bpbLog2 = (rule.bpp == 8u) ? 3u : 2u;
                                std::vector<uint8_t> tiled(static_cast<size_t>(alignedPitch) * alignedH * rule.bpp, 0);
                                uint32_t maxEnd = 0;
                                for (uint32_t y = 0; y < dh; ++y) {
                                    for (uint32_t x = 0; x < dw; ++x) {
                                        const int32_t off = GetTiledOffset2D(
                                            static_cast<int32_t>(x), static_cast<int32_t>(y),
                                            alignedPitch, bpbLog2);
                                        if (off >= 0 && static_cast<size_t>(off) + rule.bpp <= tiled.size()) {
                                            std::memcpy(tiled.data() + off,
                                                        linear.data() + (static_cast<size_t>(y) * dw + x) * rule.bpp,
                                                        rule.bpp);
                                            maxEnd = std::max<uint32_t>(maxEnd, static_cast<uint32_t>(off) + rule.bpp);
                                        }
                                    }
                                }
                                if (maxEnd > 0) {
                                    const uint32_t guestVa = 0xA0000000u + rc.copyDestBase;
                                    auto& gmem = GetActiveGuestMemoryView();
                                    if (gmem.WriteBytes(guestVa, tiled.data(), maxEnd)) {
                                        if (traceVinylL0) l0BytesWritten = maxEnd;
                                        static std::atomic<uint64_t> s_rbWrites{0};
                                        const uint64_t rw = s_rbWrites.fetch_add(1, std::memory_order_relaxed) + 1;
                                        if (rw <= 64 || (rw % 200) == 0) {
                                            MCLA_LOG_ERROR("RESOLVE-READBACK #{} rule={} dest={:08X} va={:08X} {}x{} at ({},{}) fmt={} endian={} bytes={} scale={} src(base={} {}x{} fmt={} draws={} sinceClear={}) rect=({},{},{},{}) skip={} clears={}",
                                                          rw, rule.name, rc.copyDestBase, guestVa, dw, dh, dx, dy, destFmt, destEndian, maxEnd, RenderScale(),
                                                          src.base, src.w, src.h, static_cast<int>(src.fmt), src.draws, src.drawsSinceClear, x1, y1, x2, y2, canSkipColorCopy ? 1 : 0, colorHasClears ? 1 : 0);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (rule.xenosFmt == 6u) {
                static std::atomic<uint32_t> s_rbn{0};
                static std::atomic<uint64_t> s_rbUs{0};
                const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - rbT0).count());
                const uint64_t tot = s_rbUs.fetch_add(us) + us;
                const uint32_t k = s_rbn.fetch_add(1) + 1;
                if (k <= 4 || (k % 100) == 0)
                    MCLA_LOG_INFO("VINYL-RB-COST #{} rule={} {}x{} us={} total_us={}", k, rule.name, dw, dh, us, tot);
            }
            break;
        }
    }
    if (traceVinylL0) {
        MCLA_LOG_ERROR("VINYL-L0-WRITE seq={} ticket={} dest={:08X} bytes={}",
                       rc.seq, rc.rbTicket, rc.copyDestBase, l0BytesWritten);
    }
    return true;
}

bool D3D12Backend::EnsureResolveConvertPso(DXGI_FORMAT dstFmt) {
    if (!m_device) return false;
    if (dstFmt == DXGI_FORMAT_R32G32_FLOAT && m_resolveConvPsoRg32f && m_resolve1xRtvHeap && m_resolve1xSrvHeap) return true;
    if (dstFmt == DXGI_FORMAT_R8G8B8A8_UNORM && m_resolveConvPsoRgba8 && m_resolve1xRtvHeap && m_resolve1xSrvHeap) return true;
    if (!EnsureBlitPipeline() || !m_blitRootSignature) return false;

    if (!m_resolve1xRtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.NumDescriptors = 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_resolve1xRtvHeap)))) return false;
    }
    if (!m_resolve1xSrvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.NumDescriptors = 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_resolve1xSrvHeap)))) return false;
    }

    const char* vsHlsl =
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VSOut main(uint id : SV_VertexID) {\n"
        "    VSOut o;\n"
        "    o.uv = float2((id << 1) & 2, id & 2);\n"
        "    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
        "    return o;\n"
        "}\n";
    const char* psHlsl =
        "Texture2D g_tex : register(t0);\n"
        "SamplerState g_sampler : register(s0);\n"
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "float4 main(VSOut i) : SV_Target { return g_tex.Sample(g_sampler, i.uv); }\n";

    renderer::DxcRuntime dxc;
    std::string usedDir, error;
    if (!dxc.Load("", usedDir, error)) return false;
    std::vector<uint8_t> vsBlob, psBlob;
    if (!dxc.Compile(vsHlsl, "main", "vs_6_0", vsBlob, error) ||
        !dxc.Compile(psHlsl, "main", "ps_6_0", psBlob, error)) {
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_blitRootSignature.Get();
    psoDesc.VS = { vsBlob.data(), vsBlob.size() };
    psoDesc.PS = { psBlob.data(), psBlob.size() };
    psoDesc.InputLayout = { nullptr, 0 };
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.RTVFormats[0] = dstFmt;
    psoDesc.NumRenderTargets = 1;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    Microsoft::WRL::ComPtr<ID3D12PipelineState>& targetPso =
        (dstFmt == DXGI_FORMAT_R32G32_FLOAT) ? m_resolveConvPsoRg32f : m_resolveConvPsoRgba8;
    return SUCCEEDED(m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&targetPso))) && targetPso;
}

bool D3D12Backend::EnsureOcclusionQueryResources() {
    if (m_occQueryHeap && m_occReadbackBuf && m_occReadbackMap) return true;
    if (!m_device) return false;
    if (!m_occQueryHeap) {
        D3D12_QUERY_HEAP_DESC qhd = {};
        qhd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
        qhd.Count = kMaxOcclusionQuerySlots;
        if (FAILED(m_device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&m_occQueryHeap))) || !m_occQueryHeap) {
            return false;
        }
    }
    if (!m_occReadbackBuf) {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>(kMaxOcclusionQuerySlots) * sizeof(uint64_t);
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&m_occReadbackBuf))) || !m_occReadbackBuf) {
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE rr = { 0, 0 };
        if (FAILED(m_occReadbackBuf->Map(0, &rr, &mapped)) || !mapped) {
            m_occReadbackBuf.Reset();
            return false;
        }
        m_occReadbackMap = static_cast<const uint64_t*>(mapped);
    }
    return true;
}

static bool OccCloseFixEnabled() {
    static const bool s_on = !MclaEnvFlagOn("MCLA_NO_OCC_CLOSE_FIX");
    return s_on;
}

void D3D12Backend::CloseActiveOcclusionQueriesBeforeClose() {
    if (!OccCloseFixEnabled() || !m_commandList || !m_mainListOpen || m_activeOccSlots.empty()) return;
    const uint32_t count = static_cast<uint32_t>(m_activeOccSlots.size());
    for (const auto& [va, slot] : m_activeOccSlots) {
        m_commandList->EndQuery(m_occQueryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
        m_commandList->ResolveQueryData(m_occQueryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                        slot, 1, m_occReadbackBuf.Get(),
                                        static_cast<UINT64>(slot) * sizeof(uint64_t));
        m_autoClosedOccSlots[va] = { slot, UINT64_MAX };
    }
    m_activeOccSlots.clear();
    static std::atomic<uint32_t> s_occAutoClose{0};
    const uint32_t acN = s_occAutoClose.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (acN <= 8u || (acN % 50u) == 0u) {
        MCLA_LOG_INFO("OCC-AUTOCLOSE #{} auto-closed and resolved {} active query slot(s) before list close", acN, count);
    }
}

bool D3D12Backend::ExecuteQueryOp(const QueryOpCommand& qc) {
    static const bool s_noHwZpd = [] {
        const char* e = std::getenv("MCLA_NO_HW_ZPD");
        const char* e2 = std::getenv("MCLA_NO_OCCLUSION_QUERY");
        return (e && e[0] == '1') || (e2 && e2[0] == '1');
    }();
    if (s_noHwZpd) return false;
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_device || !m_commandList) return false;
    if (m_mtRecorderCount > 1) {
        bool anyMtPending = false;
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            if (m_mtRecorderState[r].drawIssued) { anyMtPending = true; break; }
        }
        if (anyMtPending) FlushActiveCommandLists();
    }
    if (!m_inFrame && !BeginFrameForDraw()) return false;
    if (!EnsureOcclusionQueryResources()) return false;

    if (qc.flags == static_cast<uint8_t>(QueryOpCommand::Op::Begin)) {
        if (OccCloseFixEnabled()) {
            m_autoClosedOccSlots.erase(qc.queryVa);
            auto activeIt = m_activeOccSlots.find(qc.queryVa);
            if (activeIt != m_activeOccSlots.end()) {
                const uint32_t oldSlot = activeIt->second;
                m_commandList->EndQuery(m_occQueryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, oldSlot);
                m_commandList->ResolveQueryData(m_occQueryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                                oldSlot, 1, m_occReadbackBuf.Get(),
                                                static_cast<UINT64>(oldSlot) * sizeof(uint64_t));
                m_activeOccSlots.erase(activeIt);
            }
        }
        const uint32_t slot = (m_occNextSlot++) % kMaxOcclusionQuerySlots;
        m_activeOccSlots[qc.queryVa] = slot;
        m_commandList->BeginQuery(m_occQueryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
        g_occBeginDraws[qc.queryVa] = g_occDrawMono.load(std::memory_order_relaxed);
        return true;
    }
    if (qc.flags == static_cast<uint8_t>(QueryOpCommand::Op::End)) {
        if (OccCloseFixEnabled()) {
            auto autoIt = m_autoClosedOccSlots.find(qc.queryVa);
            if (autoIt != m_autoClosedOccSlots.end()) {
                const AutoClosedOccQuery ac = autoIt->second;
                m_autoClosedOccSlots.erase(autoIt);
                m_pendingOccQueries.push_back({ ac.slot, qc.queryVa, qc.reportVa, ac.fenceValue });
                return true;
            }
        }
        auto it = m_activeOccSlots.find(qc.queryVa);
        if (it == m_activeOccSlots.end()) return false;
        const uint32_t slot = it->second;
        m_activeOccSlots.erase(it);
        {
            const auto bd = g_occBeginDraws.find(qc.queryVa);
            const uint64_t between = bd == g_occBeginDraws.end() ? ~0ull : g_occDrawMono.load(std::memory_order_relaxed) - bd->second;
            static std::atomic<uint32_t> s_ob{0};
            const uint32_t on = s_ob.fetch_add(1) + 1;
            if (on <= 16 || (on % 500) == 0)
                MCLA_LOG_WARN("OCC-BRACKET #{} va={:08X} slot={} drawsBetween={}", on, qc.queryVa, slot, between);
        }
        m_commandList->EndQuery(m_occQueryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
        m_commandList->ResolveQueryData(m_occQueryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                        slot, 1, m_occReadbackBuf.Get(),
                                        static_cast<UINT64>(slot) * sizeof(uint64_t));
        m_pendingOccQueries.push_back({ slot, qc.queryVa, qc.reportVa, UINT64_MAX });
        return true;
    }
    return false;
}

void D3D12Backend::PollPendingOcclusionQueries() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (m_pendingOccQueries.empty() || !m_fence || !m_occReadbackMap) return;
    const uint64_t done = m_fence->GetCompletedValue();
    if (done > m_fenceCompletedLB) m_fenceCompletedLB = done;
    auto bswap32 = [](uint32_t v) -> uint32_t {
        return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
               ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
    };
    auto& gmem = GetActiveGuestMemoryView();
    size_t writeIdx = 0;
    for (size_t i = 0; i < m_pendingOccQueries.size(); ++i) {
        const PendingOccQuery& q = m_pendingOccQueries[i];
        if (q.fenceValue == UINT64_MAX || q.fenceValue > done) {
            m_pendingOccQueries[writeIdx++] = q;
            continue;
        }
        const uint64_t raw = m_occReadbackMap[q.slot];
        const uint32_t zpass = static_cast<uint32_t>(std::min<uint64_t>(raw, 0xFFFFFFFFull));
        if (uint8_t* ptr = gmem.GetHostPtrMutable(q.reportVa, 64u)) {
            LONG* p16 = reinterpret_cast<LONG*>(ptr + 16);
            const LONG expectedBe = static_cast<LONG>(bswap32(0xFFFFFEEDu));
            const LONG replacementBe = static_cast<LONG>(bswap32(zpass));
            {
                static std::atomic<uint32_t> s_zr{0};
                const uint32_t zn = s_zr.fetch_add(1) + 1;
                if (zn <= 8 || (zn % 2000) == 0) {
                    uint32_t cur16 = 0, tot0 = 0; std::memcpy(&cur16, ptr + 16, 4); std::memcpy(&tot0, ptr, 4);
                    MCLA_LOG_WARN("ZPD-REPORT #{} va={:08X} zpass={} cur+16={:08X} sentinel={} total+0={:08X}", zn, q.reportVa, zpass, cur16,
                                  cur16 == static_cast<uint32_t>(expectedBe) ? "present" : "ABSENT-cas-fails", tot0);
                }
            }
            if (InterlockedCompareExchange(p16, replacementBe, expectedBe) == expectedBe) {
                uint32_t zero = 0;
                std::memcpy(ptr + 20, &zero, 4);
                std::memcpy(ptr + 48, &zero, 4);
                std::memcpy(ptr + 52, &zero, 4);
                std::atomic_thread_fence(std::memory_order_release);
            }
        }
    }
    m_pendingOccQueries.resize(writeIdx);
}

void D3D12Backend::ExecuteGuestClear(const native::ClearCommand& cc) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_device) return;
    static std::atomic<uint32_t> s_seen{0}, s_exec{0}, s_noTarget{0}, s_radar{0}, s_base168{0}, s_depth0{0};
    const uint32_t seen = s_seen.fetch_add(1) + 1;
    const uint32_t pitch = cc.surfaceInfo & 0x3FFFu;
    const uint32_t msaa = (cc.surfaceInfo >> 16) & 3u;
    const uint32_t dxgiRaw = MapXenosColorFormatToDxgi((cc.colorInfo >> 16) & 0xFu);
    GuestRtEntry* rt = nullptr;
    GuestDsEntry* ds = nullptr;
    if ((cc.flags & 1u) && pitch && dxgiRaw) {
        const uint64_t key = (1ull << 62) | (uint64_t(cc.colorInfo & 0x7FFu) << 32) | (uint64_t(pitch) << 16) |
                             (uint64_t(msaa) << 8) | uint64_t(dxgiRaw & 0xFFu);
        auto it = m_rtCache.find(key);
        if (it != m_rtCache.end() && it->second.res) rt = &it->second;
    }
    if ((cc.flags & 0x30u) && pitch) {
        const uint64_t dkey = (1ull << 62) | (uint64_t(cc.depthInfo & 0x7FFu) << 32) | (uint64_t(pitch) << 16) |
                              ((cc.depthInfo >> 16) & 1u);
        auto di = m_dsCache.find(dkey);
        if (di != m_dsCache.end() && di->second.res) ds = &di->second;
    }
    if (!rt && !ds) {
        const uint32_t q = s_noTarget.fetch_add(1) + 1;
        if (q <= 8 || (q % 1000) == 0)
            MCLA_LOG_ERROR("GUEST-CLEAR no-target #{} flags={:X} color={:08X} depth={:08X} pitch={}", q, cc.flags,
                           cc.colorInfo, cc.depthInfo, pitch);
        return;
    }
    if (!m_inFrame && !BeginFrameForDraw()) return;
    const LONG rs = static_cast<LONG>(RenderScale());
    auto rects = [&](uint32_t w, uint32_t h, D3D12_RECT* out) -> UINT {
        UINT n = 0;
        for (uint32_t i = 0; i < cc.nRects && i < 8; ++i) {
            const LONG x1 = std::clamp<LONG>(cc.rect[i][0], 0, LONG(w)), y1 = std::clamp<LONG>(cc.rect[i][1], 0, LONG(h));
            const LONG x2 = std::clamp<LONG>(cc.rect[i][2], 0, LONG(w)), y2 = std::clamp<LONG>(cc.rect[i][3], 0, LONG(h));
            if (x2 > x1 && y2 > y1) out[n++] = { x1 * rs, y1 * rs, x2 * rs, y2 * rs };
        }
        return n;
    };
    auto full = [&](uint32_t w, uint32_t h, UINT n, const D3D12_RECT* r) {
        if (cc.nRects == 0) return true;
        for (UINT i = 0; i < n; ++i) if (r[i].left <= 0 && r[i].top <= 0 && r[i].right >= LONG(w) * rs && r[i].bottom >= LONG(h) * rs) return true;
        return false;
    };
    D3D12_RECT rr[8];
    if (rt) {
        const UINT n = rects(rt->w, rt->h, rr);
        if (cc.nRects == 0 || n) {
            D3D12_RESOURCE_STATES& st = RtStateRef(*rt);
            if (st != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                D3D12_RESOURCE_BARRIER b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = rt->res.Get();
                b.Transition.StateBefore = st;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);
                st = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            m_commandList->ClearRenderTargetView(rt->rtv, cc.color, cc.nRects ? n : 0, cc.nRects ? rr : nullptr);
            if (g_f9State.load(std::memory_order_relaxed) == 2)
                F9NoteColorClear(false, cc.colorInfo & 0x7FFu, static_cast<uint64_t>(m_cachePipelineDraws), 0u, cc.seq,
                                 rt->w, rt->h, cc.nRects ? rr : nullptr, cc.nRects ? n : 0u, cc.color);
            if (full(rt->w, rt->h, n, rr)) rt->lastClearList = m_beginFrameBegins;
            rt->drawsSinceClear = 0;
            rt->lastResolveDraws = UINT64_MAX;
            if (rt->w == 220 && rt->h == 220) s_radar.fetch_add(1);
            if ((cc.colorInfo & 0x7FFu) == 168) s_base168.fetch_add(1);
        }
    }
    if (ds) {
        const UINT n = rects(ds->w, ds->h, rr);
        if (StdZShadowFixEnabled() && cc.nRects == 0) {
            const D3D12_CLEAR_FLAGS f = ((cc.flags & 0x10u) ? D3D12_CLEAR_FLAG_DEPTH : D3D12_CLEAR_FLAGS(0)) |
                                        ((cc.flags & 0x20u) ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAGS(0));
            ds->hasPendingClear = true;
            ds->pendingClearZ = cc.z;
            ds->pendingClearStencil = static_cast<UINT8>(cc.stencil & 0xFFu);
            ds->pendingClearFlags = f;
            ds->lastClearList = m_beginFrameBegins;
            ds->lastResolveDraws = UINT64_MAX;
            if ((cc.depthInfo & 0x7FFu) == 0) s_depth0.fetch_add(1);
        } else if (cc.nRects == 0 || n) {
            if (StdZShadowFixEnabled() && ds->hasPendingClear) {
                const float pz = ds->isMirrored ? MirrorDepth(ds->pendingClearZ) : ds->pendingClearZ;
                SetTrackedState(ds->res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                m_commandList->ClearDepthStencilView(ds->dsv, static_cast<D3D12_CLEAR_FLAGS>(ds->pendingClearFlags), pz, ds->pendingClearStencil, 0, nullptr);
                ds->hasPendingClear = false;
            }
            const D3D12_CLEAR_FLAGS f = ((cc.flags & 0x10u) ? D3D12_CLEAR_FLAG_DEPTH : D3D12_CLEAR_FLAGS(0)) |
                                        ((cc.flags & 0x20u) ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAGS(0));
            const float cz = (StdZShadowFixEnabled() && !ds->isMirrored) ? cc.z : MirrorDepth(cc.z);
            m_commandList->ClearDepthStencilView(ds->dsv, f, cz, static_cast<UINT8>(cc.stencil & 0xFFu),
                                                 cc.nRects ? n : 0, cc.nRects ? rr : nullptr);

            if ((cc.flags & 0x30u) == 0x30u && full(ds->w, ds->h, n, rr)) {
                ds->lastClearList = m_beginFrameBegins;
                ds->lastResolveDraws = UINT64_MAX;
            }
            if ((cc.depthInfo & 0x7FFu) == 0) s_depth0.fetch_add(1);
        }
    }
    if (rt || ds) {
        BumpRtPassEpoch();
    }
    const uint32_t e = s_exec.fetch_add(1) + 1;
    if (e <= 8 || (e % 500) == 0)
        MCLA_LOG_ERROR("GUEST-CLEAR exec={} seen={} noTarget={} radar220={} colorBase168={} depthBase0={} | flags={:X} rt={}x{} base={} ds={}x{} rects={} z={:.3f} col=({:.2f},{:.2f},{:.2f},{:.2f})",
                       e, seen, s_noTarget.load(), s_radar.load(), s_base168.load(), s_depth0.load(), cc.flags,
                       rt ? rt->w : 0, rt ? rt->h : 0, cc.colorInfo & 0x7FFu, ds ? ds->w : 0, ds ? ds->h : 0, cc.nRects,
                       cc.z, cc.color[0], cc.color[1], cc.color[2], cc.color[3]);
}

void D3D12Backend::FlushTexProbes() {
    if (m_texProbes.empty() || !m_fence) return;
    const uint64_t target = s_lastSignalledFenceValue;
    if (m_fence->GetCompletedValue() < target) {
        m_fence->SetEventOnCompletion(target, m_fenceEvent);
        if (WaitForSingleObject(m_fenceEvent, 2000) != WAIT_OBJECT_0) { m_texProbes.clear(); return; }
    }
    auto h2f = [](uint16_t h) { const uint32_t e = (h >> 10) & 31, m = h & 1023; float f = e == 0 ? m / 1024.0f / 16384.0f : (e == 31 ? 65504.0f : (1.0f + m / 1024.0f) * std::ldexp(1.0f, int(e) - 15)); return (h & 0x8000) ? 0.0f : f; };
    for (auto& tp : m_texProbes) {
        void* mapped = nullptr;
        D3D12_RANGE rg = { 0, static_cast<SIZE_T>(tp.fp.Footprint.RowPitch) * tp.h };
        if (FAILED(tp.rb->Map(0, &rg, &mapped)) || !mapped) continue;
        const uint8_t* base = static_cast<const uint8_t*>(mapped) + tp.fp.Offset;
        const bool f16 = tp.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
        const bool f32 = tp.fmt == DXGI_FORMAT_R32_FLOAT || tp.fmt == DXGI_FORMAT_R32_TYPELESS;
        const uint32_t bpp = f16 ? 8u : 4u;
        double stSum[3] = {0,0,0}; float stMin[3] = {1e30f,1e30f,1e30f}, stMax[3] = {-1e30f,-1e30f,-1e30f};
        std::vector<uint8_t> out(static_cast<size_t>(tp.w) * tp.h * 3);
        uint64_t nz = 0; uint64_t rowNz[8] = {};
        for (uint32_t y = 0; y < tp.h; ++y) {
            const uint8_t* row = base + static_cast<size_t>(y) * tp.fp.Footprint.RowPitch;
            uint8_t* o = &out[static_cast<size_t>(tp.h - 1 - y) * tp.w * 3];
            for (uint32_t x = 0; x < tp.w; ++x) {
                const uint8_t* p = row + x * bpp;
                bool any = false;
                for (int c = 0; c < 3; ++c) {
                    float raw = f16 ? h2f(*reinterpret_cast<const uint16_t*>(p + c * 2)) : (f32 ? (c == 0 ? *reinterpret_cast<const float*>(p) : 0.0f) : p[c] / 255.0f);
                    stSum[c] += raw; stMin[c] = std::min(stMin[c], raw); stMax[c] = std::max(stMax[c], raw);
                    float v = f16 ? raw * 4.0f : (f32 ? std::min(1.0f, std::max(0.0f, raw)) : raw);
                    any |= v != 0.0f;
                    o[x * 3 + (2 - c)] = static_cast<uint8_t>(255.0f * std::pow(std::min(1.0f, v), f16 ? 1.0f / 2.2f : 1.0f));
                }
                if (any) { ++nz; if (tp.h >= 8) ++rowNz[y * 8 / tp.h]; }
            }
        }
        char fn[160]; snprintf(fn, sizeof fn, "%s%s.bmp", strncmp(tp.name, "stage", 5) == 0 ? "stages/" : "probe_", tp.name);
        if (FILE* f = fopen(fn, "wb")) {
            uint8_t hd[54] = {'B','M'}; const uint32_t sz = 54 + uint32_t(out.size()), off = 54, dib = 40, w = tp.w, hh = tp.h; const uint16_t pl = 1, bc = 24;
            memcpy(hd+2,&sz,4); memcpy(hd+10,&off,4); memcpy(hd+14,&dib,4); memcpy(hd+18,&w,4); memcpy(hd+22,&hh,4); memcpy(hd+26,&pl,2); memcpy(hd+28,&bc,2);
            fwrite(hd,1,54,f); fwrite(out.data(),1,out.size(),f); fclose(f);
        }
        if (strncmp(tp.name, "stage", 5) == 0) { const double np = double(tp.w) * tp.h; MCLA_LOG_WARN("TEMP-STAGE {} {}x{} dxgi={} nonBlackPct={:.2f} min=({:.4g},{:.4g},{:.4g}) max=({:.4g},{:.4g},{:.4g}) mean=({:.4g},{:.4g},{:.4g})", tp.name, tp.w, tp.h, static_cast<uint32_t>(tp.fmt), 100.0 * nz / np, stMin[0], stMin[1], stMin[2], stMax[0], stMax[1], stMax[2], stSum[0]/np, stSum[1]/np, stSum[2]/np); }
        MCLA_LOG_WARN("TEMP-PROBE {} {}x{} fmt={} nonZeroPx={} bands8={},{},{},{},{},{},{},{}", tp.name, tp.w, tp.h, static_cast<uint32_t>(tp.fmt), nz,
                      rowNz[0], rowNz[1], rowNz[2], rowNz[3], rowNz[4], rowNz[5], rowNz[6], rowNz[7]);
        D3D12_RANGE none = { 0, 0 };
        tp.rb->Unmap(0, &none);
    }
    m_texProbes.clear();
}

void D3D12Backend::ReportResolveReadback() {
    FlushTexProbes();
    if (!m_rsRbPending || !m_rsRb || !m_fence) return;
    m_rsRbPending = false;
    const uint64_t target = s_lastSignalledFenceValue;
    if (m_fence->GetCompletedValue() < target) {
        m_fence->SetEventOnCompletion(target, m_fenceEvent);
        if (WaitForSingleObject(m_fenceEvent, 2000) != WAIT_OBJECT_0) return;
    }
    void* mapped = nullptr;
    D3D12_RANGE rg = { 0, static_cast<SIZE_T>(m_rsRbSize) };
    if (FAILED(m_rsRb->Map(0, &rg, &mapped)) || !mapped) return;
    const uint8_t* base = static_cast<const uint8_t*>(mapped) + m_rsRbFp.Offset;
    const uint32_t bpp = (m_rsRbFmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
    uint64_t nz = 0, total = 0;
    for (uint32_t y = 0; y < m_rsRbH; y += 2) {
        const uint8_t* row = base + static_cast<size_t>(y) * m_rsRbFp.Footprint.RowPitch;
        for (uint32_t x = 0; x < m_rsRbW; x += 2) {
            const uint8_t* p = row + static_cast<size_t>(x) * bpp;
            const bool any = bpp == 8 ? ((p[0] | p[1] | p[2] | p[3] | p[4] | p[5]) != 0) : ((p[0] | p[1] | p[2]) != 0);
            nz += any ? 1u : 0u; ++total;
        }
    }
    const uint8_t* c = base + static_cast<size_t>(m_rsRbH / 2) * m_rsRbFp.Footprint.RowPitch + static_cast<size_t>(m_rsRbW / 2) * bpp;
    MCLA_LOG_WARN("TEMP-RESOLVE-RB #{} dest={:08X} {}x{} fmt={} nonZeroPx={}/{} centre={:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}",
                  m_rsRbIdx, m_rsRbBase, m_rsRbW, m_rsRbH, static_cast<uint32_t>(m_rsRbFmt), nz, total,
                  c[0], c[1], c[2], c[3], bpp == 8 ? c[4] : 0, bpp == 8 ? c[5] : 0, bpp == 8 ? c[6] : 0, bpp == 8 ? c[7] : 0);
    D3D12_RANGE none = { 0, 0 };
    m_rsRb->Unmap(0, &none);
}

void D3D12Backend::ReportDrawReadback() {
    if (!m_readbackBuffer || !m_device) return;
    ++m_drawReadbackCompletions;

    const uint64_t fenceTarget = s_lastSignalledFenceValue;
    const uint64_t fenceCompletedAtEntry =
        m_fence ? m_fence->GetCompletedValue() : 0;
    bool fenceWaited = false;
    bool fenceWaitTimedOut = false;
    if (m_fence && fenceCompletedAtEntry < fenceTarget) {
        m_fence->SetEventOnCompletion(fenceTarget, m_fenceEvent);

        fenceWaited = true;
        if (WaitForSingleObject(m_fenceEvent, 2000) != WAIT_OBJECT_0 ||
            m_fence->GetCompletedValue() < fenceTarget) {
            fenceWaitTimedOut = true;
        }
    }
    const uint64_t fenceCompleted = m_fence ? m_fence->GetCompletedValue() : 0;
    if (fenceWaitTimedOut) {
        ++m_drawReadbackFenceTimeouts;
        const uint64_t n = m_drawReadbackFenceTimeouts;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_WARN("D3D12-DRAW-PIXEL #{} fence-wait-timeout target={} "
                          "completed={} -- the copy did not complete in 2 s; the "
                          "sample is NOT taken rather than mapped uncompleted",
                          n, fenceTarget, fenceCompleted);
        }
        return;
    }

    void* mapped = nullptr;
    D3D12_RANGE range = { 0, 0 };
    HRESULT hrMap = m_readbackBuffer->Map(0, &range, &mapped);
    if (FAILED(hrMap) || !mapped) {
        ++m_drawReadbackMapFailures;
        const uint64_t n = m_drawReadbackMapFailures;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_WARN("D3D12-DRAW-PIXEL #{} Map hr=0x{:08X} ppData={} -- the "
                          "copy executed but no value could be read, so no pixel "
                          "is claimed",
                          n, static_cast<uint32_t>(hrMap), mapped);
        }
        return;
    }

    const uint8_t* base = static_cast<const uint8_t*>(mapped) + m_readbackFootprint.Offset;
    const uint32_t pitch = static_cast<uint32_t>(m_readbackRowPitch);

    const uint32_t px = m_width / 2u;
    const uint32_t py = m_height / 2u;
    const size_t probeOffset =
        static_cast<size_t>(py) * pitch + static_cast<size_t>(px) * 4u;
    const uint8_t* p = base + probeOffset;
    const uint8_t preR = p[0], preG = p[1], preB = p[2], preA = p[3];

    static constexpr uint64_t kDrawCensusMaxPixels = 1ull << 20;

    static uint64_t s_drawCensusInconsistent = 0;

    static constexpr uint32_t kDrawCensusDistinctCap = 4096u;
    static constexpr uint32_t kDrawCensusTopN = 8u;
    static constexpr uint64_t kDrawCoverageMaxDim = 1ull << 20;

    static constexpr uint32_t kDrawCensusSlots = kDrawCensusDistinctCap * 4u;

    const uint64_t surfacePixels = static_cast<uint64_t>(m_width) * m_height;
    uint32_t censusStride = 1;
    while (censusStride < m_height && surfacePixels / censusStride > kDrawCensusMaxPixels) {
        censusStride *= 2;
    }

    uint64_t nonBlack = 0, maxChannel = 0, sum = 0, total = 0, censusRows = 0;

    uint8_t r = 0, g = 0, b = 0, a = 0;
    uint64_t probeTaps = 0, probeFromCensus = 0;
    uint32_t lastCensusRow = 0;

    std::vector<uint32_t> slots(kDrawCensusSlots, 0u);
    std::vector<uint32_t> keys;
    std::vector<uint64_t> counts;
    keys.reserve(kDrawCensusDistinctCap);
    counts.reserve(kDrawCensusDistinctCap);
    uint64_t distinctOverflow = 0;

    uint64_t exactBlack = 0;
    for (uint32_t y = 0; y < m_height; y += censusStride) {
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        lastCensusRow = y;

        const bool probeRow = (y == py);
        for (uint32_t x = 0; x < m_width; ++x) {
            const uint8_t* q = row + static_cast<size_t>(x) * 4u;

            if (probeRow && x == px) {
                r = q[0]; g = q[1]; b = q[2]; a = q[3];
                ++probeTaps; ++probeFromCensus;
            }
            if (q[0] | q[1] | q[2]) ++nonBlack;
            if (q[0] > maxChannel) maxChannel = q[0];
            if (q[1] > maxChannel) maxChannel = q[1];
            if (q[2] > maxChannel) maxChannel = q[2];
            sum += static_cast<uint64_t>(q[0]) + q[1] + q[2];
            ++total;

            const uint32_t key = static_cast<uint32_t>(q[0]) |
                                 (static_cast<uint32_t>(q[1]) << 8) |
                                 (static_cast<uint32_t>(q[2]) << 16) |
                                 (static_cast<uint32_t>(q[3]) << 24);
            uint32_t slot = ((key * 2654435761u) >> 12) & (kDrawCensusSlots - 1u);
            uint32_t probes = 0;
            uint32_t found = 0u;
            while (probes < kDrawCensusSlots) {
                const uint32_t occupant = slots[slot];
                if (occupant == 0u) break;
                if (keys[occupant - 1u] == key) { found = occupant; break; }
                slot = (slot + 1u) & (kDrawCensusSlots - 1u);
                ++probes;
            }
            if (found != 0u) {
                ++counts[found - 1u];
            } else if (slots[slot] == 0u && keys.size() < kDrawCensusDistinctCap) {
                keys.push_back(key);
                counts.push_back(1u);
                slots[slot] = static_cast<uint32_t>(keys.size());
            } else {

                ++distinctOverflow;
            }
            if (q[0] == 0u && q[1] == 0u && q[2] == 0u && q[3] == 255u) ++exactBlack;
        }
        ++censusRows;
    }

    if (probeTaps == 0) {
        const uint8_t* row = base + static_cast<size_t>(py) * pitch;
        const uint8_t* q = row + static_cast<size_t>(px) * 4u;
        r = q[0]; g = q[1]; b = q[2]; a = q[3];
        ++probeTaps;
    }

    uint32_t modalIdx = 0;
    for (size_t i = 1; i < keys.size(); ++i) {
        if (counts[i] > counts[modalIdx]) modalIdx = static_cast<uint32_t>(i);
    }
    const uint32_t modalKey = keys.empty() ? 0u : keys[modalIdx];
    const uint64_t modalCount = keys.empty() ? 0u : counts[modalIdx];
    const uint8_t modalR = static_cast<uint8_t>(modalKey & 0xFFu);
    const uint8_t modalG = static_cast<uint8_t>((modalKey >> 8) & 0xFFu);
    const uint8_t modalB = static_cast<uint8_t>((modalKey >> 16) & 0xFFu);
    const uint8_t modalA = static_cast<uint8_t>((modalKey >> 24) & 0xFFu);

    std::string topRgba;
    {
        char ent[80];
        std::vector<uint8_t> taken(keys.size(), 0u);
        for (uint32_t n = 0; n < kDrawCensusTopN; ++n) {
            size_t best = keys.size();
            for (size_t i = 0; i < keys.size(); ++i) {
                if (taken[i] != 0u) continue;
                if (best == keys.size() || counts[i] > counts[best] ||
                    (counts[i] == counts[best] && keys[i] < keys[best])) {
                    best = i;
                }
            }
            if (best == keys.size()) break;
            taken[best] = 1u;
            std::snprintf(ent, sizeof(ent), "%s(%u,%u,%u,%u)x%llu",
                          topRgba.empty() ? "" : " ",
                          static_cast<unsigned>(keys[best] & 0xFFu),
                          static_cast<unsigned>((keys[best] >> 8) & 0xFFu),
                          static_cast<unsigned>((keys[best] >> 16) & 0xFFu),
                          static_cast<unsigned>((keys[best] >> 24) & 0xFFu),
                          static_cast<unsigned long long>(counts[best]));
            topRgba.append(ent);
        }
        if (topRgba.empty()) topRgba = "none";
        if (keys.size() > kDrawCensusTopN) {
            std::snprintf(ent, sizeof(ent), " (+%llu not shown)",
                          static_cast<unsigned long long>(keys.size() -
                                                           kDrawCensusTopN));
            topRgba.append(ent);
        }
    }

    const uint32_t kNoCoord = static_cast<uint32_t>(-1);
    uint64_t changedPx = 0;
    uint32_t chgMinX = kNoCoord, chgMaxX = 0, chgMinY = kNoCoord, chgMaxY = 0;
    int64_t chgRows = 0, chgCols = 0;
    int64_t chgFirstRow = -1, chgLastRow = -1, chgFirstCol = -1, chgLastCol = -1;
    int64_t chgFirstRowCount = -1, chgLastRowCount = -1;
    int64_t chgFirstColCount = -1, chgLastColCount = -1;
    const bool coverageRefused =
        (static_cast<uint64_t>(m_width) + m_height) > kDrawCoverageMaxDim;
    std::vector<uint32_t> rowHits;
    std::vector<uint32_t> colHits;
    if (!coverageRefused) {
        rowHits.assign(m_height, 0u);
        colHits.assign(m_width, 0u);
        for (uint32_t y = 0; y < m_height; y += censusStride) {
            const uint8_t* row = base + static_cast<size_t>(y) * pitch;
            for (uint32_t x = 0; x < m_width; ++x) {
                const uint8_t* q = row + static_cast<size_t>(x) * 4u;
                const uint32_t key = static_cast<uint32_t>(q[0]) |
                                     (static_cast<uint32_t>(q[1]) << 8) |
                                     (static_cast<uint32_t>(q[2]) << 16) |
                                     (static_cast<uint32_t>(q[3]) << 24);
                if (key == modalKey) continue;
                ++changedPx;
                if (x < chgMinX) chgMinX = x;
                if (x > chgMaxX) chgMaxX = x;
                if (y < chgMinY) chgMinY = y;
                if (y > chgMaxY) chgMaxY = y;
                ++rowHits[y];
                ++colHits[x];
            }
        }
        for (uint32_t y = 0; y < m_height; ++y) {
            if (rowHits[y] == 0u) continue;

            if (chgFirstRow < 0) { chgFirstRow = static_cast<int64_t>(y);
                                   chgFirstRowCount = rowHits[y]; }
            chgLastRow = static_cast<int64_t>(y);
            chgLastRowCount = rowHits[y];
            ++chgRows;
        }
        for (uint32_t x = 0; x < m_width; ++x) {
            if (colHits[x] == 0u) continue;
            if (chgFirstCol < 0) { chgFirstCol = static_cast<int64_t>(x);
                                   chgFirstColCount = colHits[x]; }
            chgLastCol = static_cast<int64_t>(x);
            chgLastColCount = colHits[x];
            ++chgCols;
        }
    }

    char chgBox[96];
    if (changedPx == 0u) {
        std::snprintf(chgBox, sizeof(chgBox), "absent");
    } else {
        std::snprintf(chgBox, sizeof(chgBox), "x%u..%u y%u..%u",
                      static_cast<unsigned>(chgMinX), static_cast<unsigned>(chgMaxX),
                      static_cast<unsigned>(chgMinY), static_cast<unsigned>(chgMaxY));
    }

    const uint64_t blackImplied = total - (nonBlack < total ? nonBlack : total);

    const size_t censusFirstByte = 0;
    const size_t censusLastByte = static_cast<size_t>(lastCensusRow) * pitch +
                                  static_cast<size_t>(m_width) * 4u - 1u;
    const bool probeInsideCensusRange =
        probeOffset >= censusFirstByte && (probeOffset + 3u) <= censusLastByte;
    const uint64_t channelSamples = total * 3u;
    const double meanChannel = channelSamples
                                   ? static_cast<double>(sum) / static_cast<double>(channelSamples)
                                   : 0.0;

    double printedMean = meanChannel;
    if (meanChannel > static_cast<double>(maxChannel)) {
        const uint64_t bad = ++s_drawCensusInconsistent;
        printedMean = std::numeric_limits<double>::quiet_NaN();
        MCLA_LOG_WARN("D3D12-DRAW-CENSUS-INCONSISTENT #{} sum={} channelSamples={} "
                      "maxChannel={} nonBlack={}/{} -- meanChannel is printed as nan "
                      "in the D3D12-DRAW-PIXEL row because it exceeded maxChannel, "
                      "which no mean over the same bytes can do. The denominators "
                      "and the raw sums are here so it can be recomputed",
                      bad, sum, channelSamples, maxChannel, nonBlack, total);
    }

    m_lastPixelX = px;
    m_lastPixelY = py;
    m_lastPixelR = r;
    m_lastPixelG = g;
    m_lastPixelB = b;
    m_lastPixelA = a;
    m_lastPixelNonBlack = nonBlack;
    m_lastPixelMaxChannel = maxChannel;
    m_lastPixelMeanChannel = printedMean;
    m_lastPixelTotal = total;
    m_lastPixelRowPitch = pitch;
    m_lastPixelValid = true;

    const uint64_t n = m_drawReadbackCompletions;

    MCLA_LOG_INFO(
        "D3D12-DRAW-PIXEL #{} rgba=({},{},{},{}) at ({},{}) of {}x{} rowPitch={} | "
        "nonBlack={}/{} ({:.4f}%) maxChannel={} meanChannel={:.4f} -- READ THESE "
        "VALUES, they are the first pixel values this backend has ever reported. "
        "Path: the draw targeted {}, CopyTextureRegion "
        "copied that surface into a D3D12_HEAP_TYPE_READBACK heap buffer "
        "inside the same command list, PresentOwnedFrame executed and signalled "
        "the fence, and Map on that heap -- which is mappable by definition -- "
        "returned these bytes. rgba is one probe at the viewport centre, not a "
        "summary of the frame; nonBlack/maxChannel/meanChannel are the whole "
        "surface. alpha=255 with rgb=0,0,0 is black, which is a real answer and "
        "is reported as one. F-726 APPENDED FIELDS, every field above is "
        "unchanged and in its old position: sum={} channelSamples={} censusRows={} "
        "censusStride={} -- F-726 also changed the MEAN's denominator from "
        "pixels to channelSamples (it was 3x too large, which is how w700.log "
        "line 7830 came to print a mean above its own maximum) and bounds the "
        "census, so a census with censusStride>1 covers the rows listed, not "
        "necessarily every row. F-727 APPENDED FIELDS: copyAfterDraw={} "
        "drawSeq={} -- copyAfterDraw=1 means this copy was recorded AFTER a draw "
        "call was issued on this command list, so the sample describes the draw's "
        "output. copyAfterDraw=0 is the F-727 defect: the copy was recorded before "
        "any draw call, so the sample describes the surface as it was BEFORE the "
        "draw -- which for a first frame is this backend's own placeholder clear, "
        "kPlaceholderBackBufferClear = {{0.02f,0.03f,0.05f,1.0f}}, and that "
        "quantises to rgba=(5,8,13,255). build/w701.log printed exactly that and "
        "was NOT a guest pixel. drawSeq is the F-653 draw ordinal this sample is "
        "attributed to. F-728 APPENDED FIELDS, every field above is unchanged and "
        "in its old position: probeTaps={} probeFromCensus={} "
        "probePreRgba=({},{},{},{}) probeByteOffset={} censusByteRange={}..{} "
        "probeInsideCensusRange={} fenceTarget={} fenceCompleted={} "
        "fenceWaited={} -- rgba is now the loop's OWN read of that pixel, taken "
        "from the same q as the four census fields above, so it cannot disagree "
        "with them; probeTaps=1 is that tap happening. probePreRgba is the same "
        "four bytes read immediately after Map, which is where this row used to "
        "take them from, and it is printed so that if the wait above is ever "
        "broken again the difference shows up here instead of as a row that "
        "contradicts itself. probeFromCensus=0 means the stride skipped the "
        "probe's row and the probe was read from it immediately after the loop. "
        "probeByteOffset and censusByteRange are byte offsets into the same "
        "mapped buffer, so the two can be compared directly. fenceTarget is the "
        "value PresentOwnedFrame signalled for THIS list and fenceWaited says "
        "whether the Map was ordered after the copy: fenceWaited=0 means every "
        "field in this row describes whatever the buffer held at Map time. "
        "distinctRgba={} distinctCapped={} topRgba={} -- the number of DIFFERENT "
        "rgba values the examined pixels hold and the eight most common of them "
        "with their pixel counts. This is the field that separates one region of "
        "one colour from scattered pixels: a single-colour region drives "
        "distinctRgba to 2 (the region and the background it cut into) and puts "
        "essentially every pixel count on one entry of topRgba, while scattered "
        "pixels of many colours leave distinctRgba high and spread the counts. "
        "distinctCapped=1 means the surface held more distinct values than the "
        "census table holds and that modalRgba and topRgba below are then exact "
        "only over the first values the table took, which the row does not hide: "
        "distinctCapped=0 is the only reading in which they are exact over "
        "everything examined. "
        "modalRgba=({},{},{},{}) modalCount={} -- the most common single rgba "
        "value of the examined pixels, and how many of them carry it. "
        "changedPx={} changedBox={} -- changedPx is the count of examined pixels "
        "whose rgba is NOT modalRgba, and changedBox is the smallest rectangle "
        "containing all of them. The comparison is against the surface's OWN "
        "most common colour rather than against black, because the placeholder "
        "clear is rgba=(5,8,13,255): it is not black, it covers most of an "
        "unrasterised surface, so a box of the non-black pixels is the whole "
        "surface by construction and would say nothing about where anything was "
        "drawn. changedBox=absent with changedPx=0 is not a zero-size box: it "
        "means every examined pixel WAS the modal value, so the examined set is "
        "uniform, and no corner is printed because no region exists to bound. "
        "changedRows={} changedCols={} changedFirstRow={} changedFirstRowCount={} "
        "changedLastRow={} changedLastRowCount={} changedFirstCol={} "
        "changedFirstColCount={} changedLastCol={} changedLastColCount={} "
        "coverageRefused={} -- how many distinct rows and columns of the surface "
        "hold at least one changed pixel, and how many changed pixels sit on the "
        "first and last of them. changedRows and changedCols are COUNTS and are "
        "0 when no row or column holds a changed pixel; changedFirstRow, "
        "changedLastRow, changedFirstCol and changedLastCol are INDICES and print "
        "-1 in that same case, so -1 there means there is no such row, not that "
        "row -1 was measured. A solid rectangle has a small count on its "
        "first and last row and column (its edge lengths) and a large count in "
        "the middle; pixels scattered over the same area have few changed pixels "
        "per row and column and hit rows and columns the rectangle misses. A "
        "coverageRefused=1 with every coverage field at -1 means the surface has "
        "more rows plus columns than the census will allocate counters for and "
        "those measurements were NOT taken; -1 is a refusal marker there, not a "
        "count. "
        "exactBlack={} blackImplied={} -- exactBlack counts examined pixels whose "
        "four bytes are exactly 0,0,0,255, and blackImplied is total - nonBlack, "
        "which is what the nonBlack percentage above implies. nonBlack tests "
        "(r|g|b)!=0, so blackImplied also counts rgba=(0,0,0,0) and is an upper "
        "bound on exactBlack; the two are equal if and only if every black pixel "
        "in the examined set also carries alpha 255. Every F-729 field describes "
        "the same examined rows and pixels as the fields above it, so censusStride "
        "and censusRows bound all of them the same way",
        n, r, g, b, a, px, py, m_width, m_height, pitch, nonBlack, total,
        total ? (100.0 * static_cast<double>(nonBlack) / static_cast<double>(total)) : 0.0,
        maxChannel, m_lastPixelMeanChannel,

        (m_drawsIntoGuestRt && m_guestRt) ? "the guest's render target (EDRAM)"
                                          : "the swap-chain back buffer",
        sum, channelSamples, censusRows,
        static_cast<uint64_t>(censusStride),
        s_readbackCopyAfterDraw ? 1 : 0, s_readbackDrawSeq,
        probeTaps, probeFromCensus, preR, preG, preB, preA, probeOffset,
        censusFirstByte, censusLastByte, probeInsideCensusRange ? 1 : 0,
        fenceTarget, fenceCompleted, fenceWaited ? 1 : 0,
        static_cast<uint64_t>(keys.size()), distinctOverflow ? 1 : 0,
        topRgba.c_str(), static_cast<unsigned>(modalR), static_cast<unsigned>(modalG),
        static_cast<unsigned>(modalB), static_cast<unsigned>(modalA), modalCount,
        changedPx, chgBox, chgRows, chgCols, chgFirstRow, chgFirstRowCount,
        chgLastRow, chgLastRowCount, chgFirstCol, chgFirstColCount,
        chgLastCol, chgLastColCount, coverageRefused ? 1 : 0,
        exactBlack, blackImplied);

    if (PixProbeCompareEnabled() && m_width == 1280u && m_height == 720u &&
        s_pixprobe3dRbSlot < kBufferCount && m_pixprobe3dRbPending[s_pixprobe3dRbSlot]) {
        auto& scene = m_pixprobe3dRb[s_pixprobe3dRbSlot];
        void* sceneData = nullptr;
        const D3D12_RANGE readRange = {0, std::size(kPixProbeComparePoints) * kPixProbeCompareStride};
        if (scene && SUCCEEDED(scene->Map(0, &readRange, &sceneData)) && sceneData) {
            for (size_t i = 0; i < std::size(kPixProbeComparePoints); ++i) {
                if (!(s_pixprobeCompareMask & (1u << i))) continue;
                const auto [x, y] = PixProbeComparePoints()[i];
                uint16_t hdr[4] = {};
                std::memcpy(hdr, static_cast<const uint8_t*>(sceneData) + i * kPixProbeCompareStride, sizeof(hdr));
                const uint8_t* ldr = base + y * pitch + x * 4u;
                MCLA_LOG_INFO("PIXPROBE-COMPARE present={} at=({}, {}) world=({:.5f},{:.5f},{:.5f}) final=({},{},{}) exactBlack={}",
                              m_presentedFrames, x, y, PixProbeHalfToFloat(hdr[0]), PixProbeHalfToFloat(hdr[1]),
                              PixProbeHalfToFloat(hdr[2]), ldr[0], ldr[1], ldr[2], exactBlack);
            }
            const D3D12_RANGE written = {0, 0};
            scene->Unmap(0, &written);
        }
        m_pixprobe3dRbPending[s_pixprobe3dRbSlot] = false;
    }

    if (PixProbeEnabled()) {

        uint32_t sx = 0, sy = 0;
        PixProbeXY(sx, sy);
        const PixProbePass ppMode = PixProbePassMode();
        auto formatSlots = [](const uint32_t (&arr)[32]) {
            std::string out;
            char t[16];
            for (uint32_t s = 0; s < 32; ++s) {
                std::snprintf(t, sizeof(t), "%s%u", s ? "," : "", arr[s]);
                out.append(t);
            }
            return out;
        };
        std::string sceneRgbaStr = "none";
        if (ppMode != PixProbePass::kPost && s_pixprobe3dRbSlot < kBufferCount &&
            m_pixprobe3dRbPending[s_pixprobe3dRbSlot] && m_pixprobe3dRb[s_pixprobe3dRbSlot]) {
            void* sMap = nullptr;
            D3D12_RANGE sRange = { 0, 16 };
            if (SUCCEEDED(m_pixprobe3dRb[s_pixprobe3dRbSlot]->Map(0, &sRange, &sMap)) && sMap) {
                const uint8_t* p = static_cast<const uint8_t*>(sMap);
                const DXGI_FORMAT fmt = m_pixprobe3dRbFmt[s_pixprobe3dRbSlot];
                char buf[96];
                if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                    std::snprintf(buf, sizeof(buf), "(%u,%u,%u,%u)[base=%08X]", p[0], p[1], p[2], p[3],
                                  m_pixprobe3dRbBase[s_pixprobe3dRbSlot]);
                } else if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                    std::snprintf(buf, sizeof(buf), "(%u,%u,%u,%u)[base=%08X]", p[2], p[1], p[0], p[3],
                                  m_pixprobe3dRbBase[s_pixprobe3dRbSlot]);
                } else if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                    uint16_t h[4] = {};
                    std::memcpy(h, p, sizeof(h));
                    std::snprintf(buf, sizeof(buf), "(%.4f,%.4f,%.4f,%.4f)[fp16,base=%08X]",
                                  PixProbeHalfToFloat(h[0]), PixProbeHalfToFloat(h[1]),
                                  PixProbeHalfToFloat(h[2]), PixProbeHalfToFloat(h[3]),
                                  m_pixprobe3dRbBase[s_pixprobe3dRbSlot]);
                } else if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
                    uint32_t v = 0;
                    std::memcpy(&v, p, sizeof(v));
                    std::snprintf(buf, sizeof(buf), "(%u,%u,%u,%u)[10b,base=%08X]",
                                  v & 0x3FFu, (v >> 10) & 0x3FFu, (v >> 20) & 0x3FFu, (v >> 30) & 0x3u,
                                  m_pixprobe3dRbBase[s_pixprobe3dRbSlot]);
                } else {
                    uint64_t raw = 0;
                    std::memcpy(&raw, p, sizeof(raw));
                    std::snprintf(buf, sizeof(buf), "fmt=%u:0x%016llX[base=%08X]",
                                  static_cast<uint32_t>(fmt), (unsigned long long)raw,
                                  m_pixprobe3dRbBase[s_pixprobe3dRbSlot]);
                }
                sceneRgbaStr = buf;
                D3D12_RANGE wRange = { 0, 0 };
                m_pixprobe3dRb[s_pixprobe3dRbSlot]->Unmap(0, &wRange);
            }
            m_pixprobe3dRbPending[s_pixprobe3dRbSlot] = false;
        }
        auto logTexJoin = [&](const char* passTag, uint64_t dSeq, uint64_t pHash, uint64_t pProg,
                              const PixprobeTex* texArr, uint32_t texCnt) {
            for (uint32_t i = 0; i < texCnt; ++i) {
                const PixprobeTex& t = texArr[i];
                MCLA_LOG_ERROR("PS-TEX-JOIN pass={} drawSeq={} psProg={:016X} psHash={:016X} slot={} base={:08X} "
                               "fmt={} {}x{} packed={} mips={} swz={:03X} gamma={} colourMatched={}",
                               passTag, dSeq, pProg, pHash, t.slot, t.base,
                               t.fmt, t.w, t.h, t.packed, t.mips, t.swz, t.gamma,
                               m_resolvedLastColour.count(t.base) ? 1 : 0);
            }
        };
        if (sx < m_width && sy < m_height) {
            const uint8_t* sp = base + static_cast<size_t>(sy) * pitch + static_cast<size_t>(sx) * 4u;
            if (ppMode == PixProbePass::k3d) {
                if (s_pixprobe3d.valid) {
                    const std::string slots3d = formatSlots(s_pixprobe3d.stagedSlots);
                    MCLA_LOG_ERROR("D3D12-PIXPROBE #{} at ({},{}) of {}x{} rgba=({},{},{},{}) sceneRgba={} "
                                  "pass=3d psProg={:016X} psHash={:016X} drawSeq={} captureSeq={} draws3d={} "
                                  "rtBase={} {}x{} primVerts={} slots=[{}]",
                                  n, sx, sy, m_width, m_height,
                                  sp[0], sp[1], sp[2], sp[3], sceneRgbaStr.c_str(),
                                  s_pixprobe3d.psProgHash, s_pixprobe3d.psHash, s_readbackDrawSeq,
                                  s_pixprobe3d.drawSeq, s_pixprobeFrame3dCount,
                                  s_pixprobe3d.rtBase, s_pixprobe3d.rtW, s_pixprobe3d.rtH,
                                  s_pixprobe3d.primVerts, slots3d.c_str());
                    logTexJoin("3d", s_pixprobe3d.drawSeq, s_pixprobe3d.psHash, s_pixprobe3d.psProgHash,
                               s_pixprobe3d.tex, s_pixprobe3d.texCount);
                } else {
                    MCLA_LOG_WARN("D3D12-PIXPROBE #{} at ({},{}) of {}x{} rgba=({},{},{},{}) pass=3d no-3d-draw-captured",
                                  n, sx, sy, m_width, m_height, sp[0], sp[1], sp[2], sp[3]);
                }
            } else {
                const std::string slots = formatSlots(s_pixprobeStagedSlots);
                MCLA_LOG_ERROR("D3D12-PIXPROBE #{} at ({},{}) of {}x{} rgba=({},{},{},{}) pass=post "
                              "psProg={:016X} psHash={:016X} drawSeq={} captureSeq={} slots=[{}]",
                              n, sx, sy, m_width, m_height,
                              sp[0], sp[1], sp[2], sp[3],
                              s_pixprobePsProgHash, s_pixprobePsHash, s_readbackDrawSeq, s_pixprobeDrawSeq,
                              slots.c_str());
                logTexJoin("post", s_readbackDrawSeq, s_pixprobePsHash, s_pixprobePsProgHash,
                           s_pixprobeTex, s_pixprobeTexCount);
                if (ppMode == PixProbePass::kBoth && s_pixprobe3d.valid) {
                    const std::string slots3d = formatSlots(s_pixprobe3d.stagedSlots);
                    MCLA_LOG_ERROR("D3D12-PIXPROBE-3D #{} at ({},{}) of {}x{} sceneRgba={} "
                                   "psProg={:016X} psHash={:016X} captureSeq={} draws3d={} "
                                   "rtBase={} {}x{} primVerts={} indexed={} hasDsv={} slots=[{}]",
                                   n, sx, sy, m_width, m_height, sceneRgbaStr.c_str(),
                                   s_pixprobe3d.psProgHash, s_pixprobe3d.psHash,
                                   s_pixprobe3d.drawSeq, s_pixprobeFrame3dCount,
                                   s_pixprobe3d.rtBase, s_pixprobe3d.rtW, s_pixprobe3d.rtH,
                                   s_pixprobe3d.primVerts, s_pixprobe3d.indexed ? 1 : 0,
                                   s_pixprobe3d.hasDsv ? 1 : 0, slots3d.c_str());
                    logTexJoin("3d", s_pixprobe3d.drawSeq, s_pixprobe3d.psHash, s_pixprobe3d.psProgHash,
                               s_pixprobe3d.tex, s_pixprobe3d.texCount);
                }
            }
            if (ppMode != PixProbePass::kPost && s_pixprobe3dRingCount > 0) {
                std::string ringStr;
                for (uint32_t i = 0; i < s_pixprobe3dRingCount; ++i) {
                    const Pixprobe3dRingEntry& re = s_pixprobe3dRing[i];
                    char rb[128];
                    std::snprintf(rb, sizeof(rb), "%s[seq=%llu prog=%016llX bank=%016llX n=%u tex=%u base0=%08X]",
                                  i ? " " : "", (unsigned long long)re.lastDrawSeq,
                                  (unsigned long long)re.psProgHash, (unsigned long long)re.psHash,
                                  re.draws, re.texCount, re.firstTexBase);
                    ringStr.append(rb);
                }
                MCLA_LOG_ERROR("D3D12-PIXPROBE-3D-RING #{} draws3d={} distinct={} {}",
                               n, s_pixprobeFrame3dCount, s_pixprobe3dRingCount, ringStr.c_str());
            }
        } else {
            MCLA_LOG_WARN("D3D12-PIXPROBE #{} sample-out-of-range at ({},{}) of {}x{} "
                          "-- ({},{}) is outside this surface, no pixel read",
                          n, sx, sy, m_width, m_height, sx, sy);
        }
    }

    if (m_drawsIntoGuestRt) {
        m_guestRtChangedPx = changedPx;
        m_guestRtModalRgba = modalKey;
        m_guestRtModalCount = modalCount;
    }

    uint32_t& s_bmpSaved = s_bmpSavedFs;
    uint32_t bmpFrameIndex = (m_frameIndex == 0) ? (kBufferCount - 1) : (m_frameIndex - 1);
    if (bmpFrameIndex >= kBufferCount) bmpFrameIndex = 0;
    ID3D12Resource* bmpTarget = m_renderTargets[bmpFrameIndex].Get();

    static const bool s_bmpDump = MclaEnvFlagOn("MCLA_BMP_DUMP");

    const uint64_t s_bmpSkip = BmpSkip();
    static const bool s_noBmpBoundPresent = MclaEnvFlagOn("MCLA_NO_BMP_READBACK_BOUND");
    static const bool s_noBmpSkipBypassFixPresent = MclaEnvFlagOn("MCLA_NO_BMP_SKIP_BYPASS_FIX");
    bool bmpDue = false;
    if (s_noBmpSkipBypassFixPresent) {
        bmpDue = (s_bmpSaved == 0 || m_presentedFrames >= s_lastBmpFrame + BmpEvery());
        const uint64_t bmpEveryMs = BmpEveryMs();
        if (bmpEveryMs != 0) {
            const auto now = std::chrono::steady_clock::now();
            bmpDue = (s_bmpSaved == 0 ||
                      std::chrono::duration_cast<std::chrono::milliseconds>(now - s_lastBmpTime).count()
                          >= static_cast<int64_t>(bmpEveryMs));
            if (bmpDue) s_lastBmpTime = now;
        }
    } else {
        bmpDue = IsBmpDumpDue(m_presentedFrames, s_noBmpBoundPresent);
    }
    if (s_bmpDump && m_presentedFrames >= s_bmpSkip && (s_noBmpBoundPresent || s_bmpSaved < BmpMax()) && bmpTarget && m_width > 0 && m_height > 0 &&
        bmpDue) {
        s_lastBmpFrame = m_presentedFrames;
        s_lastBmpTime = std::chrono::steady_clock::now();
        const uint32_t bmpSeq = s_bmpSaved++;

        if (std::FILE* sf = std::fopen("bmp_sidecar.csv", "a")) {
            auto nowT = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            std::fprintf(sf, "bmp=%u,present=%llu,ms=%llu\n",
                         bmpSeq, (unsigned long long)m_presentedFrames,
                         (unsigned long long)nowT);
            std::fclose(sf);
        }
        char bmpName[64];
        std::snprintf(bmpName, sizeof(bmpName), "d3d12_frame_%04u.bmp", bmpSeq);
        if (FILE* f = std::fopen(bmpName, "wb")) {
#pragma pack(push, 1)
            struct {
                uint16_t bfType = 0x4D42;
                uint32_t bfSize = 0;
                uint16_t bfReserved1 = 0;
                uint16_t bfReserved2 = 0;
                uint32_t bfOffBits = 54;
                uint32_t biSize = 40;
                int32_t  biWidth = 0;
                int32_t  biHeight = 0;
                uint16_t biPlanes = 1;
                uint16_t biBitCount = 32;
                uint32_t biCompression = 0;
                uint32_t biSizeImage = 0;
                int32_t  biXPelsPerMeter = 0;
                int32_t  biYPelsPerMeter = 0;
                uint32_t biClrUsed = 0;
                uint32_t biClrImportant = 0;
            } hdr;
#pragma pack(pop)
            hdr.biWidth = static_cast<int32_t>(m_width);
            hdr.biHeight = -static_cast<int32_t>(m_height);
            hdr.bfSize = 54 + m_width * m_height * 4;
            std::fwrite(&hdr, 1, sizeof(hdr), f);
            std::vector<uint8_t> rowBuf(m_width * 4);

            uint8_t lutR[256], lutG[256], lutB[256];
            const bool bmpLut = m_drawsIntoGuestRt && GammaLutActive();
            for (uint32_t k = 0; k < 256u; ++k) lutR[k] = lutG[k] = lutB[k] = uint8_t(k);
            if (bmpLut) {
                uint32_t lut[256];
                (void)mcla::gpu::CpGammaLut256(lut);
                for (uint32_t k = 0; k < 256u; ++k) {
                    lutR[k] = uint8_t((((lut[k] >> 20) & 1023u) * 255u + 511u) / 1023u);
                    lutG[k] = uint8_t((((lut[k] >> 10) & 1023u) * 255u + 511u) / 1023u);
                    lutB[k] = uint8_t(((lut[k] & 1023u) * 255u + 511u) / 1023u);
                }
            }
            for (uint32_t row = 0; row < m_height; ++row) {
                const uint8_t* srcRow = base + static_cast<size_t>(row) * pitch;
                for (uint32_t col = 0; col < m_width; ++col) {

                    rowBuf[col * 4 + 0] = lutB[srcRow[col * 4 + 2]];
                    rowBuf[col * 4 + 1] = lutG[srcRow[col * 4 + 1]];
                    rowBuf[col * 4 + 2] = lutR[srcRow[col * 4 + 0]];
                    rowBuf[col * 4 + 3] = srcRow[col * 4 + 3];
                }
                std::fwrite(rowBuf.data(), 1, m_width * 4, f);
            }
            std::fclose(f);
        }
    }

    m_readbackBuffer->Unmap(0, nullptr);
}

static uint32_t s_lateFrameBuffer = 0;
static uint64_t s_lateFrameEverWritten = 0;
static uint64_t s_lateFramePresents = 0;
static uint64_t s_lateFrameClears = 0;
static uint64_t s_lateFrameDraws = 0;
static uint64_t s_lateFrameBlits = 0;
static uint64_t s_lateFrameDrawsOnList = 0;

bool D3D12Backend::RecordLateFrameReadback() {
    if (m_readbackDisabled) return false;
    static const bool s_lateDiag = [] { const char* e = std::getenv("MCLA_LOG_LEVEL"); return e && e[0] != '6'; }();
    if (!s_lateDiag) return false;
    if (m_lateFrameReadbackAttempts >= D3D12Backend::kLateFrameReadbackMaxReadbacks) {
        if (!m_lateFrameExhaustedLogged) {
            m_lateFrameExhaustedLogged = true;
            MCLA_LOG_INFO("LATE-FRAME-PIXEL exhausted after {} readbacks "
                          "(kLateFrameReadbackMaxReadbacks={}) -- recording OFF for "
                          "the rest of the process, for the reason the draw-path "
                          "bound gives: each readback is a GPU-to-CPU fence wait",
                          m_lateFrameReadbackAttempts,
                          D3D12Backend::kLateFrameReadbackMaxReadbacks);
        }
        return false;
    }
    if (!m_commandList || !m_inFrame) return false;
    if (m_frameIndex >= kBufferCount || !m_renderTargets[m_frameIndex]) return false;
    if (!EnsureDrawReadback()) return false;

    ++m_lateFrameReadbackAttempts;

    s_lateFrameBuffer = m_frameIndex;
    s_lateFrameDrawsOnList = s_drawIssuedOnList ? 1u : 0u;
    const BufferLedger& led = m_ledger[m_frameIndex];
    s_lateFrameEverWritten = led.everWritten;
    s_lateFramePresents = led.presents;
    s_lateFrameClears = led.clears;
    s_lateFrameDraws = led.draws;
    s_lateFrameBlits = led.blits;

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = m_renderTargets[m_frameIndex].Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);

    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = m_readbackBuffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = m_readbackFootprint;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = m_renderTargets[m_frameIndex].Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    m_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);
    return true;
}

void D3D12Backend::ReportLateFrameReadback() {
    if (!m_readbackBuffer || !m_device) return;
    ++m_lateFrameReadbackCompletions;

    const uint64_t fenceTarget = s_lastSignalledFenceValue;
    const uint64_t fenceCompletedAtEntry =
        m_fence ? m_fence->GetCompletedValue() : 0;
    bool fenceWaited = false;
    bool fenceWaitTimedOut = false;
    if (m_fence && fenceCompletedAtEntry < fenceTarget) {
        m_fence->SetEventOnCompletion(fenceTarget, m_fenceEvent);

        fenceWaited = true;
        if (WaitForSingleObject(m_fenceEvent, 2000) != WAIT_OBJECT_0 ||
            m_fence->GetCompletedValue() < fenceTarget) {
            fenceWaitTimedOut = true;
        }
    }
    const uint64_t fenceCompleted = m_fence ? m_fence->GetCompletedValue() : 0;
    if (fenceWaitTimedOut) {
        ++m_lateFrameReadbackFenceTimeouts;
        const uint64_t n = m_lateFrameReadbackFenceTimeouts;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_WARN("LATE-FRAME-PIXEL #{} fence-wait-timeout target={} "
                          "completed={} -- the copy did not complete in 2 s; the "
                          "sample is NOT taken rather than mapped uncompleted",
                          n, fenceTarget, fenceCompleted);
        }
        return;
    }

    void* mapped = nullptr;
    D3D12_RANGE range = { 0, 0 };
    HRESULT hrMap = m_readbackBuffer->Map(0, &range, &mapped);
    if (FAILED(hrMap) || !mapped) {
        ++m_lateFrameReadbackMapFailures;
        const uint64_t n = m_lateFrameReadbackMapFailures;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_WARN("LATE-FRAME-PIXEL #{} Map hr=0x{:08X} ppData={} buffer={} "
                          "-- the copy executed but no value could be read, so this "
                          "row claims nothing about what the window is showing",
                          n, static_cast<uint32_t>(hrMap), mapped, s_lateFrameBuffer);
        }
        return;
    }

    const uint8_t* base = static_cast<const uint8_t*>(mapped) + m_readbackFootprint.Offset;
    const uint32_t pitch = static_cast<uint32_t>(m_readbackRowPitch);

    static constexpr uint64_t kLateCensusMaxPixels = 1ull << 20;
    static constexpr uint32_t kLateCensusDistinctCap = 4096u;
    static constexpr uint32_t kLateCensusTopN = 8u;
    static constexpr uint32_t kLateCensusSlots = kLateCensusDistinctCap * 4u;

    const uint64_t surfacePixels = static_cast<uint64_t>(m_width) * m_height;
    uint32_t censusStride = 1;
    while (censusStride < m_height && surfacePixels / censusStride > kLateCensusMaxPixels) {
        censusStride *= 2;
    }

    uint64_t nonBlack = 0, maxChannel = 0, sum = 0, total = 0, censusRows = 0;
    uint64_t exactBlack = 0;
    uint64_t pr = 0, pg = 0, pb = 0, pa = 0;
    std::vector<uint32_t> slots(kLateCensusSlots, 0u);
    std::vector<uint32_t> keys;
    std::vector<uint64_t> counts;
    keys.reserve(kLateCensusDistinctCap);
    counts.reserve(kLateCensusDistinctCap);
    uint64_t distinctOverflow = 0;
    for (uint32_t y = 0; y < m_height; y += censusStride) {
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        for (uint32_t x = 0; x < m_width; ++x) {
            const uint8_t* q = row + static_cast<size_t>(x) * 4u;
            if (q[0] | q[1] | q[2]) ++nonBlack;
            if (q[0] > maxChannel) maxChannel = q[0];
            if (q[1] > maxChannel) maxChannel = q[1];
            if (q[2] > maxChannel) maxChannel = q[2];
            sum += static_cast<uint64_t>(q[0]) + q[1] + q[2];
            ++total;
            const uint32_t key = static_cast<uint32_t>(q[0]) |
                                 (static_cast<uint32_t>(q[1]) << 8) |
                                 (static_cast<uint32_t>(q[2]) << 16) |
                                 (static_cast<uint32_t>(q[3]) << 24);
            uint32_t slot = ((key * 2654435761u) >> 12) & (kLateCensusSlots - 1u);
            uint32_t probes = 0;
            uint32_t found = 0u;
            while (probes < kLateCensusSlots) {
                const uint32_t occupant = slots[slot];
                if (occupant == 0u) break;
                if (keys[occupant - 1u] == key) { found = occupant; break; }
                slot = (slot + 1u) & (kLateCensusSlots - 1u);
                ++probes;
            }
            if (found != 0u) {
                ++counts[found - 1u];
            } else if (slots[slot] == 0u && keys.size() < kLateCensusDistinctCap) {
                keys.push_back(key);
                counts.push_back(1u);
                slots[slot] = static_cast<uint32_t>(keys.size());
            } else {
                ++distinctOverflow;
            }
            if (q[0] == 0u && q[1] == 0u && q[2] == 0u && q[3] == 255u) ++exactBlack;
        }
        ++censusRows;
    }

    {
        const uint8_t* row = base + static_cast<size_t>(m_height / 2u) * pitch;
        const uint8_t* q = row + static_cast<size_t>(m_width / 2u) * 4u;
        pr = q[0]; pg = q[1]; pb = q[2]; pa = q[3];
    }

    uint32_t modalKey = 0;
    uint64_t modalCount = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (counts[i] > modalCount) { modalCount = counts[i]; modalKey = keys[i]; }
    }
    const unsigned modalR = modalKey & 0xFFu;
    const unsigned modalG = (modalKey >> 8) & 0xFFu;
    const unsigned modalB = (modalKey >> 16) & 0xFFu;
    const unsigned modalA = (modalKey >> 24) & 0xFFu;

    uint64_t changedPx = 0;
    int64_t chgMinX = -1, chgMaxX = -1, chgMinY = -1, chgMaxY = -1;
    for (uint32_t y = 0; y < m_height; y += censusStride) {
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        for (uint32_t x = 0; x < m_width; ++x) {
            const uint8_t* q = row + static_cast<size_t>(x) * 4u;
            const uint32_t key = static_cast<uint32_t>(q[0]) |
                                 (static_cast<uint32_t>(q[1]) << 8) |
                                 (static_cast<uint32_t>(q[2]) << 16) |
                                 (static_cast<uint32_t>(q[3]) << 24);
            if (key == modalKey) continue;
            ++changedPx;
            const int64_t lx = static_cast<int64_t>(x);
            const int64_t ly = static_cast<int64_t>(y);
            if (chgMinX < 0 || lx < chgMinX) chgMinX = lx;
            if (chgMaxX < 0 || lx > chgMaxX) chgMaxX = lx;
            if (chgMinY < 0 || ly < chgMinY) chgMinY = ly;
            if (chgMaxY < 0 || ly > chgMaxY) chgMaxY = ly;
        }
    }

    std::string topRgba;
    {
        std::vector<uint32_t> order(keys.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = static_cast<uint32_t>(i);
        std::stable_sort(order.begin(), order.end(),
                         [&](uint32_t l, uint32_t r2) { return counts[l] > counts[r2]; });
        uint32_t shown = 0;
        for (uint32_t idx : order) {
            if (shown >= kLateCensusTopN) break;
            if (shown) topRgba.append(" ");
            char ent[80];
            const uint32_t k = keys[idx];
            std::snprintf(ent, sizeof(ent), "(%u,%u,%u,%u)x%llu",
                          static_cast<unsigned>(k & 0xFFu),
                          static_cast<unsigned>((k >> 8) & 0xFFu),
                          static_cast<unsigned>((k >> 16) & 0xFFu),
                          static_cast<unsigned>((k >> 24) & 0xFFu),
                          static_cast<unsigned long long>(counts[idx]));
            topRgba.append(ent);
            ++shown;
        }
        if (topRgba.empty()) topRgba = "none";
    }

    std::string chgBox = "absent";
    if (changedPx != 0) {
        char box[96];
        std::snprintf(box, sizeof(box), "x%lld..%lld y%lld..%lld",
                      static_cast<long long>(chgMinX), static_cast<long long>(chgMaxX),
                      static_cast<long long>(chgMinY), static_cast<long long>(chgMaxY));
        chgBox = box;
    }

    const uint64_t n = m_lateFrameReadbackAttempts;
    MCLA_LOG_INFO("LATE-FRAME-PIXEL #{} buffer={} of {} buffers everWritten={} "
                  "writes={} clears={} draws={} blits={} presentedWithNoDraw={} "
                  "drawsOnList={} fenceTarget={} fenceCompleted={} fenceWaited={} "
                  "rgba=({},{},{},{}) at ({},{}) of {}x{} rowPitch={} nonBlack={}/{} "
                  "maxChannel={} sum={} channelSamples={} censusRows={} "
                  "censusStride={} distinctRgba={} distinctCapped={} topRgba={} "
                  "modalRgba=({},{},{},{}) modalCount={} changedPx={} changedBox={} "
                  "exactBlack={} -- WHICH BUFFER THE WINDOW WAS SHOWING, sampled "
                  "from a present that recorded NO draw on its command list, so it "
                  "is the frame that was on screen and not a frame the guest drew. "
                  "drawsOnList=0 is the whole point of this row and it is what "
                  "makes it a late-frame sample: a row that can only be produced by "
                  "a draw cannot say this. everWritten=0 would mean the swap chain "
                  "rotated onto a resource nothing has ever written, and the "
                  "present of it is refused by name rather than shown. distinctRgba "
                  "and topRgba are what say whether the window is showing "
                  "uninitialised memory: uninitialised is many colours with the "
                  "counts spread out, a rotated stale frame is one or two colours "
                  "with one count carrying almost all of them. changedBox is the "
                  "smallest rectangle holding every examined pixel that differs "
                  "from the surface's OWN modal value, not from black, so a frame "
                  "whose background is itself non-black still bounds its content. "
                  "Nothing here is clamped and no value is substituted for a pixel "
                  "that was not read",
                  n, s_lateFrameBuffer, kBufferCount, s_lateFrameEverWritten,
                  s_lateFrameClears + s_lateFrameDraws + s_lateFrameBlits,
                  s_lateFrameClears, s_lateFrameDraws, s_lateFrameBlits,
                  s_lateFramePresents, s_lateFrameDrawsOnList,
                  fenceTarget, fenceCompleted, fenceWaited ? 1 : 0,
                  static_cast<unsigned>(pr), static_cast<unsigned>(pg),
                  static_cast<unsigned>(pb), static_cast<unsigned>(pa),
                  m_width / 2u, m_height / 2u, m_width, m_height, pitch,
                  nonBlack, total, maxChannel, sum, total * 3ull,
                  censusRows, censusStride,
                  static_cast<uint64_t>(keys.size()),
                  distinctOverflow ? 1 : 0, topRgba.c_str(),
                  modalR, modalG, modalB, modalA, modalCount,
                  changedPx, chgBox.c_str(), exactBlack);

    m_readbackBuffer->Unmap(0, nullptr);
}

void D3D12Backend::WaitForGpu() {
    if (!m_device || !m_commandQueue || !m_fence || !m_fenceEvent) return;

    uint64_t fenceVal = ++m_currentFenceValue;
    if (SUCCEEDED(m_commandQueue->Signal(m_fence.Get(), fenceVal))) {
        if (m_fence->GetCompletedValue() < fenceVal) {
            m_fence->SetEventOnCompletion(fenceVal, m_fenceEvent);
            WaitForSingleObject(m_fenceEvent, INFINITE);
        }
    }
}

bool D3D12Backend::StreamingUpload(ID3D12Resource* dest, const void* data, uint32_t size) {
    if (!m_device || !m_copyQueue || !m_copyCommandList || !dest || !data || size == 0) return false;

    D3D12_HEAP_PROPERTIES uploadHeapProps = {};
    uploadHeapProps.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC bufDesc = {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = (size + 255) & ~255u;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuffer;
    HRESULT hr = m_device->CreateCommittedResource(
        &uploadHeapProps, D3D12_HEAP_FLAG_NONE,
        &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&uploadBuffer));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: StreamingUpload CreateCommittedResource failed hr=0x{:08X}",
                       static_cast<uint32_t>(hr));
        return false;
    }

    void* mapped = nullptr;
    D3D12_RANGE readRange = {0, 0};
    hr = uploadBuffer->Map(0, &readRange, &mapped);
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: StreamingUpload Map failed hr=0x{:08X}",
                       static_cast<uint32_t>(hr));
        return false;
    }
    memcpy(mapped, data, size);
    uploadBuffer->Unmap(0, nullptr);

    hr = m_copyCommandList->Reset(m_copyAllocator.Get(), nullptr);
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: StreamingUpload CopyReset failed hr=0x{:08X}",
                       static_cast<uint32_t>(hr));
        return false;
    }

    m_copyCommandList->CopyBufferRegion(dest, 0, uploadBuffer.Get(), 0, size);

    hr = m_copyCommandList->Close();
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: StreamingUpload Close failed hr=0x{:08X}",
                       static_cast<uint32_t>(hr));
        return false;
    }

    ID3D12CommandList* lists[] = { m_copyCommandList.Get() };
    m_copyQueue->ExecuteCommandLists(1, lists);

    return true;
}

void D3D12Backend::SetGraphicsSettings(const GraphicsSettings& s) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    m_graphicsSettings = s;
    MCLA_LOG_INFO("D3D12Backend: Graphics settings updated: internal={}x{}, scale={:.2f}, aspect={}, vsync={}",
                  s.internalWidth, s.internalHeight, s.renderScale, s.aspectCorrection, s.vsync);
}

float D3D12Backend::GuestAspectRatio() const {

    const float live = s_wave3LiveAspect.load(std::memory_order_relaxed);
    const float a = (live >= 0.0f && std::isfinite(live))
                        ? live : m_graphicsSettings.guestAspectRatio;
    if (a == 0.0f && m_swapW > 0 && m_swapH > 0) {
        return static_cast<float>(m_swapW) / static_cast<float>(m_swapH);
    }
    return (a > 0.0f && std::isfinite(a)) ? a : (16.0f / 9.0f);
}

D3D12_VIEWPORT D3D12Backend::GetAspectCorrectViewport(float targetAspect) const {
    if (m_swapW == 0 || m_swapH == 0) {
        return { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
    }

    if (targetAspect <= 0.0f) {
        targetAspect = 16.0f / 9.0f;
    }

    const float w = static_cast<float>(m_swapW);
    const float h = static_cast<float>(m_swapH);
    const float windowAspect = w / h;

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, w, h, 0.0f, 1.0f };

    constexpr float kAspectEpsilon = 0.001f;
    if (windowAspect > targetAspect + kAspectEpsilon) {

        const float targetW = h * targetAspect;
        vp.Width = targetW;
        vp.Height = h;
        vp.TopLeftX = (w - targetW) * 0.5f;
        vp.TopLeftY = 0.0f;
    } else if (windowAspect < targetAspect - kAspectEpsilon) {

        const float targetH = w / targetAspect;
        vp.Width = w;
        vp.Height = targetH;
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = (h - targetH) * 0.5f;
    } else {
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = w;
        vp.Height = h;
    }

    return vp;
}

bool D3D12Backend::Resize(uint32_t width, uint32_t height) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_swapChain) return false;

    if (width == 0 || height == 0) {
        m_isMinimized = true;
        MCLA_LOG_INFO("D3D12Backend: Window minimized (width={}, height={}), skipping ResizeBuffers", width, height);
        return true;
    }

    m_isMinimized = false;
    MCLA_LOG_INFO("D3D12Backend: Resizing swap chain to {}x{}", width, height);

    WaitForGpu();

    for (uint32_t i = 0; i < kBufferCount; ++i) {
        m_renderTargets[i].Reset();
        m_fenceValues[i] = m_fenceValues[m_frameIndex];
    }

    m_fbTexture.Reset();
    m_fbUpload.Reset();
    m_fbFootprint = {};
    m_fbTexW = 0;
    m_fbTexH = 0;
    m_fbTexState = D3D12_RESOURCE_STATE_COPY_DEST;

    HRESULT hr = m_swapChain->ResizeBuffers(kBufferCount, width, height, m_swapChainFormat,
                                            m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: ResizeBuffers failed with hr=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }
    if (m_hdrActive) {
        (void)m_swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    }

    m_width = width;
    m_height = height;

    if (!m_guestRtValid)
        PublishClipDisableExtent("resize", m_width, m_height, m_cachePipelineDraws);

    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();

    InvalidateDrawCaches();
    BumpRtPassEpoch();

    ResetBufferLedger("ResizeBuffers");

    return CreateRenderTargets();
}

bool D3D12Backend::WaitForCurrentFrameGpu() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    return WaitForCurrentFrameGpuUnlocked();
}

bool D3D12Backend::WaitForCurrentFrameGpuUnlocked() {
    if (!m_initialized) return false;

    static const bool s_fenceLb = !MclaEnvFlagOn("MCLA_NO_FENCE_LB");
    if (s_fenceLb && m_fenceValues[m_frameIndex] <= m_fenceCompletedLB) {
        g_fenceWaitCalls.fetch_add(1, std::memory_order_relaxed);
        if (!m_pendingOccQueries.empty()) PollPendingOcclusionQueries();
        return true;
    }
    uint64_t completedVal = m_fence->GetCompletedValue();
    if (completedVal > m_fenceCompletedLB) m_fenceCompletedLB = completedVal;
    g_fenceWaitCalls.fetch_add(1, std::memory_order_relaxed);
    if (completedVal < m_fenceValues[m_frameIndex]) {
        const auto t0 = std::chrono::steady_clock::now();
        m_fence->SetEventOnCompletion(m_fenceValues[m_frameIndex], m_fenceEvent);
        WaitForSingleObject(m_fenceEvent, INFINITE);
        g_fenceWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
        g_fenceWaitBlocked.fetch_add(1, std::memory_order_relaxed);
        if (m_fenceValues[m_frameIndex] > m_fenceCompletedLB) m_fenceCompletedLB = m_fenceValues[m_frameIndex];
    }
    if (!m_pendingOccQueries.empty()) PollPendingOcclusionQueries();
    return true;
}

static const char* const kBeginFrameGateName[] = {
    "not-initialised",
    "already-in-frame",
    "fence-gate",
    "allocator-reset",
    "commandlist-reset",
};
static_assert(sizeof(kBeginFrameGateName) / sizeof(kBeginFrameGateName[0]) ==
                  static_cast<size_t>(D3D12Backend::BeginFrameGate::kCount),
              "every BeginFrameGate needs a name token, or a refusal would be "
              "counted under a gate the log cannot name");

void D3D12Backend::RecordBeginFrameRefusal(BeginFrameGate gate, uint32_t a,
                                           uint32_t b) {
    const size_t idx = static_cast<size_t>(gate);

    const uint64_t n = ++m_beginFrameRefusalByGate[idx];
    ++m_beginFrameRefusals;
    if (!ShouldLogRefusal(n)) {
        return;
    }
    MCLA_LOG_WARN(
        "D3D12-BEGINFRAME-REFUSE #{} gate={} a={} b={} returned=false | "
        "begins={} refusals={} frameIndex={} inFrame={} initialized={} "
        "presented={} drawn={} abandoned={} | a/b are the refusing gate's own "
        "inputs, copied verbatim at the call site and NOT interpreted: "
        "not-initialised passes (0,0); already-in-frame passes "
        "(m_frameIndex, m_presentedFrames); fence-gate passes "
        "(m_frameIndex,0); allocator-reset and commandlist-reset pass "
        "(m_frameIndex, HRESULT). begins=0 with refusals>0 means the frame "
        "context NEVER opened, which is a different fault from a frame refused "
        "once in a while. already-in-frame is the latch fault: a frame was begun "
        "and never released (see D3D12-FRAME-ABANDONED).",
        n, kBeginFrameGateName[idx], a, b, m_beginFrameBegins,
        m_beginFrameRefusals, m_frameIndex, m_inFrame ? 1u : 0u,
        m_initialized ? 1u : 0u, m_presentedFrames, m_drawOwnedFrames,
        m_framesAbandoned);
}

void D3D12Backend::InvalidateUnsubmittedResolvedTextures() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    bool dropped = false;
    const auto drop = [&](ResolvedTex& rt) {
        rt.state = rt.stateAtFrameStart;
        if (rt.contentGen != 0 && rt.contentGen <= m_submittedResolveGeneration) return;
        dropped |= rt.valid;
        rt.valid = false;
        rt.contentGen = 0;
    };
    for (auto& kv : m_resolved) drop(kv.second);
    for (auto& kv : m_resolvedAlt) {
        for (ResolvedTex& rt : kv.second) drop(rt);
    }
    for (auto& kv : m_resMips) {
        ResMipChain& c = kv.second;
        c.tex.state = c.tex.stateAtFrameStart;
        c.tex.lastWriteOrder = c.writeOrderAtListStart;
        if (!c.filledMask) continue;
        for (uint32_t l = 0; l < c.levels; ++l) {
            if (!(c.filledMask & (1u << l))) continue;
            if (c.filledEpoch[l] != 0 && c.filledEpoch[l] <= m_submittedMainSegmentEpoch) continue;
            c.filledMask &= ~(1u << l);
            c.filledEpoch[l] = 0;
            dropped = true;
        }
    }
    if (dropped) AdvanceSrvTableEpoch();
}

void D3D12Backend::AbandonFrame(const char* owner) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_inFrame) {
        return;
    }
    if (m_commandList && m_mainListOpen) {
        CloseActiveOcclusionQueriesBeforeClose();

        const HRESULT hrClose = m_commandList->Close();
        m_mainListOpen = false;
        if (FAILED(hrClose)) {
            const uint64_t cn = ++m_frameAbandonCloseFailures;
            if (ShouldLogRefusal(cn)) {
                MCLA_LOG_WARN("D3D12-FRAME-ABANDON #{} owner={} list->Close() "
                              "failed hr=0x{:08X}; the latch is still being "
                              "released, so the next BeginFrame may refuse on "
                              "its own gate and will name it",
                              cn, owner, static_cast<uint32_t>(hrClose));
            }
        }
    }
    if (ReflCensusEnabled() || F9GarageT13Enabled()) ReflCensusInvalidateActive(kReflCensusInvalidAbandon);
    if (m_mtRecorderCount > 1) {
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            if (m_mtCommandLists[r] && m_mtRecorderState[r].listOpen) {
                (void)m_mtCommandLists[r]->Close();
                m_mtRecorderState[r].listOpen = false;
            }
            m_mtRecorderState[r].ResetFrameAccumulators();
            m_mtRecorderState[r].ResetListBindState();
        }
    }
    InvalidateUnsubmittedResolvedTextures();
    m_activePassTargets = GuestPassTargets{};
    m_inFrame = false;
    m_frameWriter = FrameOwner::None;
    m_boundTargetsValid = false;
    InvalidateDrawCaches();
    BumpRtPassEpoch();
    for (uint32_t h = 0; h < kSamplerHeapCount; ++h) {
        for (auto& sb : m_samplerHeaps[h].blocks) {
            if (sb.fenceValue == UINT64_MAX) sb.fenceValue = m_currentFenceValue;
            if (sb.lastBeginFrame == m_beginFrameBegins) sb.lastBeginFrame = 0;
        }
    }
    if (m_drawsThisFrame > m_maxDrawsThisFrame)
        m_maxDrawsThisFrame = m_drawsThisFrame;
    m_drawsThisFrame = 0;

    {
        static uint32_t s_abandonDiag = 0;
        const uint32_t ad = ++s_abandonDiag;
        if (ad <= 6) {
            MCLA_LOG_INFO("ABANDON-STATE #{} owner={} guestRtState={} restoring={}",
                          ad, owner,
                          static_cast<unsigned>(m_guestRtState),
                          static_cast<unsigned>(m_guestRtStateAtFrameStart));
        }
    }
    m_guestRtState = m_guestRtStateAtFrameStart;
    for (auto& kv : m_rtCache) kv.second.state = kv.second.stateAtFrameStart;
    if (m_activeRt) m_guestRtState = m_activeRt->state;
    const uint64_t n = ++m_framesAbandoned;
    if (ShouldLogRefusal(n)) {
        MCLA_LOG_WARN(
            "D3D12-FRAME-ABANDONED #{} owner={} beganFrame={} frameIndex={} "
            "presented={} drawn={} -- the frame was begun and then DROPPED "
            "without a present, so its command list was closed and m_inFrame "
            "released here instead of leaving the next BeginFrame to refuse. "
            "Both halves are required: releasing the latch alone leaves the "
            "list recording and the next ID3D12CommandAllocator::Reset fails "
            "with 0x80070057.",
            n, owner, m_beginFrameBegins, m_frameIndex, m_presentedFrames,
            m_drawOwnedFrames);
    }
}

void D3D12Backend::ProbeDeviceCapabilities() {
    static const bool s_noCapProbes = MclaEnvFlagOn("MCLA_NO_CAP_PROBES");
    if (s_noCapProbes || !m_device) return;

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5 = {};
    if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
        if (opts5.RaytracingTier == D3D12_RAYTRACING_TIER_1_1) m_caps.dxrTier = 11u;
        else if (opts5.RaytracingTier == D3D12_RAYTRACING_TIER_1_0) m_caps.dxrTier = 10u;
        else m_caps.dxrTier = 0u;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1 = {};
    if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1)))) {
        m_caps.waveOpsSupported = opts1.WaveOps != FALSE;
        m_caps.waveLaneCountMin = opts1.WaveLaneCountMin;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS4 opts4 = {};
    if (SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &opts4, sizeof(opts4)))) {
        m_caps.fp16Supported = opts4.Native16BitShaderOpsSupported != FALSE;
    }

    m_caps.probed = true;
}

void D3D12Backend::ProbeDisplayCapabilities() {
    static const bool s_noCapProbes = MclaEnvFlagOn("MCLA_NO_CAP_PROBES");
    if (s_noCapProbes) return;

    if (m_swapChain) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        if (SUCCEEDED(m_swapChain->GetContainingOutput(&output)) && output) {
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output.As(&output6)) && output6) {
                DXGI_OUTPUT_DESC1 od = {};
                if (SUCCEEDED(output6->GetDesc1(&od))) {
                    m_caps.hdrDisplayCapable = (od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                    m_caps.hdrMaxLuminance = od.MaxLuminance;
                    m_caps.hdrMinLuminance = od.MinLuminance;
                    m_caps.hdrMaxFullFrameLuminance = od.MaxFullFrameLuminance;
                }
            }
        }
        UINT csSupport = 0;
        if (SUCCEEDED(m_swapChain->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &csSupport))) {
            m_caps.hdr10SwapChainSupport = (csSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0;
        }
    }

    if (m_commandQueue) {
        UINT64 freq = 0;
        if (SUCCEEDED(m_commandQueue->GetTimestampFrequency(&freq))) {
            m_tsFrequency = freq;
            m_caps.gpuTimestampFrequency = freq;
        }
    }

    MCLA_LOG_INFO("P2-CAPABILITIES tearing={} hdrDisplay={} hdr10Swap={} maxNits={:.0f} "
                  "dxrTier={} shaderModel=0x{:X} waveOps={} lanes={} fp16={} tsFreq={} "
                  "(off: MCLA_NO_CAP_PROBES=1)",
                  m_caps.tearingSupported ? 1 : 0,
                  m_caps.hdrDisplayCapable ? 1 : 0,
                  m_caps.hdr10SwapChainSupport ? 1 : 0,
                  m_caps.hdrMaxLuminance,
                  m_caps.dxrTier,
                  m_caps.shaderModel,
                  m_caps.waveOpsSupported ? 1 : 0,
                  m_caps.waveLaneCountMin,
                  m_caps.fp16Supported ? 1 : 0,
                  m_caps.gpuTimestampFrequency);
}

bool D3D12Backend::EnsureGpuTimestampResources() {
    if (m_tsInitAttempted) return m_tsEnabled;
    m_tsInitAttempted = true;

    static const bool s_noGpuTs = MclaEnvFlagOn("MCLA_NO_GPU_TIMESTAMPS");
    if (s_noGpuTs || !m_device || !m_commandQueue) return false;

    if (m_tsFrequency == 0) {
        UINT64 freq = 0;
        if (FAILED(m_commandQueue->GetTimestampFrequency(&freq)) || freq == 0) {
            return false;
        }
        m_tsFrequency = freq;
        m_caps.gpuTimestampFrequency = freq;
    }

    D3D12_QUERY_HEAP_DESC qhd = {};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = kBufferCount * kTsSlotsPerFrame;
    if (FAILED(m_device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&m_tsQueryHeap))) || !m_tsQueryHeap) {
        return false;
    }

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = static_cast<UINT64>(kBufferCount) * static_cast<UINT64>(kTsSlotsPerFrame) * sizeof(uint64_t);
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&m_tsReadbackBuf))) || !m_tsReadbackBuf) {
        m_tsQueryHeap.Reset();
        return false;
    }

    void* mapped = nullptr;
    D3D12_RANGE rr = { 0, static_cast<SIZE_T>(rd.Width) };
    if (FAILED(m_tsReadbackBuf->Map(0, &rr, &mapped)) || !mapped) {
        m_tsReadbackBuf.Reset();
        m_tsQueryHeap.Reset();
        return false;
    }
    m_tsReadbackMap = static_cast<const uint64_t*>(mapped);
    m_tsEnabled = true;
    return true;
}

void D3D12Backend::TransitionGpuPass(TsPassBucket nextBucket) {
    if (!m_tsEnabled || !m_mainListOpen || !m_tsQueryHeap || m_frameIndex >= kBufferCount ||
        !m_tsFrameStartRecorded[m_frameIndex]) {
        return;
    }
    if (m_tsActiveBucket[m_frameIndex] == nextBucket) return;
    const uint32_t cursor = m_tsCursor[m_frameIndex];
    if (cursor >= kTsSlotsPerFrame - 1u) return;
    const uint32_t base = m_frameIndex * kTsSlotsPerFrame;
    m_commandList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + cursor);
    m_tsSpanBucket[m_frameIndex][cursor] = static_cast<uint8_t>(nextBucket);
    m_tsCursor[m_frameIndex] = cursor + 1u;
    m_tsActiveBucket[m_frameIndex] = nextBucket;
}

CacheHealthSnapshot D3D12Backend::CaptureCacheHealth() const {
    CacheHealthSnapshot s{};
    const uint64_t hits = s_texSetHits.load(std::memory_order_relaxed);
    const uint64_t misses = s_texSetMisses.load(std::memory_order_relaxed);
    const uint64_t total = hits + misses;
    s.texBindHitPct = total ? (100.0 * static_cast<double>(hits) / static_cast<double>(total)) : 100.0;
    const TextureCacheStats tcs = m_textureCache.Stats();
    s.texCacheEntries = tcs.entries;
    s.texCacheResMb = tcs.residentBytes >> 20;
    s.texCacheEvicts = tcs.evictions;
    s.srvEpochWraps = m_epochs.srvEpochWraps;
    const renderer::PipelineCacheStats pcs = m_pipelineCache.Stats();
    s.dxilCacheHits = pcs.hits;
    s.psoCompiles = pcs.queued;
    s.resolvedCount = m_resolved.size();
    return s;
}

void D3D12Backend::ReadbackGpuFrameTimestamp(uint32_t frameIdx) {
    if (!m_tsEnabled || frameIdx >= kBufferCount || !m_tsFrameRecorded[frameIdx] || !m_tsReadbackMap || m_tsFrequency == 0) {
        return;
    }
    m_tsFrameRecorded[frameIdx] = false;
    const uint32_t spanCount = m_tsSpanCount[frameIdx];
    if (spanCount == 0 || spanCount >= kTsSlotsPerFrame) return;
    const uint32_t base = frameIdx * kTsSlotsPerFrame;
    const uint64_t t0 = m_tsReadbackMap[base];
    const uint64_t t1 = m_tsReadbackMap[base + spanCount];
    if (t1 <= t0) return;

    const double invFreqMs = 1000.0 / static_cast<double>(m_tsFrequency);
    uint64_t bucketTicks[kTsBucketCount]{};
    uint64_t totalValidTicks = 0;
    for (uint32_t i = 0; i < spanCount; ++i) {
        const uint64_t a = m_tsReadbackMap[base + i];
        const uint64_t b = m_tsReadbackMap[base + i + 1u];
        const uint8_t bkt = m_tsSpanBucket[frameIdx][i];
        if (b > a && bkt < kTsBucketCount) {
            const uint64_t dt = (b - a);
            bucketTicks[bkt] += dt;
            totalValidTicks += dt;
        }
    }
    const double ms = static_cast<double>(totalValidTicks) * invFreqMs;
    for (uint32_t b = 0; b < kTsBucketCount; ++b) {
        const double pms = static_cast<double>(bucketTicks[b]) * invFreqMs;
        m_avgPassMs[b] = (m_totalGpuSamples == 0) ? pms : (m_avgPassMs[b] * 0.9 + pms * 0.1);
    }
    m_lastGpuFrameMs = ms;
    m_avgGpuFrameMs = (m_totalGpuSamples == 0) ? ms : (m_avgGpuFrameMs * 0.9 + ms * 0.1);
    if (m_winGpuSamples == 0) {
        m_winMinGpuMs = ms;
        m_winMaxGpuMs = ms;
    } else {
        if (ms < m_winMinGpuMs) m_winMinGpuMs = ms;
        if (ms > m_winMaxGpuMs) m_winMaxGpuMs = ms;
    }
    ++m_winGpuSamples;
    ++m_totalGpuSamples;
    if (m_totalGpuSamples == 1 || (m_totalGpuSamples % 120) == 0) {
        MCLA_LOG_INFO("P2-GPU-TIME sample={} gpuMs={:.2f} avgMs={:.2f} minMs={:.2f} maxMs={:.2f} "
                      "passAvg[shadow={:.2f} main3d={:.2f} postfx={:.2f} resolve={:.2f} scanout={:.2f}] "
                      "(off: MCLA_NO_GPU_TIMESTAMPS=1)",
                      m_totalGpuSamples, m_lastGpuFrameMs, m_avgGpuFrameMs, m_winMinGpuMs, m_winMaxGpuMs,
                      m_avgPassMs[0], m_avgPassMs[1], m_avgPassMs[2], m_avgPassMs[3], m_avgPassMs[4]);
        const CacheHealthSnapshot ch = CaptureCacheHealth();
        MCLA_LOG_INFO("CACHE-HEALTH texBind={:.2f}% tex[entries={} resMB={} evict={}] "
                      "srvWraps={} psoHits={} psoCompiles={} resolved={} "
                      "srvTable[hit={} rebuild={} phit={} pbuild={} pfull={} genStale={}]",
                      ch.texBindHitPct, ch.texCacheEntries, ch.texCacheResMb, ch.texCacheEvicts,
                      ch.srvEpochWraps, ch.dxilCacheHits, ch.psoCompiles, ch.resolvedCount,
                      m_srvTableCacheHits.load(std::memory_order_relaxed),
                      m_srvTableRebuilds.load(std::memory_order_relaxed),
                      m_srvPersistHits.load(std::memory_order_relaxed),
                      m_srvPersistBuilds.load(std::memory_order_relaxed),
                      m_srvPersistFull.load(std::memory_order_relaxed),
                      m_srvGenStale.load(std::memory_order_relaxed));
        m_winGpuSamples = 0;
    }
}

void D3D12Backend::ReleaseGpuTimestampResources() {
    if (m_tsReadbackBuf && m_tsReadbackMap) {
        D3D12_RANGE wr = { 0, 0 };
        m_tsReadbackBuf->Unmap(0, &wr);
        m_tsReadbackMap = nullptr;
    }
    m_tsReadbackBuf.Reset();
    m_tsQueryHeap.Reset();
    m_tsEnabled = false;
    m_tsInitAttempted = false;
    m_tsFrameStartRecorded.fill(false);
    m_tsFrameRecorded.fill(false);
    m_tsCursor.fill(0);
    m_tsSpanCount.fill(0);
    m_avgPassMs.fill(0.0);
}

bool D3D12Backend::BeginFrameForDraw() {
   std::lock_guard<std::recursive_mutex> lock(m_mutex);
   if (m_batchDrawFrames && m_inFrame) {
       static std::atomic<uint64_t> s_batchReuseLog{0};
       const uint64_t n = ++m_batchDrawFrameReuses;
       if (ShouldLogRefusal(++s_batchReuseLog)) {
           MCLA_LOG_DEBUG(
               "D3D12-DRAW-BATCH-REUSE #{} frameIndex={} presented={} drawn={} "
               "-- continued the open batch command list; the guest swap "
               "closes and presents it",
               n, m_frameIndex, m_presentedFrames, m_drawOwnedFrames);
       }
       return true;
   }
   return BeginFrame();
}

bool D3D12Backend::BeginFrame() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);

    if (!m_initialized) {
        RecordBeginFrameRefusal(BeginFrameGate::kNotInitialized, 0u, 0u);
        return false;
    }
    if (m_inFrame) {
        RecordBeginFrameRefusal(BeginFrameGate::kAlreadyInFrame, m_frameIndex,
                                static_cast<uint32_t>(m_presentedFrames));
        return false;
    }

    if (!WaitForCurrentFrameGpuUnlocked()) {

        RecordBeginFrameRefusal(BeginFrameGate::kFenceGate, m_frameIndex, 0u);
        return false;
    }
    if (NullSrvTraceOn()) {
        std::string sites;
        uint32_t total = 0;
        for (uint32_t i = 0; i < 2048u; ++i) {
            const uint32_t c = g_nullSrvSite[i].exchange(0, std::memory_order_relaxed);
            if (c) { total += c; sites += fmt::format(" L{}:{}", i, c); }
        }
        if (m_presentedFrames >= 2000u && m_presentedFrames < 3200u)
            MCLA_LOG_ERROR("NULL-SRV-FRAME presented={} total={}{}", m_presentedFrames, total, sites);
    }
    m_flushMainAllocCursor[m_frameIndex] = 0;
    for (uint32_t r = 0; r < kMaxMtRecorders; ++r) {
        m_flushMtAllocCursor[m_frameIndex][r] = 0;
    }
    if (m_tsEnabled) ReadbackGpuFrameTimestamp(m_frameIndex);

    const uint64_t allocatorTargetFence = m_fenceValues[m_frameIndex];
    const uint64_t allocatorCompletedBefore = m_fence ? m_fence->GetCompletedValue() : 0;
    const bool allocatorFenceKnown = m_fence != nullptr;
    const HRESULT allocatorFirstHr = m_commandAllocators[m_frameIndex]->Reset();
    HRESULT hr = allocatorFirstHr;
    bool allocatorRetried = false;
    if (FAILED(hr)) {
        if (m_commandList && m_mainListOpen) {
            (void)m_commandList->Close();
            if (ReflCensusEnabled() || F9GarageT13Enabled()) ReflCensusInvalidateActive(kReflCensusInvalidBeginFrame);
            m_mainListOpen = false;
            InvalidateUnsubmittedResolvedTextures();
            hr = m_commandAllocators[m_frameIndex]->Reset();
            allocatorRetried = true;
        }
    }
    if (p0_audit::Global().Enabled(p0_audit::kMaskAllocator)) {
        p0_audit::P0AllocatorSnapshot snapshot;
        snapshot.kind = "main";
        snapshot.firstHresult = static_cast<int32_t>(allocatorFirstHr);
        snapshot.finalHresult = static_cast<int32_t>(hr);
        snapshot.retried = allocatorRetried;
        snapshot.fenceKnown = allocatorFenceKnown;
        snapshot.targetFence = allocatorTargetFence;
        snapshot.completedBefore = allocatorCompletedBefore;
        snapshot.recordingAtFinal = m_commandList && m_mainListOpen;
        snapshot.frameIndex = m_frameIndex;
        p0_audit::Global().Emit(p0_audit::kMaskAllocator, "ALLOCATOR", p0_audit::ClassifyAllocator(snapshot), {
            {"kind", "main"}, {"frameIndex", std::to_string(m_frameIndex)},
            {"firstHresult", p0_audit::Hex(static_cast<uint32_t>(allocatorFirstHr), 8)},
            {"finalHresult", p0_audit::Hex(static_cast<uint32_t>(hr), 8)},
            {"retried", std::to_string(allocatorRetried ? 1 : 0)}, {"targetFence", std::to_string(allocatorTargetFence)},
            {"completedBefore", std::to_string(allocatorCompletedBefore)},
            {"recordingAtFinal", std::to_string(snapshot.recordingAtFinal ? 1 : 0)},
        });
    }
    if (FAILED(hr)) {
        RecordBeginFrameRefusal(BeginFrameGate::kAllocatorReset, m_frameIndex,
                                static_cast<uint32_t>(hr));
        return false;
    }

    m_mainDescriptorHeapsSet = false;
    m_mainBoundSamplerHeap = nullptr;
    hr = m_commandList->Reset(m_commandAllocators[m_frameIndex].Get(), nullptr);
    if (FAILED(hr)) {
        static const bool s_noCmdlistRecover = MclaEnvFlagOn("MCLA_NO_CMDLIST_RECOVER");
        bool recovered = false;
        if (!s_noCmdlistRecover && m_device) {
            const HRESULT reason = m_device->GetDeviceRemovedReason();
            if (reason == S_OK) {
                const HRESULT origHr = hr;
                m_commandList.Reset();
                HRESULT recHr = m_device->CreateCommandList(
                    0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                    m_commandAllocators[m_frameIndex].Get(), nullptr,
                    IID_PPV_ARGS(&m_commandList));
                if (SUCCEEDED(recHr) && m_commandList) {
                    recovered = true;
                    m_mainListOpen = true;
                }
                static std::atomic<uint32_t> s_recoverCount{0};
                const uint32_t rn = s_recoverCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (rn <= 16 || (rn % 500) == 0) {
                    MCLA_LOG_WARN("D3D12-CMDLIST-RECOVER #{} frameIndex={} origHr=0x{:08X} recoverHr=0x{:08X} recovered={}",
                                  rn, m_frameIndex, static_cast<uint32_t>(origHr),
                                  static_cast<uint32_t>(recHr), recovered ? 1 : 0);
                }
            }
        }
        if (!recovered) {
            m_mainListOpen = false;
            RecordBeginFrameRefusal(BeginFrameGate::kCommandListReset, m_frameIndex,
                                    static_cast<uint32_t>(hr));
            return false;
        }
    }
    m_mainListOpen = true;
    ++m_mainSegmentEpoch;
    m_activePassTargets = GuestPassTargets{};

    if (!m_tsInitAttempted) EnsureGpuTimestampResources();
    if (m_tsEnabled && m_tsQueryHeap && m_commandList) {
        const uint32_t base = m_frameIndex * kTsSlotsPerFrame;
        m_commandList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base);
        m_tsSpanBucket[m_frameIndex][0] = static_cast<uint8_t>(TsPassBucket::PostFx);
        m_tsCursor[m_frameIndex] = 1u;
        m_tsActiveBucket[m_frameIndex] = TsPassBucket::PostFx;
        m_tsFrameStartRecorded[m_frameIndex] = true;
    }

    AdvanceSrvTableEpoch();

    {
        static const bool s_diag = std::getenv("MCLA_PRESENT_DIAG") != nullptr;
        m_diagEnabled = s_diag;
        if (m_diagEnabled) {
            m_diagWorldDraws = 0;
            m_diagLightDraws = 0;
            m_diagDrawn = 0;
            m_diagDroppedStart = g_dcDropped.load(std::memory_order_relaxed);
        }
    }

    if (m_mtRecorderCount > 1) {
        const uint32_t frameSlot = m_frameIndex;
        const uint32_t globalRingCap = SrvRingTablesPerFrame();
        const size_t regionBase = static_cast<size_t>(frameSlot) * m_uploadRegionSize;
        const D3D12_GPU_DESCRIPTOR_HANDLE neutralSamplerGpu =
            m_samplerHeap ? m_samplerHeap->GetGPUDescriptorHandleForHeapStart()
                          : D3D12_GPU_DESCRIPTOR_HANDLE{};
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            if (m_mtCommandLists[r] && m_mtRecorderState[r].listOpen) {
                (void)m_mtCommandLists[r]->Close();
                m_mtRecorderState[r].listOpen = false;
            }
            if (m_mtAllocators[frameSlot][r]) {
                const uint64_t targetFence = m_fenceValues[frameSlot];
                const uint64_t completedBefore = m_fence ? m_fence->GetCompletedValue() : 0;
                const HRESULT allocatorHr = m_mtAllocators[frameSlot][r]->Reset();
                if (p0_audit::Global().Enabled(p0_audit::kMaskAllocator)) {
                    p0_audit::P0AllocatorSnapshot snapshot;
                    snapshot.kind = "mt";
                    snapshot.recorder = r;
                    snapshot.firstHresult = snapshot.finalHresult = static_cast<int32_t>(allocatorHr);
                    snapshot.fenceKnown = m_fence != nullptr;
                    snapshot.targetFence = targetFence;
                    snapshot.completedBefore = completedBefore;
                    snapshot.recordingAtFinal = m_mtCommandLists[r] && m_mtRecorderState[r].listOpen;
                    snapshot.frameIndex = frameSlot;
                    p0_audit::Global().Emit(p0_audit::kMaskAllocator, "ALLOCATOR", p0_audit::ClassifyAllocator(snapshot), {
                        {"kind", "mt"}, {"recorder", std::to_string(r)}, {"frameIndex", std::to_string(frameSlot)},
                        {"firstHresult", p0_audit::Hex(static_cast<uint32_t>(allocatorHr), 8)},
                        {"finalHresult", p0_audit::Hex(static_cast<uint32_t>(allocatorHr), 8)},
                        {"retried", std::to_string(0)}, {"targetFence", std::to_string(targetFence)},
                        {"completedBefore", std::to_string(completedBefore)},
                        {"recordingAtFinal", std::to_string(snapshot.recordingAtFinal ? 1 : 0)},
                    });
                }
            }
            bool listOpened = false;
            if (m_mtCommandLists[r] && m_mtAllocators[frameSlot][r]) {
                const HRESULT mhr = m_mtCommandLists[r]->Reset(m_mtAllocators[frameSlot][r].Get(), nullptr);
                listOpened = SUCCEEDED(mhr);
                if (FAILED(mhr)) {
                    MCLA_LOG_ERROR("D3D12Backend: MT command list Reset failed at BeginFrame rec={} hr=0x{:08X}",
                                   r, static_cast<uint32_t>(mhr));
                }
            }
            m_mtUploadOffset[r] = 0;
            m_mtSrvRingOffset[r] = 0;
            const uint32_t tableBaseSlot = kSrvHeapBaseCount +
                (frameSlot * globalRingCap + m_mtSrvRingBase[r]) * kShaderTextureSlotCount;
            D3D12_GPU_DESCRIPTOR_HANDLE h = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<size_t>(tableBaseSlot) * m_srvDescriptorSize;
            m_mtSrvTableGpu[r] = h;
            DrawRecorder& st = m_mtRecorderState[r];
            st = DrawRecorder{};
            st.index = r;
            st.list = m_mtCommandLists[r].Get();
            st.listOpen = listOpened;
            st.uploadRegionBase = regionBase + m_mainUploadRegionSize + static_cast<size_t>(r) * m_mtUploadSubRegionSize;
            st.uploadSubRegionSize = m_mtUploadSubRegionSize;
            st.srvRingBase = m_mtSrvRingBase[r];
            st.srvRingTables = m_mtSrvRingTablesPerRecorder;
            st.srvTableGpu = h;
            st.samplerTableGpu = neutralSamplerGpu;
        }
    }

    m_boundTargetsValid = false;
    InvalidateDrawCaches();

    RefreshNoLastColour();
    if (PixProbeEnabled() || PixProbeCompareEnabled()) {
        s_pixprobe3d = {};
        s_pixprobe3dRingCount = 0;
        s_pixprobeFrame3dCount = 0;
        s_pixprobe3dRbCapturedThisFrame = false;
        s_pixprobeCompareMask = 0;
        s_pixprobeCompareDest = 0;
        for (bool& p : m_pixprobe3dRbPending) p = false;
    }
    if (g_f9State.load(std::memory_order_relaxed) == 1) F9ArmFrame();
    m_inFrame = true;
    p0_audit::Global().NoteFrameBegun(m_beginFrameBegins);
    m_batchDrawFrameHasDraw = false;
    m_uploadOffset = 0; ++m_uploadEpoch;
    s_frameSrvRingCursor.store(0, std::memory_order_relaxed);
    m_srvRingOffset = 0;
    m_srvRingPassesFrame = 0;
    m_srvRingClampPassesFrame = 0;
    m_srvRingFrameHadClamp = false;
    m_currentSrvTableGpu = m_srvHeap ? m_srvHeap->GetGPUDescriptorHandleForHeapStart()
                                     : D3D12_GPU_DESCRIPTOR_HANDLE{};

    m_guestRtStateAtFrameStart = m_guestRtState;
    SyncActiveRtState();
    for (auto& kv : m_rtCache) kv.second.stateAtFrameStart = kv.second.state;
    for (auto& kv : m_resolved) kv.second.stateAtFrameStart = kv.second.state;
    for (auto& kv : m_resMips) {
        kv.second.tex.stateAtFrameStart = kv.second.tex.state;
        kv.second.writeOrderAtListStart = kv.second.tex.lastWriteOrder;
    }
    for (auto& kv : m_resolvedAlt) {
        for (ResolvedTex& r : kv.second) r.stateAtFrameStart = r.state;
    }
    m_beginFrameBegins = m_epochs.BeginFrame();
    if (g_p0BlackProbe) ++m_bfBegins;
    BumpRtPassEpoch();
    return true;
}

bool D3D12Backend::EnsureFbTexture(uint32_t width, uint32_t height) {
    if (m_fbTexture && m_fbUpload && m_fbTexW == width && m_fbTexH == height) {
        return true;
    }

    RetireTarget(std::move(m_fbTexture));
    RetireTarget(std::move(m_fbUpload));
    m_fbFootprint = {};
    m_fbTexW = 0;
    m_fbTexH = 0;
    m_fbTexState = D3D12_RESOURCE_STATE_COPY_DEST;

    D3D12_HEAP_PROPERTIES defProps = {};
    defProps.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC texDesc = {};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.SampleDesc.Count = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    HRESULT hr = m_device->CreateCommittedResource(
        &defProps, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&m_fbTexture));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureFbTexture CreateCommittedResource failed hr=0x{:08X}",
                       static_cast<uint32_t>(hr));
        return false;
    }

    UINT64 totalBytes = 0;
    m_device->GetCopyableFootprints(&texDesc, 0, 1, 0, &m_fbFootprint, nullptr, nullptr, &totalBytes);

    D3D12_HEAP_PROPERTIES upProps = {};
    upProps.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufDesc = {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = totalBytes;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = m_device->CreateCommittedResource(&upProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                           D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr, IID_PPV_ARGS(&m_fbUpload));
    if (FAILED(hr)) {
        MCLA_LOG_ERROR("D3D12Backend: EnsureFbTexture staging failed hr=0x{:08X}",
                       static_cast<uint32_t>(hr));
        m_fbTexture.Reset();
        m_fbFootprint = {};
        return false;
    }

    m_fbTexW = width;
    m_fbTexH = height;
    m_fbTexState = D3D12_RESOURCE_STATE_COPY_DEST;
    MCLA_LOG_INFO("D3D12Backend: blit framebuffer texture ready ({}x{}, R8G8B8A8, {} bytes)",
                  width, height, totalBytes);
    return true;
}

const char* D3D12Backend::FrameOwnerName(FrameOwner owner) {
    switch (owner) {
        case FrameOwner::Draw:  return "draw";
        case FrameOwner::Blit:  return "blit";
        case FrameOwner::Clear: return "clear";
        case FrameOwner::None:  break;
    }
    return "none";
}

void D3D12Backend::ResetBufferLedger(const char* why) {
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        m_ledger[i] = BufferLedger();
    }
    MCLA_LOG_INFO("BUFFER-LEDGER RESET via={} buffers={} -- every 'ever written' "
                  "answer is now 0, because this handed back NEW back-buffer "
                  "resources whose contents are not the old contents. A chain that "
                  "rotates through buffers nothing has written presents "
                  "uninitialised resource memory, which is what this ledger makes "
                  "visible instead of leaving to be guessed at",
                  why, kBufferCount);
}

void D3D12Backend::NoteBufferWrite(const char* how) {
    if (m_frameIndex >= kBufferCount) return;
    BufferLedger& led = m_ledger[m_frameIndex];
    led.everWritten = 1;

    ++led.contentSeq;
    if (std::strcmp(how, "draw") == 0) {
        ++led.draws;
    } else if (std::strcmp(how, "blit") == 0) {
        ++led.blits;
    } else {
        ++led.clears;
    }
}

bool D3D12Backend::RefuseUnwrittenPresent(const char* ownerName) {
    if (m_frameIndex >= kBufferCount) return false;
    const BufferLedger& led = m_ledger[m_frameIndex];
    if (led.everWritten) return false;
    const uint64_t n = ++m_unwrittenPresentRefused;
    if (ShouldLogRefusal(n)) {
        MCLA_LOG_ERROR("FRAME-UNWRITTEN-PRESENT-REFUSED #{} writer={} buffer={} of "
                       "{} buffers presents={} clears={} draws={} blits={} "
                       "censusSamples={} -- REFUSED, and this is the honest answer "
                       "rather than a fix: this buffer has never been written by "
                       "anything, so its contents are undefined and presenting it "
                       "would show uninitialised resource memory. Nothing is "
                       "substituted for it. A black frame would be a measurement "
                       "this backend has not taken, a held copy of the last good "
                       "frame would be a cover-up, and the placeholder constant is "
                       "the synthetic image that was deleted. The window keeps "
                       "whatever it was already showing",
                       n, ownerName, m_frameIndex, kBufferCount, led.presents,
                       led.clears, led.draws, led.blits, m_lateFrameReadbackAttempts);
    }
    return true;
}

bool D3D12Backend::RefuseUnchangedPresent(const char* ownerName) {
    if (m_frameIndex >= kBufferCount) return false;
    const BufferLedger& led = m_ledger[m_frameIndex];
    if (led.contentIsNew()) return false;
    const uint64_t n = ++m_heldBeatsNotShown;
    if (ShouldLogRefusal(n)) {
        MCLA_LOG_WARN("BEAT-HELD-NO-NEW-CONTENT #{} shownTotal={} heldTotal={} "
                      "buffer={} of {} contentSeq={} contentShown={} writes={} "
                      "clears={} draws={} blits={} everWritten={} writer={} -- "
                      "this beat showed nothing new, so no flip was issued and "
                      "m_frameIndex was NOT advanced. contentSeq equals the "
                      "contentSeq this same index already showed, so its bytes "
                      "are identical; flipping it would only rotate the window "
                      "onto a buffer holding a DIFFERENT earlier frame, and that "
                      "alternation is the flash the user reported. The window "
                      "keeps the last frame a real writer produced. Nothing is "
                      "synthesised, nothing is clamped, no rotation is "
                      "re-enabled, and shownTotal is meant to be standing still",
                      n, m_presentedFrames, n, m_frameIndex, kBufferCount,
                      led.contentSeq, led.contentShown, led.writes(), led.clears,
                      led.draws, led.blits, led.everWritten, ownerName);
    }
    return true;
}

bool D3D12Backend::MayWriteBackBuffer(FrameOwner owner) {

    if (owner == FrameOwner::Blit) {

        if (m_drawPathTookBackBuffer) {
            m_drawPathTookBackBuffer = false;
            MCLA_LOG_INFO("FRAME-OWNER latch released for guest PRESENT "
                          "(draw had claimed the buffer; blit may write now)");
        }
    }

    if (owner == FrameOwner::Clear) {

        static int s_protectDrawBuffer = -1;
        if (s_protectDrawBuffer < 0) {
            const char* e = std::getenv("MCLA_PROTECT_DRAW_BUFFER");
            s_protectDrawBuffer = (e && e[0] == '0') ? 0 : 1;
        }
        if (s_protectDrawBuffer == 0 && m_drawPathTookBackBuffer) {
            m_drawPathTookBackBuffer = false;
            MCLA_LOG_INFO("FRAME-OWNER latch released for guest CLEAR "
                          "(draw had claimed the buffer; clear may write now)");
        }
    }
    const bool allowed = (owner == FrameOwner::Draw) || !m_drawPathTookBackBuffer;
    if (allowed) {
        if (m_frameWriter != FrameOwner::None && m_frameWriter != owner) {
            const uint64_t n = ++m_ownerConflicts;
            if (ShouldLogRefusal(n)) {
                MCLA_LOG_ERROR("FRAME-OWNER CONFLICT #{}: {} wrote the back buffer "
                               "after {} in the same present window",
                               n, FrameOwnerName(owner), FrameOwnerName(m_frameWriter));
            }
        }
        m_frameWriter = owner;
        return true;
    }

    uint64_t& counter = (owner == FrameOwner::Blit) ? m_blitRefused : m_clearRefused;
    const uint64_t n = ++counter;
    if (ShouldLogRefusal(n)) {
        MCLA_LOG_WARN("FRAME-OWNER REFUSED #{}: writer={} may not touch the back "
                      "buffer; owner=draw presented={} drawn={} blitRefused={} "
                      "clearRefused={} conflicts={}",
                      n, FrameOwnerName(owner), m_presentedFrames, m_drawOwnedFrames,
                      m_blitRefused, m_clearRefused, m_ownerConflicts);
    }
    return false;
}

void D3D12Backend::SetBatchDrawFrames(bool on) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    m_batchDrawFrames = on;
    MCLA_LOG_WARN("D3D12-DRAW-BATCH mode={} | on means the guest's draw burst "
                  "accumulates in ONE command list and the guest's own swap "
                  "(render_thread.cpp PRESENT, !IsHeartbeatPresent) closes and "
                  "presents it once. off reproduces one-present-per-draw.",
                  on ? 1 : 0);
}

bool D3D12Backend::FlushDrawFrame() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || !m_inFrame) return false;

    static uint64_t s_lastReadbackPresent = 0;
    const bool readbackDue =
        m_drawReadbackAttempts == 0 ||
        (m_presentedFrames >= s_lastReadbackPresent + BmpEvery());
    const bool rbRecorded =
        m_batchDrawFrameHasDraw && readbackDue && RecordDrawReadback();
    if (rbRecorded) {
        s_lastReadbackPresent = m_presentedFrames;
    }
    m_batchDrawFrameHasDraw = false;
    const bool presented = PresentOwnedFrame(FrameOwner::Draw);
    ReportResolveReadback();
    if (rbRecorded) {

        ReportDrawReadback();
    }
    return presented;
}

void D3D12Backend::QueuePresentBmpCapture() {
    static const bool s_bmp = MclaEnvFlagOn("MCLA_BMP_DUMP");
    if (!s_bmp || RenderScale() <= 1) return;
    if (!m_commandList || !m_device) return;
    if (m_frameIndex >= kBufferCount || !m_renderTargets[m_frameIndex]) return;
    if (m_bmpCapturePending) return;
    if (!IsBmpDumpDue(m_presentedFrames, false)) return;
    s_lastBmpFrame = m_presentedFrames;
    s_lastBmpTime = std::chrono::steady_clock::now();
    ID3D12Resource* src = m_renderTargets[m_frameIndex].Get();
    D3D12_RESOURCE_DESC sd = src->GetDesc();
    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    m_device->GetCopyableFootprints(&sd, 0, 1, 0, &fp, &rows, &rowSize, &total);
    if (total == 0) return;
    if (!m_bmpCaptureRb || m_bmpCaptureSize < total) {
        m_bmpCaptureRb.Reset();
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&m_bmpCaptureRb))))
            return;
        m_bmpCaptureSize = total;
    }
    const D3D12_RESOURCE_STATES st = m_batchDrawFrames ? D3D12_RESOURCE_STATE_PRESENT
                                                      : D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = src;
    b.Transition.StateBefore = st;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = m_bmpCaptureRb.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION copySrc = {};
    copySrc.pResource = src;
    copySrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    copySrc.SubresourceIndex = 0;
    m_commandList->CopyTextureRegion(&dst, 0, 0, 0, &copySrc, nullptr);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = st;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &b);
    m_bmpCaptureFp = fp;
    m_bmpCaptureSeq = s_bmpSavedFs++;
    m_bmpCaptureFence = m_currentFenceValue + 1;
    m_bmpCapturePending = true;
    if (std::FILE* sf = std::fopen("bmp_sidecar.csv", "a")) {
        const auto nowT = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(sf, "bmp=%u,present=%llu,ms=%llu\n", m_bmpCaptureSeq,
                     (unsigned long long)(m_presentedFrames + 1), (unsigned long long)nowT);
        std::fclose(sf);
    }
}

void D3D12Backend::CompletePresentBmpCapture() {
    if (!m_bmpCapturePending || !m_bmpCaptureRb || !m_fence) return;
    if (m_fence->GetCompletedValue() < m_bmpCaptureFence) return;
    D3D12_RANGE range = { 0, static_cast<SIZE_T>(m_bmpCaptureSize) };
    void* base = nullptr;
    if (FAILED(m_bmpCaptureRb->Map(0, &range, &base)) || !base) {
        m_bmpCapturePending = false;
        return;
    }
    const uint32_t w = m_bmpCaptureFp.Footprint.Width;
    const uint32_t h = m_bmpCaptureFp.Footprint.Height;
    const uint32_t pitch = m_bmpCaptureFp.Footprint.RowPitch;
    uint64_t nonBlack = 0, totalPx = 0, lumaSum = 0;
    for (uint32_t row = 0; row < h; row += 4) {
        const uint8_t* r = static_cast<const uint8_t*>(base) + static_cast<size_t>(row) * pitch;
        for (uint32_t col = 0; col < w; col += 4) {
            const uint8_t* p = r + static_cast<size_t>(col) * 4u;
            if (p[0] | p[1] | p[2]) ++nonBlack;
            lumaSum += static_cast<uint64_t>(p[0]) + p[1] + p[2];
            ++totalPx;
        }
    }
    {
        auto armF9Once = [&]() {
            static uint64_t s_lastArm = 0;
            if (m_presentedFrames < s_lastArm + 60ull) return;
            s_lastArm = m_presentedFrames;
            F9RequestCapture(0.5f, 0.5f);
        };
        static uint64_t s_prevLuma = 0;
        const uint64_t lumaNow = totalPx ? lumaSum / totalPx : 0;
        if (m_presentedFrames >= 2500u && s_prevLuma >= 24u && lumaNow * 3ull < s_prevLuma) {
            static std::atomic<uint32_t> s_dimFrames{0};
            const uint32_t dn = s_dimFrames.fetch_add(1) + 1;
            if (dn <= 8u)
                MCLA_LOG_WARN("P0-DIM-FRAME #{} presented={} luma={} prev={} ratio={:.3f} -- arming F9",
                              dn, m_presentedFrames, lumaNow, s_prevLuma,
                              static_cast<double>(lumaNow) / static_cast<double>(s_prevLuma));
            if (dn <= 8u) armF9Once();
        }
        s_prevLuma = lumaNow;
        if (m_presentedFrames >= 2500u && totalPx != 0 && nonBlack * 100ull < totalPx * 25ull) {
            static std::atomic<uint32_t> s_bmpBlack{0};
            const uint32_t bn = s_bmpBlack.fetch_add(1) + 1;
            if (bn <= 8u)
                MCLA_LOG_WARN("P0-BMP-BLACK #{} presented={} nonBlack={}/{} -- arming F9",
                              bn, m_presentedFrames, nonBlack, totalPx);
            armF9Once();
        }
    }
    char name[64];
    std::snprintf(name, sizeof(name), "d3d12_frame_%04u.bmp", m_bmpCaptureSeq);
    if (FILE* f = std::fopen(name, "wb")) {
#pragma pack(push, 1)
        struct {
            uint16_t bfType = 0x4D42;
            uint32_t bfSize = 0;
            uint16_t bfReserved1 = 0;
            uint16_t bfReserved2 = 0;
            uint32_t bfOffBits = 54;
            uint32_t biSize = 40;
            int32_t biWidth = 0;
            int32_t biHeight = 0;
            uint16_t biPlanes = 1;
            uint16_t biBitCount = 32;
            uint32_t biCompression = 0;
            uint32_t biSizeImage = 0;
            int32_t biXPelsPerMeter = 0;
            int32_t biYPelsPerMeter = 0;
            uint32_t biClrUsed = 0;
            uint32_t biClrImportant = 0;
        } hdr;
#pragma pack(pop)
        hdr.biWidth = static_cast<int32_t>(w);
        hdr.biHeight = -static_cast<int32_t>(h);
        hdr.bfSize = 54 + w * h * 4;
        std::fwrite(&hdr, 1, sizeof(hdr), f);
        std::vector<uint8_t> rowBuf(w * 4);
        for (uint32_t row = 0; row < h; ++row) {
            const uint8_t* srcRow = static_cast<const uint8_t*>(base) + static_cast<size_t>(row) * pitch;
            for (uint32_t col = 0; col < w; ++col) {
                rowBuf[col * 4 + 0] = srcRow[col * 4 + 2];
                rowBuf[col * 4 + 1] = srcRow[col * 4 + 1];
                rowBuf[col * 4 + 2] = srcRow[col * 4 + 0];
                rowBuf[col * 4 + 3] = srcRow[col * 4 + 3];
            }
            std::fwrite(rowBuf.data(), 1, static_cast<size_t>(w) * 4u, f);
        }
        std::fclose(f);
    }
    D3D12_RANGE none = { 0, 0 };
    m_bmpCaptureRb->Unmap(0, &none);
    m_bmpCapturePending = false;
}

bool D3D12Backend::PresentOwnedFrame(FrameOwner owner) {    if (m_isMinimized) {
        AbandonFrame("minimized");
        return false;
    }

    bool f9Resolved = false;
    if (owner == FrameOwner::Draw && m_drawsIntoGuestRt && !m_hadBackBufferDraw) {

        static const int s_pba = [] { const char* e = std::getenv("MCLA_TEMP_PRESENT_BY_ACTIVITY"); return e ? std::atoi(e) : 0; }();
        if (s_pba) {
            GuestRtEntry* best = nullptr; uint64_t bestKey = 0, bestD = 0;
            for (auto& kv : m_rtCache) {
                const uint64_t d = kv.second.draws - kv.second.drawsAtPresent;
                if (kv.second.res && d > bestD) { bestD = d; best = &kv.second; bestKey = kv.first; }
            }
            const uint64_t pd = m_presentRt ? m_presentRt->draws - m_presentRt->drawsAtPresent : 0;
            static uint32_t s_n = 0; const uint32_t n = ++s_n;
            if (n <= 40 || (n % 100) == 0)
                MCLA_LOG_ERROR("TEMP-PRESENT-ACT #{} presentRt={}x{} base={} ms={} fmt={} d={} | busiest base={} pitch={} ms={} fmt={} {}x{} d={}",
                               n, m_presentRt ? m_presentRt->w : 0, m_presentRt ? m_presentRt->h : 0, m_presentRt ? m_presentRt->base : 0,
                               m_presentRt ? m_presentRt->msaa : 0, m_presentRt ? static_cast<uint32_t>(m_presentRt->fmt) : 0, pd,
                               uint32_t((bestKey >> 32) & 0x7FF), uint32_t((bestKey >> 16) & 0x3FFF), uint32_t((bestKey >> 8) & 3),
                               best ? static_cast<uint32_t>(best->fmt) : 0, best ? best->w : 0, best ? best->h : 0, bestD);
            if (s_pba == 1 && best && pd < 8 && bestD >= 64) m_presentRt = best;
            for (auto& kv : m_rtCache) kv.second.drawsAtPresent = kv.second.draws;
        }
        if (m_presentRt && m_presentRt->res) {

            ActivateGuestRt(*m_presentRt);
            if (m_guestRtState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                D3D12_RESOURCE_BARRIER pb = {};
                pb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                pb.Transition.pResource = m_guestRt.Get();
                pb.Transition.StateBefore = m_guestRtState;
                pb.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                pb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &pb);
                m_guestRtState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            m_guestRtDrawn = true;
        }
        if (g_p0BlackProbe) {
            const uint64_t rectDirty = g_p0BlackRectDirty.load(std::memory_order_relaxed);
            const uint64_t snapSkip = g_p0BlackSnapSkip.load(std::memory_order_relaxed);
            const uint64_t snapChg = g_p0BlackSnapChg.load(std::memory_order_relaxed);
            const uint64_t folded = g_p0BlackFolded.load(std::memory_order_relaxed);
            const uint64_t s1Skip = g_p0BlackStage1Skip.load(std::memory_order_relaxed);
            const uint64_t geoDrop = g_p0BlackGeoDrop.load(std::memory_order_relaxed);
            const uint64_t dRectDirty = rectDirty - m_bfSeenRectDirty;
            const uint64_t dSnapSkip = snapSkip - m_bfSeenSnapSkip;
            const uint64_t dSnapChg = snapChg - m_bfSeenSnapChg;
            const uint64_t dFolded = folded - m_bfSeenFolded;
            const uint64_t dS1Skip = s1Skip - m_bfSeenStage1Skip;
            const uint64_t dGeoDrop = geoDrop - m_bfSeenGeoDrop;
            const bool compBad = m_bfQuadBase == 0x2D0u && (m_bfQuadDegen == 1u || m_bfQuadDegen == 2u);
            const bool suspect =
                m_bfBegins > 1 || m_bfRefusedQuad != 0 || m_bfWipeAfterDraw != 0 || compBad ||
                (m_bfGuestRtDraws != 0 && m_bfQuadDraws == 0);
            if (suspect || g_p0BlackProbeAll) {
                const float* qpos = m_bfQuadPos;
                MCLA_LOG_ERROR(
                    "P0-BF present={} list={} begins={} owner={} draws={} quad={} composite={} compSeq={} "
                    "compTgt={:03X} compGeom={} compPos=({},{}) ({},{}) ({},{}) refused={} refusedQuad={} "
                    "why={:X} wipeAfterDraw={} rectDirty={} rectSeq={} rectWhy={} snapSkip={} snapChg={} "
                    "folded={} s1Skip={} geoDrop={}",
                    m_presentedFrames, m_beginFrameBegins, m_bfBegins, FrameOwnerName(owner),
                    m_bfGuestRtDraws, m_bfQuadDraws, m_bfComposite, m_bfQuadSeq, m_bfQuadBase,
                    m_bfQuadDegen, qpos[0], qpos[1], qpos[2], qpos[3], qpos[4], qpos[5],
                    m_bfRefused, m_bfRefusedQuad, m_bfRefuseWhy, m_bfWipeAfterDraw, dRectDirty,
                    g_p0BlackRectSeq.load(std::memory_order_relaxed),
                    g_p0BlackRectWhy.load(std::memory_order_relaxed), dSnapSkip, dSnapChg,
                    dFolded, dS1Skip, dGeoDrop);
            }
            m_bfSeenRectDirty = rectDirty;
            m_bfSeenSnapSkip = snapSkip;
            m_bfSeenSnapChg = snapChg;
            m_bfSeenFolded = folded;
            m_bfSeenStage1Skip = s1Skip;
            m_bfSeenGeoDrop = geoDrop;
            m_bfBegins = 0;
            m_bfGuestRtDraws = 0;
            m_bfQuadDraws = 0;
            m_bfComposite = 0;
            m_bfRefused = 0;
            m_bfRefusedQuad = 0;
            m_bfRefuseWhy = 0;
            m_bfWipeAfterDraw = 0;
            m_bfQuadBase = 0;
            m_bfQuadDegen = 3;
            m_bfQuadSeq = 0;
            std::fill(std::begin(m_bfQuadPos), std::end(m_bfQuadPos), 0.0f);
        }
        TransitionGpuPass(TsPassBucket::Scanout);
        f9Resolved = ResolveGuestRenderTarget();
    }

    std::vector<ID3D12CommandList*> execLists;
    execLists.reserve(1 + kMaxMtRecorders);
    if (f9Resolved && m_mainListOpen && g_f9State.load(std::memory_order_relaxed) == 2) F9CopyBackBuffer();
    if (m_tsEnabled && m_mainListOpen && m_tsFrameStartRecorded[m_frameIndex] && m_tsQueryHeap && m_tsReadbackBuf) {
        const uint32_t base = m_frameIndex * kTsSlotsPerFrame;
        const uint32_t cursor = std::min<uint32_t>(m_tsCursor[m_frameIndex], kTsSlotsPerFrame - 1u);
        m_commandList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + cursor);
        m_commandList->ResolveQueryData(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                        base, cursor + 1u, m_tsReadbackBuf.Get(),
                                        static_cast<UINT64>(base) * sizeof(uint64_t));
        m_tsSpanCount[m_frameIndex] = cursor;
        m_tsFrameRecorded[m_frameIndex] = true;
        m_tsFrameStartRecorded[m_frameIndex] = false;
    }
    if (m_bmpCapturePending) CompletePresentBmpCapture();
    QueuePresentBmpCapture();
    CloseActiveOcclusionQueriesBeforeClose();
    HRESULT hr = m_mainListOpen ? m_commandList->Close() : E_FAIL;
    m_mainListOpen = false;
    if (FAILED(hr)) {
        ++m_presentCloseFailures;
        if (ReflCensusEnabled() || F9GarageT13Enabled()) ReflCensusInvalidateActive(kReflCensusInvalidPresentClose);
        const uint64_t cn = m_presentCloseFailures;
        if (ShouldLogRefusal(cn)) {
            MCLA_LOG_ERROR("PRESENT-CLOSE-FAILED #{} owner={} hr=0x{:08X} -- the "
                           "command list did NOT execute, no Signal was issued, and "
                           "the frame latch is released; any readback after this "
                           "row maps STALE bytes under a stale fenceTarget",
                           cn, static_cast<int>(owner), static_cast<uint32_t>(hr));
        }
        if (m_mtRecorderCount > 1) {
            for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
                if (m_mtCommandLists[r] && m_mtRecorderState[r].listOpen) {
                    (void)m_mtCommandLists[r]->Close();
                    m_mtRecorderState[r].listOpen = false;
                }
                m_mtRecorderState[r].ResetFrameAccumulators();
                m_mtRecorderState[r].ResetListBindState();
            }
        }
        m_activePassTargets = GuestPassTargets{};
        m_inFrame = false;
        m_frameWriter = FrameOwner::None;
        m_boundTargetsValid = false;
        InvalidateDrawCaches();
        InvalidateUnsubmittedResolvedTextures();
        if (m_drawsThisFrame > m_maxDrawsThisFrame)
            m_maxDrawsThisFrame = m_drawsThisFrame;
        m_drawsThisFrame = 0;
        return false;
    }
    execLists.push_back(m_commandList.Get());
    if (m_mtRecorderCount > 1) {
        for (uint32_t r = 0; r < m_mtRecorderCount; ++r) {
            DrawRecorder& st = m_mtRecorderState[r];
            if (!m_mtCommandLists[r] || !st.listOpen) continue;
            hr = m_mtCommandLists[r]->Close();
            st.listOpen = false;
            if (SUCCEEDED(hr)) {
                if (st.drawIssued) {
                    execLists.push_back(m_mtCommandLists[r].Get());
                }
            } else {
                MCLA_LOG_ERROR("MT-CLOSE-FAILED rec={} hr=0x{:08X}", r, static_cast<uint32_t>(hr));
            }
        }
        FoldMtRecorderStats();
    }
    m_activePassTargets = GuestPassTargets{};

    TEMP_RMCHK("pre-execute");
    const bool traceSubmit = TempPerfStagesEnabled();
    const int64_t executeStart = traceSubmit ? DcNowNs() : 0;
    m_commandQueue->ExecuteCommandLists(static_cast<UINT>(execLists.size()), execLists.data());
    m_submittedResolveGeneration = m_resolveGeneration;
    m_submittedMainSegmentEpoch = m_mainSegmentEpoch;
    const int64_t executeUs = traceSubmit ? (DcNowNs() - executeStart) / 1000 : -1;
    TEMP_RMCHK("post-execute");

    const UINT syncInterval = m_graphicsSettings.vsync ? 1 : 0;
    BOOL exclusiveFs = FALSE;
    if (syncInterval == 0 && m_tearingSupported) (void)m_swapChain->GetFullscreenState(&exclusiveFs, nullptr);
    const int64_t presentStart = traceSubmit ? DcNowNs() : 0;
    hr = m_swapChain->Present(syncInterval, (syncInterval == 0 && m_tearingSupported && !exclusiveFs) ? DXGI_PRESENT_ALLOW_TEARING : 0);
    const int64_t presentUs = traceSubmit ? (DcNowNs() - presentStart) / 1000 : -1;
    m_lastPresentHr = hr;
    if (hr == S_OK && (traceSubmit || PerfFramesOnly())) PerfOnPresent(executeUs, presentUs);

    if (FAILED(hr)) {
        static uint64_t s_presentFailedRows = 0;
        const uint64_t pn = ++s_presentFailedRows;
        if (ShouldLogRefusal(pn)) {
            const HRESULT removed =
                m_device ? m_device->GetDeviceRemovedReason() : E_FAIL;
            MCLA_LOG_ERROR(
                "PRESENT-FAILED #{} hr=0x{:08X} syncInterval={} exclusiveFs={} tearing={} "
                "deviceRemoved=0x{:08X} frameIndex={} presented={} drawn={} "
                "-- a failed Present is not just a dropped frame: if "
                "deviceRemoved is non-zero, every later command-list call is "
                "undefined",
                pn, static_cast<uint32_t>(hr), syncInterval, exclusiveFs ? 1 : 0, m_tearingSupported ? 1 : 0,
                static_cast<uint32_t>(removed), m_frameIndex,
                m_presentedFrames, m_drawOwnedFrames);
        }
    }

    m_currentFenceValue++;

    const HRESULT signalHr = m_commandQueue->Signal(m_fence.Get(), m_currentFenceValue);
    const uint64_t f9Fence = m_currentFenceValue;
    if (SUCCEEDED(signalHr)) {
        s_lastSignalledFenceValue = m_currentFenceValue;
        for (uint32_t table : m_srvPersistPending) {
            m_srvPersist[table].lastUseFence = m_currentFenceValue;
        }
        m_srvPersistPending.clear();
    } else {

        ++m_signalFailures;
        if (ReflCensusEnabled() || F9GarageT13Enabled()) ReflCensusInvalidateActive(kReflCensusInvalidSignal);
        if (ShouldLogRefusal(m_signalFailures)) {
            MCLA_LOG_ERROR("PRESENT-SIGNAL-FAILED #{} value={} hr=0x{:08X} -- "
                           "Signal on m_fence failed; s_lastSignalledFenceValue "
                           "stays at {}, so the next readback waits on an OLDER "
                           "list (its target is stale and the wait will be "
                           "skipped)",
                           m_signalFailures, m_currentFenceValue,
                           static_cast<uint32_t>(signalHr),
                           s_lastSignalledFenceValue);
        }
    }
    m_fenceValues[m_frameIndex] = m_currentFenceValue;
    if (m_diagEnabled) {
        const uint32_t dropped = g_dcDropped.load(std::memory_order_relaxed) - m_diagDroppedStart;
        if (FILE* df = std::fopen("present_diag.csv", "a")) {
            std::fprintf(df, "%llu,%llu,%u,%u,%u,%u\n",
                         static_cast<unsigned long long>(m_presentedFrames),
                         static_cast<unsigned long long>(m_beginFrameBegins),
                         m_diagWorldDraws, m_diagLightDraws, m_diagDrawn, dropped);
            std::fclose(df);
        }
        if ((m_presentedFrames % 30u) == 0u || (m_diagWorldDraws > 0u && m_diagLightDraws == 0u))
            MCLA_LOG_WARN("PRESENT-DIAG presented={} frame={} worldDraws={} lightDraws={} attempts={} dropped={} "
                          "(accepted draw attempts that write RT0 colour into base 0x400 / 0x1A0; not pixels changed)",
                          m_presentedFrames, m_beginFrameBegins, m_diagWorldDraws, m_diagLightDraws,
                          m_diagDrawn, dropped);
        if (m_diagLightDraws == 0u && m_diagWorldDraws >= 100u) ++m_diagZeroStreak;
        else if (m_diagWorldDraws >= 100u) m_diagZeroStreak = 0;
        if (m_presentedFrames >= 2500u && m_diagZeroStreak >= 3u) {
            static uint64_t s_lastMark = 0;
            if (s_lastMark == 0u || m_presentedFrames > s_lastMark + 30u) {
                s_lastMark = m_presentedFrames;
                if (FILE* mf = std::fopen("light_pass_missing.txt", "w")) {
                    std::fprintf(mf, "note=marker-only-no-arming presented=%llu frame=%llu worldDraws=%u lightDraws=0 attempts=%u dropped=%u\n",
                                 static_cast<unsigned long long>(m_presentedFrames),
                                 static_cast<unsigned long long>(m_beginFrameBegins),
                                 m_diagWorldDraws, m_diagDrawn, dropped);
                    std::fclose(mf);
                }
            }
        }
    }
    if (SUCCEEDED(signalHr)) {
        for (auto& r : m_retiredTargets)
            if (r.first == UINT64_MAX) r.first = m_currentFenceValue;
        for (auto& pr : m_retiredPlacedRanges)
            if (pr.fenceValue == UINT64_MAX) pr.fenceValue = m_currentFenceValue;
        for (auto& chunk : m_texUploadChunks) {
            if (chunk.inCurrentFrame) {
                chunk.fenceValue = m_currentFenceValue;
                chunk.inCurrentFrame = false;
            }
        }
        for (auto& oq : m_pendingOccQueries) {
            if (oq.fenceValue == UINT64_MAX) oq.fenceValue = m_currentFenceValue;
        }
        for (auto& [va, ac] : m_autoClosedOccSlots) {
            if (ac.fenceValue == UINT64_MAX) ac.fenceValue = m_currentFenceValue;
        }
        for (uint32_t h = 0; h < kSamplerHeapCount; ++h) {
            for (auto& sb : m_samplerHeaps[h].blocks) {
                if (sb.fenceValue == UINT64_MAX) sb.fenceValue = m_currentFenceValue;
            }
        }
    }
    PruneRetiredTargets();

    if (m_frameIndex < kBufferCount) {
        ++m_ledger[m_frameIndex].presents;

        m_ledger[m_frameIndex].contentShown = m_ledger[m_frameIndex].contentSeq;
    }
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
    m_inFrame = false;
    CompletePresentBmpCapture();
    m_boundTargetsValid = false;
    if (SUCCEEDED(signalHr) && g_f9State.load(std::memory_order_relaxed) == 2) F9Finalize(f9Fence);
    InvalidateDrawCaches();
    BumpRtPassEpoch();
    if (m_drawsThisFrame > m_maxDrawsThisFrame)
        m_maxDrawsThisFrame = m_drawsThisFrame;
    m_drawsThisFrame = 0;
    m_uploadOffset = 0; ++m_uploadEpoch;

    if (owner == FrameOwner::Draw) {
        m_drawPathTookBackBuffer = true;
        ++m_drawOwnedFrames;
    }
    m_frameWriter = FrameOwner::None;

    {
        static const bool s_memDiag = [] { const char* e = std::getenv("MCLA_LOG_LEVEL"); return e && e[0] != '6'; }();
        static int64_t s_memLastNs = 0;
        const int64_t memNow = s_memDiag ? std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() : 0;
        if (s_memDiag && memNow - s_memLastNs >= 1000000000LL) {
            s_memLastNs = memNow;
            PROCESS_MEMORY_COUNTERS_EX pmc{}; pmc.cb = sizeof pmc;
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc);
            uint64_t vramMb = 0;
            uint64_t vramBudgetMb = 0;
            Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
            if (m_factory && m_device && SUCCEEDED(m_factory->EnumAdapterByLuid(m_device->GetAdapterLuid(), IID_PPV_ARGS(&a3)))) {
                DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
                if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
                    vramMb = vmi.CurrentUsage >> 20;
                    vramBudgetMb = vmi.Budget >> 20;
                }
            }
            const auto ts = m_textureCache.Stats();
            static size_t s_upPeakAll = 0; s_upPeakAll = std::max(s_upPeakAll, s_uploadPeakBytes);
            static uint64_t s_texPeakAll = 0; s_texPeakAll = std::max<uint64_t>(s_texPeakAll, ts.residentBytes);
            if (traceSubmit) {
                MCLA_LOG_ERROR("PERF-VIDEO-MEM presented={} vramMiB={} budgetMiB={} uploadPeakMiB={} textureCacheMiB={}",
                               m_presentedFrames, vramMb, vramBudgetMb, s_uploadPeakBytes >> 20, ts.residentBytes >> 20);
            }
            MCLA_LOG_WARN("MEM-CACHES rss_mb={} commit_mb={} vram_mb={} rt={} ds={} resolved={} resStates={} texPool={} texCacheEntries={} texCacheMB={} texCachePeakMB={} psoCache={} untileMB={} vsCache={} psCache={} uploadPeakMB={} uploadPeakAllMB={} uploadRegionMB={} presented={} vram_budget_mb={}",
                          pmc.WorkingSetSize >> 20, pmc.PrivateUsage >> 20, vramMb, m_rtCache.size(), m_dsCache.size(), m_resolved.size(),
                          m_resourceStates.size(), m_texturePoolSlots.size(), ts.entries, ts.residentBytes >> 20, s_texPeakAll >> 20,
                          m_pipelineCache.Size(), mcla::native::g_memUntileBytes.load() >> 20, mcla::native::g_memVsCache.load(),
                          mcla::native::g_memPsCache.load(), s_uploadPeakBytes >> 20, s_upPeakAll >> 20, m_uploadRegionSize >> 20, m_presentedFrames, vramBudgetMb);
            s_uploadPeakBytes = 0;
        }
    }
    const uint64_t p = ++m_presentedFrames;
    if (ShouldLogRefusal(p)) {

        MCLA_LOG_INFO("FRAME-OWNER #{} owner={} presented={} drawn={} blitRefused={} "
                      "clearRefused={} conflicts={} presentHr={:08X}",
                      p, FrameOwnerName(owner), p, m_drawOwnedFrames, m_blitRefused,
                      m_clearRefused, m_ownerConflicts,
                      static_cast<uint32_t>(hr));
    }
    return SUCCEEDED(hr);
}

bool D3D12Backend::PresentBgra(uint32_t width, uint32_t height, const uint8_t* pixels) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || m_isMinimized || !m_device || !pixels || width == 0 || height == 0) return false;

    if (!MayWriteBackBuffer(FrameOwner::Blit)) return false;

    const uint32_t dstW = m_width;
    const uint32_t dstH = m_height;
    if (dstW == 0 || dstH == 0) return false;

    const size_t dstBytes = static_cast<size_t>(dstW) * dstH * 4u;
    if (m_fbHost.size() < dstBytes) {
        m_fbHost.resize(dstBytes);
    }

    if (width == dstW && height == dstH) {
        std::memcpy(m_fbHost.data(), pixels, dstBytes);
    } else {

        for (uint32_t y = 0; y < dstH; ++y) {
            const uint32_t sy = static_cast<uint32_t>(
                (static_cast<uint64_t>(y) * height) / dstH);
            const uint8_t* srcRow = pixels + static_cast<size_t>(sy) * width * 4u;
            uint8_t* dstRow = m_fbHost.data() + static_cast<size_t>(y) * dstW * 4u;
            for (uint32_t x = 0; x < dstW; ++x) {
                const uint32_t sx = static_cast<uint32_t>(
                    (static_cast<uint64_t>(x) * width) / dstW);
                std::memcpy(dstRow + static_cast<size_t>(x) * 4u,
                            srcRow + static_cast<size_t>(sx) * 4u, 4u);
            }
        }
    }

    if (m_fence->GetCompletedValue() < m_currentFenceValue) {
        if (FAILED(m_fence->SetEventOnCompletion(m_currentFenceValue, m_fenceEvent))) return false;
        if (WaitForSingleObject(m_fenceEvent, INFINITE) != WAIT_OBJECT_0) return false;
    }
    if (!EnsureFbTexture(dstW, dstH)) return false;

    {
        void* mapped = nullptr;
        D3D12_RANGE readRange = {0, 0};
        HRESULT hr = m_fbUpload->Map(0, &readRange, &mapped);
        if (FAILED(hr) || !mapped) {
            MCLA_LOG_WARN("D3D12Backend: PresentBgra staging Map failed hr=0x{:08X}",
                          static_cast<uint32_t>(hr));
            return false;
        }
        const UINT64 rowPitch = m_fbFootprint.Footprint.RowPitch;
        auto* dst = static_cast<uint8_t*>(mapped);
        for (uint32_t y = 0; y < dstH; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * rowPitch,
                        m_fbHost.data() + static_cast<size_t>(y) * dstW * 4u,
                        static_cast<size_t>(dstW) * 4u);
        }
        m_fbUpload->Unmap(0, nullptr);
    }

    if (!m_inFrame) {
        if (!BeginFrame()) return false;
    }

    ID3D12Resource* back = m_renderTargets[m_frameIndex].Get();
    if (!back) {

        AbandonFrame("blit:no-back-buffer");
        return false;
    }

    D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
    dstLoc.pResource = m_fbTexture.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
    srcLoc.pResource = m_fbUpload.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint = m_fbFootprint;

    D3D12_RESOURCE_BARRIER barriers[2] = {};
    UINT barrierCount = 0;
    if (m_fbTexState != D3D12_RESOURCE_STATE_COPY_DEST) {
        auto& b = barriers[barrierCount++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = m_fbTexture.Get();
        b.Transition.StateBefore = m_fbTexState;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    {
        auto& b = barriers[barrierCount++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = back;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    if (barrierCount) {
        (++g_dcBarriers, m_commandList)->ResourceBarrier(barrierCount, barriers);
    }
    m_fbTexState = D3D12_RESOURCE_STATE_COPY_DEST;

    m_commandList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    barrierCount = 0;
    {
        auto& b = barriers[barrierCount++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = m_fbTexture.Get();
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        m_fbTexState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    (++g_dcBarriers, m_commandList)->ResourceBarrier(barrierCount, barriers);
    m_commandList->CopyResource(back, m_fbTexture.Get());

    NoteBufferWrite("blit");
    barrierCount = 0;
    {
        auto& b = barriers[barrierCount++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = back;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    (++g_dcBarriers, m_commandList)->ResourceBarrier(barrierCount, barriers);

    m_stats.uploadsBytes += dstBytes;
    return PresentOwnedFrame(FrameOwner::Blit);
}

bool D3D12Backend::ClearAndPresent(float r, float g, float b, float a) {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized || m_isMinimized) return false;

  if (!MayWriteBackBuffer(FrameOwner::Clear)) {
    if (!m_inFrame) {
      if (!BeginFrame()) return false;
    }
    if (RefuseUnwrittenPresent("none")) {

      AbandonFrame("clear-refused-unwritten-back-buffer");
      return false;
    }

    if (RefuseUnchangedPresent("none")) {

      AbandonFrame("clear-refused-no-new-content");
      return false;
    }

    const bool rbRecorded = RecordLateFrameReadback();

    const bool presented = PresentOwnedFrame(FrameOwner::None);
    if (rbRecorded) {
      ReportLateFrameReadback();
    }
    return presented;
  }

    if (!m_inFrame) {
        if (!BeginFrame()) return false;
    }

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_renderTargets[m_frameIndex].Get();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &barrier);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle(m_rtvHeap->GetCPUDescriptorHandleForHeapStart());
    rtvHandle.ptr += static_cast<size_t>(m_frameIndex) * m_rtvDescriptorSize;

    const float clearColor[4] = { r, g, b, a };
    m_commandList->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);

    NoteBufferWrite("clear");

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;

    (++g_dcBarriers, m_commandList)->ResourceBarrier(1, &barrier);

    return PresentOwnedFrame(FrameOwner::Clear);
}

void D3D12Backend::Shutdown() {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
    if (!m_initialized) return;

    p0_audit::Global().Shutdown();
    WaitForGpu();
    ReleaseGpuTimestampResources();

    m_pipelineCache.StopWorker();

    if (m_fenceEvent) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }

    m_fence.Reset();
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        m_renderTargets[i].Reset();
        m_commandAllocators[i].Reset();
    }
    m_rtvHeap.Reset();
    m_commandList.Reset();
    m_mainListOpen = false;
    m_activePassTargets = GuestPassTargets{};
    m_commandQueue.Reset();
    m_copyCommandList.Reset();
    m_copyAllocator.Reset();
    m_copyQueue.Reset();
    m_swapChain.Reset();

    if (m_uploadHeap) {
        m_uploadHeap->Unmap(0, nullptr);
        m_uploadHeap.Reset();
    }
    m_uploadMap = nullptr;
    m_uploadOffset = 0; ++m_uploadEpoch;
    m_staticIndexBuffer.Reset();
    m_decodedTexture.Reset();
    m_decodedTextureHeapIndex = UINT32_MAX;
    m_decodedTextureHeapOffset = 0;
    m_decodedTextureHeapSize = 0;
    m_decodedTextureUpload.Reset();
    m_fbTexture.Reset();
    m_fbUpload.Reset();
    m_fbFootprint = {};
    m_fbTexW = 0;
    m_fbTexH = 0;
    m_fbTexState = D3D12_RESOURCE_STATE_COPY_DEST;
    m_fbHost.clear();
    m_fbHost.shrink_to_fit();
    m_srvHeap.Reset();
    m_srvStagingHeap.Reset();
    m_mirrorSrvHeap.Reset();
    m_mirrorSrvCursor = 0;
    m_mirrorRootSig.Reset();
    for (auto& p : m_mirrorPsoModes) p.Reset();
    m_mirrorRtvHeap.Reset();
    m_srvStagingFree.clear();
    m_deferredStagingSrvFree.clear();
    m_srvStagingNext = 2;
    AdvanceSrvTableEpoch();
    m_mainSrvTableCache.Clear();
    for (auto& c : m_mtSrvTableCaches) c.Clear();
    SrvPersistClear();
    s_frameSrvRingCursor.store(0, std::memory_order_relaxed);
    m_srvRingOffset = 0;
    m_currentSrvTableGpu = {};
    m_decodedTextureSrvGpu = {};
    m_testPipeline.Reset();
    m_rootSignature.Reset();
    m_resourceCache.Clear();

    for (ResidentTexture& rt : m_texturePoolSlots) {
        rt.texture.Reset();
        rt.upload.Reset();
        rt.stagingSrvs.clear();
        rt.heapIndex = UINT32_MAX;
        rt.heapOffset = 0;
        rt.heapSize = 0;
    }
    m_texturePoolSlots.clear();
    m_texturePoolByHandle.clear();
    m_texturePoolFree.clear();
    m_textureCache.Clear();
    m_retiredTargets.clear();
    m_retiredPlacedRanges.clear();
    m_pendingTextureHeap = {};
    m_textureHeaps.clear();
    m_textureUploadLayouts = {};
    m_geoHeaps.clear();
    for (auto& chunk : m_texUploadChunks) {
        if (chunk.buffer && chunk.mapped) {
            chunk.buffer->Unmap(0, nullptr);
            chunk.mapped = nullptr;
        }
    }
    m_texUploadChunks.clear();
    BumpRtPassEpoch();
    m_guestSamplerIndex.clear();
    for (auto& sh : m_samplerHeaps) {
        sh.heap.Reset();
        sh.blockIndex.clear();
        sh.blocks.fill({});
        sh.heapOffset = 0;
    }
    m_activeSamplerHeapIdx = 0;
    m_samplerHeapSwitched = false;
    m_samplerHeap.Reset();
    m_guestRtvHeap.Reset();
    for (auto& h : m_guestNullRtvs) h = {};
    for (auto& f : m_guestNullRtvFmts) f = DXGI_FORMAT_UNKNOWN;
    m_samplerTableGpu = {};
    m_stage2FallbackSrvs.clear();
    m_mainFallbackSrvs.clear();
    ClearFrameTextures();
    m_resolved.clear();
    m_resMips.clear();
    m_resMipOwner.clear();
    m_resolvedAlt.clear();
    m_resolvedLastColour.clear();
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        m_pixprobe3dRb[i].Reset();
        m_pixprobe3dRbPending[i] = false;
    }
    for (uint32_t f = 0; f < kBufferCount; ++f) {
        m_flushMainAllocPool[f].clear();
        m_flushMainAllocCursor[f] = 0;
        for (uint32_t r = 0; r < kMaxMtRecorders; ++r) {
            m_flushMtAllocPool[f][r].clear();
            m_flushMtAllocCursor[f][r] = 0;
        }
    }
    for (uint32_t r = 0; r < kMaxMtRecorders; ++r) {
        m_mtCommandLists[r].Reset();
        for (uint32_t f = 0; f < kBufferCount; ++f) {
            m_mtAllocators[f][r].Reset();
        }
        m_mtSrvTableGpu[r] = {};
        m_mtRecorderState[r] = DrawRecorder{};
    }
    m_resourceStates.clear();
    m_persistentGeoCache.clear();
    m_persistentGeoBytes = 0;
    m_pendingOccQueries.clear();
    m_activeOccSlots.clear();
    m_autoClosedOccSlots.clear();
    if (m_occReadbackBuf && m_occReadbackMap) {
        m_occReadbackBuf->Unmap(0, nullptr);
        m_occReadbackMap = nullptr;
    }
    m_occReadbackBuf.Reset();
    m_occQueryHeap.Reset();
    m_resolveRbBuf.Reset();
    m_resolveRbBufSize = 0;
    m_resolve1xTex.Reset();
    m_resolve1xRtvHeap.Reset();
    m_resolve1xSrvHeap.Reset();
    m_resolveConvPsoRgba8.Reset();
    m_resolveConvPsoRg32f.Reset();
    m_importScratch.clear();
    m_importScratch.shrink_to_fit();
    m_importMipScratch.clear();
    m_importMipScratch.shrink_to_fit();
    m_importMipLevelTmp.clear();
    m_importMipLevelTmp.shrink_to_fit();
    m_samplerHeapOffset = 0;
    m_trackedStateDisagreements = 0;

    m_device.Reset();
    m_factory.Reset();

    m_initialized = false;
    MCLA_LOG_INFO("D3D12Backend: Shutdown complete");
}

bool D3D12Backend::CreateRenderTargetView(ID3D12Resource* texture, DXGI_FORMAT format,
                                          D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle) {
    if (!texture || !m_device) return false;
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = format;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    rtvDesc.Texture2D.MipSlice = 0;
    rtvDesc.Texture2D.PlaneSlice = 0;
    m_device->CreateRenderTargetView(texture, &rtvDesc, rtvHandle);
    return true;
}

bool D3D12Backend::CreateDepthStencilView(ID3D12Resource* texture, DXGI_FORMAT format,
                                          D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle) {
    if (!texture || !m_device) return false;
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = format;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
    dsvDesc.Texture2D.MipSlice = 0;
    m_device->CreateDepthStencilView(texture, &dsvDesc, dsvHandle);
    return true;
}

bool D3D12Backend::ResolveRenderTarget(ID3D12Resource* srcRt, ID3D12Resource* dstTexture,
                                       DXGI_FORMAT format) {
    if (!srcRt || !dstTexture || !m_commandList) {
        const uint64_t n = ++g_resolveRefusals;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_ERROR("D3D12Backend: resolve refused #{}: {} -- a resolve with an absent "
                           "target means the colour ended up nowhere and the next pass samples "
                           "uninitialised memory",
                           n, srcRt == nullptr ? "no source" : "no destination");
        }
        return false;
    }

    D3D12_RESOURCE_BARRIER in[2] = {};
    in[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    in[0].Transition.pResource = srcRt;
    in[0].Transition.StateBefore = TrackedState(srcRt, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    in[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    in[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    in[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    in[1].Transition.pResource = dstTexture;
    in[1].Transition.StateBefore =
        TrackedState(dstTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    in[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    in[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(2, in);

    m_commandList->ResolveSubresource(dstTexture, 0, srcRt, 0, format);

    in[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    in[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    in[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    in[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    (++g_dcBarriers, m_commandList)->ResourceBarrier(2, in);
    SetTrackedState(srcRt, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
    SetTrackedState(dstTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

D3D12_RESOURCE_STATES D3D12Backend::TrackedState(ID3D12Resource* resource,
                                                UINT subresource) const {
    if (!resource) return D3D12_RESOURCE_STATE_COMMON;
    auto it = m_resourceStates.find(resource);
    if (it == m_resourceStates.end()) return D3D12_RESOURCE_STATE_COMMON;
    const ResourceStateEntry& e = it->second;
    if (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
        return e.hasWhole ? e.whole : D3D12_RESOURCE_STATE_COMMON;
    }
    if (subresource < e.perMip.size()) return e.perMip[subresource];
    return e.hasWhole ? e.whole : D3D12_RESOURCE_STATE_COMMON;
}

void D3D12Backend::SetTrackedState(ID3D12Resource* resource, UINT subresource,
                                   D3D12_RESOURCE_STATES state) {
    if (!resource) return;
    ResourceStateEntry& e = m_resourceStates[resource];
    if (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
        e.whole = state;
        e.hasWhole = true;
        for (auto& s : e.perMip) s = state;
        return;
    }
    if (e.perMip.size() <= subresource) e.perMip.resize(static_cast<size_t>(subresource) + 1,
                                                         e.hasWhole ? e.whole
                                                                    : D3D12_RESOURCE_STATE_COMMON);
    e.perMip[subresource] = state;
}

bool D3D12Backend::TransitionResource(ID3D12Resource* resource,
                                      D3D12_RESOURCE_STATES stateBefore,
                                      D3D12_RESOURCE_STATES stateAfter,
                                      UINT subresource,
                                      ID3D12GraphicsCommandList* cl) {
    ID3D12GraphicsCommandList* cmd = cl ? cl : m_commandList.Get();
    if (!resource || !cmd) return false;
    if (stateBefore == stateAfter) return false;

    const D3D12_RESOURCE_STATES tracked = TrackedState(resource, subresource);
    if (subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && tracked != stateBefore) {
        ++m_trackedStateDisagreements;
    }
    if (tracked == stateAfter) return false;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = tracked;
    barrier.Transition.StateAfter = stateAfter;
    barrier.Transition.Subresource = subresource;
    (++g_dcBarriers, cmd)->ResourceBarrier(1, &barrier);
    SetTrackedState(resource, subresource, stateAfter);
    return true;
}

}

namespace mcla::native {

std::vector<D3D12_INPUT_ELEMENT_DESC>
D3D12Backend::BuildInputLayoutFromGrcFvf(const native::GrcFvfDesc& grcFvf)
{
    std::vector<D3D12_INPUT_ELEMENT_DESC> layout;

    if (!renderer::BuildGrcFvfInputLayout(grcFvf, layout, nullptr)) {

        const uint64_t n = ++g_layoutRefusals;
        if (ShouldLogRefusal(n)) {
            MCLA_LOG_WARN("BuildInputLayoutFromGrcFvf refused #{}: grc_fvf_decode says this "
                          "declaration must not be laid out (mask=0x{:08X} size={} types={:016X})",
                          n, grcFvf.fvfMask, grcFvf.fvfSize, grcFvf.types);
        }
        layout.clear();
        return layout;
    }

    {
        std::string dump;
        dump.reserve(layout.size() * 128u + 32u);
        char word[64];
        dump += "n=";
        std::snprintf(word, sizeof(word), "%u", static_cast<unsigned>(layout.size()));
        dump += word;
        for (size_t i = 0; i < layout.size(); ++i) {

            const char* const semanticName = layout[i].SemanticName;
            const UINT semanticIndex = layout[i].SemanticIndex;
            const DXGI_FORMAT format = layout[i].Format;
            const UINT inputSlot = layout[i].InputSlot;
            const UINT alignedByteOffset = layout[i].AlignedByteOffset;
            const D3D12_INPUT_CLASSIFICATION inputSlotClass = layout[i].InputSlotClass;
            const UINT instanceDataStepRate = layout[i].InstanceDataStepRate;
            dump += " [";
            std::snprintf(word, sizeof(word), "%zu:{", i);
            dump += word;
            dump += (semanticName != nullptr) ? semanticName : "(null)";
            dump += ",si=";
            std::snprintf(word, sizeof(word), "%u", semanticIndex);
            dump += word;
            dump += ",fmt=";
            std::snprintf(word, sizeof(word), "0x%X",
                          static_cast<unsigned>(format));
            dump += word;
            dump += ",slot=";
            std::snprintf(word, sizeof(word), "%u", inputSlot);
            dump += word;
            dump += ",off=";
            std::snprintf(word, sizeof(word), "%u", alignedByteOffset);
            dump += word;
            dump += ",class=";
            std::snprintf(word, sizeof(word), "%u",
                          static_cast<unsigned>(inputSlotClass));
            dump += word;
            dump += ",step=";
            std::snprintf(word, sizeof(word), "%u", instanceDataStepRate);
            dump += word;
            dump += "}]";
        }
        MCLA_LOG_INFO(
            "BuildInputLayoutFromGrcFvf: {} elements from mask=0x{:08X} size={} (via "
            "renderer::BuildGrcFvfInputLayout, declHash not requested) "
            "layout=[{}] -- every element, field by field, in the struct's own "
            "order SemanticName/SemanticIndex/Format/InputSlot/AlignedByteOffset/"
            "InputSlotClass/InstanceDataStepRate; n is the count that would be "
            "passed as psoDesc.NumElements. No input-layout object is created "
            "anywhere in this tree, so those descriptors are consumed inline by "
            "CreateGraphicsPipelineState and unreadable afterwards. This function's "
            "literal is absent from build/w709.log, so its absence here is not a "
            "statement about the layout the live draw used",
            layout.size(), grcFvf.fvfMask, grcFvf.fvfSize, dump);
        return layout;
    }
}

bool D3D12Backend::UploadPacketGeometry(const native::DrawPacket& packet,
                                        D3D12_GPU_VIRTUAL_ADDRESS& vbGpu,
                                        D3D12_GPU_VIRTUAL_ADDRESS& ibGpu,
                                        uint32_t& vertexStride,
                                        uint32_t& vertexCount,
                                        uint32_t& indexCount,
                                        DXGI_FORMAT& indexFormat)
{

    auto& memView = mcla::native::GetActiveGuestMemoryView();

    if (packet.vertexStreamCount == 0) {
        MCLA_LOG_WARN("UploadPacketGeometry: no vertex streams in packet");
        return false;
    }

    const auto& stream = packet.vertexStreams[0];
    if (!stream.guestAddress || stream.stride == 0) {
        MCLA_LOG_WARN("UploadPacketGeometry: invalid vertex stream 0 (addr=0x%08X stride=%u)",
                      stream.guestAddress, stream.stride);
        return false;
    }

    if (!memView.IsValidRange(stream.guestAddress, stream.stride * packet.indexCount)) {
        MCLA_LOG_WARN("UploadPacketGeometry: vertex stream out of bounds (addr=0x%08X stride=%u count=%u)",
                      stream.guestAddress, stream.stride, packet.indexCount);
        return false;
    }

    vertexStride = 28;
    vertexCount = packet.indexCount;

    std::vector<uint8_t> vertexData(vertexStride * vertexCount);
    if (!memView.ReadBytes(stream.guestAddress, vertexData.data(), vertexData.size())) {
        MCLA_LOG_WARN("UploadPacketGeometry: failed to read vertex data from guest");
        return false;
    }

    vbGpu = 0;
    uint8_t* vbDst = MapUpload(vertexData.size(), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, vbGpu);
    if (!vbDst) return false;
    std::memcpy(vbDst, vertexData.data(), vertexData.size());

    if (packet.indexType == 1) {
        indexFormat = DXGI_FORMAT_R32_UINT;
    } else {
        indexFormat = DXGI_FORMAT_R16_UINT;
    }
    indexCount = packet.indexCount;

    ResourceKey ibKey = { ResourceKind::Buffer, packet.indexBufferAddress, packet.indexBufferSize, 0, 0 };
    ResourceEntry ibEntry;
    if (m_resourceCache.Find(ibKey, ibEntry)) {
        ibGpu = ibEntry.handle;
        MCLA_LOG_INFO("UploadPacketGeometry: using cached index buffer 0x%llx", ibGpu);
    } else {

        if (!memView.IsValidRange(packet.indexBufferAddress, packet.indexBufferSize)) {
            MCLA_LOG_WARN("UploadPacketGeometry: index buffer out of bounds (addr=0x%08X size=%u)",
                          packet.indexBufferAddress, packet.indexBufferSize);
            return false;
        }

        std::vector<uint8_t> indexData(packet.indexBufferSize);
        if (!memView.ReadBytes(packet.indexBufferAddress, indexData.data(), indexData.size())) {
            MCLA_LOG_WARN("UploadPacketGeometry: failed to read index data from guest");
            return false;
        }

        ibGpu = 0;
        uint8_t* ibDst = MapUpload(indexData.size(), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, ibGpu);
        if (!ibDst) return false;
        std::memcpy(ibDst, indexData.data(), indexData.size());

        ResourceEntry entry = { ibGpu, 0, false };
        m_resourceCache.Insert(ibKey, entry);
        MCLA_LOG_INFO("UploadPacketGeometry: cached new index buffer 0x%llx", ibGpu);
    }

    return true;
}

uint32_t D3D12Backend::BindGuestTextures(const GuestTextureEntry* entries, uint32_t count) {
    return BindGuestTextures(entries, count, nullptr);
}
uint32_t D3D12Backend::BindGuestTextures(const GuestTextureEntry* entries, uint32_t count, DrawRecorder& rec) {
    return BindGuestTextures(entries, count, &rec);
}

bool D3D12Backend::DrawDynamicMeshWithPipeline(const DynamicMeshDesc& desc, ID3D12PipelineState* pipeline) {
    return DrawDynamicMeshWithPipeline(desc, pipeline, nullptr);
}

bool D3D12Backend::DrawDynamicMeshWithPipeline(const DynamicMeshDesc& desc, ID3D12PipelineState* pipeline, DrawRecorder& rec) {
    return DrawDynamicMeshWithPipeline(desc, pipeline, &rec);
}

void D3D12Backend::F9RequestCapture(float u01, float v01) {
    int idle = 0;
    g_f9ReqU.store(u01); g_f9ReqV.store(v01);
    if (g_f9State.compare_exchange_strong(idle, 1))
        MCLA_LOG_ERROR("F9-PROBE requested at window uv=({:.4f},{:.4f}); recording the next frame", u01, v01);
}
bool D3D12Backend::F9Active() {
    const int s = g_f9State.load(std::memory_order_relaxed);
    return s == 1 || s == 2;
}
uint32_t D3D12Backend::F9NotePsHlsl(uint64_t psHash, const std::string& hlsl) {
    if (!psHash || hlsl.empty()) return 0;
    std::lock_guard<std::mutex> lk(g_f9HlslMu);
    const auto found = g_f9Hlsl.find(psHash);
    if (found != g_f9Hlsl.end()) {
        const auto& variants = found->second;
        for (uint32_t i = 0; i < variants.size(); ++i)
            if (variants[i] == hlsl) return i + 1;
    }
    if (g_f9SourceCount >= 4096u) return 0;
    auto& variants = g_f9Hlsl[psHash];
    variants.push_back(hlsl);
    ++g_f9SourceCount;
    return static_cast<uint32_t>(variants.size());
}

void D3D12Backend::ReflCensusNoteMiss(uint32_t gb, uint64_t psProgramHash, uint32_t shaderSlot,
                                      uint32_t reason, const char* status) {
    const uint64_t key = ReflCensusMissKey(gb, psProgramHash, shaderSlot, reason);
    if (std::find(m_reflCensusMissTuples.begin(), m_reflCensusMissTuples.end(), key) !=
        m_reflCensusMissTuples.end()) return;
    if (m_reflCensusMissTuples.size() >= kReflCensusMissLogCap) return;
    m_reflCensusMissTuples.push_back(key);
    MCLA_LOG_WARN("REFL-CENSUS-TUPLE base={:08X} ps={:016X} slot={} status={} mode=targeted readback=skipped",
                  gb, psProgramHash, shaderSlot, status);
}

bool D3D12Backend::ReflCensusEnsureReadback() {
    if (m_reflCensus.rb) return true;
    if (!m_device) return false;
    const uint32_t slots = kReflCensusMaxRecs + (ReflShadowEnabled() ? 1u : 0u) +
                           (F9GarageT13Enabled() ? D3D12Backend::kF9GarageMaxSamples : 0u);
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = uint64_t(slots) * kReflCensusRecBytes;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&m_reflCensus.rb)))) {
        m_reflCensus.rb.Reset();
        return false;
    }
    return true;
}

void D3D12Backend::ReflCensusCapture(uint32_t gb, uint32_t resolveKey, ResolvedTex& tex,
                                     const D3D12_SHADER_RESOURCE_VIEW_DESC& srv,
                                     uint32_t shaderSlot, uint32_t stagingSlot, uint64_t drawOrder,
                                     uint64_t commandOrder, const char* priority, const char* source,
                                     bool fromMipChain, uint64_t psProgramHash,
                                     ID3D12GraphicsCommandList* cl) {
    uint32_t expectW = 0, expectH = 0;
    if (gb == 0x1C774000u) { expectW = 256u; expectH = 256u; }
    else if (gb == 0x1F2A0000u) { expectW = 64u; expectH = 32u; }
    else return;
    ++m_reflCensusSeen;
    if (m_reflCensus.invalid != 0) { ++m_reflCensusSkipped; return; }
    const bool targeted = ReflCensusTargeted();
    if (targeted && !ReflCensusTupleVerified(gb, psProgramHash, shaderSlot)) {
        if (psProgramHash == 0) {
            ++m_reflCensusPsUnknown;
            ReflCensusNoteMiss(gb, psProgramHash, shaderSlot, kReflCensusMissPsUnknown, "ps-unknown");
        } else {
            ++m_reflCensusTupleMiss;
            ReflCensusNoteMiss(gb, psProgramHash, shaderSlot, kReflCensusMissTuple, "tuple-not-verified");
        }
        return;
    }
    if (!cl || !tex.res || !m_device) {
        if (targeted) {
            ++m_reflCensusResReject;
            ReflCensusNoteMiss(gb, psProgramHash, shaderSlot, kReflCensusMissResource,
                               !cl ? "no-command-list"
                                   : (!tex.res ? "no-actual-srv-resource" : "no-device"));
        }
        return;
    }
    uint32_t sameBase = 0;
    for (const ReflCensusRec& r : m_reflCensus.recs) {
        if (r.guestBase != gb) continue;
        if (targeted) {
            if (r.res.Get() == tex.res.Get() && r.psProgramHash == psProgramHash &&
                r.shaderSlot == shaderSlot && r.resolveKey == resolveKey &&
                r.fromMipChain == (fromMipChain ? 1u : 0u) && r.contentGen == tex.contentGen &&
                r.lastWriteOrder == tex.lastWriteOrder && r.resolves == tex.resolves &&
                r.hasPageEpoch == (tex.hasGuestPageEpoch ? 1u : 0u) &&
                (r.hasPageEpoch == 0 || r.pageEpoch == tex.guestPageEpoch) &&
                r.viewFmt == srv.Format && r.srvMap == srv.Shader4ComponentMapping &&
                srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && srv.Texture2D.PlaneSlice == 0u &&
                r.viewMip == srv.Texture2D.MostDetailedMip && r.viewMips == srv.Texture2D.MipLevels) {
                ++m_reflCensusDedup;
                return;
            }
        } else if (r.res.Get() == tex.res.Get()) {
            return;
        }
        ++sameBase;
    }
    if (sameBase >= kReflCensusPerBase || m_reflCensus.recs.size() >= kReflCensusMaxRecs) {
        ++m_reflCensusSkipped;
        if (targeted) ReflCensusNoteMiss(gb, psProgramHash, shaderSlot, kReflCensusMissCap, "cap");
        return;
    }
    const auto rejectResource = [&](const char* why) {
        ++m_reflCensusSkipped;
        if (!targeted) return;
        ++m_reflCensusResReject;
        ReflCensusNoteMiss(gb, psProgramHash, shaderSlot, kReflCensusMissResource, why);
    };
    if (tex.isDepth || tex.w != expectW || tex.h != expectH ||
        tex.fmt != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        srv.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
        srv.Texture2D.MostDetailedMip != 0u || srv.Texture2D.MipLevels == 0u ||
        srv.Texture2D.PlaneSlice != 0u ||
        (tex.state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE &&
         tex.state != D3D12_RESOURCE_STATE_COMMON)) {
        rejectResource("view-not-rgba16f-2d-base-mip");
        return;
    }
    const D3D12_RESOURCE_DESC rd = tex.res->GetDesc();
    const UINT rs = RenderScale();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        rd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || rd.SampleDesc.Count != 1u ||
        rd.DepthOrArraySize != 1u || rd.Width != uint64_t(expectW) * rs ||
        rd.Height != expectH * rs || rd.MipLevels <= srv.Texture2D.MostDetailedMip) {
        rejectResource("resource-desc-mismatch");
        return;
    }
    if (!m_reflCensus.rb) {
        if (!ReflCensusEnsureReadback()) {
            rejectResource("readback-buffer-create-failed");
            return;
        }
    }
    ReflCensusRec rec;
    rec.res = tex.res;
    rec.guestBase = gb;
    rec.resolveKey = resolveKey;
    rec.psProgramHash = psProgramHash;
    rec.shaderSlot = shaderSlot;
    rec.stagingSlot = stagingSlot;
    rec.viewMip = srv.Texture2D.MostDetailedMip;
    rec.viewMips = srv.Texture2D.MipLevels;
    rec.srvMap = srv.Shader4ComponentMapping;
    rec.subresource = static_cast<uint32_t>(srv.Texture2D.MostDetailedMip);
    rec.resMips = rd.MipLevels;
    rec.resW = static_cast<uint32_t>(rd.Width);
    rec.resH = static_cast<uint32_t>(rd.Height);
    rec.viewFmt = srv.Format;
    rec.stateBefore = tex.state;
    rec.present = m_presentedFrames;
    rec.drawOrder = drawOrder;
    rec.commandOrder = commandOrder;
    rec.lastWriteOrder = tex.lastWriteOrder;
    rec.contentGen = tex.contentGen;
    rec.resolves = tex.resolves;
    rec.pageEpoch = tex.guestPageEpoch;
    rec.hasPageEpoch = tex.hasGuestPageEpoch ? 1u : 0u;
    rec.fromMipChain = fromMipChain ? 1u : 0u;
    rec.identity = sameBase + 1u;
    rec.ordinal = static_cast<uint32_t>(m_reflCensus.recs.size()) + 1u;
    rec.rbOffset = static_cast<uint32_t>(m_reflCensus.recs.size()) * kReflCensusRecBytes;
    rec.priority = priority;
    rec.source = source;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex.res.Get();
    b.Transition.Subresource = rec.subresource;
    b.Transition.StateBefore = rec.stateBefore;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    for (uint32_t t = 0; t < kReflCensusTexels; ++t) {
        const uint32_t px = std::min<uint32_t>(rec.resW - 1u,
            static_cast<uint32_t>(kReflCensusUV[t][0] * static_cast<float>(rec.resW)));
        const uint32_t py = std::min<uint32_t>(rec.resH - 1u,
            static_cast<uint32_t>(kReflCensusUV[t][1] * static_cast<float>(rec.resH)));
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = m_reflCensus.rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = rec.rbOffset + uint64_t(t) * kReflCensusTexelStride;
        dst.PlacedFootprint.Footprint.Format = rd.Format;
        dst.PlacedFootprint.Footprint.Width = 1;
        dst.PlacedFootprint.Footprint.Height = 1;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = kReflCensusTexelStride;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = tex.res.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = rec.subresource;
        const D3D12_BOX box = {px, py, 0u, px + 1u, py + 1u, 1u};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
    MCLA_LOG_WARN("REFL-CENSUS-BIND base={:08X} ps={:016X} key={:08X} res={} {}x{} dxgi={} mip={}/{} map={:08X} gen={} sub={} resMips={} "
                  "mipsrc={} ident={} seq={} slot={} staged={} state={} prio={} src={} present={} draw={} cmd={} "
                  "lastWrite={} resolves={} epoch={}/{}",
                  gb, psProgramHash, resolveKey, static_cast<const void*>(tex.res.Get()), rec.resW, rec.resH,
                  static_cast<uint32_t>(rec.viewFmt), rec.viewMip, rec.viewMips, rec.srvMap, rec.contentGen,
                  rec.subresource, rec.resMips,
                  fromMipChain ? "chain" : "base", rec.identity, rec.ordinal, shaderSlot, stagingSlot,
                  static_cast<uint32_t>(rec.stateBefore), rec.priority, rec.source, rec.present, drawOrder,
                  commandOrder, rec.lastWriteOrder, rec.resolves, rec.pageEpoch, rec.hasPageEpoch);
    m_reflCensus.recs.push_back(std::move(rec));
}

void D3D12Backend::ReflCensusCaptureShadow(uint32_t gb, uint32_t resolveKey, ResolvedTex& tex,
                                           const D3D12_SHADER_RESOURCE_VIEW_DESC& srv,
                                           uint32_t shaderSlot, uint32_t stagingSlot, uint64_t drawOrder,
                                           uint64_t commandOrder, const char* priority, const char* source,
                                           bool fromMipChain, uint64_t psProgramHash,
                                           ID3D12GraphicsCommandList* cl) {
    if (psProgramHash != kReflShadowPs || shaderSlot != kReflShadowSlot) return;
    ++m_reflShadowSeen;
    if (m_reflCensus.invalid != 0) { ++m_reflShadowRejected; return; }
    if (m_reflCensus.hasShadow != 0) { ++m_reflShadowDedup; return; }
    const auto reject = [&](uint32_t why) {
        ++m_reflShadowRejected;
        if (std::find(m_reflShadowReasons.begin(), m_reflShadowReasons.end(), why) ==
            m_reflShadowReasons.end() && m_reflShadowReasons.size() < 8u)
            m_reflShadowReasons.push_back(why);
    };
    if (!cl || !tex.res || !m_device) { reject(kReflShadowRejectNoResource); return; }
    if (!tex.isDepth) { reject(kReflShadowRejectNotDepth); return; }
    if (tex.w != kReflShadowLogicalW || tex.h != kReflShadowLogicalH) {
        reject(kReflShadowRejectLogicalDims);
        return;
    }
    if (tex.fmt != DXGI_FORMAT_R32_FLOAT || srv.Format != DXGI_FORMAT_R32_FLOAT) {
        reject(kReflShadowRejectFormat);
        return;
    }
    if (srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
        srv.Texture2D.MostDetailedMip != 0u || srv.Texture2D.MipLevels == 0u) {
        reject(kReflShadowRejectView);
        return;
    }
    if (srv.Texture2D.PlaneSlice != 0u) { reject(kReflShadowRejectPlane); return; }
    const D3D12_RESOURCE_DESC rd = tex.res->GetDesc();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        rd.Format != DXGI_FORMAT_R32_FLOAT ||
        rd.MipLevels != 1u || rd.MipLevels <= srv.Texture2D.MostDetailedMip) {
        reject(kReflShadowRejectResDesc);
        return;
    }
    if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) {
        reject(kReflShadowRejectResRT);
        return;
    }
    if ((rd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) != 0) {
        reject(kReflShadowRejectResFlags);
        return;
    }
    if (rd.SampleDesc.Count != 1u || rd.DepthOrArraySize != 1u) {
        reject(kReflShadowRejectResSample);
        return;
    }
    const UINT rs = RenderScale();
    if (rd.Width != uint64_t(kReflShadowLogicalW) * rs || rd.Height != kReflShadowLogicalH * rs) {
        reject(kReflShadowRejectScaledDims);
        return;
    }
    if (fromMipChain) { reject(kReflShadowRejectMipChain); return; }
    if (tex.state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE &&
        tex.state != D3D12_RESOURCE_STATE_COMMON) {
        reject(kReflShadowRejectState);
        return;
    }
    if (!ReflCensusEnsureReadback()) { reject(kReflShadowRejectReadback); return; }
    ReflCensusRec& rec = m_reflCensus.shadow;
    rec = ReflCensusRec{};
    rec.res = tex.res;
    rec.guestBase = gb;
    rec.resolveKey = resolveKey;
    rec.psProgramHash = psProgramHash;
    rec.shaderSlot = shaderSlot;
    rec.stagingSlot = stagingSlot;
    rec.viewMip = srv.Texture2D.MostDetailedMip;
    rec.viewMips = srv.Texture2D.MipLevels;
    rec.subresource = static_cast<uint32_t>(srv.Texture2D.MostDetailedMip);
    rec.resMips = rd.MipLevels;
    rec.resW = static_cast<uint32_t>(rd.Width);
    rec.resH = static_cast<uint32_t>(rd.Height);
    rec.logicalW = tex.w;
    rec.logicalH = tex.h;
    rec.viewFmt = srv.Format;
    rec.stateBefore = tex.state;
    rec.present = m_presentedFrames;
    rec.drawOrder = drawOrder;
    rec.commandOrder = commandOrder;
    rec.lastWriteOrder = tex.lastWriteOrder;
    rec.resolves = tex.resolves;
    rec.pageEpoch = tex.guestPageEpoch;
    rec.hasPageEpoch = tex.hasGuestPageEpoch ? 1u : 0u;
    rec.fromMipChain = 0;
    rec.identity = 1;
    rec.ordinal = 1;
    rec.rbOffset = kReflCensusMaxRecs * kReflCensusRecBytes;
    rec.priority = priority;
    rec.source = source;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex.res.Get();
    b.Transition.Subresource = rec.subresource;
    b.Transition.StateBefore = rec.stateBefore;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    for (uint32_t t = 0; t < kReflCensusTexels; ++t) {
        const uint32_t px = std::min<uint32_t>(rec.resW - 1u,
            static_cast<uint32_t>(kReflCensusUV[t][0] * static_cast<float>(rec.resW)));
        const uint32_t py = std::min<uint32_t>(rec.resH - 1u,
            static_cast<uint32_t>(kReflCensusUV[t][1] * static_cast<float>(rec.resH)));
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = m_reflCensus.rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = rec.rbOffset + uint64_t(t) * kReflCensusTexelStride;
        dst.PlacedFootprint.Footprint.Format = rd.Format;
        dst.PlacedFootprint.Footprint.Width = 1;
        dst.PlacedFootprint.Footprint.Height = 1;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = kReflCensusTexelStride;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = tex.res.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = rec.subresource;
        const D3D12_BOX box = {px, py, 0u, px + 1u, py + 1u, 1u};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
    m_reflCensus.hasShadow = 1;
    ++m_reflShadowEligible;
    MCLA_LOG_WARN("REFL-CENSUS-SHADOW-BIND kind=shadow-depth base={:08X} ps={:016X} key={:08X} res={} "
                  "logical={}x{} scaled={}x{} dxgi={} mip={}/{} sub={} slot={} staged={} state={} prio={} "
                  "src={} present={} draw={} cmd={} lastWrite={} resolves={} epoch={}/{} uv=not-proven",
                  gb, psProgramHash, resolveKey, static_cast<const void*>(tex.res.Get()),
                  rec.logicalW, rec.logicalH, rec.resW, rec.resH, static_cast<uint32_t>(rec.viewFmt),
                  rec.viewMip, rec.viewMips, rec.subresource, shaderSlot, stagingSlot,
                  static_cast<uint32_t>(rec.stateBefore), rec.priority, rec.source, rec.present,
                  drawOrder, commandOrder, rec.lastWriteOrder, rec.resolves, rec.pageEpoch,
                  rec.hasPageEpoch);
}

void D3D12Backend::ReflCensusPollRetained() {
    if (m_reflCensusRetained.empty()) return;
    const uint64_t done = m_fence ? m_fence->GetCompletedValue() : UINT64_MAX;
    if (done == UINT64_MAX) return;
    std::erase_if(m_reflCensusRetained, [done](const ReflCensusBatch& b) {
        return b.fence != 0 && done >= b.fence;
    });
}

void D3D12Backend::ReflCensusRetainActive(uint64_t fallbackFence) {
    if (m_reflCensus.recs.empty() && m_reflCensus.garage.empty() && !m_reflCensus.rb) return;
    if (m_reflCensus.fence == 0) m_reflCensus.fence = fallbackFence;
    m_reflCensusRetained.push_back(std::move(m_reflCensus));
    m_reflCensus = ReflCensusBatch{};
}

void D3D12Backend::ReflCensusInvalidateActive(uint32_t reason) {
    if (m_reflCensus.recs.empty() && m_reflCensus.hasShadow == 0 && m_reflCensus.garage.empty()) return;
    if (m_reflCensus.invalid == 0) m_reflCensus.invalid = reason;
}

void D3D12Backend::F9ArmFrame() {
    g_f9Draws.clear();
    g_f9ClearNoteCount = 0;
    g_f9ClearNoteDropped = 0;
    g_f9PsConstCount = 0;
    g_f9PsConstOmitted = 0;
    g_f9RbUsed = 0;
    ReflCensusPollRetained();
    ReflCensusRetainActive(m_currentFenceValue);
    m_reflCensusSkipped = 0;
    m_reflCensusSeen = 0;
    m_reflCensusTupleMiss = 0;
    m_reflCensusPsUnknown = 0;
    m_reflCensusResReject = 0;
    m_reflCensusDedup = 0;
    m_reflCensusMissTuples.clear();
    m_reflShadowSeen = 0;
    m_reflShadowEligible = 0;
    m_reflShadowRejected = 0;
    m_reflShadowDedup = 0;
    m_reflShadowReasons.clear();
    m_f9FrameRb.Reset();
    if (!m_f9PixRb && m_device) {
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = uint64_t(kF9RbSlots) * kF9RbSlotBytes;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&m_f9PixRb))))
            MCLA_LOG_ERROR("F9-PROBE pixel readback buffer creation failed; before/after values will be absent");
    }
    if (!m_f9PixRb) g_f9RbUsed = kF9RbSlots;

    const float bw = static_cast<float>(m_swapW), bh = static_cast<float>(m_swapH);
    g_f9BbX = g_f9ReqU.load() * bw; g_f9BbY = g_f9ReqV.load() * bh;
    const D3D12_VIEWPORT vp = (m_graphicsSettings.aspectCorrection && m_guestRtW && m_guestRtH)
        ? GetAspectCorrectViewport(ScanAspectOr(static_cast<float>(m_guestRtW) / static_cast<float>(m_guestRtH)))
        : D3D12_VIEWPORT{0.0f, 0.0f, bw, bh, 0.0f, 1.0f};
    g_f9U = vp.Width > 0 ? (g_f9BbX - vp.TopLeftX) / vp.Width : -1.0f;
    g_f9V = vp.Height > 0 ? (g_f9BbY - vp.TopLeftY) / vp.Height : -1.0f;
    g_f9State.store(2);
}

void D3D12Backend::F9RecordPixel(ID3D12GraphicsCommandList* cl, ID3D12Resource* rt, uint32_t x, uint32_t y, uint32_t slot) {
    if (!cl || !rt || !m_f9PixRb || slot >= kF9RbSlots) return;
    D3D12_RESOURCE_DESC rd = rt->GetDesc();
    rd.Width = 1; rd.Height = 1; rd.MipLevels = 1; rd.DepthOrArraySize = 1;
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = m_f9PixRb.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    m_device->GetCopyableFootprints(&rd, 0, 1, uint64_t(slot) * kF9RbSlotBytes, &dst.PlacedFootprint, nullptr, nullptr, nullptr);
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rt;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    const D3D12_BOX box = {x, y, 0, x + 1, y + 1, 1};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
}

void D3D12Backend::F9CopyBackBuffer() {
    ID3D12Resource* back = (m_frameIndex < kBufferCount) ? m_renderTargets[m_frameIndex].Get() : nullptr;
    if (!back || !m_device) return;
    const D3D12_RESOURCE_DESC rd = back->GetDesc();
    uint64_t total = 0;
    m_device->GetCopyableFootprints(&rd, 0, 1, 0, &m_f9FrameFp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&m_f9FrameRb)))) { m_f9FrameRb.Reset(); return; }
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = back;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    m_commandList->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = m_f9FrameRb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = m_f9FrameFp;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = back; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    m_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    m_commandList->ResourceBarrier(1, &b);
}

static std::string F9PixStr(DXGI_FORMAT f, const uint8_t* p) {
    char buf[96];
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        std::snprintf(buf, sizeof buf, "rgba8(%u,%u,%u,%u)", p[0], p[1], p[2], p[3]); break;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        std::snprintf(buf, sizeof buf, "rgba8(%u,%u,%u,%u)", p[2], p[1], p[0], p[3]); break;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
        uint16_t h[4]; std::memcpy(h, p, sizeof h);
        std::snprintf(buf, sizeof buf, "f16(%.4f,%.4f,%.4f,%.4f)", PixProbeHalfToFloat(h[0]), PixProbeHalfToFloat(h[1]),
                      PixProbeHalfToFloat(h[2]), PixProbeHalfToFloat(h[3]));
        break;
    }
    case DXGI_FORMAT_R10G10B10A2_UNORM: {
        uint32_t v; std::memcpy(&v, p, 4);
        std::snprintf(buf, sizeof buf, "10b(%u,%u,%u,%u)", v & 0x3FFu, (v >> 10) & 0x3FFu, (v >> 20) & 0x3FFu, v >> 30);
        break;
    }
    case DXGI_FORMAT_R32_FLOAT: { float v; std::memcpy(&v, p, 4); std::snprintf(buf, sizeof buf, "f32(%.6f)", v); break; }
    default: {
        uint64_t v; std::memcpy(&v, p, 8);
        std::snprintf(buf, sizeof buf, "raw(dxgi=%u,%016llX)", static_cast<uint32_t>(f), static_cast<unsigned long long>(v));
    }
    }
    return buf;
}

static bool F9WritePng(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgb) {
    uint32_t crcTab[256];
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crcTab[n] = c;
    }
    std::vector<uint8_t> raw;
    raw.reserve(size_t(h) * (size_t(w) * 3 + 1));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + size_t(y) * w * 3, rgb.begin() + size_t(y + 1) * w * 3);
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a1 = 1, a2 = 0;
    for (uint8_t v : raw) { a1 = (a1 + v) % 65521u; a2 = (a2 + a1) % 65521u; }
    for (size_t off = 0;; off += 65535) {
        const size_t n = std::min<size_t>(65535, raw.size() - off);
        const bool last = off + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8)); z.push_back(uint8_t(~n)); z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
        if (last) break;
    }
    const uint32_t ad = (a2 << 16) | a1;
    for (int s = 24; s >= 0; s -= 8) z.push_back(uint8_t(ad >> s));
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    auto be32 = [&](uint32_t v) { uint8_t b[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)}; std::fwrite(b, 1, 4, f); };
    auto chunk = [&](const char* type, const uint8_t* d, size_t n) {
        be32(static_cast<uint32_t>(n));
        uint32_t c = 0xFFFFFFFFu;
        for (int i = 0; i < 4; ++i) c = crcTab[(c ^ uint8_t(type[i])) & 0xFF] ^ (c >> 8);
        for (size_t i = 0; i < n; ++i) c = crcTab[(c ^ d[i]) & 0xFF] ^ (c >> 8);
        std::fwrite(type, 1, 4, f);
        if (n) std::fwrite(d, 1, n, f);
        be32(c ^ 0xFFFFFFFFu);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::fwrite(sig, 1, 8, f);
    const uint8_t ihdr[13] = {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w),
                              uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h), 8, 2, 0, 0, 0};
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", z.data(), z.size());
    chunk("IEND", nullptr, 0);
    return std::fclose(f) == 0;
}

static std::vector<uint64_t> F9ParsePsHashes() {
    std::vector<uint64_t> out;
    const char* raw = std::getenv("MCLA_F9_PS_HASHES");
    if (!raw || !*raw) return out;
    const std::string env(raw);
    const auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; };
    for (size_t pos = 0; pos <= env.size() && out.size() < 8u;) {
        size_t end = env.find(',', pos);
        if (end == std::string::npos) end = env.size();
        size_t b = pos, e = end;
        pos = end + 1;
        while (b < e && ws(env[b])) ++b;
        while (e > b && ws(env[e - 1])) --e;
        if (e - b >= 2u && env[b] == '0' && (env[b + 1] == 'x' || env[b + 1] == 'X')) b += 2;
        if (b >= e || e - b > 16u) continue;
        uint64_t v = 0;
        bool ok = true;
        for (size_t i = b; i < e; ++i) {
            const char c = env[i];
            uint64_t d = 0;
            if (c >= '0' && c <= '9') d = static_cast<uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<uint64_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = static_cast<uint64_t>(c - 'A' + 10);
            else { ok = false; break; }
            v = (v << 4) | d;
        }
        if (!ok || v == 0) continue;
        if (std::find(out.begin(), out.end(), v) != out.end()) continue;
        out.push_back(v);
    }
    return out;
}

static bool F9PsConstantsEnabled() {
    static const bool s_on = MclaEnvFlagOn("MCLA_F9_PS_CONSTANTS");
    return s_on;
}

static const std::vector<uint64_t>& F9PsTargetList() {
    static const std::vector<uint64_t> s_list = F9ParsePsHashes();
    return s_list;
}

static bool F9PsSelected(uint64_t psProg) {
    if (psProg == 0) return false;
    const std::vector<uint64_t>& t = F9PsTargetList();
    return std::find(t.begin(), t.end(), psProg) != t.end();
}

static void F9PsBeFloat4(const uint8_t* be, float out[4]) {
    for (uint32_t c = 0; c < 4; ++c) {
        const uint8_t* p = be + c * 4;
        const uint32_t b = (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
        uint32_t le;
        std::memcpy(&le, &b, sizeof(le));
        std::memcpy(&out[c], &le, sizeof(out[c]));
    }
}

static int32_t F9PsConstCapture(const void* bank, uint32_t bankSize, uint64_t psProg, uint64_t psBank,
                                uint64_t seq, uint64_t cmd) {
    const uint8_t* be = static_cast<const uint8_t*>(bank);
    const size_t avail = (be && bankSize) ? std::min<size_t>(bankSize, renderer::kShaderConstantBankBytes) : 0u;
    float f[kF9PsConstRegs][4] = {};
    for (uint32_t r = 0; r < kF9PsConstRegs; ++r) {
        const size_t off = static_cast<size_t>(kF9PsConstReg[r]) * 16u;
        if (off + 16u <= avail) F9PsBeFloat4(be + off, f[r]);
    }
    const bool bankNull = (be == nullptr || bankSize == 0u);
    for (uint32_t i = 0; i < g_f9PsConstCount; ++i) {
        F9PsConst& e = g_f9PsConst[i];
        if (e.psProg != psProg || e.psBank != psBank || e.bankBytes != bankSize || e.bankNull != bankNull) continue;
        if (std::memcmp(e.f, f, sizeof(f)) != 0) continue;
        ++e.draws;
        e.lastSeq = seq;
        e.lastCmd = cmd;
        return static_cast<int32_t>(i);
    }
    if (g_f9PsConstCount >= kF9PsConstSnapCap) { ++g_f9PsConstOmitted; return -2; }
    F9PsConst& e = g_f9PsConst[g_f9PsConstCount];
    e = F9PsConst{};
    e.psProg = psProg;
    e.psBank = psBank;
    e.bankBytes = bankSize;
    e.bankNull = bankNull;
    e.truncated = static_cast<size_t>(bankSize) > renderer::kShaderConstantBankBytes;
    e.usableRegs = static_cast<uint32_t>(avail / 16u);
    e.draws = 1;
    e.firstSeq = e.lastSeq = seq;
    e.firstCmd = e.lastCmd = cmd;
    std::memcpy(e.f, f, sizeof(f));
    return static_cast<int32_t>(g_f9PsConstCount++);
}

static void F9UvDiagNote(F9Draw& d, const void* vsBank, uint32_t bankSize, uint64_t vsProg, uint64_t psProg,
                         const D3D12_VIEWPORT& vp) {
    d.uvC255Y = 0.0f;
    d.uvC255Bits = 0;
    d.uvFlags = 0;
    if (!F9PsConstantsEnabled() && !F9GarageT13Enabled()) return;
    if (vsProg != kF9UvDiagVs || psProg != kF9UvDiagPs) return;
    if ((!F9PsSelected(psProg) && !F9GarageT13Enabled()) || d.rtBase != 0x400u || d.samples != 1u) return;
    if (!(vp.Width > 0.0f) || !(vp.Height > 0.0f)) return;
    const uint8_t* be = static_cast<const uint8_t*>(vsBank);
    const size_t avail = (be && bankSize) ? std::min<size_t>(bankSize, renderer::kShaderConstantBankBytes) : 0u;
    const size_t off = static_cast<size_t>(kF9UvDiagReg) * 16u;
    uint32_t flags = kF9UvEligible;
    if (be == nullptr || bankSize == 0u) flags |= kF9UvBankNull;
    if (static_cast<size_t>(bankSize) > renderer::kShaderConstantBankBytes) flags |= kF9UvTruncated;
    if (off + 16u <= avail) {
        float f4[4];
        F9PsBeFloat4(be + off, f4);
        d.uvC255Y = f4[1];
        std::memcpy(&d.uvC255Bits, &d.uvC255Y, sizeof(d.uvC255Bits));
        if (std::isfinite(f4[1])) flags |= kF9UvYFinite;
    } else {
        flags |= kF9UvZeroFill;
    }
    d.uvFlags = static_cast<uint8_t>(flags);
}

static void F9T13ConstNote(F9Draw& d, const void* psBank, uint32_t bankSize, uint64_t vsProg, uint64_t psProg) {
    d.t13C63Z = 0.0f;
    d.t13C253Y = 0.0f;
    d.t13C253Z = 0.0f;
    d.t13Flags = 0;
    if (!F9GarageT13Enabled()) return;
    if (vsProg != kF9UvDiagVs || psProg != kF9UvDiagPs) return;
    if (d.rtBase != 0x400u || d.samples != 1u) return;
    uint8_t flags = kF9T13Pair;
    const uint8_t* be = static_cast<const uint8_t*>(psBank);
    if (be == nullptr || bankSize == 0u) {
        d.t13Flags = flags;
        return;
    }
    const size_t avail = std::min<size_t>(bankSize, renderer::kShaderConstantBankBytes);
    const size_t off63 = static_cast<size_t>(63u) * 16u;
    const size_t off253 = static_cast<size_t>(253u) * 16u;
    if (off63 + 16u > avail || off253 + 16u > avail) {
        d.t13Flags = flags;
        return;
    }
    float f63[4];
    float f253[4];
    F9PsBeFloat4(be + off63, f63);
    F9PsBeFloat4(be + off253, f253);
    d.t13C63Z = f63[2];
    d.t13C253Y = f253[1];
    d.t13C253Z = f253[2];
    flags |= static_cast<uint8_t>(kF9T13C63 | kF9T13C253);
    if (std::isfinite(d.t13C63Z) && std::isfinite(d.t13C253Y) && std::isfinite(d.t13C253Z))
        flags = static_cast<uint8_t>(flags | kF9T13Finite);
    d.t13Flags = flags;
}

static bool F9UvProject(const F9Draw& d, double& ndcX, double& ndcY, double& u, double& v,
                        uint32_t dimW, uint32_t dimH) {
    ndcX = ndcY = u = v = 0.0;
    if ((d.uvFlags & (kF9UvEligible | kF9UvYFinite)) != (kF9UvEligible | kF9UvYFinite)) return false;
    if ((d.uvFlags & (kF9UvBankNull | kF9UvZeroFill)) != 0u) return false;
    if (!(d.vp.Width > 0.0f) || !(d.vp.Height > 0.0f)) return false;
    const double w = static_cast<double>(d.vp.Width), h = static_cast<double>(d.vp.Height);
    const double cx = static_cast<double>(d.hx) + 0.5, cy = static_cast<double>(d.hy) + 0.5;
    ndcX = 2.0 * ((cx - static_cast<double>(d.vp.TopLeftX)) / w) - 1.0;
    ndcY = 1.0 - 2.0 * ((cy - static_cast<double>(d.vp.TopLeftY)) / h);
    const double s = static_cast<double>(d.uvC255Y);
    u = s * (ndcX + 1.0);
    v = s * (1.0 - ndcY);
    if (dimW != 0u && dimH != 0u) {
        constexpr double kF9GarageBias = 0.50146484375;
        u += kF9GarageBias / static_cast<double>(dimW);
        v += kF9GarageBias / static_cast<double>(dimH);
    }
    return std::isfinite(ndcX) && std::isfinite(ndcY) && std::isfinite(u) && std::isfinite(v);
}

void D3D12Backend::F9GarageT13Capture(ID3D12GraphicsCommandList* cl, F9Draw& d, const F9T13Bind& bind,
                                      ID3D12Resource* activeRt) {
    if (!F9GarageT13Enabled()) return;
    if (d.rtBase != 0x400u || d.samples != 1u) return;
    if ((d.uvFlags & (kF9UvEligible | kF9UvYFinite)) != (kF9UvEligible | kF9UvYFinite)) return;
    ++m_reflCensus.garageEligible;
    if (m_reflCensus.invalid != 0) return;
    const auto miss = [&](uint32_t status) { d.garageStatus = status; };
    d.garageStatus = 0;

    if (!cl || cl != m_commandList.Get() || !m_mainListOpen) {
        ++m_reflCensus.garageRejected;
        miss(kF9GarageStatusRejected);
        return;
    }
    if (!bind.present) {
        ++m_reflCensus.garageMissing;
        miss(kF9GarageStatusMissing);
        return;
    }
    if (bind.overwritten) {
        ++m_reflCensus.garageDuplicate;
        miss(kF9GarageStatusDuplicateT13);
        return;
    }
    if (bind.memoHit && !bind.res) {
        ++m_reflCensus.garageMemo;
        miss(kF9GarageStatusMemo);
        return;
    }
    if (!bind.resolved || !bind.res) {
        ++m_reflCensus.garageUnresolved;
        miss(kF9GarageStatusUnresolved);
        return;
    }
    if (!bind.tableCommitted || bind.tableClamped || bind.usedFallback ||
        bind.stagedSlot == UINT32_MAX) {
        ++m_reflCensus.garageNoTable;
        miss(kF9GarageStatusNoTable);
        return;
    }
    if ((activeRt && bind.res.Get() == activeRt) ||
        (m_activeRt && m_activeRt->res.Get() == bind.res.Get())) {
        ++m_reflCensus.garageHazard;
        miss(kF9GarageStatusHazard);
        return;
    }
    const auto reject = [&]() {
        ++m_reflCensus.garageRejected;
        miss(kF9GarageStatusRejected);
    };
    if (!m_device) { reject(); return; }
    const D3D12_RESOURCE_DESC rd = bind.res->GetDesc();
    const UINT rs = RenderScale();
    if (bind.isDepth || rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        rd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        rd.SampleDesc.Count != 1u || rd.DepthOrArraySize != 1u ||
        bind.logicalW != 1280u || bind.logicalH != 720u ||
        rd.Width != uint64_t(1280u) * rs || rd.Height != uint64_t(720u) * rs ||
        rd.MipLevels == 0u ||
        (rd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                     D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) != 0) {
        reject();
        return;
    }
    if (bind.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
        bind.srv.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        bind.srv.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING ||
        bind.srv.Texture2D.MostDetailedMip != 0u ||
        bind.srv.Texture2D.MipLevels != 1u ||
        bind.srv.Texture2D.PlaneSlice != 0u || bind.mipChain) {
        reject();
        return;
    }
    if (bind.stateBefore != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE &&
        bind.stateBefore != D3D12_RESOURCE_STATE_COMMON) {
        reject();
        return;
    }

    const uint32_t W = static_cast<uint32_t>(rd.Width);
    const uint32_t H = static_cast<uint32_t>(rd.Height);
    double ndcX = 0.0, ndcY = 0.0, u = 0.0, v = 0.0;
    if (!F9UvProject(d, ndcX, ndcY, u, v, W, H)) { reject(); return; }
    const double pxd = u * static_cast<double>(W) - 0.5;
    const double pyd = v * static_cast<double>(H) - 0.5;
    const bool inBounds = pxd >= 0.0 && pyd >= 0.0 &&
                          pxd < static_cast<double>(W) - 1.0 &&
                          pyd < static_cast<double>(H) - 1.0;
    if (!inBounds) {
        ++m_reflCensus.garageOob;
        miss(kF9GarageStatusOob);
        return;
    }
    const uint32_t x0 = static_cast<uint32_t>(pxd);
    const uint32_t y0 = static_cast<uint32_t>(pyd);

    for (F9GarageRec& r : m_reflCensus.garage) {
        if (!r.res || r.res.Get() != bind.res.Get() || r.writeOrder != bind.writeOrder ||
            r.resW != W || r.resH != H || r.px != x0 ||
            r.py != y0 || r.srvMap != bind.srv.Shader4ComponentMapping ||
            r.viewFmt != bind.srv.Format ||
            r.subresource != bind.srv.Texture2D.MostDetailedMip) continue;
        ++r.refs;
        r.lastDraw = d.seq;
        r.lastCommand = d.commandOrder;
        ++m_reflCensus.garageReused;
        ++m_reflCensus.garageDedup;
        d.garageSample = static_cast<int32_t>(&r - m_reflCensus.garage.data());
        miss(kF9GarageStatusDedup);
        return;
    }

    if (m_reflCensus.garage.size() >= kF9GarageMaxSamples) {
        ++m_reflCensus.garageCapped;
        miss(kF9GarageStatusCapped);
        return;
    }
    if (!ReflCensusEnsureReadback()) {
        ++m_reflCensus.garageReadbackFail;
        miss(kF9GarageStatusReadbackFail);
        return;
    }

    F9GarageRec r;
    r.status = kF9GarageStatusSampled;
    r.resolveKey = bind.resolveKey;
    r.writeOrder = bind.writeOrder;
    r.logicalW = bind.logicalW;
    r.logicalH = bind.logicalH;
    r.fromMipChain = bind.mipChain ? 1u : 0u;
    r.t13Entries = bind.entries;
    r.t13Overwritten = bind.overwritten ? 1u : 0u;
    r.present = m_presentedFrames;
    r.firstDraw = r.lastDraw = d.seq;
    r.firstCommand = r.lastCommand = d.commandOrder;
    r.refs = 1;
    r.res = bind.res.Get();
    r.srv = bind.srv;
    r.srvMap = bind.srv.Shader4ComponentMapping;
    r.resW = W;
    r.resH = H;
    r.resMips = rd.MipLevels;
    r.samples = rd.SampleDesc.Count;
    r.depthOrArray = rd.DepthOrArraySize;
    r.resFmt = rd.Format;
    r.viewFmt = bind.srv.Format;
    r.u = u;
    r.v = v;
    r.px = x0;
    r.py = y0;
    r.fracX = pxd - static_cast<double>(x0);
    r.fracY = pyd - static_cast<double>(y0);
    r.inBounds = 1;
    r.subresource = bind.srv.Texture2D.MostDetailedMip;
    r.stateBefore = bind.stateBefore;
    r.rbOffset = (F9GarageBaseSlot() + static_cast<uint32_t>(m_reflCensus.garage.size())) *
                 kReflCensusRecBytes;

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bind.res.Get();
    b.Transition.Subresource = r.subresource;
    b.Transition.StateBefore = r.stateBefore;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    for (uint32_t t = 0; t < 4u; ++t) {
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = m_reflCensus.rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = r.rbOffset + uint64_t(t) * kReflCensusTexelStride;
        dst.PlacedFootprint.Footprint.Format = rd.Format;
        dst.PlacedFootprint.Footprint.Width = 1;
        dst.PlacedFootprint.Footprint.Height = 1;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = kReflCensusTexelStride;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = bind.res.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = r.subresource;
        const uint32_t sx = r.px + (t & 1u);
        const uint32_t sy = r.py + (t >> 1);
        const D3D12_BOX box = {sx, sy, 0u, sx + 1u, sy + 1u, 1u};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
    d.garageSample = static_cast<int32_t>(m_reflCensus.garage.size());
    m_reflCensus.garage.push_back(std::move(r));
    ++m_reflCensus.garageSampled;
    miss(kF9GarageStatusSampled);
}

void D3D12Backend::F9Finalize(uint64_t fenceValue) {
    g_f9State.store(3);
    if (m_fence && m_fence->GetCompletedValue() < fenceValue) {
        HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (ev && SUCCEEDED(m_fence->SetEventOnCompletion(fenceValue, ev))) WaitForSingleObject(ev, 10000);
        if (ev) CloseHandle(ev);
    }
    std::vector<std::string> reflLines;
    std::string reflStatus;
    std::vector<std::string> shadowLines;
    std::vector<std::string> garageLines;
    std::string garageStatus;
    std::string shadowStatus;
    if (ReflCensusEnabled()) {
        ReflCensusPollRetained();
        const uint64_t completed = m_fence ? m_fence->GetCompletedValue() : UINT64_MAX;
        const bool fenceValid = m_fence && completed != UINT64_MAX && completed >= fenceValue;
        const size_t recCount = m_reflCensus.recs.size();
        const uint32_t invalid = m_reflCensus.invalid;
        const bool targeted = ReflCensusTargeted();
        if (recCount != 0 && invalid != 0) {
            reflStatus = fmt::format("status=inconclusive reason={} records={} mapped=0",
                                     ReflCensusInvalidName(invalid), recCount);
        } else if (recCount == 0) {
            const char* why = m_reflCensusSeen == 0 ? "target-base-never-reached-a-main-list-resolved-bind"
                                                    : "all-target-binds-rejected-by-validation";
            if (targeted) {
                if (m_reflCensusSeen == 0) {
                    why = "target-base-never-reached-a-main-list-resolved-bind";
                } else if (m_reflCensusResReject == 0 && m_reflCensusTupleMiss == 0 &&
                           m_reflCensusPsUnknown != 0) {
                    why = "target-base-binds-had-unknown-ps-program-hash";
                } else if (m_reflCensusResReject == 0) {
                    why = "target-base-binds-matched-no-verified-tuple";
                } else {
                    why = "verified-tuple-binds-rejected-by-resource-validation";
                }
            }
            reflStatus = fmt::format("status=no-records seen={} skipped={} retained={} flag=1 f9=armed reason={}",
                                     m_reflCensusSeen, m_reflCensusSkipped, m_reflCensusRetained.size(), why);
        } else if (!fenceValid) {
            reflStatus = fmt::format("status=inconclusive reason={} completed={} target={} records={} mapped=0",
                                     !m_fence ? "no-fence"
                                              : (completed == UINT64_MAX ? "device-removed" : "fence-incomplete"),
                                     completed, fenceValue, recCount);
        } else {
            void* rmap = nullptr;
            if (!m_reflCensus.rb || FAILED(m_reflCensus.rb->Map(0, nullptr, &rmap)) || !rmap) {
                reflStatus = fmt::format("status=inconclusive reason=map-failed completed={} records={} mapped=0",
                                         completed, recCount);
            } else {
                const uint8_t* base = static_cast<const uint8_t*>(rmap);
                for (const ReflCensusRec& r : m_reflCensus.recs) {
                    std::string vals;
                    for (uint32_t t = 0; t < kReflCensusTexels; ++t) {
                        if (!vals.empty()) vals += ' ';
                        vals += F9PixStr(r.viewFmt, base + r.rbOffset +
                                         static_cast<size_t>(t) * kReflCensusTexelStride);
                    }
                    reflLines.push_back(fmt::format(
                        "REFL-CENSUS base={:08X} ps={:016X} key={:08X} res={} {}x{} dxgi={} viewMip={} viewMips={} "
                        "map={:08X} gen={} sub={} resMips={} mipsrc={} ident={} seq={} slot={} staged={} state={} prio={} src={} "
                        "present={} draw={} cmd={} lastWrite={} resolves={} epoch={}/{} tuple={} texels=[{}]",
                        r.guestBase, r.psProgramHash, r.resolveKey, static_cast<const void*>(r.res.Get()), r.resW, r.resH,
                        static_cast<uint32_t>(r.viewFmt), r.viewMip, r.viewMips, r.srvMap, r.contentGen,
                        r.subresource, r.resMips,
                        r.fromMipChain ? "chain" : "base", r.identity, r.ordinal, r.shaderSlot, r.stagingSlot,
                        static_cast<uint32_t>(r.stateBefore), r.priority, r.source, r.present, r.drawOrder,
                        r.commandOrder, r.lastWriteOrder, r.resolves, r.pageEpoch, r.hasPageEpoch,
                        targeted ? "verified" : "unfiltered", vals));
                }
                const D3D12_RANGE wr = {0, 0};
                m_reflCensus.rb->Unmap(0, &wr);
                reflStatus = fmt::format("status=ok completed={} target={} records={} mapped=1 retained={}",
                                         completed, fenceValue, recCount, m_reflCensusRetained.size());
            }
        }
        if (ReflShadowEnabled()) {
            const bool hasShadow = m_reflCensus.hasShadow != 0;
            if (invalid != 0) {
                shadowStatus = fmt::format("status=inconclusive reason={} kind=shadow-depth records={} mapped=0",
                                           ReflCensusInvalidName(invalid), hasShadow ? 1 : 0);
            } else if (!hasShadow) {
                std::string reasons;
                for (uint32_t rr : m_reflShadowReasons) {
                    if (!reasons.empty()) reasons += ',';
                    reasons += ReflShadowRejectName(rr);
                }
                const char* why = m_reflShadowSeen == 0
                    ? "ps-slot-bind-never-reached-a-main-list-resolved-bind"
                    : "all-ps-slot-binds-rejected-by-resource-validation";
                shadowStatus = fmt::format(
                    "status=no-records kind=shadow-depth ps={:016X} slot={} seen={} eligible=0 rejected={} "
                    "dedup={} mapped=0 reason={} rejects={}",
                    kReflShadowPs, kReflShadowSlot, m_reflShadowSeen, m_reflShadowRejected,
                    m_reflShadowDedup, why, reasons.empty() ? std::string("none") : reasons);
            } else if (!fenceValid) {
                shadowStatus = fmt::format("status=inconclusive reason={} kind=shadow-depth records=1 mapped=0",
                                           !m_fence ? "no-fence"
                                                    : (completed == UINT64_MAX ? "device-removed" : "fence-incomplete"));
            } else {
                void* smap = nullptr;
                if (!m_reflCensus.rb || FAILED(m_reflCensus.rb->Map(0, nullptr, &smap)) || !smap) {
                    shadowStatus = fmt::format(
                        "status=inconclusive reason=map-failed kind=shadow-depth records=1 mapped=0");
                } else {
                    const ReflCensusRec& r = m_reflCensus.shadow;
                    const uint8_t* b8 = static_cast<const uint8_t*>(smap);
                    std::string vals;
                    for (uint32_t t = 0; t < kReflCensusTexels; ++t) {
                        if (!vals.empty()) vals += ' ';
                        vals += F9PixStr(r.viewFmt, b8 + r.rbOffset +
                                         static_cast<size_t>(t) * kReflCensusTexelStride);
                    }
                    shadowLines.push_back(fmt::format(
                        "REFL-CENSUS-SHADOW kind=shadow-depth base={:08X} ps={:016X} key={:08X} res={} "
                        "logical={}x{} scaled={}x{} dxgi={} viewMip={} viewMips={} sub={} resMips={} slot={} "
                        "staged={} state={} prio={} src={} present={} draw={} cmd={} lastWrite={} resolves={} "
                        "epoch={}/{} texels=[{}]",
                        r.guestBase, r.psProgramHash, r.resolveKey, static_cast<const void*>(r.res.Get()),
                        r.logicalW, r.logicalH, r.resW, r.resH, static_cast<uint32_t>(r.viewFmt),
                        r.viewMip, r.viewMips, r.subresource, r.resMips, r.shaderSlot, r.stagingSlot,
                        static_cast<uint32_t>(r.stateBefore), r.priority, r.source, r.present, r.drawOrder,
                        r.commandOrder, r.lastWriteOrder, r.resolves, r.pageEpoch, r.hasPageEpoch, vals));
                    const D3D12_RANGE wr = {0, 0};
                    m_reflCensus.rb->Unmap(0, &wr);
                    shadowStatus = fmt::format(
                        "status=ok kind=shadow-depth completed={} target={} records=1 eligible=1 rejected={} mapped=1",
                        completed, fenceValue, m_reflShadowRejected);
                }
            }
        }
        for (const std::string& line : reflLines) MCLA_LOG_ERROR("{}", line);
        for (const std::string& line : shadowLines) MCLA_LOG_ERROR("{}", line);
        if (!shadowStatus.empty())
            MCLA_LOG_WARN("REFL-CENSUS-SHADOW-SUMMARY present={} ps={:016X} slot={} seen={} eligible={} "
                          "rejected={} dedup={} evidence=prepared-eligible-bind-not-pixel-execution uv=not-proven {}",
                          m_presentedFrames, kReflShadowPs, kReflShadowSlot, m_reflShadowSeen,
                          m_reflShadowEligible, m_reflShadowRejected, m_reflShadowDedup, shadowStatus);
        if (targeted) {
            MCLA_LOG_ERROR("REFL-CENSUS-SUMMARY present={} mode=targeted tuples_verified={} binds_seen={} "
                           "tuple_miss={} ps_unknown={} res_reject={} dedup={} skipped={} "
                           "evidence=prepared-eligible-bind-not-pixel-execution uv=not-proven "
                           "cached_draw_paths=may-be-missed {}",
                           m_presentedFrames, kReflCensusTupleCount, m_reflCensusSeen,
                           m_reflCensusTupleMiss, m_reflCensusPsUnknown, m_reflCensusResReject,
                           m_reflCensusDedup, m_reflCensusSkipped, reflStatus);
        } else {
            MCLA_LOG_ERROR("REFL-CENSUS-SUMMARY present={} mode=default {}", m_presentedFrames, reflStatus);
        }
    }
    if (F9GarageT13Enabled()) {
        ReflCensusPollRetained();
        const uint64_t completed = m_fence ? m_fence->GetCompletedValue() : UINT64_MAX;
        const bool fenceValid = m_fence && completed != UINT64_MAX && completed >= fenceValue;
        const size_t gc = m_reflCensus.garage.size();
        std::string& status = garageStatus;
        if (m_reflCensus.invalid != 0) {
            status = fmt::format("status=inconclusive reason={} sampleRecords={} mapped=0",
                                 ReflCensusInvalidName(m_reflCensus.invalid), gc);
        } else if (gc == 0) {
            status = fmt::format("status=no-samples eligible={} reason={}",
                                 m_reflCensus.garageEligible,
                                 m_reflCensus.garageEligible == 0
                                     ? "pair-rt0x400-samples1-finite-c255y-never-coincided"
                                     : "eligible-draws-produced-no-copied-sample-see-draw-garageT13-status");
        } else if (!fenceValid) {
            status = fmt::format("status=inconclusive reason={} completed={} target={} sampleRecords={} mapped=0",
                                 !m_fence ? "no-fence"
                                          : (completed == UINT64_MAX ? "device-removed" : "fence-incomplete"),
                                 completed, fenceValue, gc);
        } else {
            void* gmap = nullptr;
            bool mapped = false;
            if (m_reflCensus.rb && SUCCEEDED(m_reflCensus.rb->Map(0, nullptr, &gmap)) && gmap) mapped = true;
            const uint8_t* gbase = mapped ? static_cast<const uint8_t*>(gmap) : nullptr;
            uint32_t texelRows = 0;
            for (const F9GarageRec& r : m_reflCensus.garage) {
                const uint32_t mapc[4] = {
                    static_cast<uint32_t>((r.srvMap >> 0) & 7u), static_cast<uint32_t>((r.srvMap >> 3) & 7u),
                    static_cast<uint32_t>((r.srvMap >> 6) & 7u), static_cast<uint32_t>((r.srvMap >> 9) & 7u)};
                std::string texels;
                if (mapped && r.status == kF9GarageStatusSampled && r.rbOffset != 0) {
                    for (uint32_t t = 0; t < 4u; ++t) {
                        if (!texels.empty()) texels += ' ';
                        texels += F9PixStr(r.viewFmt, gbase + r.rbOffset +
                                           static_cast<size_t>(t) * kReflCensusTexelStride);
                    }
                    ++texelRows;
                }
                const double pxd = r.u * static_cast<double>(r.resW) - 0.5;
                const double pyd = r.v * static_cast<double>(r.resH) - 0.5;
                const long long gx = static_cast<long long>(std::floor(pxd));
                const long long gy = static_cast<long long>(std::floor(pyd));
                const double w00 = r.inBounds != 0 ? (1.0 - r.fracX) * (1.0 - r.fracY) : 0.0;
                const double w10 = r.inBounds != 0 ? r.fracX * (1.0 - r.fracY) : 0.0;
                const double w01 = r.inBounds != 0 ? (1.0 - r.fracX) * r.fracY : 0.0;
                const double w11 = r.inBounds != 0 ? r.fracX * r.fracY : 0.0;
                garageLines.push_back(fmt::format("F9-GARAGE-T13 sample={} status={} t13entries={} overwritten={} res={} key={:08X} "
                               "write={} logical={}x{} res={}x{} dxgi={} viewFmt={} srvMap={:03X} srvC=({},{},{},{}) "
                               "mip0 chain={} state={} present={} firstDraw={} lastDraw={} refs={} "
                               "grid=({},{}) topLeft=({},{}) u={:.17g} v={:.17g} frac=({:.9g},{:.9g}) "
                               "weights=({:.9g},{:.9g},{:.9g},{:.9g}) samplePx=({:.9g},{:.9g}) texels=[{}]",
                               garageLines.size(), F9GarageStatusName(r.status), r.t13Entries, r.t13Overwritten,
                               static_cast<const void*>(r.res.Get()), r.resolveKey, r.writeOrder,
                               r.logicalW, r.logicalH, r.resW, r.resH, static_cast<uint32_t>(r.resFmt),
                               static_cast<uint32_t>(r.viewFmt), r.srvMap, mapc[0], mapc[1], mapc[2], mapc[3],
                               r.fromMipChain, static_cast<uint32_t>(r.stateBefore), r.present,
                               r.firstDraw, r.lastDraw, r.refs, gx, gy, r.px, r.py, r.u, r.v,
                               r.fracX, r.fracY, w00, w10, w01, w11, pxd, pyd, texels));
            }
            if (mapped) {
                const D3D12_RANGE wr = {0, 0};
                m_reflCensus.rb->Unmap(0, &wr);
            }
            const bool complete = mapped && texelRows == gc;
            status = fmt::format("status={} completed={} target={} sampleRecords={} mappedRows={} bufferMapped={} "
                                 "eligible={} memo={} missing={} duplicate={} unresolved={} noTable={} "
                                 "hazard={} rejected={} oob={} readbackFail={} dedup={} reused={} capped={}",
                                 complete ? "ok" : "inconclusive", completed, fenceValue, gc, texelRows,
                                 mapped ? 1u : 0u, m_reflCensus.garageEligible, m_reflCensus.garageMemo,
                                 m_reflCensus.garageMissing, m_reflCensus.garageDuplicate,
                                 m_reflCensus.garageUnresolved, m_reflCensus.garageNoTable,
                                 m_reflCensus.garageHazard, m_reflCensus.garageRejected,
                                 m_reflCensus.garageOob, m_reflCensus.garageReadbackFail,
                                 m_reflCensus.garageDedup, m_reflCensus.garageReused,
                                 m_reflCensus.garageCapped);
        }
        for (const std::string& line : garageLines) MCLA_LOG_ERROR("{}", line);
        MCLA_LOG_WARN("F9-GARAGE-T13-SUMMARY present={} vs={:016X} ps={:016X} t13={} cap={} "
                      "evidence=prepared-resolved-srv-not-gpu-filtering-or-execution uvOffsetApplied=1 "
                      "gpuFilterOrLodProven=0 {}",
                      m_presentedFrames, kF9UvDiagVs, kF9UvDiagPs, 13u, kF9GarageMaxSamples, status);
    }
    if (ReflCensusEnabled() || F9GarageT13Enabled()) {
        const uint64_t completed = m_fence ? m_fence->GetCompletedValue() : UINT64_MAX;
        const bool fenceValid = m_fence && completed != UINT64_MAX && completed >= fenceValue;
        const bool any = !m_reflCensus.recs.empty() || m_reflCensus.hasShadow != 0 ||
                         !m_reflCensus.garage.empty();
        if (fenceValid && (m_reflCensus.garage.empty() || m_reflCensus.invalid == 0)) {
            m_reflCensus = ReflCensusBatch{};
        } else if (any) {
            m_reflCensus.fence = fenceValue;
            ReflCensusRetainActive(fenceValue);
        }
    }
    char stamp[64];
    {
        const std::time_t t = std::time(nullptr);
        std::tm tmv{};
        localtime_s(&tmv, &t);
        std::strftime(stamp, sizeof stamp, "f9_%Y%m%d_%H%M%S", &tmv);
    }
    std::error_code ec;
    std::filesystem::create_directories("owner_reports", ec);
    const std::string stem = std::string("owner_reports/") + stamp;

    std::string pngNote = "not written: this frame had no guest-RT scan-out resolve (movie/clear/back-buffer frame)";
    if (m_f9FrameRb) {
        void* map = nullptr;
        const D3D12_RANGE r = {0, size_t(m_f9FrameFp.Footprint.RowPitch) * m_f9FrameFp.Footprint.Height};
        if (SUCCEEDED(m_f9FrameRb->Map(0, &r, &map)) && map) {
            const uint32_t w = m_f9FrameFp.Footprint.Width, h = m_f9FrameFp.Footprint.Height;
            const bool bgra = m_f9FrameFp.Footprint.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                              m_f9FrameFp.Footprint.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            std::vector<uint8_t> rgb(size_t(w) * h * 3);
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* s = static_cast<const uint8_t*>(map) + size_t(y) * m_f9FrameFp.Footprint.RowPitch;
                for (uint32_t x = 0; x < w; ++x) {
                    uint8_t* d = &rgb[(size_t(y) * w + x) * 3];
                    d[0] = s[x * 4 + (bgra ? 2 : 0)]; d[1] = s[x * 4 + 1]; d[2] = s[x * 4 + (bgra ? 0 : 2)];
                }
            }
            const int cx = int(g_f9BbX), cy = int(g_f9BbY);
            for (int k = -12; k <= 12; ++k) {
                if (k >= -2 && k <= 2) continue;
                const int pts[2][2] = {{cx + k, cy}, {cx, cy + k}};
                for (const auto& pt : pts) {
                    if (pt[0] < 0 || pt[1] < 0 || pt[0] >= int(w) || pt[1] >= int(h)) continue;
                    uint8_t* d = &rgb[(size_t(pt[1]) * w + pt[0]) * 3];
                    d[0] = 255; d[1] = 0; d[2] = 255;
                }
            }
            const D3D12_RANGE wr = {0, 0};
            m_f9FrameRb->Unmap(0, &wr);
            pngNote = F9WritePng(stem + ".png", w, h, rgb) ? stem + ".png" : std::string("write FAILED");
        }
        m_f9FrameRb.Reset();
    }

    const uint8_t* pix = nullptr;
    void* pmap = nullptr;
    if (m_f9PixRb && g_f9RbUsed && SUCCEEDED(m_f9PixRb->Map(0, nullptr, &pmap))) pix = static_cast<const uint8_t*>(pmap);
    uint32_t changed = 0;
    std::vector<bool> chg(g_f9Draws.size(), false);
    std::vector<std::string> before(g_f9Draws.size()), after(g_f9Draws.size());
    for (size_t i = 0; i < g_f9Draws.size(); ++i) {
        const F9Draw& d = g_f9Draws[i];
        if (!pix || d.rbSlot == UINT32_MAX) {
            before[i] = after[i] = d.samples > 1 ? "n/a(msaa)" : "n/a(readback cap)";
            continue;
        }
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = 1; rd.Height = 1; rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.Format = d.fmt; rd.SampleDesc.Count = 1;
        UINT64 rowBytes = 4;
        m_device->GetCopyableFootprints(&rd, 0, 1, 0, nullptr, nullptr, &rowBytes, nullptr);
        const uint8_t* b0 = pix + size_t(d.rbSlot) * kF9RbSlotBytes;
        const uint8_t* b1 = b0 + kF9RbSlotBytes;
        chg[i] = std::memcmp(b0, b1, std::min<size_t>(size_t(rowBytes), kF9RbSlotBytes)) != 0;
        changed += chg[i] ? 1u : 0u;
        before[i] = F9PixStr(d.fmt, b0); after[i] = F9PixStr(d.fmt, b1);
    }
    if (pmap) { const D3D12_RANGE wr = {0, 0}; m_f9PixRb->Unmap(0, &wr); }

    std::vector<uint64_t> top;
    for (int pass = 0; pass < 2 && top.size() < 3; ++pass)
        for (size_t i = g_f9Draws.size(); i-- > 0 && top.size() < 3;) {
            const uint64_t ph = g_f9Draws[i].psHash;
            if ((pass == 0 && !chg[i]) || !ph || std::find(top.begin(), top.end(), ph) != top.end()) continue;
            top.push_back(ph);
        }

    const char* f9PsEnv = std::getenv("MCLA_F9_PS_HASHES");
    const std::vector<uint64_t> psTargets = (f9PsEnv && *f9PsEnv) ? F9ParsePsHashes() : std::vector<uint64_t>();
    std::vector<uint64_t> psWanted = top;
    for (uint64_t ph : psTargets)
        if (std::find(psWanted.begin(), psWanted.end(), ph) == psWanted.end()) psWanted.push_back(ph);
    std::unordered_map<uint64_t, std::string> psStatus;
    uint32_t hlslWritten = 0;
    {
        std::lock_guard<std::mutex> lk(g_f9HlslMu);
        for (uint64_t ph : psWanted) {
            const auto it = g_f9Hlsl.find(ph);
            if (it == g_f9Hlsl.end()) { psStatus[ph] = "absent (no HLSL captured for this hash)"; continue; }
            uint32_t source = 0;
            for (const auto& text : it->second) {
                ++source;
                const auto fn = source == 1 ? fmt::format("{}_ps_{:016X}.hlsl", stem, ph)
                                            : fmt::format("{}_ps_{:016X}_v{}.hlsl", stem, ph, source);
                std::FILE* hf = std::fopen(fn.c_str(), "wb");
                bool ok = false;
                if (hf) {
                    const bool wrote = std::fwrite(text.data(), 1, text.size(), hf) == text.size();
                    ok = std::fclose(hf) == 0 && wrote;
                }
                if (ok) ++hlslWritten;
                psStatus[ph] += fmt::format(" psSource={} {} {}", source, ok ? "dumped" : "write FAILED", fn);
            }
        }
        g_f9Hlsl.clear();
        g_f9SourceCount = 0;
    }

    if (std::FILE* f = std::fopen((stem + ".txt").c_str(), "wb")) {
        std::vector<size_t> uvRows;
        size_t uvEligible = 0;
        if (F9PsConstantsEnabled()) {
            for (size_t i = 0; i < g_f9Draws.size(); ++i) {
                if (!(g_f9Draws[i].uvFlags & kF9UvEligible)) continue;
                ++uvEligible;
                if (chg[i] && uvRows.size() < kF9UvDiagReportCap) uvRows.push_back(i);
            }
            for (size_t i = g_f9Draws.size(); i-- > 0 && uvRows.size() < kF9UvDiagReportCap;)
                if ((g_f9Draws[i].uvFlags & kF9UvEligible) && !chg[i]) uvRows.push_back(i);
        }

        static const char* kFac[17] = {"ZERO", "ONE", "?2", "?3", "SRC_COLOR", "INV_SRC_COLOR", "SRC_ALPHA", "INV_SRC_ALPHA",
                                       "DST_COLOR", "INV_DST_COLOR", "DST_ALPHA", "INV_DST_ALPHA", "CONST_COLOR",
                                       "INV_CONST_COLOR", "CONST_ALPHA", "INV_CONST_ALPHA", "SRC_ALPHA_SAT"};
        static const char* kOp[8] = {"ADD", "SUB", "MIN", "MAX", "REVSUB", "?5", "?6", "?7"};
        static const char* kCmp[8] = {"NEVER", "LESS", "EQUAL", "LEQUAL", "GREATER", "NOTEQUAL", "GEQUAL", "ALWAYS"};
        auto fac = [&](uint32_t v) { return (v & 31u) < 17u ? kFac[v & 31u] : "?"; };
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        SYSTEMTIME st{};
        if (GetFileAttributesExA(exe, GetFileExInfoStandard, &fad)) FileTimeToSystemTime(&fad.ftLastWriteTime, &st);
        std::fprintf(f, "F9 PIXEL PROBE %s\n", stamp);
        std::fprintf(f, "build: exe=%s exeMtimeUTC=%04u-%02u-%02u %02u:%02u:%02u compiled=%s %s\n", exe, st.wYear, st.wMonth,
                     st.wDay, st.wHour, st.wMinute, st.wSecond, __DATE__, __TIME__);
        std::fprintf(f, "cursor: windowUV=(%.4f,%.4f) backbuffer=(%d,%d) of %ux%u pictureUV=(%.4f,%.4f) guestRt=%ux%u renderScale=%u present=%llu\n",
                     g_f9ReqU.load(), g_f9ReqV.load(), int(g_f9BbX), int(g_f9BbY), m_swapW, m_swapH, g_f9U, g_f9V,
                     m_guestRtW, m_guestRtH, RenderScale(), static_cast<unsigned long long>(m_presentedFrames));
        std::fprintf(f, "png: %s\n", pngNote.c_str());
        std::fprintf(f, "env:");
        if (char* env = GetEnvironmentStringsA()) {
            for (const char* e = env; *e; e += std::strlen(e) + 1)
                if (std::strncmp(e, "MCLA_", 5) == 0) std::fprintf(f, " %s", e);
            FreeEnvironmentStringsA(env);
        }
        std::fprintf(f, "\n\ndraws whose viewport+scissor contain the pixel: %zu; changed its RT0 texel: %u; "
                        "readback slots used %u/%u\n", g_f9Draws.size(), changed, g_f9RbUsed, kF9RbSlots);
        std::fprintf(f, "Order = submission order, newest LAST. cmd = guest command order (0 if unavailable); "
                        "seq = host draw counter. px = the texel probed in THAT draw's RT (offscreen RTs use the "
                        "picture fraction, or the viewport fraction with MCLA_F9_VPFRAC=1). "
                        "changed=0: depth/stencil/alpha rejected it, it did not cover the "
                        "texel, or it wrote the same value. Blend constant factor: never applied (PSOs with constant "
                        "factors are refused, PC-BLEND-CONSTANT). Clears are omitted. Resolve events are marked "
                        "prim=0xFF and have no before/after sample. VS/PS = translated "
                        "program hash (MCLA_DUMP_VS_HASH / MCLA_DUMP_PS_HASH); psBank = PS constant-bank hash (PIXPROBE psHash). "
                        "sign letters per component: U unsigned, S signed, B unsigned-biased, G gamma.\n");
        if (F9GarageT13Enabled())
            std::fputs("t13branch: CPU float32 prediction from this draw's PS constants. "
                       "E43C50A42D2C48F3 DXIL instruction %189 bypasses the t13.g multiplier when "
                       "(c63.z-c253.y) < c253.z. The sample id joins the raw taps below. "
                       "s13table reports sampler-table provenance (owner block vs bound heap and root "
                       "table handle) for this draw; s13eff adds the created slot-13 descriptor filter/"
                       "address and its recorded route. GPU branch execution and the filtered value stay "
                       "unverified.\n\n", f);
        for (size_t i = 0; i < g_f9Draws.size(); ++i) {
            const F9Draw& d = g_f9Draws[i];
            const uint32_t bc = d.blend, dc = d.depth;
            char pcr[40] = {};
            if (d.psConst >= 0) std::snprintf(pcr, sizeof pcr, " psConstRow=#%d", static_cast<int>(d.psConst));
            else if (d.psConst == -2) std::snprintf(pcr, sizeof pcr, " psConstRow=omitted");
            char uvr[40] = {};
            if (d.uvFlags & kF9UvEligible) {
                if (std::find(uvRows.begin(), uvRows.end(), i) != uvRows.end())
                    std::snprintf(uvr, sizeof uvr, " uvDiagRow=#%zu", i);
                else
                    std::snprintf(uvr, sizeof uvr, " uvDiagRow=omitted");
            }
            char gar[72] = {};
            if (d.garageSample >= 0)
                std::snprintf(gar, sizeof gar, " garageT13=%s garageSample=%d",
                              F9GarageStatusName(d.garageStatus), static_cast<int>(d.garageSample));
            else if (d.garageStatus != 0)
                std::snprintf(gar, sizeof gar, " garageT13=%s", F9GarageStatusName(d.garageStatus));
            std::fprintf(f, "#%zu seq=%llu changed=%d prim=0x%02X %s=%u VS=%016llX PS=%016llX psBank=%016llX vsBank=%016llX"
                            " vbKey=%016llX cachedIbGpu=%llX ibBytes=%u ifmt=%u stride=%u startIdx=%u baseVtx=%d cmd=%llu%s%s%s psSource=%u\n", i,
                         static_cast<unsigned long long>(d.seq), chg[i] ? 1 : 0, d.prim, d.indexed ? "indices" : "verts", d.verts,
                         static_cast<unsigned long long>(d.vsHash), static_cast<unsigned long long>(d.psHash),
                         static_cast<unsigned long long>(d.psBank), static_cast<unsigned long long>(d.vsBank),
                         static_cast<unsigned long long>(d.vbKey), static_cast<unsigned long long>(d.cachedIbGpu),
                         d.ibBytes, d.ifmt, d.vstride, d.startIdx, d.baseVtx,
                         static_cast<unsigned long long>(d.commandOrder), pcr, uvr, gar, d.psSource);
            std::fprintf(f, "    rt: %s base=%08X dxgi=%u %ux%u msaa=%u px=(%u,%u) vp=(%.0f,%.0f %.0fx%.0f) scissor=(%ld,%ld)-(%ld,%ld)\n",
                         d.guestRt ? "guest" : "backbuffer", d.rtBase, static_cast<uint32_t>(d.fmt), d.rtW, d.rtH, d.samples,
                         d.hx, d.hy, d.vp.TopLeftX, d.vp.TopLeftY, d.vp.Width, d.vp.Height,
                         d.sc.left, d.sc.top, d.sc.right, d.sc.bottom);
            std::fprintf(f, "    depth: RB_DEPTHCONTROL=%08X dsv=%d stencil=%u z=%u zwrite=%u zfunc=%s stencilRef=%u\n",
                         dc, d.hasDsv ? 1 : 0, dc & 1u, (dc >> 1) & 1u, (dc >> 2) & 1u, kCmp[(dc >> 4) & 7u], d.stencilRef);
            std::fprintf(f, "    blend: RB_BLENDCONTROL0=%08X enable=%d color=%s %s %s alpha=%s %s %s writeMask(RT0)=%X%s%s%s%s\n",
                         bc, bc != 0x00010001u ? 1 : 0, fac(bc), kOp[(bc >> 5) & 7u], fac(bc >> 8), fac(bc >> 16),
                         kOp[(bc >> 21) & 7u], fac(bc >> 24), d.mask & 0xFu, (d.mask & 1u) ? " R" : "",
                         (d.mask & 2u) ? " G" : "", (d.mask & 4u) ? " B" : "", (d.mask & 8u) ? " A" : "");
            std::fprintf(f, "    pixel: before=%s after=%s\n", before[i].c_str(), after[i].c_str());
            std::fprintf(f, "    textures:%s\n", d.tex.empty() ? " none" : d.tex.c_str());
            if (d.shadow.slotSeen != 0) {
                const char* bsrc = d.shadow.state == kF9ShadowProdMemo ? "memo-verified-reuse"
                                 : (d.shadow.state == kF9ShadowProdResolved ? "bind-resolved" : "none");
                char chn[16] = {};
                if (d.shadow.chainKey != UINT32_MAX) std::snprintf(chn, sizeof chn, "%08X", d.shadow.chainKey);
                else std::snprintf(chn, sizeof chn, "none");
                std::fprintf(f, "    t15producer: bindRecord=%s key=%08X lastWrite=%llu chainKey=%s chainOrder=%llu "
                                "note=%s\n",
                             bsrc, d.shadow.resolveKey,
                             static_cast<unsigned long long>(d.shadow.writeOrder), chn,
                             static_cast<unsigned long long>(d.shadow.chainOrder),
                             d.shadow.state == kF9ShadowProdAbsent
                                 ? "no unambiguous resolved producer recorded for this draw"
                                 : "resolved record this draw's t15 bind placed in the SRV table, not a texel sample; "
                                   "lastWrite joins a DEPTH-RESOLVE row's cmd, or names the previous writer when that "
                                   "resolve was skipped");
                {
                    uint32_t s15Layer = 0, s15Filter = 0, s15AddrU = 0, s15AddrV = 0;
                    const uint32_t s15Block = d.smp.ownerBase % kSamplerBlockSize == 0u
                        ? static_cast<uint32_t>(d.smp.ownerBase / kSamplerBlockSize) : 0u;
                    const bool s15Rec = d.smp.s15Rec != 0u && d.smp.ownerHeapIndex < kSamplerHeapCount &&
                        F9S15Unpack(d.smp.s15Rec, d.smp.ownerHeapIndex, s15Block, s15Layer, s15Filter,
                                    s15AddrU, s15AddrV);
                    const bool s15Confirmed = s15Rec &&
                        (d.smp.flags & (kF9SmpHeapMatch | kF9SmpRootMatch)) ==
                        (kF9SmpHeapMatch | kF9SmpRootMatch) &&
                        d.smp.rootTable != 0u && d.smp.rootTable == d.smp.ownerHandle;
                    if (d.smp.ownerHeapIndex < kSamplerHeapCount)
                        std::fprintf(f, "    s15eff: state=%s recorded=%d confirmed=%d slot=%u heap=%u block=%u",
                                     F9S13StateName(d.smp.s15State), s15Rec ? 1 : 0, s15Confirmed ? 1 : 0,
                                     kF9S15Slot, d.smp.ownerHeapIndex, s15Block);
                    else
                        std::fprintf(f, "    s15eff: state=%s recorded=0 confirmed=0 slot=%u heap=none block=none",
                                     F9S13StateName(d.smp.s15State), kF9S15Slot);
                    if (s15Confirmed)
                        std::fprintf(f, " layer=%s filter=0x%X(%s) addressU=%s addressV=%s slotHandle=%llX bounds=ok\n",
                                     F9S13LayerName(s15Layer), s15Filter, F9S13FilterName(s15Filter),
                                     F9S13AddressName(s15AddrU), F9S13AddressName(s15AddrV),
                                     static_cast<unsigned long long>(d.smp.ownerHandle +
                                         static_cast<uint64_t>(kF9S15Slot) * d.smp.ownerDescSize));
                    else
                        std::fprintf(f, " layer=unknown filter=unknown addressU=unknown addressV=unknown "
                                        "slotHandle=none bounds=%s\n",
                                     d.smp.s15State == kF9S13OwnerUnconfirmed
                                         ? "recorded-but-owner-unconfirmed" : "absent");
                }
            }
            if (F9GarageT13Enabled() && (d.t13Flags & kF9T13Pair) != 0u) {
                const bool finite = (d.t13Flags & (kF9T13C63 | kF9T13C253 | kF9T13Finite)) ==
                                    (kF9T13C63 | kF9T13C253 | kF9T13Finite);
                const char* consts = finite ? "finite"
                                            : (((d.t13Flags & kF9T13C63) != 0u) ? "nonfinite"
                                                                                : "absent-or-short-bank");
                const float lhs = finite ? d.t13C63Z - d.t13C253Y : 0.0f;
                const bool predictable = finite && std::isfinite(lhs) &&
                    std::fpclassify(d.t13C63Z) != FP_SUBNORMAL &&
                    std::fpclassify(d.t13C253Y) != FP_SUBNORMAL &&
                    std::fpclassify(d.t13C253Z) != FP_SUBNORMAL &&
                    std::fpclassify(lhs) != FP_SUBNORMAL;
                const char* pred = "unknown";
                if (predictable) pred = lhs < d.t13C253Z ? "t13-bypassed" : "t13-contributes";
                const F9SmpVerdict smpV = F9SmpClassify(d.smp);
                std::fprintf(f, "    t13branch: sample=%d garageT13=%s consts=%s c63.z=%.9g c253.y=%.9g c253.z=%.9g "
                                "lhsCmp=%.9g pred=%s evidence=cpu-consts-only predConfidence=branch-static-values-"
                                "snapshot srvSlot=t13(bank13) s13Sampler=%s s13SamplerWhy=%s "
                                "dxil=E43C50A42D2C48F3_473977AEDCF67608.dxil.txt:325\n",
                             static_cast<int>(d.garageSample),
                             d.garageStatus != 0 ? F9GarageStatusName(d.garageStatus) : "none", consts,
                             static_cast<double>(d.t13C63Z), static_cast<double>(d.t13C253Y),
                             static_cast<double>(d.t13C253Z),
                             static_cast<double>(lhs), pred, smpV.sampler, smpV.why);
                std::fprintf(f, "    s13table: source=%s flags=0x%03X internOk=%d neutralFallback=%d heapMatch=%d "
                                "rootMatch=%d singleRootSig=%d ownerHeapIdx=%u ownerBase=%llu ownerHandle=%llX "
                                "rootTable=%llX ownerHeap=%llX boundHeap=%llX note=%s\n",
                             F9SmpSourceName(d.smp), static_cast<unsigned>(d.smp.flags),
                             (d.smp.flags & kF9SmpInternOk) != 0u ? 1 : 0,
                             (d.smp.flags & kF9SmpNeutral) != 0u ? 1 : 0,
                             (d.smp.flags & kF9SmpHeapMatch) != 0u ? 1 : 0,
                             (d.smp.flags & kF9SmpRootMatch) != 0u ? 1 : 0,
                             (d.smp.flags & kF9SmpSingleRoot) != 0u ? 1 : 0,
                             d.smp.ownerHeapIndex,
                             static_cast<unsigned long long>(d.smp.ownerBase),
                             static_cast<unsigned long long>(d.smp.ownerHandle),
                             static_cast<unsigned long long>(d.smp.rootTable),
                             static_cast<unsigned long long>(d.smp.ownerHeap),
                             static_cast<unsigned long long>(d.smp.boundHeap),
                             "descriptor13-of-owner-block; heap/root identity from this draw's "
                             "legacy bind; created s13 descriptor recorded in s13eff, filtered value not claimed");
                {
                    uint32_t s13Layer = 0, s13Filter = 0, s13AddrU = 0, s13AddrV = 0;
                    const uint32_t s13Block = d.smp.ownerBase % kSamplerBlockSize == 0u
                        ? static_cast<uint32_t>(d.smp.ownerBase / kSamplerBlockSize) : 0u;
                    const bool s13Rec = d.smp.s13Rec != 0u && d.smp.ownerHeapIndex < kSamplerHeapCount &&
                        F9S13Unpack(d.smp.s13Rec, d.smp.ownerHeapIndex, s13Block, s13Layer, s13Filter,
                                    s13AddrU, s13AddrV);
                    if (d.smp.ownerHeapIndex < kSamplerHeapCount)
                        std::fprintf(f, "    s13eff: state=%s recorded=%d slot=%u heap=%u block=%u",
                                     F9S13StateName(d.smp.s13State),
                                     s13Rec ? 1 : 0, kF9S13Slot, d.smp.ownerHeapIndex, s13Block);
                    else
                        std::fprintf(f, "    s13eff: state=%s recorded=0 slot=%u heap=none block=none",
                                     F9S13StateName(d.smp.s13State), kF9S13Slot);
                    if (s13Rec)
                        std::fprintf(f, " layer=%s filter=0x%X(%s) addressU=%s addressV=%s bounds=ok\n",
                                     F9S13LayerName(s13Layer), s13Filter, F9S13FilterName(s13Filter),
                                     F9S13AddressName(s13AddrU), F9S13AddressName(s13AddrV));
                    else
                        std::fprintf(f, " layer=unknown filter=unknown addressU=unknown addressV=unknown "
                                        "bounds=unverified\n");
                    std::fprintf(f, "    s13effNote: s13 descriptor recorded at CreateSampler for the owner block; "
                                    "confirmed only with heapMatch+rootMatch. Not a filtered texel, not GPU "
                                    "sampling proof; path names this draw's intern/cache route.\n");
                }
            }
        }
        std::fprintf(f, "\nclears touching guest RT base=0400 this F9 frame (requested colour, not readback; omitted "
                        "from the draw list above, not from this report; cap %u):\n", kF9ClearNoteCap);
        std::fprintf(f, "  note: targetGuest = target dimensions in guest pixels; rectHost and every rect coordinate "
                        "below are host pixels after render scale; pktSeq is the clear packet sequence, cmdOrder "
                        "uses the draw-list cmd ordering domain (0 if unavailable).\n");
        if (g_f9ClearNoteCount == 0) std::fprintf(f, "  none\n");
        for (uint32_t i = 0; i < g_f9ClearNoteCount; ++i) {
            const F9ClearNote& n = g_f9ClearNotes[i];
            std::fprintf(f, "  #%u %s base=%08X targetGuest=%ux%u drawSeq=%llu f9Events=%llu pktSeq=%u cmdOrder=%llu rectsHost=%u",
                         i, n.resolveClear ? "resolve" : "direct", n.base, n.targetW, n.targetH,
                         static_cast<unsigned long long>(n.drawSeq), static_cast<unsigned long long>(n.f9Events),
                         n.commandSeq, static_cast<unsigned long long>(n.commandOrder), n.rectCount);
            if (n.rectCount == 0) std::fprintf(f, " full");
            for (uint32_t r = 0; r < n.rectCount; ++r)
                std::fprintf(f, " (%ld,%ld)-(%ld,%ld)", static_cast<long>(n.rect[r].left), static_cast<long>(n.rect[r].top),
                             static_cast<long>(n.rect[r].right), static_cast<long>(n.rect[r].bottom));
            std::fprintf(f, " rgba=(%.9g,%.9g,%.9g,%.9g)\n", n.rgba[0], n.rgba[1], n.rgba[2], n.rgba[3]);
        }
        if (g_f9ClearNoteDropped != 0) std::fprintf(f, "  dropped=%u\n", g_f9ClearNoteDropped);
        std::fprintf(f, "\ntop PS (HLSL dumped):");
        for (uint64_t ph : top) std::fprintf(f, " %016llX", static_cast<unsigned long long>(ph));
        std::fprintf(f, "\n");
        if (f9PsEnv && *f9PsEnv) {
            std::fprintf(f, "\ntarget PS (MCLA_F9_PS_HASHES; opt-in comma list of up to 8 exact nonzero 64-bit hex "
                            "hashes, optional 0x and whitespace, invalid or duplicate items skipped):\n");
            if (psTargets.empty()) std::fprintf(f, "  none (no valid nonzero hash parsed)\n");
            for (uint64_t ph : psTargets)
                std::fprintf(f, "  %016llX %s\n", static_cast<unsigned long long>(ph), psStatus[ph].c_str());
        }
        if (!reflStatus.empty()) {
            std::fprintf(f, "\nreflection-resource census (MCLA_REFL_CENSUS=1 with F9 armed; copy recorded at the "
                            "resolved-texture bind on the main list, StateBefore = the tracked state, mapped only "
                            "after completed >= this frame's fence)\nmode=%s %s\n",
                         ReflCensusTargeted() ? "targeted" : "default", reflStatus.c_str());
            if (ReflCensusTargeted()) {
                std::fprintf(f, "targeted bind counts: candidates=%llu tupleMiss=%llu psUnknown=%llu "
                                "resourceReject=%llu dedup=%llu; cached draw paths may be missed\n",
                             static_cast<unsigned long long>(m_reflCensusSeen),
                             static_cast<unsigned long long>(m_reflCensusTupleMiss),
                             static_cast<unsigned long long>(m_reflCensusPsUnknown),
                             static_cast<unsigned long long>(m_reflCensusResReject),
                             static_cast<unsigned long long>(m_reflCensusDedup));
            }
            if (!reflLines.empty()) {
                std::fprintf(f, "note: first eligible main-list bind per physical resource identity and guest base "
                                "(also PS and slot in targeted mode; up to 3 records per base, 8 total); values are raw mip0 texels "
                                "(subresource 0) read after the frame fence, not a sample of the shader's UV at the "
                                "F9 scene pixel. Use nonzero cmd, PS, slot and base to correlate with draw entries. "
                                "Nonzero lastWrite can identify a listed resolve when cmd and destination match. "
                                "A later bind of an already-recorded identity is not re-sampled.\n");
                for (const std::string& line : reflLines) std::fprintf(f, "%s\n", line.c_str());
            }
        }
        if (!shadowStatus.empty()) {
            std::fprintf(f, "\nshadow-depth input census (opt-in MCLA_F9_SHADOW_INPUT=1 with MCLA_REFL_CENSUS=1 and "
                            "F9 armed; one record for the prepared resolved bind of PS %016llX at shader slot t%u "
                            "only, copied on the main list with the same readback buffer, fence and 9-texel grid; "
                            "the guest base is observed per bind and never hardcoded)\nmode=shadow-depth %s\n",
                         static_cast<unsigned long long>(kReflShadowPs), kReflShadowSlot, shadowStatus.c_str());
            std::fputs("s15eff reports the created sampler only when the owner heap and root-table handle "
                       "match this draw's bound sampler table. Neutral layers are host-created fill. "
                       "The descriptor alone cannot identify the filtered texel or shader branch.\n", f);
            std::fprintf(f, "shadow counts: candidates=%llu eligible=%llu rejected=%llu dedup=%llu\n",
                         static_cast<unsigned long long>(m_reflShadowSeen),
                         static_cast<unsigned long long>(m_reflShadowEligible),
                         static_cast<unsigned long long>(m_reflShadowRejected),
                         static_cast<unsigned long long>(m_reflShadowDedup));
            if (!shadowLines.empty()) {
                std::fprintf(f, "note: first eligible prepared bind, not an exact UV sample and not proof of "
                                "pixel execution; values are raw logical mip0 texels of the R32_FLOAT depth "
                                "mirror after the frame fence, scaled dimensions shown beside the logical ones.\n");
                for (const std::string& line : shadowLines) std::fprintf(f, "%s\n", line.c_str());
            }
        }
        if (!garageStatus.empty()) {
            std::fprintf(f, "\nF9 garage t13 raw mip0 neighbours (TL TR BL BR; join garageSample to sample):\n%s\n",
                         garageStatus.c_str());
            for (const std::string& line : garageLines) std::fprintf(f, "%s\n", line.c_str());
        }
        if (F9PsConstantsEnabled()) {
            const std::vector<uint64_t>& f9ConstTargets = F9PsTargetList();
            std::fprintf(f, "\nPS constant-bank excerpt (opt-in MCLA_F9_PS_CONSTANTS=1 with F9 armed): CPU input-derived "
                            "from desc.guestPsConstBytes at the F9 draw (host floats plus the raw bits they were "
                            "decoded into), NOT a GPU readback of what the shader read. Scope: PS in "
                            "MCLA_F9_PS_HASHES, actual guest world RT base=0400, pixel inside that draw's viewport "
                            "and scissor. One entry per distinct (PS, psBank, selected bits, bank length/null) "
                            "snapshot, cap %u; an entry is never overwritten, so a repeated pair whose selected "
                            "constants differ gets its own entry and every entry still matches the draws it was "
                            "captured from. Join each draw line by psConstRow=#N (absent = not a selected-pixel RT0 "
                            "draw; psConstRow=omitted = snapshot cap full), and by PS + psBank + cmd for the first "
                            "and last qualifying draw of the entry. Packing matches PackXenosConstantBank (whole "
                            "float4, big-endian guest words to host bits); a register past a short or absent bank "
                            "reads as zero-fill. Constants alone never prove which branch or pixel the shader "
                            "executed.\n",
                         kF9PsConstSnapCap);
            std::fprintf(f, "  selected PS:");
            if (f9ConstTargets.empty()) std::fprintf(f, " none (MCLA_F9_PS_HASHES unset or had no valid nonzero hash)");
            for (uint64_t h : f9ConstTargets) std::fprintf(f, " %016llX", static_cast<unsigned long long>(h));
            std::fprintf(f, "\n");
            std::fprintf(f, "  registers:");
            for (uint32_t r = 0; r < kF9PsConstRegs; ++r) std::fprintf(f, " c%u", kF9PsConstReg[r]);
            std::fprintf(f, "\n");
            if (g_f9PsConstCount == 0) std::fprintf(f, "  none qualifying in this F9 frame\n");
            for (uint32_t i = 0; i < g_f9PsConstCount; ++i) {
                const F9PsConst& e = g_f9PsConst[i];
                std::fprintf(f, "  #%u PS=%016llX psBank=%016llX bankBytes=%u bankNull=%d truncated=%d usableRegs=%u "
                                "draws=%u firstSeq=%llu lastSeq=%llu firstCmd=%llu lastCmd=%llu\n",
                             i, static_cast<unsigned long long>(e.psProg), static_cast<unsigned long long>(e.psBank),
                             e.bankBytes, e.bankNull ? 1 : 0, e.truncated ? 1 : 0, e.usableRegs, e.draws,
                             static_cast<unsigned long long>(e.firstSeq), static_cast<unsigned long long>(e.lastSeq),
                             static_cast<unsigned long long>(e.firstCmd), static_cast<unsigned long long>(e.lastCmd));
                for (uint32_t r = 0; r < kF9PsConstRegs; ++r) {
                    const float* v = e.f[r];
                    uint32_t bits[4];
                    for (uint32_t c = 0; c < 4; ++c) std::memcpy(&bits[c], &v[c], sizeof(bits[c]));
                    std::fprintf(f, "    c%u f=(%.9g,%.9g,%.9g,%.9g) bits=(%08X,%08X,%08X,%08X)%s\n",
                                 kF9PsConstReg[r], v[0], v[1], v[2], v[3], bits[0], bits[1], bits[2], bits[3],
                                 kF9PsConstReg[r] < e.usableRegs ? "" : " zero-fill");
                }
            }
            if (g_f9PsConstOmitted != 0)
                std::fprintf(f, "  omitted=%u draws of snapshots past the %u-snapshot cap (not excerpted)\n",
                             g_f9PsConstOmitted, kF9PsConstSnapCap);
            std::fprintf(f, "\nVS/PS projected-UV diagnostic (opt-in MCLA_F9_PS_CONSTANTS=1 plus MCLA_F9_PS_HASHES selecting "
                            "%016llX, F9 armed): exact pair VS=%016llX PS=%016llX, guest world RT base=0400, samples=1, and the "
                            "probe pixel inside that draw's viewport and scissor. CPU input-derived from desc.guestConstBytes "
                            "(VS bank, captured at the draw) and the recorded viewport; not a GPU readback, not proof the "
                            "shader ran for this pixel, and no texture/SRV dimension is assumed or guessed.\n",
                         static_cast<unsigned long long>(kF9UvDiagPs), static_cast<unsigned long long>(kF9UvDiagVs),
                         static_cast<unsigned long long>(kF9UvDiagPs));
            std::fprintf(f, "  archived DXIL: TEXCOORD5=(c255.y*(clip.x+clip.w), c255.y*(clip.w-clip.y), clip.w); the PS divides "
                            "xy by z (clip.w) and only then adds a dimension-dependent offset, so uvPreOffset below is "
                            "TEXCOORD5.xy/z before that offset and stays scaled by c255.y (it is not a 0..1 normalized coord "
                            "on its own).\n");
            std::fprintf(f, "  ndc from the actual viewport at the integer pixel center +0.5: "
                            "ndcX=2*((px+0.5)-vp.TopLeftX)/vp.Width-1, ndcY=1-2*((py+0.5)-vp.TopLeftY)/vp.Height; "
                            "uvPreOffset=(c255.y*(ndcX+1), c255.y*(1-ndcY)).\n");
            std::fprintf(f, "  offset term deliberately not applied: the shader bias 0.50146484375 has exact bits "
                            "0x3FE00C0000000000 as double and 0x3F006000 as float (recomputed, both check out); it is scaled by "
                            "the bound texture dimensions, which this CPU path does not observe, so composing it here would be "
                            "a guess about the sampled texel.\n");
            std::fprintf(f, "  capture: each eligible F9 draw keeps only c255.y (float plus raw bits) and status flags; projection "
                            "runs at report time. c255.y is decoded with the same whole-float4 big-endian pack as the PS excerpt, "
                            "but only lane y is kept and only lane y finiteness is required. status=absent-bank, zero-fill or "
                            "nonfinite means no uv is presented (a zero-filled bank always reads 0 here, never a reliable uv); "
                            "truncated=1 is informational.\n");
            std::fprintf(f, "  selection: %zu eligible row(s) of %zu F9 row(s); this table shows at most %u, changed=1 rows first "
                            "in submission order, then unchanged rows newest-first, ties by F9 row index. Join with "
                            "uvDiagRow=#N on the draw line, where N is that row's own index in the draw list above.\n",
                         uvEligible, g_f9Draws.size(), kF9UvDiagReportCap);
            if (uvRows.empty())
                std::fprintf(f, "  none eligible in this F9 frame (pair, base=0400, samples=1 and the PS hash selection must "
                                "all co-occur)\n");
            for (const size_t i : uvRows) {
                const F9Draw& d = g_f9Draws[i];
                double ndcX = 0.0, ndcY = 0.0, u = 0.0, v = 0.0;
                const bool uvOk = F9UvProject(d, ndcX, ndcY, u, v);
                const char* status = (d.uvFlags & kF9UvBankNull) ? "absent-bank"
                                     : (d.uvFlags & kF9UvZeroFill) ? "zero-fill"
                                     : !(d.uvFlags & kF9UvYFinite) ? "nonfinite"
                                                                    : (uvOk ? "ok" : "degenerate-vp");
                char uvText[144];
                if (uvOk)
                    std::snprintf(uvText, sizeof uvText, "ndc=(%.17g,%.17g) uvPreOffset=(%.17g,%.17g)", ndcX, ndcY, u, v);
                else
                    std::snprintf(uvText, sizeof uvText, "ndc=n/a uvPreOffset=unavailable");
                std::fprintf(f, "  #%zu seq=%llu cmd=%llu changed=%d px=(%u,%u) vp=(%.9g,%.9g %.9gx%.9g) vsBank=%016llX "
                                "c255y=(%.9g) bits=%08X status=%s truncated=%d %s\n",
                             i, static_cast<unsigned long long>(d.seq), static_cast<unsigned long long>(d.commandOrder),
                             chg[i] ? 1 : 0, d.hx, d.hy, static_cast<double>(d.vp.TopLeftX),
                             static_cast<double>(d.vp.TopLeftY), static_cast<double>(d.vp.Width),
                             static_cast<double>(d.vp.Height), static_cast<unsigned long long>(d.vsBank),
                             static_cast<double>(d.uvC255Y), d.uvC255Bits, status, (d.uvFlags & kF9UvTruncated) ? 1 : 0,
                             uvText);
            }
            if (uvEligible > uvRows.size())
                std::fprintf(f, "  omitted=%zu eligible rows past the %u-row report cap (still counted above)\n",
                             uvEligible - uvRows.size(), kF9UvDiagReportCap);
        }
        std::fclose(f);
    }
    MCLA_LOG_ERROR("F9-PROBE wrote {}.txt draws={} changed={} png={} hlsl={} cwd={}", stem, g_f9Draws.size(), changed,
                   pngNote, hlslWritten, std::filesystem::current_path(ec).string());
    g_f9Draws.clear();
    g_f9State.store(0);
}

}
