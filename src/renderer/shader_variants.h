#pragma once

#include "renderer/shader_translator.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mcla::renderer {

struct ShaderVariantKey {
    uint32_t formatVersion = 1;
    uint32_t stage = 0;
    uint64_t programContentHash = 0;
    uint64_t inputDeclarationHash = 0;
    uint32_t inputLayoutCount = 0;
    uint32_t clipDisableMode = 0;
    uint32_t clipExtentW = 0;
    uint32_t clipExtentH = 0;
    uint64_t pairedVsContentHash = 0;
    uint32_t psNumReg = 0;
    int32_t paramGenReg = -1;
    uint32_t paramGenPrim = 0;
    uint32_t renderScale = 1;
    uint32_t ucpMask = 0;
    uint32_t ucpCullOnly = 0;
    uint32_t rt7e3Mask = 0;
    int32_t rtExpBias[4] = {0, 0, 0, 0};
    uint32_t xuvRsMask = 0;
    uint32_t xuvRsScale = 1;
    uint32_t vsModifierMask = 0;
    uint32_t psAlphaTestFunction = 7;
    uint32_t psAlphaReferenceRaw = 0;
    uint32_t psAlphaFlags = 0;
};

constexpr uint32_t kShaderVariantFormatVersion = 1;
constexpr uint32_t kShaderVariantHeaderSize = 152;
constexpr uint32_t kShaderVariantRecordSize = 216;
constexpr uint32_t kShaderVariantMaxContainerSize = 8u * 1024u * 1024u;
constexpr uint32_t kShaderVariantMaxHlslSize = 16u * 1024u * 1024u;
constexpr uint32_t kShaderVariantMaxRecords = 262144u;
constexpr uint32_t kShaderVariantMaxFileSize =
    kShaderVariantHeaderSize + kShaderVariantMaxRecords *
        (kShaderVariantRecordSize + kShaderVariantMaxContainerSize +
         kShaderVariantMaxHlslSize);

uint64_t ShaderVariantContentHash(const uint8_t* data, size_t size,
                                  uint64_t seed = 0xcbf29ce484222325ULL);

bool MakeShaderVariantKey(ShaderVariantKey& out, std::string& reason,
                          bool isVertex, const uint8_t* container,
                          size_t containerSize, uint64_t programContentHash,
                          const VertexInputSemantic* layout, size_t layoutCount,
                          uint64_t inputDeclarationHash,
                          bool applyClipDisableRescale, uint32_t clipExtentW,
                          uint32_t clipExtentH, const PixelShaderPairing* pairing,
                          const ShaderTranslateExtras* extras, uint32_t vsModifierMask,
                          bool haveAlphaTest, uint32_t alphaTestFunction,
                          uint32_t alphaReferenceRaw, uint32_t alphaFlags,
                          bool allowPostLoadAlphaTest);

bool ShaderVariantKeyEqual(const ShaderVariantKey& a, const ShaderVariantKey& b);

bool FindShaderVariant(const ShaderVariantKey& key, TranslatedShader& out,
                       uint64_t* matchedProgramHash = nullptr);

bool DumpShaderVariant(const ShaderVariantKey& key, const TranslatedShader& shader,
                       const uint8_t* container, size_t containerSize);

struct ShaderVariantCounters {
    uint64_t loadAttempts = 0;
    uint64_t loadsOk = 0;
    uint64_t loadsFailed = 0;
    uint64_t lookups = 0;
    uint64_t lookupDisabled = 0;
    uint64_t keyRefused = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t dumps = 0;
    uint64_t dumpDuplicates = 0;
    uint64_t dumpFailed = 0;
    uint64_t rejectedRecords = 0;
    uint64_t lookupChecksumFailures = 0;
    uint64_t dumpWriteFailures = 0;
    uint64_t dumpLockTimeouts = 0;
    uint64_t headerFailures = 0;
    uint64_t recordFailures = 0;
};

ShaderVariantCounters ShaderVariantCountersSnapshot();

void LogShaderVariantSummary(bool forceSummary = false);

}
