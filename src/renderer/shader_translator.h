#pragma once

#include "xenos_shader_ir.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mcla::renderer {

struct TranslatedShader {
    bool isVertex = false;
    uint64_t programHash = 0;
    std::string hlsl;
    std::vector<uint8_t> dxil;
    bool dxilOk = false;
    std::string error;

    uint64_t precompiledCacheHash = 0;
    bool precompiledAvailable = false;
    uint32_t precompiledDxilSize = 0;
    uint32_t precompiledSpecConstantsMask = 0;

    uint64_t instructionCount = 0;
    uint64_t unknownOpcodeCount = 0;
    uint64_t unsupportedOpcodeCount = 0;

    bool clipRescaleBaked = true;

    uint8_t psExportColorMask = 0;
    bool psExportsDepth = false;
};

bool ParseShaderContainer(const uint8_t* data, size_t size,
                          ShaderProgram& prog, TranslatedShader& out,
                          uint32_t psNumReg = 0u);

bool HashShaderContainer(const uint8_t* data, size_t size, bool& isVertex, uint64_t& programHash);

bool TranslateShader(const uint8_t* container, size_t size,
                     std::string_view commonHeader, TranslatedShader& out,
                     bool applyClipDisableRescale);

struct VertexInputRef {
    uint32_t usage = 0;
    uint32_t usageIndex = 0;
    uint32_t vertexFormat = 0;
    uint32_t stride = 0;
    int32_t offset = 0;
    uint32_t fetchSlot = 0;
    uint32_t slotIndex = 0;
};

const char* VertexUsageSemanticName(uint32_t usage);

struct VertexInputSemantic {
    uint32_t usage = 0;
    uint32_t usageIndex = 0;
};

struct PixelShaderPairing {

    const uint8_t* vsContainer = nullptr;
    size_t vsContainerSize = 0;

    uint32_t psNumReg = 0;
};

struct ShaderTranslateExtras {

    int32_t  paramGenReg = -1;
    uint32_t paramGenPrim = 0;
    uint32_t renderScale = 1;

    uint32_t ucpMask = 0;
    bool     ucpCullOnly = false;

    uint32_t rt7e3Mask = 0;

    int32_t rtExpBias[4] = {0, 0, 0, 0};

    uint32_t xuvRsMask = 0;
    uint32_t xuvRsScale = 1;
};

bool TranslateShaderPinned(const uint8_t* container, size_t size,
                          const VertexInputSemantic* layout, size_t layoutCount,
                          TranslatedShader& out, std::string& error,
                          bool applyClipDisableRescale,
                          const PixelShaderPairing* pairing = nullptr,
                          uint32_t clipExtW = 0, uint32_t clipExtH = 0,
                          const ShaderTranslateExtras* extras = nullptr);

bool SetClipDisableViewportExtent(uint32_t extentX, uint32_t extentY);

struct ClipDisableRescaleConstants {
    float scaleX = 0.0f, scaleY = 0.0f, scaleZ = 1.0f;
    float offsetX = 0.0f, offsetY = 0.0f, offsetZ = 0.0f;
    bool valid = false;
};

bool QueryClipDisableRescale(ClipDisableRescaleConstants* out);

extern const char* const kClipDisableRescaleGateNote;

std::vector<VertexInputRef> ReferencedVertexInputs(const ShaderProgram& prog);

uint8_t QueryPsExportColorMask(const ShaderProgram& prog);

enum class ClearChannelSource : uint8_t {
    Invalid = 0,
    Literal,
    PsConstant,
    VsConstant,
    VertexAttr,
};

struct ClearChannelExpr {
    ClearChannelSource source = ClearChannelSource::Invalid;
    float literal = 0.0f;
    float scale = 1.0f;
    float bias = 0.0f;
    uint16_t constReg = 0;
    uint8_t constComp = 0;
    uint8_t attrUsage = 0;
    uint8_t attrUsageIndex = 0;
    uint8_t attrComp = 0;
    bool saturate = false;
};

struct ClearPosAxisPlan {
    bool valid = false;
    bool fromVertexPos = false;
    uint8_t vertComp = 0;
    float inlineScale = 1.0f;
    float inlineOffset = 0.0f;
    int16_t scaleConstReg = -1;
    uint8_t scaleConstComp = 0;
    int16_t offsetConstReg = -1;
    uint8_t offsetConstComp = 0;
};

struct ClearVsPlan {
    bool eligible = false;
    uint8_t posUsage = 0;
    uint8_t posUsageIndex = 0;
    ClearPosAxisPlan oPos[4];
    uint32_t exportedInterpMask = 0;
    ClearChannelExpr interp[16][4];
};

struct ClearPsPlan {
    bool eligible = false;
    bool psPresent = false;
    bool writesColor0 = false;
    bool writesDepth = false;
    uint8_t writesColorMask = 0;
    ClearChannelExpr oC0[4];
    ClearChannelExpr oDepth;
};

struct ClearShaderClassification {
    bool eligible = false;
    ClearVsPlan vs;
    ClearPsPlan ps;
};

ClearShaderClassification ClassifyClearRectShaders(
    const ShaderProgram& vsProg,
    const ShaderProgram* psProg,
    const uint8_t* vsContainer = nullptr, size_t vsContainerSize = 0,
    const uint8_t* psContainer = nullptr, size_t psContainerSize = 0);

class DxcRuntime;

bool CompileShaderToDxil(const uint8_t* container, size_t size,
                         const DxcRuntime& dxc, TranslatedShader& out);

}
