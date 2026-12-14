#pragma once

#include <cstdint>

namespace mcla::gpu {

uint32_t CpGammaLut256(uint32_t out[256]);
void CpInitializeRingBuffer(uint32_t physAddr, uint32_t sizeLog2);
void CpEnableRPtrWriteBack(uint32_t rptrWritebackAddr, uint32_t blockSizeLog2);

uint32_t CpPrimaryWritebackVA();

void CpAttachDriverCtx(uint32_t devVA);

void CpChainEnqueue(uint32_t phys, uint32_t dwords);

void CpConsumePushWindow(uint32_t endVA, uint32_t dwords);

bool CpDeferredConsumeEnabled();
void CpDeferredSnapshot(uint32_t* producedEnd, uint32_t* consumedEnd,
                        uint32_t* outstandingDwords, uint32_t* pendingWindows);

void CpRegisterGpuIdentifierAddress(uint32_t addr);
uint32_t CpGpuIdentifierAddress();
uint32_t CpScbToken();

void CpVblankDrainToWptr();

bool CpMmioWrite(uint32_t guestAddr, uint32_t value);
bool CpMmioRead(uint32_t guestAddr, uint32_t* outValue);

void CpInstallMmioRouting();

uint64_t CpSwapCount();
uint64_t CpDrainCount();

bool CpReadGuestRegisters(const uint32_t* indices, uint32_t count,
                          uint32_t* values, uint32_t* present);

constexpr uint32_t kCpRegPaClipCntl = 0x2204u;
constexpr uint32_t kCpRegPaSuScModeCntl = 0x2205u;
constexpr uint32_t kCpRegPaClVteCntl = 0x2206u;

constexpr uint32_t kCpRegSqVsConst = 0x2307u;
constexpr uint32_t kCpRegSqPsConst = 0x2308u;

constexpr uint32_t kCpRegRbSurfaceInfo = 0x2000u;
constexpr uint32_t kCpRegRbColorInfo = 0x2001u;
constexpr uint32_t kCpRegPaScScreenScissorBr = 0x200Fu;
constexpr uint32_t kCpRegRbModeControl = 0x2208u;
constexpr uint32_t kCpRegRbCopyControl = 0x2318u;
constexpr uint32_t kCpRegRbCopyDestBase = 0x2319u;
constexpr uint32_t kCpRegRbCopyDestPitch = 0x231Au;
constexpr uint32_t kCpRegRbCopyDestInfo = 0x231Bu;

struct CpGuestRenderTarget {

    uint32_t surfacePitch = 0;
    uint32_t msaaSamples = 0;
    uint32_t hizPitch = 0;

    uint32_t colorFormat = 0;
    uint32_t colorBase = 0;

    uint32_t scissorBrX = 0;
    uint32_t scissorBrY = 0;

    uint32_t edramMode = 0;

    uint32_t copyControl = 0;
    uint32_t copyDestBase = 0;
    uint32_t copyDestPitch = 0;
    uint32_t copyDestInfo = 0;
};

CpGuestRenderTarget CpGuestRenderTargetInfo();

bool CpEmitXeSwap(uint32_t ringVa, const uint32_t fetch[6], uint32_t physAddr,
                  uint32_t width, uint32_t height);

constexpr uint32_t kCpShaderConstantRegBase = 0x4000u;
constexpr uint32_t kCpShaderConstantCount = 512u;
constexpr uint32_t kCpShaderConstantDwords = 2048u;

enum class CpShaderStage : uint32_t { kVertex = 0, kPixel = 1 };

struct CpShaderConstantInfo {
    bool vsRegPresent = false;
    bool psRegPresent = false;
    uint32_t vsBase = 0;
    uint32_t vsSize = 0;
    uint32_t psBase = 0;
    uint32_t psSize = 0;

    uint32_t aluDwordsPresent = 0;

    uint32_t entriesFilled = 0;
};

bool CpBuildShaderConstantBank(CpShaderStage stage, uint8_t* out,
                               uint32_t outBytes, CpShaderConstantInfo* info);

void CpAdvanceGuestPublication(uint32_t windowsCompleted);

}
