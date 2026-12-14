#include "capture_hooks.h"
#include "renderer_mode.h"
#include "logging.h"
#include "kernel/memory.h"
#include "gpu_cp.h"
#include "boot_host.h"

#include <chrono>
#include <algorithm>
#include <atomic>
#include <vector>
#include <fstream>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace mcla::native {

namespace {
static DrawPacketAccumulator g_accumulator;

uint64_t Fnv1a64(const void* data, size_t size, uint64_t hash = 14695981039346656037ULL) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

uint32_t AssembleBE32(const uint8_t* bytes) {
    return (static_cast<uint32_t>(bytes[0]) << 24) |
           (static_cast<uint32_t>(bytes[1]) << 16) |
           (static_cast<uint32_t>(bytes[2]) << 8) |
           static_cast<uint32_t>(bytes[3]);
}

constexpr uint32_t kFetchSlotDwords = 6;
constexpr uint32_t kFetchSlotCount = 32;
constexpr uint32_t kMaxTextureDescriptors = 16;
constexpr uint32_t kFetchWindowBase = 0x4800u;
constexpr uint32_t kFetchWindowDwords = kFetchSlotCount * kFetchSlotDwords;

constexpr uint32_t kFetchConstantTypeTexture = 2u;
constexpr uint32_t kFetchConstantTypeVertex = 3u;

uint64_t g_textureDescAttempts = 0;
uint64_t g_textureDescSuccesses = 0;
uint64_t g_textureDescNoWindow = 0;
uint64_t g_textureDescOverBind = 0;

uint64_t g_texWindowReads = 0;
uint64_t g_texWindowEmpty = 0;
uint64_t g_texWindowNotex = 0;
uint64_t g_texWindowRefused = 0;
uint64_t g_texPresentDwords = 0;
uint64_t g_texSlotsTotal = 0;
uint64_t g_texVertexSlotsTotal = 0;
uint64_t g_texMaxPresentDwords = 0;
uint64_t g_texFrames = 0;
uint64_t g_texFramesNoAttempt = 0;

constexpr uint64_t kTexDescLogFirst = 8;
constexpr uint64_t kTexDescLogEvery = 200;
inline bool ShouldLogTexDesc(uint64_t n) {
    return mcla::log::DebugProbes() &&
           (n <= kTexDescLogFirst || (n % kTexDescLogEvery) == 0);
}

struct FetchWindowIndexTable {
    uint32_t idx[kFetchWindowDwords];
    constexpr FetchWindowIndexTable() : idx{} {
        for (uint32_t i = 0; i < kFetchWindowDwords; ++i) idx[i] = kFetchWindowBase + i;
    }
};
constexpr FetchWindowIndexTable kFetchWindowIndices{};

alignas(64) uint32_t g_fetchWindowValues[kFetchWindowDwords];
alignas(64) uint32_t g_fetchWindowPresent[kFetchWindowDwords];

using mcla::gpu::CpReadGuestRegisters;
uint32_t ReadGuestFetchWindow(uint32_t* texSlots, uint32_t* vertexSlots, bool* ok) {
    *texSlots = 0;
    *vertexSlots = 0;

    *ok = CpReadGuestRegisters(kFetchWindowIndices.idx, kFetchWindowDwords,
                               g_fetchWindowValues, g_fetchWindowPresent);
    if (!*ok) return 0;

    uint32_t presentCount = 0;
    for (uint32_t slot = 0; slot < kFetchSlotCount; ++slot) {
        const uint32_t d0 = g_fetchWindowValues[slot * kFetchSlotDwords];

        if (!g_fetchWindowPresent[slot * kFetchSlotDwords]) continue;
        switch (d0 & 3u) {
            case kFetchConstantTypeTexture: ++*texSlots; break;
            case kFetchConstantTypeVertex:  ++*vertexSlots; break;
            default: break;
        }
    }
    for (uint32_t i = 0; i < kFetchWindowDwords; ++i) {
        if (g_fetchWindowPresent[i]) ++presentCount;
    }
    return presentCount;
}

void LogTexDescCensus(uint64_t n) {
    MCLA_LOG_WARN(
        "TEXDESC-CENSUS #{} attempts={} windowReads={} empty={} notex={} refused={} "
        "noWindow={} overBind={} | occupancy: presentDwords={}/{} (max {}) "
        "texSlotsTotal={} vertexSlotsTotal={}",
        n, g_textureDescAttempts, g_texWindowReads, g_texWindowEmpty,
        g_texWindowNotex, g_texWindowRefused, g_textureDescNoWindow,
        g_textureDescOverBind, g_texPresentDwords, kFetchWindowDwords,
        g_texMaxPresentDwords, g_texSlotsTotal, g_texVertexSlotsTotal);
}

uint32_t CaptureTextureDescriptors(const uint32_t* fetchWindow,
                                   const uint32_t* fetchPresent, DrawPacket& packet) {

    packet.textureCount = 0;
    for (uint32_t i = 0; i < kMaxTextureDescriptors; ++i) packet.textureDescriptors[i] = 0;

    ++g_textureDescAttempts;

    if (fetchWindow == nullptr) {
        const uint64_t n = ++g_textureDescNoWindow;
        if (ShouldLogTexDesc(n)) {

            MCLA_LOG_ERROR("TEXDESC refused #{}: the Xenos register file could not be READ "
                           "(CpReadGuestRegisters, src/gpu_cp.h:107, returned false), so the "
                           "fetch-constant window 0x4800..0x48BF ({} dwords = 32 slots x 6, "
                           "xenos.h:1285 + register_file.h:73-74) is UNKNOWN -- not empty. "
                           "DrawPacket::textureDescriptors[] stays EMPTY and textureCount == 0. "
                           "attempts={} windowReads={} empty={} refused={}: this is a read "
                           "failure, which attempts>windowReads is the signature of.",
                           n, kFetchWindowDwords, g_textureDescAttempts, g_texWindowReads,
                           g_texWindowEmpty, g_texWindowRefused);
        }
        return 0;
    }

    uint32_t found = 0;
    for (uint32_t slot = 0; slot < kFetchSlotCount; ++slot) {
        const uint32_t* d = fetchWindow + slot * kFetchSlotDwords;

        if ((d[0] & 3u) != kFetchConstantTypeTexture) continue;

        if (fetchPresent != nullptr && !fetchPresent[slot * kFetchSlotDwords]) continue;

        if (found >= kMaxTextureDescriptors) {

            const uint64_t n = ++g_textureDescOverBind;
            if (ShouldLogTexDesc(n)) {
                MCLA_LOG_ERROR("TEXDESC refused #{}: guest bound more than {} textures; slot {} "
                               "(t{}) and beyond are NOT captured and the first {} are kept. "
                               "textureCount is left at {} -- the draw binds only those {}.",
                               n, kMaxTextureDescriptors, slot, slot, kMaxTextureDescriptors,
                               kMaxTextureDescriptors, kMaxTextureDescriptors);
            }
            break;
        }

        for (uint32_t w = 0; w < kFetchSlotDwords; ++w) {
            const uint32_t dw = d[w];
            packet.textureDescriptorBytes[found][w * 4 + 0] =
                static_cast<uint8_t>((dw >> 24) & 0xFFu);
            packet.textureDescriptorBytes[found][w * 4 + 1] =
                static_cast<uint8_t>((dw >> 16) & 0xFFu);
            packet.textureDescriptorBytes[found][w * 4 + 2] =
                static_cast<uint8_t>((dw >> 8) & 0xFFu);
            packet.textureDescriptorBytes[found][w * 4 + 3] =
                static_cast<uint8_t>(dw & 0xFFu);
        }

        const uint32_t phys = d[1] & 0xFFFFF000u;
        uint32_t poolVa = 0;
        {
            uint32_t out = 0;
            const mcla::boot::PhysViewResult r =
                (phys < 0x20000000u)
                    ? mcla::boot::TranslatePhysViewToPoolVa(phys | 0xC0000000u, &out)
                    : mcla::boot::TranslatePhysViewToPoolVa(phys, &out);
            if (r == mcla::boot::PhysViewResult::kMapped) poolVa = out;
        }
        packet.texturePoolVa[found] = poolVa;
        ++found;
    }

    if (found != 0) {
        const uint64_t n = ++g_textureDescSuccesses;
        if (ShouldLogTexDesc(n)) {
            MCLA_LOG_WARN("TEXDESC captured #{}: window yielded {} kTexture slot(s) "
                          "(t0..t{}, 6 dwords each per xenos.h:1285), textureCount={} "
                          "poolVa(t0)={:08X} -- pool VA via TranslatePhysViewToPoolVa "
                          "(F-640, boot_host.cpp:312-328), 0 = refused (see "
                          "TEXTURE-BIND poolVa= / CP: POOL-XLATE-REFUSED). "
                          "empty={} notex={} presentDwords={}/{}.",
                          n, found, found - 1, found, packet.texturePoolVa[0],
                          g_texWindowEmpty, g_texWindowNotex,
                          g_texPresentDwords, kFetchWindowDwords);
        }
    }

    packet.textureCount = found;
    return packet.textureCount;
}

void BindGuestTextureDescriptors(DrawPacket& packet) {
    const uint32_t attemptNo = g_textureDescAttempts + 1u;

    uint32_t texSlots = 0;
    uint32_t vertexSlots = 0;
    bool readOk = false;
    const uint32_t presentCount = ReadGuestFetchWindow(&texSlots, &vertexSlots, &readOk);

    ++g_texWindowReads;
    g_texPresentDwords += presentCount;
    g_texSlotsTotal += texSlots;
    g_texVertexSlotsTotal += vertexSlots;
    if (presentCount > g_texMaxPresentDwords) g_texMaxPresentDwords = presentCount;

    if (readOk) {
        if (presentCount == 0) {
            ++g_texWindowEmpty;
            if (ShouldLogTexDesc(g_texWindowEmpty)) {
                MCLA_LOG_ERROR(
                    "TEXDESC refused #{}: fetch-constant window 0x4800..0x48BF is EMPTY -- 0 of "
                    "its {} dwords has EVER been written (CpReadGuestRegisters presence, "
                    "src/gpu_cp.h:107). textureCount 0, nothing bound. The window is not "
                    "unreadable and not mis-decoded: the guest has not populated it at this "
                    "point of its own pipeline. attempts={} windowReads={} empty={} notex={} "
                    "refused={}.",
                    g_texWindowEmpty, kFetchWindowDwords, g_textureDescAttempts,
                    g_texWindowReads, g_texWindowEmpty, g_texWindowNotex, g_texWindowRefused);
            }
        } else if (texSlots == 0) {
            ++g_texWindowNotex;
            if (ShouldLogTexDesc(g_texWindowNotex)) {
                MCLA_LOG_ERROR(
                    "TEXDESC refused #{}: window 0x4800..0x48BF is OCCUPIED "
                    "(presentDwords={}/{}) but 0 slots decode to FetchConstantType::kTexture -- "
                    "{} slot(s) decode to kVertex instead, so this window is carrying "
                    "vertex/loop fetch constants, not texture descriptors (xenos.h:1102-1107; "
                    "one 6-dword slot serves both forms). textureCount 0. attempts={} "
                    "windowReads={} empty={} notex={} refused={}.",
                    g_texWindowNotex, presentCount, kFetchWindowDwords, vertexSlots,
                    g_textureDescAttempts, g_texWindowReads, g_texWindowEmpty,
                    g_texWindowNotex, g_texWindowRefused);
            }
        }
    }

    const uint32_t* window = readOk ? g_fetchWindowValues : nullptr;
    const uint32_t* present = readOk ? g_fetchWindowPresent : nullptr;
    CaptureTextureDescriptors(window, present, packet);

    if (ShouldLogTexDesc(attemptNo)) LogTexDescCensus(attemptNo);
}

}

DrawPacketAccumulator* GetDrawAccumulator() {
    return &g_accumulator;
}

DrawPacketAccumulator::DrawPacketAccumulator() = default;
DrawPacketAccumulator::~DrawPacketAccumulator() = default;

void DrawPacketAccumulator::Initialize(uint8_t* base, uint32_t size) {
    m_memoryView.SetMemoryBase(base, size);
}

void DrawPacketAccumulator::SetCaptureEnabled(bool enabled, const std::filesystem::path& tracePath) {
    m_captureEnabled = enabled;
    if (m_captureEnabled && !tracePath.empty()) {
        m_writer.Open(tracePath);
        m_shaderDumpDir = tracePath.parent_path() / "shaders";
        m_memDumpDir = tracePath.parent_path() / "guestmem";
        m_dumpedRanges.clear();
    } else {
        m_writer.Close();
        m_shaderDumpDir.clear();
        m_memDumpDir.clear();
    }
}

void DrawPacketAccumulator::OnStateSetup(::MclaGpuContext* gpuCtx, uint32_t srcStateAddr) {
    if (!gpuCtx) return;

    if (!srcStateAddr || !m_memoryView.IsValidRange(srcStateAddr, 128)) {
        m_lastCaptureFailed = true;
        return;
    }

    bool ok = true;
    ok &= m_memoryView.ReadU32BE(srcStateAddr + 108, &m_currentPacket.colorTargets[0]);
    ok &= m_memoryView.ReadU32BE(srcStateAddr + 112, &m_currentPacket.colorTargets[1]);
    ok &= m_memoryView.ReadU32BE(srcStateAddr + 116, &m_currentPacket.colorTargets[2]);
    ok &= m_memoryView.ReadU32BE(srcStateAddr + 120, &m_currentPacket.colorTargets[3]);
    ok &= m_memoryView.ReadU32BE(srcStateAddr + 124, &m_currentPacket.depthTarget);
    if (!ok) m_lastCaptureFailed = true;
}

void DrawPacketAccumulator::OnDrawBuild(::MclaGpuContext* gpuCtx, ::PPCContext& ctx) {
    if (!gpuCtx) return;

    uint32_t drawFlags = ctx.r4.u32;
    uint32_t primType = drawFlags & 7;

    m_currentPacket.primType = primType;
    m_currentPacket.drawFlags = drawFlags;
    m_currentPacket.startIndex = 0;
    m_currentPacket.indexCount = gpuCtx->drawVertexCount;
    m_currentPacket.baseVertex = 0;

    const uint32_t indexField = (drawFlags >> 4) & 0x7;
    switch (indexField) {
        case 0x1: m_currentPacket.indexType = 0; break;
        case 0x5: m_currentPacket.indexType = 1; break;
        case 0x7: m_currentPacket.indexType = 2; break;
        default:
            m_currentPacket.indexType = 0;
            m_lastCaptureFailed = true;
            break;
    }

    m_currentPacket.paClipCntl = gpuCtx->paClipCntl;
    m_currentPacket.paSuScModeCntl = gpuCtx->paSuScModeCntl;
    m_currentPacket.paClVteCntl = gpuCtx->paClVteCntl;

    BindGuestTextureDescriptors(m_currentPacket);

    m_currentPacket.sqVsProgram = gpuCtx->sqVsProgram;
    m_currentPacket.sqVsConst = gpuCtx->sqVsConst;
    m_currentPacket.sqPsProgram = gpuCtx->sqPsProgram;
    m_currentPacket.sqPsConst = gpuCtx->sqPsConst;

    m_currentPacket.viewportTL = gpuCtx->rbSurfaceInfoP2;
    m_currentPacket.viewportBR = gpuCtx->rbSurfaceInfoP3;
    m_currentPacket.scissorTL = gpuCtx->rbSurfaceInfoP4;
    m_currentPacket.scissorBR = gpuCtx->rbSurfaceInfoP5;

    uint32_t vbPtr = ctx.r7.u32;
    m_currentPacket.vertexStreamCount = 0;
    if (vbPtr) {
        if (m_memoryView.IsValidRange(vbPtr, 16)) {
            uint32_t streamAddr = 0;
            uint32_t stride = 0;
            if (m_memoryView.ReadU32BE(vbPtr, &streamAddr) &&
                m_memoryView.ReadU32BE(vbPtr + 4, &stride)) {
                m_currentPacket.vertexStreams[0].guestAddress = streamAddr;
                m_currentPacket.vertexStreams[0].stride = stride;
                m_currentPacket.vertexStreams[0].offset = 0;
                m_currentPacket.vertexStreams[0].format = 0;
                m_currentPacket.vertexStreamCount = 1;
            } else {
                m_lastCaptureFailed = true;
            }
        } else {
            m_lastCaptureFailed = true;
        }
    }

    constexpr uint32_t kDrawableOffset = 10896;
    uint32_t drawablePtr = 0;
    uint32_t gpuCtxGuestAddr = mcla::kernel::g_memory.MapVirtual(gpuCtx);
    if (m_memoryView.IsValidRange(gpuCtxGuestAddr + kDrawableOffset, 4)) {
        m_memoryView.ReadU32BE(gpuCtxGuestAddr + kDrawableOffset, &drawablePtr);
    }

    constexpr uint32_t kDrawableShaderGroupOff[] = { 0x28, 0x30, 0x38, 0x20 };
    constexpr uint32_t kShaderGroupVDeclOff[]  = { 0x10, 0x18, 0x20, 0x08 };
    constexpr uint32_t kVDeclFvfOff[]          = { 0x10, 0x20, 0x30, 0x08, 0x40 };

    uint32_t fvfMask = 0;
    uint8_t fvfSize = 0, flags = 0, dynamicOrder = 0, channelCount = 0;
    uint64_t types = 0;
    bool gotFvf = false;

    for (uint32_t dsg : kDrawableShaderGroupOff) {
        if (!drawablePtr) break;
        uint32_t shaderGroupPtr = 0;
        if (!m_memoryView.IsValidRange(drawablePtr + dsg, 4)) continue;
        if (!m_memoryView.ReadU32BE(drawablePtr + dsg, &shaderGroupPtr) || !shaderGroupPtr) continue;

        for (uint32_t sgv : kShaderGroupVDeclOff) {
            if (!shaderGroupPtr) break;
            uint32_t vdeclPtr = 0;
            if (!m_memoryView.IsValidRange(shaderGroupPtr + sgv, 4)) continue;
            if (!m_memoryView.ReadU32BE(shaderGroupPtr + sgv, &vdeclPtr) || !vdeclPtr) continue;

            for (uint32_t vfo : kVDeclFvfOff) {
                if (!vdeclPtr) break;
                if (!m_memoryView.IsValidRange(vdeclPtr + vfo, 16)) continue;
                uint32_t mask = 0;
                uint8_t size = 0, fl = 0, dyn = 0, chcnt = 0;
                uint64_t ty = 0;
                if (m_memoryView.ReadU32BE(vdeclPtr + vfo + 0, &mask) &&
                    m_memoryView.ReadU8(vdeclPtr + vfo + 4, &size) &&
                    m_memoryView.ReadU8(vdeclPtr + vfo + 5, &fl) &&
                    m_memoryView.ReadU8(vdeclPtr + vfo + 6, &dyn) &&
                    m_memoryView.ReadU8(vdeclPtr + vfo + 7, &chcnt) &&
                    m_memoryView.ReadU64BE(vdeclPtr + vfo + 8, &ty)) {
                    if (mask != 0 && size != 0 && ty != 0) {
                        fvfMask = mask;
                        fvfSize = size;
                        flags = fl;
                        dynamicOrder = dyn;
                        channelCount = chcnt;
                        types = ty;
                        gotFvf = true;
                        break;
                    }
                }
            }
            if (gotFvf) break;
        }
        if (gotFvf) break;
    }

    if (gotFvf) {
        m_currentPacket.grcFvf.fvfMask = fvfMask;
        m_currentPacket.grcFvf.fvfSize = fvfSize;
        m_currentPacket.grcFvf.flags = flags;
        m_currentPacket.grcFvf.dynamicOrder = dynamicOrder;
        m_currentPacket.grcFvf.channelCount = channelCount;
        m_currentPacket.grcFvf.types = types;
        m_currentPacket.hasGrcFvf = 1;
    }
}

void DrawPacketAccumulator::OnSubmit(::MclaGpuContext* gpuCtx, uint32_t) {
    if (!gpuCtx) return;

    auto now = std::chrono::high_resolution_clock::now().time_since_epoch();
    uint64_t timestamp = std::chrono::duration_cast<std::chrono::microseconds>(now).count();

    DrawPacket packet = m_currentPacket;
    packet.frameIndex = m_frameIndex;
    packet.sequenceNum = m_sequenceNum++;
    packet.drawInFrame = m_drawInFrame++;
    packet.cpuTimestamp = timestamp;

    packet.stateHash = ComputeStateHash(packet);
    packet.isValid = ValidatePacket(packet) ? 1 : 0;

    if (m_lastCaptureFailed) {
        packet.isValid = 0;
        packet.validationFlags |= (1u << 18);
    }
    m_lastCaptureFailed = false;

    m_totalCapturedDraws++;
    if (packet.isValid) {
        m_validPackets++;
        m_lastPacket = packet;
        m_lastPacketValid = true;
    } else {
        m_invalidPackets++;
        m_lastPacketValid = false;
    }

    if (m_captureEnabled) {
        if (!m_shaderDumpDir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(m_shaderDumpDir, ec);
            if (packet.sqVsProgram) DumpShaderIfNew(packet.sqVsProgram, true, m_shaderDumpDir);
            if (packet.sqPsProgram) DumpShaderIfNew(packet.sqPsProgram, false, m_shaderDumpDir);
        }
        if (!m_memDumpDir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(m_memDumpDir, ec);
            DumpPacketGuestMemory(packet, m_memDumpDir);
        }
        if (m_writer.IsOpen()) {
            m_writer.WritePacket(packet);
        } else {
            m_droppedPackets++;
        }
    }
}

void DrawPacketAccumulator::OnFrameEnd() {

    const uint64_t n = ++g_texFrames;
    const bool noAttemptThisFrame = (m_drawInFrame == 0);
    if (noAttemptThisFrame) ++g_texFramesNoAttempt;
    if (ShouldLogTexDesc(n)) {
        MCLA_LOG_WARN(
            "TEXDESC-FRAME #{} frame={} drawsThisFrame={} attemptedThisFrame={} | cumulative: "
            "attempts={} windowReads={} empty={} notex={} refused={} noWindow={} overBind={} | "
            "occupancy: presentDwords={}/{} (max {}) texSlotsTotal={} vertexSlotsTotal={} | "
            "framesWithNoAttempt={}/{}",
            n, m_frameIndex, m_drawInFrame, noAttemptThisFrame ? 0u : 1u,
            g_textureDescAttempts, g_texWindowReads, g_texWindowEmpty, g_texWindowNotex,
            g_texWindowRefused, g_textureDescNoWindow, g_textureDescOverBind,
            g_texPresentDwords, kFetchWindowDwords, g_texMaxPresentDwords, g_texSlotsTotal,
            g_texVertexSlotsTotal, g_texFramesNoAttempt, g_texFrames);
    }
    m_frameIndex++;
    m_drawInFrame = 0;
    m_lastPacketValid = false;
    m_lastPacket = {};
}

void DrawPacketAccumulator::DumpShaderIfNew(uint32_t guestAddr, bool isVertex,
                                            const std::filesystem::path& dir) {
    auto& seen = isVertex ? m_dumpedVs : m_dumpedPs;
    if (guestAddr == 0 || seen.count(guestAddr) != 0) return;
    seen.insert(guestAddr);

    constexpr uint32_t kMaxBytes = 0x8000;
    constexpr uint32_t kChunk = 0x1000;

    char name[64];
    std::snprintf(name, sizeof(name), "%s_%08X.bin", isVertex ? "vs" : "ps", guestAddr);
    std::filesystem::path outPath = dir / name;

    std::ofstream out(outPath, std::ios::binary);
    if (!out.is_open()) return;

    std::vector<uint8_t> chunk(kChunk);
    uint32_t written = 0;
    while (written < kMaxBytes) {
        const uint32_t want = std::min(kChunk, kMaxBytes - written);
        if (!m_memoryView.IsValidRange(guestAddr + written, want)) break;
        if (!m_memoryView.ReadBytes(guestAddr + written, chunk.data(), want)) break;
        out.write(reinterpret_cast<const char*>(chunk.data()), want);
        written += want;
    }
    out.close();

    MCLA_LOG_INFO("ShaderDump: {} ({}) -> {} ({} bytes)", name,
                isVertex ? "VS" : "PS", outPath.string(), written);
}

void DrawPacketAccumulator::DumpPacketGuestMemory(const DrawPacket& packet,
                                                  const std::filesystem::path& dir) {
    auto dumpRange = [&](uint32_t guestAddr, uint32_t size, const char* tag) {
        if (!guestAddr || size == 0) return;
        GuestDumpKey key{ guestAddr, size };
        if (!m_dumpedRanges.insert(key).second) return;

        if (!m_memoryView.IsValidRange(guestAddr, size)) {
            MCLA_LOG_WARN("GuestMemDump: range invalid addr=0x{:08X} size={}", guestAddr, size);
            return;
        }

        char name[96];
        std::snprintf(name, sizeof(name), "%s_%08X_%06X.bin", tag, guestAddr, size);
        std::ofstream out(dir / name, std::ios::binary);
        if (!out.is_open()) return;

        std::vector<uint8_t> chunk(0x1000);
        uint32_t written = 0;
        while (written < size) {
            const uint32_t want = std::min<uint32_t>(0x1000, size - written);
            if (!m_memoryView.ReadBytes(guestAddr + written, chunk.data(), want)) break;
            out.write(reinterpret_cast<const char*>(chunk.data()), want);
            written += want;
        }
        out.close();
        MCLA_LOG_INFO("GuestMemDump: {} addr=0x{:08X} size={} -> {} ({} bytes)",
                    tag, guestAddr, size, (dir / name).string(), written);
    };

    for (uint32_t i = 0; i < packet.vertexStreamCount; ++i) {
        const auto& s = packet.vertexStreams[i];
        const uint32_t stride = s.stride ? s.stride : 32;
        const uint32_t maxBytes = stride * (packet.indexCount > 0 ? packet.indexCount : 1);
        const uint32_t dumpBytes = std::min(maxBytes, 0x10000u);
        dumpRange(s.guestAddress, dumpBytes, "vb");
    }
    if (packet.indexBufferAddress && packet.indexBufferSize) {
        dumpRange(packet.indexBufferAddress, packet.indexBufferSize, "ib");
    }
}

uint64_t DrawPacketAccumulator::ComputeStateHash(const DrawPacket& packet) const {
    uint64_t hash = 14695981039346656037ULL;
    hash = Fnv1a64(&packet.primType, sizeof(packet.primType), hash);
    hash = Fnv1a64(&packet.indexCount, sizeof(packet.indexCount), hash);
    hash = Fnv1a64(packet.colorTargets, sizeof(packet.colorTargets), hash);
    hash = Fnv1a64(&packet.depthTarget, sizeof(packet.depthTarget), hash);
    hash = Fnv1a64(&packet.sqVsProgram, sizeof(packet.sqVsProgram), hash);
    hash = Fnv1a64(&packet.sqPsProgram, sizeof(packet.sqPsProgram), hash);
    return hash;
}

bool DrawPacketAccumulator::ValidatePacket(DrawPacket& packet) const {
    uint32_t flags = 0;
    bool valid = true;

    if (packet.sqVsProgram && !m_memoryView.IsValidRange(packet.sqVsProgram, 4)) {
        flags |= (1 << 0);
        valid = false;
    }
    if (packet.sqPsProgram && !m_memoryView.IsValidRange(packet.sqPsProgram, 4)) {
        flags |= (1 << 1);
        valid = false;
    }

    for (uint32_t i = 0; i < packet.vertexStreamCount; ++i) {
        if (packet.vertexStreams[i].guestAddress &&
            !m_memoryView.IsValidRange(packet.vertexStreams[i].guestAddress, 4)) {
            flags |= (1 << (2 + i));
            valid = false;
        }
    }

    if (packet.vertexStreamCount == 0) {
        flags |= (1 << 19);
        valid = false;
    }
    if (packet.indexCount == 0) {
        flags |= (1 << 20);
        valid = false;
    }
    if ((flags & ((1u << 19) | (1u << 20))) != 0) {

        static std::atomic<uint32_t> s_nogeom{0};
        const uint32_t n = s_nogeom.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 200) == 0) {
            MCLA_LOG_WARN("CAPTURE-NO-GEOM #{} flags={:06X} streams={} "
                          "indexCount={} vbPtr-is-zero={} - submission names no "
                          "geometry, so it cannot be drawn (was counted valid)",
                          n, flags, packet.vertexStreamCount, packet.indexCount,
                          packet.vertexStreams[0].guestAddress == 0 ? 1 : 0);
        }
    }

    packet.validationFlags = flags;
    return valid;
}

}

#include "render_queue.h"
#include "kernel/memory.h"
#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include <cpu/ppc_context.h>

PPC_FUNC_IMPL(__imp__sub_82413950);
static std::atomic<uint32_t> s_hSetRS{0};

PPC_FUNC(sub_82413950)
{
    const uint32_t n = s_hSetRS.fetch_add(1) + 1;
    const uint32_t dev = ctx.r3.u32;
    const uint32_t value = ctx.r4.u32;

    if (n <= 20 || (n % 2000) == 0)
        MCLA_LOG_INFO("CAPTURE-SET_RS sub_82413950 #{} dev={:08X} value={:08X}", n, dev, value);

    mcla::native::RenderCommand cmd;
    cmd.type = mcla::native::RenderCommand::SET_RENDER_STATE;
    cmd.data = mcla::native::SetRenderStateCommand{ dev, value };
    mcla::native::g_commandQueue.push(cmd);

    __imp__sub_82413950(ctx, base);
}
