#include "o1heap.h"
#include <assert.h>
#include <limits.h>

#ifdef O1HEAP_CONFIG_HEADER
#    include O1HEAP_CONFIG_HEADER
#endif

#ifndef O1HEAP_ASSERT

#    define O1HEAP_ASSERT(x) assert(x)
#endif

#ifndef O1HEAP_USE_INTRINSICS
#    define O1HEAP_USE_INTRINSICS 1
#endif

#if O1HEAP_USE_INTRINSICS && !defined(O1HEAP_LIKELY)
#    if defined(__GNUC__) || defined(__clang__) || defined(__CC_ARM)

#        define O1HEAP_LIKELY(x) __builtin_expect((x), 1)
#    endif
#endif
#ifndef O1HEAP_LIKELY
#    define O1HEAP_LIKELY(x) x
#endif

#ifndef O1HEAP_UNLIKELY
#    if defined(__GNUC__) || defined(__clang__) || defined(__CC_ARM)

#        define O1HEAP_UNLIKELY(x) __builtin_expect((x), 0)
#    else
#        define O1HEAP_UNLIKELY(x) x
#    endif
#endif

#ifndef O1HEAP_PRIVATE
#    define O1HEAP_PRIVATE static inline
#endif

#if O1HEAP_USE_INTRINSICS && !defined(O1HEAP_CLZ)
#    if defined(__GNUC__) || defined(__clang__) || defined(__CC_ARM)
#        if SIZE_MAX == 0xFFFFFFFFFFFFFFFF
#            define O1HEAP_CLZ __builtin_clzll
#        else
#            define O1HEAP_CLZ __builtin_clzl
#        endif
#    endif
#endif
#ifndef O1HEAP_CLZ
O1HEAP_PRIVATE uint_fast8_t O1HEAP_CLZ(const size_t x)
{
    O1HEAP_ASSERT(x > 0);
    size_t       t = ((size_t)1U) << ((sizeof(size_t) * CHAR_BIT) - 1U);
    uint_fast8_t r = 0;
    while ((x & t) == 0)
    {
        t >>= 1U;
        r++;
    }
    return r;
}
#endif

#if __STDC_VERSION__ < 201112L

#    define static_assert(x, ...) typedef char _static_assert_gl(_static_assertion_, __LINE__)[(x) ? 1 : -1]
#    define _static_assert_gl(a, b) _static_assert_gl_impl(a, b)

#    define _static_assert_gl_impl(a, b) a##b
#endif

#define FRAGMENT_SIZE_MIN (O1HEAP_ALIGNMENT * 2U)

#define FRAGMENT_SIZE_MAX ((SIZE_MAX >> 1U) + 1U)

#define NUM_BINS_MAX (sizeof(size_t) * CHAR_BIT)

#define O1HEAP_GRANULAR_MAX_HOPS (4096U)

static_assert((O1HEAP_ALIGNMENT& (O1HEAP_ALIGNMENT - 1U)) == 0U, "Not a power of 2");
static_assert((FRAGMENT_SIZE_MIN& (FRAGMENT_SIZE_MIN - 1U)) == 0U, "Not a power of 2");
static_assert((FRAGMENT_SIZE_MAX& (FRAGMENT_SIZE_MAX - 1U)) == 0U, "Not a power of 2");

typedef struct Fragment Fragment;

typedef struct FragmentHeader
{
    Fragment* next;
    Fragment* prev;
    size_t    size;
    bool      used;
} FragmentHeader;
static_assert(sizeof(FragmentHeader) <= O1HEAP_ALIGNMENT, "Memory layout error");

struct Fragment
{
    FragmentHeader header;

    Fragment* next_free;
    Fragment* prev_free;
};
static_assert(sizeof(Fragment) <= FRAGMENT_SIZE_MIN, "Memory layout error");

struct O1HeapInstance
{
    Fragment* bins[NUM_BINS_MAX];
    size_t    nonempty_bin_mask;

    O1HeapDiagnostics diagnostics;
};

#define INSTANCE_SIZE_PADDED ((sizeof(O1HeapInstance) + O1HEAP_ALIGNMENT - 1U) & ~(O1HEAP_ALIGNMENT - 1U))

static_assert(INSTANCE_SIZE_PADDED >= sizeof(O1HeapInstance), "Invalid instance footprint computation");
static_assert((INSTANCE_SIZE_PADDED% O1HEAP_ALIGNMENT) == 0U, "Invalid instance footprint computation");

static_assert(INSTANCE_SIZE_PADDED == 0x240U,
              "The host reads this instance at hardcoded offsets (mask +0x200, capacity +0x208). "
              "Changing the instance size past 0x240 moves them; update the host offsets too.");

O1HEAP_PRIVATE uint_fast8_t log2Floor(const size_t x)
{
    O1HEAP_ASSERT(x > 0);

    return (uint_fast8_t)(((sizeof(x) * CHAR_BIT) - 1U) - ((uint_fast8_t)O1HEAP_CLZ(x)));
}

O1HEAP_PRIVATE uint_fast8_t log2Ceil(const size_t x)
{

    return (x <= 1U) ? 0U : (uint_fast8_t)((sizeof(x) * CHAR_BIT) - ((uint_fast8_t)O1HEAP_CLZ(x - 1U)));
}

O1HEAP_PRIVATE size_t pow2(const uint_fast8_t power)
{
    return ((size_t)1U) << power;
}

O1HEAP_PRIVATE size_t roundUpToPowerOf2(const size_t x)
{
    O1HEAP_ASSERT(x >= 2U);

    return ((size_t)1U) << ((sizeof(x) * CHAR_BIT) - ((uint_fast8_t)O1HEAP_CLZ(x - 1U)));
}

O1HEAP_PRIVATE void interlink(Fragment* const left, Fragment* const right)
{
    if (O1HEAP_LIKELY(left != NULL))
    {
        left->header.next = right;
    }
    if (O1HEAP_LIKELY(right != NULL))
    {
        right->header.prev = left;
    }
}

O1HEAP_PRIVATE void rebin(O1HeapInstance* const handle, Fragment* const fragment)
{
    O1HEAP_ASSERT(handle != NULL);
    O1HEAP_ASSERT(fragment != NULL);
    O1HEAP_ASSERT(fragment->header.size >= FRAGMENT_SIZE_MIN);
    O1HEAP_ASSERT((fragment->header.size % FRAGMENT_SIZE_MIN) == 0U);
    const uint_fast8_t idx = log2Floor(fragment->header.size / FRAGMENT_SIZE_MIN);
    O1HEAP_ASSERT(idx < NUM_BINS_MAX);

    fragment->next_free = handle->bins[idx];
    fragment->prev_free = NULL;
    if (O1HEAP_LIKELY(handle->bins[idx] != NULL))
    {
        handle->bins[idx]->prev_free = fragment;
    }
    handle->bins[idx] = fragment;
    handle->nonempty_bin_mask |= pow2(idx);
}

O1HEAP_PRIVATE void unbin(O1HeapInstance* const handle, const Fragment* const fragment)
{
    O1HEAP_ASSERT(handle != NULL);
    O1HEAP_ASSERT(fragment != NULL);
    O1HEAP_ASSERT(fragment->header.size >= FRAGMENT_SIZE_MIN);
    O1HEAP_ASSERT((fragment->header.size % FRAGMENT_SIZE_MIN) == 0U);
    const uint_fast8_t idx = log2Floor(fragment->header.size / FRAGMENT_SIZE_MIN);
    O1HEAP_ASSERT(idx < NUM_BINS_MAX);

    if (O1HEAP_LIKELY(fragment->next_free != NULL))
    {
        fragment->next_free->prev_free = fragment->prev_free;
    }
    if (O1HEAP_LIKELY(fragment->prev_free != NULL))
    {
        fragment->prev_free->next_free = fragment->next_free;
    }

    if (O1HEAP_LIKELY(handle->bins[idx] == fragment))
    {
        O1HEAP_ASSERT(fragment->prev_free == NULL);
        handle->bins[idx] = fragment->next_free;
        if (O1HEAP_LIKELY(handle->bins[idx] == NULL))
        {
            handle->nonempty_bin_mask &= ~pow2(idx);
        }
    }
}

O1HeapInstance* o1heapInit(void* const base, const size_t size)
{
    O1HeapInstance* out = NULL;
    if ((base != NULL) && ((((size_t)base) % O1HEAP_ALIGNMENT) == 0U) &&
        (size >= (INSTANCE_SIZE_PADDED + FRAGMENT_SIZE_MIN)))
    {

        O1HEAP_ASSERT(((size_t)base) % sizeof(O1HeapInstance*) == 0U);
        out = (O1HeapInstance*)base;
        out->nonempty_bin_mask = 0U;
        for (size_t i = 0; i < NUM_BINS_MAX; i++)
        {
            out->bins[i] = NULL;
        }

        size_t capacity = size - INSTANCE_SIZE_PADDED;
        if (capacity > FRAGMENT_SIZE_MAX)
        {
            capacity = FRAGMENT_SIZE_MAX;
        }
        while ((capacity % FRAGMENT_SIZE_MIN) != 0)
        {
            O1HEAP_ASSERT(capacity > 0U);
            capacity--;
        }
        O1HEAP_ASSERT((capacity % FRAGMENT_SIZE_MIN) == 0);
        O1HEAP_ASSERT((capacity >= FRAGMENT_SIZE_MIN) && (capacity <= FRAGMENT_SIZE_MAX));

        Fragment* const frag = (Fragment*)(void*)(((char*)base) + INSTANCE_SIZE_PADDED);
        O1HEAP_ASSERT((((size_t)frag) % O1HEAP_ALIGNMENT) == 0U);
        frag->header.next = NULL;
        frag->header.prev = NULL;
        frag->header.size = capacity;
        frag->header.used = false;
        frag->next_free = NULL;
        frag->prev_free = NULL;
        rebin(out, frag);
        O1HEAP_ASSERT(out->nonempty_bin_mask != 0U);

        out->diagnostics.capacity = capacity;
        out->diagnostics.allocated = 0U;
        out->diagnostics.peak_allocated = 0U;
        out->diagnostics.peak_request_size = 0U;
        out->diagnostics.oom_count = 0U;
        out->diagnostics.granular_walk_capped = 0U;
    }
    return out;
}

size_t o1heapInstanceSize(void)
{
    return INSTANCE_SIZE_PADDED;
}

O1HeapInstance* o1heapInitSeparate(void* const instanceMem, void* const base, const size_t size)
{
    O1HeapInstance* out = NULL;
    if ((instanceMem != NULL) && (base != NULL) &&
        ((((size_t)instanceMem) % O1HEAP_ALIGNMENT) == 0U) &&
        ((((size_t)base) % O1HEAP_ALIGNMENT) == 0U) &&
        (size >= FRAGMENT_SIZE_MIN))
    {
        O1HEAP_ASSERT(((size_t)instanceMem) % sizeof(O1HeapInstance*) == 0U);
        out = (O1HeapInstance*)instanceMem;
        out->nonempty_bin_mask = 0U;
        for (size_t i = 0; i < NUM_BINS_MAX; i++)
        {
            out->bins[i] = NULL;
        }

        size_t capacity = size;
        if (capacity > FRAGMENT_SIZE_MAX)
        {
            capacity = FRAGMENT_SIZE_MAX;
        }
        while ((capacity % FRAGMENT_SIZE_MIN) != 0)
        {
            O1HEAP_ASSERT(capacity > 0U);
            capacity--;
        }
        O1HEAP_ASSERT((capacity % FRAGMENT_SIZE_MIN) == 0);
        O1HEAP_ASSERT((capacity >= FRAGMENT_SIZE_MIN) && (capacity <= FRAGMENT_SIZE_MAX));

        Fragment* const frag = (Fragment*)(void*)((char*)base);
        O1HEAP_ASSERT((((size_t)frag) % O1HEAP_ALIGNMENT) == 0U);
        frag->header.next = NULL;
        frag->header.prev = NULL;
        frag->header.size = capacity;
        frag->header.used = false;
        frag->next_free = NULL;
        frag->prev_free = NULL;
        rebin(out, frag);
        O1HEAP_ASSERT(out->nonempty_bin_mask != 0U);

        out->diagnostics.capacity = capacity;
        out->diagnostics.allocated = 0U;
        out->diagnostics.peak_allocated = 0U;
        out->diagnostics.peak_request_size = 0U;
        out->diagnostics.oom_count = 0U;
        out->diagnostics.granular_walk_capped = 0U;
    }
    return out;
}

void* o1heapAllocate(O1HeapInstance* const handle, const size_t amount)
{
    O1HEAP_ASSERT(handle != NULL);
    O1HEAP_ASSERT(handle->diagnostics.capacity <= FRAGMENT_SIZE_MAX);
    void* out = NULL;

    if (O1HEAP_LIKELY((amount > 0U) && (amount <= (handle->diagnostics.capacity - O1HEAP_ALIGNMENT))))
    {

        const size_t fragment_size = roundUpToPowerOf2(amount + O1HEAP_ALIGNMENT);
        O1HEAP_ASSERT(fragment_size <= FRAGMENT_SIZE_MAX);
        O1HEAP_ASSERT(fragment_size >= FRAGMENT_SIZE_MIN);
        O1HEAP_ASSERT(fragment_size >= amount + O1HEAP_ALIGNMENT);
        O1HEAP_ASSERT((fragment_size & (fragment_size - 1U)) == 0U);

        const uint_fast8_t optimal_bin_index = log2Ceil(fragment_size / FRAGMENT_SIZE_MIN);
        O1HEAP_ASSERT(optimal_bin_index < NUM_BINS_MAX);
        const size_t candidate_bin_mask = ~(pow2(optimal_bin_index) - 1U);

        const size_t suitable_bins = handle->nonempty_bin_mask & candidate_bin_mask;
        const size_t smallest_bin_mask = suitable_bins & ~(suitable_bins - 1U);
        if (O1HEAP_LIKELY(smallest_bin_mask != 0))
        {
            O1HEAP_ASSERT((smallest_bin_mask & (smallest_bin_mask - 1U)) == 0U);
            const uint_fast8_t bin_index = log2Floor(smallest_bin_mask);
            O1HEAP_ASSERT(bin_index >= optimal_bin_index);
            O1HEAP_ASSERT(bin_index < NUM_BINS_MAX);

            Fragment* const frag = handle->bins[bin_index];
            O1HEAP_ASSERT(frag != NULL);
            O1HEAP_ASSERT(frag->header.size >= fragment_size);
            O1HEAP_ASSERT((frag->header.size % FRAGMENT_SIZE_MIN) == 0U);
            O1HEAP_ASSERT(!frag->header.used);
            unbin(handle, frag);

            const size_t leftover = frag->header.size - fragment_size;
            frag->header.size = fragment_size;
            O1HEAP_ASSERT(leftover < handle->diagnostics.capacity);
            O1HEAP_ASSERT(leftover % FRAGMENT_SIZE_MIN == 0U);
            if (O1HEAP_LIKELY(leftover >= FRAGMENT_SIZE_MIN))
            {
                Fragment* const new_frag = (Fragment*)(void*)(((char*)frag) + fragment_size);
                O1HEAP_ASSERT(((size_t)new_frag) % O1HEAP_ALIGNMENT == 0U);
                new_frag->header.size = leftover;
                new_frag->header.used = false;
                interlink(new_frag, frag->header.next);
                interlink(frag, new_frag);
                rebin(handle, new_frag);
            }

            O1HEAP_ASSERT((handle->diagnostics.allocated % FRAGMENT_SIZE_MIN) == 0U);
            handle->diagnostics.allocated += fragment_size;
            O1HEAP_ASSERT(handle->diagnostics.allocated <= handle->diagnostics.capacity);
            if (O1HEAP_LIKELY(handle->diagnostics.peak_allocated < handle->diagnostics.allocated))
            {
                handle->diagnostics.peak_allocated = handle->diagnostics.allocated;
            }

            O1HEAP_ASSERT(frag->header.size >= amount + O1HEAP_ALIGNMENT);
            frag->header.used = true;

            out = ((char*)frag) + O1HEAP_ALIGNMENT;
        }
    }

    if (O1HEAP_LIKELY(handle->diagnostics.peak_request_size < amount))
    {
        handle->diagnostics.peak_request_size = amount;
    }
    if (O1HEAP_LIKELY((out == NULL) && (amount > 0U)))
    {
        handle->diagnostics.oom_count++;
    }

    return out;
}

void* o1heapAllocateGranular(O1HeapInstance* const handle, const size_t amount, const size_t granularity)
{
    O1HEAP_ASSERT(handle != NULL);
    O1HEAP_ASSERT(handle->diagnostics.capacity <= FRAGMENT_SIZE_MAX);
    O1HEAP_ASSERT(granularity >= FRAGMENT_SIZE_MIN);
    O1HEAP_ASSERT(granularity <= (SIZE_MAX / 2U));
    void* out = NULL;

    const bool granularity_ok = (granularity >= FRAGMENT_SIZE_MIN) && (granularity <= (SIZE_MAX / 2U)) &&
        ((granularity & (granularity - 1U)) == 0U) && ((granularity % FRAGMENT_SIZE_MIN) == 0U);
    const bool amount_ok = (amount > 0U) && (amount <= (SIZE_MAX - O1HEAP_ALIGNMENT));
    if (O1HEAP_LIKELY(granularity_ok && amount_ok))
    {

        const size_t charge = (((amount + O1HEAP_ALIGNMENT) + granularity - 1U) / granularity) * granularity;

        if (O1HEAP_LIKELY((charge <= handle->diagnostics.capacity) && (charge >= FRAGMENT_SIZE_MIN) &&
                          ((charge % FRAGMENT_SIZE_MIN) == 0U)))
        {

            Fragment* frag = NULL;
            uint32_t   hops = 0U;
            for (uint_fast8_t idx = log2Floor(charge / FRAGMENT_SIZE_MIN);
                 (idx < NUM_BINS_MAX) && (frag == NULL); idx++)
            {
                if ((handle->nonempty_bin_mask & pow2(idx)) == 0U)
                {
                    continue;
                }
                Fragment* f = handle->bins[idx];
                while ((f != NULL) && (f->header.size < charge) && (hops < O1HEAP_GRANULAR_MAX_HOPS))
                {
                    f = f->next_free;
                    hops++;
                }
                if (O1HEAP_LIKELY(f != NULL) && (f->header.size >= charge))
                {
                    frag = f;
                }
            }
            if (O1HEAP_UNLIKELY(hops >= O1HEAP_GRANULAR_MAX_HOPS))
            {

                handle->diagnostics.granular_walk_capped++;
                frag = NULL;
            }

            if (O1HEAP_LIKELY(frag != NULL))
            {
                unbin(handle, frag);

                const size_t leftover = frag->header.size - charge;
                frag->header.size = charge;
                if (O1HEAP_LIKELY(leftover >= FRAGMENT_SIZE_MIN))
                {
                    Fragment* const new_frag = (Fragment*)(void*)(((char*)frag) + charge);
                    new_frag->header.size = leftover;
                    new_frag->header.used = false;
                    interlink(new_frag, frag->header.next);
                    interlink(frag, new_frag);
                    rebin(handle, new_frag);
                }

                handle->diagnostics.allocated += charge;
                if (O1HEAP_LIKELY(handle->diagnostics.peak_allocated < handle->diagnostics.allocated))
                {
                    handle->diagnostics.peak_allocated = handle->diagnostics.allocated;
                }

                frag->header.used = true;

                out = ((char*)frag) + O1HEAP_ALIGNMENT;
            }
        }
    }

    if (O1HEAP_LIKELY(handle->diagnostics.peak_request_size < amount))
    {
        handle->diagnostics.peak_request_size = amount;
    }
    if (O1HEAP_LIKELY((out == NULL) && (amount > 0U)))
    {
        handle->diagnostics.oom_count++;
    }

    return out;
}

void o1heapFree(O1HeapInstance* const handle, void* const pointer)
{
    O1HEAP_ASSERT(handle != NULL);
    O1HEAP_ASSERT(handle->diagnostics.capacity <= FRAGMENT_SIZE_MAX);
    if (O1HEAP_LIKELY(pointer != NULL))
    {
        Fragment* const frag = (Fragment*)(void*)(((char*)pointer) - O1HEAP_ALIGNMENT);

        O1HEAP_ASSERT(((size_t)frag) % sizeof(Fragment*) == 0U);
        O1HEAP_ASSERT(((size_t)frag) >= (((size_t)handle) + INSTANCE_SIZE_PADDED));
        O1HEAP_ASSERT(((size_t)frag) <=
            (((size_t)handle) + INSTANCE_SIZE_PADDED + handle->diagnostics.capacity - FRAGMENT_SIZE_MIN));
        O1HEAP_ASSERT(frag->header.used);
        O1HEAP_ASSERT(((size_t)frag->header.next) % sizeof(Fragment*) == 0U);
        O1HEAP_ASSERT(((size_t)frag->header.prev) % sizeof(Fragment*) == 0U);
        O1HEAP_ASSERT(frag->header.size >= FRAGMENT_SIZE_MIN);
        O1HEAP_ASSERT(frag->header.size <= handle->diagnostics.capacity);
        O1HEAP_ASSERT((frag->header.size % FRAGMENT_SIZE_MIN) == 0U);

        frag->header.used = false;

        O1HEAP_ASSERT(handle->diagnostics.allocated >= frag->header.size);
        handle->diagnostics.allocated -= frag->header.size;

        Fragment* const prev = frag->header.prev;
        Fragment* const next = frag->header.next;
        const bool      join_left = (prev != NULL) && (!prev->header.used);
        const bool      join_right = (next != NULL) && (!next->header.used);
        if (join_left && join_right)
        {
            unbin(handle, prev);
            unbin(handle, next);
            prev->header.size += frag->header.size + next->header.size;
            frag->header.size = 0;
            next->header.size = 0;
            O1HEAP_ASSERT((prev->header.size % FRAGMENT_SIZE_MIN) == 0U);
            interlink(prev, next->header.next);
            rebin(handle, prev);
        }
        else if (join_left)
        {
            unbin(handle, prev);
            prev->header.size += frag->header.size;
            frag->header.size = 0;
            O1HEAP_ASSERT((prev->header.size % FRAGMENT_SIZE_MIN) == 0U);
            interlink(prev, next);
            rebin(handle, prev);
        }
        else if (join_right)
        {
            unbin(handle, next);
            frag->header.size += next->header.size;
            next->header.size = 0;
            O1HEAP_ASSERT((frag->header.size % FRAGMENT_SIZE_MIN) == 0U);
            interlink(frag, next->header.next);
            rebin(handle, frag);
        }
        else
        {
            rebin(handle, frag);
        }
    }
}

bool o1heapDoInvariantsHold(const O1HeapInstance* const handle)
{
    O1HEAP_ASSERT(handle != NULL);
    bool valid = true;

    for (size_t i = 0; i < NUM_BINS_MAX; i++)
    {
        const bool mask_bit_set = (handle->nonempty_bin_mask & pow2((uint_fast8_t)i)) != 0U;
        const bool bin_nonempty = handle->bins[i] != NULL;
        valid = valid && (mask_bit_set == bin_nonempty);
    }

    const O1HeapDiagnostics diag = handle->diagnostics;

    valid = valid && (diag.capacity <= FRAGMENT_SIZE_MAX) && (diag.capacity >= FRAGMENT_SIZE_MIN) &&
        ((diag.capacity % FRAGMENT_SIZE_MIN) == 0U);

    valid = valid && (diag.allocated <= diag.capacity) && ((diag.allocated % FRAGMENT_SIZE_MIN) == 0U) &&
        (diag.peak_allocated <= diag.capacity) && (diag.peak_allocated >= diag.allocated) &&
        ((diag.peak_allocated % FRAGMENT_SIZE_MIN) == 0U);

    valid = valid && ((diag.peak_request_size < diag.capacity) || (diag.oom_count > 0U));
    if (diag.peak_request_size == 0U)
    {
        valid = valid && (diag.peak_allocated == 0U) && (diag.allocated == 0U) && (diag.oom_count == 0U);
    }
    else
    {
        valid = valid &&
            (((diag.peak_request_size + O1HEAP_ALIGNMENT) <= diag.peak_allocated) || (diag.oom_count > 0U));
    }

    return valid;
}

O1HeapDiagnostics o1heapGetDiagnostics(const O1HeapInstance* const handle)
{
    O1HEAP_ASSERT(handle != NULL);
    const O1HeapDiagnostics out = handle->diagnostics;
    return out;
}

void o1heapProbeGranular(const O1HeapInstance* const handle, const size_t amount, const size_t granularity,
                         O1HeapProbeResult* const out)
{
    if (out == NULL)
    {
        return;
    }

    uint8_t* const raw = (uint8_t*)(void*)out;
    for (size_t i = 0; i < sizeof(*out); i++)
    {
        raw[i] = 0U;
    }
    out->found_bin = -1;

    if ((handle == NULL) || (amount == 0U))
    {
        return;
    }
    out->valid = 1U;

    const bool granularity_ok = (granularity >= FRAGMENT_SIZE_MIN) && (granularity <= (SIZE_MAX / 2U)) &&
                                ((granularity & (granularity - 1U)) == 0U) &&
                                ((granularity % FRAGMENT_SIZE_MIN) == 0U);
    const bool amount_ok = (amount <= (SIZE_MAX - O1HEAP_ALIGNMENT));
    out->granularity_ok = (granularity_ok && amount_ok) ? 1U : 0U;
    if (!granularity_ok || !amount_ok)
    {
        return;
    }

    const size_t charge = (((amount + O1HEAP_ALIGNMENT) + granularity - 1U) / granularity) * granularity;
    out->charge = charge;
    const bool charge_ok = (charge <= handle->diagnostics.capacity) && (charge >= FRAGMENT_SIZE_MIN) &&
                           ((charge % FRAGMENT_SIZE_MIN) == 0U);
    out->charge_ok = charge_ok ? 1U : 0U;
    if (!charge_ok)
    {
        return;
    }

    const uint_fast8_t start = log2Floor(charge / FRAGMENT_SIZE_MIN);
    out->start_bin = (uint32_t)start;

    uint32_t bits = 0U;
    for (uint_fast8_t i = start; i < NUM_BINS_MAX; i++)
    {
        if ((handle->nonempty_bin_mask & pow2(i)) != 0U)
        {
            bits++;
        }
    }
    out->bits_at_or_above_start = bits;

    const Fragment* found = NULL;
    uint32_t        hops = 0U;
    for (uint_fast8_t idx = start; (idx < NUM_BINS_MAX) && (found == NULL); idx++)
    {
        if ((handle->nonempty_bin_mask & pow2(idx)) == 0U)
        {
            continue;
        }
        const Fragment* f = handle->bins[idx];
        while ((f != NULL) && (f->header.size < charge) && (hops < O1HEAP_GRANULAR_MAX_HOPS))
        {
            f = f->next_free;
            hops++;
        }
        if ((f != NULL) && (f->header.size >= charge))
        {
            found = f;
            out->found_bin = (int32_t)idx;
            out->found_size = f->header.size;
        }
    }
    out->hops = hops;
    out->cap_would_fire = (hops >= O1HEAP_GRANULAR_MAX_HOPS) ? 1U : 0U;

    for (uint_fast8_t idx = start; (idx < NUM_BINS_MAX) && (out->n_bins < O1HEAP_PROBE_MAX_BINS); idx++)
    {
        if ((handle->nonempty_bin_mask & pow2(idx)) == 0U)
        {
            continue;
        }
        O1HeapProbeBin* const pb = &out->bins[out->n_bins];
        out->n_bins++;
        pb->bin = (uint32_t)idx;
        const Fragment* f = handle->bins[idx];
        if (f == NULL)
        {
            pb->head_null = 1U;
            continue;
        }
        pb->head_size = f->header.size;
        pb->head_used = f->header.used ? 1U : 0U;

        pb->head_addr = (size_t)f;
        pb->head_prev = (size_t)f->header.prev;
        pb->head_next = (size_t)f->next_free;
        pb->min_size = f->header.size;
        pb->max_size = f->header.size;
        uint32_t len = 0U;
        while ((f != NULL) && (len < O1HEAP_PROBE_MAX_LINKS))
        {
            if (f->header.size >= charge)
            {
                pb->n_ge_charge++;
            }
            if (f->header.size < pb->min_size)
            {
                pb->min_size = f->header.size;
            }
            if (f->header.size > pb->max_size)
            {
                pb->max_size = f->header.size;
            }
            f = f->next_free;
            len++;
        }
        pb->list_len = len;
        pb->truncated = (f != NULL) ? 1U : 0U;
    }
}
