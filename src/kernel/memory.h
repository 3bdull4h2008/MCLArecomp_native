#pragma once

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <vector>
#include <windows.h>
#include "xbox.h"

namespace mcla::kernel {

constexpr uint32_t kGuestPageShift = 12u;
constexpr uint32_t kGuestPageSize = 1u << kGuestPageShift;
constexpr uint32_t kGuestPageCount = 1u << 20;

extern std::atomic<bool> g_writeWatchActive;
extern std::atomic<uint32_t> g_guestPageEpoch[kGuestPageCount];

void InitGuestWriteWatch(uint8_t* base, uint64_t size);

void HarvestDirtyGuestPages();

inline bool ComputeGuestPageRange(uint32_t va, uint32_t size,
                                  uint32_t& outBasePage, uint32_t& outPageCount) {
    if (size == 0u) {
        outBasePage = 0;
        outPageCount = 0;
        return false;
    }
    const uint64_t start = va;
    const uint64_t end = start + static_cast<uint64_t>(size);
    if (end > 0x100000000ULL) {
        outBasePage = 0;
        outPageCount = 0;
        return false;
    }
    const uint32_t p0 = static_cast<uint32_t>(start >> kGuestPageShift);
    const uint32_t p1 = static_cast<uint32_t>((end - 1u) >> kGuestPageShift);
    outBasePage = p0;
    outPageCount = (p1 - p0) + 1u;
    return true;
}

inline bool SnapshotGuestPageEpochs(uint32_t va, uint32_t size, uint32_t* outEpochs,
                                    uint32_t maxEpochs, uint32_t* outBasePage = nullptr,
                                    uint32_t* outPageCount = nullptr) {
    uint32_t p0 = 0, count = 0;
    if (!outEpochs || !ComputeGuestPageRange(va, size, p0, count) || count > maxEpochs)
        return false;
    for (uint32_t i = 0; i < count; ++i)
        outEpochs[i] = g_guestPageEpoch[p0 + i].load(std::memory_order_acquire);
    if (outBasePage) *outBasePage = p0;
    if (outPageCount) *outPageCount = count;
    return true;
}

inline void SnapshotGuestPageEpochs(uint32_t va, uint32_t size,
                                    std::vector<uint32_t>& outEpochs,
                                    uint32_t* outBasePage = nullptr,
                                    uint32_t* outPageCount = nullptr) {
    uint32_t p0 = 0, count = 0;
    if (!ComputeGuestPageRange(va, size, p0, count)) {
        outEpochs.clear();
        if (outBasePage) *outBasePage = 0;
        if (outPageCount) *outPageCount = 0;
        return;
    }
    outEpochs.resize(count);
    for (uint32_t i = 0; i < count; ++i)
        outEpochs[i] = g_guestPageEpoch[p0 + i].load(std::memory_order_acquire);
    if (outBasePage) *outBasePage = p0;
    if (outPageCount) *outPageCount = count;
}

inline bool GuestPagesMatchEpochs(uint32_t va, uint32_t size, const uint32_t* savedEpochs) {
    if (!savedEpochs) return false;
    uint32_t p0 = 0, count = 0;
    if (!ComputeGuestPageRange(va, size, p0, count)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        if (g_guestPageEpoch[p0 + i].load(std::memory_order_acquire) != savedEpochs[i])
            return false;
    }
    return true;
}

inline bool GuestPageRangeMatchesEpochs(uint32_t basePage, uint32_t pageCount,
                                        const uint32_t* savedEpochs) {
    if (!savedEpochs || pageCount == 0u ||
        static_cast<uint64_t>(basePage) + pageCount > kGuestPageCount)
        return false;
    for (uint32_t i = 0; i < pageCount; ++i) {
        if (g_guestPageEpoch[basePage + i].load(std::memory_order_acquire) != savedEpochs[i])
            return false;
    }
    return true;
}

constexpr uint64_t kNullGuardBytes = 4096u;

class GuestMemoryHeap {
public:
    static constexpr uint64_t kBaseAddress = 0x100000000ULL;
    static constexpr uint64_t kSize = 0x100000000ULL;

    GuestMemoryHeap() = default;
    ~GuestMemoryHeap();

    GuestMemoryHeap(const GuestMemoryHeap&) = delete;
    GuestMemoryHeap& operator=(const GuestMemoryHeap&) = delete;

    bool Initialize();

    bool Adopt(uint8_t* base, uint64_t size);

    void Shutdown();

    void* Translate(uint32_t guestAddr);
    const void* Translate(uint32_t guestAddr) const;

    uint32_t MapVirtual(const void* hostPtr) const;

    bool IsValid(uint32_t guestAddr, size_t size = 1) const;

    uint8_t* Base() { return m_base; }
    const uint8_t* Base() const { return m_base; }
    uint64_t Size() const { return m_size; }

    uint32_t Alloc(size_t size, size_t alignment = 16);
    uint32_t AllocHostBody(size_t size);
    void FreeHostBody(uint32_t guestAddr, size_t size = 0);
    void Free(uint32_t guestAddr, size_t size);

    static constexpr uint32_t kGuestVirtualBase = 0x40000000;
    static constexpr uint32_t kGuestVirtualEnd = 0x80000000;
    static constexpr uint32_t kGuestVirtualPageSize = 0x10000;

    struct VirtualRegionInfo {
        uint32_t base = 0;
        uint32_t allocationBase = 0;
        uint32_t size = 0;
        bool committed = false;
        bool reserved = false;
    };

    [[nodiscard]] bool QueryVirtualRegion(uint32_t addr, VirtualRegionInfo* out) const;

    [[nodiscard]] bool AllocVirtualFixed(uint32_t base, uint32_t size, bool commit, bool zeroFresh, bool* outWasCommitted);

    [[nodiscard]] bool AllocVirtualAny(uint32_t size, bool topDown, bool commit, bool zeroFresh, uint32_t* outBase);

    [[nodiscard]] bool DecommitVirtual(uint32_t base, uint32_t size, uint32_t* outSize);

    [[nodiscard]] bool ReleaseVirtual(uint32_t base, uint32_t* outSize);

    [[nodiscard]] bool ReadU8(uint32_t guestAddr, uint8_t* outVal) const;
    [[nodiscard]] bool ReadU16BE(uint32_t guestAddr, uint16_t* outVal) const;
    [[nodiscard]] bool ReadU32BE(uint32_t guestAddr, uint32_t* outVal) const;
    [[nodiscard]] bool ReadU64BE(uint32_t guestAddr, uint64_t* outVal) const;
    [[nodiscard]] bool ReadF32BE(uint32_t guestAddr, float* outVal) const;
    [[nodiscard]] bool ReadBytes(uint32_t guestAddr, void* outBuffer, uint32_t size) const;

    [[nodiscard]] bool WriteU8(uint32_t guestAddr, uint8_t val);
    [[nodiscard]] bool WriteU16BE(uint32_t guestAddr, uint16_t val);
    [[nodiscard]] bool WriteU32BE(uint32_t guestAddr, uint32_t val);
    [[nodiscard]] bool WriteU64BE(uint32_t guestAddr, uint64_t val);
    [[nodiscard]] bool WriteBytes(uint32_t guestAddr, const void* src, uint32_t size);

    static GuestMemoryHeap& Instance();

private:
    uint8_t* m_base = nullptr;
    uint64_t m_size = 0;
    bool m_initialized = false;
    bool m_owned = false;

    struct VirtualRegion {
        uint32_t base;
        uint32_t size;
        bool committed;
    };
    mutable std::mutex m_virtualMutex;
    std::vector<VirtualRegion> m_virtualRegions;

public:
    static uint16_t Swap16(uint16_t val) { return ((val & 0xFF) << 8) | ((val >> 8) & 0xFF); }
    static uint32_t Swap32(uint32_t val) { return ((val & 0xFF) << 24) | ((val & 0xFF00) << 8) | ((val >> 8) & 0xFF00) | ((val >> 24) & 0xFF); }
    static uint64_t Swap64(uint64_t val) {
        return ((val & 0xFFULL) << 56) | ((val & 0xFF00ULL) << 40) | ((val & 0xFF0000ULL) << 24) | ((val & 0xFF000000ULL) << 8) |
               ((val >> 8) & 0xFF000000ULL) | ((val >> 24) & 0xFF0000ULL) | ((val >> 40) & 0xFF00ULL) | ((val >> 56) & 0xFFULL);
    }
};

inline void* TranslateGuest(uint32_t guestAddr) {
    return GuestMemoryHeap::Instance().Translate(guestAddr);
}

inline const void* TranslateGuestConst(uint32_t guestAddr) {
    return GuestMemoryHeap::Instance().Translate(guestAddr);
}

inline uint32_t MapVirtual(const void* hostPtr) {
    return GuestMemoryHeap::Instance().MapVirtual(hostPtr);
}

struct Memory {
    uint8_t* base = nullptr;
    uint64_t size = 0;

    Memory();

    bool IsInMemoryRange(const void* host) const noexcept {
        return host >= base && host < (base + size);
    }

    void* Translate(size_t offset) const noexcept {
        if (!base) return nullptr;
        if (offset) { assert(offset < size); }
        return base + offset;
    }

    uint32_t MapVirtual(const void* host) const noexcept {
        if (host) {
            assert(IsInMemoryRange(host));
        }
        return static_cast<uint32_t>(static_cast<const uint8_t*>(host) - base);
    }

    PPCFunc* FindFunction(uint32_t guest) const noexcept {

        if (guest < PPC_CODE_BASE || guest >= PPC_CODE_BASE + PPC_CODE_SIZE) {
            return nullptr;
        }
        return PPC_LOOKUP_FUNC(base, guest);
    }

    void InsertFunction(uint32_t guest, PPCFunc* host) {
        PPC_LOOKUP_FUNC(base, guest) = host;
    }
};

extern "C" void* MmGetHostAddress(uint32_t ptr);
extern Memory g_memory;

uint32_t AllocateSyntheticGuestThunk(PPCFunc* host, const char* tag);

bool MclaPhysRangeEverAllocated(uint32_t addr);

bool MclaPhysNearestAllocBelow(uint32_t addr, uint32_t *outBase,
                               uint32_t *outSize);

bool MclaPhysAllocInfo(uint32_t addr, uint32_t *outBase, uint32_t *outSize,
                       uint32_t *outLr, bool *outExact);

}
