#pragma once
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include "common/logging.h"

namespace mcla::trace {

inline const bool g_enabled = [] {
    const char* e = std::getenv("MCLA_FN_TRACE");
    return e != nullptr && e[0] == '1';
}();
inline bool enabled() { return g_enabled; }

inline void fire(const char* tag, std::atomic<uint32_t>& n) {
    const uint32_t c = n.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (c <= 3u || (c % 4096u) == 0u) MCLA_LOG_WARN("FN-FIRE {} #{}", tag, c);
}

}

#define FN_FIRE(tag)                                                        \
    do {                                                                    \
        static std::atomic<uint32_t> s_fnFireCount{0};                      \
        if (::mcla::trace::enabled()) ::mcla::trace::fire(tag, s_fnFireCount); \
    } while (0)
