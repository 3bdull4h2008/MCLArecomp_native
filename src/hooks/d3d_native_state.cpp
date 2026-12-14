#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "cpu/ppc_context.h"
#include "guest_memory.h"
#include "logging.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace {

using mcla::native::ReadGuestU8;
using mcla::native::ReadGuestU16;
using mcla::native::ReadGuestU32;
using mcla::native::ReadGuestU64;

bool EnvOn(const char *name, bool fallback = false) {
  const char *value = std::getenv(name);
  return value && value[0] ? value[0] == '1' : fallback;
}
const bool g_nativeD3d = EnvOn("MCLA_NATIVE_D3D", true);
const bool g_nativeD3dVerify = EnvOn("MCLA_NATIVE_D3D_VERIFY");
inline bool NativeD3dOn() { return g_nativeD3d; }
inline bool NativeD3dVerify() { return g_nativeD3dVerify; }

struct JEntry { uint32_t addr; uint32_t len; uint8_t old[8]; };
thread_local std::vector<JEntry> *t_journal = nullptr;
thread_local bool t_abort = false;
enum class ReleasePath { None, Pending, Masked, Packet };
thread_local ReleasePath t_releasePath = ReleasePath::None;
thread_local bool t_samePendingValue = false;

template <bool J> inline void Note(uint32_t a, uint32_t n) {
  if constexpr (J) {
    JEntry e{a, n, {}};
    for (uint32_t i = 0; i < n; ++i) e.old[i] = ReadGuestU8(a + i);
    t_journal->push_back(e);
  }
}
template <bool J> inline void St8(uint32_t a, uint8_t v) { Note<J>(a, 1); mcla::native::WriteGuestU8(a, v); }
template <bool J> inline void St32(uint32_t a, uint32_t v) { Note<J>(a, 4); mcla::native::WriteGuestU32(a, v); }
template <bool J> inline void St64(uint32_t a, uint64_t v) { Note<J>(a, 8); mcla::native::WriteGuestU64(a, v); }

template <bool J>
bool ReleaseOld(PPCContext &ctx, uint8_t *base, uint32_t dev, uint32_t old, uint32_t sp) {
  if (old == 0u) return true;
  const uint32_t pending = ReadGuestU32(dev + 10908u);
  if (pending != 0u) {
    if constexpr (J) {
      t_releasePath = ReleasePath::Pending;
      t_samePendingValue = ReadGuestU32(old + 8u) == pending;
    }
    St32<J>(old + 8u, pending);
    return true;
  }
  if ((ReadGuestU32(dev + 10912u) & ReadGuestU32(old)) == 0u) {
    if constexpr (J) t_releasePath = ReleasePath::Masked;
    return true;
  }
  uint32_t rec = ReadGuestU32(dev + 13524u);
  if (rec >= ReadGuestU32(dev + 13528u)) {
    if constexpr (J) { t_abort = true; return false; }
    const uint64_t r1 = ctx.r1.u64;
    ctx.r1.u32 = sp;
    ctx.r3.u64 = dev;
    sub_8241A630(ctx, base);
    ctx.r1.u64 = r1;
    rec = ctx.r3.u32;
  }
  if constexpr (J) t_releasePath = ReleasePath::Packet;
  const uint32_t w = ((old >> 2) | (ReadGuestU32(sp + 80u) & 0xC0000000u)) & 0xBFFFFFFFu;
  St32<J>(sp + 84u, 0xFFFFFFFFu);
  St32<J>(sp + 80u, w);
  St64<J>(rec, ReadGuestU64(sp + 80u));
  St32<J>(dev + 13524u, rec + 8u);
  return true;
}

template <bool J>
void NativeSetTexture(PPCContext &ctx, uint8_t *base) {
  const uint32_t dev = ctx.r3.u32, s = ctx.r4.u32, tex = ctx.r5.u32;
  const uint32_t sp = ctx.r1.u32 - 192u;
  St32<J>(sp, ctx.r1.u32);
  const uint32_t slot = dev + ((s + 3136u) << 2);
  const uint32_t old = ReadGuestU32(slot);
  if (tex != 0u) {
    const uint32_t t48 = ReadGuestU32(tex + 48u), t32 = ReadGuestU32(tex + 32u), t44 = ReadGuestU32(tex + 44u);
    const uint32_t t28 = ReadGuestU32(tex + 28u), t36 = ReadGuestU32(tex + 36u), t40 = ReadGuestU32(tex + 40u);
    const uint32_t fc = (s + 48u) * 24u + dev;
    const uint32_t f0 = ReadGuestU32(fc), f16 = ReadGuestU32(fc + 16u), f4 = ReadGuestU32(fc + 4u);
    const uint32_t f12 = ReadGuestU32(fc + 12u), f20 = ReadGuestU32(fc + 20u);
    const uint32_t bank48 = ((((t48 >> 20) & 0xFFFu) + 512u) & 0x1000u);
    const uint32_t bank32 = ((((t32 >> 20) & 0xFFFu) + 512u) & 0x1000u);
    const uint32_t ds = dev + s;
    St32<J>(fc + 8u, t36);
    uint32_t w16 = (f16 & 0xFFFFFC03u) | (t44 & 0x3FCu);
    uint32_t maxLod = ReadGuestU8(ds + 11950u);
    St32<J>(fc + 16u, w16);
    St32<J>(fc + 0u, (f0 & 0x3FFC00u) | (t28 & ~0x3FFC00u));
    St32<J>(fc + 4u, (f4 & 0x800u) | ((bank32 + (t32 & 0x1FFFFFFFu)) & ~0x800u));
    St32<J>(fc + 12u, (f12 & 0x7FF80000u) | (t40 & ~0x7FF80000u));
    St32<J>(fc + 20u, (f20 & 0x1FFu) | ((bank48 + (t48 & 0x1FFFFE00u)) & ~0x1FFu));
    const uint32_t a = (t44 >> 2) & 0xFu;
    if (a > maxLod) maxLod = a;
    const uint32_t t44b = ReadGuestU32(tex + 44u);
    w16 = ((maxLod << 2) & 0x3Cu) | (w16 & ~0x3Cu);
    uint32_t minLod = ReadGuestU8(ds + 11976u);
    const uint32_t b = (t44b >> 6) & 0xFu;
    St32<J>(fc + 16u, w16);
    if (b < minLod) minLod = b;
    const uint64_t d24 = ReadGuestU64(dev + 24u);
    w16 = ((minLod << 6) & 0x3C0u) | (w16 & ~0x3C0u);
    St32<J>(fc + 16u, w16);
    St64<J>(dev + 24u, d24 | ctx.r6.u64);
  }
  St32<J>(slot, tex);
  ReleaseOld<J>(ctx, base, dev, old, sp);
}

template <bool J>
void NativeSetStreamSource(PPCContext &ctx, uint8_t *base) {
  const uint32_t dev = ctx.r3.u32, s = ctx.r4.u32, vb = ctx.r5.u32, off = ctx.r6.u32, stride = ctx.r7.u32;
  const uint32_t sp = ctx.r1.u32 - 144u;
  St32<J>(sp, ctx.r1.u32);
  if (vb != 0u) {
    const uint32_t addr = ReadGuestU32(vb + 24u) + off;
    const uint32_t size = ReadGuestU32(vb + 28u);
    const uint32_t k = 17u - s;
    const uint32_t bank = ((((addr >> 20) & 0xFFFu) + 512u) & 0x1000u);
    St32<J>(((k + 222u) << 3) + dev, bank + (addr & 0x1FFFFFFFu));
    St32<J>((k << 3) + dev + 1780u, size - off);
    St64<J>(dev + 24u, ReadGuestU64(dev + 24u) | ctx.r8.u64);
  }
  const uint32_t slot = dev + ((s + 3115u) << 2);
  const uint32_t old = ReadGuestU32(slot);
  if (!ReleaseOld<J>(ctx, base, dev, old, sp)) return;
  const uint32_t ds = dev + s;
  St32<J>(slot, vb);
  const uint32_t q = stride >> 2;
  St8<J>(ds + 12528u, static_cast<uint8_t>(q & 0xFFu));
  if (q != 0u && q != ReadGuestU8(ds + 11832u))
    St64<J>(dev + 16u, ReadGuestU64(dev + 16u) | 0x80000ull);
}

template <bool J>
void NativeSetIndices(PPCContext &ctx, uint8_t *base) {
  const uint32_t dev = ctx.r3.u32, ib = ctx.r4.u32;
  const uint32_t sp = ctx.r1.u32 - 128u;
  St32<J>(sp, ctx.r1.u32);
  if (!ReleaseOld<J>(ctx, base, dev, ReadGuestU32(dev + 12436u), sp)) return;
  St32<J>(dev + 12436u, ib);
}

template <bool J>
void GuestCopy(PPCContext &ctx, uint8_t *base, uint32_t dst, uint32_t src, uint32_t len, uint32_t sp) {
  if constexpr (J) {
    for (uint32_t i = 0; i < len; ++i) St8<J>(dst + i, ReadGuestU8(src + i));
  } else {
    const uint64_t r1 = ctx.r1.u64;
    ctx.r1.u32 = sp;
    ctx.r3.u64 = dst;
    ctx.r4.u64 = src;
    ctx.r5.u64 = len;
    sub_823DA950(ctx, base);
    ctx.r1.u64 = r1;
  }
}

template <bool J>
void NativeSetPixelShader(PPCContext &ctx, uint8_t *base) {
  const uint32_t dev = ctx.r3.u32, ps = ctx.r4.u32;
  const uint32_t sp = ctx.r1.u32 - 128u;
  St32<J>(sp, ctx.r1.u32);
  if (!ReleaseOld<J>(ctx, base, dev, ReadGuestU32(dev + 12692u), sp)) return;
  St32<J>(dev + 12692u, ps);
  uint64_t d16 = ReadGuestU64(dev + 16u) | 0x100000ull;
  St64<J>(dev + 16u, d16);
  d16 |= 0x20000ull;
  St64<J>(dev + 16u, d16);
  if (ps == 0u) return;
  const uint32_t n = ReadGuestU32(ps + 60u);
  if (n == 0u) return;
  const uint32_t p = n + ps + 40u;
  St64<J>(dev + 8u, ReadGuestU64(dev + 8u) & ~ReadGuestU64(p));
  if (ReadGuestU64(p + 8u) != 0u) St64<J>(dev + 32u, ReadGuestU64(dev + 32u) | (1ull << 56));
  const uint32_t fc = dev + 1152u;
  uint32_t cur = p + 20u;
  const uint32_t end = ReadGuestU32(p + 16u) + cur;
  if (!(cur < end)) return;
  do {
    const uint32_t h = ReadGuestU16(cur + 2u);
    cur += 4u;
    if (h == 0u) break;
    cur += 4u;
  } while (cur < end);
  if (!(cur < end)) return;
  while (true) {
    const uint32_t h = ReadGuestU16(cur + 2u), lo = ReadGuestU16(cur);
    cur += 4u;
    if (h == 0u) break;
    const uint32_t len = h << 2;
    GuestCopy<J>(ctx, base, lo + fc, cur, len, sp);
    cur += len;
    if (!(cur < end)) break;
  }
  while (cur < end) {
    uint32_t c = ReadGuestU16(cur + 2u);
    const uint32_t lo = ReadGuestU16(cur);
    cur += 4u;
    if (c == 0u) return;
    uint32_t w = lo + fc;
    do {
      const uint32_t v = ReadGuestU32(w), andM = ReadGuestU32(cur), orM = ReadGuestU32(cur + 4u);
      c = (c + 0xFFFEu) & 0xFFFFu;
      cur += 8u;
      St32<J>(w, (v & andM) | orM);
      w += 4u;
    } while (c != 0u);
  }
}

template <bool J>
uint64_t AddRefAt(uint8_t *base, uint32_t obj, uint32_t r1, uint32_t lr) {
  St32<J>(r1 - 8u, lr);
  St64<J>(r1 - 16u, 0ull);
  St32<J>(r1 - 96u, r1);
  const uint32_t a = obj + 4u;
  uint32_t *const p = reinterpret_cast<uint32_t *>(base + a);
  uint32_t raw;
  if constexpr (J) {
    Note<J>(a, 4);
    raw = *p;
    *p = __builtin_bswap32(__builtin_bswap32(raw) + 1u);
  } else {
    do raw = *reinterpret_cast<volatile uint32_t *>(p);
    while (!__sync_bool_compare_and_swap(p, raw, __builtin_bswap32(__builtin_bswap32(raw) + 1u)));
  }
  const uint64_t n = static_cast<uint64_t>(__builtin_bswap32(raw)) + 1u;
  if (static_cast<uint32_t>(n) == 1u) {
    const uint32_t w = ReadGuestU32(obj);
    if ((w & 0xFu) == 4u && (w & 0x40000000u) != 0u)
      (void)AddRefAt<J>(base, ReadGuestU32(obj + 24u), r1 - 96u, 0x824221BCu);
  }
  return n;
}

template <bool J>
void NativeAddRef(PPCContext &ctx, uint8_t *base) {
  ctx.r3.u64 = AddRefAt<J>(base, ctx.r3.u32, ctx.r1.u32, static_cast<uint32_t>(ctx.lr));
}

template <bool J>
void NativeSetConstF(PPCContext &ctx, uint32_t regBias, uint32_t dirtyOff) {
  const uint32_t dev = ctx.r3.u32, src = ctx.r5.u32, count = ctx.r6.u32;
  const uint32_t dst = dev + ((ctx.r4.u32 + regBias) << 4);
  const uint32_t len = count << 4;
  if constexpr (J) {
    for (uint32_t i = 0; i < len; ++i) St8<J>(dst + i, ReadGuestU8(src + i));
  } else {
    const uint8_t *sp = len ? mcla::native::FastMemPtr(src, len) : nullptr;
    uint8_t *dp = len ? mcla::native::FastStorePtr(dst, len) : nullptr;
    if (sp && dp && count <= 0x1000u) {
      std::memmove(dp, sp, len);
    } else {
      for (uint32_t i = 0; i < count; ++i) {
        const uint64_t a = ReadGuestU64(src + 16u * i), b = ReadGuestU64(src + 16u * i + 8u);
        mcla::native::WriteGuestU64(dst + 16u * i, a);
        mcla::native::WriteGuestU64(dst + 16u * i + 8u, b);
      }
    }
  }
  St64<J>(dev + dirtyOff, ReadGuestU64(dev + dirtyOff) | ctx.r7.u64);
}
template <bool J> void NativeSetVsConstF(PPCContext &ctx, uint8_t *) { NativeSetConstF<J>(ctx, 120u, 0u); }
template <bool J> void NativeSetPsConstF(PPCContext &ctx, uint8_t *) { NativeSetConstF<J>(ctx, 376u, 8u); }

struct Stats {
  const char *name;
  std::atomic<uint64_t> checked{0}, mismatch{0}, skipped{0};
  std::atomic<uint64_t> pendingReleases{0}, samePendingValues{0}, maskedReleases{0}, releasePackets{0};
};
Stats s_tex{"SetTexture"}, s_sss{"SetStreamSource"}, s_idx{"SetIndices"}, s_ps{"SetPixelShader"}, s_ref{"AddRef"};
Stats s_vsc{"SetVSConstF"}, s_psc{"SetPSConstF"};

struct Range { uint32_t a, n; };

void ReadBytes(uint32_t a, uint32_t n, uint8_t *out) {
  uint32_t i = 0;
  while (i < n) {
    const uint32_t cur = a + i;
    const uint32_t chunk = std::min<uint32_t>(n - i, 0x10000u - (cur & 0xFFFFu));
    if (mcla::native::FastPageOk(cur, chunk, 1u)) {
      std::memcpy(out + i, mcla::native::g_fastMemBase + cur, chunk);
    } else {
      for (uint32_t k = 0; k < chunk; ++k) out[i + k] = ReadGuestU8(cur + k);
    }
    i += chunk;
  }
}

template <class Nat, class Orig>
void VerifyRun(Stats &st, PPCContext &ctx, uint8_t *base, std::initializer_list<Range> fixed, bool cmpR3, Nat nat, Orig orig) {
  std::vector<JEntry> journal;
  PPCContext nctx = ctx;
  t_journal = &journal;
  t_abort = false;
  t_releasePath = ReleasePath::None;
  t_samePendingValue = false;
  nat(nctx, base);
  t_journal = nullptr;
  const ReleasePath releasePath = t_releasePath;
  const bool samePendingValue = t_samePendingValue;
  std::vector<Range> ranges;
  std::vector<uint8_t> expected;
  if (!t_abort) {
    for (Range range : fixed)
      if (range.n != 0) ranges.push_back(range);
    for (const JEntry &e : journal) ranges.push_back({e.addr, e.len});
    std::sort(ranges.begin(), ranges.end(), [](Range a, Range b) { return a.a < b.a; });
    size_t count = 0;
    for (Range range : ranges) {
      if (count != 0) {
        Range &last = ranges[count - 1];
        const uint64_t lastEnd = uint64_t{last.a} + last.n;
        if (range.a <= lastEnd) {
          last.n = static_cast<uint32_t>(std::max(lastEnd, uint64_t{range.a} + range.n) - last.a);
          continue;
        }
      }
      ranges[count++] = range;
    }
    ranges.resize(count);
    for (Range range : ranges) {
      const size_t offset = expected.size();
      expected.resize(offset + range.n);
      ReadBytes(range.a, range.n, expected.data() + offset);
    }
  }
  for (auto it = journal.rbegin(); it != journal.rend(); ++it)
    for (uint32_t i = 0; i < it->len; ++i) mcla::native::WriteGuestU8(it->addr + i, it->old[i]);
  if (t_abort) {
    t_abort = false;
    orig(ctx, base);
    st.skipped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  orig(ctx, base);
  uint32_t badBytes = 0, firstAddr = 0;
  uint8_t firstOrig = 0, firstNat = 0;
  std::vector<uint8_t> post;
  size_t offset = 0;
  for (Range rg : ranges) {
    const uint8_t *exp = expected.data() + offset;
    post.resize(rg.n);
    ReadBytes(rg.a, rg.n, post.data());
    offset += rg.n;
    if (std::memcmp(post.data(), exp, rg.n) == 0) continue;
    for (uint32_t i = 0; i < rg.n; ++i) {
      if (post[i] != exp[i]) {
        if (badBytes == 0) { firstAddr = rg.a + i; firstOrig = post[i]; firstNat = exp[i]; }
        ++badBytes;
      }
    }
  }
  const bool r3Bad = cmpR3 && nctx.r3.u64 != ctx.r3.u64;
  const bool r1Bad = nctx.r1.u64 != ctx.r1.u64;
  const uint64_t n = st.checked.fetch_add(1, std::memory_order_relaxed) + 1;
  if (releasePath == ReleasePath::Pending) st.pendingReleases.fetch_add(1, std::memory_order_relaxed);
  if (samePendingValue) st.samePendingValues.fetch_add(1, std::memory_order_relaxed);
  if (releasePath == ReleasePath::Masked) st.maskedReleases.fetch_add(1, std::memory_order_relaxed);
  if (releasePath == ReleasePath::Packet) st.releasePackets.fetch_add(1, std::memory_order_relaxed);
  if (badBytes != 0 || r3Bad || r1Bad) {
    const uint64_t m = st.mismatch.fetch_add(1, std::memory_order_relaxed) + 1;
    if (m <= 32 || m % 1000 == 0) {
      if (badBytes != 0)
        MCLA_LOG_WARN("NATIVE-D3D-MISMATCH fn={} off={:08X} orig={:02X} native={:02X} bytes={} #{}", st.name, firstAddr, firstOrig, firstNat, badBytes, m);
      if (r3Bad || r1Bad)
        MCLA_LOG_WARN("NATIVE-D3D-MISMATCH fn={} off=r3/r1 orig={:X}/{:X} native={:X}/{:X} #{}", st.name, ctx.r3.u64, ctx.r1.u64, nctx.r3.u64, nctx.r1.u64, m);
    }
  }
  if (n == 1 || n == 100 || n == 1000 || n == 10000 || n % 100000 == 0)
    MCLA_LOG_WARN("NATIVE-D3D-VERIFY fn={} checked={} mismatch={} skipped={} pendingReleases={} samePendingValues={} maskedReleases={} releasePackets={}", st.name, n,
                  st.mismatch.load(std::memory_order_relaxed), st.skipped.load(std::memory_order_relaxed),
                  st.pendingReleases.load(std::memory_order_relaxed), st.samePendingValues.load(std::memory_order_relaxed),
                  st.maskedReleases.load(std::memory_order_relaxed),
                  st.releasePackets.load(std::memory_order_relaxed));
}

constexpr uint32_t kStackWin = 1024u;

Range ObjRange(uint32_t a, uint32_t n) { return {a, a != 0u ? n : 0u}; }

}

PPC_FUNC_IMPL(__imp__sub_82410F88);
PPC_FUNC(sub_82410F88) {
  if (!NativeD3dOn()) { __imp__sub_82410F88(ctx, base); return; }
  if (NativeD3dVerify()) {
    const uint32_t dev = ctx.r3.u32, sampler = ctx.r4.u32;
    VerifyRun(s_tex, ctx, base,
              {{ctx.r1.u32 - kStackWin, kStackWin}, {dev + 24u, 8u}, {dev + (sampler + 48u) * 24u, 24u},
               {dev + (sampler + 3136u) * 4u, 4u}, {dev + 13524u, 4u}},
              false, NativeSetTexture<true>, __imp__sub_82410F88);
    return;
  }
  NativeSetTexture<false>(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82415DC8);
PPC_FUNC(sub_82415DC8) {
  if (!NativeD3dOn()) { __imp__sub_82415DC8(ctx, base); return; }
  if (NativeD3dVerify()) {
    const uint32_t dev = ctx.r3.u32, stream = ctx.r4.u32;
    VerifyRun(s_sss, ctx, base,
              {{ctx.r1.u32 - kStackWin, kStackWin}, {dev + 16u, 16u}, {dev + (239u - stream) * 8u, 8u},
               {dev + (stream + 3115u) * 4u, 4u}, {dev + stream + 12528u, 1u}, {dev + 13524u, 4u}},
              false, NativeSetStreamSource<true>, __imp__sub_82415DC8);
    return;
  }
  NativeSetStreamSource<false>(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82415EE8);
PPC_FUNC(sub_82415EE8) {
  if (!NativeD3dOn()) { __imp__sub_82415EE8(ctx, base); return; }
  if (NativeD3dVerify()) {
    const uint32_t dev = ctx.r3.u32;
    VerifyRun(s_idx, ctx, base,
              {{ctx.r1.u32 - kStackWin, kStackWin}, {dev + 12436u, 4u}, {dev + 13524u, 4u}},
              false, NativeSetIndices<true>, __imp__sub_82415EE8);
    return;
  }
  NativeSetIndices<false>(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_824179B8);
PPC_FUNC(sub_824179B8) {
  if (!NativeD3dOn()) { __imp__sub_824179B8(ctx, base); return; }
  if (NativeD3dVerify()) {
    const uint32_t dev = ctx.r3.u32;
    VerifyRun(s_ps, ctx, base,
              {{ctx.r1.u32 - kStackWin, kStackWin}, {dev + 8u, 16u}, {dev + 32u, 8u},
               {dev + 12692u, 4u}, {dev + 13524u, 4u}},
              false, NativeSetPixelShader<true>, __imp__sub_824179B8);
    return;
  }
  NativeSetPixelShader<false>(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82422160);
PPC_FUNC(sub_82422160) {
  if (!NativeD3dOn()) { __imp__sub_82422160(ctx, base); return; }
  if (NativeD3dVerify()) {
    VerifyRun(s_ref, ctx, base, {{ctx.r1.u32 - kStackWin, kStackWin}, ObjRange(ctx.r3.u32, 8u)}, true, NativeAddRef<true>, __imp__sub_82422160);
    return;
  }
  NativeAddRef<false>(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82417678);
PPC_FUNC(sub_82417678) {
  if (!NativeD3dOn()) { __imp__sub_82417678(ctx, base); return; }
  if (NativeD3dVerify()) {
    const uint32_t dev = ctx.r3.u32;
    VerifyRun(s_vsc, ctx, base,
              {{dev + ((ctx.r4.u32 + 120u) << 4), ctx.r6.u32 << 4}, {dev, 8u}},
              false, NativeSetVsConstF<true>, __imp__sub_82417678);
    return;
  }
  NativeSetVsConstF<false>(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82417758);
PPC_FUNC(sub_82417758) {
  if (!NativeD3dOn()) { __imp__sub_82417758(ctx, base); return; }
  if (NativeD3dVerify()) {
    const uint32_t dev = ctx.r3.u32;
    VerifyRun(s_psc, ctx, base,
              {{dev + ((ctx.r4.u32 + 376u) << 4), ctx.r6.u32 << 4}, {dev + 8u, 8u}},
              false, NativeSetPsConstF<true>, __imp__sub_82417758);
    return;
  }
  NativeSetPsConstF<false>(ctx, base);
}
