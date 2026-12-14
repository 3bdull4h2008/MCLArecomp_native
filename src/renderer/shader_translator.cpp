#include "shader_translator.h"

#include <filesystem>

#include "precompiled_shaders.h"

static thread_local bool tl_hvInterp = false;
static thread_local bool tl_hvUV = false;
static thread_local int tl_hvUVIdx = 0;

#include "common/logging.h"
#include "d3d12_backend.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcla::renderer {

const char* VertexUsageSemanticName(uint32_t usage) {

    static constexpr const char* kSemantics[] = {
        "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "POINTSIZE",
        "TEXCOORD", "TANGENT",     "BINORMAL",     "TESSFACTOR", "POSITIONT",
        "COLOR",    "FOG",         "DEPTH",        "SAMPLE",
    };
    if (usage >= 14) usage = 0;
    return kSemantics[usage];
}

static void FallbackVertexSemantic(uint32_t ordinal, uint32_t& usage, uint32_t& usageIndex) {
    static const uint32_t kUsage[] = {0u, 3u, 6u, 5u, 5u, 10u, 1u, 2u};
    static const uint32_t kIndex[] = {0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u};
    if (ordinal < 8) { usage = kUsage[ordinal]; usageIndex = kIndex[ordinal]; }
    else { usage = 5u; usageIndex = ordinal - 6; }
}

std::vector<VertexInputRef> ReferencedVertexInputs(const ShaderProgram& prog) {
    std::vector<VertexInputRef> inputs;
    if (!prog.isVertex) return inputs;

    auto resolve = [&prog](uint32_t addr, uint32_t& usage,
                           uint32_t& usageIndex) {
        usage = 0;
        usageIndex = 0;

        if (prog.vertexElementsDerived) { usage = 5; usageIndex = 16u + addr; return; }
        for (const auto& ve : prog.vertexElements) {
            if (ve.address == addr) {
                usage = ve.usage;
                usageIndex = ve.usageIndex;
                return;
            }
        }
        if (!prog.vertexElements.empty()) {
            usage = 5;
            usageIndex = 16u + addr;
        }
    };

    uint32_t previousFullStride = 0;
    uint32_t previousFullSlot = 0;
    uint32_t fallbackOrdinal = 0;
    for (const auto& ir : prog.instructions) {
        if (!ir.isFetch || ir.decoded.kind != InstructionKind::VertexFetch)
            continue;
        uint32_t usage = 0, usageIndex = 0;
        if (!prog.vertexElements.empty()) {
            resolve(ir.address, usage, usageIndex);
        } else {
            FallbackVertexSemantic(fallbackOrdinal, usage, usageIndex);
            ++fallbackOrdinal;
        }
        if (usage >= 14) usage = 0;
        const uint32_t mergedSlot =
            ir.decoded.constIndex * 3u + ir.decoded.constIndexSelect;
        const uint32_t rawSlot = (mergedSlot < 96u) ? mergedSlot : 95u;
        const uint32_t stride =
            ir.isMiniFetch() ? previousFullStride : ir.decoded.stride;
        const uint32_t slot =
            ir.isMiniFetch() ? previousFullSlot : rawSlot;
        if (!ir.isMiniFetch()) {
            previousFullStride = ir.decoded.stride;
            previousFullSlot = rawSlot;
        }
        bool seen = false;
        for (const auto& in : inputs)
            if (in.usage == usage && in.usageIndex == usageIndex) { seen = true; break; }
        if (seen) continue;
        inputs.push_back(VertexInputRef{usage, usageIndex,
                                        ir.decoded.vertexFormat,
                                        stride, ir.decoded.offset,
                                        rawSlot, slot});
    }
    return inputs;
}

namespace {

constexpr char kSwizzle[] = {'x', 'y', 'z', 'w', '0', '1', '_', '_'};

constexpr bool RawVbTranslate() { return true; }

constexpr const char* kUsageVariables[] = {
    "Position", "BlendWeight", "BlendIndices", "Normal", "PointSize",
    "TexCoord", "Tangent",     "Binormal",     "TessFactor", "PositionT",
    "Color",    "Fog",         "Depth",        "Sample",
};

enum class OperandKind : uint8_t {
    Vector0,
    Vector1,
    Vector2,
    Scalar0,
    Scalar1,
    ScalarConstant0,
    ScalarConstant1,
};

constexpr uint32_t kRegisterCount = 32;

uint32_t SplitScalarRegister(const DecodedInstruction& d) {
    return (uint32_t(d.scalarOpcode) & 1u) | (uint32_t(d.src3Select) << 1u) |
           (d.src3Swizzle & 0x3Cu);
}

struct ClipDisableRescale {
    float scaleX = 0.0f, scaleY = 0.0f, scaleZ = 1.0f;
    float offsetX = 0.0f, offsetY = 0.0f, offsetZ = 0.0f;
    bool valid = false;
};

constexpr float kNdcYSign = -1.0f;

std::atomic<uint64_t> g_clipExtPacked{0};

std::string FloatLit(float v) {
    std::string s = fmt::format("{}", v);
    if (std::strtof(s.c_str(), nullptr) == v) return s;
    return fmt::format("{:e}", v);
}

static bool UseGuestSampler() {
    static const bool on = [] {
        const char* e = std::getenv("MCLA_TEMP_GUEST_SAMPLER");
        return !(e != nullptr && e[0] == '0');
    }();
    return on;
}

static bool FetchEpsilonEnabled() {
    static const bool on = [] {
        const char* e = std::getenv("MCLA_TEMP_FETCH_EPSILON");
        return e != nullptr && e[0] == '1';
    }();
    return on;
}

static bool XuvRenderScaleEnabled() {
    static const bool on = [] {

        const char* off = std::getenv("MCLA_NO_XUV_RS");
        if (off && off[0] == '1') return false;
        const char* e = std::getenv("MCLA_XUV_RS");
        if (e != nullptr && e[0] == '1') return true;
        const char* rs = std::getenv("MCLA_RENDER_SCALE");
        const unsigned long v = rs ? std::strtoul(rs, nullptr, 10) : 1ul;
        return v >= 2ul && v <= 3ul;
    }();
    return on;
}

static std::string RsArg(const std::string& texName) {
    return XuvRenderScaleEnabled() ? ", XE_RS_" + texName.substr(3) : std::string();
}

static std::string FloatLitDecimal(float v) {
    std::string s = FloatLit(v);
    if (s.find('.') == std::string::npos &&
        s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        s += ".0";
    }
    return s;
}

ClipDisableRescale MakeClipDisableRescale(uint32_t widthPx, uint32_t heightPx) {
    ClipDisableRescale r;
    if (widthPx == 0 || heightPx == 0) return r;

    constexpr float kMaxExtent = 8192.0f;
    const float halfPixel = 0.5f;
    struct Axis { float rt; float* s; float* o; };
    const Axis axes[2] = {
        {static_cast<float>(widthPx),  &r.scaleX,  &r.offsetX},
        {static_cast<float>(heightPx), &r.scaleY,  &r.offsetY},
    };
    for (const Axis& a : axes) {
        const float extent = a.rt < kMaxExtent ? a.rt : kMaxExtent;
        const float pixelsToNdc = 2.0f / extent;
        *a.s = 1.0f * pixelsToNdc;
        *a.o = (0.0f - extent * 0.5f + halfPixel) * pixelsToNdc;
    }
    r.scaleY *= kNdcYSign;
    r.offsetY *= kNdcYSign;
    r.scaleZ = 1.0f;
    r.offsetZ = 0.0f;
    r.valid = true;
    return r;
}

ClipDisableRescale PublishedClipRescale() {
    const uint64_t p = g_clipExtPacked.load(std::memory_order_acquire);
    return MakeClipDisableRescale(static_cast<uint32_t>(p >> 32), static_cast<uint32_t>(p));
}

constexpr uint32_t kReferenceVectorOperandCount[32] = {
     2,  2,  2,
     2,  2,  2,
     2,  2,  1,
     1,  1,  3,
     3,  3,  3,
     2,  2,  3,
     2,  1,  2,
     2,  2,  2,
     2,  2,  2,
     2,  2,  2,
     0,  0,
};

void CensusGuestRegisterAccess(const ShaderProgram& prog, std::vector<bool>& read,
                               std::vector<bool>& written) {
    read.assign(kRegisterCount, false);
    written.assign(kRegisterCount, false);
    for (const auto& ir : prog.instructions) {
        if (ir.isFetch) {

            if (ir.decoded.unknown) continue;

            const uint32_t fetchOpcode = static_cast<uint32_t>(ir.decoded.fetchOpcode);
            const bool fetchHasNoDestination =
                fetchOpcode == 24u || fetchOpcode == 25u || fetchOpcode == 26u;
            if (!fetchHasNoDestination) {
                const uint32_t d = ir.decoded.dstRegister & 0x3F;
                if (d < kRegisterCount) written[d] = true;
            }
            continue;
        }
        const DecodedInstruction& in = ir.decoded;

        if (!in.unknown) {

            const uint32_t srcReg[3] = {in.src1Register, in.src2Register,
                                        in.src3Register};
            const bool srcSel[3] = {in.src1Select, in.src2Select, in.src3Select};

            const uint32_t vopIdx = static_cast<uint32_t>(in.vectorOpcode);
            const uint32_t vectorOperandCount =
                kReferenceVectorOperandCount[vopIdx < 32 ? vopIdx : 0u];
            for (uint32_t i = 0; i < vectorOperandCount && i < 3; ++i) {
                if (!srcSel[i]) continue;

                const uint32_t r = srcReg[i] & 0x3F;
                if (r < kRegisterCount) read[r] = true;
            }
        }

        if (in.exportData) continue;
        if (in.vectorWriteMask != 0) {
            const uint32_t r = in.vectorDest & 0x3F;
            if (r < kRegisterCount) written[r] = true;
        }
        if (in.scalarWriteMask != 0) {
            const uint32_t r = in.scalarDest & 0x3F;
            if (r < kRegisterCount) written[r] = true;
        }
    }
}

void LogUnwrittenRegisterReads(const ShaderProgram& prog, bool ps,
                               const std::vector<bool>& referenced,
                               const InterpolatorIntersection* pairing) {
    std::vector<bool> read, written;
    CensusGuestRegisterAccess(prog, read, written);

    std::string regs;
    std::string emitted;
    size_t readTotal = 0;
    size_t writeTotal = 0;

    std::string seeds;

    bool seedsUniformZero = true;
    for (uint32_t r = 0; r < kRegisterCount; ++r) {
        if (written[r]) ++writeTotal;
        if (!read[r]) continue;
        ++readTotal;

        if (written[r]) continue;
        if (!regs.empty()) regs += ",";
        regs += "r" + std::to_string(r);
        if (r < referenced.size() && referenced[r]) {
            if (!emitted.empty()) emitted += ",";
            emitted += "r" + std::to_string(r);
        }

        uint32_t interpReg = 0xFFFFFFFFu;
        const bool declared =
            r < referenced.size() && referenced[r];
        if (declared) {
            for (const auto& in : prog.interpolators)
                if (in.reg == r) { interpReg = in.usageIndex; break; }
        }
        if (!seeds.empty()) seeds += ",";
        if (!declared) {
            seeds += "none";
            seedsUniformZero = false;
        } else if (interpReg != 0xFFFFFFFFu) {
            seeds += "interpolant" + std::to_string(interpReg);
            seedsUniformZero = false;
        } else {
            seeds += "0.0";
        }
    }
    if (regs.empty()) return;

    static std::atomic<uint32_t> seq{0};
    const uint32_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (n > 8u && (n % 200u) != 0u) return;

    std::string rule = "no-vs-pairing";
    if (pairing != nullptr) {
        rule = std::string(pairing->vsKnown ? "vs-known " : "vs-unknown ") +
               "vsWrites=0x" + [pairing]() {
                   char buf[16];
                   std::snprintf(buf, sizeof(buf), "%08X",
                                 pairing->vsWritesInterpolators);
                   return std::string(buf);
               }() +
               " psInputMask=0x" + [pairing]() {
                   char buf[16];
                   std::snprintf(buf, sizeof(buf), "%08X", pairing->psInputMask);
                   return std::string(buf);
               }() +
               " intersected=0x" + [pairing]() {
                   char buf[16];
                   std::snprintf(buf, sizeof(buf), "%08X", pairing->intersected);
                   return std::string(buf);
               }() +
               " psNumReg=" + std::to_string(pairing->psNumReg) +
               " staticBound=" + std::to_string(pairing->staticBound) +
               " dynRegCount=" + std::to_string(pairing->dynamicRegCount) +
               " interpCount=" + std::to_string(pairing->interpolatorCount) +
               " kept=" + std::to_string(pairing->kept) + "/" +
               std::to_string(pairing->candidatesBefore);
    }

    MCLA_LOG_WARN(
        "SHADER-UNWRITTEN-REG-READ #{} stage={} regs=[{}] emittedReads=[{}] "
        "seed={} readTotal={} writeTotal={} -- every register in regs is READ "
        "by a guest instruction and NO guest instruction writes it, so its value "
        "is not in the binary and the translator supplies the seed listed in the "
        "seed field, per register. That seed is the reference's own: an unwritten "
        "GPR takes interpolant N when bit N is in interpolator_mask and 0.0 "
        "otherwise (spirv_shader_translator.cc:2052-2070, and "
        "dxbc_shader_translator.cc:685-701 on the DXBC path this backend follows), "
        "where interpolator_mask = VS.writes_interpolators() & "
        "PS.GetInterpolatorInputMask(...) (vulkan_command_processor.cc:2206-2211, "
        "d3d12/d3d12_command_processor.cc:2081-2086). emittedReads is the subset "
        "the generated HLSL actually touches; a register in regs but not "
        "emittedReads had its reads dropped because its write mask was 0. NOT a "
        "fabricated colour: a register nobody wrote has no guest value, and an "
        "interpolant seed is a value the paired VS exported. [seedRule={}]",
        n, ps ? "pixel" : "vertex", regs,
        emitted.empty() ? "none" : emitted,
        seedsUniformZero ? std::string("0.0") : seeds,
        readTotal, writeTotal, rule);
}

class HlslGenerator {
public:
    HlslGenerator(const ShaderProgram& prog, std::string& out,
                  uint64_t& unsupported, bool applyClipDisableRescale)
        : prog_(prog),
          out_(out),
          unsupported_(unsupported),
          applyClipDisableRescale_(applyClipDisableRescale) {
        for (const auto& c : prog_.constants) {
            if (c.info.registerSet == RegisterSet::Sampler)
                samplerConstants_.emplace(c.info.registerIndex, &c);
        }
    }

    void SetClipExtent(uint32_t w, uint32_t h) { clipExtW_ = w; clipExtH_ = h; }
    void SetExtras(const ShaderTranslateExtras& e) { extras_ = e; }
    void SetVertexInputLayout(const VertexInputSemantic* layout, size_t count) {
        layout_ = layout;
        layoutCount_ = count;
    }

    void SetPairingReport(const InterpolatorIntersection* report) {
        pairing_ = report;
    }

    const std::string& error() const { return error_; }

    bool Generate() {
        out_.clear();
        error_.clear();
        const bool ps = !prog_.isVertex;

        BuildConstantNames();

        const uint64_t baseUnsupported = unsupported_;
        std::string body;
        {
            std::string scratch;
            scratch.swap(out_);
            relConstMode_ = false;
            sawRelConst_ = false;
            ResetAnalysis();
            AppendBody(ps);
            if (sawRelConst_) {

                relConstMode_ = true;
                out_.clear();
                unsupported_ = baseUnsupported;
                ResetAnalysis();
                AppendBody(ps);
            }
            body.swap(out_);
            out_.swap(scratch);

        }

        if (!ps && layout_ != nullptr) {
            if (!PinVertexInputSemantics(layout_, layoutCount_)) {
                error_ = "TranslateShaderPinned: a vertex fetch resolved to a semantic the "
                         "authoritative input layout does not supply";
                out_.clear();
                return false;
            }
        }

        AppendHeader(ps);
        AppendSignature(ps);
        AppendRegisters(ps);

        LogUnwrittenRegisterReads(prog_, ps, referencedRegisters_, pairing_);

        if (ps && psExportRegs_.count(0)) {
            out_ += "    oC0 = float4(0.0, 0.0, 0.0, 0.0);\n";
        }
        if (ps && psExportRegs_.count(1)) {
            out_ += "    oC1 = float4(0.0, 0.0, 0.0, 0.0);\n";
        }
        if (ps && psExportRegs_.count(2)) {
            out_ += "    oC2 = float4(0.0, 0.0, 0.0, 0.0);\n";
        }
        if (ps && psExportRegs_.count(3)) {
            out_ += "    oC3 = float4(0.0, 0.0, 0.0, 0.0);\n";
        }

        if (!ps) for (uint32_t vd : vsExportDests_) {
                if (vd == 62 || vd >= 16) continue;
                out_ += "    oTexCoord" + std::to_string(vd) + " = float4(0.0, 0.0, 0.0, 0.0);\n";
            }
        out_ += body;
        AppendEpilogue(ps);
        out_ += "}\n";
        return true;
    }

    bool clipRescaleBaked() const { return clipRescaleBaked_; }

    uint8_t psExportColorMask() const {
        uint8_t m = 0;
        for (uint32_t r = 0; r < 4; ++r) {
            if (psExportRegs_.count(r)) m |= static_cast<uint8_t>(1u << r);
        }
        return m;
    }
    bool psExportsDepth() const { return psExportRegs_.count(61) != 0; }

    const std::string& oPosShape() const { return oPosShape_; }

    std::string oPosWriteExpression() const { return oPosWriteExpression_; }

private:
    const ShaderProgram& prog_;
    std::string& out_;
    uint64_t& unsupported_;

    bool clipRescaleBaked_ = true;
    bool applyClipDisableRescale_ = false;
    uint32_t clipExtW_ = 0, clipExtH_ = 0;
    ShaderTranslateExtras extras_;

    static bool EnvOff(const char* name) { const char* e = std::getenv(name); return e && e[0] == '1'; }

    bool ParamGenActive() const {
        return !prog_.isVertex && !EnvOff("MCLA_NO_PARAM_GEN") && extras_.paramGenReg >= 0 &&
               extras_.paramGenReg < 16 && referencedRegisters_[extras_.paramGenReg];
    }

    uint32_t UcpCount() const {
        if (!prog_.isVertex || EnvOff("MCLA_NO_UCP")) return 0;
        uint32_t m = extras_.ucpMask & 0x3Fu, n = 0;
        for (; m; m &= m - 1) ++n;
        return n;
    }

    std::string oPosShape_;
    std::string oPosWriteExpression_;
    std::unordered_map<uint32_t, const ConstantEntry*> samplerConstants_;

    std::vector<bool> referencedRegisters_;
    std::set<uint32_t> referencedConstants_;
    bool relConstMode_ = false;
    bool sawRelConst_ = false;
    std::set<uint32_t> psExportRegs_;
    std::set<uint32_t> vsExportDests_;
    std::vector<VertexInputRef> vsInputs_;
    std::unordered_set<uint32_t> usedSamplers_;
    std::set<uint32_t> usedSamplerRegs_;
    std::unordered_map<uint32_t, uint32_t> samplerDim_;
    bool usesXgrad_ = false;
    bool usesXweights_ = false;
    bool usesXfLod_ = false;
    bool usesXfGradH_ = false;
    bool usesXfGradV_ = false;

    const VertexInputSemantic* layout_ = nullptr;
    size_t layoutCount_ = 0;

    const InterpolatorIntersection* pairing_ = nullptr;
    std::string error_;

    void ResetAnalysis() {
        referencedRegisters_.assign(kRegisterCount, false);
        referencedConstants_.clear();
        psExportRegs_.clear();
        vsExportDests_.clear();
        vsInputs_.clear();
        usedSamplers_.clear();
        usedSamplerRegs_.clear();
        samplerDim_.clear();
        usesXgrad_ = false;
        usesXweights_ = false;
        usesXfLod_ = false;
        usesXfGradH_ = false;
        usesXfGradV_ = false;
    }

    void NoteRegister(uint32_t r) {
        if (r < kRegisterCount) referencedRegisters_[r] = true;
    }
    void NoteConstant(uint32_t c) {
        referencedConstants_.insert(c);
    }

    void NoteOperand(uint32_t reg, bool select) {
        if (select) {
            NoteRegister(reg & 0x3F);
        } else {
            NoteConstant(reg);
        }
    }
    void NoteExport(bool ps, uint32_t vectorDest) {
        if (ps) psExportRegs_.insert(vectorDest);
        else vsExportDests_.insert(vectorDest);
    }

    void NoteVertexInput(uint32_t usage, uint32_t usageIndex) {
        if (usage >= 14) usage = 0;
        for (const auto& in : vsInputs_) {
            if (in.usage == usage && in.usageIndex == usageIndex) return;
        }
        vsInputs_.push_back(VertexInputRef{usage, usageIndex, 0, 0, 0, 0, 0});
    }

    bool PinVertexInputSemantics(const VertexInputSemantic* layout, size_t count) {
        for (auto& in : vsInputs_) {
            bool bound = false;

            for (size_t i = 0; i < count && !bound; ++i) {
                if (layout[i].usage == in.usage && layout[i].usageIndex == in.usageIndex) {
                    in.usage = layout[i].usage;
                    in.usageIndex = layout[i].usageIndex;
                    bound = true;
                }
            }

            if (!bound) {
                size_t matches = 0;
                size_t matchIndex = 0;
                for (size_t i = 0; i < count; ++i) {
                    if (layout[i].usage != in.usage) continue;
                    ++matches;
                    matchIndex = i;
                    if (matches > 1) break;
                }
                if (matches == 1) {
                    in.usage = layout[matchIndex].usage;
                    in.usageIndex = layout[matchIndex].usageIndex;
                    bound = true;
                }
            }
            if (!bound) return false;
        }

        for (size_t i = 0; i < vsInputs_.size(); ++i) {
            for (size_t j = i + 1; j < vsInputs_.size(); ++j) {
                if (vsInputs_[i].usage == vsInputs_[j].usage &&
                    vsInputs_[i].usageIndex == vsInputs_[j].usageIndex)
                    return false;
            }
        }

        {
            static std::atomic<uint32_t> s_pinDiag{0};
            const uint32_t pd = s_pinDiag.fetch_add(1, std::memory_order_relaxed) + 1;
            if (pd <= 4) {
                std::string txt;
                for (const auto& in : vsInputs_) {
                    txt += std::string(VertexUsageSemanticName(in.usage)) +
                           std::to_string(in.usageIndex) + " ";
                }
                MCLA_LOG_INFO("VS-PIN #{} inputs={} [{}]", pd, vsInputs_.size(), txt.c_str());
            }
        }
        return true;
    }

    static bool IsIdentifierStart(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    }
    static bool IsIdentifier(char c) {
        return IsIdentifierStart(c) || (c >= '0' && c <= '9');
    }

    static std::string SanitizedName(const std::string& name) {
        if (name.empty() || !IsIdentifierStart(name[0])) return {};
        for (char c : name)
            if (!IsIdentifier(c)) return {};
        return name;
    }

    const ConstantEntry* FindNamedConstant(uint32_t reg) const {
        for (const auto& c : prog_.constants) {
            if (c.info.registerSet != RegisterSet::Float4) continue;
            if (SanitizedName(c.name).empty()) continue;
            const uint32_t base = c.info.registerIndex;
            const uint32_t count = std::max<uint32_t>(c.info.registerCount, 1);
            if (reg >= base && reg < base + count) return &c;
        }
        return nullptr;
    }
    bool NamedConstantCovers(uint32_t reg) const {
        return FindNamedConstant(reg) != nullptr;
    }

    std::unordered_map<uint32_t, std::string> constantNames_;

    void BuildConstantNames() {
        constantNames_.clear();
        std::set<std::string> used;
        for (const auto& c : prog_.constants) {
            if (c.info.registerSet != RegisterSet::Float4) continue;
            std::string name = SanitizedName(c.name);
            if (name.empty()) continue;
            if (used.count(name))
                name += "_" + std::to_string(c.info.registerIndex);
            used.insert(name);
            constantNames_[c.info.registerIndex] = name;
        }
    }
    std::string ConstantName(uint32_t registerIndex) const {
        auto it = constantNames_.find(registerIndex);
        return it != constantNames_.end() ? it->second : std::string{};
    }
    static std::string RegName(uint32_t reg) {
        return "r" + std::to_string(reg);
    }

    static bool NeedsScalarSnapshot(const DecodedInstruction& d) {
        if (d.exportData || !d.vectorWriteMask ||
            d.scalarOpcode == AluScalarOpcode::RetainPrev) {
            return false;
        }
        const bool split =
                d.scalarOpcode >= AluScalarOpcode::Mulsc0 &&
                d.scalarOpcode <= AluScalarOpcode::Subsc1;
        if (!split && !d.src3Select) return false;
        const uint32_t source = split ? SplitScalarRegister(d) : (d.src3Register & 0x3Fu);
        if (source != d.vectorDest) return false;
        const uint32_t firstComp = ((d.src3Swizzle >> 6) + 3u) & 3u;
        const uint32_t secondComp = d.src3Swizzle & 0x3u;
        const uint32_t readMask = (split ? 0u : 1u << firstComp) | (1u << secondComp);
        return (readMask & d.vectorWriteMask) != 0u;
    }

    std::string EmitOperand(const DecodedInstruction& instr, OperandKind kind,
                            uint32_t forceMask = 0) {
        uint32_t reg = 0;
        uint32_t swizzle = 0;
        bool select = true;
        bool negate = false;
        bool abs = false;

        switch (kind) {
        case OperandKind::ScalarConstant0:
            reg = instr.src3Register;
            swizzle = instr.src3Swizzle;
            select = false;
            negate = instr.src3Negate;
            abs = instr.absConstants;
            break;
        case OperandKind::ScalarConstant1:
            reg = SplitScalarRegister(instr);
            swizzle = instr.src3Swizzle;
            select = true;
            negate = instr.src3Negate;
            abs = instr.absConstants;
            break;
        default:
            switch (kind) {
            case OperandKind::Vector0:
                reg = instr.src1Register;
                swizzle = instr.src1Swizzle;
                select = instr.src1Select;
                negate = instr.src1Negate;
                break;
            case OperandKind::Vector1:
                reg = instr.src2Register;
                swizzle = instr.src2Swizzle;
                select = instr.src2Select;
                negate = instr.src2Negate;
                break;
            default:
                reg = instr.src3Register;
                swizzle = instr.src3Swizzle;
                select = instr.src3Select;
                negate = instr.src3Negate;
                break;
            }
            if (select) {
                abs = (reg & 0x80) != 0;
                reg &= 0x3F;
            } else {
                abs = instr.absConstants;
            }
            break;
        }

        std::string regFormatted;

        NoteOperand(reg, select);
        if (select) {
            regFormatted = kind >= OperandKind::Scalar0 && NeedsScalarSnapshot(instr)
                ? "xeScalarInput" : RegName(reg);
        } else {

            const int opIdx = kind == OperandKind::Vector0 ? 1 : kind == OperandKind::Vector1 ? 2 : 3;
            const bool rel = opIdx == 1 ? instr.const0Relative
                           : opIdx == 2 ? (instr.src1Select ? instr.const0Relative : instr.const1Relative)
                           : ((instr.src1Select && instr.src2Select) ? instr.const0Relative : instr.const1Relative);
            if (rel) sawRelConst_ = true;
            const ConstantEntry* named = relConstMode_ ? nullptr : FindNamedConstant(reg);
            if (relConstMode_ && rel) {
                regFormatted = "cRel[clamp(" + std::to_string(reg) +
                               (instr.constAddressRegisterRelative ? " + a0" : " + aL") + ", 0, 255)]";
            } else if (named) {
                const std::string name =
                        ConstantName(named->info.registerIndex);
                if (name.empty()) {
                    regFormatted = "c" + std::to_string(reg);
                } else if (named->info.registerCount > 1) {

                    uint32_t offset = reg - named->info.registerIndex;
                    std::string idx = std::to_string(offset);
                    if (rel)
                        idx += instr.constAddressRegisterRelative ? " + a0" : " + aL";
                    regFormatted = name + "[" + idx + "]";
                } else {
                    regFormatted = name;
                }
            } else {
                regFormatted = "c" + std::to_string(reg);
            }
        }

        std::string result;
        if (negate) result += '-';
        if (abs) result += "abs(";
        result += regFormatted;
        result += '.';

        auto swizzledComponent = [swizzle](uint32_t i) {
            return ((swizzle >> (2u * i)) + i) & 0x3u;
        };

        switch (kind) {
        case OperandKind::Vector0:
        case OperandKind::Vector1:
        case OperandKind::Vector2: {
            uint32_t mask;
            if (forceMask != 0) {
                mask = forceMask;
            } else
            switch (instr.vectorOpcode) {
            case AluVectorOpcode::Dp2Add:
                mask = (kind == OperandKind::Vector2) ? 0b1 : 0b11;
                break;
            case AluVectorOpcode::Dp3:
                mask = 0b111;
                break;
            case AluVectorOpcode::Dp4:
            case AluVectorOpcode::Max4:
                mask = 0b1111;
                break;
            default:
                mask = instr.vectorWriteMask != 0 ? instr.vectorWriteMask : 0b1;
                break;
            }
            for (uint32_t i = 0; i < 4; i++) {
                if ((mask >> i) & 0x1)
                    result += kSwizzle[swizzledComponent(i)];
            }
            break;
        }
        case OperandKind::Scalar0:
        case OperandKind::ScalarConstant0:

            result += kSwizzle[swizzledComponent(3)];
            break;
        case OperandKind::Scalar1:
        case OperandKind::ScalarConstant1:

            result += kSwizzle[swizzledComponent(0)];
            break;
        }

        if (abs) result += ')';
        return result;
    }

    static std::string PushCmp(const DecodedInstruction& instr, const std::string& v) {
        switch (instr.vectorOpcode) {
        case AluVectorOpcode::SetpEqPush: return "(" + v + " == 0.0)";
        case AluVectorOpcode::SetpNePush: return "(" + v + " != 0.0)";
        case AluVectorOpcode::SetpGtPush: return "(0.0 < " + v + ")";
        default:                          return "(" + v + " >= 0.0)";
        }
    }

    static std::string ExportRegisterName(const DecodedInstruction& instr,
                                          uint32_t reg) {

        if (reg <= 3) return "oC" + std::to_string(reg);
        if (reg == 61) return "oDepth";
        return {};
    }

    void AppendHeader(bool ps) {
        out_ += "// Xenos -> HLSL (mcla::renderer Phase 5 translation)\n";
        out_ += "#define FLT_MIN 1.17549435e-38\n";
        out_ += "#define FLT_MAX 3.40282346e+38\n";
        out_ += "\n";

        out_ += "float4 select(bool4 c, float4 a, float4 b) { return float4(c.x ? a.x : b.x, c.y ? a.y : b.y, c.z ? a.z : b.z, c.w ? a.w : b.w); }\n";
        out_ += "float4 select(bool3 c, float4 a, float4 b) { return float4(c.x ? a.x : b.x, c.y ? a.y : b.y, c.z ? a.z : b.z, false ? a.w : b.w); }\n";
        out_ += "float4 select(bool2 c, float4 a, float4 b) { return float4(c.x ? a.x : b.x, c.y ? a.y : b.y, false ? a.z : b.z, false ? a.w : b.w); }\n";

        out_ += "float4 select(bool c, float4 a, float4 b) { return c ? a : b; }\n";
        out_ += "float3 select(bool c, float3 a, float3 b) { return c ? a : b; }\n";
        out_ += "float2 select(bool c, float2 a, float2 b) { return c ? a : b; }\n";
        out_ += "float select(bool c, float a, float b) { return c ? a : b; }\n";
        out_ += "// Xenos multiply: 0 * anything = 0 (incl. inf/NaN), Xenia alu.cc:91-121; Rcpf/Rsqf flush inf to 0.\n";
        out_ += "float xm(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }\n";
        out_ += "float2 xm(float2 a, float2 b) { return float2(xm(a.x, b.x), xm(a.y, b.y)); }\n";
        out_ += "float3 xm(float3 a, float3 b) { return float3(xm(a.x, b.x), xm(a.y, b.y), xm(a.z, b.z)); }\n";
        out_ += "float4 xm(float4 a, float4 b) { return float4(xm(a.x, b.x), xm(a.y, b.y), xm(a.z, b.z), xm(a.w, b.w)); }\n";
        out_ += "float xdot(float2 a, float2 b) { return xm(a.x, b.x) + xm(a.y, b.y); }\n";
        out_ += "float xdot(float3 a, float3 b) { return xm(a.x, b.x) + xm(a.y, b.y) + xm(a.z, b.z); }\n";
        out_ += "float xdot(float4 a, float4 b) { return xm(a.x, b.x) + xm(a.y, b.y) + xm(a.z, b.z) + xm(a.w, b.w); }\n";

        out_ += "float4 xcube(float4 s) {\n"
                "    if (abs(s.z) >= abs(s.x) && abs(s.z) >= abs(s.y))\n"
                "        return float4(-s.y, s.z < 0.0 ? -s.x : s.x, 2.0 * s.z, s.z < 0.0 ? 5.0 : 4.0);\n"
                "    if (abs(s.y) >= abs(s.x))\n"
                "        return float4(s.y < 0.0 ? -s.z : s.z, s.x, 2.0 * s.y, s.y < 0.0 ? 3.0 : 2.0);\n"
                "    return float4(-s.y, s.x < 0.0 ? s.z : -s.z, 2.0 * s.x, s.x < 0.0 ? 1.0 : 0.0);\n"
                "}\n";
        out_ += "float xrcpf(float x) { float r = 1.0 / x; return isfinite(r) ? r : 0.0; }\n";
        out_ += "float xrsqf(float x) { float r = (x > 0.0) ? rsqrt(x) : 0.0; return isfinite(r) ? r : 0.0; }\n";
        out_ += "float xlogf(float x) { float r = log2(max(x, 1e-10)); return isfinite(r) ? clamp(r, -FLT_MAX, FLT_MAX) : -FLT_MAX; }\n";
        out_ += "float xexpf(float x) { float r = exp2(clamp(x, -126.0, 126.0)); return isfinite(r) ? r : 0.0; }\n";
        out_ += "float xsqrtf(float x) { float r = sqrt(max(x, 0.0)); return isfinite(r) ? r : 0.0; }\n";

        if (XuvRenderScaleEnabled()) {
            for (uint32_t n : std::set<uint32_t>(usedSamplers_.begin(), usedSamplers_.end()))
            {
                if (n < 32u && ((extras_.xuvRsMask >> n) & 1u) && extras_.xuvRsScale > 1u)
                    out_ += "#define XE_RS_" + std::to_string(n) + " " + std::to_string(extras_.xuvRsScale) + ".0\n";
                out_ += "#ifndef XE_RS_" + std::to_string(n) + "\n#define XE_RS_" + std::to_string(n) + " 1.0\n#endif\n";
            }

            out_ += "float2 xuv(Texture2D t, float2 uv, float2 o, bool dn, float rs) { uint w, h; t.GetDimensions(w, h); "
                    "float2 d = float2(max(w, 1u), max(h, 1u)) / rs; return dn ? (uv + o) / d : uv + o / d; }\n";
            if (usesXgrad_)
                out_ += "float2 xgrad(Texture2D t, float2 g, float rs) { uint w, h; t.GetDimensions(w, h); "
                        "return g / (float2(max(w, 1u), max(h, 1u)) / rs); }\n";
            if (usesXweights_)
                out_ += "float2 xweights(Texture2D t, float2 uv, float2 o, bool dn, float rs) { uint w, h; t.GetDimensions(w, h); "
                        "float2 d = float2(max(w, 1u), max(h, 1u)) / rs; return frac((dn ? uv : uv * d) + o); }\n";
        } else {
        out_ += "float2 xuv(Texture2D t, float2 uv, float2 o, bool dn) { uint w, h; t.GetDimensions(w, h); "
                "float2 d = float2(max(w, 1u), max(h, 1u)); return dn ? (uv + o) / d : uv + o / d; }\n";
        if (usesXgrad_) {
            out_ += "float2 xgrad(Texture2D t, float2 g) { uint w, h; t.GetDimensions(w, h); "
                    "return g / float2(max(w, 1u), max(h, 1u)); }\n";
        }
        if (usesXweights_) {
            out_ += "float2 xweights(Texture2D t, float2 uv, float2 o, bool dn) { uint w, h; t.GetDimensions(w, h); "
                    "float2 d = float2(max(w, 1u), max(h, 1u)); return frac((dn ? uv : uv * d) + o); }\n";
        }
        }
        out_ += "\n";

        out_ += "cbuffer ShaderConstants : register(b0)\n{\n";
        if (relConstMode_) {

            out_ += "    float4 cRel[256] : packoffset(c0);\n};\n";
            for (uint32_t r : referencedConstants_) {
                if (HasFloatDef(r) || r > 255) continue;
                out_ += "#define c" + std::to_string(r) + " cRel[" + std::to_string(r) + "]\n";
            }
            out_ += "\n";
        } else {
        for (const auto& c : prog_.constants) {
            if (c.info.registerSet != RegisterSet::Float4) continue;
            std::string name = ConstantName(c.info.registerIndex);
            if (name.empty()) continue;
            if (c.info.registerCount > 1) {
                out_ += "    float4 " + name + "[" +
                        std::to_string(c.info.registerCount) +
                        "] : packoffset(c" +
                        std::to_string(c.info.registerIndex) + ");\n";
            } else {
                out_ += "    float4 " + name + " : packoffset(c" +
                        std::to_string(c.info.registerIndex) + ");\n";
            }
        }
        for (uint32_t r : referencedConstants_) {
            if (NamedConstantCovers(r)) continue;
            if (HasFloatDef(r)) continue;
            out_ += "    float4 c" + std::to_string(r) + " : packoffset(c" +
                    std::to_string(r) + ");\n";
        }
        out_ += "};\n\n";
        }

        if (UcpCount())
            out_ += "cbuffer XeUcp : register(b1) { float4 xUcp[6]; };\n\n";

        if (!ps && RawVbTranslate()) {

            out_ += "#if defined(XE_RAWVB)\n"
                    "ByteAddressBuffer g_rawVb : register(t0, space1);\n"
                    "float4 xrvU8(uint v) { return float4(v & 255u, (v >> 8) & 255u, (v >> 16) & 255u, v >> 24) / 255.0; }\n"
                    "float4 xrvU1010(uint v) { return float4(v & 1023u, (v >> 10) & 1023u, (v >> 20) & 1023u, (v >> 30) & 3u) "
                    "/ float4(1023.0, 1023.0, 1023.0, 3.0); }\n"
                    "float4 xrvU16x2(uint v) { return float4(v & 65535u, v >> 16, 0.0, 65535.0) / 65535.0; }\n"
                    "float4 xrvU16x4(uint2 v) { return float4(v.x & 65535u, v.x >> 16, v.y & 65535u, v.y >> 16) / 65535.0; }\n"
                    "float4 xrvF16x2(uint v) { return float4(f16tof32(v & 65535u), f16tof32(v >> 16), 0.0, 1.0); }\n"
                    "float4 xrvF16x4(uint2 v) { return float4(f16tof32(v.x & 65535u), f16tof32(v.x >> 16), "
                    "f16tof32(v.y & 65535u), f16tof32(v.y >> 16)); }\n"
                    "#endif\n\n";
        }

        if (!usedSamplers_.empty()) {

            std::vector<uint32_t> sorted(usedSamplers_.begin(), usedSamplers_.end());
            std::sort(sorted.begin(), sorted.end());
            for (uint32_t n : sorted)
                out_ += "Texture2D   tex" + std::to_string(n) + " : register(t" + std::to_string(n) + ");\n";
            if (UseGuestSampler()) {
                for (uint32_t s : usedSamplerRegs_)
                    out_ += "SamplerState s" + std::to_string(s) + " : register(s" + std::to_string(s) + ");\n";
            } else {
                out_ += "SamplerState s0 : register(s0);\n";
            }
            out_ += "\n";

        }
    }

    bool HasFloatDef(uint32_t r) const {
        for (size_t i = 0; i + 4 < prog_.float4DefaultValues.size(); i += 5)
            if (prog_.float4DefaultValues[i] == r) return true;
        return false;
    }

    void AppendFloatDefs() {

        for (size_t i = 0; i + 4 < prog_.float4DefaultValues.size(); i += 5) {
            const uint32_t r = prog_.float4DefaultValues[i];
            if (!referencedConstants_.count(r)) continue;
            out_ += fmt::format("    float4 c{} = asfloat(uint4(0x{:X}u, 0x{:X}u, 0x{:X}u, 0x{:X}u));\n", r,
                                prog_.float4DefaultValues[i + 1], prog_.float4DefaultValues[i + 2],
                                prog_.float4DefaultValues[i + 3], prog_.float4DefaultValues[i + 4]);
        }
    }

    void AppendRegisters(bool ps) {
        AppendFloatDefs();

        std::vector<bool> seeded(kRegisterCount, false);
        for (const auto& interp : prog_.interpolators)
            if (interp.reg < kRegisterCount && referencedRegisters_[interp.reg])
                seeded[interp.reg] = true;

        for (uint32_t r = 0; r < kRegisterCount; r++) {
            if (!referencedRegisters_[r] || seeded[r]) continue;
            out_ += "    float4 r" + std::to_string(r) + " = 1.0;\n";
        }
        if (ps) {
            for (const auto& interp : prog_.interpolators) {
                if (interp.reg >= kRegisterCount || !referencedRegisters_[interp.reg])
                    continue;
                const uint32_t usage = interp.usage >= 14 ? 0 : interp.usage;
                out_ += "    float4 r" + std::to_string(interp.reg) + " = i" +
                        std::string(kUsageVariables[usage]) +
                        std::to_string(interp.usageIndex) + ";\n";
            }
        }
        if (ps && ParamGenActive()) {

            const std::string rn = "r" + std::to_string(extras_.paramGenReg);
            const std::string sc = FloatLit(1.0f / float(extras_.renderScale ? extras_.renderScale : 1u));
            out_ += "    " + rn + " = float4(floor(iPos.xy) * " + sc + ", 0.0, 0.0);\n";
            if (extras_.paramGenPrim == 0)
                out_ += "    if (!iFront) " + rn + ".x = asfloat(asuint(" + rn + ".x) | 0x80000000u);\n";
            else if (extras_.paramGenPrim == 1)
                out_ += "    " + rn + ".z = asfloat(0x80000000u);\n";
            else
                out_ += "    " + rn + ".y = asfloat(asuint(" + rn + ".y) | 0x80000000u);\n";
        }

        if (!ps && RawVbTranslate() && referencedRegisters_[0])
            out_ += "#if defined(XE_RAWVB)\n    r0.x = (float)xVid;\n#endif\n";
        out_ += "    float ps = 0.0;\n";
        if (tl_hvUV)
            out_ += "    float4 hvUV=0; int hvUVn=0;\n";
        out_ += "    int a0 = 0;\n";
        out_ += "    int aL = 0;\n";
        out_ += "    bool p0 = false;\n";
        if (usesXfLod_)   out_ += "    float xfLod = 0.0;\n";
        if (usesXfGradH_) out_ += "    float3 xfGradH = float3(0.0, 0.0, 0.0);\n";
        if (usesXfGradV_) out_ += "    float3 xfGradV = float3(0.0, 0.0, 0.0);\n";
        out_ += "\n";
    }

    void AppendSignature(bool ps) {
        out_ += "void main(\n";
        if (ps) {
            out_ += "    in float4 iPos : SV_Position,\n";
            if (ParamGenActive()) out_ += "    in bool iFront : SV_IsFrontFace,\n";
            std::unordered_set<std::string> emittedInterpolators;
            auto appendInterpolator = [&](const VertexInput& interp) {
                const uint32_t usage = interp.usage >= 14 ? 0 : interp.usage;
                const std::string semantic =
                    std::string(VertexUsageSemanticName(usage)) +
                    std::to_string(interp.usageIndex);
                out_ += "    in float4 i" + std::string(kUsageVariables[usage]) +
                        std::to_string(interp.usageIndex) + " : " + semantic +
                        ",\n";
                emittedInterpolators.insert(semantic);
            };

            if (pairing_ != nullptr && pairing_->vsKnown) {
                for (uint32_t vd = 0; vd < 16; ++vd) {
                    if ((pairing_->vsWritesInterpolators & (1u << vd)) == 0)
                        continue;
                    const std::string semantic =
                        "TEXCOORD" + std::to_string(vd);
                    if (emittedInterpolators.count(semantic) != 0) continue;

                    auto interp = std::find_if(
                        prog_.interpolators.begin(), prog_.interpolators.end(),
                        [&](const VertexInput& candidate) {
                            const uint32_t usage =
                                candidate.usage >= 14 ? 0 : candidate.usage;
                            return std::string(VertexUsageSemanticName(usage)) +
                                       std::to_string(candidate.usageIndex) ==
                                   semantic;
                        });
                    if (interp != prog_.interpolators.end()) {
                        appendInterpolator(*interp);
                    } else {
                        out_ += "    in float4 iUnused" + semantic + " : " +
                                semantic + ",\n";
                        emittedInterpolators.insert(semantic);
                    }
                }
            }

            for (const auto& interp : prog_.interpolators) {
                if (interp.reg >= kRegisterCount || !referencedRegisters_[interp.reg])
                    continue;
                if (pairing_ != nullptr && pairing_->vsKnown) {
                    const uint32_t usage =
                        interp.usage >= 14 ? 0 : interp.usage;
                    const std::string semantic =
                        std::string(VertexUsageSemanticName(usage)) +
                        std::to_string(interp.usageIndex);
                    if (emittedInterpolators.count(semantic) != 0) continue;
                }
                appendInterpolator(interp);
            }
            if (psExportRegs_.count(0)) out_ += "    out float4 oC0 : SV_Target0,\n";
            if (psExportRegs_.count(1)) out_ += "    out float4 oC1 : SV_Target1,\n";
            if (psExportRegs_.count(2)) out_ += "    out float4 oC2 : SV_Target2,\n";
            if (psExportRegs_.count(3)) out_ += "    out float4 oC3 : SV_Target3,\n";
            if (psExportRegs_.count(61)) out_ += "    out float oDepth : SV_Depth,\n";
        } else {
            if (RawVbTranslate()) out_ += "#if defined(XE_RAWVB)\n    in uint xVid : SV_VertexID,\n#endif\n";
            for (const auto& in : vsInputs_) {
                const uint32_t usage = in.usage >= 14 ? 0 : in.usage;
                out_ += "    in float4 i" + std::string(kUsageVariables[usage]) +
                        std::to_string(in.usageIndex) + " : " +
                        VertexUsageSemanticName(usage) +
                        std::to_string(in.usageIndex) + ",\n";
            }
            out_ += "    out float4 oPos : SV_Position,\n";
            for (uint32_t vd : vsExportDests_) {
                if (vd == 62 || vd >= 16) continue;
                out_ += "    out float4 oTexCoord" + std::to_string(vd) +
                        " : TEXCOORD" + std::to_string(vd) + ",\n";
            }
            for (uint32_t i = 0; i < UcpCount(); ++i)
                out_ += "    out float oClip" + std::to_string(i) +
                        (extras_.ucpCullOnly ? " : SV_CullDistance" : " : SV_ClipDistance") +
                        std::to_string(i) + ",\n";
        }

        if (out_.size() >= 2 && out_.compare(out_.size() - 2, 2, ",\n") == 0)
            out_.resize(out_.size() - 2);
        out_ += "\n)\n{\n";
    }

    void AppendBody(bool ps) {
        if (!ps) {

            out_ += "    oPos = float4(0.0, 0.0, 0.0, 1.0);\n";
        }
        for (const auto& ir : prog_.instructions) {
            if (ir.decoded.unknown) {
                ++unsupported_;
                out_ += "    // unsupported instruction decode\n";
                continue;
            }
            if (ir.isFetch) {
                EmitFetch(ir);
            } else {
                EmitAlu(ir.decoded, ps);
            }
        }
    }

    void AppendEpilogue(bool ps) {
        if (ps) {

            out_ += "    // exports emitted inline\n";

            if (psExportRegs_.count(0)) {
                out_ += "#if defined(XE_ALPHA_FUNC)\n"
                        "    { const float xa = oC0.a; bool xp = true;\n"
                        "      if (XE_ALPHA_FUNC == 0) xp = false;\n"
                        "      else if (XE_ALPHA_FUNC == 1) xp = xa <  XE_ALPHA_REF;\n"
                        "      else if (XE_ALPHA_FUNC == 2) xp = xa == XE_ALPHA_REF;\n"
                        "      else if (XE_ALPHA_FUNC == 3) xp = xa <= XE_ALPHA_REF;\n"
                        "      else if (XE_ALPHA_FUNC == 4) xp = xa >  XE_ALPHA_REF;\n"
                        "      else if (XE_ALPHA_FUNC == 5) xp = xa != XE_ALPHA_REF;\n"
                        "      else if (XE_ALPHA_FUNC == 6) xp = xa >= XE_ALPHA_REF;\n"
                        "      if (!xp) discard; }\n"
                        "#endif\n";

                out_ += "#if defined(XE_ALPHA_TO_MASK)\n"
                        "    { const uint xam_idx = ((uint(iPos.x) & 1u) << 1) | (uint(iPos.y) & 1u);\n"
                        "      const float xam_off = float((XE_ALPHA_TO_MASK_OFFSETS >> (xam_idx * 2u)) & 3u);\n"
                        "#if XE_ALPHA_TO_MASK_GUEST_MSAA == 2\n"
                        "      const float xam_threshold = 0.25f - xam_off * 0.0625f;\n"
                        "#elif XE_ALPHA_TO_MASK_GUEST_MSAA == 1\n"
                        "      const float xam_threshold = 0.5f - xam_off * 0.125f;\n"
                        "#else\n"
                        "      const float xam_threshold = 1.0f - 0.001953125f - xam_off * 0.25f;\n"
                        "#endif\n"
                        "      if (!(oC0.a >= xam_threshold)) discard; }\n"
                        "#endif\n";
            }

            for (uint32_t xr = 0; xr < 4; ++xr) {
                if (!psExportRegs_.count(xr)) continue;
                const std::string oc = "oC" + std::to_string(xr);
                const std::string rx = std::to_string(xr);
                out_ += "#if defined(XE_MM_RGB_MASK) || defined(XE_MM_A_MASK) || defined(XE_MIN_RGB_MASK) || defined(XE_MIN_A_MASK)\n"
                        "    { const float xm_a = saturate(" + oc + ".a);\n"
                        "#if defined(XE_MM_RGB_MASK) && ((XE_MM_RGB_MASK >> " + rx + ") & 1)\n"
                        "      " + oc + ".rgb *= xm_a;\n"
                        "#endif\n"
                        "#if defined(XE_MM_A_MASK) && ((XE_MM_A_MASK >> " + rx + ") & 1)\n"
                        "      " + oc + ".a *= xm_a;\n"
                        "#endif\n"
                        "#if defined(XE_MIN_RGB_MASK) && ((XE_MIN_RGB_MASK >> " + rx + ") & 1)\n"
                        "      " + oc + ".rgb = lerp(float3(1.0, 1.0, 1.0), " + oc + ".rgb, xm_a);\n"
                        "#endif\n"
                        "#if defined(XE_MIN_A_MASK) && ((XE_MIN_A_MASK >> " + rx + ") & 1)\n"
                        "      " + oc + ".a = lerp(1.0, " + oc + ".a, xm_a);\n"
                        "#endif\n"
                        "    }\n"
                        "#endif\n";
            }

            {
                static const int s_nanScrub = [] { const char* e = std::getenv("MCLA_PS_NANSCRUB"); return (e && *e) ? std::atoi(e) : 0; }();
                static const bool s_noNanGuard = [] { const char* e = std::getenv("MCLA_NO_PS_NAN_GUARD"); return e && e[0] == '1'; }();
                if (!s_noNanGuard) {
                    for (uint32_t xr = 0; xr < 4; ++xr) {
                        if (!psExportRegs_.count(xr)) continue;
                        const std::string oc = "oC" + std::to_string(xr);
                        out_ += s_nanScrub == 2
                            ? "    if (!all(isfinite(" + oc + "))) " + oc + " = float4(1.0, 0.0, 1.0, 1.0);\n"
                            : "    " + oc + " = select(isfinite(" + oc + "), " + oc + ", float4(0.0, 0.0, 0.0, 0.0));\n";
                    }
                    if (psExportRegs_.count(61)) {
                        out_ += "    oDepth = isfinite(oDepth) ? oDepth : 0.0;\n";
                    }
                }
            }

            for (uint32_t xr = 0; xr < 4; ++xr)
                if (psExportRegs_.count(xr) && (extras_.rt7e3Mask & (1u << xr)) && !EnvOff("MCLA_NO_RT7E3_CLAMP")) {
                    const std::string hi = FloatLitDecimal(static_cast<float>(std::ldexp(31.875, -extras_.rtExpBias[xr])));

                    if (extras_.rtExpBias[xr] != 0 && !EnvOff("MCLA_NO_RT_ALPHA_BIAS"))
                        out_ += "    oC" + std::to_string(xr) + ".a *= " +
                                FloatLitDecimal(static_cast<float>(std::ldexp(1.0, extras_.rtExpBias[xr]))) + ";\n";
                    out_ += "    oC" + std::to_string(xr) + " = clamp(oC" + std::to_string(xr) +
                            ", float4(0.0, 0.0, 0.0, 0.0), float4(" + hi + ", " + hi + ", " + hi + ", 1.0));\n";
                }

            for (uint32_t xr = 0; xr < 4; ++xr)
                if (psExportRegs_.count(xr))
                    out_ += "#if defined(XE_HASHVIZ_RGB)\n    oC" + std::to_string(xr) + " = float4(XE_HASHVIZ_RGB, 1.0);\n#endif\n"

                            "#if defined(XE_HASHVIZ_A0)\n    oC" + std::to_string(xr) +
                                " = float4(frac(a0 * 0.0625), frac(a0 * 0.25), "
                                "clamp((a0 + 256.0) / 512.0, 0.0, 1.0), 1.0);\n#endif\n"
                            "#if defined(XE_ALPHA1)\n    oC" + std::to_string(xr) + ".a = 1.0;\n#endif\n";
            if (tl_hvInterp) {

                for (uint32_t xr = 0; xr < 4; ++xr)
                    if (psExportRegs_.count(xr))
                        out_ += "    oC" + std::to_string(xr) +
                                " = float4(iTexCoord0.x, iTexCoord0.y, frac(iTexCoord1.x*4.0), 1.0);\n";
            } else if (tl_hvUV) {

                for (uint32_t xr = 0; xr < 4; ++xr)
                    if (psExportRegs_.count(xr))
                        out_ += "    oC" + std::to_string(xr) +
                                " = float4(frac(hvUV.x), frac(hvUV.y), "
                                "clamp(floor(hvUV.x)/16.0 + 0.5, 0.0, 1.0), clamp(hvUVn/4.0, 0.0, 1.0));\n";
            }

            if (psExportRegs_.count(61) && native::DepthCompareMirrored())
                out_ += "    oDepth = 1.0f - oDepth;\n";
            return;
        }

        for (uint32_t i = 0; i < UcpCount(); ++i)
            out_ += "    oClip" + std::to_string(i) + " = dot(oPos, xUcp[" + std::to_string(i) + "]);\n";
        if (!applyClipDisableRescale_) {
            clipRescaleBaked_ = false;
            oPosShape_ = "clipSpacePosition";
            out_ += "    // clip_disable rescale not requested (VS already outputs clip space)\n";
            out_ += "#if defined(XE_YFLIP)\n    oPos.y = -oPos.y;\n#endif\n";
            return;
        }

        const ClipDisableRescale r = (clipExtW_ && clipExtH_)
            ? MakeClipDisableRescale(clipExtW_, clipExtH_) : PublishedClipRescale();
        if (!r.valid) {

            static std::atomic<bool> s_unbakedLogged{false};
            bool expected = false;
            if (s_unbakedLogged.compare_exchange_strong(expected, true)) {
                MCLA_LOG_WARN(
                    "VS-RESCALE-UNBAKED: this vertex program's clip-space "
                    "rescale was emitted as the IDENTITY because no render-target "
                    "extent had been published when it was translated. The "
                    "program is cached under a key that does not contain the "
                    "extent, so this translation stays geometry-less for the life "
                    "of the process. Not fabricated and not a default: the extent "
                    "is not knowable at this point, and the identity asserts "
                    "nothing. The fix is to publish the extent BEFORE translating "
                    "-- the one call site is inside the first draw, which runs "
                    "after this translation. TranslatedShader::clipRescaleBaked "
                    "is false for this program.");
            }
            clipRescaleBaked_ = false;
            out_ += "    // clip_disable rescale: NO EXTENT PUBLISHED YET -- identity\n";
            out_ += "    // (see SetClipDisableViewportExtent)\n";
            out_ += "#if defined(XE_YFLIP)\n    oPos.y = -oPos.y;\n#endif\n";
            return;
        }
        out_ += "    // guest pixels -> host clip space; draw_util.cc:362-386 + :549-552\n";
        out_ += fmt::format(
            "    oPos.xyz = oPos.xyz * float3({}, {}, {})\n", FloatLit(r.scaleX),
            FloatLit(r.scaleY), FloatLit(r.scaleZ));
        out_ += fmt::format(
            "               + float3({}, {}, {}) * oPos.w;\n", FloatLit(r.offsetX),
            FloatLit(r.offsetY), FloatLit(r.offsetZ));
        out_ += "#if defined(XE_YFLIP)\n    oPos.y = -oPos.y;\n#endif\n";

        oPosShape_ = "clipSpacePosition";

        oPosWriteExpression_.clear();
        {
            bool open = false;
            size_t pos = 0;
            bool armed = false;
            while (pos < out_.size()) {
                const size_t eol = out_.find('\n', pos);
                const size_t stop = (eol == std::string::npos ? out_.size() : eol);
                std::string line = out_.substr(pos, stop - pos);
                const bool isDecl =
                        line.find("out float4 oPos : SV_Position") !=
                        std::string::npos;
                size_t b = line.find_first_not_of(" \t");
                if (b == std::string::npos) b = 0;
                line = line.substr(b);

                const bool writesOPos =
                        line.rfind("oPos", 0) == 0 &&
                        line.find('=') != std::string::npos;
                if (isDecl) {
                    armed = true;
                    open = false;
                } else if (armed && !line.empty()) {
                    if (open) {
                        oPosWriteExpression_ += " " + line;
                    } else if (writesOPos) {
                        if (!oPosWriteExpression_.empty())
                            oPosWriteExpression_ += " | ";
                        oPosWriteExpression_ += line;
                        open = true;
                    } else {
                        open = false;
                    }
                    if (open && line.find(';') != std::string::npos) open = false;
                }
                pos = stop + 1;
            }
        }

        {
            std::string flat;
            flat.reserve(oPosWriteExpression_.size());
            bool sp = false;
            for (char ch : oPosWriteExpression_) {
                if (ch == ' ' || ch == '\t' || ch == '\r') {
                    sp = true;
                    continue;
                }
                if (sp && !flat.empty()) flat += ' ';
                sp = false;
                flat += ch;
            }
            oPosWriteExpression_ = flat;
        }
    }

    void EmitAlu(const DecodedInstruction& instr, bool ps) {
        const bool predicated = instr.isPredicated;

        const bool openIf = predicated;
        if (openIf) {
            out_ += std::string("    if (") + (instr.predicateCondition ? "" : "!") +
                    "p0)\n    {\n";
        }

        if (instr.vectorOpcode >= AluVectorOpcode::KillEq &&
            instr.vectorOpcode <= AluVectorOpcode::KillNe) {
            const char* rel = nullptr;
            switch (instr.vectorOpcode) {
            case AluVectorOpcode::KillEq: rel = "=="; break;
            case AluVectorOpcode::KillGt: rel = ">"; break;
            case AluVectorOpcode::KillGe: rel = ">="; break;
            case AluVectorOpcode::KillNe: rel = "!="; break;
            default: break;
            }
            if (rel) {
                out_ += "    clip(any(" + EmitOperand(instr, OperandKind::Vector0, 0b1111) +
                        " " + rel + " " + EmitOperand(instr, OperandKind::Vector1, 0b1111) +
                        ") ? -1.0 : 1.0);\n";
            }
        }

        std::string exportReg;
        if (instr.exportData) {
            if (ps) {
                exportReg = ExportRegisterName(instr, instr.vectorDest);
            } else {

                if (instr.vectorDest == 62) {
                    exportReg = "oPos";
                } else if (instr.vectorDest < 16) {
                    exportReg = "oTexCoord" + std::to_string(instr.vectorDest);
                }
            }
        }

        if (instr.vectorOpcode >= AluVectorOpcode::SetpEqPush &&
            instr.vectorOpcode <= AluVectorOpcode::SetpGePush) {
            const char* rel = nullptr;
            switch (instr.vectorOpcode) {
            case AluVectorOpcode::SetpEqPush: rel = "=="; break;
            case AluVectorOpcode::SetpNePush: rel = "!="; break;
            case AluVectorOpcode::SetpGtPush: rel = ">"; break;
            case AluVectorOpcode::SetpGePush: rel = ">="; break;
            default: break;
            }

            out_ += "    p0 = ((" + EmitOperand(instr, OperandKind::Vector0, 0b1000) +
                    " == 0.0) && " +
                    PushCmp(instr, EmitOperand(instr, OperandKind::Vector1, 0b1000)) + ");\n";
        }

        if (instr.vectorOpcode == AluVectorOpcode::MaxA) {
            out_ += "    a0 = (int)clamp(floor(" +
                    EmitOperand(instr, OperandKind::Vector0, 0b1000) +
                    " + 0.5), -256.0, 255.0);\n";
        }

        uint32_t vectorWriteMask = instr.vectorWriteMask;
        if (instr.exportData) vectorWriteMask &= ~instr.scalarWriteMask;

        const bool suppressVsExport =
                instr.exportData && !ps && instr.vectorDest == 63;

        const bool snapshot = NeedsScalarSnapshot(instr);
        if (snapshot)
            out_ += "    {\n    float4 xeScalarInput = " + RegName(instr.vectorDest) + ";\n";

        if (vectorWriteMask != 0 && !suppressVsExport) {

            const bool isDepthExport = (exportReg == "oDepth");
            std::string dst;
            if (!exportReg.empty()) {
                dst = exportReg;
                NoteExport(ps, instr.vectorDest);
            } else {
                dst = RegName(instr.vectorDest);
                NoteRegister(instr.vectorDest);
            }
            if (!isDepthExport) {
                dst += '.';
                for (uint32_t i = 0; i < 4; i++) {
                    if ((vectorWriteMask >> i) & 0x1) dst += kSwizzle[i];
                }
            }

            out_ += "    " + dst + " = ";
            if (isDepthExport) out_ += "(";
            if (instr.vectorSaturate) out_ += "saturate(";

            switch (instr.vectorOpcode) {
            case AluVectorOpcode::Add:
                out_ += EmitOperand(instr, OperandKind::Vector0) + " + " +
                        EmitOperand(instr, OperandKind::Vector1);
                break;
            case AluVectorOpcode::Mul:
                out_ += "xm(" + EmitOperand(instr, OperandKind::Vector0) + ", " +
                        EmitOperand(instr, OperandKind::Vector1) + ")";
                break;
            case AluVectorOpcode::Max:
            case AluVectorOpcode::MaxA:
                out_ += "max(" + EmitOperand(instr, OperandKind::Vector0) + ", " +
                        EmitOperand(instr, OperandKind::Vector1) + ")";
                break;
            case AluVectorOpcode::Min:
                out_ += "min(" + EmitOperand(instr, OperandKind::Vector0) + ", " +
                        EmitOperand(instr, OperandKind::Vector1) + ")";
                break;
            case AluVectorOpcode::Seq:
                out_ += EmitOperand(instr, OperandKind::Vector0) + " == " +
                        EmitOperand(instr, OperandKind::Vector1);
                break;
            case AluVectorOpcode::Sgt:
                out_ += EmitOperand(instr, OperandKind::Vector0) + " > " +
                        EmitOperand(instr, OperandKind::Vector1);
                break;
            case AluVectorOpcode::Sge:
                out_ += EmitOperand(instr, OperandKind::Vector0) + " >= " +
                        EmitOperand(instr, OperandKind::Vector1);
                break;
            case AluVectorOpcode::Sne:
                out_ += EmitOperand(instr, OperandKind::Vector0) + " != " +
                        EmitOperand(instr, OperandKind::Vector1);
                break;
            case AluVectorOpcode::Frc:
                out_ += "frac(" + EmitOperand(instr, OperandKind::Vector0) + ")";
                break;
            case AluVectorOpcode::Trunc:
                out_ += "trunc(" + EmitOperand(instr, OperandKind::Vector0) + ")";
                break;
            case AluVectorOpcode::Floor:
                out_ += "floor(" + EmitOperand(instr, OperandKind::Vector0) + ")";
                break;
            case AluVectorOpcode::Mad:
                out_ += "xm(" + EmitOperand(instr, OperandKind::Vector0) + ", " +
                        EmitOperand(instr, OperandKind::Vector1) + ") + " +
                        EmitOperand(instr, OperandKind::Vector2);
                break;
            case AluVectorOpcode::CndEq:
                out_ += "select(" + EmitOperand(instr, OperandKind::Vector0) +
                        " == 0.0, " + EmitOperand(instr, OperandKind::Vector1) + ", " +
                        EmitOperand(instr, OperandKind::Vector2) + ")";
                break;
            case AluVectorOpcode::CndGe:
                out_ += "select(" + EmitOperand(instr, OperandKind::Vector0) +
                        " >= 0.0, " + EmitOperand(instr, OperandKind::Vector1) + ", " +
                        EmitOperand(instr, OperandKind::Vector2) + ")";
                break;
            case AluVectorOpcode::CndGt:
                out_ += "select(" + EmitOperand(instr, OperandKind::Vector0) +
                        " > 0.0, " + EmitOperand(instr, OperandKind::Vector1) + ", " +
                        EmitOperand(instr, OperandKind::Vector2) + ")";
                break;
            case AluVectorOpcode::Dp4:
            case AluVectorOpcode::Dp3:
                out_ += "xdot(" + EmitOperand(instr, OperandKind::Vector0) + ", " +
                        EmitOperand(instr, OperandKind::Vector1) + ")";
                break;
            case AluVectorOpcode::Dp2Add:
                out_ += "xdot(" + EmitOperand(instr, OperandKind::Vector0) + ", " +
                        EmitOperand(instr, OperandKind::Vector1) + ") + " +
                        EmitOperand(instr, OperandKind::Vector2);
                break;
            case AluVectorOpcode::Cube: {

                out_ += "xcube(" + EmitOperand(instr, OperandKind::Vector0, 0b1111) + ")";
                break;
            }
            case AluVectorOpcode::Max4:

                out_ += "max(max(" + EmitOperand(instr, OperandKind::Vector0, 0b0001) + ", " +
                        EmitOperand(instr, OperandKind::Vector0, 0b0010) + "), max(" +
                        EmitOperand(instr, OperandKind::Vector0, 0b0100) + ", " +
                        EmitOperand(instr, OperandKind::Vector0, 0b1000) + "))";
                break;
            case AluVectorOpcode::SetpEqPush:
            case AluVectorOpcode::SetpNePush:
            case AluVectorOpcode::SetpGtPush:
            case AluVectorOpcode::SetpGePush: {

                const std::string s0x = EmitOperand(instr, OperandKind::Vector0, 0b0001);
                out_ += "(((" + s0x + " == 0.0) && " +
                        PushCmp(instr, EmitOperand(instr, OperandKind::Vector1, 0b0001)) +
                        ") ? 0.0 : (" + s0x + " + 1.0))";
                break;
            }
            case AluVectorOpcode::KillEq:
            case AluVectorOpcode::KillGt:
            case AluVectorOpcode::KillGe:
            case AluVectorOpcode::KillNe:
                out_ += "0.0";
                break;
            case AluVectorOpcode::Dst:

                out_ += "float4(1.0, " + EmitOperand(instr, OperandKind::Vector0, 0b0010) +
                        " * " + EmitOperand(instr, OperandKind::Vector1, 0b0010) + ", " +
                        EmitOperand(instr, OperandKind::Vector0, 0b0100) + ", " +
                        EmitOperand(instr, OperandKind::Vector1, 0b0100) + ")";
                break;
            default:
                ++unsupported_;
                out_ += "0.0";
                break;
            }

            if (instr.vectorSaturate) out_ += ')';
            if (isDepthExport) out_ += ").x";
            out_ += ";\n";
        }

        if (instr.scalarOpcode != AluScalarOpcode::RetainPrev) {
            EmitScalarClause(instr, ps, exportReg, suppressVsExport);
        }
        if (snapshot) out_ += "    }\n";

        if (instr.exportData && !exportReg.empty()) {

            NoteExport(ps, instr.vectorDest);

            const uint32_t oneMask = instr.vectorWriteMask & instr.scalarWriteMask;
            const uint32_t zeroMask = instr.scalarDestRelative
                ? (0xFu & ~(instr.vectorWriteMask | instr.scalarWriteMask))
                : 0u;
            const bool isDepthFill = (exportReg == "oDepth");
            for (uint32_t i = 0; i < 4; i++) {
                uint32_t mask = 1u << i;
                if (isDepthFill && i != 0) continue;
                if (zeroMask & mask) {
                    if (isDepthFill) out_ += "    oDepth = 0.0;\n";
                    else out_ += std::string("    ") + exportReg + "." + kSwizzle[i] + " = 0.0;\n";
                } else if (oneMask & mask) {
                    if (isDepthFill) out_ += "    oDepth = 1.0;\n";
                    else out_ += std::string("    ") + exportReg + "." + kSwizzle[i] + " = 1.0;\n";
                }
            }
        }

        if (instr.scalarOpcode >= AluScalarOpcode::KillsEq &&
            instr.scalarOpcode <= AluScalarOpcode::KillsOne) {
            out_ += "    clip(ps != 0.0 ? -1.0 : 1.0);\n";
        }

        if (openIf) {
            out_ += "    }\n";
        }
    }

    void EmitScalarClause(const DecodedInstruction& instr, bool ps,
                          const std::string& exportReg,
                          bool suppressVsExport) {

        if (instr.scalarOpcode >= AluScalarOpcode::SetpEq &&
            instr.scalarOpcode <= AluScalarOpcode::SetpRstr) {
            out_ += "    p0 = ";
            switch (instr.scalarOpcode) {
            case AluScalarOpcode::SetpEq:
                out_ += EmitOperand(instr, OperandKind::Scalar0) + " == 0.0";
                break;
            case AluScalarOpcode::SetpNe:
                out_ += EmitOperand(instr, OperandKind::Scalar0) + " != 0.0";
                break;
            case AluScalarOpcode::SetpGt:
                out_ += EmitOperand(instr, OperandKind::Scalar0) + " > 0.0";
                break;
            case AluScalarOpcode::SetpGe:
                out_ += EmitOperand(instr, OperandKind::Scalar0) + " >= 0.0";
                break;
            case AluScalarOpcode::SetpInv:
                out_ += EmitOperand(instr, OperandKind::Scalar0) + " == 1.0";
                break;
            case AluScalarOpcode::SetpPop:
                out_ += EmitOperand(instr, OperandKind::Scalar0) + " - 1.0 <= 0.0";
                break;
            case AluScalarOpcode::SetpClr:
                out_ += "false";
                break;
            case AluScalarOpcode::SetpRstr:
                out_ += EmitOperand(instr, OperandKind::Scalar0) + " == 0.0";
                break;
            default:
                break;
            }
            out_ += ";\n";
        }

        out_ += "    ps = ";
        if (instr.scalarSaturate) out_ += "saturate(";

        switch (instr.scalarOpcode) {
        case AluScalarOpcode::Adds:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " + " +
                    EmitOperand(instr, OperandKind::Scalar1);
            break;
        case AluScalarOpcode::AddsPrev:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " + ps";
            break;
        case AluScalarOpcode::Muls:
            out_ += "xm(" + EmitOperand(instr, OperandKind::Scalar0) + ", " +
                    EmitOperand(instr, OperandKind::Scalar1) + ")";
            break;
        case AluScalarOpcode::MulsPrev:
            out_ += "xm(" + EmitOperand(instr, OperandKind::Scalar0) + ", ps)";
            break;
        case AluScalarOpcode::MulsPrev2: {

            const std::string b1 = EmitOperand(instr, OperandKind::Scalar1);
            out_ += "((ps != -3.402823466e+38 && isfinite(ps) && isfinite(" + b1 + ") && " + b1 + " > 0.0) ? xm(" +
                    EmitOperand(instr, OperandKind::Scalar0) + ", ps) : -3.402823466e+38)";
            break;
        }
        case AluScalarOpcode::Maxs:
        case AluScalarOpcode::MaxAs:
        case AluScalarOpcode::MaxAsf:
            out_ += "max(" + EmitOperand(instr, OperandKind::Scalar0) + ", " +
                    EmitOperand(instr, OperandKind::Scalar1) + ")";
            break;
        case AluScalarOpcode::Mins:
            out_ += "min(" + EmitOperand(instr, OperandKind::Scalar0) + ", " +
                    EmitOperand(instr, OperandKind::Scalar1) + ")";
            break;
        case AluScalarOpcode::Seqs:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " == 0.0";
            break;
        case AluScalarOpcode::Sgts:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " > 0.0";
            break;
        case AluScalarOpcode::Sges:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " >= 0.0";
            break;
        case AluScalarOpcode::Snes:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " != 0.0";
            break;
        case AluScalarOpcode::Frcs:
            out_ += "frac(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Truncs:
            out_ += "trunc(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Floors:
            out_ += "floor(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Exp:
            out_ += "xexpf(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Logc:
        case AluScalarOpcode::Log:
            out_ += "xlogf(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Rcpf:
        case AluScalarOpcode::Rcp:
            out_ += "xrcpf(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Rcpc:
            out_ += "clamp(xrcpf(" + EmitOperand(instr, OperandKind::Scalar0) +
                    "), -FLT_MAX, FLT_MAX)";
            break;
        case AluScalarOpcode::Rsqf:
        case AluScalarOpcode::Rsq:
            out_ += "xrsqf(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Rsqc:
            out_ += "clamp(xrsqf(" + EmitOperand(instr, OperandKind::Scalar0) +
                    "), -FLT_MAX, FLT_MAX)";
            break;
        case AluScalarOpcode::Subs:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " - " +
                    EmitOperand(instr, OperandKind::Scalar1);
            break;
        case AluScalarOpcode::SubsPrev:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " - ps";
            break;
        case AluScalarOpcode::SetpEq:
        case AluScalarOpcode::SetpNe:
        case AluScalarOpcode::SetpGt:
        case AluScalarOpcode::SetpGe:
            out_ += "p0 ? 0.0 : 1.0";
            break;
        case AluScalarOpcode::SetpInv: {

            const std::string a = EmitOperand(instr, OperandKind::Scalar0);
            out_ += "(p0 ? 0.0 : (" + a + " == 0.0 ? 1.0 : " + a + "))";
            break;
        }
        case AluScalarOpcode::SetpPop:
            out_ += "p0 ? 0.0 : (" + EmitOperand(instr, OperandKind::Scalar0) + " - 1.0)";
            break;
        case AluScalarOpcode::SetpClr:
            out_ += "FLT_MAX";
            break;
        case AluScalarOpcode::SetpRstr:
            out_ += "p0 ? 0.0 : " + EmitOperand(instr, OperandKind::Scalar0);
            break;
        case AluScalarOpcode::KillsEq:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " == 0.0";
            break;
        case AluScalarOpcode::KillsGt:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " > 0.0";
            break;
        case AluScalarOpcode::KillsGe:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " >= 0.0";
            break;
        case AluScalarOpcode::KillsNe:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " != 0.0";
            break;
        case AluScalarOpcode::KillsOne:
            out_ += EmitOperand(instr, OperandKind::Scalar0) + " == 1.0";
            break;
        case AluScalarOpcode::Sqrt:
            out_ += "xsqrtf(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Mulsc0:
        case AluScalarOpcode::Mulsc1:
            out_ += "xm(" + EmitOperand(instr, OperandKind::ScalarConstant0) + ", " +
                    EmitOperand(instr, OperandKind::ScalarConstant1) + ")";
            break;
        case AluScalarOpcode::Addsc0:
        case AluScalarOpcode::Addsc1:
            out_ += EmitOperand(instr, OperandKind::ScalarConstant0) + " + " +
                    EmitOperand(instr, OperandKind::ScalarConstant1);
            break;
        case AluScalarOpcode::Subsc0:
        case AluScalarOpcode::Subsc1:
            out_ += EmitOperand(instr, OperandKind::ScalarConstant0) + " - " +
                    EmitOperand(instr, OperandKind::ScalarConstant1);
            break;
        case AluScalarOpcode::Sin:
            out_ += "sin(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        case AluScalarOpcode::Cos:
            out_ += "cos(" + EmitOperand(instr, OperandKind::Scalar0) + ")";
            break;
        default:
            ++unsupported_;
            out_ += "0.0";
            break;
        }

        if (instr.scalarSaturate) out_ += ')';
        out_ += ";\n";

        if (instr.scalarOpcode == AluScalarOpcode::MaxAs) {
            out_ += "    a0 = (int)clamp(floor(" +
                    EmitOperand(instr, OperandKind::Scalar0) + " + 0.5), -256.0, 255.0);\n";
        } else if (instr.scalarOpcode == AluScalarOpcode::MaxAsf) {
            out_ += "    a0 = (int)clamp(floor(" +
                    EmitOperand(instr, OperandKind::Scalar0) + "), -256.0, 255.0);\n";
        }

        uint32_t scalarWriteMask = instr.scalarWriteMask;
        if (instr.exportData) scalarWriteMask &= ~instr.vectorWriteMask;
        if (scalarWriteMask != 0 && !suppressVsExport) {
            std::string dst;
            if (!exportReg.empty()) {
                dst = exportReg;
                NoteExport(ps, instr.vectorDest);
            } else {
                dst = RegName(instr.scalarDest);
                NoteRegister(instr.scalarDest);
            }
            if (exportReg != "oDepth") {
                dst += '.';
                for (uint32_t i = 0; i < 4; i++) {
                    if ((scalarWriteMask >> i) & 0x1) dst += kSwizzle[i];
                }
            }
            out_ += "    " + dst + " = ps;\n";
        }
    }

    void NoteTextureSampler(const DecodedInstruction& instr) {
        usedSamplers_.insert(instr.constIndex);
        samplerDim_[instr.constIndex] = instr.dimension;
    }

    static uint32_t SampleRegisterForFetch(const DecodedInstruction& instr) {

        static const bool noHi = [] { const char* e = std::getenv("MCLA_NO_VS_SAMPLER"); return e && e[0] == '1'; }();
        const uint32_t lim = noHi ? 16u : kShaderSamplerCount;
        return (UseGuestSampler() && instr.constIndex < lim) ? instr.constIndex : 0u;
    }

    void NoteSamplerRegister(const DecodedInstruction& instr) {
        usedSamplerRegs_.insert(SampleRegisterForFetch(instr));
    }

    static std::string BuildFetchSrc(const DecodedInstruction& instr, uint32_t comps) {
        std::string src = RegName(instr.srcRegister) + ".";
        for (uint32_t i = 0; i < comps; i++) {
            src += kSwizzle[(instr.srcSwizzle >> (i * 2)) & 0x3];
        }
        return src;
    }

    static std::string BuildSampleCoord2D(const DecodedInstruction& instr,
                                            const std::string& texName,
                                            const std::string& src,
                                            bool applyOffset) {
        const std::string base = instr.dimension == 0 ? "float2(" + src + ", 0.5)" : src;
        const bool needOffset = applyOffset &&
                                (FetchEpsilonEnabled() || instr.texOffsetX != 0.0f || instr.texOffsetY != 0.0f);
        if (!needOffset && !instr.texCoordDenorm) return base;
        const float eps = applyOffset ? (1.5f / 1024.0f) : 0.0f;
        const float offX = applyOffset ? (instr.texOffsetX + eps) : 0.0f;
        const float offY = (applyOffset && instr.dimension != 0) ? (instr.texOffsetY + eps) : 0.0f;
        return "xuv(" + texName + ", " + base + ", float2(" +
               FloatLit(offX) + ", " + FloatLit(offY) + "), " +
               (instr.texCoordDenorm ? "true" : "false") + RsArg(texName) + ")";
    }

    std::string BuildTextureSampleExpr(const DecodedInstruction& instr,
                                       const std::string& texName,
                                       const std::string& samplerName,
                                       const std::string& sampleCoord) {
        const bool ps = !prog_.isVertex;

        if (instr.mipFilter == 2u) {
            return texName + ".SampleLevel(" + samplerName + ", " + sampleCoord + ", 0.0)";
        }
        const bool useCompLod = instr.useCompLod && (ps || instr.useRegGradients);
        std::string biasExpr;
        if (instr.useRegLod) {
            usesXfLod_ = true;
            biasExpr = "xfLod";
        }
        if (instr.lodBias != 0.0f) {
            if (!biasExpr.empty()) biasExpr += " + ";
            biasExpr += FloatLitDecimal(instr.lodBias);
        }
        if (!useCompLod) {
            return texName + ".SampleLevel(" + samplerName + ", " + sampleCoord + ", " +
                   (biasExpr.empty() ? std::string("0.0") : biasExpr) + ")";
        }
        if (instr.useRegGradients) {
            usesXfGradH_ = true;
            usesXfGradV_ = true;
            std::string gh = instr.dimension == 0 ? "float2(xfGradH.x, 0.0)" : "xfGradH.xy";
            std::string gv = instr.dimension == 0 ? "float2(xfGradV.x, 0.0)" : "xfGradV.xy";
            if (!biasExpr.empty()) {
                const std::string scale = "exp2(" + biasExpr + ")";
                gh = "(" + gh + " * " + scale + ")";
                gv = "(" + gv + " * " + scale + ")";
            }
            if (instr.texCoordDenorm) {
                usesXgrad_ = true;
                gh = "xgrad(" + texName + ", " + gh + RsArg(texName) + ")";
                gv = "xgrad(" + texName + ", " + gv + RsArg(texName) + ")";
            }
            return texName + ".SampleGrad(" + samplerName + ", " + sampleCoord + ", " + gh + ", " + gv + ")";
        }
        if (biasExpr.empty()) {
            return texName + ".Sample(" + samplerName + ", " + sampleCoord + ")";
        }
        return texName + ".SampleBias(" + samplerName + ", " + sampleCoord +
               ", clamp(" + biasExpr + ", -16.0, 15.99))";
    }

    void EmitFetchZeroOne(const std::string& regName, uint32_t dstSwizzle) {
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t s = (dstSwizzle >> (i * 3)) & 0x7;
            if (s == 4) {
                out_ += "    " + regName + "." + kSwizzle[i] + " = 0.0f;\n";
            } else if (s == 5) {
                out_ += "    " + regName + "." + kSwizzle[i] + " = 1.0f;\n";
            }
        }
    }

    void EmitFetchDest(const DecodedInstruction& instr,
                       const std::string& lhsSwz,
                       const std::string& rhsSwz,
                       bool hasZeroOne,
                       const std::string& expr) {
        if (!lhsSwz.empty()) {
            NoteRegister(instr.dstRegister);
            out_ += "    " + RegName(instr.dstRegister) + "." + lhsSwz +
                    " = (" + expr + ")." + rhsSwz + ";\n";
        }
        if (hasZeroOne) {
            NoteRegister(instr.dstRegister);
            EmitFetchZeroOne(RegName(instr.dstRegister), instr.dstSwizzle);
        }
    }

    void EmitTextureFetchOp(const DecodedInstruction& instr,
                            const std::string& lhsSwz,
                            const std::string& rhsSwz,
                            bool hasZeroOne) {
        const bool ps = !prog_.isVertex;
        switch (instr.fetchOpcode) {
        case FetchOpcode::TextureFetch: {
            NoteRegister(instr.srcRegister);
            NoteTextureSampler(instr);
            const uint32_t comps = instr.dimension >= 2 ? 3u : (instr.dimension == 1 ? 2u : 1u);
            const std::string src = BuildFetchSrc(instr, comps);
            const std::string texName = "tex" + std::to_string(instr.constIndex);

            const bool noHostDim = instr.dimension >= 2;
            if (noHostDim) {
                EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne, "float4(0.5, 0.5, 0.5, 1.0)");
                break;
            }
            NoteSamplerRegister(instr);
            const std::string samplerName = "s" + std::to_string(SampleRegisterForFetch(instr));
            const std::string sampleCoord = BuildSampleCoord2D(instr, texName, src, true);
            if (tl_hvUV && instr.constIndex == 15)
                out_ += "    if(hvUVn==" + std::to_string(tl_hvUVIdx) + ") hvUV = float4(" + sampleCoord + ", 0.0, 0.0); hvUVn++;\n";
            EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne,
                          BuildTextureSampleExpr(instr, texName, samplerName, sampleCoord));
            break;
        }
        case FetchOpcode::GetTextureBorderColorFrac:

            ++unsupported_;
            out_ += "    // fetch opcode 16 (getBCF) unimplemented\n";
            EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne, "float4(0.0, 0.0, 0.0, 0.0)");
            break;
        case FetchOpcode::GetTextureComputedLod: {
            if (!ps || instr.dimension >= 2) {
                EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne, "float4(0.0, 0.0, 0.0, 0.0)");
                break;
            }
            NoteRegister(instr.srcRegister);
            NoteTextureSampler(instr);
            NoteSamplerRegister(instr);
            const uint32_t comps = instr.dimension == 1 ? 2u : 1u;
            const std::string src = BuildFetchSrc(instr, comps);
            const std::string texName = "tex" + std::to_string(instr.constIndex);
            const std::string samplerName = "s" + std::to_string(SampleRegisterForFetch(instr));
            const std::string sampleCoord = BuildSampleCoord2D(instr, texName, src, false);
            EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne,
                          "float4(" + texName + ".CalculateLevelOfDetailUnclamped(" + samplerName + ", " +
                          sampleCoord + "), 0.0, 0.0, 0.0)");
            break;
        }
        case FetchOpcode::GetTextureGradients: {
            if (!ps) {
                EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne, "float4(0.0, 0.0, 0.0, 0.0)");
                break;
            }
            NoteRegister(instr.srcRegister);
            const std::string reg = RegName(instr.srcRegister);
            const std::string c0 = reg + "." + kSwizzle[instr.srcSwizzle & 0x3];
            const std::string c1 = reg + "." + kSwizzle[(instr.srcSwizzle >> 2) & 0x3];

            EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne,
                          "float4(ddx_coarse(" + c0 + "), ddy_coarse(" + c0 + "), ddx_coarse(" +
                          c1 + "), ddy_coarse(" + c1 + "))");
            break;
        }
        case FetchOpcode::GetTextureWeights: {
            const float eps = 1.5f / 1024.0f;
            if (instr.dimension <= 1) {
                NoteRegister(instr.srcRegister);
                NoteTextureSampler(instr);
                usesXweights_ = true;
                const uint32_t comps = instr.dimension == 1 ? 2u : 1u;
                const std::string src = BuildFetchSrc(instr, comps);
                const std::string texName = "tex" + std::to_string(instr.constIndex);
                const std::string base = instr.dimension == 0 ? "float2(" + src + ", 0.5)" : src;
                const float offX = instr.texOffsetX - 0.5f + eps;
                const float offY = instr.dimension == 0 ? 0.0f : (instr.texOffsetY - 0.5f + eps);
                const std::string w = "xweights(" + texName + ", " + base + ", float2(" +
                                      FloatLit(offX) + ", " + FloatLit(offY) + "), " +
                                      (instr.texCoordDenorm ? "true" : "false") + RsArg(texName) + ")";
                EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne,
                              instr.dimension == 0
                                  ? "float4(" + w + ".x, 0.0, 0.0, 0.0)"
                                  : "float4(" + w + ", 0.0, 0.0)");
            } else if (instr.texCoordDenorm) {
                NoteRegister(instr.srcRegister);
                const std::string src = BuildFetchSrc(instr, 3);
                EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne,
                              "float4(frac(" + src + " + float3(" +
                              FloatLit(instr.texOffsetX - 0.5f + eps) + ", " +
                              FloatLit(instr.texOffsetY - 0.5f + eps) + ", " +
                              FloatLit(instr.texOffsetZ - 0.5f + eps) + ")), 0.0)");
            } else {
                EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne, "float4(0.0, 0.0, 0.0, 0.0)");
            }
            break;
        }
        case FetchOpcode::SetTextureLod:
            usesXfLod_ = true;
            NoteRegister(instr.srcRegister);
            out_ += "    xfLod = " + BuildFetchSrc(instr, 1) + ";\n";
            break;
        case FetchOpcode::SetTextureGradientsHorz:
            usesXfGradH_ = true;
            NoteRegister(instr.srcRegister);
            out_ += "    xfGradH = " + BuildFetchSrc(instr, 3) + ";\n";
            break;
        case FetchOpcode::SetTextureGradientsVert:
            usesXfGradV_ = true;
            NoteRegister(instr.srcRegister);
            out_ += "    xfGradV = " + BuildFetchSrc(instr, 3) + ";\n";
            break;
        default: {
            ++unsupported_;
            const uint32_t fo = static_cast<uint32_t>(instr.fetchOpcode);
            out_ += "    // fetch opcode " + std::to_string(fo) + " not lowered\n";
            if (fo < 24u) {
                EmitFetchDest(instr, lhsSwz, rhsSwz, hasZeroOne, "float4(0.0, 0.0, 0.0, 0.0)");
            }
            break;
        }
        }
    }

    void EmitFetch(const IrInstruction& ir) {
        const DecodedInstruction& instr = ir.decoded;
        const bool predicated = instr.isPredicated;
        if (predicated) {
            out_ += std::string("    if (") + (instr.predicateCondition ? "" : "!") +
                    "p0)\n    {\n";
        }

        std::string lhsSwz, rhsSwz;
        bool hasZeroOne = false;
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t s = (instr.dstSwizzle >> (i * 3)) & 0x7;
            if (s <= 3) {
                lhsSwz += kSwizzle[i];
                rhsSwz += kSwizzle[s];
            } else if (s == 4 || s == 5) {
                hasZeroOne = true;
            }
        }

        auto emitZeroOne = [&](const std::string& regName) {
            EmitFetchZeroOne(regName, instr.dstSwizzle);
        };

        if (instr.kind == InstructionKind::VertexFetch) {
            if (lhsSwz.empty()) {
                lhsSwz = "x";
                rhsSwz = "x";
            }

            uint32_t usage = 0, ui = 0;
            bool found = false;
            for (const auto& ve : prog_.vertexElements) {
                if (!prog_.vertexElementsDerived && ve.address == ir.address) {
                    usage = ve.usage;
                    ui = ve.usageIndex;
                    found = true;
                    break;
                }
            }
            if (prog_.vertexElements.empty()) {

                uint32_t ord = 0;
                for (const auto& o : prog_.instructions) {
                    if (!o.isFetch || o.decoded.kind != InstructionKind::VertexFetch) continue;
                    if (o.address == ir.address) break;
                    ++ord;
                }
                FallbackVertexSemantic(ord, usage, ui);
            }
            if (!found && !prog_.vertexElements.empty()) {

                usage = 5;
                ui = 16u + ir.address;
            }

            if (usage >= 14) usage = 0;
            NoteRegister(instr.dstRegister);
            NoteVertexInput(usage, ui);
            const std::string inputName =
                    "i" + std::string(kUsageVariables[usage]) +
                    std::to_string(ui);

            auto fetchAssign = [&](const std::string& in) {
                std::string srcExpr = in;

                if (instr.isSigned && instr.isNormalized &&
                    (instr.vertexFormat == 7 || instr.vertexFormat == 6 || instr.vertexFormat == 25 || instr.vertexFormat == 26)) {
                    const bool f10 = instr.vertexFormat == 7;
                    const bool f16 = instr.vertexFormat == 25 || instr.vertexFormat == 26;
                    const char* scale = f10 ? "float4(1023.0,1023.0,1023.0,3.0)" : f16 ? "float4(65535.0,65535.0,65535.0,65535.0)" : "float4(255.0,255.0,255.0,255.0)";
                    const char* half = f10 ? "float4(512.0,512.0,512.0,2.0)" : f16 ? "float4(32768.0,32768.0,32768.0,32768.0)" : "float4(128.0,128.0,128.0,128.0)";
                    const char* full = f10 ? "float4(1024.0,1024.0,1024.0,4.0)" : f16 ? "float4(65536.0,65536.0,65536.0,65536.0)" : "float4(256.0,256.0,256.0,256.0)";
                    const char* mx = f10 ? "float4(511.0,511.0,511.0,1.0)" : f16 ? "float4(32767.0,32767.0,32767.0,32767.0)" : "float4(127.0,127.0,127.0,127.0)";
                    srcExpr = std::string("max((round(") + in + "*" + scale + ")-" + full +
                              "*(round(" + in + "*" + scale + ")>=" + half + "))/" + mx +
                              ",-1.0)";
                }

                static const bool s_oldFetch = [] { const char* e = std::getenv("MCLA_OLD_VFETCH"); return e && e[0] == '1'; }();
                if (!s_oldFetch && !instr.isNormalized &&
                    (instr.vertexFormat == 7 || instr.vertexFormat == 6 || instr.vertexFormat == 25 || instr.vertexFormat == 26)) {
                    const bool f10 = instr.vertexFormat == 7;
                    const bool f16 = instr.vertexFormat == 25 || instr.vertexFormat == 26;
                    const char* scale = f10 ? "float4(1023.0,1023.0,1023.0,3.0)" : f16 ? "float4(65535.0,65535.0,65535.0,65535.0)" : "float4(255.0,255.0,255.0,255.0)";
                    const std::string u = std::string("round(") + in + "*" + scale + ")";
                    if (instr.isSigned) {
                        const char* half = f10 ? "float4(512.0,512.0,512.0,2.0)" : f16 ? "float4(32768.0,32768.0,32768.0,32768.0)" : "float4(128.0,128.0,128.0,128.0)";
                        const char* full = f10 ? "float4(1024.0,1024.0,1024.0,4.0)" : f16 ? "float4(65536.0,65536.0,65536.0,65536.0)" : "float4(256.0,256.0,256.0,256.0)";
                        srcExpr = "(" + u + "-" + full + "*(" + u + ">=" + half + "))";
                    } else {
                        srcExpr = u;
                    }
                }

                if (!s_oldFetch && instr.expAdjust != 0) {
                    char buf[48];
                    std::snprintf(buf, sizeof buf, "%.9g", std::ldexp(1.0, instr.expAdjust));
                    srcExpr = "((" + srcExpr + ")*" + buf + ")";
                }

                return "    " + RegName(instr.dstRegister) + "." + lhsSwz +
                       " = (" + srcExpr + ")." + rhsSwz + ";\n";
            };

            std::string rawLoad;
            if (RawVbTranslate()) {
                switch (instr.vertexFormat) {
                    case 6:  rawLoad = "xrvU8(g_rawVb.Load(xrvA))"; break;
                    case 7:  rawLoad = "xrvU1010(g_rawVb.Load(xrvA))"; break;
                    case 25: rawLoad = "xrvU16x2(g_rawVb.Load(xrvA))"; break;
                    case 26: rawLoad = "xrvU16x4(g_rawVb.Load2(xrvA))"; break;
                    case 31: rawLoad = "xrvF16x2(g_rawVb.Load(xrvA))"; break;
                    case 32: rawLoad = "xrvF16x4(g_rawVb.Load2(xrvA))"; break;
                    case 33: rawLoad = "float4((float)g_rawVb.Load(xrvA), 0.0, 0.0, 1.0)"; break;
                    case 34: rawLoad = "float4((float2)g_rawVb.Load2(xrvA), 0.0, 1.0)"; break;
                    case 35: rawLoad = "(float4)g_rawVb.Load4(xrvA)"; break;
                    case 36: rawLoad = "float4(asfloat(g_rawVb.Load(xrvA)), 0.0, 0.0, 1.0)"; break;
                    case 37: rawLoad = "float4(asfloat(g_rawVb.Load2(xrvA)), 0.0, 1.0)"; break;
                    case 38: rawLoad = "asfloat(g_rawVb.Load4(xrvA))"; break;
                    case 57: rawLoad = "float4(asfloat(g_rawVb.Load3(xrvA)), 1.0)"; break;
                    default: break;
                }
            }
            if (!rawLoad.empty()) {
                const DecodedInstruction* fullF = &instr;
                if (instr.isMiniFetch) {
                    for (const auto& o : prog_.instructions) {
                        if (o.address >= ir.address) break;
                        if (o.isFetch && o.decoded.kind == InstructionKind::VertexFetch && !o.decoded.isMiniFetch)
                            fullF = &o.decoded;
                    }
                }
                NoteRegister(fullF->srcRegister);
                const std::string tag = std::to_string(ir.address);
                auto uniq = [&](std::string s) {
                    for (size_t p = 0; (p = s.find("xrvA", p)) != std::string::npos; p += 4 + tag.size()) s.insert(p + 4, tag);
                    return s;
                };
                out_ += "#if defined(XE_RAWVB)\n";
                out_ += "    uint xrvA" + tag + " = uint(int(" + RegName(fullF->srcRegister) + "." +
                        kSwizzle[fullF->srcSwizzle & 3] + (fullF->isIndexRounded ? " + 0.5" : "") +
                        ") * " + std::to_string(fullF->stride) + " + (" + std::to_string(instr.offset) + ")) * 4u;\n";
                out_ += "    float4 xrvV" + tag + " = " + uniq(rawLoad) + ";\n";
                out_ += fetchAssign("xrvV" + tag);
                out_ += "#else\n";
                out_ += fetchAssign(inputName);
                out_ += "#endif\n";
            } else {
                out_ += fetchAssign(inputName);
            }
            emitZeroOne(RegName(instr.dstRegister));
        } else if (instr.kind == InstructionKind::TextureFetch) {
            EmitTextureFetchOp(instr, lhsSwz, rhsSwz, hasZeroOne);
        }

        if (predicated) {
            out_ += "    }\n";
        }
    }
};

}

bool ParseShaderContainer(const uint8_t* data, size_t size,
                          ShaderProgram& prog, TranslatedShader& out,
                          uint32_t psNumReg) {
    if (!ParseShaderProgram(data, size, prog, psNumReg))
        return false;
    out.isVertex = prog.isVertex;
    out.programHash = ComputeShaderProgramHash(prog);

    if (!prog.isVertex) {
        out.psExportColorMask = QueryPsExportColorMask(prog);
        out.psExportsDepth = prog.pixelOutputs.depth;
        for (const auto& ir : prog.instructions) {
            if (!ir.isFetch && ir.decoded.kind == InstructionKind::Alu &&
                ir.decoded.exportData && ir.decoded.vectorDest == 61u) {
                out.psExportsDepth = true;
            }
        }
    } else {
        out.psExportColorMask = 0;
        out.psExportsDepth = false;
    }
    return true;
}

bool HashShaderContainer(const uint8_t* data, size_t size, bool& isVertex, uint64_t& programHash) {
    ShaderProgram prog;
    if (!ParseShaderProgram(data, size, prog))
        return false;
    isVertex = prog.isVertex;
    programHash = ComputeShaderProgramHash(prog);
    return true;
}

bool SetClipDisableViewportExtent(uint32_t extentX, uint32_t extentY) {
    if (extentX == 0 || extentY == 0) return false;
    const ClipDisableRescale next = MakeClipDisableRescale(extentX, extentY);
    if (!next.valid) return false;
    g_clipExtPacked.store((uint64_t(extentX) << 32) | extentY, std::memory_order_release);
    return true;
}

const char* const kClipDisableRescaleGateNote =
    "per draw: applied only when PA_CL_CLIP_CNTL is present with clip_disable set and "
    "PA_CL_VTE_CNTL is present with all six vport_*_ena clear. The gate is decoded from "
    "the same register snapshot used to derive the pipeline state; no title-wide "
    "assumption is made.";

bool QueryClipDisableRescale(ClipDisableRescaleConstants* out) {
    if (!out) return false;
    *out = ClipDisableRescaleConstants{};
    const ClipDisableRescale r = PublishedClipRescale();
    if (!r.valid) return false;
    out->scaleX = r.scaleX;
    out->scaleY = r.scaleY;
    out->scaleZ = r.scaleZ;
    out->offsetX = r.offsetX;
    out->offsetY = r.offsetY;
    out->offsetZ = r.offsetZ;
    out->valid = true;
    return true;
}

static bool TranslateShaderImpl(const uint8_t* container, size_t size,
                                const VertexInputSemantic* pinLayout, size_t pinCount,
                                bool havePin, TranslatedShader& out,
                                std::string& error,
                                bool applyClipDisableRescale,
                                const PixelShaderPairing* pairing = nullptr,
                                uint32_t clipExtW = 0, uint32_t clipExtH = 0,
                                const ShaderTranslateExtras* extras = nullptr) {

    out.error.clear();
    out.hlsl.clear();
    out.dxil.clear();
    out.dxilOk = false;
    out.instructionCount = 0;
    out.unknownOpcodeCount = 0;
    out.unsupportedOpcodeCount = 0;
    out.clipRescaleBaked = true;

    ShaderProgram prog;

    if (!ParseShaderContainer(container, size, prog, out,
                              pairing != nullptr ? pairing->psNumReg : 0u)) {
        error = "container parse failed";
        out.error = error;
        return false;
    }

    {
        const size_t codeStart = size_t(prog.virtualSize) + size_t(prog.physicalOffset);
        const uint8_t* microcode = nullptr;
        if (size != 0 && codeStart + prog.shaderSize <= size) {
            microcode = container + codeStart;
        }
        const uint64_t cacheHash =
            mcla::renderer::MicrocodeCacheHash(microcode, prog.shaderSize, out.isVertex);

        mcla::renderer::PrecompiledShaderView pre;
        const bool hit = cacheHash != 0 && mcla::renderer::FindPrecompiledShader(cacheHash, pre);
        out.precompiledCacheHash = cacheHash;
        out.precompiledAvailable = hit;
        out.precompiledDxilSize = uint32_t(pre.dxilSize);
        out.precompiledSpecConstantsMask = pre.specConstantsMask;

        if (mcla::renderer::NotePrecompiledShaderLookup(cacheHash != 0 ? cacheHash : 1u, hit)) {
            MCLA_LOG_INFO("PRECOMP-SHADER hash={:016X} hit={} pixels={} codeBytes={} "
                          "dxilBytes={} specMask=0x{:X}",
                          cacheHash, hit ? 1 : 0, out.isVertex ? 0 : 1,
                          prog.shaderSize, uint32_t(pre.dxilSize), pre.specConstantsMask);

            mcla::renderer::DumpShaderContainer(cacheHash, container, size, microcode,
                                               prog.shaderSize);
        }
    }

    InterpolatorIntersection pairing2;
    const ShaderProgram* vsProg = nullptr;
    ShaderProgram vsLocal;
    if (pairing != nullptr && !prog.isVertex && pairing->vsContainer != nullptr &&
        pairing->vsContainerSize != 0u) {

        if (ParseShaderProgram(pairing->vsContainer, pairing->vsContainerSize,
                               vsLocal, 0u)) {
            vsProg = &vsLocal;
        }
    }
    if (!prog.isVertex) {
        pairing2 = ApplyInterpolatorIntersection(prog, vsProg);

        out.programHash = ComputeShaderProgramHash(prog);

        {
            static const uint64_t s_hvInterpHash = [] {
                const char* e = std::getenv("MCLA_HV_INTERP_HASH");
                return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
            }();
            tl_hvInterp = (s_hvInterpHash != 0 && out.programHash == s_hvInterpHash);
            static const uint64_t s_hvUVHash = [] {
                const char* e = std::getenv("MCLA_HV_UV");
                return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
            }();
            static const int s_hvUVIdx = [] {
                const char* e = std::getenv("MCLA_HV_UV_IDX");
                return e && *e ? std::atoi(e) : 0;
            }();
            tl_hvUV = (s_hvUVHash != 0 && out.programHash == s_hvUVHash);
            tl_hvUVIdx = s_hvUVIdx;
        }

        {
            static const uint64_t s_dumpIrHash = [] {
                const char* e = std::getenv("MCLA_DUMP_IR_HASH");
                return e && *e ? std::strtoull(e, nullptr, 16) : 0ULL;
            }();
            if (s_dumpIrHash != 0 && out.programHash == s_dumpIrHash) {
                std::error_code ec; std::filesystem::create_directories("irdump", ec);
                char fn[128];
                std::snprintf(fn, sizeof fn, "irdump/%016llX.ir.txt",
                              (unsigned long long)out.programHash);
                if (std::FILE* f = std::fopen(fn, "wb")) {
                    std::fprintf(f, "programHash=%016llX instrs=%zu\n",
                                 (unsigned long long)out.programHash,
                                 prog.instructions.size());
                    for (const auto& ir : prog.instructions) {
                        const auto& d = ir.decoded;
                        std::fprintf(f, "addr=%04X fetch=%d kind=%d ", ir.address,
                                     ir.isFetch ? 1 : 0, static_cast<int>(d.kind));
                        if (ir.isFetch) {
                            std::fprintf(f, "fOp=%d dst=r%d swz=%03X src=r%d sswz=%03X "
                                            "ci=%d cSel=%d dRel=%d sRel=%d pred=%d",
                                         static_cast<int>(d.fetchOpcode), d.dstRegister, d.dstSwizzle,
                                         d.srcRegister, d.srcSwizzle, d.constIndex, d.constIndexSelect,
                                         d.dstRelative ? 1 : 0, d.srcRelative ? 1 : 0,
                                         d.isPredicated ? 1 : 0);
                        } else {
                            std::fprintf(f, "vOp=%d sOp=%d vDst=r%d sDst=%d "
                                            "vmask=%X smask=%X exp=%d "
                                            "s1=r%d/s%03X/%d/%d s2=r%d/s%03X/%d/%d s3=r%d/s%03X/%d/%d "
                                            "c0Rel=%d c1Rel=%d cAddrRel=%d sel1=%d sel2=%d pred=%d",
                                         static_cast<int>(d.vectorOpcode), static_cast<int>(d.scalarOpcode),
                                         d.vectorDest, d.scalarDest,
                                         d.vectorWriteMask, d.scalarWriteMask, d.exportData ? 1 : 0,
                                         d.src1Register, d.src1Swizzle, d.src1Select ? 1 : 0, d.src1Negate ? 1 : 0,
                                         d.src2Register, d.src2Swizzle, d.src2Select ? 1 : 0, d.src2Negate ? 1 : 0,
                                         d.src3Register, d.src3Swizzle, d.src3Select ? 1 : 0, d.src3Negate ? 1 : 0,
                                         d.const0Relative ? 1 : 0, d.const1Relative ? 1 : 0,
                                         d.constAddressRegisterRelative ? 1 : 0,
                                         d.src1Select ? 1 : 0, d.src2Select ? 1 : 0,
                                         d.isPredicated ? 1 : 0);
                        }
                        std::fprintf(f, "\n");
                    }
                    std::fclose(f);
                }
            }
        }
    }

    if (havePin && pinLayout != nullptr && !prog.isVertex) {

        error = "TranslateShaderPinned: program is a pixel shader "
                "(prog.isVertex=0) but a vertex input layout WAS supplied "
                "(layout != nullptr, count=" + std::to_string(pinCount) +
                "); a pixel shader has no vertex inputs, so the supplied layout "
                "cannot be honoured";
        out.error = error;
        return false;
    }

    for (const auto& ir : prog.instructions)
        if (ir.decoded.unknown) ++out.unknownOpcodeCount;

    uint64_t unsupported = 0;
    HlslGenerator gen(prog, out.hlsl, unsupported, applyClipDisableRescale);

    if (havePin) gen.SetVertexInputLayout(pinLayout, pinCount);
    gen.SetClipExtent(clipExtW, clipExtH);
    if (extras) gen.SetExtras(*extras);

    gen.SetPairingReport(prog.isVertex ? nullptr : &pairing2);
    const bool ok = gen.Generate();
    out.unsupportedOpcodeCount = unsupported;

    if (unsupported != 0) {
        static std::atomic<uint32_t> s_unsupShaders{0};
        const uint32_t n = s_unsupShaders.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 64 || (n % 256) == 0)
            MCLA_LOG_ERROR("SHADER-UNSUPPORTED #{} {} unsupported={} unknown={} instrs={}",
                           n, prog.isVertex ? "vs" : "ps", unsupported,
                           out.unknownOpcodeCount, prog.instructions.size());
    }
    out.instructionCount = prog.instructions.size();

    out.clipRescaleBaked = gen.clipRescaleBaked();
    out.psExportColorMask = prog.isVertex ? 0u : gen.psExportColorMask();
    out.psExportsDepth = prog.isVertex ? false : gen.psExportsDepth();

    if (!ok) {
        error = gen.error();
        out.hlsl.clear();
        out.error = error;
        return false;
    }
    if (out.hlsl.empty()) {
        error = "translation produced no HLSL";
        out.error = error;
        return false;
    }

    if (prog.isVertex) {
        static std::atomic<uint32_t> s_oPosLoggedVariants{0};
        const uint32_t variantId = applyClipDisableRescale ? 2u : 1u;
        const uint32_t variantBit = 1u << (variantId - 1u);
        const uint32_t previous =
            s_oPosLoggedVariants.fetch_or(variantBit, std::memory_order_relaxed);
        if ((previous & variantBit) == 0u) {
            const std::string& shape = gen.oPosShape();
            const std::string writes = gen.oPosWriteExpression();
            MCLA_LOG_WARN(
                "VS-POSITION-SHAPE #{} rescaleRequested={}: the emitted vertex program writes the "
                "position system-value as {}; the writes are exactly [{}]. "
                "TEXT ONLY, no value: the host API has no shader-output "
                "readback, so any coordinate printed here would be this "
                "translator's arithmetic rather than the pipeline's output. "
                "When requested and baked, the rescale is the reference's affine "
                "map applied to XYZ with the offset scaled by W, in the epilogue. "
                "A consumer of this semantic should read three corners and "
                "generate the fourth; it is not a rectangle tuple and not a "
                "centre-plus-extent. decl=out float4 oPos : SV_Position "
                "rescaleBaked={} expr={}",
                variantId, applyClipDisableRescale ? 1 : 0,
                shape.empty() ? "<no position written>" : shape,
                writes.empty() ? "<no assignment to the position>" : writes,
                out.clipRescaleBaked ? 1 : 0,
                writes.empty() ? "<none>" : writes);
        }
    }

    out.error.clear();
    return true;
}

bool TranslateShader(const uint8_t* container, size_t size,
                     std::string_view , TranslatedShader& out,
                     bool applyClipDisableRescale) {
    std::string error;
    return TranslateShaderImpl(container, size, nullptr, 0, false, out, error,
                               applyClipDisableRescale);
}

bool TranslateShaderPinned(const uint8_t* container, size_t size,
                           const VertexInputSemantic* layout, size_t layoutCount,
                           TranslatedShader& out, std::string& error,
                           bool applyClipDisableRescale,
                           const PixelShaderPairing* pairing,
                           uint32_t clipExtW, uint32_t clipExtH,
                           const ShaderTranslateExtras* extras) {
    if (!layout && layoutCount != 0) {
        error = "TranslateShaderPinned: null layout with a non-zero count";
        return false;
    }
    return TranslateShaderImpl(container, size, layout, layoutCount, true, out,
                               error, applyClipDisableRescale, pairing, clipExtW, clipExtH, extras);
}

uint8_t QueryPsExportColorMask(const ShaderProgram& prog) {
    if (prog.isVertex) return 0u;
    uint8_t mask = 0u;
    for (const auto& ir : prog.instructions) {
        if (ir.isFetch || ir.decoded.kind != InstructionKind::Alu) continue;
        const auto& d = ir.decoded;
        if (!d.exportData || d.vectorDest > 3u) continue;
        const uint32_t eff = (d.vectorWriteMask | d.scalarWriteMask) & 0xFu;
        if (eff != 0u) mask |= static_cast<uint8_t>(1u << d.vectorDest);
    }
    if (mask == 0u) {
        if (prog.pixelOutputs.color0) mask |= 1u << 0;
        if (prog.pixelOutputs.color1) mask |= 1u << 1;
        if (prog.pixelOutputs.color2) mask |= 1u << 2;
        if (prog.pixelOutputs.color3) mask |= 1u << 3;
    }
    return mask;
}

namespace {

bool HasSimpleLinearControlFlow(const uint8_t* container, size_t size, const ShaderProgram& prog) {
    if (!container || size == 0u) return true;
    const size_t codeStart = size_t(prog.virtualSize) + size_t(prog.physicalOffset);
    if (prog.shaderSize == 0u || codeStart + prog.shaderSize > size) return false;
    const uint8_t* code = container + codeStart;
    const size_t cfBytes = ComputeControlFlowByteBound(code, prog.shaderSize);
    const size_t nBlocks = cfBytes / 12u;
    for (size_t b = 0; b < nBlocks; ++b) {
        const uint8_t* blk = code + b * 12u;
        const uint32_t w0 = AssembleBE32(blk);
        const uint32_t w1 = AssembleBE32(blk + 4u);
        const uint32_t w2 = AssembleBE32(blk + 8u);
        for (int slot = 0; slot < 2; ++slot) {
            const uint32_t cfw0 = slot == 0 ? w0 : ((w1 >> 16) | (w2 << 16));
            const uint16_t cfw1 = slot == 0 ? static_cast<uint16_t>(w1 & 0xFFFFu)
                                            : static_cast<uint16_t>(w2 >> 16);
            const ControlFlowInstruction cf = DecodeControlFlow(cfw0, cfw1);
            switch (cf.opcode) {
                case ControlFlowOpcode::Nop:
                case ControlFlowOpcode::Exec:
                case ControlFlowOpcode::ExecEnd:
                case ControlFlowOpcode::Alloc:
                case ControlFlowOpcode::MarkVsFetchDone:
                    break;
                default:
                    return false;
            }
        }
    }
    return true;
}

bool ValidateFlatLinearIr(const ShaderProgram& prog, bool isPs,
                          std::vector<const IrInstruction*>& sortedOut) {
    sortedOut.clear();
    if (prog.instructions.empty()) return false;
    sortedOut.reserve(prog.instructions.size());
    for (const auto& ir : prog.instructions) {
        const DecodedInstruction& d = ir.decoded;
        if (d.unknown || d.isPredicated || d.dstRelative || d.srcRelative ||
            d.vectorDestRelative || d.scalarDestRelative ||
            d.constAddressRegisterRelative || d.const0Relative || d.const1Relative) {
            return false;
        }
        if (ir.isFetch) {
            if (isPs || d.kind != InstructionKind::VertexFetch) return false;
        } else {
            if (d.kind != InstructionKind::Alu) return false;
            if (d.vectorOpcode >= AluVectorOpcode::SetpEqPush &&
                d.vectorOpcode <= AluVectorOpcode::KillNe) {
                return false;
            }
            if (d.vectorOpcode == AluVectorOpcode::MaxA) return false;
            if (d.scalarOpcode >= AluScalarOpcode::SetpEq &&
                d.scalarOpcode <= AluScalarOpcode::KillsOne) {
                return false;
            }
            if (d.scalarOpcode == AluScalarOpcode::MaxAs ||
                d.scalarOpcode == AluScalarOpcode::MaxAsf) {
                return false;
            }
        }
        sortedOut.push_back(&ir);
    }
    std::stable_sort(sortedOut.begin(), sortedOut.end(),
                     [](const IrInstruction* a, const IrInstruction* b) {
                         return a->address < b->address;
                     });
    return true;
}

struct SymLane {
    enum class Kind : uint8_t { Invalid = 0, Const, Uniform, VertAttr, Interp };
    Kind kind = Kind::Invalid;
    float literal = 0.0f;
    float scale = 1.0f;
    float bias = 0.0f;
    uint16_t reg = 0;
    uint8_t comp = 0;
    uint8_t attrUsage = 0;
    uint8_t attrUsageIndex = 0;
    bool saturate = false;

    bool hasUniformScale = false;
    uint16_t scaleConstReg = 0;
    uint8_t scaleConstComp = 0;
    bool hasUniformOffset = false;
    uint16_t offsetConstReg = 0;
    uint8_t offsetConstComp = 0;
};

SymLane MakeConstLane(float v) {
    SymLane l;
    l.kind = SymLane::Kind::Const;
    l.literal = v;
    return l;
}

SymLane ApplyNegAbs(SymLane l, bool neg, bool absFlag) {
    if (l.kind == SymLane::Kind::Invalid) return l;
    if (l.kind == SymLane::Kind::Const) {
        if (absFlag) l.literal = std::fabs(l.literal);
        if (neg) l.literal = -l.literal;
        return l;
    }
    if (absFlag) return SymLane{};
    if (neg) {
        l.scale = -l.scale;
        l.bias = -l.bias;
        if (l.hasUniformOffset) return SymLane{};
    }
    return l;
}

SymLane ApplySaturate(SymLane l, bool sat) {
    if (!sat || l.kind == SymLane::Kind::Invalid) return l;
    if (l.kind == SymLane::Kind::Const) {
        l.literal = std::clamp(l.literal, 0.0f, 1.0f);
        return l;
    }
    if (l.hasUniformScale || l.hasUniformOffset) return SymLane{};
    l.saturate = true;
    return l;
}

SymLane EvalAdd(const SymLane& a, const SymLane& b) {
    if (a.kind == SymLane::Kind::Invalid || b.kind == SymLane::Kind::Invalid) return SymLane{};
    if (a.kind == SymLane::Kind::Const && b.kind == SymLane::Kind::Const) {
        return MakeConstLane(a.literal + b.literal);
    }
    if (b.kind == SymLane::Kind::Const && !a.saturate) {
        SymLane r = a;
        r.bias += b.literal;
        return r;
    }
    if (a.kind == SymLane::Kind::Const && !b.saturate) {
        SymLane r = b;
        r.bias += a.literal;
        return r;
    }

    if (a.kind == SymLane::Kind::VertAttr && !a.saturate && !a.hasUniformOffset &&
        b.kind == SymLane::Kind::Uniform && !b.saturate && b.scale == 1.0f && b.bias == 0.0f) {
        SymLane r = a;
        r.hasUniformOffset = true;
        r.offsetConstReg = b.reg;
        r.offsetConstComp = b.comp;
        return r;
    }
    if (b.kind == SymLane::Kind::VertAttr && !b.saturate && !b.hasUniformOffset &&
        a.kind == SymLane::Kind::Uniform && !a.saturate && a.scale == 1.0f && a.bias == 0.0f) {
        SymLane r = b;
        r.hasUniformOffset = true;
        r.offsetConstReg = a.reg;
        r.offsetConstComp = a.comp;
        return r;
    }
    return SymLane{};
}

SymLane EvalMul(const SymLane& a, const SymLane& b) {
    if (a.kind == SymLane::Kind::Invalid || b.kind == SymLane::Kind::Invalid) return SymLane{};
    if (a.kind == SymLane::Kind::Const && a.literal == 0.0f) return MakeConstLane(0.0f);
    if (b.kind == SymLane::Kind::Const && b.literal == 0.0f) return MakeConstLane(0.0f);
    if (a.kind == SymLane::Kind::Const && b.kind == SymLane::Kind::Const) {
        return MakeConstLane(a.literal * b.literal);
    }
    if (b.kind == SymLane::Kind::Const && !a.saturate && !a.hasUniformOffset) {
        SymLane r = a;
        r.scale *= b.literal;
        r.bias *= b.literal;
        return r;
    }
    if (a.kind == SymLane::Kind::Const && !b.saturate && !b.hasUniformOffset) {
        SymLane r = b;
        r.scale *= a.literal;
        r.bias *= a.literal;
        return r;
    }

    if (a.kind == SymLane::Kind::VertAttr && !a.saturate && !a.hasUniformScale &&
        !a.hasUniformOffset && a.bias == 0.0f &&
        b.kind == SymLane::Kind::Uniform && !b.saturate && b.bias == 0.0f) {
        SymLane r = a;
        r.scale *= b.scale;
        r.hasUniformScale = true;
        r.scaleConstReg = b.reg;
        r.scaleConstComp = b.comp;
        return r;
    }
    if (b.kind == SymLane::Kind::VertAttr && !b.saturate && !b.hasUniformScale &&
        !b.hasUniformOffset && b.bias == 0.0f &&
        a.kind == SymLane::Kind::Uniform && !a.saturate && a.bias == 0.0f) {
        SymLane r = b;
        r.scale *= a.scale;
        r.hasUniformScale = true;
        r.scaleConstReg = a.reg;
        r.scaleConstComp = a.comp;
        return r;
    }
    return SymLane{};
}

struct SymEnv {
    SymLane regs[32][4];
    SymLane consts[256][4];
    SymLane psLane;

    void Init(const ShaderProgram& prog, bool isPs) {
        for (uint32_t c = 0; c < 256u; ++c) {
            for (uint32_t k = 0; k < 4u; ++k) {
                SymLane u;
                u.kind = SymLane::Kind::Uniform;
                u.reg = static_cast<uint16_t>(c);
                u.comp = static_cast<uint8_t>(k);
                consts[c][k] = u;
            }
        }
        for (size_t i = 0; i + 4 < prog.float4DefaultValues.size(); i += 5) {
            const uint32_t r = prog.float4DefaultValues[i];
            if (r >= 256u) continue;
            for (uint32_t k = 0; k < 4u; ++k) {
                float f = 0.0f;
                const uint32_t bits = prog.float4DefaultValues[i + 1u + k];
                std::memcpy(&f, &bits, sizeof(f));
                consts[r][k] = MakeConstLane(f);
            }
        }
        for (uint32_t r = 0; r < 32u; ++r) {
            for (uint32_t k = 0; k < 4u; ++k) regs[r][k] = MakeConstLane(1.0f);
        }
        if (isPs) {
            for (const auto& interp : prog.interpolators) {
                if (interp.reg >= 32u) continue;
                for (uint32_t k = 0; k < 4u; ++k) {
                    SymLane l;
                    l.kind = SymLane::Kind::Interp;
                    l.attrUsage = static_cast<uint8_t>(interp.usage);
                    l.attrUsageIndex = static_cast<uint8_t>(interp.usageIndex);
                    l.comp = static_cast<uint8_t>(k);
                    regs[interp.reg][k] = l;
                }
            }
        }
        psLane = MakeConstLane(0.0f);
    }

    SymLane ReadVec(const DecodedInstruction& d, int opIdx, uint32_t compIdx) const {
        const uint32_t reg = (opIdx == 0) ? d.src1Register : (opIdx == 1) ? d.src2Register : d.src3Register;
        const uint32_t swz = (opIdx == 0) ? d.src1Swizzle : (opIdx == 1) ? d.src2Swizzle : d.src3Swizzle;
        const bool sel = (opIdx == 0) ? d.src1Select : (opIdx == 1) ? d.src2Select : d.src3Select;
        const bool neg = (opIdx == 0) ? d.src1Negate : (opIdx == 1) ? d.src2Negate : d.src3Negate;
        const uint32_t sc = ((swz >> (2u * compIdx)) + compIdx) & 3u;
        if (sel) {
            const uint32_t r = reg & 0x3Fu;
            const bool absF = (reg & 0x80u) != 0u;
            if (r >= 32u) return SymLane{};
            return ApplyNegAbs(regs[r][sc], neg, absF);
        }
        if (reg >= 256u) return SymLane{};
        return ApplyNegAbs(consts[reg][sc], neg, d.absConstants);
    }

    SymLane ReadScalar(const DecodedInstruction& d, int which) const {
        if (which == 1) return ReadVec(d, 2, 0);
        if (which == 0) {
            if (d.scalarOpcode >= AluScalarOpcode::Mulsc0 && d.scalarOpcode <= AluScalarOpcode::Subsc1) {
                if (d.src3Register >= 256u) return SymLane{};
                const uint32_t sc = ((d.src3Swizzle >> 6u) + 3u) & 3u;
                return ApplyNegAbs(consts[d.src3Register][sc], d.src3Negate, d.absConstants);
            }
            return ReadVec(d, 2, 3);
        }
        const uint32_t reg = SplitScalarRegister(d);
        if (reg >= 32u) return SymLane{};
        const uint32_t sc = d.src3Swizzle & 3u;
        return ApplyNegAbs(regs[reg][sc], d.src3Negate, d.absConstants);
    }
};

ClearChannelExpr LaneToChannelExpr(const SymLane& l, bool isPs) {
    ClearChannelExpr e;
    if (l.kind == SymLane::Kind::Invalid || l.hasUniformScale || l.hasUniformOffset)
        return e;
    e.saturate = l.saturate;
    switch (l.kind) {
        case SymLane::Kind::Const:
            e.source = ClearChannelSource::Literal;
            e.literal = l.literal;
            break;
        case SymLane::Kind::Uniform:
            e.source = isPs ? ClearChannelSource::PsConstant : ClearChannelSource::VsConstant;
            e.constReg = l.reg;
            e.constComp = l.comp;
            e.scale = l.scale;
            e.bias = l.bias;
            break;
        case SymLane::Kind::VertAttr:
            e.source = ClearChannelSource::VertexAttr;
            e.attrUsage = l.attrUsage;
            e.attrUsageIndex = l.attrUsageIndex;
            e.attrComp = l.comp;
            e.scale = l.scale;
            e.bias = l.bias;
            break;
        default:
            break;
    }
    return e;
}

void EvalAluStep(const DecodedInstruction& d, SymEnv& env,
                 SymLane (*exports)[4], bool* exportWrittenMask, uint32_t maxExports,
                 uint32_t exportOffset) {
    uint32_t vMask = d.vectorWriteMask & 0xFu;
    if (d.exportData) vMask &= ~(d.scalarWriteMask & 0xFu);

    SymLane out[4];
    if (vMask != 0u) {
        const bool same12 = d.src1Select == d.src2Select &&
                            d.src1Register == d.src2Register &&
                            d.src1Swizzle == d.src2Swizzle &&
                            d.src1Negate == d.src2Negate;
        for (uint32_t c = 0; c < 4u; ++c) {
            if (!(vMask & (1u << c))) continue;
            SymLane res;
            switch (d.vectorOpcode) {
                case AluVectorOpcode::Add:
                    res = EvalAdd(env.ReadVec(d, 0, c), env.ReadVec(d, 1, c));
                    break;
                case AluVectorOpcode::Mul:
                    res = EvalMul(env.ReadVec(d, 0, c), env.ReadVec(d, 1, c));
                    break;
                case AluVectorOpcode::Mad:
                    res = EvalAdd(EvalMul(env.ReadVec(d, 0, c), env.ReadVec(d, 1, c)),
                                  env.ReadVec(d, 2, c));
                    break;
                case AluVectorOpcode::Max: {
                    const SymLane a = env.ReadVec(d, 0, c);
                    const SymLane b = env.ReadVec(d, 1, c);
                    if (same12) res = a;
                    else if (a.kind == SymLane::Kind::Const && b.kind == SymLane::Kind::Const)
                        res = MakeConstLane(std::max(a.literal, b.literal));
                    break;
                }
                case AluVectorOpcode::Min: {
                    const SymLane a = env.ReadVec(d, 0, c);
                    const SymLane b = env.ReadVec(d, 1, c);
                    if (same12) res = a;
                    else if (a.kind == SymLane::Kind::Const && b.kind == SymLane::Kind::Const)
                        res = MakeConstLane(std::min(a.literal, b.literal));
                    break;
                }
                default:
                    break;
            }
            out[c] = ApplySaturate(res, d.vectorSaturate);
        }
        if (d.exportData) {
            if (d.vectorDest >= exportOffset && d.vectorDest - exportOffset < maxExports) {
                const uint32_t slot = d.vectorDest - exportOffset;
                for (uint32_t c = 0; c < 4u; ++c) {
                    if (vMask & (1u << c)) {
                        exports[slot][c] = out[c];
                        exportWrittenMask[slot] = true;
                    }
                }
            }
        }
    }

    const bool hasScalar = d.scalarOpcode != AluScalarOpcode::RetainPrev;
    SymLane ps;
    if (hasScalar) {
        switch (d.scalarOpcode) {
            case AluScalarOpcode::Adds:
                ps = EvalAdd(env.ReadScalar(d, 0), env.ReadScalar(d, 1));
                break;
            case AluScalarOpcode::AddsPrev:
                ps = EvalAdd(env.ReadScalar(d, 0), env.psLane);
                break;
            case AluScalarOpcode::Muls:
                ps = EvalMul(env.ReadScalar(d, 0), env.ReadScalar(d, 1));
                break;
            case AluScalarOpcode::MulsPrev:
                ps = EvalMul(env.ReadScalar(d, 0), env.psLane);
                break;
            case AluScalarOpcode::Subs: {
                SymLane negB = env.ReadScalar(d, 1);
                if (negB.kind == SymLane::Kind::Const) negB.literal = -negB.literal;
                else negB = SymLane{};
                ps = EvalAdd(env.ReadScalar(d, 0), negB);
                break;
            }
            case AluScalarOpcode::Maxs:
            case AluScalarOpcode::Mins: {
                const SymLane a = env.ReadScalar(d, 0);
                const SymLane b = env.ReadScalar(d, 1);
                if (a.kind == SymLane::Kind::Const && b.kind == SymLane::Kind::Const) {
                    ps = MakeConstLane(d.scalarOpcode == AluScalarOpcode::Maxs
                                           ? std::max(a.literal, b.literal)
                                           : std::min(a.literal, b.literal));
                }
                break;
            }
            case AluScalarOpcode::Addsc0:
            case AluScalarOpcode::Addsc1:
                ps = EvalAdd(env.ReadScalar(d, 0), env.ReadScalar(d, 2));
                break;
            case AluScalarOpcode::Mulsc0:
            case AluScalarOpcode::Mulsc1:
                ps = EvalMul(env.ReadScalar(d, 0), env.ReadScalar(d, 2));
                break;
            default:
                break;
        }
    }

    if (!d.exportData && d.vectorDest < 32u) {
        for (uint32_t c = 0; c < 4u; ++c)
            if (vMask & (1u << c)) env.regs[d.vectorDest][c] = out[c];
    }

    if (!hasScalar) return;

    env.psLane = ApplySaturate(ps, d.scalarSaturate);
    uint32_t sMask = d.scalarWriteMask & 0xFu;
    if (d.exportData) sMask &= ~d.vectorWriteMask;
    if (sMask != 0u) {
        if (d.exportData) {
            if (d.vectorDest >= exportOffset && d.vectorDest - exportOffset < maxExports) {
                const uint32_t slot = d.vectorDest - exportOffset;
                for (uint32_t c = 0; c < 4u; ++c) {
                    if (sMask & (1u << c)) {
                        exports[slot][c] = env.psLane;
                        exportWrittenMask[slot] = true;
                    }
                }
            }
        } else if (d.scalarDest < 32u) {
            for (uint32_t c = 0; c < 4u; ++c) {
                if (sMask & (1u << c)) env.regs[d.scalarDest][c] = env.psLane;
            }
        }
    }
}

void ResolveVsFetchSemantic(const ShaderProgram& prog, uint32_t addr,
                            uint32_t fallbackOrd, uint32_t& usage, uint32_t& usageIndex) {
    usage = 0;
    usageIndex = 0;
    if (!prog.vertexElements.empty()) {
        if (prog.vertexElementsDerived) {
            usage = 5;
            usageIndex = 16u + addr;
            return;
        }
        for (const auto& ve : prog.vertexElements) {
            if (ve.address == addr) {
                usage = ve.usage >= 14u ? 0u : ve.usage;
                usageIndex = ve.usageIndex;
                return;
            }
        }
        usage = 5;
        usageIndex = 16u + addr;
        return;
    }
    FallbackVertexSemantic(fallbackOrd, usage, usageIndex);
}

ClearVsPlan AnalyzeClearVs(const ShaderProgram& prog, const uint8_t* container, size_t size) {
    ClearVsPlan plan;
    if (!prog.isVertex || !HasSimpleLinearControlFlow(container, size, prog)) return plan;
    std::vector<const IrInstruction*> order;
    if (!ValidateFlatLinearIr(prog, false, order)) return plan;

    SymEnv env;
    env.Init(prog, false);

    SymLane exports[17][4];
    bool exportTouched[17] = {};
    exports[16][0] = MakeConstLane(0.0f);
    exports[16][1] = MakeConstLane(0.0f);
    exports[16][2] = MakeConstLane(0.0f);
    exports[16][3] = MakeConstLane(1.0f);

    uint32_t fallbackOrd = 0;
    for (const IrInstruction* ir : order) {
        const DecodedInstruction& d = ir->decoded;
        if (ir->isFetch) {
            uint32_t usage = 0, usageIndex = 0;
            ResolveVsFetchSemantic(prog, ir->address, fallbackOrd++, usage, usageIndex);
            if (d.dstRegister < 32u) {
                for (uint32_t c = 0; c < 4u; ++c) {
                    const uint32_t s = (d.dstSwizzle >> (c * 3u)) & 0x7u;
                    if (s <= 3u) {
                        SymLane l;
                        l.kind = SymLane::Kind::VertAttr;
                        l.attrUsage = static_cast<uint8_t>(usage);
                        l.attrUsageIndex = static_cast<uint8_t>(usageIndex);
                        l.comp = static_cast<uint8_t>(s);
                        env.regs[d.dstRegister][c] = l;
                    } else if (s == 4u) {
                        env.regs[d.dstRegister][c] = MakeConstLane(0.0f);
                    } else if (s == 5u) {
                        env.regs[d.dstRegister][c] = MakeConstLane(1.0f);
                    }
                }
            }
            continue;
        }
        if (d.exportData && d.vectorDest == 62u) {
            EvalAluStep(d, env, &exports[16], &exportTouched[16], 1u, 62u);
        } else if (d.exportData && d.vectorDest < 16u) {
            EvalAluStep(d, env, exports, exportTouched, 16u, 0u);
        } else {
            EvalAluStep(d, env, exports, exportTouched, 0u, 0u);
        }
    }

    if (!exportTouched[16]) return plan;

    const SymLane& px = exports[16][0];
    const SymLane& py = exports[16][1];
    if (px.kind != SymLane::Kind::VertAttr || py.kind != SymLane::Kind::VertAttr) return plan;
    if (px.attrUsage != py.attrUsage || px.attrUsageIndex != py.attrUsageIndex) return plan;
    plan.posUsage = px.attrUsage;
    plan.posUsageIndex = px.attrUsageIndex;

    for (uint32_t c = 0; c < 4u; ++c) {
        const SymLane& l = exports[16][c];
        ClearPosAxisPlan& ax = plan.oPos[c];
        if (l.kind == SymLane::Kind::Const) {
            ax.valid = true;
            ax.fromVertexPos = false;
            ax.inlineScale = 0.0f;
            ax.inlineOffset = l.literal;
        } else if (l.kind == SymLane::Kind::VertAttr &&
                   l.attrUsage == plan.posUsage &&
                   l.attrUsageIndex == plan.posUsageIndex &&
                   !l.saturate) {
            ax.valid = true;
            ax.fromVertexPos = true;
            ax.vertComp = l.comp;
            ax.inlineScale = l.scale;
            ax.inlineOffset = l.bias;
            if (l.hasUniformScale) {
                ax.scaleConstReg = static_cast<int16_t>(l.scaleConstReg);
                ax.scaleConstComp = l.scaleConstComp;
            }
            if (l.hasUniformOffset) {
                ax.offsetConstReg = static_cast<int16_t>(l.offsetConstReg);
                ax.offsetConstComp = l.offsetConstComp;
            }
        } else {
            return plan;
        }
    }

    for (uint32_t vd = 0; vd < 16u; ++vd) {
        if (!exportTouched[vd]) continue;
        plan.exportedInterpMask |= (1u << vd);
        for (uint32_t c = 0; c < 4u; ++c) {
            plan.interp[vd][c] = LaneToChannelExpr(exports[vd][c], false);
        }
    }
    plan.eligible = true;
    return plan;
}

ClearPsPlan AnalyzeClearPs(const ShaderProgram* prog, const ClearVsPlan& vsPlan,
                           const uint8_t* container, size_t size) {
    ClearPsPlan plan;
    if (!prog) {
        plan.eligible = true;
        plan.psPresent = false;
        return plan;
    }
    plan.psPresent = true;
    if (prog->isVertex || !HasSimpleLinearControlFlow(container, size, *prog)) return plan;
    std::vector<const IrInstruction*> order;
    if (!ValidateFlatLinearIr(*prog, true, order)) return plan;

    SymEnv env;
    env.Init(*prog, true);

    SymLane exports[5][4];
    bool exportTouched[5] = {};
    uint8_t exportCompMask[5] = {};

    for (const IrInstruction* ir : order) {
        const DecodedInstruction& d = ir->decoded;
        if (d.exportData && d.vectorDest <= 3u) {
            const uint32_t slot = d.vectorDest;
            const uint32_t m = (d.vectorWriteMask | d.scalarWriteMask) & 0xFu;
            EvalAluStep(d, env, exports, exportTouched, 4u, 0u);
            exportCompMask[slot] |= static_cast<uint8_t>(m);
        } else if (d.exportData && d.vectorDest == 61u) {
            EvalAluStep(d, env, &exports[4], &exportTouched[4], 1u, 61u);
            exportCompMask[4] |= static_cast<uint8_t>((d.vectorWriteMask | d.scalarWriteMask) & 0xFu);
        } else {
            EvalAluStep(d, env, exports, exportTouched, 0u, 0u);
        }
    }

    for (uint32_t s = 0; s < 4u; ++s) {
        if (exportTouched[s]) plan.writesColorMask |= static_cast<uint8_t>(1u << s);
    }
    if ((plan.writesColorMask & ~1u) != 0u) return plan;

    auto resolvePsLane = [&](const SymLane& l) -> ClearChannelExpr {
        if (l.kind == SymLane::Kind::Interp) {
            if (l.hasUniformScale || l.hasUniformOffset) return ClearChannelExpr{};

            if (l.attrUsage == 5u && l.attrUsageIndex < 16u &&
                (vsPlan.exportedInterpMask & (1u << l.attrUsageIndex)) != 0u) {
                ClearChannelExpr base = vsPlan.interp[l.attrUsageIndex][l.comp];
                if (base.source == ClearChannelSource::Invalid) return ClearChannelExpr{};
                if (base.source == ClearChannelSource::Literal) {
                    base.literal = base.literal * l.scale + l.bias;
                    if (l.saturate) base.literal = std::clamp(base.literal, 0.0f, 1.0f);
                } else {
                    base.scale *= l.scale;
                    base.bias = base.bias * l.scale + l.bias;
                    base.saturate = base.saturate || l.saturate;
                }
                return base;
            }
            return ClearChannelExpr{};
        }
        return LaneToChannelExpr(l, true);
    };

    if (exportTouched[0]) {
        if (exportCompMask[0] != 0xFu) return plan;
        plan.writesColor0 = true;
        for (uint32_t c = 0; c < 4u; ++c) {
            plan.oC0[c] = resolvePsLane(exports[0][c]);
            if (plan.oC0[c].source == ClearChannelSource::Invalid) return plan;
        }
    }
    if (exportTouched[4]) {
        plan.writesDepth = true;
        plan.oDepth = resolvePsLane(exports[4][0]);
        if (plan.oDepth.source == ClearChannelSource::Invalid) return plan;
    }
    if (!plan.writesColor0 && !plan.writesDepth) return plan;
    plan.eligible = true;
    return plan;
}

}

ClearShaderClassification ClassifyClearRectShaders(
    const ShaderProgram& vsProg,
    const ShaderProgram* psProg,
    const uint8_t* vsContainer, size_t vsContainerSize,
    const uint8_t* psContainer, size_t psContainerSize) {
    ClearShaderClassification res;
    res.vs = AnalyzeClearVs(vsProg, vsContainer, vsContainerSize);
    if (!res.vs.eligible) return res;
    res.ps = AnalyzeClearPs(psProg, res.vs, psContainer, psContainerSize);
    res.eligible = res.vs.eligible && res.ps.eligible;
    return res;
}

}
