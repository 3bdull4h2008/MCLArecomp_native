#include <stdafx.h>

#include "port_voice_input.h"

#include "function.h"
#include "logging.h"
#include "memory.h"
#include "xam.h"

#include <atomic>

namespace mcla::kernel::voi {
namespace {

std::atomic<uint32_t> g_voiceCreateAtk{0};
std::atomic<uint32_t> g_voiceCreateRef{0};
std::atomic<uint32_t> g_voiceCloseAtk{0};
std::atomic<uint32_t> g_voiceCloseRef{0};
std::atomic<uint32_t> g_voiceHeadsetAtk{0};
std::atomic<uint32_t> g_voiceHeadsetRef{0};
std::atomic<uint32_t> g_voiceSubmitAtk{0};
std::atomic<uint32_t> g_voiceSubmitRef{0};
std::atomic<uint32_t> g_keySignAtk{0};
std::atomic<uint32_t> g_keySignRef{0};
std::atomic<uint32_t> g_keyVerifyAtk{0};
std::atomic<uint32_t> g_keyVerifyRef{0};
std::atomic<uint32_t> g_keystrokeAtk{0};
std::atomic<uint32_t> g_keystrokeRef{0};
std::atomic<uint32_t> g_keystrokeBadPtr{0};

constexpr uint32_t kLogFirst = 8;
constexpr uint32_t kLogEvery = 200;

bool Throttle(uint32_t n) noexcept
{
    return n <= kLogFirst || (n % kLogEvery) == 0;
}

uint32_t Bump(std::atomic<uint32_t>& c) noexcept
{
    return c.fetch_add(1, std::memory_order_relaxed) + 1;
}

}

uint32_t VoiPortXamVoiceCreate(uint32_t unk1, uint32_t unk2, uint32_t outVoicePtrVa)
{
    (void)unk1;
    (void)unk2;

    const uint32_t n = Bump(g_voiceCreateAtk);

    bool wrote = false;
    if (outVoicePtrVa != 0 && ArgTranslator::IsGuestVa(outVoicePtrVa, sizeof(uint32_t)))
    {
        wrote = ArgTranslator::WriteGuestU32(outVoicePtrVa, 0);
    }
    else
    {
        const uint32_t b = Bump(g_keystrokeBadPtr);
        (void)b;
    }

    const uint32_t r = Bump(g_voiceCreateRef);
    if (Throttle(r))
    {
        MCLA_LOG_WARN("VOIPORT-REFUSE #{} fn=XamVoiceCreate code=0x{:08X} - no voice "
                      "backend on this host; out-handle {}",
                      r, kXErrorAccessDenied, wrote ? "zeroed (not fabricated)" : "NOT written");
    }
    if (Throttle(n) && n <= kLogFirst)
    {
        MCLA_LOG_INFO("VOIPORT-ATTEMPT #{} fn=XamVoiceCreate -> 0x{:08X}", n, kXErrorAccessDenied);
    }
    return kXErrorAccessDenied;
}

uint32_t VoiPortXamVoiceClose(uint32_t voicePtrVa)
{
    (void)voicePtrVa;

    const uint32_t n = Bump(g_voiceCloseAtk);
    const uint32_t r = Bump(g_voiceCloseRef);
    if (Throttle(r))
    {
        MCLA_LOG_WARN("VOIPORT-REFUSE #{} fn=XamVoiceClose code=0x{:08X} - no voice object "
                      "exists; all 3 call sites discard r3", r, kXErrorInvalidHandle);
    }
    if (n <= kLogFirst)
    {
        MCLA_LOG_INFO("VOIPORT-ATTEMPT #{} fn=XamVoiceClose -> 0x{:08X}", n, kXErrorInvalidHandle);
    }
    return kXErrorInvalidHandle;
}

uint32_t VoiPortXamVoiceHeadsetPresent(uint32_t voicePtrVa)
{
    (void)voicePtrVa;

    constexpr uint32_t kNoHeadset = 1u;

    const uint32_t n = Bump(g_voiceHeadsetAtk);
    const uint32_t r = Bump(g_voiceHeadsetRef);
    if (Throttle(r))
    {
        MCLA_LOG_WARN("VOIPORT-REFUSE #{} fn=XamVoiceHeadsetPresent code=0x{:08X} - no "
                      "capture hardware on this host; 0 would assert a headset IS present",
                      r, kNoHeadset);
    }
    if (n <= kLogFirst)
    {
        MCLA_LOG_INFO("VOIPORT-ATTEMPT #{} fn=XamVoiceHeadsetPresent -> 0x{:08X}", n, kNoHeadset);
    }
    return kNoHeadset;
}

uint32_t VoiPortXamVoiceSubmitPacket(uint32_t voicePtrVa, uint32_t bufferPtrVa,
                                     uint32_t dataSize, uint32_t flags)
{
    (void)voicePtrVa;
    (void)bufferPtrVa;
    (void)dataSize;
    (void)flags;

    const uint32_t n = Bump(g_voiceSubmitAtk);
    const uint32_t r = Bump(g_voiceSubmitRef);
    if (Throttle(r))
    {
        MCLA_LOG_WARN("VOIPORT-REFUSE #{} fn=XamVoiceSubmitPacket code=0x{:08X} - REFERENCE "
                      "STUBS IT (ReXGlue REX_EXPORT_STUB); no capture device, packet buffer "
                      "not read", r, kXErrorInvalidHandle);
    }
    if (n <= kLogFirst)
    {
        MCLA_LOG_INFO("VOIPORT-ATTEMPT #{} fn=XamVoiceSubmitPacket -> 0x{:08X}", n,
                      kXErrorInvalidHandle);
    }
    return kXErrorInvalidHandle;
}

uint32_t VoiPortXeKeysConsolePrivateKeySign(uint32_t outSigPtrVa, uint32_t dataPtrVa,
                                            uint32_t dataSize, uint32_t keyIndex)
{
    (void)outSigPtrVa;
    (void)dataPtrVa;
    (void)dataSize;
    (void)keyIndex;

    const uint32_t n = Bump(g_keySignAtk);
    const uint32_t r = Bump(g_keySignRef);
    if (Throttle(r))
    {
        MCLA_LOG_WARN("VOIPORT-REFUSE #{} fn=XeKeysConsolePrivateKeySign code=0x{:08X} - "
                      "REFERENCE STUBS IT; no console private key exists on this host, "
                      "out-signature buffer not written", r, kXErrorNotFound);
    }
    if (n <= kLogFirst)
    {
        MCLA_LOG_INFO("VOIPORT-ATTEMPT #{} fn=XeKeysConsolePrivateKeySign -> 0x{:08X}", n,
                      kXErrorNotFound);
    }
    return kXErrorNotFound;
}

uint32_t VoiPortXeKeysConsoleSignatureVerification(uint32_t dataPtrVa, uint32_t sigPtrVa,
                                                   uint32_t outVerifiedPtrVa, uint32_t sigSize)
{
    (void)dataPtrVa;
    (void)sigPtrVa;
    (void)outVerifiedPtrVa;
    (void)sigSize;

    const uint32_t n = Bump(g_keyVerifyAtk);
    const uint32_t r = Bump(g_keyVerifyRef);
    if (Throttle(r))
    {
        MCLA_LOG_WARN("VOIPORT-REFUSE #{} fn=XeKeysConsoleSignatureVerification code=0x{:08X} - "
                      "REFERENCE STUBS IT; no console key pair exists, so no verdict is "
                      "issued - 0 would assert a VALID signature", r, kXErrorNotFound);
    }
    if (n <= kLogFirst)
    {
        MCLA_LOG_INFO("VOIPORT-ATTEMPT #{} fn=XeKeysConsoleSignatureVerification -> 0x{:08X}",
                      n, kXErrorNotFound);
    }
    return kXErrorNotFound;
}

uint32_t VoiPortXamInputGetKeystrokeEx(uint32_t userIndexPtrVa, uint32_t flags,
                                       uint32_t keystrokePtrVa)
{
    (void)flags;

    const uint32_t n = Bump(g_keystrokeAtk);

    {
        static const bool s_alertInput = [] {
            const char* e = std::getenv("MCLA_ALERT_INPUT");
            return e && e[0] == '1';
        }();
        if (s_alertInput && (n <= 20u || (n % 100u) == 0u))
            MCLA_LOG_ERROR("ALERT-KEYSTROKE-CALL #{} uiPtr={:08X} flags={:08X} ksPtr={:08X}",
                           n, userIndexPtrVa, flags, keystrokePtrVa);
    }

    constexpr uint32_t kUserIndexSize = 4;
    constexpr uint32_t kKeystrokeSize = 8;

    const bool userIdxOk =
        userIndexPtrVa != 0 && ArgTranslator::IsGuestVa(userIndexPtrVa, kUserIndexSize);
    const bool strokeOk =
        keystrokePtrVa != 0 && ArgTranslator::IsGuestVa(keystrokePtrVa, kKeystrokeSize);
    const bool pointersOk = userIdxOk && strokeOk;

    if (!pointersOk)
    {
        const uint32_t b = Bump(g_keystrokeBadPtr);
        if (Throttle(b))
        {
            MCLA_LOG_WARN("VOIPORT-BADPTR #{} fn=XamInputGetKeystrokeEx userIdxVa=0x{:08X} "
                          "keystrokeVa=0x{:08X} - out of the guest window; nothing written",
                          b, userIndexPtrVa, keystrokePtrVa);
        }
    }

    if (pointersOk)
    {
        XAMINPUT_KEYSTROKE_HOST ks{};
        if (XamInputKeystrokeDequeue(&ks))
        {
            uint8_t ub[4] = { 0, 0, 0, ks.user_index };
            if (userIndexPtrVa != 0)
                (void)mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(userIndexPtrVa, ub, 4);
            uint8_t kb[8] = {
                static_cast<uint8_t>(ks.vk >> 8), static_cast<uint8_t>(ks.vk & 0xFF),
                static_cast<uint8_t>(ks.unicode >> 8), static_cast<uint8_t>(ks.unicode & 0xFF),
                static_cast<uint8_t>(ks.flags >> 8), static_cast<uint8_t>(ks.flags & 0xFF),
                ks.user_index, ks.hid_code
            };
            (void)mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(keystrokePtrVa, kb, 8);
            static std::atomic<uint32_t> s_ksOk{0};
            const uint32_t okn = s_ksOk.fetch_add(1, std::memory_order_relaxed) + 1;
            if (okn <= kLogFirst || (okn % kLogEvery) == 0)
                MCLA_LOG_ERROR("VOIPORT-KEYSTROKE #{} delivered vk=0x{:04X} flags=0x{:04X}",
                               okn, ks.vk, ks.flags);
            return 0;
        }
    }

    const uint32_t r = Bump(g_keystrokeRef);
    if (Throttle(r))
    {

        const uint32_t ports = XamInputPortCount();
        uint32_t realPads = 0;
        for (uint32_t p = 0; p < ports; ++p)
        {
            char name[64] = {};
            uint32_t instance = 0;
            if (XamInputPortDevice(p, name, sizeof(name), &instance))
                ++realPads;
        }

        MCLA_LOG_WARN("VOIPORT-REFUSE #{} fn=XamInputGetKeystrokeEx code=0x{:08X} - keystroke "
                      "queue empty; existing input path: {}/{} ports with a real device; "
                      "keystroke struct + user-index left untouched; ptrs_ok={}",
                      r, kXErrorEmpty, realPads, ports, pointersOk ? 1 : 0);
    }
    if (n <= kLogFirst)
    {
        MCLA_LOG_INFO("VOIPORT-ATTEMPT #{} fn=XamInputGetKeystrokeEx -> 0x{:08X}", n,
                      kXErrorEmpty);
    }
    return kXErrorEmpty;
}

}

GUEST_FUNCTION_HOOK(__imp__XamInputGetKeystrokeEx,
                    mcla::kernel::voi::VoiPortXamInputGetKeystrokeEx);
GUEST_FUNCTION_HOOK(__imp__XamVoiceClose, mcla::kernel::voi::VoiPortXamVoiceClose);
GUEST_FUNCTION_HOOK(__imp__XamVoiceCreate, mcla::kernel::voi::VoiPortXamVoiceCreate);
GUEST_FUNCTION_HOOK(__imp__XamVoiceHeadsetPresent,
                    mcla::kernel::voi::VoiPortXamVoiceHeadsetPresent);
GUEST_FUNCTION_HOOK(__imp__XamVoiceSubmitPacket,
                    mcla::kernel::voi::VoiPortXamVoiceSubmitPacket);
GUEST_FUNCTION_HOOK(__imp__XeKeysConsolePrivateKeySign,
                    mcla::kernel::voi::VoiPortXeKeysConsolePrivateKeySign);
GUEST_FUNCTION_HOOK(__imp__XeKeysConsoleSignatureVerification,
                    mcla::kernel::voi::VoiPortXeKeysConsoleSignatureVerification);
