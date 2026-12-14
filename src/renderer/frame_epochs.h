#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mcla::native {

struct FrameEpochState {
    uint64_t frameSeq = 0;
    std::atomic<uint64_t> rtPassSeq{1};
    uint64_t srvTableSeq = 1;
    uint64_t rootSigSeq = 1;
    uint64_t srvEpochWraps = 0;

    uint64_t BeginFrame() {
        return ++frameSeq;
    }

    uint64_t AdvanceRtPass() {
        return rtPassSeq.fetch_add(1, std::memory_order_release) + 1;
    }

    uint64_t AdvanceSrvTable() {
        ++srvTableSeq;
        if (srvTableSeq == 0) {
            srvTableSeq = 1;
            ++srvEpochWraps;
        }
        return srvTableSeq;
    }

    uint64_t AdvanceRootSig() {
        return ++rootSigSeq;
    }
};

struct CacheHealthSnapshot {
    double texBindHitPct = 0.0;
    std::size_t texCacheEntries = 0;
    uint64_t texCacheResMb = 0;
    uint64_t texCacheEvicts = 0;
    uint64_t srvEpochWraps = 0;
    uint64_t dxilCacheHits = 0;
    uint64_t psoCompiles = 0;
    std::size_t resolvedCount = 0;
};

}
