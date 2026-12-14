#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct PPCContext;

namespace mcla::boot {

class FaultContextScope
{
public:
    FaultContextScope(const PPCContext* ctx, const char* tag);
    ~FaultContextScope();
    FaultContextScope(const FaultContextScope&) = delete;
    FaultContextScope& operator=(const FaultContextScope&) = delete;

private:
    const PPCContext* prevCtx_;
    const char* prevTag_;
};

struct BootReport
{
    uint32_t entryGuest = 0;
    bool returned = false;
    std::string faultInfo;
    uint64_t faultHost = 0;
    uint32_t faultR1 = 0;
    uint32_t faultR3 = 0;
    uint32_t faultR13 = 0;
    uint32_t faultLR = 0;
    uintptr_t faultAddr = 0;
    uintptr_t faultOwnerStart = 0;
    uintptr_t faultOwnerOffset = 0;
    uintptr_t faultRva = 0;
    uintptr_t faultRax = 0;
    uintptr_t faultRbx = 0;
    uintptr_t faultRcx = 0;
    uintptr_t faultRdx = 0;
    uintptr_t faultRsi = 0;
    uintptr_t faultRdi = 0;
    bool readFault = true;
    uint32_t faultCode = 0;
    unsigned char faultBytes[16] = {};
    uint32_t faultGpr[32] = {};
    std::vector<std::string> faultStack;
    uint32_t faultCallerLR = 0;
    uint32_t faultTable[16] = {};
};

bool LoadAndPrepare(const std::string& xexPath, uint32_t& entryGuest);

void Start(uint32_t entryGuest);

void B1ArmGuestThread();

void B1GuardArm(uint32_t guestVa);

const BootReport& GetReport();

uint32_t GetBootWorkerReg(unsigned regIndex);

void HeapGuardArm();
void HeapGuardDisarm();

void RegisterCountingSema(uint32_t handle, uint32_t initCount);
bool IsCountingSema(uint32_t handle, uint32_t *initOut = nullptr);

bool CountingSemaAllow(uint32_t handle);

struct GuestThreadBlock
{
    uint8_t* pcr = nullptr;
    uint32_t pcrVa = 0;
    uint32_t tlsVa = 0;
    uint32_t tebVa = 0;
    uint32_t stackTopVa = 0;
    const char* tag = nullptr;
    uint32_t cpuNumber = 0;

    [[nodiscard]] bool valid() const { return pcr != nullptr; }
};

GuestThreadBlock* AllocateGuestThreadBlock(const char* tag, uint32_t cpuNumber = 0);

void ReleaseGuestThreadBlock(GuestThreadBlock* block);

uint32_t HostSynthR13();

const char* LookupGuestThreadBlockTag(uint32_t pcrVa);

void BootReportInfo(const char* line);
void BootReportError(const char* line);

inline constexpr uint32_t kPhysLowRegionVa = 0xA0000000u;
inline constexpr uint32_t kPhysLowRegionBytes = 0x00400000u;
inline constexpr uint32_t kPhysLowRegionEndVa = kPhysLowRegionVa + kPhysLowRegionBytes;

enum class PhysViewResult : uint8_t { kNotAView = 0, kMapped = 1, kNoPoolByte = 2 };

PhysViewResult TranslatePhysViewToPoolVa(uint32_t viewVa, uint32_t* outPoolVa);

PhysViewResult TranslatePhysViewToPoolVaQuiet(uint32_t viewVa, uint32_t* outPoolVa);

const char* PhysViewName(uint32_t viewVa);

void RegisterPhysAliasWriter(const char* site);

void LogPhysAliasRow(const char* reason);

}
