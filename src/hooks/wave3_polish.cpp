#include "hooks/hooks.h"
#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "cpu/ppc_context.h"
#include "kernel/memory.h"
#include "common/cvar.h"
#include "logging.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

PPC_FUNC_IMPL(__imp__sub_825EE0E0);
PPC_FUNC_IMPL(__imp__sub_825EE970);
PPC_FUNC_IMPL(__imp__sub_822C8118);
PPC_FUNC_IMPL(__imp__sub_825EE428);
PPC_EXTERN_FUNC(sub_8217C088);

namespace {

bool EnvOn(const char *name) {
  const char *e = std::getenv(name);
  return e != nullptr && e[0] == '1';
}

using Clock = std::chrono::steady_clock;

struct RepeatState {
  uint32_t key = 0;
  Clock::time_point started{};
  Clock::time_point nextFire{};
};

std::mutex g_repeatMtx;
std::unordered_map<uint32_t, RepeatState> g_repeat;

constexpr int64_t kRepeatDelayUs = 233000;
constexpr int64_t kRepeatIntervalUs = 200000;

uint32_t RepeatId(uint32_t dest, uint32_t index) {
  return dest ^ (index * 0x9E3779B9u);
}

std::mutex g_movieMtx;
Clock::time_point g_lastMovieAdvance{};
constexpr auto kMoviePeriod = std::chrono::microseconds(33333);

bool ShowPlayStationPrompts() {

  return EnvOn("MCLA_BTN_PROMPTS_PS");
}

}

extern "C" void mcla_ui_repeat_start(PPCRegister &dest, PPCRegister &key) {
  if (!EnvOn("MCLA_UI_REPEAT_FIX")) return;
  const auto now = Clock::now();
  std::lock_guard<std::mutex> lk(g_repeatMtx);
  auto &st = g_repeat[RepeatId(dest.u32, 0u)];
  st.key = key.u32;
  st.started = now;
  st.nextFire = now + std::chrono::microseconds(kRepeatDelayUs);
}

extern "C" void mcla_ui_repeat_gate(PPCRegister &dest, PPCRegister &index,
                                    PPCRegister &key, PPCRegister &cur,
                                    PPCRegister &prev) {
  (void)index;
  if (!EnvOn("MCLA_UI_REPEAT_FIX")) return;
  const auto now = Clock::now();
  const uint32_t id = RepeatId(dest.u32, 0u);
  std::lock_guard<std::mutex> lk(g_repeatMtx);
  auto it = g_repeat.find(id);
  if (it == g_repeat.end()) return;
  auto &st = it->second;
  if (st.key != key.u32) {
    st.key = key.u32;
    st.started = now;
    st.nextFire = now + std::chrono::microseconds(kRepeatDelayUs);
    return;
  }
  if (now >= st.nextFire) {

    prev.u64 = cur.u64;
    st.nextFire = now + std::chrono::microseconds(kRepeatIntervalUs);
  }
}

extern "C" bool mcla_ui_movie_advance(PPCRegister &r25, PPCRegister &r31,
                                      PPCRegister &f30, PPCRegister &f31,
                                      PPCCRRegister &cr6) {
  (void)r25;
  (void)r31;
  (void)f30;
  (void)f31;
  (void)cr6;
  if (!EnvOn("MCLA_UI_30HZ_FIX")) return false;
  std::lock_guard<std::mutex> lk(g_movieMtx);
  const auto now = Clock::now();
  if (now - g_lastMovieAdvance < kMoviePeriod) return false;
  g_lastMovieAdvance = now;
  return true;
}

extern "C" void mcla_prompts_platform_flag(PPCRegister &node) {
  if (!EnvOn("MCLA_BTN_PROMPTS_FIX")) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  mem.WriteU8(node.u32 + 88u, ShowPlayStationPrompts() ? 1u : 0u);
}

void MclaApplyAspectRatio() {
  if (!EnvOn("MCLA_ASPECT_FIX")) return;
  static std::once_flag once;
  std::call_once(once, []() {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t orig = 0;
    if (!mem.ReadU32BE(0x8201E7ECu, &orig) || orig != 0x3FE38E39u) {
      MCLA_LOG_WARN("ASPECT: unexpected constant at 0x8201E7EC (got {:08X})", orig);
      return;
    }
    uint32_t width = 1280u;
    if (const char *e = std::getenv("MCLA_ASPECT_WIDTH")) {
      const int v = std::atoi(e);
      if (v >= 1280 && v <= 4095) width = static_cast<uint32_t>(v);
    }
    const float ratio = static_cast<float>(width) / 720.0f;
    uint32_t bits = 0;
    std::memcpy(&bits, &ratio, sizeof(bits));
    mem.WriteU32BE(0x8201E7ECu, bits);
    MCLA_LOG_INFO("ASPECT: guest width {} -> 0x8201E7EC = {:08X}", width, bits);
  });
}

namespace {
std::atomic<float> g_hudAspectScale{1.0f};
std::atomic<int64_t> g_hudSwfMs{0};
std::atomic<int64_t> g_hudStreakMs{0};
std::atomic<bool> g_gameplaySeen{false};
std::atomic<int> g_wsHud{-1};

int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

bool FeProbeOn() {
  static const bool on = EnvOn("MCLA_WIDESCREEN_PROBE");
  return on;
}

std::atomic<uint32_t> g_feCount[3]{};
std::mutex g_feMtx;
struct FeSwf { uint32_t ctx; float w; float h; uint32_t n; };
std::vector<FeSwf> g_feSwf;
Clock::time_point g_feT0 = Clock::now();
int64_t g_feLastSec = -1;

bool HudOff() {
  int v = g_wsHud.load(std::memory_order_relaxed);
  if (v < 0) {
    const char *e = std::getenv("MCLA_WIDESCREEN_HUD");
    auto &cv = mcla::cvar::CVarSystem::Instance();
    v = (e && e[0] == '0') ? 0 : (cv.Has("mcla_widescreen_hud") && !cv.GetBool("mcla_widescreen_hud")) ? 0 : 1;
    g_wsHud.store(v, std::memory_order_relaxed);
  }
  return v == 0;
}

struct WsHudRegistrar {
  WsHudRegistrar() {
    mcla::cvar::CVarSystem::Instance().AddChangeCallback(
        "mcla_widescreen_hud", [](std::string_view, std::string_view v) {
          g_wsHud.store(v == "false" || v == "0" ? 0 : 1, std::memory_order_relaxed);
        });
  }
} g_wsHudRegistrar;

void ClassifySwf(uint32_t ctxPtr) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  float w = 0.0f, h = 0.0f;
  if (!mem.IsValid(ctxPtr, 0x30u) || !mem.ReadF32BE(ctxPtr + 0x24u, &w) ||
      !mem.ReadF32BE(ctxPtr + 0x2Cu, &h) || !(w > 0.0f) || !(h > 0.0f))
    return;
  if (w < h * 1.5f) {
    const int64_t now = SteadyMs();
    if (now - g_hudSwfMs.load(std::memory_order_relaxed) >= 3000) g_hudStreakMs.store(now, std::memory_order_relaxed);
    g_hudSwfMs.store(now, std::memory_order_relaxed);
    if (!g_gameplaySeen.exchange(true, std::memory_order_relaxed))
      MCLA_LOG_ERROR("GAMEPLAY-HUD: first gameplay HUD movie ctx={:08X} stage={:.0f}x{:.0f}", ctxPtr, w, h);
  }
  if (!FeProbeOn()) return;
  std::lock_guard<std::mutex> lk(g_feMtx);
  for (auto &s : g_feSwf)
    if (s.ctx == ctxPtr) { ++s.n; return; }
  if (g_feSwf.size() < 24u) g_feSwf.push_back({ctxPtr, w, h, 1u});
}
}

bool MclaGameplaySeen() { return g_gameplaySeen.load(std::memory_order_relaxed); }

namespace {
std::atomic<int64_t> g_pauseScreenMs{0};
}

void MclaNotePauseScreen() {
  g_pauseScreenMs.store(SteadyMs(), std::memory_order_relaxed);
  g_gameplaySeen.store(true, std::memory_order_relaxed);
}

bool MclaPauseScreenRecent() {
  const int64_t t = g_pauseScreenMs.load(std::memory_order_relaxed);
  return t != 0 && SteadyMs() - t < 1000;
}

bool MclaGameplayHudRecent() {
  const int64_t t = g_hudSwfMs.load(std::memory_order_relaxed);
  const int64_t now = SteadyMs();
  return t != 0 && now - t < 3000 && now - g_hudStreakMs.load(std::memory_order_relaxed) >= 2000;
}

void MclaFeProbeCount(int which) {
  if (FeProbeOn() && which >= 0 && which < 3) g_feCount[which].fetch_add(1, std::memory_order_relaxed);
}

void MclaFeProbeTick() {
  if (!FeProbeOn()) return;
  const int64_t sec = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - g_feT0).count();
  std::lock_guard<std::mutex> lk(g_feMtx);
  if (sec == g_feLastSec) return;
  g_feLastSec = sec;
  std::string swf;
  for (const auto &s : g_feSwf) swf += fmt::format("{:08X}:{:.0f}x{:.0f}x{} ", s.ctx, s.w, s.h, s.n);
  g_feSwf.clear();
  MCLA_LOG_ERROR("FE-PROBE t={} mb={} dof={} tcam={} hud={} k={:.3f} swf=[{}]", sec,
                 g_feCount[0].exchange(0), g_feCount[1].exchange(0), g_feCount[2].exchange(0),
                 MclaGameplayHudRecent() ? 1 : 0, g_hudAspectScale.load(), swf);
}

void MclaSetGuestAspect(float aspect) {
  if (!(aspect >= 0.4f && aspect <= 5.0f)) return;
  uint32_t bits = 0;
  std::memcpy(&bits, &aspect, sizeof(bits));
  static std::atomic<uint32_t> s_last{0x3FE38E39u};
  static std::atomic<bool> s_bad{false};
  if (s_bad.load(std::memory_order_relaxed) || s_last.exchange(bits) == bits) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t cur = 0;
  float curF = 0.0f;
  const bool readOk = mem.ReadU32BE(0x8201E7ECu, &cur);
  std::memcpy(&curF, &cur, sizeof(curF));
  if (!readOk || !(curF >= 0.4f && curF <= 5.0f)) {
    s_bad.store(true);
    MCLA_LOG_WARN("WIDESCREEN: 0x8201E7EC unreadable or not a float (got {:08X}); guest aspect left alone", cur);
    return;
  }
  (void)mem.WriteU32BE(0x8201E7ECu, bits);
  g_hudAspectScale.store(aspect * 9.0f / 16.0f, std::memory_order_relaxed);
  MCLA_LOG_INFO("WIDESCREEN: guest aspect 0x8201E7EC {:08X} -> {:08X} ({:.4f})", cur, bits, aspect);
}

PPC_FUNC(sub_825EE428) {
  ClassifySwf(ctx.r3.u32);
  const float k = g_hudAspectScale.load(std::memory_order_relaxed);
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t vp = 0;
  uint32_t screen[2] = {0, 0};
  if (std::fabs(k - 1.0f) < 0.01f || HudOff() || !mem.ReadU32BE(0x82839704u, &vp) || vp == 0 ||
      !mem.IsValid(vp, 704u) || !mem.ReadU32BE(vp + 688u, &screen[0]) || !mem.ReadU32BE(vp + 692u, &screen[1]) ||
      screen[0] == 0 || screen[1] == 0) {
    __imp__sub_825EE428(ctx, base);
    return;
  }
  const float sx = k > 1.0f ? 1.0f / k : 1.0f;
  const float sy = k > 1.0f ? 1.0f : k;
  const float m[16] = {sx, 0.0f, 0.0f, 0.0f, 0.0f, sy, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                       static_cast<float>(screen[0]) * (1.0f - sx) * 0.5f,
                       static_cast<float>(screen[1]) * (1.0f - sy) * 0.5f, 0.0f, 1.0f};
  const uint32_t scratch = (ctx.r1.u32 - 0x100u) & ~0xFu;
  const uint32_t savedAt = scratch + 0x40u;
  const uint32_t newAt = scratch + 0x80u;
  bool ok = mem.IsValid(scratch, 0xC0u);
  for (uint32_t i = 0; ok && i < 16u; ++i) {
    uint32_t w = 0;
    std::memcpy(&w, &m[i], sizeof(w));
    uint32_t old = 0;
    ok = mem.ReadU32BE(vp + i * 4u, &old) && mem.WriteU32BE(savedAt + i * 4u, old) &&
         mem.WriteU32BE(newAt + i * 4u, w);
  }
  if (!ok) {
    __imp__sub_825EE428(ctx, base);
    return;
  }
  auto setWorld = [&](uint32_t matrixAt) {
    PPCContext q = ctx;
    q.r1.u64 = scratch;
    q.r3.u64 = vp;
    q.r4.u64 = matrixAt;
    sub_8217C088(q, base);
  };
  setWorld(newAt);
  PPCContext call = ctx;
  call.r1.u64 = scratch;
  call.r3 = ctx.r3;
  __imp__sub_825EE428(call, base);
  setWorld(savedAt);
  ctx.r3 = call.r3;
}

PPC_FUNC(sub_825EE0E0) {
  if (EnvOn("MCLA_BTN_PROMPTS_FIX") && ctx.lr == 0x821F816Cu &&
      ShowPlayStationPrompts()) {
    ctx.r5.u64 = 1;
  }
  __imp__sub_825EE0E0(ctx, base);
}

PPC_FUNC(sub_825EE970) {
  if (EnvOn("MCLA_BTN_PROMPTS_FIX") && ShowPlayStationPrompts()) {
    ctx.r6.u64 = 1;
  }
  __imp__sub_825EE970(ctx, base);
}

PPC_FUNC(sub_822C8118) {
  MclaFeProbeCount(2);
  if (EnvOn("MCLA_TITLECAM_LOG")) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t camPtr = ctx.r3.u32;
    float pos[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool ok = mem.IsValid(camPtr, 16u);
    if (ok) {
      for (int i = 0; i < 4; ++i) {
        if (!mem.ReadF32BE(camPtr + static_cast<uint32_t>(i) * 4u, &pos[i])) {
          ok = false;
          break;
        }
      }
    }
    MCLA_LOG_ERROR(
        "TITLECAM: camPtr={:08X} pos=({:.3f},{:.3f},{:.3f},{:.3f}) "
        "a2={:08X} a3={:08X} valid={}",
        camPtr, pos[0], pos[1], pos[2], pos[3], ctx.r4.u32, ctx.r5.u32,
        ok ? 1 : 0);
  }
  __imp__sub_822C8118(ctx, base);
}
