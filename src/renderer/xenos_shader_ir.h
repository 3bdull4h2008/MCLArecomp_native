#pragma once

#include "xenos_microcode.h"

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace mcla::renderer {

enum class RegisterSet : uint16_t {
    Bool = 0,
    Int4 = 1,
    Float4 = 2,
    Sampler = 3,
};

const char* RegisterSetName(RegisterSet set);

struct ConstantInfo {
    uint32_t nameOffset = 0;
    RegisterSet registerSet = RegisterSet::Float4;
    uint16_t registerIndex = 0;
    uint16_t registerCount = 0;
    uint16_t reserved = 0;
    uint32_t typeInfo = 0;
    uint32_t defaultValue = 0;
};

struct ConstantTypeInfo {
    uint16_t parameterClass = 0;
    uint16_t parameterType = 0;
    uint16_t rows = 0;
    uint16_t columns = 0;
    uint16_t elements = 0;
    uint16_t structMembers = 0;
    uint32_t structMemberInfo = 0;
};

constexpr size_t kTypeInfoSize = 24;
constexpr size_t kStructMemberInfoSize = 8;

struct ConstantEntry {
    std::string name;
    ConstantInfo info;
    ConstantTypeInfo type;
};

struct VertexInput {
    uint16_t usage = 0;
    uint16_t usageIndex = 0;
    uint16_t address = 0;
    uint16_t reg = 0;
};

struct PixelOutputs {
    bool color0 = false, color1 = false, color2 = false, color3 = false;
    bool depth = false;
};

struct IrInstruction {
    uint32_t address = 0;
    bool isFetch = false;

    uint8_t fetchFlagBits = 0;
    DecodedInstruction decoded;

    bool isMiniFetch() const { return (fetchFlagBits & 0x1) != 0; }
    bool isPredicatedFetch() const { return (fetchFlagBits & 0x2) != 0; }
};

struct ShaderProgram {
    bool isVertex = false;

    uint32_t flags = 0;
    uint32_t virtualSize = 0;
    uint32_t physicalSize = 0;

    uint32_t physicalOffset = 0;
    uint32_t shaderSize = 0;
    uint32_t fieldC = 0;
    uint32_t field10 = 0;
    uint32_t interpolatorInfo = 0;

    std::vector<ConstantEntry> constants;
    std::vector<VertexInput> vertexElements;
    std::vector<VertexInput> interpolators;

    bool vertexElementsDerived = false;
    bool interpolatorsDerived = false;
    PixelOutputs pixelOutputs;
    std::vector<uint32_t> float4DefaultValues;
    std::vector<uint32_t> int4DefaultValues;

    std::vector<IrInstruction> instructions;

    uint32_t interpolatorCount() const { return (interpolatorInfo >> 5) & 0x1F; }
    uint32_t svPosRegister() const { return (fieldC >> 8) & 0xFF; }

    uint32_t psNumReg = 0;

    uint32_t writesInterpolators = 0;
    bool writesInterpolator(uint32_t reg) const {
        return reg < 32u && (writesInterpolators & (1u << reg)) != 0u;
    }

    uint32_t registerStaticBound = 0;
    uint32_t dynamicAddressableRegCount = 0;
    bool usesRegisterDynamicAddressing = false;
};

bool ParseShaderProgram(const uint8_t* data, size_t size, ShaderProgram& out,
                        uint32_t psNumReg = 0u);

struct InterpolatorIntersection {
    bool vsKnown = false;
    uint32_t vsWritesInterpolators = 0;
    uint32_t psInputMask = 0;
    uint32_t psNumReg = 0;
    uint32_t staticBound = 0;
    uint32_t dynamicRegCount = 0;
    uint32_t interpolatorCount = 0;
    uint32_t intersected = 0;
    size_t candidatesBefore = 0;
    size_t kept = 0;
};

InterpolatorIntersection ApplyInterpolatorIntersection(ShaderProgram& ps,
                                                      const ShaderProgram* vs);

template <typename Fn>
size_t VisitShaderContainers(const uint8_t* data, size_t size, Fn&& cb) {
    size_t i = 0;
    size_t count = 0;
    while (i + 36 <= size) {
        uint32_t flags = AssembleBE32(data + i);
        uint32_t vsize = AssembleBE32(data + i + 4);
        uint32_t psize = AssembleBE32(data + i + 8);
        uint32_t field1C = AssembleBE32(data + i + 28);
        uint32_t field20 = AssembleBE32(data + i + 32);
        if ((flags & 0xFFFFFF00) == 0x102A1100 && field1C == 0 && field20 == 0 &&
            size_t(vsize) + size_t(psize) <= size - i) {
            if (!cb(i)) break;
            ++count;
            i += size_t(vsize) + size_t(psize);
        } else {
            i += 4;
        }
    }
    return count;
}

uint64_t ComputeShaderProgramHash(const ShaderProgram& prog);

}
