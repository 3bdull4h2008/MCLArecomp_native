#pragma once
#include <cstdint>

namespace mcla::kernel
{
    inline constexpr uint32_t kUserHeapArenaVa = 0x00020000u;
    inline constexpr uint32_t kUserHeapArenaEnd =
        0x7FEA0000u;

    inline constexpr uint32_t kPhysArenaBeginVa = 0xA0400000u;

    inline constexpr uint32_t kConsolePhysicalBytes = 0x20000000u;

    inline constexpr uint64_t kGuestWindowTopVa = 0x100000000ull;

    constexpr uint64_t PhysArenaTopVa()
    {
        const uint64_t top = (uint64_t)kPhysArenaBeginVa + (uint64_t)kConsolePhysicalBytes;
        return (top < kGuestWindowTopVa) ? top : kGuestWindowTopVa;
    }

    inline constexpr uint32_t kPhysArenaEndVa = (uint32_t)PhysArenaTopVa();

    constexpr uint32_t PhysArenaSizeBytes()
    {
        return (uint32_t)(PhysArenaTopVa() - (uint64_t)kPhysArenaBeginVa);
    }
    static_assert(PhysArenaSizeBytes() == kConsolePhysicalBytes,
                  "F-640: with the pool bound above the console's 512 MiB the capacity must BE the "
                  "console's 512 MiB. If this ever fires, kPhysArenaBeginVa moved below "
                  "0x20000000 and the extent is clamped by the 4 GiB window, not by the hardware.");
    static_assert(kPhysArenaEndVa == 0xC0400000u,
                  "F-640: the pool's guest extent must be [0xA0400000, 0xC0400000). If the base or "
                  "the constant moved, this is the number to re-derive -- not to delete.");

    inline constexpr uint64_t kPhysPoolCeilingBytes =
        kGuestWindowTopVa - (uint64_t)kPhysArenaBeginVa;
    static_assert(kConsolePhysicalBytes <= kPhysPoolCeilingBytes,
                  "F-644: the pool cannot exceed the flat 4 GiB guest window above its base "
                  "(0x100000000 - kPhysArenaBeginVa). Raise kPhysArenaBeginVa -> 0x80000000 first "
                  "(below the guest-virtual carve's top, 0x80000000) and re-derive this.");
    static_assert(PhysArenaSizeBytes() == kConsolePhysicalBytes,
                  "F-644: the capacity must still BE the requested size, not the window remainder. "
                  "This is the same invariant F-640 asserted; it is repeated here because the lever "
                  "above is where a future editor will be standing.");

    inline constexpr uint32_t kPhysUserPointerSlackBytes = 0x8020u;

}
