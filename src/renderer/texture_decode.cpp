#include "texture_decode.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>
#include <utility>

namespace mcla::native {

enum {
    kDxgiUnknown              = 0,
    kDxgiR32G32B32A32Float    = 2,
    kDxgiR32G32B32A32Uint     = 3,
    kDxgiR32G32B32Float       = 6,
    kDxgiR32G32B32Uint        = 7,
    kDxgiR16G16B16A16Float    = 10,
    kDxgiR16G16B16A16Unorm    = 11,
    kDxgiR16G16B16A16Uint     = 12,
    kDxgiR32G32Float          = 16,
    kDxgiR32G32Uint           = 17,
    kDxgiR10G10B10A2Unorm     = 24,
    kDxgiR11G11B10Float       = 26,
    kDxgiR8G8B8A8Unorm        = 28,
    kDxgiR8G8B8A8Uint         = 30,
    kDxgiR8G8B8A8Snorm        = 31,
    kDxgiR8G8B8A8Sint         = 32,
    kDxgiR16G16Float          = 34,
    kDxgiR16G16Unorm          = 35,
    kDxgiR16G16Uint           = 36,
    kDxgiR8G8Unorm            = 49,
    kDxgiR8G8Uint             = 50,
    kDxgiR16Float             = 54,
    kDxgiR16Unorm             = 56,
    kDxgiR16Uint              = 57,
    kDxgiR32Float             = 41,
    kDxgiR32Uint              = 42,
    kDxgiR8Unorm              = 61,
    kDxgiR8Uint               = 62,
    kDxgiB5G6R5Unorm          = 85,
    kDxgiB5G5R5A1Unorm        = 86,
    kDxgiB8G8R8A8Unorm        = 87,
    kDxgiBC1Unorm             = 71,
    kDxgiBC2Unorm             = 74,
    kDxgiBC3Unorm             = 77,
    kDxgiBC4Unorm             = 80,
    kDxgiBC5Unorm             = 83,
    kDxgiB4G4R4A4Unorm        = 115,
    kDxgiD32FloatS8X24Uint    = 20,
    kDxgiD24UnormS8Uint       = 45,
};

constexpr TextureFormatInfo kFormatTable[] = {

    {  0, "1_REVERSE",        0,                        1, 1,  1, false, false, false },
    {  1, "1",                0,                        1, 1,  1, false, false, false },
    {  2, "8",                kDxgiR8Unorm,             1, 1,  8, false, true,  false },
    {  3, "1_5_5_5",          kDxgiB5G5R5A1Unorm,       1, 1, 16, false, true,  true  },
    {  4, "5_6_5",            kDxgiB5G6R5Unorm,         1, 1, 16, false, true,  true  },
    {  5, "6_5_5",            0,                        1, 1, 16, false, true,  false },
    {  6, "8_8_8_8",          kDxgiR8G8B8A8Unorm,       1, 1, 32, false, true,  false },
    {  7, "2_10_10_10",       kDxgiR10G10B10A2Unorm,    1, 1, 32, false, true,  false },
    {  8, "8_A",              kDxgiR8Unorm,             1, 1,  8, false, true,  false },
    {  9, "8_B",              kDxgiR8Unorm,             1, 1,  8, false, true,  false },
    { 10, "8_8",              kDxgiR8G8Unorm,           1, 1, 16, false, true,  false },
    { 11, "Cr_Y1_Cb_Y0_REP",  0,                        2, 1, 16, true,  false, false },
    { 12, "Y1_Cr_Y0_Cb_REP",  0,                        2, 1, 16, true,  false, false },
    { 13, "16_16_EDRAM",      kDxgiR16G16Float,         1, 1, 32, false, false, false },
    { 14, "8_8_8_8_A",        kDxgiR8G8B8A8Unorm,       1, 1, 32, false, true,  false },
    { 15, "4_4_4_4",          kDxgiB4G4R4A4Unorm,       1, 1, 16, false, true,  true  },
    { 16, "10_11_11",         kDxgiR16G16B16A16Unorm,    1, 1, 32, false, true,  false },
    { 17, "11_11_10",         kDxgiR16G16B16A16Unorm,    1, 1, 32, false, true,  false },
    { 18, "DXT1",             kDxgiBC1Unorm,            4, 4,  4, true,  false, false },
    { 19, "DXT2_3",           kDxgiBC2Unorm,            4, 4,  8, true,  false, false },
    { 20, "DXT4_5",           kDxgiBC3Unorm,            4, 4,  8, true,  false, false },
    { 21, "16_16_16_16_EDRAM", kDxgiR16G16B16A16Float,  1, 1, 64, false, false, false },
    { 22, "24_8",             kDxgiD24UnormS8Uint,      1, 1, 32, false, false, false },
    { 23, "24_8_FLOAT",       kDxgiD32FloatS8X24Uint,   1, 1, 32, false, false, false },
    { 24, "16",               kDxgiR16Unorm,            1, 1, 16, false, true,  false },
    { 25, "16_16",            kDxgiR16G16Unorm,         1, 1, 32, false, true,  false },
    { 26, "16_16_16_16",      kDxgiR16G16B16A16Unorm,   1, 1, 64, false, true,  false },
    { 27, "16_EXPAND",        0,                        1, 1, 16, false, false, false },
    { 28, "16_16_EXPAND",     0,                        1, 1, 32, false, false, false },
    { 29, "16_16_16_16_EXPAND", 0,                      1, 1, 64, false, false, false },
    { 30, "16_FLOAT",         kDxgiR16Float,            1, 1, 16, false, true,  false },
    { 31, "16_16_FLOAT",      kDxgiR16G16Float,         1, 1, 32, false, true,  false },
    { 32, "16_16_16_16_FLOAT", kDxgiR16G16B16A16Float,  1, 1, 64, false, true,  false },
    { 33, "32",               kDxgiR32Uint,             1, 1, 32, false, false, false },
    { 34, "32_32",            kDxgiR32G32Uint,          1, 1, 64, false, false, false },
    { 35, "32_32_32_32",      kDxgiR32G32B32A32Uint,    1, 1,128, false, false, false },
    { 36, "32_FLOAT",         kDxgiR32Float,            1, 1, 32, false, true,  false },
    { 37, "32_32_FLOAT",      kDxgiR32G32Float,         1, 1, 64, false, true,  false },
    { 38, "32_32_32_32_FLOAT", kDxgiR32G32B32A32Float,  1, 1,128, false, true,  false },
    { 39, "32_AS_8",          0,                        4, 1,  8, true,  false, false },
    { 40, "32_AS_8_8",        0,                        2, 1, 16, true,  false, false },
    { 41, "16_MPEG",          0,                        1, 1, 16, false, false, false },
    { 42, "16_16_MPEG",       0,                        1, 1, 32, false, false, false },
    { 43, "8_INTERLACED",     0,                        1, 1,  8, false, false, false },
    { 44, "32_AS_8_INTERLACED", 0,                      4, 1,  8, true,  false, false },
    { 45, "32_AS_8_8_INTERLACED", 0,                    1, 1, 16, true,  false, false },
    { 46, "16_INTERLACED",    0,                        1, 1, 16, false, false, false },
    { 47, "16_MPEG_INTERLACED", 0,                      1, 1, 16, false, false, false },
    { 48, "16_16_MPEG_INTERLACED", 0,                   1, 1, 32, false, false, false },
    { 49, "DXN",              kDxgiBC5Unorm,            4, 4,  8, true,  false, false },
    { 50, "8_8_8_8_AS_16_16_16_16", kDxgiR8G8B8A8Unorm, 1, 1, 32, false, true,  false },
    { 51, "DXT1_AS_16_16_16_16", kDxgiBC1Unorm,         4, 4,  4, true,  false, false },
    { 52, "DXT2_3_AS_16_16_16_16", kDxgiBC2Unorm,       4, 4,  8, true,  false, false },
    { 53, "DXT4_5_AS_16_16_16_16", kDxgiBC3Unorm,       4, 4,  8, true,  false, false },
    { 54, "2_10_10_10_AS_16_16_16_16", kDxgiR10G10B10A2Unorm, 1, 1, 32, false, true, false },
    { 55, "10_11_11_AS_16_16_16_16", kDxgiR16G16B16A16Unorm, 1, 1, 32, false, true, false },
    { 56, "11_11_10_AS_16_16_16_16", kDxgiR16G16B16A16Unorm, 1, 1, 32, false, true, false },
    { 57, "32_32_32_FLOAT",   kDxgiR32G32B32Float,      1, 1, 96, false, false, false },
    { 58, "DXT3A",            kDxgiBC4Unorm,            4, 4,  4, true,  false, false },
    { 59, "DXT5A",            kDxgiBC4Unorm,            4, 4,  4, true,  false, false },
    { 60, "CTX1",             0,                        4, 4,  4, true,  false, false },
    { 61, "DXT3A_AS_1_1_1_1", kDxgiBC4Unorm,            4, 4,  4, true,  false, false },
    { 62, "8_8_8_8_GAMMA_EDRAM", kDxgiR8G8B8A8Unorm,    1, 1, 32, false, false, false },
    { 63, "2_10_10_10_FLOAT_EDRAM", kDxgiR10G10B10A2Unorm, 1, 1, 32, false, false, false },
};

const TextureFormatInfo* GetTextureFormatInfo(uint32_t xenosFormat) {
    static const uint32_t kCount = sizeof(kFormatTable) / sizeof(kFormatTable[0]);
    for (uint32_t i = 0; i < kCount; ++i) {
        if (kFormatTable[i].xenosFormat == xenosFormat) return &kFormatTable[i];
    }
    return nullptr;
}

uint32_t GetTextureBytesPerBlock(uint32_t xenosFormat) {
    const TextureFormatInfo* info = GetTextureFormatInfo(xenosFormat);
    if (!info) return 0;
    return (info->blockWidth * info->blockHeight * info->bitsPerPixel) / 8;
}

const char* TextureFormatName(uint32_t xenosFormat) {
    const TextureFormatInfo* info = GetTextureFormatInfo(xenosFormat);
    return info ? info->name : "unknown";
}

uint32_t GetTextureBlockSpan(uint32_t xenosFormat, uint32_t width, uint32_t height,
                             uint32_t* outBlocksX, uint32_t* outBlocksY) {
    const TextureFormatInfo* info = GetTextureFormatInfo(xenosFormat);
    if (!info || !outBlocksX || !outBlocksY || width == 0 || height == 0) {
        if (outBlocksX) *outBlocksX = 0;
        if (outBlocksY) *outBlocksY = 0;
        return 0;
    }
    uint32_t bx = (width + info->blockWidth - 1) / info->blockWidth;
    uint32_t by = (height + info->blockHeight - 1) / info->blockHeight;
    *outBlocksX = bx;
    *outBlocksY = by;
    return bx * by;
}

constexpr uint32_t D3D12BlockCompressedBytes(uint32_t dxgiFormat) {
    switch (dxgiFormat) {

        case kDxgiBC1Unorm: return 8;
        case kDxgiBC2Unorm: return 16;
        case kDxgiBC3Unorm: return 16;
        case kDxgiBC4Unorm: return 8;
        case kDxgiBC5Unorm: return 16;
        default: return 0;
    }
}

namespace {

constexpr const TextureFormatInfo* FormatInfoConst(uint32_t xenosFormat) {
    for (uint32_t i = 0; i < sizeof(kFormatTable) / sizeof(kFormatTable[0]); ++i)
        if (kFormatTable[i].xenosFormat == xenosFormat) return &kFormatTable[i];
    return nullptr;
}

constexpr uint32_t TableBytesPerBlockConst(uint32_t xenosFormat) {
    const TextureFormatInfo* i = FormatInfoConst(xenosFormat);
    return i ? (i->blockWidth * i->blockHeight * i->bitsPerPixel) / 8u : 0u;
}

constexpr uint32_t TableRowPitchConst(uint32_t xenosFormat, uint32_t width) {
    const TextureFormatInfo* i = FormatInfoConst(xenosFormat);
    if (!i || width == 0u) return 0u;
    return ((width + i->blockWidth - 1u) / i->blockWidth) * TableBytesPerBlockConst(xenosFormat);
}

constexpr uint32_t kPitchProbeMinWidth = 1;
constexpr uint32_t kPitchProbeMaxWidth = 8;

constexpr bool BlockRowPitchContractHolds() {
    for (uint32_t f = 0; f < 64u; ++f) {
        const TextureFormatInfo* i = FormatInfoConst(f);
        if (!i) continue;
        const uint32_t want = D3D12BlockCompressedBytes(i->dxgiFormat);
        if (want == 0u) {

            if (i->isBlockCompressed && i->dxgiFormat != 0u) return false;
            continue;
        }

        if (!i->isBlockCompressed) return false;
        if (i->blockWidth != 4u || i->blockHeight != 4u) return false;
        if (TableBytesPerBlockConst(f) != want) return false;
        for (uint32_t w = kPitchProbeMinWidth; w <= kPitchProbeMaxWidth; ++w) {
            const uint32_t blocksX = (w + 3u) / 4u;
            if (TableRowPitchConst(f, w) != blocksX * want) return false;
        }
    }
    return true;
}

constexpr bool NaivePitchWouldShearSomeWidth() {
    for (uint32_t f = 0; f < 64u; ++f) {
        const TextureFormatInfo* i = FormatInfoConst(f);
        if (!i || D3D12BlockCompressedBytes(i->dxgiFormat) == 0u) continue;
        const uint32_t bpb = TableBytesPerBlockConst(f);
        for (uint32_t w = kPitchProbeMinWidth; w <= kPitchProbeMaxWidth; ++w)
            if (TableRowPitchConst(f, w) != w * bpb) return true;
    }
    return false;
}

constexpr bool BlockRowsAreXgAddressable() {
    for (uint32_t f = 0; f < 64u; ++f) {
        const TextureFormatInfo* i = FormatInfoConst(f);
        if (!i || !i->isBlockCompressed) continue;
        const uint32_t bpb = TableBytesPerBlockConst(f);
        if (bpb == 0u || bpb > 64u) return false;
        if ((bpb & (bpb - 1u)) != 0u) return false;
    }
    return true;
}

}

static_assert(BlockRowPitchContractHolds(),
              "F-647: a block-compressed row of kFormatTable disagrees with the D3D12 BC "
              "contract (4x4, 8/16 bytes per block, ceil(w/4)*bytesPerBlock for w=1..8)");
static_assert(NaivePitchWouldShearSomeWidth(),
              "F-647: the pitch self-check cannot tell ceil(w/4)*bpb from the naive "
              "w*bpb, so it is no longer testing the shear case");
static_assert(BlockRowsAreXgAddressable(),
              "F-647: a block-compressed row has a non-power-of-two or >64 byte block, "
              "which PlanTextureImport refuses as NonPowerOfTwoBlock");

static constexpr int32_t TiledOffset2D(int32_t x, int32_t y, uint32_t pitch, uint32_t bpbLog2) {

    pitch = (pitch + 31u) & ~31u;
    int32_t macro = ((x >> 5) + (y >> 5) * int32_t(pitch >> 5)) << (bpbLog2 + 7);
    int32_t micro = ((x & 7) + ((y & 0xE) << 2)) << bpbLog2;
    int32_t offset = macro + ((micro & ~0xF) << 1) + (micro & 0x0F) + ((y & 1) << 4);
    return ((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) +
           (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

int32_t GetTiledOffset2D(int32_t x, int32_t y, uint32_t pitch, uint32_t bpbLog2) {
    return TiledOffset2D(x, y, pitch, bpbLog2);
}

int32_t GetTiledOffset3D(int32_t x, int32_t y, int32_t z, uint32_t pitch,
                         uint32_t height, uint32_t bpbLog2) {
    pitch = (pitch + 31u) & ~31u;
    height = (height + 31u) & ~31u;

    int32_t macro_outer =
        ((y >> 4) + (z >> 2) * int32_t(height >> 4)) * int32_t(pitch >> 5);
    int32_t macro = (((x >> 5) + macro_outer) << (bpbLog2 + 6)) & 0xFFFFFFF;
    macro <<= 1;
    int32_t micro = (((x & 7) + ((y & 6) << 2)) << (bpbLog2 + 6)) >> 6;
    int32_t offset_outer = ((y >> 3) + (z >> 2)) & 1;
    int32_t offset1 = offset_outer + ((((x >> 3) + (offset_outer << 1)) & 3) << 1);
    int32_t offset2 = ((macro + (micro & ~15)) << 1) + (micro & 15) +
                      ((z & 3) << (bpbLog2 + 6)) + ((y & 1) << 4);
    int32_t address = (offset1 & 1) << 3;
    address += (offset2 >> 6) & 7;
    address <<= 3;
    address += offset1 & ~1;
    address <<= 2;
    address += offset2 & ~511;
    address <<= 3;
    address += offset2 & 63;
    return address;
}

int32_t GetTiledAddressUpperBound2D(uint32_t right, uint32_t bottom, uint32_t pitch,
                                    uint32_t bpbLog2) {
    if (!right || !bottom) return 0;

    int32_t origin = GetTiledOffset2D(int32_t((right - 1) & ~31u),
                                      int32_t((bottom - 1) & ~31u), pitch, bpbLog2);
    switch (bpbLog2) {
        case 0: origin += 0xA00; break;
        case 1: origin += 0xC00; break;
        default: origin += int32_t(UINT32_C(0x400) << bpbLog2); break;
    }
    return origin;
}

int32_t GetTiledAddressUpperBound3D(uint32_t right, uint32_t bottom, uint32_t back,
                                    uint32_t pitch, uint32_t height, uint32_t bpbLog2) {
    if (!right || !bottom || !back) return 0;

    int32_t origin = GetTiledOffset3D(int32_t((right - 1) & ~31u),
                                      int32_t((bottom - 1) & ~31u),
                                      int32_t((back - 1) & ~3u), pitch, height, bpbLog2);
    switch (bpbLog2) {
        case 0:

            origin += int32_t(((pitch >> 6) << 12) + 0xC00 +
                              ((pitch & (1u << 5)) << (10 - 5)));
            break;
        default:

            origin += int32_t(((pitch << (12 - 5 - 1)) + (0x1000 >> 1)) << bpbLog2);
            break;
    }
    return origin;
}

static bool UntileProbeSafe(int32_t tiled, uint32_t srcBytes, uint64_t dstOffset,
                            uint32_t dstBytes, uint32_t bpb) {
    if (tiled < 0) return false;
    const uint64_t readEnd = uint64_t(tiled) + bpb;
    if (readEnd > srcBytes) return false;
    const uint64_t writeEnd = dstOffset + bpb;
    if (writeEnd > dstBytes) return false;
    return true;
}

static void UntileRefuse(TextureUntileRefusal* outRefusal, TextureUntileRefusal r) {
    if (outRefusal) *outRefusal = r;
}

template <uint32_t Mode>
static inline __m128i SwapVector(__m128i value) {
    if constexpr (Mode != 3u) {
        value = _mm_or_si128(_mm_slli_epi16(value, 8), _mm_srli_epi16(value, 8));
    }
    if constexpr (Mode != 1u) {
        value = _mm_or_si128(_mm_slli_epi32(value, 16), _mm_srli_epi32(value, 16));
    }
    return value;
}

template <uint32_t Mode>
static inline void SwapBlockInPlace(uint8_t* p, uint32_t bytes) {
    for (uint32_t i = 0; i + 4u <= bytes; i += 4u) {
        if constexpr (Mode == 2u) {
            std::swap(p[i], p[i + 3]);
            std::swap(p[i + 1], p[i + 2]);
        } else if constexpr (Mode == 3u) {
            std::swap(p[i], p[i + 2]);
            std::swap(p[i + 1], p[i + 3]);
        } else {
            std::swap(p[i], p[i + 1]);
            std::swap(p[i + 2], p[i + 3]);
        }
    }
}

template <uint32_t Mode>
static inline void StoreContiguous(uint8_t* dst, const uint8_t* src, uint32_t bytes) {
    if constexpr (Mode == 0u) {
        std::memcpy(dst, src, bytes);
    } else if ((bytes & 15u) == 0u) {
        for (uint32_t i = 0; i < bytes; i += 16u) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i),
                             SwapVector<Mode>(_mm_loadu_si128(
                                 reinterpret_cast<const __m128i*>(src + i))));
        }
    } else {
        std::memcpy(dst, src, bytes);
        SwapBlockInPlace<Mode>(dst, bytes);
    }
}

template <uint32_t BlockBytes = 0>
static void UntileRows2D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                         uint32_t bytes, uint32_t log2Bytes) {
    const uint32_t bpb = BlockBytes ? BlockBytes : bytes;
    const uint32_t shift = BlockBytes ? 31u - uint32_t(__builtin_clz(BlockBytes)) : log2Bytes;
    const uint64_t dstStart = info.compactOutput ? 0 : uint64_t(info.offsetY) * info.outputPitch + info.offsetX;
    for (uint32_t y = 0; y < info.height; ++y) {
        const uint64_t dstRow = dstStart + uint64_t(y) * info.outputPitch;
        for (uint32_t x = 0; x < info.width; ++x) {
            const int32_t tiled = GetTiledOffset2D(int32_t(info.offsetX + x), int32_t(info.offsetY + y),
                                                   info.inputPitch, shift);
            const uint64_t dstOffset = (dstRow + x) * bpb;
            if (UntileProbeSafe(tiled, info.srcBytes, dstOffset, info.dstBytes, bpb))
                std::memcpy(dst + dstOffset, src + tiled, bpb);
        }
    }
}

template <uint32_t SwapMode>
static void UntileRuns2D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                         uint32_t bytes, uint32_t shift) {
    const uint32_t run = 16u / bytes;
    const uint64_t dstStart = info.compactOutput ? 0 : uint64_t(info.offsetY) * info.outputPitch + info.offsetX;
    for (uint32_t y = 0; y < info.height; ++y) {
        const uint64_t dstRow = dstStart + uint64_t(y) * info.outputPitch;
        for (uint32_t x = 0; x < info.width;) {
            const uint32_t sourceX = info.offsetX + x;
            const int32_t tiled = GetTiledOffset2D(int32_t(sourceX), int32_t(info.offsetY + y),
                                                   info.inputPitch, shift);
            const uint64_t dstOffset = (dstRow + x) * bytes;
            if (info.width - x >= run && (sourceX & (run - 1u)) == 0 &&
                UntileProbeSafe(tiled, info.srcBytes, dstOffset, info.dstBytes, 16u)) {
                StoreContiguous<SwapMode>(dst + dstOffset, src + tiled, 16u);
                x += run;
            } else {
                if (UntileProbeSafe(tiled, info.srcBytes, dstOffset, info.dstBytes, bytes)) {
                    StoreContiguous<SwapMode>(dst + dstOffset, src + tiled, bytes);
                }
                ++x;
            }
        }
    }
}

template <uint32_t Bytes, uint32_t Shift>
static const auto& MacroOffsets2D() {
    constexpr uint32_t phases = (Bytes >= 4u) ? 1u : (4u / Bytes);
    static constexpr auto offsets = [] {
        std::array<std::array<std::array<uint16_t, 32>, 32>, phases> table{};
        for (uint32_t p = 0; p < phases; ++p) {
            for (int32_t y = 0; y < 32; ++y) {
                for (int32_t x = 0; x < 32; ++x) {
                    table[p][y][x] = static_cast<uint16_t>(
                        TiledOffset2D(int32_t(p * 32u) + x, y, 32, Shift));
                }
            }
        }
        return table;
    }();
    return offsets;
}

template <uint32_t Bytes, uint32_t Shift, uint32_t SwapMode>
static bool UntileMacroRows2D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info) {
    constexpr uint32_t tileBytes = 1024u * Bytes;
    constexpr uint32_t phases = (Bytes >= 4u) ? 1u : (4u / Bytes);
    constexpr uint32_t groupBytes = tileBytes * phases;
    constexpr uint32_t run = (Bytes <= 2u) ? 8u : (16u / Bytes);
    constexpr uint32_t runBytes = run * Bytes;
    const auto& offsets = MacroOffsets2D<Bytes, Shift>();
    const uint64_t right = uint64_t(info.offsetX) + info.width;
    const uint64_t bottom = uint64_t(info.offsetY) + info.height;
    if (!info.width || !info.height || right > INT32_MAX || bottom > INT32_MAX ||
        info.inputPitch > INT32_MAX || !info.outputPitch) return false;
    const uint64_t pitchTiles = (uint64_t(info.inputPitch) + 31u) / 32u;
    const uint64_t lastTile = ((bottom - 1u) / 32u) * pitchTiles + (right - 1u) / 32u;
    const uint64_t lastGroup = lastTile / phases;
    if (lastGroup >= (std::min)(info.srcBytes, uint32_t(INT32_MAX)) / groupBytes) return false;

    const uint64_t dstBlocks = info.dstBytes / Bytes;
    const uint64_t dstLastRow = info.compactOutput ? info.height - 1u : bottom - 1u;
    const uint64_t dstEndX = info.compactOutput ? info.width : right;
    if (dstLastRow > dstBlocks / info.outputPitch ||
        dstEndX > dstBlocks - dstLastRow * info.outputPitch) return false;

    const uint64_t dstStart = info.compactOutput ? 0 : uint64_t(info.offsetY) * info.outputPitch + info.offsetX;
    for (uint32_t y = 0; y < info.height; ++y) {
        const uint32_t sourceY = info.offsetY + y;
        const uint64_t tileRow = uint64_t(sourceY / 32u) * pitchTiles;
        uint8_t* out = dst + (dstStart + uint64_t(y) * info.outputPitch) * Bytes;
        for (uint32_t x = info.offsetX; x < right;) {
            uint32_t local = x & 31u;
            const uint32_t count = (std::min)(32u - local, static_cast<uint32_t>(right - x));
            const uint32_t end = local + count;
            const uint64_t tileIndex = tileRow + x / 32u;
            const uint8_t* group = src + (tileIndex / phases) * groupBytes;
            const auto& row = offsets[tileIndex % phases][sourceY & 31u];
            while (local < end && local % run != 0) {
                StoreContiguous<SwapMode>(out, group + row[local++], Bytes);
                out += Bytes;
            }
            for (; local + run <= end; local += run, out += runBytes) {
                StoreContiguous<SwapMode>(out, group + row[local], runBytes);
            }
            while (local < end) {
                StoreContiguous<SwapMode>(out, group + row[local++], Bytes);
                out += Bytes;
            }
            x += count;
        }
    }
    return true;
}

static bool ValidateUntile2D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                             uint32_t* outBpb, uint32_t* outBpbLog2,
                             TextureUntileRefusal* outRefusal) {
    UntileRefuse(outRefusal, TextureUntileRefusal::None);
    if (!info.format) { UntileRefuse(outRefusal, TextureUntileRefusal::NoFormatInfo); return false; }
    if (!src || !dst) { UntileRefuse(outRefusal, TextureUntileRefusal::NullBuffer); return false; }
    if (info.inputPitch == 0) { UntileRefuse(outRefusal, TextureUntileRefusal::ZeroPitch); return false; }

    if (uint64_t(info.offsetX) + info.width > uint64_t(info.inputPitch)) {
        UntileRefuse(outRefusal, TextureUntileRefusal::RegionOutsideSurface);
        return false;
    }
    if (info.inputHeight != 0 &&
        uint64_t(info.offsetY) + info.height > uint64_t(info.inputHeight)) {
        UntileRefuse(outRefusal, TextureUntileRefusal::RegionOutsideSurface);
        return false;
    }
    const uint32_t bpb = GetTextureBytesPerBlock(info.format->xenosFormat);
    if (bpb == 0) { UntileRefuse(outRefusal, TextureUntileRefusal::ZeroBlockBytes); return false; }
    if ((bpb & (bpb - 1)) != 0) {
        UntileRefuse(outRefusal, TextureUntileRefusal::NonPowerOfTwoBlock);
        return false;
    }
    const uint32_t bpbLog2 = 31 - uint32_t(__builtin_clz(bpb));
    if (bpbLog2 > 6) {
        UntileRefuse(outRefusal, TextureUntileRefusal::BlockTooLarge);
        return false;
    }
    if (!info.srcBytes || !info.dstBytes) {
        UntileRefuse(outRefusal, TextureUntileRefusal::NoByteSizes);
        return false;
    }
    *outBpb = bpb;
    *outBpbLog2 = bpbLog2;
    return true;
}

static bool FastUntile2DEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("MCLA_FAST_UNTILE_2D");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

static bool UntileCopyRunsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("MCLA_UNTILE_COPY_RUNS");
        return !value || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

static bool UntileMacroRowsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("MCLA_UNTILE_MACRO_LUT");
        return value ? std::strcmp(value, "1") == 0
                     : UntileCopyRunsEnabled() && !FastUntile2DEnabled();
    }();
    return enabled;
}

template <uint32_t SwapMode>
static bool UntileRoutes2D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                           uint32_t bpb, uint32_t bpbLog2) {
    if (UntileMacroRowsEnabled() && uint64_t(info.width) * info.height >= 1024u &&
        ((bpb == 1u && UntileMacroRows2D<1, 0, SwapMode>(src, dst, info)) ||
         (bpb == 2u && UntileMacroRows2D<2, 1, SwapMode>(src, dst, info)) ||
         (bpb == 4u && UntileMacroRows2D<4, 2, SwapMode>(src, dst, info)) ||
         (bpb == 8u && UntileMacroRows2D<8, 3, SwapMode>(src, dst, info)) ||
         (bpb == 16u && UntileMacroRows2D<16, 4, SwapMode>(src, dst, info)))) {
        return true;
    }
    const bool runRoute = UntileCopyRunsEnabled() && bpb >= 2 && bpb <= 8;
    if constexpr (SwapMode != 0u) {
        if (FastUntile2DEnabled() || !runRoute) return false;
        UntileRuns2D<SwapMode>(src, dst, info, bpb, bpbLog2);
        return true;
    } else {
        if (!FastUntile2DEnabled()) {
            if (runRoute) UntileRuns2D<0>(src, dst, info, bpb, bpbLog2);
            else UntileRows2D(src, dst, info, bpb, bpbLog2);
            return true;
        }
        switch (bpb) {
            case 4: UntileRows2D<4>(src, dst, info, bpb, bpbLog2); break;
            case 8: UntileRows2D<8>(src, dst, info, bpb, bpbLog2); break;
            case 16: UntileRows2D<16>(src, dst, info, bpb, bpbLog2); break;
            default: UntileRows2D(src, dst, info, bpb, bpbLog2); break;
        }
        return true;
    }
}

void UntileTexture2D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                     TextureUntileRefusal* outRefusal) {
    uint32_t bpb = 0;
    uint32_t bpbLog2 = 0;
    if (!ValidateUntile2D(src, dst, info, &bpb, &bpbLog2, outRefusal)) return;
    UntileRoutes2D<0>(src, dst, info, bpb, bpbLog2);
}

bool UntileTexture2DAndSwap(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                            uint32_t endianness) {
    if (endianness < 1u || endianness > 3u) return false;
    if (!info.format || !src || !dst) return false;
    if (!info.compactOutput || info.offsetX != 0u || info.offsetY != 0u) return false;
    if (info.width == 0u || info.height == 0u || info.outputPitch != info.width) return false;
    const uint32_t bpb = GetTextureBytesPerBlock(info.format->xenosFormat);
    if (bpb != 4u && bpb != 8u) return false;
    const uint32_t run = 16u / bpb;
    if (info.width % run != 0u) return false;
    if (info.dstBytes % bpb != 0u || uint64_t(info.width) * info.height != info.dstBytes / bpb) return false;

    const uint64_t pitchTiles = (uint64_t(info.inputPitch) + 31u) / 32u;
    const uint64_t lastTile = uint64_t((info.height - 1u) / 32u) * pitchTiles + (info.width - 1u) / 32u;
    if (lastTile >= (std::min)(info.srcBytes, uint32_t(INT32_MAX)) / (1024u * bpb)) return false;

    uint32_t validBpb = 0;
    uint32_t bpbLog2 = 0;
    if (!ValidateUntile2D(src, dst, info, &validBpb, &bpbLog2, nullptr)) return false;
    switch (endianness) {
        case 1u: if (UntileRoutes2D<1>(src, dst, info, validBpb, bpbLog2)) return true; break;
        case 2u: if (UntileRoutes2D<2>(src, dst, info, validBpb, bpbLog2)) return true; break;
        case 3u: if (UntileRoutes2D<3>(src, dst, info, validBpb, bpbLog2)) return true; break;
        default: break;
    }
    return false;
}

void UntileTexture3D(const uint8_t* src, uint8_t* dst, const TextureUntileInfo& info,
                     uint32_t depth, TextureUntileRefusal* outRefusal) {
    UntileRefuse(outRefusal, TextureUntileRefusal::None);
    if (!info.format) { UntileRefuse(outRefusal, TextureUntileRefusal::NoFormatInfo); return; }
    if (!src || !dst) { UntileRefuse(outRefusal, TextureUntileRefusal::NullBuffer); return; }
    if (info.inputPitch == 0 || info.inputHeight == 0) {
        UntileRefuse(outRefusal, TextureUntileRefusal::ZeroPitch);
        return;
    }
    if (uint64_t(info.offsetX) + info.width > uint64_t(info.inputPitch) ||
        uint64_t(info.offsetY) + info.height > uint64_t(info.inputHeight)) {
        UntileRefuse(outRefusal, TextureUntileRefusal::RegionOutsideSurface);
        return;
    }
    const uint32_t bpb = GetTextureBytesPerBlock(info.format->xenosFormat);
    if (bpb == 0) { UntileRefuse(outRefusal, TextureUntileRefusal::ZeroBlockBytes); return; }

    if ((bpb & (bpb - 1)) != 0) {
        UntileRefuse(outRefusal, TextureUntileRefusal::NonPowerOfTwoBlock);
        return;
    }
    const uint32_t bpbLog2 = 31 - uint32_t(__builtin_clz(bpb));
    if (bpbLog2 > 6) {
        UntileRefuse(outRefusal, TextureUntileRefusal::BlockTooLarge);
        return;
    }
    if (!info.srcBytes || !info.dstBytes) {
        UntileRefuse(outRefusal, TextureUntileRefusal::NoByteSizes);
        return;
    }
    for (uint32_t z = 0; z < depth; ++z) {
        for (uint32_t y = 0; y < info.height; ++y) {
            const uint64_t dstRow =
                (uint64_t(z) * info.height + uint64_t(info.offsetY + y)) * info.outputPitch +
                info.offsetX;
            for (uint32_t x = 0; x < info.width; ++x) {
                const int32_t tiled = GetTiledOffset3D(int32_t(info.offsetX + x),
                                                       int32_t(info.offsetY + y),
                                                       int32_t(z),
                                                       info.inputPitch, info.inputHeight,
                                                       bpbLog2);
                const uint64_t dstOffset = (dstRow + x) * bpb;
                if (!UntileProbeSafe(tiled, info.srcBytes, dstOffset, info.dstBytes, bpb)) continue;
                std::memcpy(dst + dstOffset, src + tiled, bpb);
            }
        }
    }
}

bool IsSupportedGuestEndian(uint32_t endianness) { return endianness <= 3u; }

template <uint32_t Mode>
static uint32_t SwapTextureVectors(uint8_t* data, uint32_t bytes) {
    const uint32_t vectorBytes = bytes & ~15u;
    for (uint32_t i = 0; i < vectorBytes; i += 16) {
        auto* chunk = reinterpret_cast<__m128i*>(data + i);
        _mm_storeu_si128(chunk, SwapVector<Mode>(_mm_loadu_si128(chunk)));
    }
    return vectorBytes;
}

bool ConvertTextureEndianness(uint32_t endianness, uint8_t* data, uint32_t bytes,
                              uint32_t texelBytes) {
    if (!IsSupportedGuestEndian(endianness)) return false;
    if (endianness == 0u) return true;
    if (!data || bytes == 0 || texelBytes == 0) return false;
    if (uint64_t(bytes) % uint64_t(texelBytes) != 0) return false;
    switch (endianness) {
        case 1u:
            for (uint32_t i = SwapTextureVectors<1>(data, bytes); bytes - i >= 2; i += 2)
                std::swap(data[i], data[i + 1]);
            return true;
        case 2u:
            for (uint32_t i = SwapTextureVectors<2>(data, bytes); bytes - i >= 4; i += 4) {
                std::swap(data[i], data[i + 3]);
                std::swap(data[i + 1], data[i + 2]);
            }
            return true;
        case 3u:
            for (uint32_t i = SwapTextureVectors<3>(data, bytes); bytes - i >= 4; i += 4) {
                std::swap(data[i], data[i + 2]);
                std::swap(data[i + 1], data[i + 3]);
            }
            return true;
        default:
            return false;
    }
}

namespace {
TextureRefusalCallback g_refusalFn = nullptr;
void* g_refusalUser = nullptr;
uint32_t g_refusalFired[64] = {};
uint64_t g_refusalCounts[32] = {};

uint64_t g_importCounts[64] = {};
uint64_t g_importAccepted[64] = {};
uint32_t g_importLastMode[64] = {};
uint64_t g_importTotal = 0;
uint64_t g_importAcceptedTotal = 0;
}

void SetTextureRefusalCallback(TextureRefusalCallback fn, void* user) {
    g_refusalFn = fn;
    g_refusalUser = user;
}
void ClearTextureRefusalCallback() { g_refusalFn = nullptr; g_refusalUser = nullptr; }

uint64_t TextureRefusalCount(TextureRefusal refusal) {
    const uint32_t i = static_cast<uint32_t>(refusal);
    return i < 32u ? g_refusalCounts[i] : 0u;
}

void NoteTextureRefusal(const TextureImportPlan& plan) {
    const uint32_t r = static_cast<uint32_t>(plan.refusal);
    if (r < 32u) g_refusalCounts[r]++;

    if (plan.xenosFormat < 64u) g_importCounts[plan.xenosFormat]++;
    if (!g_refusalFn) return;
    if (plan.xenosFormat < 64u &&
        g_refusalFired[plan.xenosFormat] < kMaxRefusalCallbacksPerFormat) {
        g_refusalFired[plan.xenosFormat]++;
        g_refusalFn(g_refusalUser, plan);
    }
}

void NoteTextureImport(const TextureImportPlan& plan) {
    if (plan.xenosFormat < 64u) {
        g_importCounts[plan.xenosFormat]++;
        g_importAccepted[plan.xenosFormat]++;
        g_importLastMode[plan.xenosFormat] = static_cast<uint32_t>(plan.mode);
    }
    g_importTotal++;
    g_importAcceptedTotal++;
}

uint64_t TextureImportCount(uint32_t xenosFormat) {
    return xenosFormat < 64u ? g_importCounts[xenosFormat] : 0u;
}
uint64_t TextureImportCountTotal() { return g_importTotal; }
uint64_t TextureImportAcceptedCount(uint32_t xenosFormat) {
    return xenosFormat < 64u ? g_importAccepted[xenosFormat] : 0u;
}
uint64_t TextureImportAcceptedTotal() { return g_importAcceptedTotal; }
TextureUploadMode TextureImportLastMode(uint32_t xenosFormat) {
    if (xenosFormat >= 64u) return TextureUploadMode::Refused;
    const uint32_t m = static_cast<uint32_t>(g_importLastMode[xenosFormat]);
    return m <= static_cast<uint32_t>(TextureUploadMode::CpuExpand)
               ? static_cast<TextureUploadMode>(m)
               : TextureUploadMode::Refused;
}

const char* TextureRefusalName(TextureRefusal refusal) {
    switch (refusal) {
        case TextureRefusal::None: return "none";
        case TextureRefusal::UnknownFormatCode: return "unknown_format_code";
        case TextureRefusal::NoHostFormat: return "no_host_format";
        case TextureRefusal::NonPowerOfTwoBlock: return "non_power_of_two_block";
        case TextureRefusal::ZeroExtent: return "zero_extent";
        case TextureRefusal::ExtentTooLarge: return "extent_too_large";
        case TextureRefusal::PackedMipLayout: return "packed_mip_layout";
        case TextureRefusal::EndianOnBlockCompressed: return "endian_on_block_compressed";
        case TextureRefusal::DepthCubeNotUploadable: return "depth_or_cube_not_uploadable";
        case TextureRefusal::UntileRefused: return "untile_refused";
        case TextureRefusal::ExpanderMismatch: return "expander_mismatch";
        default: return "unknown";
    }
}

namespace {

struct Bc1ProbeState {
    uint32_t width = 0;
    uint64_t fired = 0;
};
Bc1ProbeState g_bc1Probe;
inline bool Bc1ProbeEnabled() {
    static const bool kOn = [] {
        const char* e = std::getenv("MCLA_TEXDEC_PROBE");
        return e && e[0] == '1';
    }();
    return kOn;
}

inline uint8_t Expand5To8(uint8_t v) {
    return uint8_t((uint32_t(v) << 3) | (uint32_t(v) >> 2));
}
inline uint8_t Expand6To8(uint8_t v) {
    return uint8_t((uint32_t(v) << 2) | (uint32_t(v) >> 4));
}
inline uint8_t Expand4To8(uint8_t v) { return uint8_t((uint32_t(v) << 4) | v); }

inline uint16_t LoadU16LE(const uint8_t* p) {
    return uint16_t(uint32_t(p[0]) | (uint32_t(p[1]) << 8));
}
inline uint32_t LoadU32LE(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
           (uint32_t(p[3]) << 24);
}

void DecodeBc1Block(const uint8_t* blk, uint8_t out[16 * 4]) {
    const uint16_t c0 = LoadU16LE(blk);
    const uint16_t c1 = LoadU16LE(blk + 2);
    uint8_t pal[4][4] = {};
    auto unpack = [](uint16_t c, uint8_t* d) {
        d[0] = Expand5To8(uint8_t((c >> 11) & 0x1Fu));
        d[1] = Expand6To8(uint8_t((c >> 5) & 0x3Fu));
        d[2] = Expand5To8(uint8_t(c & 0x1Fu));
        d[3] = 255;
    };
    unpack(c0, pal[0]);
    unpack(c1, pal[1]);
    if (Bc1ProbeEnabled() && g_bc1Probe.width >= 128u) {
        if (g_bc1Probe.fired < 8u || (g_bc1Probe.fired % 1000u) == 0u) {
            std::fprintf(stderr,
                "[MCLA_TEXDEC_PROBE] BC1 w=%u c0=%04X c1=%04X "
                "pal0=(%u,%u,%u,%u) pal1=(%u,%u,%u,%u)\n",
                g_bc1Probe.width, unsigned(c0), unsigned(c1),
                unsigned(pal[0][0]), unsigned(pal[0][1]), unsigned(pal[0][2]),
                unsigned(pal[0][3]),
                unsigned(pal[1][0]), unsigned(pal[1][1]), unsigned(pal[1][2]),
                unsigned(pal[1][3]));
        }
        ++g_bc1Probe.fired;
    }
    if (c0 > c1) {
        for (int i = 0; i < 3; ++i) {
            pal[2][i] = uint8_t((2 * pal[0][i] + pal[1][i]) / 3);
            pal[3][i] = uint8_t((2 * pal[1][i] + pal[0][i]) / 3);
        }
        pal[2][3] = pal[3][3] = 255;
    } else {
        for (int i = 0; i < 3; ++i) {
            pal[2][i] = uint8_t((pal[0][i] + pal[1][i]) / 2);
            pal[3][i] = 0;
        }
        pal[2][3] = 255;
        pal[3][3] = 0;
    }
    const uint32_t idx = LoadU32LE(blk + 4);
    for (int i = 0; i < 16; ++i)
        std::memcpy(&out[i * 4], pal[uint8_t((idx >> (i * 2)) & 3u)], 4);
}

static bool BcOpaqueTailEnabled() {
    static const bool on = [] {
        const char* e = std::getenv("MCLA_BC3_OLD");
        return !(e && e[0] == '1');
    }();
    return on;
}
void DecodeBcOpaqueColourBlock(const uint8_t* blk, uint8_t out[16 * 4]) {
    const uint16_t c0 = LoadU16LE(blk);
    const uint16_t c1 = LoadU16LE(blk + 2);
    if (!BcOpaqueTailEnabled()) {
        DecodeBc1Block(blk, out);
        return;
    }
    uint8_t pal[4][4] = {};
    auto unpack = [](uint16_t c, uint8_t* d) {
        d[0] = Expand5To8(uint8_t((c >> 11) & 0x1Fu));
        d[1] = Expand6To8(uint8_t((c >> 5) & 0x3Fu));
        d[2] = Expand5To8(uint8_t(c & 0x1Fu));
        d[3] = 255;
    };
    unpack(c0, pal[0]);
    unpack(c1, pal[1]);
    for (int i = 0; i < 3; ++i) {
        pal[2][i] = uint8_t((2 * pal[0][i] + pal[1][i]) / 3);
        pal[3][i] = uint8_t((2 * pal[1][i] + pal[0][i]) / 3);
    }
    pal[2][3] = pal[3][3] = 255;
    const uint32_t idx = LoadU32LE(blk + 4);
    for (int i = 0; i < 16; ++i)
        std::memcpy(&out[i * 4], pal[uint8_t((idx >> (i * 2)) & 3u)], 4);
}

void DecodeBc2Block(const uint8_t* blk, uint8_t out[16 * 4]) {
    uint8_t colour[16 * 4];
    DecodeBcOpaqueColourBlock(blk + 8, colour);
    for (int i = 0; i < 16; ++i) {
        const uint32_t a = blk[i >> 1];
        out[i * 4 + 0] = colour[i * 4 + 0];
        out[i * 4 + 1] = colour[i * 4 + 1];
        out[i * 4 + 2] = colour[i * 4 + 2];
        out[i * 4 + 3] = Expand4To8(uint8_t((i & 1) ? (a >> 4) : (a & 0x0Fu)));
    }
}

void DecodeBc3Block(const uint8_t* blk, uint8_t out[16 * 4]) {
    uint8_t alpha[8];
    alpha[0] = blk[0];
    alpha[1] = blk[1];
    if (alpha[0] > alpha[1]) {
        for (int i = 2; i < 8; ++i)
            alpha[i] = uint8_t(((8 - i) * alpha[0] + (i - 1) * alpha[1]) / 7);
    } else {
        for (int i = 2; i < 6; ++i)
            alpha[i] = uint8_t(((6 - i) * alpha[0] + (i - 1) * alpha[1]) / 5);
        alpha[6] = 0;
        alpha[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= uint64_t(blk[2 + i]) << (i * 8);
    uint8_t colour[16 * 4];
    DecodeBcOpaqueColourBlock(blk + 8, colour);
    for (int i = 0; i < 16; ++i) {
        std::memcpy(&out[i * 4], &colour[i * 4], 3);
        out[i * 4 + 3] = alpha[uint8_t((bits >> (i * 3)) & 7u)];
    }
}

void DecodeBc4Block(const uint8_t* blk, uint8_t out[16]) {
    uint8_t v[8];
    v[0] = blk[0];
    v[1] = blk[1];
    if (v[0] > v[1]) {
        for (int i = 2; i < 8; ++i)
            v[i] = uint8_t(((8 - i) * v[0] + (i - 1) * v[1]) / 7);
    } else {
        for (int i = 2; i < 6; ++i)
            v[i] = uint8_t(((6 - i) * v[0] + (i - 1) * v[1]) / 5);
        v[6] = 0;
        v[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= uint64_t(blk[2 + i]) << (i * 8);
    for (int i = 0; i < 16; ++i) out[i] = v[uint8_t((bits >> (i * 3)) & 7u)];
}

void DecodeDXT3ANibbleBlock(const uint8_t* blk, uint8_t out[16]) {
    for (uint32_t y = 0; y < 4u; ++y) {
        const uint16_t row = LoadU16LE(blk + 2u * y);
        for (uint32_t x = 0; x < 4u; ++x) {
            const uint8_t n = uint8_t((row >> (x * 4u)) & 0x0Fu);
            out[y * 4u + x] = uint8_t(n | uint8_t(n << 4));
        }
    }
}

void DecodeDXT3AAs1111Block(const uint8_t* blk, uint8_t out[16 * 2]) {
    for (uint32_t y = 0; y < 4u; ++y) {
        const uint16_t row = LoadU16LE(blk + 2u * y);
        for (uint32_t x = 0; x < 4u; ++x) {
            const uint8_t n = uint8_t((row >> (x * 4u)) & 0x0Fu);
            const uint16_t px = uint16_t((((n & 1u) ? 0xFu : 0u) << 12) |
                                         ((n & 2u) ? 0xFu : 0u) |
                                         (((n & 4u) ? 0xFu : 0u) << 4) |
                                         (((n & 8u) ? 0xFu : 0u) << 8));
            out[(y * 4u + x) * 2u] = uint8_t(px & 0xFFu);
            out[(y * 4u + x) * 2u + 1u] = uint8_t(px >> 8);
        }
    }
}

void Decode565Block(const uint8_t* blk, uint8_t out[4]) {
    const uint16_t c = LoadU16LE(blk);
    out[0] = Expand5To8(uint8_t(c & 0x1Fu));
    out[1] = Expand6To8(uint8_t((c >> 5) & 0x3Fu));
    out[2] = Expand5To8(uint8_t((c >> 11) & 0x1Fu));
    out[3] = 255;
}

void Decode655Block(const uint8_t* blk, uint8_t out[4]) {
    const uint16_t c = LoadU16LE(blk);
    out[0] = Expand5To8(uint8_t(c & 0x1Fu));
    out[1] = Expand5To8(uint8_t((c >> 5) & 0x1Fu));
    out[2] = Expand6To8(uint8_t((c >> 10) & 0x3Fu));
    out[3] = 255;
}

void Decode1555Block(const uint8_t* blk, uint8_t out[4]) {
    const uint16_t c = LoadU16LE(blk);
    out[0] = Expand5To8(uint8_t(c & 0x1Fu));
    out[1] = Expand5To8(uint8_t((c >> 5) & 0x1Fu));
    out[2] = Expand5To8(uint8_t((c >> 10) & 0x1Fu));
    out[3] = uint8_t((c & 0x8000u) ? 255u : 0u);
}

inline void StoreU16LE(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v & 0xFFu);
    p[1] = uint8_t((v >> 8) & 0xFFu);
}

void Decode101111ToRGBA16(const uint8_t* blk, uint8_t out[8]) {
    const uint32_t v = LoadU32LE(blk);
    const uint32_t r11 = v & 0x7FFu;
    const uint32_t g11 = (v >> 11) & 0x7FFu;
    const uint32_t b10 = (v >> 22) & 0x3FFu;
    StoreU16LE(out + 0, uint16_t((r11 << 5) | (r11 >> 6)));
    StoreU16LE(out + 2, uint16_t((g11 << 5) | (g11 >> 6)));
    StoreU16LE(out + 4, uint16_t((b10 << 6) | (b10 >> 4)));
    StoreU16LE(out + 6, 0xFFFFu);
}

void Decode111110ToRGBA16(const uint8_t* blk, uint8_t out[8]) {
    const uint32_t v = LoadU32LE(blk);
    const uint32_t r10 = v & 0x3FFu;
    const uint32_t g11 = (v >> 10) & 0x7FFu;
    const uint32_t b11 = (v >> 21) & 0x7FFu;
    StoreU16LE(out + 0, uint16_t((r10 << 6) | (r10 >> 4)));
    StoreU16LE(out + 2, uint16_t((g11 << 5) | (g11 >> 6)));
    StoreU16LE(out + 4, uint16_t((b11 << 5) | (b11 >> 6)));
    StoreU16LE(out + 6, 0xFFFFu);
}

uint32_t Log2CeilU32(uint32_t v) {
    if (v <= 1u) return 0u;
    uint32_t l = 0u;
    while ((1u << l) < v && l < 31u) ++l;
    return l;
}

uint32_t PackedMipBaseLevel(uint32_t width, uint32_t height) {
    const uint32_t lw = Log2CeilU32(width);
    const uint32_t lh = Log2CeilU32(height);
    const uint32_t log2Size = std::min(lw, lh);
    return (log2Size > 4u) ? (log2Size - 4u) : 0u;
}

bool ComputePackedMipOffset(uint32_t width, uint32_t height,
                            uint32_t blockWidth, uint32_t blockHeight,
                            uint32_t mip,
                            uint32_t& outXBlocks, uint32_t& outYBlocks) {
    const uint32_t lw = Log2CeilU32(width);
    const uint32_t lh = Log2CeilU32(height);
    const uint32_t log2Size = std::min(lw, lh);
    if (log2Size > 4u + mip) {
        outXBlocks = 0u;
        outYBlocks = 0u;
        return false;
    }
    const uint32_t packedMipBase = (log2Size > 4u) ? (log2Size - 4u) : 0u;
    const uint32_t packedMip = mip - packedMipBase;
    uint32_t xTexels = 0u, yTexels = 0u;
    if (packedMip < 3u) {
        if (lw > lh) {
            xTexels = 0u;
            yTexels = 16u >> packedMip;
        } else {
            xTexels = 16u >> packedMip;
            yTexels = 0u;
        }
    } else {
        if (lw > lh) {
            xTexels = (1u << (lw - packedMipBase)) >> (packedMip - 2u);
            yTexels = 0u;
        } else {
            xTexels = 0u;
            yTexels = (1u << (lh - packedMipBase)) >> (packedMip - 2u);
        }
    }
    const uint32_t bw = blockWidth ? blockWidth : 1u;
    const uint32_t bh = blockHeight ? blockHeight : 1u;
    outXBlocks = xTexels / bw;
    outYBlocks = yTexels / bh;
    return true;
}

}

bool BcUploadEnabled() {
    static const bool on = [] {
        const char* e = std::getenv("MCLA_BC_UPLOAD");
        return e && e[0] == '1';
    }();
    return on;
}

bool BcUploadsNatively(uint32_t xenosFormat, uint32_t width, uint32_t height) {
    switch (xenosFormat) {
        case 18: case 19: case 20: case 51: case 52: case 53: case 59:
            return BcUploadEnabled() && (width & 3u) == 0u && (height & 3u) == 0u;
        default:
            return false;
    }
}

static bool PlanExpandsTo(uint32_t xenosFormat, uint32_t width, uint32_t height, uint32_t* outDxgi) {
    if (BcUploadsNatively(xenosFormat, width, height)) return false;
    switch (xenosFormat) {

        case 18: case 19: case 20: case 51: case 52: case 53:
            *outDxgi = kDxgiR8G8B8A8Unorm;
            return true;

        case 58: case 59:
            *outDxgi = kDxgiR8Unorm;
            return true;

        case 61:
            *outDxgi = kDxgiB4G4R4A4Unorm;
            return true;

        case 3: case 4: case 5: case 15:
            *outDxgi = kDxgiR8G8B8A8Unorm;
            return true;

        case 16: case 17: case 55: case 56:
            *outDxgi = kDxgiR16G16B16A16Unorm;
            return true;
        default:
            return false;
    }
}

TextureImportPlan PlanTextureImport(uint32_t xenosFormat, uint32_t width, uint32_t height,
                                    uint32_t depthOrArraySize, uint32_t mipMaxLevel,
                                    uint32_t endianness, bool tiled, bool packedMips,
                                    bool is3D, bool isDepthStencil) {
    TextureImportPlan plan = {};
    plan.xenosFormat = xenosFormat;
    const TextureFormatInfo* info = GetTextureFormatInfo(xenosFormat);
    plan.formatName = info ? info->name : "unknown";
    plan.arraySize = depthOrArraySize ? depthOrArraySize : 1u;
    if (!info) {
        plan.refusal = TextureRefusal::UnknownFormatCode;
        NoteTextureRefusal(plan);
        return plan;
    }
    plan.nativeDxgiFormat = info->dxgiFormat;
    plan.blockWidth = info->blockWidth;
    plan.blockHeight = info->blockHeight;
    plan.blockBytes = GetTextureBytesPerBlock(xenosFormat);
    plan.isBlockCompressed = info->isBlockCompressed;
    plan.isResolvable = info->isResolvable;
    (void)tiled;

    if (isDepthStencil) {
        plan.refusal = TextureRefusal::DepthCubeNotUploadable;
        NoteTextureRefusal(plan);
        return plan;
    }
    if (packedMips && (width <= 16u || height <= 16u)) {

        (void)ComputePackedMipOffset(width, height, info->blockWidth, info->blockHeight,
                                     0u, plan.packedOffsetX, plan.packedOffsetY);
    }
    if (width == 0 || height == 0 || plan.arraySize == 0) {
        plan.refusal = TextureRefusal::ZeroExtent;
        NoteTextureRefusal(plan);
        return plan;
    }

    const uint32_t maxDim = is3D ? 2048u : 8192u;
    if (width > maxDim || height > maxDim) {
        plan.refusal = TextureRefusal::ExtentTooLarge;
        NoteTextureRefusal(plan);
        return plan;
    }
    if (!IsSupportedGuestEndian(endianness)) {

        plan.refusal = TextureRefusal::NoHostFormat;
        NoteTextureRefusal(plan);
        return plan;
    }
    plan.guestEndianness = endianness;
    plan.needsByteSwap = endianness != 0u;

    if (plan.blockBytes == 0) {
        plan.refusal = TextureRefusal::NoHostFormat;
        NoteTextureRefusal(plan);
        return plan;
    }
    if ((plan.blockBytes & (plan.blockBytes - 1)) != 0 || plan.blockBytes > 64u) {
        plan.refusal = TextureRefusal::NonPowerOfTwoBlock;
        NoteTextureRefusal(plan);
        return plan;
    }

    uint32_t bx = 0, by = 0;
    if (GetTextureBlockSpan(xenosFormat, width, height, &bx, &by) == 0) {
        plan.refusal = TextureRefusal::ZeroExtent;
        NoteTextureRefusal(plan);
        return plan;
    }
    plan.blocksX = bx;
    plan.blocksY = by;
    plan.texelBytes = plan.blockBytes;
    plan.linearByteSize = uint32_t(uint64_t(bx) * by * plan.blockBytes * plan.arraySize);

    uint32_t maxLevel = 0;
    {
        const uint32_t m = width > height ? width : height;
        const uint32_t d = (is3D && plan.arraySize > m) ? plan.arraySize : m;
        for (uint32_t v = d; v > 1u; v >>= 1) maxLevel++;
    }
    plan.mipCount = (mipMaxLevel < maxLevel) ? (mipMaxLevel + 1u) : (maxLevel + 1u);

    if (info->dxgiFormat == kDxgiR8G8B8A8Unorm || info->dxgiFormat == kDxgiR8Unorm) {
        plan.importDxgiFormat = info->dxgiFormat;
        plan.mode = TextureUploadMode::ScalarCopy;
    } else if (info->dxgiFormat != 0) {
        uint32_t expandDxgi = 0;
        if (PlanExpandsTo(xenosFormat, width, height, &expandDxgi)) {
            plan.importDxgiFormat = expandDxgi;
            plan.mode = TextureUploadMode::CpuExpand;
        } else {

            plan.importDxgiFormat = info->dxgiFormat;
            plan.mode = info->isBlockCompressed ? TextureUploadMode::DirectBlockCopy
                                                : TextureUploadMode::ScalarCopy;
            plan.note = "backend gate must accept nativeDxgiFormat for a zero-copy import";
        }
    } else if (xenosFormat >= 27 && xenosFormat <= 29) {

        plan.importDxgiFormat = xenosFormat == 27 ? 54u : (xenosFormat == 28 ? 34u : 10u);
        plan.mode = TextureUploadMode::ScalarCopy;
        plan.note = "P1: EXPAND copied as native float";
    } else {

        plan.refusal = TextureRefusal::NoHostFormat;
        NoteTextureRefusal(plan);
        return plan;
    }
    plan.ok = true;

    NoteTextureImport(plan);
    return plan;
}

bool ExpandTextureToImportBytes(const TextureImportPlan& plan, const uint8_t* linear,
                                uint32_t linearBytes, std::vector<uint8_t>& out,
                                TextureRefusal* outRefusal) {
    if (outRefusal) *outRefusal = TextureRefusal::None;
    if (plan.mode != TextureUploadMode::CpuExpand) {
        if (outRefusal) *outRefusal = TextureRefusal::ExpanderMismatch;
        return false;
    }
    if (!linear || linearBytes < plan.linearByteSize) {
        if (outRefusal) *outRefusal = TextureRefusal::ExpanderMismatch;
        return false;
    }
    const uint32_t w = plan.blocksX * plan.blockWidth;
    if (Bc1ProbeEnabled()) g_bc1Probe.width = w;
    const uint32_t h = plan.blocksY * plan.blockHeight;
    const uint32_t bb = plan.blockBytes;
    const bool scalarPack = (plan.xenosFormat == 3 || plan.xenosFormat == 4 ||
                             plan.xenosFormat == 5 || plan.xenosFormat == 15);
    const bool scalarPack32To64 = (plan.xenosFormat == 16 || plan.xenosFormat == 17 ||
                                   plan.xenosFormat == 55 || plan.xenosFormat == 56);

    uint32_t outTexelBytes = 4u;
    if (plan.importDxgiFormat == kDxgiR8Unorm) {
        outTexelBytes = 1u;
    } else if (plan.importDxgiFormat == kDxgiB4G4R4A4Unorm) {
        outTexelBytes = 2u;
    } else if (plan.importDxgiFormat == kDxgiR16G16B16A16Unorm) {
        outTexelBytes = 8u;
    }

    const uint32_t bytesPerSlice = w * h * outTexelBytes;
    out.assign(size_t(bytesPerSlice) * plan.arraySize, 0u);

    for (uint32_t s = 0; s < plan.arraySize; ++s) {
        const uint8_t* src = linear + uint64_t(s) * plan.linearByteSize / plan.arraySize;
        uint8_t* dst = out.data() + size_t(s) * bytesPerSlice;
        if (scalarPack32To64) {
            const bool is111110 = (plan.xenosFormat == 17 || plan.xenosFormat == 56);
            for (uint32_t i = 0; i < w * h; ++i) {
                if (is111110) Decode111110ToRGBA16(src + i * 4u, dst + i * 8u);
                else          Decode101111ToRGBA16(src + i * 4u, dst + i * 8u);
            }
            continue;
        }
        if (scalarPack) {
            for (uint32_t i = 0; i < w * h; ++i) {
                uint8_t px[4];
                switch (plan.xenosFormat) {
                    case 3: Decode1555Block(src + i * 2u, px); break;
                    case 4: Decode565Block(src + i * 2u, px); break;
                    case 5: Decode655Block(src + i * 2u, px); break;
                    default: {

                        const uint16_t c = LoadU16LE(src + i * 2u);
                        px[0] = Expand4To8(uint8_t(c & 0x0Fu));
                        px[1] = Expand4To8(uint8_t((c >> 4) & 0x0Fu));
                        px[2] = Expand4To8(uint8_t((c >> 8) & 0x0Fu));
                        px[3] = Expand4To8(uint8_t((c >> 12) & 0x0Fu));
                        break;
                    }
                }
                std::memcpy(dst + i * 4u, px, 4);
            }
            continue;
        }
        for (uint32_t by = 0; by < plan.blocksY; ++by) {
            for (uint32_t bx = 0; bx < plan.blocksX; ++bx) {
                const uint8_t* blk = src + (size_t(by) * plan.blocksX + bx) * bb;

                uint8_t texels[16 * 4];
                uint32_t rowStride = 0;
                switch (plan.xenosFormat) {
                    case 18: case 51: DecodeBc1Block(blk, texels); rowStride = 4; break;
                    case 19: case 52: DecodeBc2Block(blk, texels); rowStride = 4; break;
                    case 20: case 53: DecodeBc3Block(blk, texels); rowStride = 4; break;
                    case 58:
                        DecodeDXT3ANibbleBlock(blk, texels);
                        rowStride = 1;
                        break;
                    case 59:
                        DecodeBc4Block(blk, texels);
                        rowStride = 1;
                        break;
                    case 61:
                        DecodeDXT3AAs1111Block(blk, texels);
                        rowStride = 2;
                        break;
                    default:
                        if (outRefusal) *outRefusal = TextureRefusal::NoHostFormat;
                        out.clear();
                        return false;
                }
                for (uint32_t r = 0; r < plan.blockHeight; ++r) {
                    const size_t rowBase =
                        (size_t(by * plan.blockHeight + r) * w + bx * plan.blockWidth) *
                        outTexelBytes;
                    std::memcpy(dst + rowBase, &texels[r * plan.blockWidth * rowStride],
                                size_t(plan.blockWidth) * rowStride);
                }
            }
        }
    }
    return true;
}

namespace {

inline uint32_t Bits(uint32_t v, uint32_t lo, uint32_t width) {
    const uint32_t w = width >= 32u ? 32u : width;
    return w ? ((v >> lo) & ((1u << w) - 1u)) : 0u;
}

inline int32_t Sbits(uint32_t v, uint32_t lo, uint32_t width) {
    if (width == 0 || width >= 32u) return int32_t(v);
    const uint32_t raw = Bits(v, lo, width);
    const uint32_t signBit = 1u << (width - 1u);
    return int32_t((raw ^ signBit) - signBit);
}
inline uint32_t BeU32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) |
           uint32_t(p[3]);
}
inline uint32_t NextPow2(uint32_t v) {
    if (v <= 1u) return 1u;
    uint32_t n = 1u;
    while (n < v && n < 0x40000000u) n <<= 1;
    return n;
}

}

bool DecodeGuestTextureDescriptor(const uint8_t* be24, GuestTextureDesc& out) {
    out = GuestTextureDesc{};
    if (!be24) {
        out.refusal = "null descriptor";
        return false;
    }
    for (uint32_t i = 0; i < 6; ++i) {
        out.rawDwords[i] = BeU32(be24 + i * 4u);
    }
    const uint32_t d0 = out.rawDwords[0], d1 = out.rawDwords[1];
    const uint32_t d2 = out.rawDwords[2], d3 = out.rawDwords[3];
    const uint32_t d4 = out.rawDwords[4], d5 = out.rawDwords[5];

    if (Bits(d0, 0, 2) != 2u) {
        out.refusal = "fetch constant type is not kTexture";
        return false;
    }
    out.sign[0] = static_cast<GuestTextureSign>(Bits(d0, 2, 2));
    out.sign[1] = static_cast<GuestTextureSign>(Bits(d0, 4, 2));
    out.sign[2] = static_cast<GuestTextureSign>(Bits(d0, 6, 2));
    out.sign[3] = static_cast<GuestTextureSign>(Bits(d0, 8, 2));
    out.clampU = static_cast<GuestClampMode>(Bits(d0, 10, 3));
    out.clampV = static_cast<GuestClampMode>(Bits(d0, 13, 3));
    out.clampW = static_cast<GuestClampMode>(Bits(d0, 16, 3));
    if (Bits(d0, 10, 3) > 7u || Bits(d0, 13, 3) > 7u || Bits(d0, 16, 3) > 7u) {
        out.refusal = "clamp mode out of range";
        return false;
    }
    out.pitchTexels = Bits(d0, 22, 9) << 5;
    out.tiled = Bits(d0, 31, 1) != 0;

    out.xenosFormat = Bits(d1, 0, 6);
    out.endianness = Bits(d1, 6, 2);
    out.stacked = Bits(d1, 10, 1) != 0;
    const uint32_t basePage = Bits(d1, 12, 20);
    out.hasBase = basePage != 0;
    out.baseAddress = (basePage << kTextureSubresourceAlignmentBytesLog2) |
                      (out.hasBase ? 0u : 0u);
    if (basePage == 0) {

        out.baseAddress = 0;
    }
    if (!GetTextureFormatInfo(out.xenosFormat)) {
        out.refusal = "unknown xenos texture format code";
        return false;
    }

    out.dimension = static_cast<GuestTextureDimension>(Bits(d5, 9, 2));
    const uint32_t dimRaw = static_cast<uint32_t>(out.dimension);
    if (dimRaw > 3u) {
        out.refusal = "data dimension out of range";
        return false;
    }
    switch (out.dimension) {
        case GuestTextureDimension::OneD:
            out.width = Bits(d2, 0, 24) + 1u;
            out.height = 1u;
            out.depthOrArraySize = 1u;
            out.depth = 1u;
            break;
        case GuestTextureDimension::TwoDOrStacked:
            out.width = Bits(d2, 0, 13) + 1u;
            out.height = Bits(d2, 13, 13) + 1u;
            out.depthOrArraySize = out.stacked ? (Bits(d2, 26, 6) + 1u) : 1u;
            out.depth = 1u;
            break;
        case GuestTextureDimension::ThreeD:
            out.width = Bits(d2, 0, 11) + 1u;
            out.height = Bits(d2, 11, 11) + 1u;
            out.depth = Bits(d2, 22, 10) + 1u;
            out.depthOrArraySize = out.depth;
            break;
        case GuestTextureDimension::Cube:
            out.width = Bits(d2, 0, 13) + 1u;
            out.height = Bits(d2, 13, 13) + 1u;
            out.depthOrArraySize = 6u;
            out.depth = 1u;
            break;
        default:
            out.refusal = "unhandled data dimension";
            return false;
    }
    if (out.width == 0 || out.height == 0 || out.depthOrArraySize == 0) {
        out.refusal = "zero extent (size field is stored minus one)";
        return false;
    }

    out.swizzle = Bits(d3, 1, 12);
    out.expAdjust = Sbits(d3, 13, 6);
    out.magFilter = static_cast<GuestTextureFilter>(Bits(d3, 19, 2));
    out.minFilter = static_cast<GuestTextureFilter>(Bits(d3, 21, 2));
    out.mipFilter = static_cast<GuestTextureFilter>(Bits(d3, 23, 2));
    out.anisoFilter = static_cast<GuestAnisoFilter>(Bits(d3, 25, 3));
    if (static_cast<uint32_t>(out.anisoFilter) == 6u) {

        out.refusal = "aniso filter code out of range";
        return false;
    }

    out.mipMinLevel = Bits(d4, 2, 4);
    out.mipMaxLevel = Bits(d4, 6, 4);
    out.lodBias = Sbits(d4, 12, 10);
    out.mipAddress = Bits(d5, 12, 20) << kTextureSubresourceAlignmentBytesLog2;

    out.borderColor = Bits(d5, 0, 2);
    out.forceBcWToMax = Bits(d5, 2, 1) != 0;
    out.anisoBias = Sbits(d5, 5, 4);
    out.packedMips = Bits(d5, 11, 1) != 0;

    static const bool s_mipMinLevelFix = [] {
        const char* e = std::getenv("MCLA_NO_MIP_MINLEVEL_FIX");
        return !(e && e[0] == '1');
    }();
    if (s_mipMinLevelFix && out.mipMinLevel > 0u) {
        if ((out.baseAddress != 0u && out.mipAddress == 0u) || out.baseAddress == out.mipAddress) {
            out.mipAddress = out.baseAddress;
            out.baseAddress = 0u;
            out.hasBase = false;
        }
    }
    const uint32_t biggest = out.width > out.height ? out.width : out.height;
    const uint32_t depthish = (out.dimension == GuestTextureDimension::ThreeD &&
                               out.depthOrArraySize > biggest)
                                  ? out.depthOrArraySize
                                  : biggest;
    uint32_t extentLevels = 0;
    for (uint32_t v = depthish; v > 1u; v >>= 1) extentLevels++;
    if (out.mipAddress == 0u) {
        out.mipMinLevel = 0u;
        out.mipMaxLevel = 0u;
    } else {
        if (out.mipMinLevel > extentLevels) out.mipMinLevel = extentLevels;
        if (out.mipMaxLevel > extentLevels) out.mipMaxLevel = extentLevels;
        if (out.mipMaxLevel < out.mipMinLevel) out.mipMaxLevel = out.mipMinLevel;
    }
    if (out.mipMaxLevel != 0u) {
        if (!out.hasBase && out.mipMinLevel == 0u) out.mipMinLevel = 1u;
    } else {
        out.mipAddress = 0u;
    }
    out.mipCount = out.mipMaxLevel + 1u;
    out.arraySize = (out.dimension == GuestTextureDimension::Cube) ? 6u
                                                                  : out.depthOrArraySize;
    out.valid = true;
    return true;
}

bool BuildGuestMipChain(const GuestTextureDesc& desc, TextureMipChain& out) {
    out = TextureMipChain{};

    if (!desc.valid || !desc.tiled) return false;
    if (desc.dimension != GuestTextureDimension::TwoDOrStacked || desc.stacked || desc.arraySize != 1)
        return false;
    const TextureFormatInfo* info = GetTextureFormatInfo(desc.xenosFormat);
    const bool is16Expand = (desc.xenosFormat >= 27u && desc.xenosFormat <= 29u);
    if (!info || (info->dxgiFormat == 0 && !is16Expand)) return false;
    const uint32_t bb = GetTextureBytesPerBlock(desc.xenosFormat);
    if (bb == 0 || (bb & (bb - 1)) != 0 || bb > 64u) return false;
    if (desc.mipCount == 0 || desc.mipCount > kTextureMaxMips) return false;
    const uint32_t bw = info->blockWidth, bh = info->blockHeight;
    const uint32_t packedLevel = desc.packedMips
                                     ? PackedMipBaseLevel(desc.width, desc.height)
                                     : 0xFFFFFFFFu;
    uint64_t guestRun = 0;
    uint64_t linRun = 0;
    bool havePackedTail = false;
    uint32_t packedTailGuestOffset = 0;
    uint32_t packedTailByteSize = 0;
    uint32_t packedTailPaddedBX = 0;
    uint32_t packedTailPaddedBY = 0;
    uint32_t packedTailRowPitch = 0;
    for (uint32_t l = 0; l < desc.mipCount; ++l) {
        TextureMipLevel& m = out.levels[l];

        const uint32_t hw = std::max(desc.width >> l, 1u);
        const uint32_t hh = std::max(desc.height >> l, 1u);
        uint32_t hbx = 0, hby = 0;
        if (GetTextureBlockSpan(desc.xenosFormat, hw, hh, &hbx, &hby) == 0) return false;
        m.blocksX = hbx;
        m.blocksY = hby;
        m.linearBytes = hbx * hby * bb;
        m.linearOffset = static_cast<uint32_t>(linRun);
        linRun += m.linearBytes;
        if (linRun > 0xFFFFFFFFull) return false;
        if (l == 0) {

            m.width = desc.width;
            m.height = desc.height;
            m.guestOffset = 0;
            m.byteSize = 0;
            continue;
        }

        m.width = std::max(NextPow2(desc.width) >> l, 1u);
        m.height = std::max(NextPow2(desc.height) >> l, 1u);
        if (desc.packedMips && l >= packedLevel) {
            if (!havePackedTail) {

                const uint32_t tailW = std::max(NextPow2(desc.width) >> packedLevel, 1u);
                const uint32_t tailH = std::max(NextPow2(desc.height) >> packedLevel, 1u);
                packedTailPaddedBX = ((tailW + bw - 1u) / bw + 31u) & ~31u;
                packedTailPaddedBY = ((tailH + bh - 1u) / bh + 31u) & ~31u;
                packedTailRowPitch = packedTailPaddedBX * bb;
                const uint64_t tailBytes = uint64_t(packedTailRowPitch) * packedTailPaddedBY;
                if (tailBytes == 0 || tailBytes > 0xFFFFFFFFull) return false;
                packedTailGuestOffset = static_cast<uint32_t>(guestRun);
                packedTailByteSize = static_cast<uint32_t>(tailBytes);
                guestRun += tailBytes;
                if (guestRun > 0xFFFFFFFFull) return false;
                havePackedTail = true;
            }
            if (!ComputePackedMipOffset(desc.width, desc.height, bw, bh, l,
                                        m.tileOffsetX, m.tileOffsetY)) {
                return false;
            }
            if (m.tileOffsetX + m.blocksX > packedTailPaddedBX ||
                m.tileOffsetY + m.blocksY > packedTailPaddedBY) {
                return false;
            }
            m.paddedBlocksX = packedTailPaddedBX;
            m.paddedBlocksY = packedTailPaddedBY;
            m.rowPitchBytes = packedTailRowPitch;
            m.byteSize = packedTailByteSize;
            m.guestOffset = packedTailGuestOffset;
            continue;
        }
        m.paddedBlocksX = ((m.width + bw - 1u) / bw + 31u) & ~31u;
        m.paddedBlocksY = ((m.height + bh - 1u) / bh + 31u) & ~31u;
        m.rowPitchBytes = m.paddedBlocksX * bb;
        const uint64_t levelBytes = uint64_t(m.rowPitchBytes) * m.paddedBlocksY;
        if (levelBytes == 0 || levelBytes > 0xFFFFFFFFull) return false;
        m.byteSize = static_cast<uint32_t>(levelBytes);
        m.guestOffset = static_cast<uint32_t>(guestRun);
        guestRun += levelBytes;
        if (guestRun > 0xFFFFFFFFull) return false;
    }
    out.levelCount = desc.mipCount;
    out.totalBytes = static_cast<uint32_t>(guestRun);
    out.linearTotal = static_cast<uint32_t>(linRun);
    out.valid = true;
    return true;
}

bool VerifyResolvableColumnMatchesXeniaColorFormat(uint32_t* offender) {

    static const uint32_t kXeniaColorFormat[] = {
        2, 3, 4, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 24, 25, 26,
        30, 31, 32, 36, 37, 38, 50, 54, 55, 56,
    };
    const size_t n = sizeof(kXeniaColorFormat) / sizeof(kXeniaColorFormat[0]);
    for (uint32_t f = 0; f < 64; ++f) {
        const TextureFormatInfo* info = GetTextureFormatInfo(f);
        if (!info) continue;
        bool inXenia = false;
        for (size_t i = 0; i < n; ++i) {
            if (kXeniaColorFormat[i] == f) { inXenia = true; break; }
        }
        if (info->isResolvable != inXenia) {
            if (offender) *offender = f;
            return false;
        }
    }
    return true;
}

TextureResolveDesc BuildResolveDesc(uint32_t xenosFormat, uint32_t width, uint32_t height,
                                    uint32_t sampleSelect, bool endianSwap, bool swapRedBlue,
                                    bool clearSource, uint32_t extentX, uint32_t extentY,
                                    uint32_t copyDestPitch, uint32_t copyDestHeight,
                                    uint32_t guestBaseAddress) {
    TextureResolveDesc d = {};
    d.xenosFormat = xenosFormat;
    const TextureFormatInfo* info = GetTextureFormatInfo(xenosFormat);
    d.formatName = info ? info->name : "unknown";
    if (!info) {
        d.refusal = "unknown xenos format code";
        return d;
    }

    if (info->name && (std::strcmp(info->name, "24_8") == 0 ||
                       std::strcmp(info->name, "24_8_FLOAT") == 0)) {
        d.isDepthResolve = true;
        d.refusal = "depth resolve needs a dedicated path (no sample averaging allowed)";
        return d;
    }

    if (!info->isResolvable) {
        d.refusal = "format is not EDRAM-resolvable";
        return d;
    }
    if (info->dxgiFormat == 0) {
        d.refusal = "no host resolve format";
        return d;
    }
    if (width == 0 || height == 0) {
        d.refusal = "zero extent";
        return d;
    }
    if (sampleSelect > static_cast<uint32_t>(GuestCopySampleSelect::AvgAll)) {
        d.refusal = "copy sample select out of range";
        return d;
    }
    d.valid = true;
    d.hostDxgiFormat = info->dxgiFormat;
    d.width = width;
    d.height = height;
    d.sampleSelect = sampleSelect;

    d.extent[0] = (extentX ? extentX : width);
    d.extent[1] = (extentY ? extentY : height);
    d.extent[2] = 1;
    d.copyDestPitch = copyDestPitch;
    d.copyDestHeight = copyDestHeight;
    d.endianSwap = endianSwap;
    d.swapRedBlue = swapRedBlue;
    d.clearSource = clearSource;
    d.guestBaseAddress = guestBaseAddress;
    return d;
}

namespace {

uint32_t ClampToAddressMode(GuestClampMode m, bool* usesBorder) {
    switch (m) {
        case GuestClampMode::Repeat: return kD3D12AddressModeWrap;
        case GuestClampMode::MirroredRepeat: return kD3D12AddressModeMirror;

        case GuestClampMode::MirrorClampToEdge:
        case GuestClampMode::MirrorClampToHalfway:
        case GuestClampMode::MirrorClampToBorder:
            return kD3D12AddressModeMirrorOnce;
        case GuestClampMode::ClampToEdge:
        case GuestClampMode::ClampToHalfway:
            return kD3D12AddressModeClamp;
        case GuestClampMode::ClampToBorder:
            *usesBorder = true;
            return kD3D12AddressModeBorder;
        default: return kD3D12AddressModeClamp;
    }
}

uint32_t AnisoToMaxAnisotropy(GuestAnisoFilter a) {
    switch (a) {
        case GuestAnisoFilter::Disabled:
        case GuestAnisoFilter::Max1x1: return 1u;
        case GuestAnisoFilter::Max2x1: return 2u;
        case GuestAnisoFilter::Max4x1: return 4u;
        case GuestAnisoFilter::Max8x1: return 8u;
        case GuestAnisoFilter::Max16x1: return 16u;
        default: return 1u;
    }
}

}

static std::atomic<uint32_t> g_hostAnisotropy{0};

void SetHostAnisotropy(uint32_t maxAnisotropy) {
    g_hostAnisotropy.store(maxAnisotropy > 16u ? 16u : maxAnisotropy, std::memory_order_relaxed);
}

HostSamplerDesc DecodeGuestSamplerState(const GuestTextureDesc& desc,
                                        const char** refusal) {
    HostSamplerDesc s = {};
    if (refusal) *refusal = nullptr;
    if (!desc.valid) {
        if (refusal) *refusal = "descriptor not decoded";
        return s;
    }

    GuestClampMode effectiveU = desc.clampU;
    GuestClampMode effectiveV = desc.clampV;
    GuestClampMode effectiveW = desc.clampW;
    if (desc.dimension == GuestTextureDimension::Cube) {
        effectiveU = effectiveV = effectiveW = GuestClampMode::ClampToEdge;
    } else if (desc.dimension == GuestTextureDimension::OneD) {
        effectiveV = effectiveW = GuestClampMode::ClampToEdge;
    } else if (desc.dimension == GuestTextureDimension::TwoDOrStacked) {
        effectiveW = GuestClampMode::ClampToEdge;
    }
    bool borderU = false, borderV = false, borderW = false;
    s.addressU = ClampToAddressMode(effectiveU, &borderU);
    s.addressV = ClampToAddressMode(effectiveV, &borderV);
    s.addressW = ClampToAddressMode(effectiveW, &borderW);

    s.mipLodBias = float(desc.lodBias) * (1.0f / 32.0f);

    const bool magPoint = desc.magFilter == GuestTextureFilter::Point;
    const bool minPoint = desc.minFilter == GuestTextureFilter::Point;

    const bool mipPoint = desc.mipFilter != GuestTextureFilter::Linear;
    s.maxAnisotropy = AnisoToMaxAnisotropy(desc.anisoFilter);

    const bool aniso = desc.anisoFilter != GuestAnisoFilter::Disabled &&
                       desc.anisoFilter != GuestAnisoFilter::UseFetchConst;

    s.filter = (minPoint ? 0u : 0x10u) | (magPoint ? 0u : 0x4u) | (mipPoint ? 0u : 0x1u);
    if (aniso) s.filter = kD3D12FilterAnisotropic;
    const uint32_t hostAniso = g_hostAnisotropy.load(std::memory_order_relaxed);
    if (hostAniso > 1u && (aniso || (!magPoint && !minPoint && !mipPoint && desc.mipMaxLevel != 0u))) {
        s.filter = kD3D12FilterAnisotropic;
        s.maxAnisotropy = std::max(s.maxAnisotropy, hostAniso);
    }

    s.minLod = (desc.mipMaxLevel != 0u) ? float(desc.mipMinLevel) : 0.0f;
    if (desc.mipFilter == GuestTextureFilter::BaseMap) {
        s.maxLod = s.minLod + (desc.anisoFilter == GuestAnisoFilter::Disabled ? 0.25f : 0.0f);
    } else {
        s.maxLod = 3.402823466e+38f;
    }

    if (borderU || borderV || borderW) {

        switch (desc.borderColor) {
            case 1u:
                s.borderColor[0] = s.borderColor[1] = s.borderColor[2] =
                    s.borderColor[3] = 1.0f;
                break;
            case 0u:
            default:
                s.borderColor[0] = s.borderColor[1] = s.borderColor[2] =
                    s.borderColor[3] = 0.0f;
                break;
        }
        if (desc.borderColor >= 2u && refusal)
            *refusal = "YCbCr border colour is not expressible; using black";
    }

    uint64_t h = 14695981039346656037ull;
    const uint64_t prime = 1099511628211ull;
    auto mix = [&h](uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (i * 8)) & 0xFFull;
            h *= prime;
        }
    };
    auto mixFloat = [&mix](float f) {
        if (f == 0.0f) f = 0.0f;
        uint32_t bits = 0u;
        std::memcpy(&bits, &f, 4);
        mix(bits);
    };
    mix(s.filter); mix(s.addressU); mix(s.addressV); mix(s.addressW);
    mix(s.maxAnisotropy); mix(s.comparisonFunc);
    mixFloat(s.mipLodBias);
    mixFloat(s.minLod);
    mixFloat(s.maxLod);
    for (int i = 0; i < 4; ++i) mixFloat(s.borderColor[i]);
    s.hash = h;
    return s;
}

}
