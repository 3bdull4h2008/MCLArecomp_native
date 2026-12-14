#ifndef O1HEAP_H_INCLUDED
#define O1HEAP_H_INCLUDED

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define O1HEAP_VERSION_MAJOR 2

#define O1HEAP_ALIGNMENT (sizeof(void*) * 4U)

    typedef struct O1HeapInstance O1HeapInstance;

    typedef struct
    {

        size_t capacity;

        size_t allocated;

        size_t peak_allocated;

        size_t peak_request_size;

        uint64_t oom_count;

        uint64_t granular_walk_capped;
    } O1HeapDiagnostics;

    O1HeapInstance* o1heapInit(void* const base, const size_t size);

    size_t o1heapInstanceSize(void);

    O1HeapInstance* o1heapInitSeparate(void* const instanceMem, void* const base, const size_t size);

    void* o1heapAllocate(O1HeapInstance* const handle, const size_t amount);

    void* o1heapAllocateGranular(O1HeapInstance* const handle, const size_t amount, const size_t granularity);

    void o1heapFree(O1HeapInstance* const handle, void* const pointer);

    bool o1heapDoInvariantsHold(const O1HeapInstance* const handle);

    O1HeapDiagnostics o1heapGetDiagnostics(const O1HeapInstance* const handle);

#define O1HEAP_PROBE_MAX_BINS 4
#define O1HEAP_PROBE_MAX_LINKS 4096U

    typedef struct
    {
        uint32_t bin;
        uint32_t head_null;
        uint32_t head_used;
        uint32_t list_len;
        uint32_t truncated;
        uint32_t n_ge_charge;
        size_t   head_size;
        size_t   min_size;
        size_t   max_size;

        size_t   head_addr;
        size_t   head_prev;
        size_t   head_next;
    } O1HeapProbeBin;

    typedef struct
    {
        size_t   charge;
        uint32_t valid;
        uint32_t granularity_ok;
        uint32_t charge_ok;
        uint32_t start_bin;
        uint32_t bits_at_or_above_start;
        uint32_t hops;
        uint32_t cap_would_fire;
        int32_t  found_bin;
        size_t   found_size;
        uint32_t probe_av;
        uint32_t n_bins;
        O1HeapProbeBin bins[O1HEAP_PROBE_MAX_BINS];
    } O1HeapProbeResult;

    void o1heapProbeGranular(const O1HeapInstance* const handle, const size_t amount,
                             const size_t granularity, O1HeapProbeResult* const out);

#ifdef __cplusplus
}
#endif
#endif
