#pragma once

#include <cstddef>
#include <cstdint>

namespace apu {
namespace xma {

using FrameDecoderFn = int (*)(void* user, uint32_t contextId, const uint8_t* frame, size_t frameBytes,
                               uint32_t sampleRateHz, uint32_t channels, float* out,
                               size_t outSampleCapacity);

int FfmpegDecodeFrame(void* user, uint32_t contextId, const uint8_t* frame, size_t frameBytes,
                      uint32_t sampleRateHz, uint32_t channels, float* out,
                      size_t outSampleCapacity);
}

uint32_t RegisterClient(uint32_t callback, uint32_t userData);
void UnregisterClient();
void SubmitFrames(void* samples);
void Init();
void Shutdown();

bool XmaCreateContext(uint32_t* outContextPtr);
void XmaReleaseContext(uint32_t contextPtr);
void XmaKickContext(uint32_t contextPtr);
void XmaLockContext(uint32_t contextPtr);
void XmaClearContext(uint32_t contextPtr);
bool XmaBlockOnContext(uint32_t contextPtr, bool poll);

uint32_t XmaReadRegister(uint32_t addr);
void XmaWriteRegister(uint32_t addr, uint32_t value);

void XmaEnsureReady();

void XmaSetFrameDecoder(apu::xma::FrameDecoderFn fn, void* user);
bool XmaHasFrameDecoder();
uint32_t XmaFramesDecoded();

uint64_t SteadyUnderruns();

}

namespace mcla {
namespace apu {
using ::apu::Init;
using ::apu::RegisterClient;
using ::apu::Shutdown;
using ::apu::SteadyUnderruns;
using ::apu::SubmitFrames;
using ::apu::UnregisterClient;
using ::apu::XmaBlockOnContext;
using ::apu::XmaClearContext;
using ::apu::XmaCreateContext;
using ::apu::XmaEnsureReady;
using ::apu::XmaFramesDecoded;
using ::apu::XmaHasFrameDecoder;
using ::apu::XmaKickContext;
using ::apu::XmaLockContext;
using ::apu::XmaReadRegister;
using ::apu::XmaReleaseContext;
using ::apu::XmaSetFrameDecoder;
using ::apu::XmaWriteRegister;
namespace xma = ::apu::xma;
}
}
