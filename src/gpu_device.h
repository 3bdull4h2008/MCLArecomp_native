#pragma once

#include <cstdint>

namespace mcla::gpu {

constexpr uint32_t kMclaDeviceCreateAddr = 0x82413588;

uint32_t DeviceGuestAddr();

uint32_t ResolvedPresentSurfaceVA();

struct CapturedDrawV2
{
    uint32_t seq = 0;
    uint32_t dev = 0;
    uint32_t primTypeFlags = 0;
    uint32_t vbBase = 0, vbStride = 0, vbSize = 0;
    uint32_t ibBase = 0, ibSize = 0, ibFmt = 0;
    uint32_t frameId = 0;

    uint32_t vsProgram = 0;
    uint32_t psProgram = 0;

    uint32_t fvfMask = 0;
    uint8_t  fvfSize = 0;
    uint8_t  fvfFlags = 0;
    uint8_t  fvfDynamicOrder = 0;
    uint8_t  fvfChannelCount = 0;
    uint64_t fvfTypes = 0;
    uint8_t  hasGrcFvf = 0;
};

const CapturedDrawV2* mcla_gpu_GetLastDrawV2();
uint32_t mcla_gpu_GetFrameCounter();

}

extern "C" void mcla_gpu_AddSurfaceCandidate(uint32_t va, uint32_t w,
                                              uint32_t h, const char* src);
