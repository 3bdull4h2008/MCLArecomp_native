#pragma once

#include "renderer/trace_types.h"

#include <cstdint>

namespace mcla::native {

constexpr uint32_t kGrcFvfChannelCount = 18;

enum class GrcFvfChannelType : uint8_t {
    Nothing   = 0,
    Half2     = 1,
    Half3     = 2,
    Half4     = 3,
    FloatUnk  = 4,
    Float2    = 5,
    Float3    = 6,
    Float4    = 7,
    UByte4    = 8,
    Colour    = 9,
    Dec3N     = 10,
    Unk1      = 11, Unk2 = 12, Unk3 = 13, Unk4 = 14, Unk5 = 15,
};

struct GrcFvfChannel {
    uint8_t type = 0;
    bool present = false;
    bool valid = false;
    uint8_t componentCount = 0;
    uint8_t componentBytes = 0;
    uint8_t totalBytes = 0;
    uint32_t dxgiFormat = 0;
    bool isFloat = false;
    bool isNormalized = false;
    bool isInteger = false;
    uint8_t usage = 0;
    uint8_t usageIndex = 0;
    uint16_t byteOffset = 0;
};

struct GrcFvfDeclaration {
    bool valid = false;
    bool unknownChannel = false;
    bool sizeMismatch = false;
    bool countMismatch = false;
    uint32_t fvfMask = 0;
    uint8_t fvfSize = 0;
    uint8_t flags = 0;
    uint8_t dynamicOrder = 0;
    uint8_t channelCount = 0;
    uint64_t typesRaw = 0;
    uint16_t computedStride = 0;
    GrcFvfChannel channels[kGrcFvfChannelCount];
};

GrcFvfDeclaration DecodeGrcFvf(const GrcFvfDesc& desc);

struct GrcFvfLayoutEntry {
    uint8_t usage = 0;
    uint8_t usageIndex = 0;
    uint32_t dxgiFormat = 0;
    uint16_t byteOffset = 0;
    uint16_t stride = 0;
};

bool BuildGrcFvfLayout(const GrcFvfDeclaration& decl, GrcFvfLayoutEntry out[18],
                       uint32_t& count);

uint64_t HashGrcFvfDeclaration(const GrcFvfDeclaration& decl);

const char* GrcFvfChannelTypeName(uint8_t type);

}
