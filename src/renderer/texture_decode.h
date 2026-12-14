#pragma once

#include <cstdint>
#include <vector>

namespace mcla::native {

struct TextureFormatInfo {
    uint32_t xenosFormat = 0;
    const char* name = nullptr;
    uint32_t dxgiFormat = 0;
    uint32_t blockWidth = 1;
    uint32_t blockHeight = 1;
    uint32_t bitsPerPixel = 0;
    bool isBlockCompressed = false;
    bool isResolvable = false;
    bool hasSwappedAxes = false;
};

const TextureFormatInfo* GetTextureFormatInfo(uint32_t xenosFormat);

uint32_t GetTextureBytesPerBlock(uint32_t xenosFormat);

const char* TextureFormatName(uint32_t xenosFormat);

uint32_t GetTextureBlockSpan(uint32_t xenosFormat, uint32_t width, uint32_t height,
                             uint32_t* outBlocksX, uint32_t* outBlocksY);

int32_t GetTiledOffset2D(int32_t x, int32_t y, uint32_t pitch, uint32_t bpbLog2);

int32_t GetTiledOffset3D(int32_t x, int32_t y, int32_t z, uint32_t pitch,
                         uint32_t height, uint32_t bpbLog2);

int32_t GetTiledAddressUpperBound2D(uint32_t right, uint32_t bottom, uint32_t pitch,
                                    uint32_t bpbLog2);
int32_t GetTiledAddressUpperBound3D(uint32_t right, uint32_t bottom, uint32_t back,
                                    uint32_t pitch, uint32_t height, uint32_t bpbLog2);

struct TextureUntileInfo {
    const TextureFormatInfo* format = nullptr;
    uint32_t offsetX = 0;
    uint32_t offsetY = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t inputPitch = 0;
    uint32_t inputHeight = 0;
    uint32_t outputPitch = 0;
    uint32_t srcBytes = 0;
    uint32_t dstBytes = 0;
    bool compactOutput = false;
};

enum class TextureUntileRefusal : uint32_t {
    None = 0,
    NoFormatInfo,
    NullBuffer,
    ZeroPitch,
    ZeroBlockBytes,
    RegionOutsideSurface,
    NonPowerOfTwoBlock,
    BlockTooLarge,
    NoByteSizes,
};

void UntileTexture2D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                     TextureUntileRefusal* outRefusal = nullptr);

bool UntileTexture2DAndSwap(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                            uint32_t endianness);

void UntileTexture3D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                     uint32_t depth, TextureUntileRefusal* outRefusal = nullptr);

enum class GuestEndian : uint32_t {
    None = 0,
    EightIn16 = 1,
    EightIn32 = 2,
    SixteenIn32 = 3,
};

bool IsSupportedGuestEndian(uint32_t endianness);

bool ConvertTextureEndianness(uint32_t endianness, uint8_t* data, uint32_t bytes,
                              uint32_t texelBytes);

enum class GuestTextureDimension : uint32_t {
    Invalid = 0,
    OneD = 0,
    TwoDOrStacked = 1,
    ThreeD = 2,
    Cube = 3,
};

enum class GuestClampMode : uint32_t {
    Repeat = 0,
    MirroredRepeat = 1,
    ClampToEdge = 2,
    MirrorClampToEdge = 3,
    ClampToHalfway = 4,
    MirrorClampToHalfway = 5,
    ClampToBorder = 6,
    MirrorClampToBorder = 7,
};

enum class GuestTextureFilter : uint32_t {
    Point = 0,
    Linear = 1,
    BaseMap = 2,
    UseFetchConst = 3,
};

enum class GuestAnisoFilter : uint32_t {
    Disabled = 0,
    Max1x1 = 1,
    Max2x1 = 2,
    Max4x1 = 3,
    Max8x1 = 4,
    Max16x1 = 5,
    UseFetchConst = 7,
};

enum class GuestTextureSign : uint32_t {
    Unsigned = 0,
    Signed = 1,
    UnsignedBiased = 2,
    Gamma = 3,
};

constexpr uint32_t kTextureSubresourceAlignmentBytesLog2 = 12;
constexpr uint32_t kTextureSubresourceAlignmentBytes =
    1u << kTextureSubresourceAlignmentBytesLog2;
constexpr uint32_t kTextureTileWidthHeightLog2 = 5;
constexpr uint32_t kTextureTileWidthHeight = 1u << kTextureTileWidthHeightLog2;
constexpr uint32_t kTextureLinearRowAlignmentBytesLog2 = 8;
constexpr uint32_t kTextureLinearRowAlignmentBytes =
    1u << kTextureLinearRowAlignmentBytesLog2;
constexpr uint32_t kTextureMaxMips = 15;

struct GuestTextureDesc {
    bool valid = false;
    uint32_t rawDwords[6] = {0, 0, 0, 0, 0, 0};

    GuestTextureSign sign[4] = {GuestTextureSign::Unsigned, GuestTextureSign::Unsigned,
                                GuestTextureSign::Unsigned, GuestTextureSign::Unsigned};
    GuestClampMode clampU = GuestClampMode::ClampToEdge;
    GuestClampMode clampV = GuestClampMode::ClampToEdge;
    GuestClampMode clampW = GuestClampMode::ClampToEdge;
    uint32_t pitchTexels = 0;
    bool tiled = false;

    uint32_t xenosFormat = 0;
    uint32_t endianness = 0;
    uint32_t baseAddress = 0;
    uint32_t mipAddress = 0;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depthOrArraySize = 1;
    uint32_t depth = 1;
    bool stacked = false;

    uint32_t swizzle = 0;
    int32_t expAdjust = 0;
    GuestTextureFilter magFilter = GuestTextureFilter::Point;
    GuestTextureFilter minFilter = GuestTextureFilter::Point;
    GuestTextureFilter mipFilter = GuestTextureFilter::Point;
    GuestAnisoFilter anisoFilter = GuestAnisoFilter::Disabled;
    uint32_t mipMinLevel = 0;
    uint32_t mipMaxLevel = 0;
    int32_t lodBias = 0;
    int32_t anisoBias = 0;
    uint32_t borderColor = 0;
    bool forceBcWToMax = false;
    bool packedMips = false;
    bool hasBase = false;
    GuestTextureDimension dimension = GuestTextureDimension::Invalid;

    uint32_t mipCount = 1;
    uint32_t arraySize = 1;
    uint32_t guestByteSize = 0;
    const char* refusal = nullptr;
};

bool DecodeGuestTextureDescriptor(const uint8_t* be24, GuestTextureDesc& out);

struct TextureMipLevel {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t blocksX = 0;
    uint32_t blocksY = 0;
    uint32_t paddedBlocksX = 0;
    uint32_t paddedBlocksY = 0;
    uint32_t rowPitchBytes = 0;
    uint32_t byteSize = 0;
    uint32_t guestOffset = 0;
    uint32_t linearBytes = 0;
    uint32_t linearOffset = 0;
    uint32_t tileOffsetX = 0;
    uint32_t tileOffsetY = 0;
};

struct TextureMipChain {
    bool valid = false;
    uint32_t levelCount = 0;
    TextureMipLevel levels[kTextureMaxMips] = {};
    uint32_t totalBytes = 0;
    uint32_t linearTotal = 0;
};

bool BuildGuestMipChain(const GuestTextureDesc& desc, TextureMipChain& out);

enum class TextureUploadMode : uint32_t {
    Refused = 0,
    DirectBlockCopy,

    ScalarCopy,
    CpuExpand,
};

enum class TextureRefusal : uint32_t {
    None = 0,
    UnknownFormatCode,
    NoHostFormat,
    NonPowerOfTwoBlock,
    ZeroExtent,
    ExtentTooLarge,
    PackedMipLayout,
    EndianOnBlockCompressed,
    DepthCubeNotUploadable,
    UntileRefused,
    ExpanderMismatch,

};

const char* TextureRefusalName(TextureRefusal refusal);

struct TextureImportPlan {
    bool ok = false;
    TextureUploadMode mode = TextureUploadMode::Refused;
    TextureRefusal refusal = TextureRefusal::None;

    uint32_t xenosFormat = 0;
    const char* formatName = "unknown";
    uint32_t nativeDxgiFormat = 0;
    uint32_t importDxgiFormat = 0;
    uint32_t blockWidth = 1;
    uint32_t blockHeight = 1;
    uint32_t texelBytes = 0;
    uint32_t blockBytes = 0;
    uint32_t packedOffsetX = 0;
    uint32_t packedOffsetY = 0;
    uint32_t blocksX = 0;
    uint32_t blocksY = 0;
    uint32_t arraySize = 1;
    uint32_t mipCount = 1;
    uint32_t linearByteSize = 0;
    bool isBlockCompressed = false;
    bool isResolvable = false;
    bool needsByteSwap = false;
    uint32_t guestEndianness = 0;
    bool isApproximation = false;
    const char* note = nullptr;
};

TextureImportPlan PlanTextureImport(uint32_t xenosFormat, uint32_t width, uint32_t height,
                                    uint32_t depthOrArraySize, uint32_t mipMaxLevel,
                                    uint32_t endianness, bool tiled, bool packedMips,
                                    bool is3D, bool isDepthStencil);

bool BcUploadEnabled();

bool BcUploadsNatively(uint32_t xenosFormat, uint32_t width, uint32_t height);

bool ExpandTextureToImportBytes(const TextureImportPlan& plan, const uint8_t* linear,
                                uint32_t linearBytes, std::vector<uint8_t>& out,
                                TextureRefusal* outRefusal = nullptr);

constexpr uint32_t D3D12BlockCompressedBytes(uint32_t dxgiFormat);

constexpr uint32_t kMaxRefusalCallbacksPerFormat = 8;

using TextureRefusalCallback = void (*)(void* user, const TextureImportPlan& plan);

void SetTextureRefusalCallback(TextureRefusalCallback fn, void* user);
void ClearTextureRefusalCallback();

uint64_t TextureRefusalCount(TextureRefusal refusal);

void NoteTextureRefusal(const TextureImportPlan& plan);

void NoteTextureImport(const TextureImportPlan& plan);

uint64_t TextureImportCount(uint32_t xenosFormat);
uint64_t TextureImportCountTotal();

uint64_t TextureImportAcceptedCount(uint32_t xenosFormat);
uint64_t TextureImportAcceptedTotal();

TextureUploadMode TextureImportLastMode(uint32_t xenosFormat);

enum class GuestCopySampleSelect : uint32_t {
    Sample0 = 0, Sample1 = 1, Sample2 = 2, Sample3 = 3,
    Avg01 = 4, Avg23 = 5, AvgAll = 6,
};

struct TextureResolveDesc {
    bool valid = false;
    const char* refusal = nullptr;
    uint32_t xenosFormat = 0;
    const char* formatName = "unknown";
    uint32_t hostDxgiFormat = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 1;
    uint32_t sampleSelect = 0;
    uint32_t extent[3] = {0, 0, 0};
    uint32_t copyDestPitch = 0;
    uint32_t copyDestHeight = 0;
    bool endianSwap = false;
    bool swapRedBlue = false;
    bool clearSource = false;
    uint32_t srcSubresource = 0;
    uint32_t dstSubresource = 0;
    uint32_t guestBaseAddress = 0;
    bool isApproximation = false;

    bool isDepthResolve = false;
};

bool VerifyResolvableColumnMatchesXeniaColorFormat(uint32_t* offender = nullptr);

TextureResolveDesc BuildResolveDesc(uint32_t xenosFormat, uint32_t width, uint32_t height,
                                    uint32_t sampleSelect, bool endianSwap, bool swapRedBlue,
                                    bool clearSource, uint32_t extentX, uint32_t extentY,
                                    uint32_t copyDestPitch, uint32_t copyDestHeight,
                                    uint32_t guestBaseAddress);

enum : uint32_t {

    kD3D12AddressModeWrap = 1,
    kD3D12AddressModeMirror = 2,
    kD3D12AddressModeClamp = 3,
    kD3D12AddressModeBorder = 4,
    kD3D12AddressModeMirrorOnce = 5,

    kD3D12FilterMinMagMipPoint = 0x000,
    kD3D12FilterMinMagPointMipLinear = 0x001,
    kD3D12FilterMinPointMagMipPoint = 0x004,
    kD3D12FilterMinPointMagMipLinear = 0x005,
    kD3D12FilterMinLinearMagMipPoint = 0x010,
    kD3D12FilterMinLinearMagMipLinear = 0x011,
    kD3D12FilterMinMagMipLinear = 0x015,
    kD3D12FilterAnisotropic = 0x055,

    kD3D12FilterComparisonMinMagMipPoint = 0x080,
    kD3D12FilterComparisonMinMagPointMipLinear = 0x081,
    kD3D12FilterComparisonMinPointMagMipPoint = 0x084,
    kD3D12FilterComparisonMinPointMagMipLinear = 0x085,
    kD3D12FilterComparisonMinLinearMagMipPoint = 0x090,
    kD3D12FilterComparisonMinLinearMagMipLinear = 0x091,
    kD3D12FilterComparisonMinMagMipLinear = 0x095,
    kD3D12FilterComparisonAnisotropic = 0x0D5,

    kD3D12ComparisonFuncNone = 0,
    kD3D12ComparisonFuncNever = 1,
    kD3D12ComparisonFuncLess = 2,
    kD3D12ComparisonFuncEqual = 3,
    kD3D12ComparisonFuncLessEqual = 4,
    kD3D12ComparisonFuncGreater = 5,
    kD3D12ComparisonFuncNotEqual = 6,
    kD3D12ComparisonFuncGreaterEqual = 7,
    kD3D12ComparisonFuncAlways = 8,
};

constexpr bool D3D12FilterBitsAreLegal(uint32_t filter) {
    return ((filter >> 4) & 0x3u) <= 1u && ((filter >> 2) & 0x3u) <= 1u &&
           (filter & 0x3u) <= 1u;
}

static_assert(D3D12FilterBitsAreLegal(kD3D12FilterMinMagMipPoint), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterMinMagPointMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterMinPointMagMipPoint), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterMinPointMagMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterMinLinearMagMipPoint), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterMinLinearMagMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterMinMagMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterAnisotropic), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonMinMagMipPoint), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonMinMagPointMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonMinPointMagMipPoint), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonMinPointMagMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonMinLinearMagMipPoint), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonMinLinearMagMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonMinMagMipLinear), "filter drift");
static_assert(D3D12FilterBitsAreLegal(kD3D12FilterComparisonAnisotropic), "filter drift");

static_assert(kD3D12FilterComparisonMinMagMipPoint ==
                  (kD3D12FilterMinMagMipPoint | 0x80u), "filter drift");
static_assert(kD3D12FilterComparisonMinMagPointMipLinear ==
                  (kD3D12FilterMinMagPointMipLinear | 0x80u), "filter drift");
static_assert(kD3D12FilterComparisonMinPointMagMipPoint ==
                  (kD3D12FilterMinPointMagMipPoint | 0x80u), "filter drift");
static_assert(kD3D12FilterComparisonMinPointMagMipLinear ==
                  (kD3D12FilterMinPointMagMipLinear | 0x80u), "filter drift");
static_assert(kD3D12FilterComparisonMinLinearMagMipPoint ==
                  (kD3D12FilterMinLinearMagMipPoint | 0x80u), "filter drift");
static_assert(kD3D12FilterComparisonMinLinearMagMipLinear ==
                  (kD3D12FilterMinLinearMagMipLinear | 0x80u), "filter drift");
static_assert(kD3D12FilterComparisonMinMagMipLinear ==
                  (kD3D12FilterMinMagMipLinear | 0x80u), "filter drift");
static_assert(kD3D12FilterComparisonAnisotropic ==
                  (kD3D12FilterAnisotropic | 0x80u), "filter drift");

namespace detail {
constexpr uint32_t kFilterTable[] = {
    kD3D12FilterMinMagMipPoint, kD3D12FilterMinMagPointMipLinear,
    kD3D12FilterMinPointMagMipPoint, kD3D12FilterMinPointMagMipLinear,
    kD3D12FilterMinLinearMagMipPoint, kD3D12FilterMinLinearMagMipLinear,
    kD3D12FilterMinMagMipLinear, kD3D12FilterAnisotropic,
    kD3D12FilterComparisonMinMagMipPoint, kD3D12FilterComparisonMinMagPointMipLinear,
    kD3D12FilterComparisonMinPointMagMipPoint, kD3D12FilterComparisonMinPointMagMipLinear,
    kD3D12FilterComparisonMinLinearMagMipPoint, kD3D12FilterComparisonMinLinearMagMipLinear,
    kD3D12FilterComparisonMinMagMipLinear, kD3D12FilterComparisonAnisotropic,
};

constexpr uint32_t FilterTableDuplicateScore() {
    uint32_t score = 0;
    for (uint32_t i = 0; i < sizeof(kFilterTable) / sizeof(kFilterTable[0]); ++i)
        for (uint32_t j = i + 1; j < sizeof(kFilterTable) / sizeof(kFilterTable[0]); ++j)
            score += (kFilterTable[i] == kFilterTable[j]) ? 1u : 0u;
    return score;
}
}
static_assert(detail::FilterTableDuplicateScore() == 0,
              "two D3D12 filter constants in texture_decode.h share a value");

static_assert(kD3D12ComparisonFuncNone == 0 &&
                  kD3D12ComparisonFuncNever == 1 && kD3D12ComparisonFuncAlways == 8,
              "D3D12_COMPARISON_FUNC run is NONE=0 then a dense NEVER=1..ALWAYS=8");

struct HostSamplerDesc {
    uint32_t filter = kD3D12FilterMinMagMipLinear;
    uint32_t addressU = kD3D12AddressModeClamp;
    uint32_t addressV = kD3D12AddressModeClamp;
    uint32_t addressW = kD3D12AddressModeClamp;
    uint32_t maxAnisotropy = 1;
    uint32_t comparisonFunc = kD3D12ComparisonFuncNone;
    float mipLodBias = 0.0f;
    float minLod = 0.0f;
    float maxLod = 0.0f;
    float borderColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool comparison = false;
    uint64_t hash = 0;
};

HostSamplerDesc DecodeGuestSamplerState(const GuestTextureDesc& desc,
                                        const char** refusal = nullptr);

void SetHostAnisotropy(uint32_t maxAnisotropy);

}
