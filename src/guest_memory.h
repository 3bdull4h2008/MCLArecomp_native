#pragma once
#include <atomic>

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdlib>

namespace mcla::native {

class GuestMemoryView {
public:
    GuestMemoryView();

    void SetMemoryBase(uint8_t* base, uint64_t size);

    uint8_t* GetMemoryBase() const { return m_base; }
    uint64_t GetMemorySize() const { return m_size; }

    bool IsValidRange(uint32_t guestAddr, uint32_t size) const;

    const uint8_t* GetHostPtr(uint32_t guestAddr, uint32_t size) const;
    uint8_t* GetHostPtrMutable(uint32_t guestAddr, uint32_t size) const;

    bool ReadU8(uint32_t guestAddr, uint8_t* outVal) const;
    bool ReadU16BE(uint32_t guestAddr, uint16_t* outVal) const;
    bool ReadU32BE(uint32_t guestAddr, uint32_t* outVal) const;
    bool ReadU64BE(uint32_t guestAddr, uint64_t* outVal) const;
    bool ReadF32BE(uint32_t guestAddr, float* outVal) const;
    bool ReadBytes(uint32_t guestAddr, void* outBuffer, uint32_t size) const;

    bool WriteU8(uint32_t guestAddr, uint8_t val) const;
    bool WriteU16BE(uint32_t guestAddr, uint16_t val) const;
    bool WriteU32BE(uint32_t guestAddr, uint32_t val) const;
    bool WriteU64BE(uint32_t guestAddr, uint64_t val) const;
    bool WriteBytes(uint32_t guestAddr, const void* src, uint32_t size) const;

private:
    uint8_t* m_base = nullptr;
    uint64_t m_size = 0;

    uint16_t Swap16(uint16_t val) const { return ((val & 0xFF) << 8) | ((val >> 8) & 0xFF); }
    uint32_t Swap32(uint32_t val) const { return ((val & 0xFF) << 24) | ((val & 0xFF00) << 8) | ((val >> 8) & 0xFF00) | ((val >> 24) & 0xFF); }
    uint64_t Swap64(uint64_t val) const {
        return ((val & 0xFFULL) << 56) | ((val & 0xFF00ULL) << 40) | ((val & 0xFF0000ULL) << 24) | ((val & 0xFF000000ULL) << 8) |
               ((val >> 8) & 0xFF000000ULL) | ((val >> 24) & 0xFF0000ULL) | ((val >> 40) & 0xFF00ULL) | ((val >> 56) & 0xFFULL);
    }
};

bool VerifyGuestMemoryViewForTests();

GuestMemoryView& GetActiveGuestMemoryView();
void SetActiveGuestMemoryView(GuestMemoryView* view);

using GpuMmioWriteFn = bool (*)(uint32_t guestAddr, uint32_t value);
using GpuMmioReadFn = bool (*)(uint32_t guestAddr, uint32_t* outValue);
void SetGpuMmioHandlers(GpuMmioWriteFn writeFn, GpuMmioReadFn readFn);
GpuMmioWriteFn GetGpuMmioWriteHandler();
GpuMmioReadFn GetGpuMmioReadHandler();

void RegisterGuestWatchRange(uint32_t start, uint32_t end);

void RegisterGuestWatchValue(uint32_t value);

extern uint8_t* g_fastMemBase;
extern bool g_fastMemOff;
bool FastMemEnabled();
extern uint32_t g_fastHeapWin[4];
extern uint8_t g_fastPage[65536];
extern std::atomic<uint64_t> g_stackSlowCount;
void RebuildFastPages();
inline bool FastPageOk(uint32_t a, uint32_t len, uint8_t bit) {
    return (g_fastPage[a >> 16] & bit) && (a & 0xFFFFu) + len <= 0x10000u;
}
inline uint8_t* FastMemPtr(uint32_t a, uint32_t len) {
    uint8_t* const b = g_fastMemBase;
    if (!b || g_fastMemOff || a < 0x1000u || a > 0xFFFFFFF0u - len || (a >> 16) == 0x7FC8u || (a & 0xFFFFF000u) == 0x50000000u)
        return nullptr;
    return b + a;
}
inline uint8_t* FastStorePtr(uint32_t a, uint32_t len) {
    uint8_t* const p = FastMemPtr(a, len);
    if (!p) return nullptr;
    if ((a < g_fastHeapWin[1] && a + len > g_fastHeapWin[0]) || (a < g_fastHeapWin[3] && a + len > g_fastHeapWin[2])) return nullptr;
    if (a + len > 0xBD800000u && a < 0xBE400000u) return nullptr;
    if (a - 0xA05A6680u < 8u) return nullptr;
    return p;
}

inline uint8_t ReadGuestU8(uint32_t guestAddr) {
    if (FastPageOk(guestAddr, 1, 1u)) return g_fastMemBase[guestAddr];
    if (const uint8_t* p = FastMemPtr(guestAddr, 1)) return *p;
    uint8_t val = 0;
    GetActiveGuestMemoryView().ReadU8(guestAddr, &val);
    return val;
}
inline uint16_t ReadGuestU16(uint32_t guestAddr) {
    if (FastPageOk(guestAddr, 2, 1u)) { uint16_t v; std::memcpy(&v, g_fastMemBase + guestAddr, 2); return __builtin_bswap16(v); }
    if (const uint8_t* p = FastMemPtr(guestAddr, 2)) { uint16_t v; std::memcpy(&v, p, 2); return __builtin_bswap16(v); }
    uint16_t val = 0;
    GetActiveGuestMemoryView().ReadU16BE(guestAddr, &val);
    return val;
}
inline uint32_t ReadGuestU32(uint32_t guestAddr) {
    if (FastPageOk(guestAddr, 4, 1u)) { uint32_t v; std::memcpy(&v, g_fastMemBase + guestAddr, 4); return __builtin_bswap32(v); }
    if (const uint8_t* p = FastMemPtr(guestAddr, 4)) { uint32_t v; std::memcpy(&v, p, 4); return __builtin_bswap32(v); }
    uint32_t val = 0;
    GetActiveGuestMemoryView().ReadU32BE(guestAddr, &val);
    return val;
}
inline uint64_t ReadGuestU64(uint32_t guestAddr) {
    if (FastPageOk(guestAddr, 8, 1u)) { uint64_t v; std::memcpy(&v, g_fastMemBase + guestAddr, 8); return __builtin_bswap64(v); }
    if (const uint8_t* p = FastMemPtr(guestAddr, 8)) { uint64_t v; std::memcpy(&v, p, 8); return __builtin_bswap64(v); }
    uint64_t val = 0;
    GetActiveGuestMemoryView().ReadU64BE(guestAddr, &val);
    return val;
}
inline void WriteGuestU8(uint32_t guestAddr, uint8_t val) {
    if (FastPageOk(guestAddr, 1, 2u)) { g_fastMemBase[guestAddr] = val; return; }
    if (uint8_t* p = FastStorePtr(guestAddr, 1); p) { *p = val; return; }
    GetActiveGuestMemoryView().WriteU8(guestAddr, val);
}
inline void WriteGuestU16(uint32_t guestAddr, uint16_t val) {
    if (FastPageOk(guestAddr, 2, 2u)) { const uint16_t be = __builtin_bswap16(val); std::memcpy(g_fastMemBase + guestAddr, &be, 2); return; }
    if (uint8_t* p = FastStorePtr(guestAddr, 2); p) { const uint16_t be = __builtin_bswap16(val); std::memcpy(p, &be, 2); return; }
    GetActiveGuestMemoryView().WriteU16BE(guestAddr, val);
}
inline void WriteGuestU32(uint32_t guestAddr, uint32_t val) {
    if (FastPageOk(guestAddr, 4, 2u)) { const uint32_t be = __builtin_bswap32(val); std::memcpy(g_fastMemBase + guestAddr, &be, 4); return; }
    if (uint8_t* p = FastStorePtr(guestAddr, 4)) { const uint32_t be = __builtin_bswap32(val); std::memcpy(p, &be, 4); return; }
    GetActiveGuestMemoryView().WriteU32BE(guestAddr, val);
}
inline void WriteGuestU64(uint32_t guestAddr, uint64_t val) {
    if (FastPageOk(guestAddr, 8, 2u)) { const uint64_t be = __builtin_bswap64(val); std::memcpy(g_fastMemBase + guestAddr, &be, 8); return; }
    if (uint8_t* p = FastStorePtr(guestAddr, 8)) { const uint64_t be = __builtin_bswap64(val); std::memcpy(p, &be, 8); return; }
    GetActiveGuestMemoryView().WriteU64BE(guestAddr, val);
}

uint64_t QueryGuestTimebase();

namespace kernel {
void ScanGuestMemoryForTU83SpawnPointers();
}

}

struct PPCContext;

namespace mcla::native {
namespace census {

inline constexpr uint32_t kPpcImageBase = 0x82000000u;
inline constexpr uint32_t kPpcImageSize = 0x009E0000u;
inline constexpr uint32_t kPpcCodeBase  = 0x82130000u;

inline constexpr uint32_t kFuncTableGuestVa = kPpcImageBase + kPpcImageSize;

inline constexpr uint32_t kCtrLo = kPpcCodeBase;

inline constexpr uint32_t kCtrHi = 0x8F204010u;

inline constexpr uint32_t kCtrSpan = kCtrHi - kCtrLo;

[[gnu::always_inline]] inline bool CtrInFunctionTable(uint32_t ctr) {
    return static_cast<uint32_t>(ctr - kCtrLo) <= kCtrSpan;
}

[[gnu::noinline]] void ReportCtrOutOfRange(uint32_t ctr, uintptr_t base, uint32_t lr);

inline constexpr uint32_t kRecompiledCodeLo = 0x82130000u;
inline constexpr uint32_t kRecompiledCodeHi = 0x827CCBC0u;

enum class IndirectTargetClass : uint8_t { GuestFn = 0, HostStub = 1, EmptySlot = 2 };

void ReportIndirectDispatch(uint32_t ctr, uint32_t lr, uintptr_t base);
void IndirectCallBegin(uint32_t ctr, uint32_t lr);
void IndirectCallEnd();
[[gnu::noinline]] void CensusIndirectCall(uint32_t ctr, ::PPCContext& ctx, uint8_t* base);

inline const bool g_indirectCensusOn = [] { const char* e = std::getenv("MCLA_BCTR_CENSUS"); return e && e[0] == '1'; }();
inline bool IndirectCensusOn() { return g_indirectCensusOn; }

inline const bool g_nullSlotGuardOn = [] { const char* e = std::getenv("MCLA_NO_BCTR_NULLSLOT_GUARD"); return !(e && e[0] == '1'); }();
[[gnu::noinline]] void ReportNullSlot(uint32_t ctr, uint32_t lr);

template <typename F, typename C>
[[gnu::always_inline]] inline void CallSlot(F* f, uint32_t ctr, C& ctx, uint8_t* base) {
    if (__builtin_expect(f != nullptr, 1) || !g_nullSlotGuardOn) f(ctx, base);
    else ReportNullSlot(ctr, static_cast<uint32_t>(ctx.lr));
}

}
}

#if defined(MCLA_BCTR_OUTLINE)
#define PPC_CALL_INDIRECT_FUNC(x) (__builtin_expect(mcla::native::census::CtrInFunctionTable((uint32_t)(x)), 1) ? (__builtin_expect(mcla::native::census::IndirectCensusOn(), 0) ? mcla::native::census::CensusIndirectCall((uint32_t)(x), ctx, base) : mcla::native::census::CallSlot(PPC_LOOKUP_FUNC(base, x), (uint32_t)(x), ctx, base)) : ((void)mcla::native::census::ReportCtrOutOfRange((uint32_t)(x), (uintptr_t)(base), (uint32_t)(ctx.lr))))
#else
#define PPC_CALL_INDIRECT_FUNC(x)                                                      (mcla::native::census::CtrInFunctionTable((uint32_t)(x))                                ? (mcla::native::census::IndirectCensusOn()                                               ? ((void)mcla::native::census::IndirectCallBegin((uint32_t)(x),                                                                     (uint32_t)(ctx.lr)),                    (void)mcla::native::census::ReportIndirectDispatch((uint32_t)(x),                                                                      (uint32_t)(ctx.lr),                                                                      (uintptr_t)(base)),                    mcla::native::census::CallSlot(PPC_LOOKUP_FUNC(base, x), (uint32_t)(x), ctx, base),                                       (void)mcla::native::census::IndirectCallEnd())                                  : mcla::native::census::CallSlot(PPC_LOOKUP_FUNC(base, x), (uint32_t)(x), ctx, base))                              : ((void)mcla::native::census::ReportCtrOutOfRange((uint32_t)(x),                                                                     (uintptr_t)(base),                                                                 (uint32_t)(ctx.lr))))
#endif
