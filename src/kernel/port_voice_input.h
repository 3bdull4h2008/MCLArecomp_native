#pragma once

#include <cstdint>

namespace mcla::kernel::voi {

inline constexpr uint32_t kXErrorAccessDenied = 0x80000005u;
inline constexpr uint32_t kXErrorInvalidHandle = 0x80000006u;
inline constexpr uint32_t kXErrorNotFound = 0x80000490u;
inline constexpr uint32_t kXErrorEmpty = 0x800010D2u;

uint32_t VoiPortXamVoiceCreate(uint32_t unk1, uint32_t unk2, uint32_t outVoicePtrVa);
uint32_t VoiPortXamVoiceClose(uint32_t voicePtrVa);
uint32_t VoiPortXamVoiceHeadsetPresent(uint32_t voicePtrVa);
uint32_t VoiPortXamVoiceSubmitPacket(uint32_t voicePtrVa, uint32_t bufferPtrVa,
                                     uint32_t dataSize, uint32_t flags);

uint32_t VoiPortXeKeysConsolePrivateKeySign(uint32_t outSigPtrVa, uint32_t dataPtrVa,
                                            uint32_t dataSize, uint32_t keyIndex);
uint32_t VoiPortXeKeysConsoleSignatureVerification(uint32_t dataPtrVa, uint32_t sigPtrVa,
                                                   uint32_t outVerifiedPtrVa,
                                                   uint32_t sigSize);

uint32_t VoiPortXamInputGetKeystrokeEx(uint32_t userIndexPtrVa, uint32_t flags,
                                       uint32_t keystrokePtrVa);

}
