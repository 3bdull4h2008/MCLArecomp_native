#pragma once

#include <cstdint>

namespace mcla::native {

enum class VertexType : uint8_t {
    Unsupported = 0,
    Unorm8x4,
    Unorm2_10_10_10,
    R11G11B10Float,
    Unorm16,
    Unorm16x4,
    Float16,
    Float16x4,
    Int32,
    Int32x2,
    Int32x4,
    Float32,
    Float32x2,
    Float32x3,
    Float32x4,
};

struct VertexFormatDesc {
    bool valid = false;
    VertexType type = VertexType::Unsupported;
    uint8_t componentCount = 0;
    uint8_t componentBytes = 0;
    uint16_t totalBytes = 0;
    uint32_t dxgiFormat = 0;
    bool isFloat = false;
    bool isNormalized = false;
    bool isInteger = false;

    bool fromFetchConstant = false;
    uint32_t fetchConstantIndex = 0;
    uint32_t fetchConstantSelect = 0;
};

VertexFormatDesc DecodeVertexFormat(uint32_t vfCode);

VertexFormatDesc DecodeVertexFetch(uint32_t vfCode, uint32_t constIndex,
                                   uint32_t constIndexSelect = 0);

struct VertexFetchConstant {
    bool valid = false;
    bool isZero = false;
    uint16_t addressType = 0;
    uint32_t addressBytes = 0;
    uint16_t endian = 0;
    uint32_t sizeWords = 0;
};

VertexFetchConstant DecodeVertexFetchConstant(const uint8_t* p8);

const char* VertexFormatName(uint32_t vfCode);

uint32_t IndexElementBytes(uint32_t indexType);

uint64_t HashVertexDeclaration(const uint32_t* vfCodes, const uint8_t* usages,
                               const uint8_t* usageIndices, uint32_t count);

}
