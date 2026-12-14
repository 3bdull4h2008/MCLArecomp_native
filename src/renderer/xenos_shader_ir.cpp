#include "xenos_shader_ir.h"

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace mcla::renderer {

static uint32_t ReadBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
static uint16_t ReadBE16(const uint8_t* p) {
    return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

const char* RegisterSetName(RegisterSet set) {
    switch (set) {
        case RegisterSet::Bool:    return "Bool";
        case RegisterSet::Int4:    return "Int4";
        case RegisterSet::Float4:  return "Float4";
        case RegisterSet::Sampler: return "Sampler";
    }
    return "Unknown";
}

static constexpr size_t kContainerHeaderSize = 36;
static constexpr size_t kShaderHeaderSize = 24;

static void DeriveVertexElementsFromInstructionStream(ShaderProgram& out);
static void DerivePixelInterpolatorsFromInstructionStream(ShaderProgram& out);
static void DeriveVertexInterpolatorExports(ShaderProgram& out);

bool ParseShaderProgram(const uint8_t* data, size_t size, ShaderProgram& out,
                        uint32_t psNumReg) {
    if (size < kContainerHeaderSize) return false;

    out.psNumReg = psNumReg;

    out.flags       = ReadBE32(data + 0);
    out.virtualSize = ReadBE32(data + 4);
    out.physicalSize= ReadBE32(data + 8);

    if ((out.flags & 0xFFFFFF00) != 0x102A1100) return false;
    uint32_t f1C = ReadBE32(data + 28);
    uint32_t f20 = ReadBE32(data + 32);
    if (f1C != 0 || f20 != 0) return false;
    if (size_t(out.virtualSize) + size_t(out.physicalSize) > size) return false;

    uint32_t so = ReadBE32(data + 24);
    out.isVertex  = (out.flags & 0x1) != 0;

    if (so + kShaderHeaderSize > out.virtualSize) return false;    const uint8_t* sp = data + so;
    out.physicalOffset   = ReadBE32(sp + 0);
    out.shaderSize       = ReadBE32(sp + 4);
    out.fieldC           = ReadBE32(sp + 12);
    out.field10          = ReadBE32(sp + 16);
    out.interpolatorInfo = ReadBE32(sp + 20);

    const size_t codeStart = size_t(out.virtualSize) + out.physicalOffset;
    if (codeStart + out.shaderSize > size) return false;

    const uint8_t* code = data + codeStart;
    const size_t cfBound = ComputeControlFlowByteBound(code, out.shaderSize);
    const size_t nBlocks = cfBound / 12;

    out.instructions.clear();
    for (size_t b = 0; b < nBlocks; ++b) {
        const uint8_t* blk = code + b * 12;
        uint32_t w0 = ReadBE32(blk);
        uint32_t w1 = ReadBE32(blk + 4);
        uint32_t w2 = ReadBE32(blk + 8);
        for (int slot = 0; slot < 2; ++slot) {
            uint32_t cfw0 = slot == 0 ? w0 : ((w1 >> 16) | (w2 << 16));
            uint16_t cfw1 = slot == 0 ? static_cast<uint16_t>(w1 & 0xFFFF)
                                      : static_cast<uint16_t>(w2 >> 16);
            ControlFlowInstruction cf = DecodeControlFlow(cfw0, cfw1);
            if (!cf.IsExec()) continue;

            const size_t instrBase = size_t(cf.address) * 12;
            for (uint32_t i = 0; i < cf.count; ++i) {
                if (instrBase + size_t(i) * 12 + 12 > out.shaderSize) break;
                const uint8_t* ip = code + instrBase + i * 12;
                uint32_t iw0 = ReadBE32(ip);
                uint32_t iw1 = ReadBE32(ip + 4);
                uint32_t iw2 = ReadBE32(ip + 8);
                bool isFetch = ((cf.sequence >> (2 * i)) & 1) != 0;
                IrInstruction ir;
                ir.address  = uint32_t(cf.address + i);
                ir.isFetch  = isFetch;

                if (isFetch) {
                    ir.fetchFlagBits = uint8_t(((iw1 >> 30) & 0x1) |
                                              (((iw1 >> 31) & 0x1) << 1));
                }
                ir.decoded  = DecodeInstruction(iw0, iw1, iw2, isFetch);
                out.instructions.push_back(ir);
            }
        }
    }

    out.float4DefaultValues.clear();
    {
        const uint32_t defOff = ReadBE32(data + 20);
        if (defOff != 0 && size_t(defOff) + 28 <= out.virtualSize) {
            size_t pos = size_t(defOff) + 20;

            for (uint32_t guard = 0; guard < 512 && pos + 8 <= out.virtualSize; ++guard, pos += 8) {
                const uint32_t w0 = ReadBE32(data + pos);
                if (w0 == 0) break;
                const uint32_t regIndex = w0 >> 16, count = w0 & 0xFFFFu;
                const uint32_t physOff = ReadBE32(data + pos + 4);
                const uint32_t regs = (count + 3) / 4;
                for (uint32_t i = 0; i < regs; ++i) {
                    const size_t vo = size_t(out.virtualSize) + physOff + size_t(i) * 16;
                    if (vo + 16 > size) break;
                    const int32_t reg = int32_t(regIndex + i) - (out.isVertex ? 0 : 256);
                    if (reg < 0 || reg > 255) continue;
                    out.float4DefaultValues.push_back(uint32_t(reg));
                    for (int k = 0; k < 4; ++k) out.float4DefaultValues.push_back(ReadBE32(data + vo + k * 4));
                }
            }
        }
    }
    out.constants.clear();
    uint32_t cto = ReadBE32(data + 16);

    if (cto != 0 && size_t(cto) + 24 <= out.virtualSize) {
        const uint8_t* ctd = data + cto;
        uint32_t ctSize      = ReadBE32(ctd + 0);
        uint32_t ctConstants = ReadBE32(ctd + 12);
        uint32_t ctInfoOff   = ReadBE32(ctd + 16);
        if (size_t(cto) + ctSize <= out.virtualSize) {

            constexpr size_t kConstantInfoSize = 20;
            const uint32_t maxConstants =
                uint32_t(std::min<size_t>(ctSize / kConstantInfoSize, uint32_t(-1)));
            uint32_t capped = std::min(ctConstants, maxConstants);
            for (uint32_t ci = 0; ci < capped; ++ci) {
                const size_t off = size_t(ctInfoOff) + size_t(ci) * kConstantInfoSize;
                if (off + kConstantInfoSize > ctSize) break;
                const uint8_t* ciPtr = ctd + off;
                ConstantEntry entry;
                entry.info.nameOffset    = ReadBE32(ciPtr + 0);
                entry.info.registerSet   = static_cast<RegisterSet>(ReadBE16(ciPtr + 4));
                entry.info.registerIndex = ReadBE16(ciPtr + 6);
                entry.info.registerCount = ReadBE16(ciPtr + 8);
                entry.info.reserved      = ReadBE16(ciPtr + 10);
                entry.info.typeInfo      = ReadBE32(ciPtr + 12);
                entry.info.defaultValue  = ReadBE32(ciPtr + 16);

                {
                    const size_t nameOff = size_t(entry.info.nameOffset);
                    if (nameOff < ctSize) {
                        const uint8_t* ns = ctd + nameOff;
                        size_t remain = ctSize - nameOff;
                        size_t len = 0;
                        while (len < remain && ns[len] != 0) ++len;
                        entry.name.assign(ns, ns + len);
                    }
                }
                if (entry.info.typeInfo != 0 && entry.info.typeInfo + kTypeInfoSize <= ctSize) {
                    const uint8_t* tp = ctd + entry.info.typeInfo;
                    entry.type.parameterClass = ReadBE16(tp + 0);
                    entry.type.parameterType  = ReadBE16(tp + 2);
                    entry.type.rows           = ReadBE16(tp + 4);
                    entry.type.columns        = ReadBE16(tp + 6);
                    entry.type.elements       = ReadBE16(tp + 8);
                    entry.type.structMembers  = ReadBE16(tp + 10);
                    entry.type.structMemberInfo = ReadBE32(tp + 12);
                }
                out.constants.push_back(entry);
            }
        }
    }

    out.vertexElements.clear();
    out.interpolators.clear();
    out.vertexElementsDerived = false;
    out.interpolatorsDerived = false;
    out.pixelOutputs = PixelOutputs{};
    if (out.isVertex) {

        uint32_t veStart = ReadBE32(sp + 24);
        uint32_t veCount = ReadBE32(sp + 28);

        if (veCount <= 32 &&
            size_t(so) + 36 + (size_t(veStart) + veCount + 32) * 4 <= out.virtualSize) {
            for (uint32_t ve = 0; ve < veCount; ++ve) {
                uint32_t val = ReadBE32(sp + 36 + (size_t(veStart) + ve) * 4);
                VertexInput vi;
                vi.address    = val & 0xFFF;
                vi.usage      = (val >> 12) & 0xF;
                vi.usageIndex = (val >> 16) & 0xF;
                out.vertexElements.push_back(vi);
            }

            const uint32_t interpCount = out.interpolatorCount();
            if (interpCount <= 32 && size_t(so) + 36 +
                                         (size_t(veStart) + veCount + interpCount) * 4 <=
                                     out.virtualSize) {
                for (uint32_t i = 0; i < interpCount; ++i) {
                    uint32_t word = ReadBE32(sp + 36 + (size_t(veStart) + veCount + i) * 4);
                    VertexInput in;
                    in.usageIndex = (word >> 0) & 0xF;
                    in.usage      = (word >> 4) & 0xF;
                    in.reg        = (word >> 8) & 0xF;
                    out.interpolators.push_back(in);
                }
            }
        }
    } else {

        uint32_t psOutputs = ReadBE32(sp + 28);
        out.pixelOutputs.color0 = (psOutputs & 0x01) != 0;
        out.pixelOutputs.color1 = (psOutputs & 0x02) != 0;
        out.pixelOutputs.color2 = (psOutputs & 0x04) != 0;
        out.pixelOutputs.color3 = (psOutputs & 0x08) != 0;
        out.pixelOutputs.depth  = (psOutputs & 0x10) != 0;

        const uint32_t interpCount = out.interpolatorCount();
        if (interpCount <= 32 && size_t(so) + 32 + size_t(interpCount) * 4 <= out.virtualSize) {
            for (uint32_t i = 0; i < interpCount; ++i) {
                uint32_t word = ReadBE32(sp + 32 + i * 4);
                VertexInput in;
                in.usageIndex = (word >> 0) & 0xF;
                in.usage      = (word >> 4) & 0xF;
                in.reg        = (word >> 8) & 0xF;
                out.interpolators.push_back(in);
            }
        }
    }

    if (out.isVertex) {
        if (out.vertexElements.empty())
            DeriveVertexElementsFromInstructionStream(out);

        DeriveVertexInterpolatorExports(out);
    } else {
        if (out.interpolators.empty())
            DerivePixelInterpolatorsFromInstructionStream(out);
    }

    return true;
}

constexpr uint32_t kVsExportPosition = 62;
constexpr uint32_t kVsExportInterpolantFirst = 0;
constexpr uint32_t kVsExportInterpolantLast = 15;

constexpr uint32_t kUsagePosition = 0;
constexpr uint32_t kUsageTexCoord = 5;

constexpr uint32_t kGuestRegisterCount = 32;

constexpr size_t kMaxDerivedInputs = 32;

constexpr uint32_t kMaxInterpolators = 16;

static bool FeedsExport(const DecodedInstruction& d, uint32_t srcReg,
                        bool select, uint32_t& exportReg) {
    if (!select) return false;
    if (d.kind != InstructionKind::Alu || !d.exportData) return false;
    exportReg = d.vectorDest;
    return true;
}

static bool ExportRegisterToSemantic(uint32_t exportReg, uint32_t& usage,
                                     uint32_t& usageIndex) {
    if (exportReg == kVsExportPosition) {
        usage = kUsagePosition;
        usageIndex = 0;
        return true;
    }
    if (exportReg >= kVsExportInterpolantFirst &&
        exportReg <= kVsExportInterpolantLast) {
        usage = kUsageTexCoord;
        usageIndex = exportReg;
        return true;
    }
    return false;
}

static void SortedInstructionOrder(const ShaderProgram& prog,
                                   std::vector<const IrInstruction*>& out) {
    out.clear();
    out.reserve(prog.instructions.size());
    for (const auto& ir : prog.instructions) out.push_back(&ir);
    std::stable_sort(out.begin(), out.end(),
                     [](const IrInstruction* a, const IrInstruction* b) {
                         return a->address < b->address;
                     });
}

static void DeriveVertexElementsFromInstructionStream(ShaderProgram& out) {
    std::vector<const IrInstruction*> order;
    SortedInstructionOrder(out, order);

    std::unordered_set<uint32_t> fetched;
    for (const IrInstruction* ir : order) {
        if (!ir->isFetch || ir->decoded.kind != InstructionKind::VertexFetch)
            continue;
        if (ir->decoded.dstRegister < kGuestRegisterCount)
            fetched.insert(ir->decoded.dstRegister);
    }
    std::unordered_map<uint32_t, uint32_t> consumedBy;
    for (const IrInstruction* ir : order) {
        if (ir->isFetch) continue;
        const DecodedInstruction& d = ir->decoded;
        uint32_t exportReg = 0;
        const uint32_t srcs[3] = {d.src1Register, d.src2Register, d.src3Register};
        const bool sels[3] = {d.src1Select, d.src2Select, d.src3Select};
        for (int k = 0; k < 3; ++k) {
            if (!FeedsExport(d, srcs[k], sels[k], exportReg)) continue;
            if (fetched.count(srcs[k]) == 0) continue;
            if (consumedBy.count(srcs[k]) != 0) continue;
            consumedBy.emplace(srcs[k], exportReg);
        }
    }

    for (const IrInstruction* ir : order) {
        if (!ir->isFetch || ir->decoded.kind != InstructionKind::VertexFetch)
            continue;
        const uint32_t dstReg = ir->decoded.dstRegister;
        if (out.vertexElements.size() >= kMaxDerivedInputs) break;
        if (dstReg >= kGuestRegisterCount) continue;
        auto it = consumedBy.find(dstReg);
        if (it == consumedBy.end()) continue;
        uint32_t usage = 0, usageIndex = 0;
        if (!ExportRegisterToSemantic(it->second, usage, usageIndex)) continue;
        VertexInput vi;

        vi.address    = uint32_t(ir->address);
        vi.usage      = uint16_t(usage);
        vi.usageIndex = uint16_t(usageIndex);
        vi.reg        = uint16_t(dstReg);
        out.vertexElements.push_back(vi);
    }
    out.vertexElementsDerived = !out.vertexElements.empty();
}

static bool FetchWritesRegister(const DecodedInstruction& d) {
    const uint32_t fo = static_cast<uint32_t>(d.fetchOpcode);

    if (fo == 24u || fo == 25u || fo == 26u) return false;
    for (int i = 0; i < 4; ++i)
        if (((d.dstSwizzle >> (i * 3)) & 0x7) <= 5) return true;
    return false;
}

template <typename OnGprFn, typename OnRelFn>
static void VisitAluReadRegisters(const DecodedInstruction& d,
                                  OnGprFn&& onGpr,
                                  OnRelFn&& onRel) {
    static constexpr uint32_t kVectorOpCount[32] = {
        2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 3, 3, 3, 3, 2,
        2, 3, 2, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 0, 0,
    };
    const uint32_t vopIdx = static_cast<uint32_t>(d.vectorOpcode);
    const uint32_t vecCount = kVectorOpCount[vopIdx < 32u ? vopIdx : 0u];
    const uint32_t srcReg[3] = {d.src1Register, d.src2Register, d.src3Register};
    const bool srcSel[3] = {d.src1Select, d.src2Select, d.src3Select};

    auto visitSrc = [&](uint32_t idx) {
        if (!srcSel[idx]) return;
        if ((srcReg[idx] & 0x40u) != 0u) {
            onRel();
            return;
        }
        onGpr(srcReg[idx] & 0x3Fu);
    };

    for (uint32_t i = 0; i < vecCount && i < 2u; ++i) {
        visitSrc(i);
    }
    const uint32_t sop = static_cast<uint32_t>(d.scalarOpcode);
    if (sop >= 42u && sop <= 47u) {

        const uint32_t scReg = (sop & 1u) | (uint32_t(d.src3Select) << 1) |
                               (d.src3Swizzle & 0x3Cu);
        onGpr(scReg);
        if (vecCount >= 3u) visitSrc(2u);
    } else {
        const bool scalarUsesSrc3 =
            d.scalarOpcode != AluScalarOpcode::RetainPrev &&
            d.scalarOpcode != AluScalarOpcode::SetpClr;
        if (vecCount >= 3u || scalarUsesSrc3) {
            visitSrc(2u);
        }
    }
}

static void DerivePixelInterpolatorsFromInstructionStream(ShaderProgram& out) {
    std::vector<const IrInstruction*> order;
    SortedInstructionOrder(out, order);

    std::unordered_set<uint32_t> written;
    uint32_t bound = 0;
    bool boundUnknown = false;
    for (const IrInstruction* ir : order) {
        const DecodedInstruction& d = ir->decoded;
        if (d.kind == InstructionKind::Alu) {

            VisitAluReadRegisters(
                d,
                [&](uint32_t r) {
                    if (r < kGuestRegisterCount) bound = std::max(bound, r + 1u);
                },
                [&]() { boundUnknown = true; });

            if (d.exportData) continue;
            if (d.vectorWriteMask != 0) {
                if (d.vectorDestRelative) boundUnknown = true;
                else if (d.vectorDest < kGuestRegisterCount) {
                    written.insert(d.vectorDest);
                    bound = std::max(bound, d.vectorDest + 1u);
                }
            }
            if (d.scalarWriteMask != 0) {
                if (d.scalarDestRelative) boundUnknown = true;
                else if (d.scalarDest < kGuestRegisterCount) {
                    written.insert(d.scalarDest);
                    bound = std::max(bound, d.scalarDest + 1u);
                }
            }
            continue;
        }

        if (d.kind == InstructionKind::VertexFetch) continue;

        if (d.srcRelative) {
            boundUnknown = true;
        } else if (d.srcRegister < kGuestRegisterCount) {
            bound = std::max(bound, d.srcRegister + 1u);
        }
        if (!FetchWritesRegister(d)) continue;
        if (d.dstRelative) boundUnknown = true;
        else if (d.dstRegister < kGuestRegisterCount) {

            if (d.srcRelative || d.srcRegister != d.dstRegister) {
                written.insert(d.dstRegister);
            }
            bound = std::max(bound, d.dstRegister + 1u);
        }
    }

    const uint32_t dynamicCount =
        boundUnknown ? std::max(out.psNumReg + 1u, bound) : 0u;
    out.usesRegisterDynamicAddressing = boundUnknown;
    out.registerStaticBound = bound;
    out.dynamicAddressableRegCount = dynamicCount;
    const uint32_t interpolatorCount =
        std::min(kMaxInterpolators, std::max(bound, dynamicCount));

    const uint32_t limit = std::min(interpolatorCount, kVsExportInterpolantLast + 1u);

    for (const IrInstruction* ir : order) {
        const DecodedInstruction& d = ir->decoded;

        if (ir->isFetch && d.kind == InstructionKind::TextureFetch) {
            if (d.srcRelative) continue;
            const uint32_t r = d.srcRegister & 0x3F;
            if (r >= limit) continue;

            if (out.interpolators.size() >= kMaxDerivedInputs) break;
            bool dup = false;
            for (const auto& in : out.interpolators)
                if (in.reg == r) { dup = true; break; }
            if (dup) continue;
            VertexInput vi;
            vi.address    = 0;
            vi.usage      = uint16_t(kUsageTexCoord);
            vi.usageIndex = uint16_t(r);
            vi.reg        = uint16_t(r);
            out.interpolators.push_back(vi);
            continue;
        }
        if (ir->isFetch) continue;
        if (d.kind != InstructionKind::Alu) continue;
        VisitAluReadRegisters(
            d,
            [&](uint32_t r) {
                if (r >= limit) return;
                if (out.interpolators.size() >= kMaxDerivedInputs) return;
                for (const auto& in : out.interpolators)
                    if (in.reg == r) return;
                VertexInput vi;
                vi.address    = 0;
                vi.usage      = uint16_t(kUsageTexCoord);
                vi.usageIndex = uint16_t(r);
                vi.reg        = uint16_t(r);
                out.interpolators.push_back(vi);
            },
            []() {});
    }
    out.interpolatorsDerived = !out.interpolators.empty();
}

static void DeriveVertexInterpolatorExports(ShaderProgram& out) {
    std::vector<const IrInstruction*> order;
    SortedInstructionOrder(out, order);
    uint32_t mask = 0;
    for (const IrInstruction* ir : order) {

        if (ir->isFetch) continue;
        const DecodedInstruction& d = ir->decoded;
        if (d.kind != InstructionKind::Alu) continue;
        if (!d.exportData) continue;
        if (d.vectorDest < kVsExportInterpolantFirst ||
            d.vectorDest > kVsExportInterpolantLast)
            continue;

        const uint32_t vwm = d.vectorWriteMask & 0xFu;
        const uint32_t swm = d.scalarWriteMask & 0xFu;
        const uint32_t c0 = d.scalarDestRelative ? (0xFu & ~(vwm | swm)) : 0u;
        const uint32_t vectorUsed = (vwm | c0) & 0xFu;
        const uint32_t scalarUsed = (swm & ~vwm) & 0xFu;
        if (vectorUsed == 0 && scalarUsed == 0) continue;
        mask |= (1u << d.vectorDest);
    }
    out.writesInterpolators = mask;
}

InterpolatorIntersection ApplyInterpolatorIntersection(ShaderProgram& ps,
                                                      const ShaderProgram* vs) {
    InterpolatorIntersection r;
    r.candidatesBefore = ps.interpolators.size();
    r.psNumReg = ps.psNumReg;
    r.staticBound = ps.registerStaticBound;
    r.dynamicRegCount = ps.dynamicAddressableRegCount;

    r.interpolatorCount = std::min(kMaxInterpolators,
                                   std::max(r.staticBound, r.dynamicRegCount));
    r.psInputMask = (r.interpolatorCount >= kMaxInterpolators)
                        ? 0xFFFFFFFFu
                        : ((1u << r.interpolatorCount) - 1u);
    if (vs != nullptr) {
        r.vsKnown = true;
        r.vsWritesInterpolators = vs->writesInterpolators;
    }

    r.intersected = r.vsWritesInterpolators & r.psInputMask;

    if (r.intersected != 0u) {
        std::vector<VertexInput> keep;
        keep.reserve(ps.interpolators.size());
        for (const VertexInput& in : ps.interpolators) {
            if (in.reg < 32u && (r.intersected & (1u << in.reg)) != 0u)
                keep.push_back(in);
        }
        ps.interpolators.swap(keep);
    } else {
        ps.interpolators.clear();
    }
    r.kept = ps.interpolators.size();
    return r;
}

static constexpr uint64_t kFNV1aOffset = 14695981039346656037ULL;
static constexpr uint64_t kFNV1aPrime  = 1099511628211ULL;
static void Hash(uint64_t& h, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= uint64_t(p[i]);
        h *= kFNV1aPrime;
    }
}
template<typename T> static void HashVal(uint64_t& h, const T& v) {
    Hash(h, &v, sizeof(v));
}
template<typename T> static void HashBE32(uint64_t& h, T v) {
    uint32_t be = uint32_t(v);

    uint8_t b[4] = {uint8_t(be>>24), uint8_t(be>>16), uint8_t(be>>8), uint8_t(be)};
    Hash(h, b, 4);
}

uint64_t ComputeShaderProgramHash(const ShaderProgram& prog) {
    uint64_t h = kFNV1aOffset;

    HashVal(h, prog.isVertex);

    HashVal(h, prog.psNumReg);
    HashBE32(h, prog.flags);
    HashBE32(h, prog.virtualSize);
    HashBE32(h, prog.physicalSize);
    HashBE32(h, prog.physicalOffset);
    HashBE32(h, prog.shaderSize);
    HashBE32(h, prog.fieldC);
    HashBE32(h, prog.field10);
    HashBE32(h, prog.interpolatorInfo);

    const uint32_t veCount = uint32_t(prog.vertexElements.size());

    for (uint32_t d : prog.float4DefaultValues) HashVal(h, d);
    HashVal(h, prog.vertexElementsDerived);
    HashVal(h, prog.interpolatorsDerived);
    HashVal(h, veCount);
    for (const auto& ve : prog.vertexElements) {
        HashVal(h, ve.usage);
        HashVal(h, ve.usageIndex);
        HashVal(h, ve.address);
        HashVal(h, ve.reg);
    }
    const uint32_t interpCount = uint32_t(prog.interpolators.size());
    HashVal(h, interpCount);
    for (const auto& in : prog.interpolators) {
        HashVal(h, in.usage);
        HashVal(h, in.usageIndex);
        HashVal(h, in.address);
        HashVal(h, in.reg);
    }
    HashVal(h, prog.pixelOutputs.color0);
    HashVal(h, prog.pixelOutputs.color1);
    HashVal(h, prog.pixelOutputs.color2);
    HashVal(h, prog.pixelOutputs.color3);
    HashVal(h, prog.pixelOutputs.depth);
    const uint32_t constCount = uint32_t(prog.constants.size());
    HashVal(h, constCount);
    for (const auto& c : prog.constants) {
        HashVal(h, static_cast<uint32_t>(c.info.registerSet));
        HashVal(h, c.info.registerIndex);
        HashVal(h, c.info.registerCount);
        HashBE32(h, static_cast<uint32_t>(c.name.size()));
        for (char ch : c.name) HashVal(h, static_cast<uint8_t>(ch));
    }

    uint32_t icount = uint32_t(prog.instructions.size());
    HashVal(h, icount);
    for (const auto& ir : prog.instructions) {
        HashBE32(h, ir.address);
        HashVal(h, ir.isFetch);
        HashVal(h, ir.decoded.kind);
        HashBE32(h, ir.decoded.fetchOpcode);
        HashBE32(h, ir.decoded.dstRegister);
        HashBE32(h, ir.decoded.srcRegister);
        HashBE32(h, ir.decoded.constIndex);
        HashVal(h, ir.decoded.unknown);

        const DecodedInstruction& d = ir.decoded;
        HashVal(h, d.vectorOpcode);
        HashVal(h, d.scalarOpcode);
        HashBE32(h, d.vectorDest);
        HashBE32(h, d.scalarDest);
        HashVal(h, d.vectorDestRelative);
        HashVal(h, d.scalarDestRelative);
        HashBE32(h, d.vectorWriteMask);
        HashBE32(h, d.scalarWriteMask);
        HashVal(h, d.vectorSaturate);
        HashVal(h, d.scalarSaturate);
        HashVal(h, d.exportData);
        HashBE32(h, d.src1Register);
        HashBE32(h, d.src2Register);
        HashBE32(h, d.src3Register);
        HashBE32(h, d.src1Swizzle);
        HashBE32(h, d.src2Swizzle);
        HashBE32(h, d.src3Swizzle);
        HashVal(h, d.src1Select);
        HashVal(h, d.src2Select);
        HashVal(h, d.src3Select);
        HashVal(h, d.src1Negate);
        HashVal(h, d.src2Negate);
        HashVal(h, d.src3Negate);
        HashVal(h, d.absConstants);
        HashVal(h, d.const0Relative);
        HashVal(h, d.const1Relative);
        HashVal(h, d.constAddressRegisterRelative);
        HashVal(h, d.isPredicated);
        HashVal(h, d.predicateCondition);

        HashBE32(h, d.dstSwizzle);
        HashBE32(h, d.srcSwizzle);
        HashBE32(h, d.dimension);
        HashVal(h, d.texCoordDenorm);
        HashVal(h, d.texOffsetX);
        HashVal(h, d.texOffsetY);
        HashVal(h, d.texOffsetZ);
        HashVal(h, d.lodBias);
        HashBE32(h, d.magFilter);
        HashBE32(h, d.minFilter);
        HashBE32(h, d.mipFilter);
        HashBE32(h, d.anisoFilter);
        HashVal(h, d.useCompLod);
        HashVal(h, d.useRegLod);
        HashVal(h, d.useRegGradients);
        HashBE32(h, d.vertexFormat);
        HashBE32(h, d.stride);
        HashBE32(h, static_cast<uint32_t>(d.offset));
        HashVal(h, d.isSigned);
        HashVal(h, d.isNormalized);
        HashVal(h, d.expAdjust);
        HashVal(h, d.isIndexRounded);
        HashVal(h, d.isMiniFetch);
        HashBE32(h, d.constIndexSelect);
        HashVal(h, d.dstRelative);
        HashVal(h, d.srcRelative);
    }

    return h;
}

}
