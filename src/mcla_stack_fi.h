#pragma once

#include "guest_memory.h"
#include <atomic>
#include <cstring>

namespace mcla::native {
extern std::atomic<uint64_t> g_stackSlowCount;
}

namespace mcla::native::stk {

template <typename T>
[[gnu::always_inline]] inline T Swap(T v) {
    if constexpr (sizeof(T) == 1) return v;
    if constexpr (sizeof(T) == 2) return __builtin_bswap16(v);
    if constexpr (sizeof(T) == 4) return __builtin_bswap32(v);
    if constexpr (sizeof(T) == 8) return __builtin_bswap64(v);
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
}

template <typename T>
[[gnu::always_inline]] inline T Load(uint8_t* base, uint32_t a) {
#if defined(MCLA_STACK_VERIFY)
    (void)base;
    if (!FastPageOk(a, sizeof(T), 1u)) [[unlikely]] g_stackSlowCount.fetch_add(1, std::memory_order_relaxed);
    if constexpr (sizeof(T) == 1) return ReadGuestU8(a);
    if constexpr (sizeof(T) == 2) return ReadGuestU16(a);
    if constexpr (sizeof(T) == 4) return ReadGuestU32(a);
    if constexpr (sizeof(T) == 8) return ReadGuestU64(a);
#else
    T v;
    std::memcpy(&v, base + a, sizeof(T));
    return Swap(v);
#endif
}

template <typename T>
[[gnu::always_inline]] inline void Store(uint8_t* base, uint32_t a, T v) {
#if defined(MCLA_STACK_VERIFY)
    (void)base;
    if (!FastPageOk(a, sizeof(T), 2u)) [[unlikely]] g_stackSlowCount.fetch_add(1, std::memory_order_relaxed);
    if constexpr (sizeof(T) == 1) WriteGuestU8(a, v);
    if constexpr (sizeof(T) == 2) WriteGuestU16(a, v);
    if constexpr (sizeof(T) == 4) WriteGuestU32(a, v);
    if constexpr (sizeof(T) == 8) WriteGuestU64(a, v);
#else
    const T be = Swap(v);
    std::memcpy(base + a, &be, sizeof(T));
#endif
}

}

#define MCLA_STK_LOAD_U8(x) mcla::native::stk::Load<uint8_t>(base, (uint32_t)(x))
#define MCLA_STK_LOAD_U16(x) mcla::native::stk::Load<uint16_t>(base, (uint32_t)(x))
#define MCLA_STK_LOAD_U32(x) mcla::native::stk::Load<uint32_t>(base, (uint32_t)(x))
#define MCLA_STK_LOAD_U64(x) mcla::native::stk::Load<uint64_t>(base, (uint32_t)(x))
#define MCLA_STK_STORE_U8(x, y) mcla::native::stk::Store<uint8_t>(base, (uint32_t)(x), (uint8_t)(y))
#define MCLA_STK_STORE_U16(x, y) mcla::native::stk::Store<uint16_t>(base, (uint32_t)(x), (uint16_t)(y))
#define MCLA_STK_STORE_U32(x, y) mcla::native::stk::Store<uint32_t>(base, (uint32_t)(x), (uint32_t)(y))
#define MCLA_STK_STORE_U64(x, y) mcla::native::stk::Store<uint64_t>(base, (uint32_t)(x), (uint64_t)(y))
