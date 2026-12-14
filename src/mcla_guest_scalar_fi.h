#pragma once

#include "guest_memory.h"

namespace mcla::native::recomp {

template <typename T>
[[gnu::always_inline]] inline T SwapScalar(T value) {
    if constexpr (sizeof(T) == 1) return value;
    if constexpr (sizeof(T) == 2) return __builtin_bswap16(value);
    if constexpr (sizeof(T) == 4) return __builtin_bswap32(value);
    if constexpr (sizeof(T) == 8) return __builtin_bswap64(value);
}

template <typename T>
[[gnu::cold, gnu::noinline]] inline T LoadScalarFallback(uint32_t addr) {
    if constexpr (sizeof(T) == 1) return ReadGuestU8(addr);
    if constexpr (sizeof(T) == 2) return ReadGuestU16(addr);
    if constexpr (sizeof(T) == 4) return ReadGuestU32(addr);
    if constexpr (sizeof(T) == 8) return ReadGuestU64(addr);
}

template <typename T>
[[gnu::cold, gnu::noinline]] inline void StoreScalarFallback(uint32_t addr, T value) {
    if constexpr (sizeof(T) == 1) WriteGuestU8(addr, value);
    if constexpr (sizeof(T) == 2) WriteGuestU16(addr, value);
    if constexpr (sizeof(T) == 4) WriteGuestU32(addr, value);
    if constexpr (sizeof(T) == 8) WriteGuestU64(addr, value);
}

template <typename T>
[[gnu::always_inline]] inline T LoadScalar(uint32_t addr) {
    if (!FastPageOk(addr, sizeof(T), 1u)) [[unlikely]]
        return LoadScalarFallback<T>(addr);
    T value;
    std::memcpy(&value, g_fastMemBase + addr, sizeof(T));
    return SwapScalar(value);
}

template <typename T>
[[gnu::always_inline]] inline void StoreScalar(uint32_t addr, T value) {
    if (!FastPageOk(addr, sizeof(T), 2u)) [[unlikely]] {
        StoreScalarFallback(addr, value);
        return;
    }
    const T bigEndian = SwapScalar(value);
    std::memcpy(g_fastMemBase + addr, &bigEndian, sizeof(T));
}

}

#define PPC_LOAD_U8(x) mcla::native::recomp::LoadScalar<uint8_t>(x)
#define PPC_LOAD_U16(x) mcla::native::recomp::LoadScalar<uint16_t>(x)
#define PPC_LOAD_U32(x) mcla::native::recomp::LoadScalar<uint32_t>(x)
#define PPC_LOAD_U64(x) mcla::native::recomp::LoadScalar<uint64_t>(x)
#define PPC_STORE_U8(x, y) mcla::native::recomp::StoreScalar<uint8_t>((x), (y))
#define PPC_STORE_U16(x, y) mcla::native::recomp::StoreScalar<uint16_t>((x), (y))
#define PPC_STORE_U32(x, y) mcla::native::recomp::StoreScalar<uint32_t>((x), (y))
#define PPC_STORE_U64(x, y) mcla::native::recomp::StoreScalar<uint64_t>((x), (y))
