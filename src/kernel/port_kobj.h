#pragma once

#include <stdint.h>

#include "kernel/xdm.h"
#include "kernel/xbox.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>

namespace kobjport {
constexpr uint32_t kStatusBufferTooSmall = 0xC0000023u;
constexpr uint32_t kStatusNotImplemented = 0xC0000002u;
constexpr uint32_t kStatusMutantNotOwned = 0xC0000046u;
constexpr uint32_t kStatusObjectNameExists = 0x40000000u;
constexpr uint32_t kStatusNoSuchDevice = 0xC000000Eu;
constexpr uint32_t kStatusNotSupported = 0xC00000BBu;
}

namespace kobjport {

class GuestFormatData
{
 public:
    explicit GuestFormatData(uint32_t formatVa) : formatVa_(formatVa) {}

    uint16_t get();
    uint16_t peek(int32_t offset);
    void skip(int32_t count);
    bool put(uint16_t c);

    const std::string& str() const { return output_; }
    bool formatUnreadable() const { return unreadable_; }

 private:
    uint32_t formatVa_;
    uint32_t cursor_ = 0;
    std::string output_;
    bool unreadable_ = false;
};

class ArgList
{
 public:
    virtual ~ArgList() = default;
    virtual uint32_t get32() = 0;
    virtual uint64_t get64() = 0;
};

class GuestStackArgs final : public ArgList
{
 public:
    GuestStackArgs(int32_t firstArg, uint8_t* base) : index_(firstArg), base_(base) {}
    uint32_t get32() override { return static_cast<uint32_t>(get64()); }
    uint64_t get64() override;

 private:
    int32_t index_;
    uint8_t* base_;
};

class GuestArrayArgs final : public ArgList
{
 public:
    explicit GuestArrayArgs(uint32_t argListVa) : argListVa_(argListVa) {}
    uint32_t get32() override { return static_cast<uint32_t>(get64()); }
    uint64_t get64() override;

 private:
    uint32_t argListVa_;
    uint32_t index_ = 0;
};

std::string FormatDouble(double value, int32_t precision, uint16_t c, uint32_t flags);
int32_t FormatCore(GuestFormatData& data, ArgList& args, bool wide);

}

struct Mutant final : KernelObject
{
    explicit Mutant(bool initialOwner);

    uint32_t Wait(uint32_t timeout) override;
    bool Release(uint32_t ownerThread);

    static uint32_t CurrentThreadToken();

 private:
    std::mutex m_;
    std::condition_variable cv_;
    uint32_t owner_ = 0;
    uint32_t recursion_ = 0;
};

struct TimerObject final : KernelObject
{
    explicit TimerObject(uint32_t timerType);

    uint32_t Wait(uint32_t timeout) override;
    bool Cancel();

    uint32_t timerType() const { return timerType_; }
    bool armed() const { return armed_.load(std::memory_order_acquire); }

 private:
    std::mutex m_;
    std::condition_variable cv_;
    uint32_t timerType_;
    std::atomic<bool> armed_{false};
    std::atomic<bool> signalled_{false};
};

namespace kobjport {

uint32_t XMsgCancelIORequest(void* overlapped, uint32_t wait);

uint32_t KeTryToAcquireSpinLockAtRaisedIrql(uint32_t* spinLock);

uint32_t KeSetDisableBoostThread(uint32_t thread, uint32_t disabled);

uint32_t NtCreateMutant(uint32_t handleOut, uint32_t objectAttributes,
                        uint32_t initialOwner);

uint32_t NtReleaseMutant(uint32_t mutantHandle, uint32_t unknown);

uint32_t NtCreateTimer(uint32_t handleOut, uint32_t objectAttributes,
                       uint32_t timerType);

uint32_t NtSetTimerEx(uint32_t timerHandle, uint32_t dueTime, uint32_t routine,
                      uint32_t unkOne, uint32_t routineArg, uint32_t resume,
                      uint32_t periodMs, uint32_t unkZero);

uint32_t NtCancelTimer(uint32_t timerHandle, uint32_t currentStateOut);

uint32_t NtDeviceIoControlFile(uint32_t handle, uint32_t event,
                               uint32_t apcRoutine, uint32_t apcContext,
                               uint32_t ioStatusBlock, uint32_t ioControlCode,
                               uint32_t inputBuffer, uint32_t inputBufferLength,
                               uint32_t outputBuffer, uint32_t outputBufferLength);

uint32_t IoDismountVolume(uint32_t unknown0, uint32_t unknown1);

uint32_t IoDismountVolumeByFileHandle(uint32_t fileHandle, uint32_t unknown1);

int32_t XkSnprintf(void* buffer, int32_t bufferCount, const void* format);

int32_t XkVsnprintf(void* buffer, int32_t bufferCount, const void* format,
                    uint32_t argList);

int32_t XkSprintf(void* buffer, const void* format);

}
