#include "hooks/hooks.h"
#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "cpu/ppc_context.h"
#include "kernel/memory.h"
#include "common/cvar.h"
#include "logging.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <immintrin.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

extern "C" uint64_t mcla_guest_timebase_49875();

namespace apu {
uint64_t SteadyUnderruns();
}
namespace mcla::apu {
using ::apu::SteadyUnderruns;
}

PPC_FUNC_IMPL(__imp__sub_821BDA90);
PPC_FUNC_IMPL(__imp__sub_824199B0);
PPC_FUNC_IMPL(__imp__sub_825EE188);
PPC_FUNC_IMPL(__imp__sub_822653A8);
PPC_FUNC_IMPL(__imp__sub_82256220);
PPC_FUNC_IMPL(__imp__sub_822C8AF8);
PPC_FUNC_IMPL(__imp__sub_822C7FC8);
PPC_FUNC_IMPL(__imp__sub_82614D30);
PPC_FUNC_IMPL(__imp__sub_8247A8D0);
PPC_FUNC_IMPL(__imp__sub_822E5188);
PPC_FUNC_IMPL(__imp__sub_82202EC0);
PPC_FUNC_IMPL(__imp__sub_823228F0);

namespace {
std::atomic<int64_t> g_mouseLookReadyMs{0};
std::atomic<bool> g_mouseLookCaptured{false};
std::atomic<uint32_t> g_mouseLookCaptureEpoch{0};
std::atomic<float> g_mouseLookX{0.0f};
std::atomic<float> g_mouseLookY{0.0f};

int64_t MouseLookNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool MouseLookOnRoad(const mcla::kernel::GuestMemoryHeap& memory) {
  uint32_t game = 0, vtable = 0, tail = 0, top = 0;
  if (!MclaGameplayHudRecent() || MclaPauseScreenRecent() ||
      !memory.ReadU32BE(0x8286D8D4u, &game) || !game) return false;
  const uint32_t form = game + 0x13F80u;
  if (!memory.ReadU32BE(form, &vtable) || vtable != 0x82097214u ||
      !memory.ReadU32BE(form + 216u, &tail)) return false;
  return !tail || (memory.ReadU32BE(tail, &top) && top == form + 78672u);
}

struct MouseAngles {
  float yaw;
  float pitch;
  bool moved;
};

MouseAngles ConsumeMouseAngles() {
  static thread_local uint32_t lastEpoch = 0;
  static thread_local float yaw = 0.0f, pitch = 0.0f;
  const uint32_t epoch = g_mouseLookCaptureEpoch.load(std::memory_order_relaxed);
  if (lastEpoch != epoch) {
    lastEpoch = epoch;
    yaw = pitch = 0.0f;
  }
  const float dx = g_mouseLookX.exchange(0.0f, std::memory_order_relaxed);
  const float dy = g_mouseLookY.exchange(0.0f, std::memory_order_relaxed);
  if (!std::isfinite(dx) || !std::isfinite(dy)) return {yaw, pitch, false};
  yaw = std::remainder(yaw - dx * 0.004f, 6.2831853f);
  pitch = std::clamp(pitch - dy * 0.004f, -0.8f, 0.8f);
  return {yaw, pitch, dx != 0.0f || dy != 0.0f};
}

bool MouseOrbitOn() {
  static const bool enabled = [] {
    const char* value = std::getenv("MCLA_MOUSE_ORBIT");
    return !value || std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

bool MouseOrbitProbeOn() {
  static const bool enabled = [] {
    const char* value = std::getenv("MCLA_MOUSE_ORBIT_PROBE");
    return value && std::strcmp(value, "1") == 0;
  }();
  return enabled;
}

using OrbitVector = std::array<float, 3>;

float Dot(const OrbitVector& a, const OrbitVector& b) {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

OrbitVector Cross(const OrbitVector& a, const OrbitVector& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

bool Normalize(OrbitVector& v) {
  const float length = std::sqrt(Dot(v, v));
  if (!std::isfinite(length) || length < 0.0001f) return false;
  for (float& component : v) component /= length;
  return true;
}

OrbitVector RotateOrbitVector(const OrbitVector& v, const OrbitVector& axis, float angle) {
  const float cosine = std::cos(angle), sine = std::sin(angle);
  const float projected = Dot(axis, v) * (1.0f - cosine);
  const auto side = Cross(axis, v);
  return {v[0] * cosine + side[0] * sine + axis[0] * projected,
          v[1] * cosine + side[1] * sine + axis[1] * projected,
          v[2] * cosine + side[2] * sine + axis[2] * projected};
}

bool ReadCameraVector(const mcla::kernel::GuestMemoryHeap& memory, uint32_t address, OrbitVector& value) {
  for (uint32_t i = 0; i < value.size(); ++i)
    if (!memory.ReadF32BE(address + i * 4u, &value[i]) || !std::isfinite(value[i])) return false;
  return true;
}

bool WriteCameraVector(mcla::kernel::GuestMemoryHeap& memory, uint32_t address, const OrbitVector& value) {
  bool written = true;
  for (uint32_t i = 0; i < value.size(); ++i)
    written &= memory.WriteU32BE(address + i * 4u, std::bit_cast<uint32_t>(value[i]));
  return written;
}

bool OrbitTrackView(mcla::kernel::GuestMemoryHeap& memory, uint32_t state, MouseAngles angles) {
  if (angles.yaw == 0.0f && angles.pitch == 0.0f) return false;
  std::array<OrbitVector, 3> basis{};
  OrbitVector position{}, target{};
  for (uint32_t i = 0; i < basis.size(); ++i)
    if (!ReadCameraVector(memory, state + 16u + i * 16u, basis[i])) return false;
  if (!ReadCameraVector(memory, state + 64u, position) ||
      !ReadCameraVector(memory, state + 320u, target)) return false;
  const OrbitVector arm{position[0] - target[0], position[1] - target[1], position[2] - target[2]};
  const float radiusSquared = Dot(arm, arm);
  OrbitVector axis = basis[1];
  if (!(radiusSquared >= 0.01f && radiusSquared <= 10000.0f) || !Normalize(axis)) return false;
  OrbitVector turned = RotateOrbitVector(arm, axis, angles.yaw);
  auto right = Cross(axis, turned);
  const bool pitchValid = Normalize(right);
  if (pitchValid) turned = RotateOrbitVector(turned, right, angles.pitch);
  const OrbitVector newPosition{target[0] + turned[0], target[1] + turned[1], target[2] + turned[2]};
  bool written = WriteCameraVector(memory, state + 64u, newPosition);
  for (uint32_t i = 0; i < basis.size(); ++i) {
    auto direction = RotateOrbitVector(basis[i], axis, angles.yaw);
    if (pitchValid) direction = RotateOrbitVector(direction, right, angles.pitch);
    written &= WriteCameraVector(memory, state + 16u + i * 16u, direction);
  }
  if (written && angles.moved && MouseOrbitProbeOn()) {
    MCLA_LOG_ERROR("MOUSE-ORBIT: track state={:08X} stockRadius={:.3f} newRadius={:.3f} target={:.3f},{:.3f},{:.3f}",
                   state, std::sqrt(radiusSquared), std::sqrt(Dot(turned, turned)), target[0], target[1], target[2]);
  }
  return written;
}

bool OrbitDrivingView(mcla::kernel::GuestMemoryHeap& memory, uint32_t positionAddress,
                      uint32_t backAddress, uint32_t upAddress, MouseAngles angles) {
  if (angles.yaw == 0.0f && angles.pitch == 0.0f) return false;
  OrbitVector position{}, back{}, up{};
  for (uint32_t i = 0; i < 3u; ++i) {
    const uint32_t byte = i * 4u;
    if (!memory.ReadF32BE(positionAddress + byte, &position[i]) ||
        !memory.ReadF32BE(backAddress + byte, &back[i]) || !memory.ReadF32BE(upAddress + byte, &up[i]) ||
        !std::isfinite(position[i]) || !std::isfinite(back[i]) || !std::isfinite(up[i])) {
      if (MouseOrbitProbeOn()) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed))
          MCLA_LOG_ERROR("MOUSE-ORBIT-PROBE: unreadable inputs position={:08X} back={:08X} up={:08X}",
                         positionAddress, backAddress, upAddress);
      }
      return false;
    }
  }
  const float radiusSquared = Dot(back, back);
  if (radiusSquared < 0.01f || radiusSquared > 10000.0f || !Normalize(up)) {
    if (MouseOrbitProbeOn()) {
      static std::atomic<bool> reported{false};
      if (!reported.exchange(true, std::memory_order_relaxed))
        MCLA_LOG_ERROR("MOUSE-ORBIT-PROBE: rejected backLengthSquared={} upLengthSquared={}",
                       radiusSquared, Dot(up, up));
    }
    return false;
  }
  auto rotated = RotateOrbitVector(back, up, angles.yaw);
  auto right = Cross(up, rotated);
  if (Normalize(right)) rotated = RotateOrbitVector(rotated, right, angles.pitch);
  OrbitVector pivot{}, newPosition{};
  for (uint32_t i = 0; i < 3u; ++i) {
    pivot[i] = position[i] - back[i];
    newPosition[i] = pivot[i] + rotated[i];
  }
  const bool positionWritten = WriteCameraVector(memory, positionAddress, newPosition);
  const bool backWritten = WriteCameraVector(memory, backAddress, rotated);
  if (!positionWritten || !backWritten) return false;
  if (angles.moved) {
    static std::atomic<uint32_t> samples{0};
    if (samples.fetch_add(1, std::memory_order_relaxed) < 8) {
      const OrbitVector newBack{newPosition[0] - pivot[0], newPosition[1] - pivot[1], newPosition[2] - pivot[2]};
      MCLA_LOG_ERROR("MOUSE-ORBIT: chase yaw={:.3f} pitch={:.3f} stockRadius={:.3f} newRadius={:.3f} pivot={:.3f},{:.3f},{:.3f} cameraDelta={:.3f},{:.3f},{:.3f}",
                     angles.yaw, angles.pitch, std::sqrt(radiusSquared), std::sqrt(Dot(newBack, newBack)),
                     pivot[0], pivot[1], pivot[2], newPosition[0] - position[0],
                     newPosition[1] - position[1], newPosition[2] - position[2]);
    }
  }
  return true;
}

void RotateDrivingView(mcla::kernel::GuestMemoryHeap& memory, uint32_t matrix) {
  const auto [yaw, pitch, moved] = ConsumeMouseAngles();
  if (yaw == 0.0f && pitch == 0.0f) return;

  std::array<std::array<float, 3>, 3> basis{};
  const float yawSin = std::sin(yaw), yawCos = std::cos(yaw);
  for (uint32_t row = 0; row < basis.size(); ++row) {
    std::array<float, 3> stock{};
    for (uint32_t col = 0; col < stock.size(); ++col) {
      if (!memory.ReadF32BE(matrix + row * 16u + col * 4u, &stock[col]) ||
          !std::isfinite(stock[col])) return;
    }
    basis[row] = {stock[0] * yawCos + stock[2] * yawSin,
                  stock[1], stock[2] * yawCos - stock[0] * yawSin};
  }
  const float pitchSin = std::sin(pitch), pitchCos = std::cos(pitch);
  const auto up = basis[1];
  const auto back = basis[2];
  for (uint32_t col = 0; col < up.size(); ++col) {
    basis[1][col] = up[col] * pitchCos + back[col] * pitchSin;
    basis[2][col] = back[col] * pitchCos - up[col] * pitchSin;
  }
  for (uint32_t row = 0; row < basis.size(); ++row)
    for (uint32_t col = 0; col < basis[row].size(); ++col)
      (void)memory.WriteU32BE(matrix + row * 16u + col * 4u, std::bit_cast<uint32_t>(basis[row][col]));
  if (moved) {
    static std::atomic<uint32_t> samples{0};
    if (samples.fetch_add(1, std::memory_order_relaxed) < 8)
      MCLA_LOG_INFO("MOUSE-LOOK: publish yaw={:.3f} pitch={:.3f}", yaw, pitch);
  }
}
}

MCLA_CVAR_BOOL(mcla_mouse_look, ([] {
  const char* value = std::getenv("MCLA_MOUSE_LOOK");
  return value && std::strcmp(value, "1") == 0;
}()), "Controls", "Hold the right mouse button to look around while driving");

bool MclaMouseLookEnabled() {
  return MCLA_CVAR_GET_BOOL(mcla_mouse_look);
}

bool MclaMouseLookAvailable() {
  const int64_t ready = g_mouseLookReadyMs.load(std::memory_order_relaxed);
  return ready && MouseLookNowMs() - ready < 200;
}

void MclaMouseLookCapture(bool captured) {
  if (g_mouseLookCaptured.load(std::memory_order_relaxed) == captured) return;
  if (!captured) g_mouseLookCaptured.store(false, std::memory_order_release);
  g_mouseLookX.store(0.0f, std::memory_order_relaxed);
  g_mouseLookY.store(0.0f, std::memory_order_relaxed);
  g_mouseLookCaptureEpoch.fetch_add(1, std::memory_order_relaxed);
  if (captured) g_mouseLookCaptured.store(true, std::memory_order_release);
  MCLA_LOG_INFO("MOUSE-LOOK: capture={}", captured);
}

void MclaMouseLookMotion(float x, float y) {
  if (!g_mouseLookCaptured.load(std::memory_order_relaxed)) return;
  g_mouseLookX.fetch_add(x, std::memory_order_relaxed);
  g_mouseLookY.fetch_add(y, std::memory_order_relaxed);
}

PPC_FUNC(sub_822E5188) {
  if (MouseOrbitProbeOn() && ctx.lr == 0x822C08B4u) {
    static std::atomic<bool> reported{false};
    if (MclaGameplayHudRecent() && !reported.exchange(true, std::memory_order_relaxed))
      MCLA_LOG_ERROR("MOUSE-ORBIT-PROBE: view publish matrix={:08X} mouseLook={} orbit={}",
                     ctx.r4.u32, MclaMouseLookEnabled(), MouseOrbitOn());
  }
  if (ctx.lr == 0x822C08B4u && ctx.r4.u32 && MclaMouseLookEnabled() && !MouseOrbitOn()) {
    auto& memory = mcla::kernel::GuestMemoryHeap::Instance();
    const bool available = MouseLookOnRoad(memory);
    g_mouseLookReadyMs.store(available ? MouseLookNowMs() : 0, std::memory_order_relaxed);
    if (available && g_mouseLookCaptured.load(std::memory_order_acquire))
      RotateDrivingView(memory, ctx.r4.u32);
  }
  __imp__sub_822E5188(ctx, base);
}

PPC_FUNC(sub_82202EC0) {
  const bool probe = MouseOrbitProbeOn();
  if (probe && MclaGameplayHudRecent()) {
    static std::atomic<unsigned> reported{0};
    const unsigned bit = ctx.lr == 0x8232133Cu ? 1u : 2u;
    if (!(reported.fetch_or(bit, std::memory_order_relaxed) & bit))
      MCLA_LOG_ERROR("MOUSE-ORBIT-PROBE: basis caller={:08X} mouseLook={} orbit={} dst={:08X}",
                     static_cast<uint32_t>(ctx.lr), MclaMouseLookEnabled(), MouseOrbitOn(), ctx.r3.u32);
  }
  if (ctx.lr == 0x8232133Cu && ctx.r3.u32 && ctx.r4.u32 && ctx.r5.u32 &&
      MclaMouseLookEnabled() && MouseOrbitOn()) {
    auto& memory = mcla::kernel::GuestMemoryHeap::Instance();
    const bool available = MouseLookOnRoad(memory);
    g_mouseLookReadyMs.store(available ? MouseLookNowMs() : 0, std::memory_order_relaxed);
    if (probe && MclaGameplayHudRecent()) {
      static std::atomic<unsigned> reported{0};
      const unsigned bit = available ? 1u : 2u;
      if (!(reported.fetch_or(bit, std::memory_order_relaxed) & bit))
        MCLA_LOG_ERROR("MOUSE-ORBIT-PROBE: chase road={} pause={}", available, MclaPauseScreenRecent());
    }
    if (available) {
      if (probe) {
        static std::atomic<bool> tested{false};
        if (!tested.load(std::memory_order_relaxed) && !tested.exchange(true, std::memory_order_relaxed) &&
            !OrbitDrivingView(memory, ctx.r3.u32 + 48u, ctx.r4.u32, ctx.r5.u32, {0.65f, 0.2f, true}))
          tested.store(false, std::memory_order_relaxed);
      } else if (g_mouseLookCaptured.load(std::memory_order_acquire)) {
        OrbitDrivingView(memory, ctx.r3.u32 + 48u, ctx.r4.u32, ctx.r5.u32, ConsumeMouseAngles());
      }
    }
  }
  __imp__sub_82202EC0(ctx, base);
}

PPC_FUNC(sub_823228F0) {
  const bool orbit = ctx.lr == 0x8231CEB0u && ctx.r3.u32 && MclaMouseLookEnabled() && MouseOrbitOn();
  const uint32_t state = ctx.r3.u32;
  __imp__sub_823228F0(ctx, base);
  if (!orbit) return;
  auto& memory = mcla::kernel::GuestMemoryHeap::Instance();
  const bool probe = MouseOrbitProbeOn();
  const bool available = MouseLookOnRoad(memory);
  if (probe && MclaGameplayHudRecent()) {
    static std::atomic<unsigned> reported{0};
    const unsigned bit = available ? 1u : 2u;
    if (!(reported.fetch_or(bit, std::memory_order_relaxed) & bit))
      MCLA_LOG_ERROR("MOUSE-ORBIT-PROBE: track road={} pause={} state={:08X}", available, MclaPauseScreenRecent(), state);
  }
  if (!available) return;
  g_mouseLookReadyMs.store(MouseLookNowMs(), std::memory_order_relaxed);
  if (probe) {
    static std::atomic<bool> tested{false};
    if (!tested.load(std::memory_order_relaxed) && !tested.exchange(true, std::memory_order_relaxed) &&
        !OrbitTrackView(memory, state, {0.65f, 0.2f, true}))
      tested.store(false, std::memory_order_relaxed);
  } else if (g_mouseLookCaptured.load(std::memory_order_acquire)) {
    OrbitTrackView(memory, state, ConsumeMouseAngles());
  }
}

MCLA_CVAR_INT(mcla_fps, 60, "MCLA",
              "Target FPS (-1 = stock 30 Hz timing, 0 = uncapped, 1..240 = FPS cap)");
MCLA_CVAR_FLOAT(mcla_dt_max, 0.125f, "MCLA",
                "Maximum frame delta clamp in seconds");
MCLA_CVAR_BOOL(mcla_float_clock, true, "MCLA",
               "Double-precision shadow accumulators for engine timer +0x14/+0x18");
MCLA_CVAR_BOOL(mcla_swap_unlock, true, "MCLA",
               "Unlock swap interval 2 -> 1 in sub_824199B0 when FPS unlock is active");
MCLA_CVAR_BOOL(mcla_pace_at_swap, true, "MCLA",
               "Hold frames to target FPS at swap boundary instead of before timer update");
MCLA_CVAR_BOOL(mcla_physics_continuous, true, "MCLA",
               "Continuous-time scaling for camera boom, chassis filter, bike gyro, race clock");
MCLA_CVAR_BOOL(mcla_poll_wait, true, "MCLA",
               "Sleep on release event + HR timer instead of Sleep(0) spin in sub_82148A10");
MCLA_CVAR_INT(mcla_poll_spin_us, 40, "MCLA",
              "Microseconds to spin before sleeping in mcla_poll_wait");
MCLA_CVAR_INT(mcla_poll_tail_us, 400, "MCLA",
              "Microseconds before deadline to wake and spin in mcla_poll_wait");
MCLA_CVAR_BOOL(mcla_pump_wake_on_demand, true, "MCLA",
               "Wake sub_82144888 pump thread on demand when main thread waits on ring");
MCLA_CVAR_INT(mcla_pump_sleep_max_ms, -1, "MCLA",
              "Optional cap (ms) for sub_82144888 sleep (-1 = use wake-on-demand / stock)");
MCLA_CVAR_INT(mcla_pump_wake_pause_s, 60, "MCLA",
              "Seconds to pause pump wake-on-demand after first audio underrun");
MCLA_CVAR_BOOL(mcla_checkpoint_sweep, true, "MCLA",
               "Swept segment continuation for checkpoints and trigger lines");
MCLA_CVAR_INT(mcla_script_pad_latch_ms, 100, "MCLA",
              "Milliseconds to latch missed button edges for polling script threads (0 = off)");

namespace {

bool EnvEnabled(const char *name) {
  const char *e = std::getenv(name);
  return e != nullptr && e[0] == '1';
}

bool TryEnvInt(const char *name, int32_t *outVal) {
  const char *e = std::getenv(name);
  if (!e || e[0] == '\0') {
    return false;
  }
  char *end = nullptr;
  const long v = std::strtol(e, &end, 10);
  if (end == e || *end != '\0') {
    return false;
  }
  *outVal = static_cast<int32_t>(v);
  return true;
}

bool StockFpsTimingForced() {
  static const bool forced = EnvEnabled("MCLA_NO_FPS_UNLOCK");
  return forced;
}

int32_t EffectiveFpsTarget() {
  return StockFpsTimingForced() ? -1 : std::clamp(MCLA_CVAR_GET_INT(mcla_fps), -1, 240);
}

bool OriginalTiming() {
  return EffectiveFpsTarget() < 0;
}

bool PhysicsContinuousEnabled() {
  return !OriginalTiming() && !EnvEnabled("MCLA_NO_PHYSICS_DT") &&
         MCLA_CVAR_GET_BOOL(mcla_physics_continuous);
}

bool RingWakeEnabled() {
  return !EnvEnabled("MCLA_NO_RING_WAKE");
}

bool PollWaitEnabled() {
  return RingWakeEnabled() && MCLA_CVAR_GET_BOOL(mcla_poll_wait);
}

bool PumpWakeEnabled() {
  return RingWakeEnabled() && MCLA_CVAR_GET_BOOL(mcla_pump_wake_on_demand);
}

bool CheckpointSweepEnabled() {
  return !EnvEnabled("MCLA_NO_CHECKPOINT_SWEEP") &&
         MCLA_CVAR_GET_BOOL(mcla_checkpoint_sweep);
}

bool CheckpointEffectFadeEnabled() {
  return !EnvEnabled("MCLA_NO_CHECKPOINT_FADE");
}

int32_t ScriptLatchMs() {
  if (EnvEnabled("MCLA_NO_BTN_LATCH")) {
    return 0;
  }
  return std::clamp(MCLA_CVAR_GET_INT(mcla_script_pad_latch_ms), 0, 500);
}

inline float ReadF32BE(const mcla::kernel::GuestMemoryHeap &mem, uint32_t addr,
                       bool *ok = nullptr) {
  float val = 0.0f;
  const bool good = mem.ReadF32BE(addr, &val);
  if (ok) {
    *ok = good;
  }
  return val;
}

inline bool WriteF32BE(mcla::kernel::GuestMemoryHeap &mem, uint32_t addr,
                       float val) {
  uint32_t bits = 0;
  std::memcpy(&bits, &val, sizeof(bits));
  return mem.WriteU32BE(addr, bits);
}

inline uint32_t ReadU32BEOr0(const mcla::kernel::GuestMemoryHeap &mem,
                             uint32_t addr) {
  uint32_t v = 0;
  (void)mem.ReadU32BE(addr, &v);
  return v;
}

inline uint64_t NowMicros() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

inline int64_t SteadyNowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

constexpr uint32_t kGuestTimerBase = 0x827D7500u;
constexpr uint32_t kGuestFrameDelta = 0x827D7508u;
constexpr uint32_t kGuestFrameRate = 0x827D750Cu;
constexpr uint32_t kZeroFloatAddr = 0x82000ED4u;
constexpr uint32_t kOneFloatAddr = 0x82001D14u;
constexpr uint32_t kInvTimebaseFreqAddr = 0x82011110u;
constexpr uint32_t kMsPerSecFloatAddr = 0x82002C64u;
constexpr uint32_t kBikeGyroLowRateScale = 0x82040E94u;
constexpr uint32_t kCurrentScriptThread = 0x828DA3BCu;
constexpr uint32_t kScriptThreadProgram = 8u;
constexpr uint32_t kScriptThreadPc = 16u;

std::atomic<bool> g_limiterRanSinceSwap{false};
std::atomic<bool> g_engineTimerStarted{false};

enum PaceSite { kPaceAtTimer, kPaceAtSwap };

struct PaceWaitTimer {
  HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr,
                                         CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_MODIFY_STATE | SYNCHRONIZE);
  ~PaceWaitTimer() {
    if (handle) {
      CloseHandle(handle);
    }
  }
};

bool PaceHighResolutionEnabled() {
  static const bool on = [] {
    const char* e = std::getenv("MCLA_NO_HR_PACE");
    return !(e && e[0] == '1');
  }();
  return on;
}

thread_local uint32_t g_paceFallbacks[2] = {0, 0};

template <PaceSite kSite>
void PaceWaitUntil(uint64_t deadlineUs) {
  constexpr uint64_t kSpinMicros = 1500;
  const uint64_t now = NowMicros();
  if (now < deadlineUs && deadlineUs - now > kSpinMicros + 500) {
    const uint64_t waitUs = deadlineUs - now - kSpinMicros;
    bool timed = false;
    if (PaceHighResolutionEnabled()) {
      static thread_local PaceWaitTimer timer;
      if (timer.handle) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(waitUs) * 10;
        timed = SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) != FALSE;
        if (timed) {
          timed = WaitForSingleObject(timer.handle, INFINITE) == WAIT_OBJECT_0;
        }
      }
    }
    if (!timed) {
      const uint64_t afterWait = NowMicros();
      const uint64_t left = deadlineUs > afterWait ? deadlineUs - afterWait : 0;
      if (left > kSpinMicros) {
        ++g_paceFallbacks[kSite];
        std::this_thread::sleep_for(std::chrono::microseconds(left - kSpinMicros));
      }
    }
  }
  while (NowMicros() < deadlineUs) {
    _mm_pause();
  }
}

template <PaceSite kSite>
void NotePacedFrame(bool waited, uint64_t lateUs, int32_t fps) {
  struct Window {
    uint64_t startUs;
    uint64_t sumUs;
    uint64_t maxUs;
    uint32_t waited;
    uint32_t woke1;
    uint32_t missed;
    uint32_t fallbackBase;
  };
  static thread_local Window window{};
  static thread_local uint64_t firstUs = 0;
  static thread_local uint32_t logged = 0;
  static thread_local bool collecting = false;
  const uint64_t now = NowMicros();
  if (firstUs == 0) {
    firstUs = now;
  }
  constexpr uint64_t kGraceUs = 20'000'000ull;
  if (now - firstUs < kGraceUs) {
    collecting = false;
    window = Window{};
    window.startUs = now;
    window.fallbackBase = g_paceFallbacks[kSite];
    return;
  }
  if (!collecting) {
    collecting = true;
    window = Window{};
    window.startUs = now;
    window.fallbackBase = g_paceFallbacks[kSite];
  }
  if (waited) {
    ++window.waited;
    window.sumUs += lateUs;
    if (lateUs > 1000u) {
      ++window.woke1;
    }
    if (lateUs > window.maxUs) {
      window.maxUs = lateUs;
    }
  } else {
    ++window.missed;
  }
  const uint64_t winUs = now - window.startUs;
  if (winUs < 2'000'000ull) {
    return;
  }
  constexpr uint32_t kMaxWindows = 60;
  if (logged < kMaxWindows) {
    ++logged;
    MCLA_LOG_WARN("PACE-LATE site={} win={}ms waited={} woke1={} avg={}us max={}us missed={} fallback={} target={}fps hrTimer={}",
                  kSite == kPaceAtTimer ? "timer" : "swap", winUs / 1000ull, window.waited,
                  window.woke1, window.waited ? window.sumUs / window.waited : 0ull,
                  window.maxUs, window.missed, g_paceFallbacks[kSite] - window.fallbackBase,
                  fps, PaceHighResolutionEnabled() ? 1 : 0);
  }
  window = Window{};
  window.startUs = now;
  window.fallbackBase = g_paceFallbacks[kSite];
}

const char* PowerOverlayName(const GUID& g) {
  bool allZero = g.Data1 == 0 && g.Data2 == 0 && g.Data3 == 0;
  for (int i = 0; allZero && i < 8; ++i) {
    allZero = g.Data4[i] == 0;
  }
  if (allZero) return "none";
  static const GUID kBestPerformance = {0xded574b5, 0x45a0, 0x4f42,
                                        {0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38}};
  static const GUID kBetterPerformance = {0x3af9b8d9, 0x7c97, 0x431d,
                                          {0xad, 0x78, 0x34, 0xa8, 0xbf, 0xea, 0x43, 0x9f}};
  static const GUID kBestEfficiency = {0x961cc777, 0x2547, 0x4f9d,
                                       {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}};
  if (std::memcmp(&g, &kBestPerformance, sizeof g) == 0) return "best-performance";
  if (std::memcmp(&g, &kBetterPerformance, sizeof g) == 0) return "better-performance";
  if (std::memcmp(&g, &kBestEfficiency, sizeof g) == 0) return "best-power-efficiency";
  return "unknown";
}

void LogPowerContext(const char* why) {
  SYSTEM_POWER_STATUS sps{};
  const bool acOk = GetSystemPowerStatus(&sps) != FALSE;
  const unsigned ac = acOk ? sps.ACLineStatus : 0xFFu;
  const unsigned batt = acOk ? sps.BatteryLifePercent : 0xFFu;
  const unsigned battFlag = acOk ? sps.BatteryFlag : 0xFFu;
  const unsigned statusFlag = acOk ? sps.SystemStatusFlag : 0xFFu;

  PROCESS_POWER_THROTTLING_STATE ps{};
  ps.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  const bool procOk =
      GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &ps, sizeof ps) != FALSE;
  THREAD_POWER_THROTTLING_STATE ts{};
  ts.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
  const bool threadOk =
      GetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &ts, sizeof ts) != FALSE;

  static const auto ntQueryTimerResolution = [] {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll ? reinterpret_cast<LONG(NTAPI*)(ULONG*, ULONG*, ULONG*)>(
                       reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryTimerResolution")))
                 : nullptr;
  }();
  ULONG tmin = 0, tmax = 0, tcur = 0;
  const bool timerOk = ntQueryTimerResolution && ntQueryTimerResolution(&tmin, &tmax, &tcur) == 0;

  static const auto ntPowerInformation = [] {
    HMODULE powrprof = GetModuleHandleW(L"powrprof.dll");
    if (!powrprof) powrprof = LoadLibraryW(L"powrprof.dll");
    return powrprof ? reinterpret_cast<LONG(NTAPI*)(POWER_INFORMATION_LEVEL, void*, ULONG, void*,
                                                    ULONG)>(
                          reinterpret_cast<void*>(GetProcAddress(powrprof, "CallNtPowerInformation")))
                    : nullptr;
  }();
  ULONG curMhz = 0, maxMhz = 0;
  bool cpuOk = false;
  if (ntPowerInformation) {
    struct ProcessorPowerInfo {
      ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
    };
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const ULONG n = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1u;
    std::vector<ProcessorPowerInfo> info(n);
    if (ntPowerInformation(ProcessorInformation, nullptr, 0, info.data(),
                           n * static_cast<ULONG>(sizeof info[0])) == 0) {
      cpuOk = true;
      for (const auto& p : info) {
        maxMhz = std::max<ULONG>(maxMhz, p.MaxMhz);
        curMhz = std::max<ULONG>(curMhz, p.CurrentMhz);
      }
    }
  }

  static const auto getOverlay = [] {
    HMODULE powrprof = GetModuleHandleW(L"powrprof.dll");
    if (!powrprof) powrprof = LoadLibraryW(L"powrprof.dll");
    return powrprof ? reinterpret_cast<DWORD(WINAPI*)(GUID*)>(
                          reinterpret_cast<void*>(GetProcAddress(powrprof,
                                                                "PowerGetEffectiveOverlayScheme")))
                    : nullptr;
  }();
  const char* overlay = "unavailable";
  if (getOverlay) {
    GUID g{};
    if (getOverlay(&g) == ERROR_SUCCESS) overlay = PowerOverlayName(g);
  }

  const char* pcoreEnv = std::getenv("MCLA_PCORE_MODE");
  const char* pcore = pcoreEnv && pcoreEnv[0] ? pcoreEnv : "1";
  const int64_t procControl = procOk ? static_cast<int64_t>(ps.ControlMask) : -1;
  const int64_t procState = procOk ? static_cast<int64_t>(ps.StateMask) : -1;
  const int64_t threadControl = threadOk ? static_cast<int64_t>(ts.ControlMask) : -1;
  const int64_t threadState = threadOk ? static_cast<int64_t>(ts.StateMask) : -1;
  const int64_t curMhzOut = cpuOk ? static_cast<int64_t>(curMhz) : -1;
  const int64_t maxMhzOut = cpuOk ? static_cast<int64_t>(maxMhz) : -1;

  MCLA_LOG_WARN("POWER why={} tid={:08X} pcore={} ac={} batt={}% flag=0x{:02X} status=0x{:02X} "
                "overlay={} procThrottle={}/{} threadThrottle={}/{} timerMs={} cpuMhz={}/{}",
                why, GetCurrentThreadId(), pcore, ac, batt, battFlag, statusFlag, overlay,
                procControl, procState, threadControl, threadState,
                timerOk ? tcur / 10000.0 : -1.0, curMhzOut, maxMhzOut);
}

void MaybeLogPowerContext() {
  static std::atomic<uint64_t> s_lastPollUs{0};
  static std::atomic<unsigned> s_lastAc{0xFEu};
  const uint64_t now = NowMicros();
  const uint64_t lastPoll = s_lastPollUs.load(std::memory_order_relaxed);
  const bool first = lastPoll == 0;
  if (!first && now - lastPoll < 2'000'000ull) {
    return;
  }
  s_lastPollUs.store(now, std::memory_order_relaxed);
  SYSTEM_POWER_STATUS sps{};
  const unsigned ac = GetSystemPowerStatus(&sps) ? sps.ACLineStatus : 0xFEu;
  const unsigned lastAc = s_lastAc.load(std::memory_order_relaxed);
  if (!first && ac == lastAc) {
    return;
  }
  s_lastAc.store(ac, std::memory_order_relaxed);
  LogPowerContext(first ? "start"
                        : (ac == 1u ? "ac-online" : (ac == 0u ? "ac-offline" : "ac-unknown")));
}

template <PaceSite kSite>
void WaitForFrameDeadline() {
  static uint64_t s_nextUs = 0;
  static const std::thread::id s_owner = std::this_thread::get_id();
  if constexpr (kSite == kPaceAtTimer) {
    if (std::this_thread::get_id() != s_owner) {
      return;
    }
  }

  const int32_t fps = EffectiveFpsTarget();
  if (fps <= 0) {
    s_nextUs = 0;
    return;
  }
  const uint64_t periodUs = 1'000'000ull / static_cast<uint64_t>(fps);

  uint64_t now = NowMicros();
  if (s_nextUs == 0) {
    s_nextUs = now + periodUs;
    return;
  }
  const uint64_t deadlineUs = s_nextUs;
  const bool waited = now < deadlineUs;
  MaybeLogPowerContext();
  if (waited) {
    PaceWaitUntil<kSite>(deadlineUs);
  }
  now = NowMicros();
  NotePacedFrame<kSite>(waited, now > deadlineUs ? now - deadlineUs : 0u, fps);
  s_nextUs += periodUs;
  if (s_nextUs < now) {
    s_nextUs = now + periodUs;
  }
}

void PaceUnlimitedSwap(bool timed) {
  static std::atomic<uint64_t> s_lastSwapUs{0};
  static std::atomic<bool> s_lastUntimed{false};
  constexpr uint64_t kPeriod30Us = 1'000'000ull / 30ull;
  constexpr uint64_t kPeriod60Us = 1'000'000ull / 60ull;
  const bool untimedLoop =
      !timed && s_lastUntimed.exchange(true, std::memory_order_relaxed);
  if (timed) {
    s_lastUntimed.store(false, std::memory_order_relaxed);
  }
  const bool engineStarted = g_engineTimerStarted.load(std::memory_order_relaxed);
  const int32_t fps = EffectiveFpsTarget();
  const uint64_t periodUs = (!engineStarted && (fps == 0 || fps >= 60))
                                ? kPeriod60Us
                                : kPeriod30Us;
  const uint64_t last = s_lastSwapUs.load(std::memory_order_relaxed);
  uint64_t now = NowMicros();
  if (untimedLoop && last != 0 && now - last < periodUs) {
    std::this_thread::sleep_for(
        std::chrono::microseconds(periodUs - (now - last)));
    now = NowMicros();
  }
  s_lastSwapUs.store(now, std::memory_order_relaxed);
}

struct FloatClock {
  double sum = 0.0;
  float published = 0.0f;
  bool valid = false;

  void Reset() { valid = false; }

  float Advance(float guestSum, float inc) {
    if (!std::isfinite(guestSum) || !std::isfinite(inc)) {
      valid = false;
      return guestSum;
    }
    if (valid && guestSum != published + inc) {
      valid = false;
    }
    if (valid) {
      sum += static_cast<double>(inc);
    } else {
      sum = static_cast<double>(guestSum);
      valid = true;
    }
    published = static_cast<float>(sum);
    return published;
  }
};

struct TimerClocks {
  FloatClock total;
  FloatClock game;
};

std::mutex g_timerClocksMtx;
std::unordered_map<uint32_t, TimerClocks> g_timerClocks;

void AdvanceTimerAccum(mcla::kernel::GuestMemoryHeap &mem, uint32_t timerObj,
                       uint32_t offset, float inc, bool isGame) {
  const float prev = ReadF32BE(mem, timerObj + offset);
  const float rawNext = static_cast<float>(static_cast<double>(inc) +
                                           static_cast<double>(prev));
  if (!MCLA_CVAR_GET_BOOL(mcla_float_clock)) {
    (void)WriteF32BE(mem, timerObj + offset, rawNext);
    return;
  }
  float out = rawNext;
  {
    std::lock_guard<std::mutex> lk(g_timerClocksMtx);
    TimerClocks &tc = g_timerClocks[timerObj];
    FloatClock &fc = isGame ? tc.game : tc.total;
    out = fc.Advance(rawNext, inc);
  }
  (void)WriteF32BE(mem, timerObj + offset, out);
}

void ResetTimerClocks(uint32_t timerObj) {
  std::lock_guard<std::mutex> lk(g_timerClocksMtx);
  auto it = g_timerClocks.find(timerObj);
  if (it != g_timerClocks.end()) {
    it->second.total.Reset();
    it->second.game.Reset();
  }
}

double PerFrameToContinuous(double k30, double dt) {
  return 1.0 - std::pow(1.0 - k30, dt * 30.0);
}

double SmoothedCamDt(const mcla::kernel::GuestMemoryHeap &mem, double rawDt) {
  if (EnvEnabled("MCLA_NO_CAM_SMOOTH") || rawDt <= 0.0) {
    return rawDt;
  }
  const double clamped = std::clamp(rawDt, 0.001, 0.0667);
  static thread_local double t_emaDt = 0.0;
  static thread_local float t_lastClock = -1.0f;
  const float curClock = ReadF32BE(mem, kGuestTimerBase + 20u);
  if (t_emaDt <= 0.0 || rawDt > 0.25) {
    t_emaDt = clamped;
    t_lastClock = curClock;
  } else if (curClock != t_lastClock) {
    t_emaDt = t_emaDt * 0.75 + clamped * 0.25;
    t_lastClock = curClock;
  }
  return t_emaDt;
}

void RescaleCameraFactor(double *regVal) {
  if (!regVal || !PhysicsContinuousEnabled()) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const double rawDt = static_cast<double>(ReadF32BE(mem, kGuestFrameDelta));
  const double raw = *regVal;
  if (raw <= 0.0 || raw >= 1.0 || rawDt <= 0.0) {
    return;
  }
  const double dt = SmoothedCamDt(mem, rawDt);
  const float fps = ReadF32BE(mem, kGuestFrameRate);
  bool alreadyHalved = static_cast<int>(fps + 0.5f) < 60;
  if (!EnvEnabled("MCLA_NO_CAM_SMOOTH")) {
    static thread_local bool t_halved = true;
    if (fps < 55.0f) {
      t_halved = true;
    } else if (fps > 65.0f) {
      t_halved = false;
    }
    alreadyHalved = t_halved;
  }
  *regVal = PerFrameToContinuous(alreadyHalved ? raw : 0.5 * raw, dt);
}

void RescaleBikeGyroFactor(double *regVal) {
  if (!regVal || !PhysicsContinuousEnabled()) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const double dt = static_cast<double>(ReadF32BE(mem, kGuestFrameDelta));
  const double raw = *regVal;
  if (raw <= 0.0 || raw >= 1.0 || dt <= 0.0) {
    return;
  }
  const float fps = ReadF32BE(mem, kGuestFrameRate);
  const bool alreadyDoubled = static_cast<int>(fps + 0.5f) < 60;
  const double k30 =
      alreadyDoubled ? raw : raw * static_cast<double>(ReadF32BE(mem, kBikeGyroLowRateScale));
  if (k30 <= 0.0 || k30 >= 1.0) {
    return;
  }
  *regVal = PerFrameToContinuous(k30, dt);
}

struct HudDtFeed {
  std::mutex mutex;
  uint32_t context = 0;
  double total = 0.0;
  double consumed = 0.0;
  uint32_t sinceStep = 0;
  bool stepHookActive = false;
};
HudDtFeed g_hudDt;

void ApplyHudCountdownDt(uint32_t ctxPtr, double &f1Val) {
  const double value = f1Val;
  if (!(value >= 0.0 && value < 1.0)) {
    return;
  }
  std::lock_guard<std::mutex> lk(g_hudDt.mutex);
  if (g_hudDt.context != ctxPtr) {
    g_hudDt.context = ctxPtr;
    g_hudDt.total = 0.0;
    g_hudDt.consumed = 0.0;
    g_hudDt.sinceStep = 0;
  }

  if (!g_hudDt.stepHookActive) {
    return;
  }
  g_hudDt.total += value;
  g_hudDt.sinceStep++;
  constexpr uint32_t kHudDtLiveWrites = 100;
  if (g_hudDt.sinceStep <= kHudDtLiveWrites) {
    const double maxSec = std::max(value, static_cast<double>(MCLA_CVAR_GET_FLOAT(mcla_dt_max)));
    const double fed = std::max(value, std::min(g_hudDt.total - g_hudDt.consumed, maxSec));
    f1Val = static_cast<double>(static_cast<float>(fed));
  }
}

HANDLE ReleaseEvent() {
  static HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  return ev;
}

HANDLE PumpWakeEvent() {
  static HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  return ev;
}

struct HrTimer {
  HANDLE handle = CreateWaitableTimerExW(
      nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  ~HrTimer() {
    if (handle) {
      CloseHandle(handle);
    }
  }
};

int64_t QpcNow() {
  LARGE_INTEGER v;
  QueryPerformanceCounter(&v);
  return v.QuadPart;
}

int64_t QpcFreq() {
  static const int64_t freq = [] {
    LARGE_INTEGER v;
    QueryPerformanceFrequency(&v);
    return v.QuadPart > 0 ? v.QuadPart : 1LL;
  }();
  return freq;
}

struct WakeState {
  std::atomic<bool> pumpWaiting{false};
  std::atomic<bool> off{false};
  std::atomic<int64_t> pausedUntilNs{0};
  std::atomic<bool> shutdown{false};
  std::atomic<uint32_t> trips{0};
  std::atomic<uint64_t> waits{0};
  std::atomic<uint64_t> early{0};
  std::atomic<uint64_t> timedOut{0};
  std::atomic<int64_t> lastEarlyNs{0};
  uint64_t steadySeen = 0;
  bool announced = false;
};
WakeState g_wake;

void WakePumpIfWaiting(uint32_t r31) {
  if (!g_wake.pumpWaiting.load(std::memory_order_acquire)) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint8_t ringByte = 0;
  if (!mem.ReadU8(r31 + 199u, &ringByte)) {
    return;
  }
  const uint32_t ring = (static_cast<uint32_t>(ringByte) >> 2) & 0x3FFFFFF8u;
  if (ring != 0u) {
    return;
  }
  HANDLE ev = PumpWakeEvent();
  if (ev) {
    SetEvent(ev);
  }
}

void TripWatchdog(const char *why, uint64_t added, int64_t nowNs) {
  if (g_wake.off.load(std::memory_order_relaxed)) {
    return;
  }
  const uint32_t trips = g_wake.trips.fetch_add(1, std::memory_order_relaxed) + 1;
  const int32_t pauseS = std::clamp(MCLA_CVAR_GET_INT(mcla_pump_wake_pause_s), 0, 3600);
  if (trips == 1 && pauseS > 0) {
    g_wake.pausedUntilNs.store(
        nowNs + static_cast<int64_t>(pauseS) * 1'000'000'000LL,
        std::memory_order_relaxed);
    MCLA_LOG_WARN("PUMP-WAKE: {} ({} underruns); pausing wake-on-demand for {}s "
                  "(early={} timeouts={})",
                  why, added, pauseS, g_wake.early.load(), g_wake.timedOut.load());
    return;
  }
  g_wake.off.store(true, std::memory_order_relaxed);
  MCLA_LOG_WARN("PUMP-WAKE: {} ({} underruns); disabling wake-on-demand for session "
                "(early={} timeouts={} trips={})",
                why, added, g_wake.early.load(), g_wake.timedOut.load(), trips);
}

void CheckAudioWatchdog(int64_t nowNs) {
  const uint64_t steady = mcla::apu::SteadyUnderruns();
  if (g_wake.shutdown.load(std::memory_order_acquire)) {
    g_wake.steadySeen = steady;
    return;
  }
  if (steady != g_wake.steadySeen) {
    const uint64_t added = steady - g_wake.steadySeen;
    g_wake.steadySeen = steady;
    const int64_t lastEarly = g_wake.lastEarlyNs.load(std::memory_order_relaxed);
    if (lastEarly != 0 && (nowNs - lastEarly) < 2'000'000'000LL) {
      TripWatchdog("audio underrun during early pump wake", added, nowNs);
    }
  }
}

bool PumpWait(uint32_t ms) {
  if (ms == 0 || g_wake.off.load(std::memory_order_relaxed) ||
      g_wake.shutdown.load(std::memory_order_acquire)) {
    return false;
  }
  HANDLE ev = PumpWakeEvent();
  if (!ev) {
    return false;
  }
  const int64_t nowNs = SteadyNowNs();
  if (!g_wake.announced) {
    g_wake.announced = true;
    g_wake.steadySeen = mcla::apu::SteadyUnderruns();
    MCLA_LOG_INFO("PUMP-WAKE: active (pause_on_underrun={}s)",
                  MCLA_CVAR_GET_INT(mcla_pump_wake_pause_s));
  }
  const int64_t pausedUntil = g_wake.pausedUntilNs.load(std::memory_order_relaxed);
  if (pausedUntil != 0) {
    if (nowNs < pausedUntil) {
      g_wake.steadySeen = mcla::apu::SteadyUnderruns();
      return false;
    }
    g_wake.pausedUntilNs.store(0, std::memory_order_relaxed);
    g_wake.lastEarlyNs.store(0, std::memory_order_relaxed);
    g_wake.steadySeen = mcla::apu::SteadyUnderruns();
    MCLA_LOG_INFO("PUMP-WAKE: resumed after pause (early={} timeouts={})",
                  g_wake.early.load(), g_wake.timedOut.load());
  }
  CheckAudioWatchdog(nowNs);
  if (g_wake.off.load(std::memory_order_relaxed) ||
      g_wake.pausedUntilNs.load(std::memory_order_relaxed) != 0) {
    return false;
  }
  ResetEvent(ev);
  g_wake.pumpWaiting.store(true, std::memory_order_seq_cst);
  const DWORD waitRes = WaitForSingleObject(ev, ms);
  g_wake.pumpWaiting.store(false, std::memory_order_seq_cst);
  g_wake.waits.fetch_add(1, std::memory_order_relaxed);
  if (waitRes == WAIT_OBJECT_0) {
    g_wake.early.fetch_add(1, std::memory_order_relaxed);
    const int64_t stamp = SteadyNowNs();
    g_wake.lastEarlyNs.store(stamp, std::memory_order_relaxed);
  } else {
    g_wake.timedOut.fetch_add(1, std::memory_order_relaxed);
  }
  return true;
}

struct V3 {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
};

inline float DotV3(const V3 &a, const V3 &b) {
  return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline V3 SubV3(const V3 &a, const V3 &b) {
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}

constexpr int64_t kSweepWindowMs = 100;
constexpr float kSweepMaxGapM = 15.0f;
constexpr float kSweepLateralM = 1.0f;
constexpr float kSweepStillM = 0.01f;

struct SweepLook {
  uint32_t thread = 0;
  uint32_t pc = 0;
  uint32_t subject = 0;
  uint32_t racer = 0;
  V3 end{};
  int64_t atMs = 0;
};

class SweepLookTable {
public:
  static constexpr int kBuckets = 512;
  static constexpr int kWays = 24;

  bool Update(uint32_t thread, uint32_t pc, uint32_t subject, uint32_t racer,
              const V3 &start, const V3 &end, int64_t nowMs, V3 &previous,
              int64_t &gapMs) {
    SweepLook *bucket = m_looks[Bucket(thread, pc, subject, racer)];
    int best = -1;
    float bestD2 = 0.0f;
    int slot = -1;
    const V3 dir = SubV3(end, start);
    const float len2 = DotV3(dir, dir);

    for (int i = 0; i < kWays; ++i) {
      SweepLook &l = bucket[i];
      const bool live = l.atMs != 0 && (nowMs - l.atMs) <= kSweepWindowMs;
      if (!live) {
        if (slot < 0 ||
            (bucket[slot].atMs != 0 &&
             (l.atMs == 0 || l.atMs < bucket[slot].atMs))) {
          slot = i;
        }
        continue;
      }
      if (l.thread != thread || l.pc != pc || l.subject != subject ||
          l.racer != racer) {
        continue;
      }
      if (l.atMs == nowMs) {
        continue;
      }
      const V3 d = SubV3(l.end, start);
      const float d2 = DotV3(d, d);
      if (!(d2 <= kSweepMaxGapM * kSweepMaxGapM)) {
        continue;
      }
      float off2 = d2;
      if (len2 > kSweepStillM * kSweepStillM) {
        const float along = DotV3(d, dir) / len2;
        const V3 lateral{d.x - dir.x * along, d.y - dir.y * along,
                         d.z - dir.z * along};
        off2 = DotV3(lateral, lateral);
      }
      if (!(off2 <= kSweepLateralM * kSweepLateralM)) {
        continue;
      }
      if (best < 0 || d2 < bestD2) {
        best = i;
        bestD2 = d2;
      }
    }

    gapMs = -1;
    if (best >= 0) {
      SweepLook &l = bucket[best];
      previous = l.end;
      gapMs = nowMs - l.atMs;
      l.end = end;
      l.atMs = nowMs;
      return DotV3(SubV3(previous, start), SubV3(end, start)) < 0.0f;
    }

    if (slot < 0) {
      slot = 0;
      for (int i = 1; i < kWays; ++i) {
        if (bucket[i].atMs < bucket[slot].atMs) {
          slot = i;
        }
      }
    }
    SweepLook &l = bucket[slot];
    l.thread = thread;
    l.pc = pc;
    l.subject = subject;
    l.racer = racer;
    l.end = end;
    l.atMs = nowMs;
    return false;
  }

private:
  static uint32_t Bucket(uint32_t thread, uint32_t pc, uint32_t subject,
                         uint32_t racer) {
    uint32_t h = thread * 0x9E3779B1u;
    h = (h ^ (h >> 15)) + pc * 0x85EBCA6Bu;
    h = (h ^ (h >> 13)) + subject * 0xC2B2AE35u;
    h = (h ^ (h >> 16)) + racer * 0x27D4EB2Fu;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return h % kBuckets;
  }

  SweepLook m_looks[kBuckets][kWays]{};
};

std::mutex g_sweepMtx;
SweepLookTable g_sweepLooks;
std::atomic<uint32_t> g_sweepTold[2]{};

int64_t NowSweepMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool PreviousSweepEnd(uint32_t thread, uint32_t pc, uint32_t subject,
                      uint32_t racer, const V3 &start, const V3 &end,
                      V3 &previous, int64_t &gapMs) {
  const int64_t nowMs = NowSweepMs();
  std::lock_guard<std::mutex> lk(g_sweepMtx);
  return g_sweepLooks.Update(thread, pc, subject, racer, start, end, nowMs,
                             previous, gapMs);
}

bool ReadGuestV3(const mcla::kernel::GuestMemoryHeap &mem, uint32_t addr,
                 V3 *out) {
  return mem.ReadF32BE(addr + 0u, &out->x) &&
         mem.ReadF32BE(addr + 4u, &out->y) &&
         mem.ReadF32BE(addr + 8u, &out->z);
}

bool WriteGuestV3(mcla::kernel::GuestMemoryHeap &mem, uint32_t addr,
                  const V3 &v) {
  return WriteF32BE(mem, addr + 0u, v.x) &&
         WriteF32BE(mem, addr + 4u, v.y) &&
         WriteF32BE(mem, addr + 8u, v.z);
}

constexpr uint32_t kPadBase = 0x82905388u;
constexpr uint32_t kPadStride = 64u;
constexpr uint32_t kPadCount = 4u;
constexpr uint32_t kPadButtons = 16u;
constexpr uint64_t kSrcPadTag = 1ull << 56;
constexpr uint64_t kPollerWindowUs = 200'000ull;
constexpr size_t kMaxPolls = 6000;

inline uint64_t SrcPad(uint32_t pad, uint32_t button) {
  return kSrcPadTag | (static_cast<uint64_t>(pad) << 16) | button;
}

struct PadEdgeInfo {
  uint64_t seq = 0;
  uint64_t us = 0;
  bool hasEdge = false;
};

struct PollKey {
  uint32_t thread = 0;
  uint32_t program = 0;
  uint32_t pc = 0;
  uint64_t src = 0;
  bool operator==(const PollKey &o) const {
    return thread == o.thread && program == o.program && pc == o.pc && src == o.src;
  }
};

struct PollKeyHash {
  size_t operator()(const PollKey &k) const {
    uint64_t h = k.src + 0x7F4A7C15ull;
    h = (h ^ k.thread) * 0x9E3779B97F4A7C15ull;
    h = (h ^ k.program) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ k.pc) * 0x94D049BB133111EBull;
    return static_cast<size_t>(h ^ (h >> 32));
  }
};

struct PollState {
  uint64_t lastPollUs = 0;
  uint64_t seenSeq = 0;
  bool hasSeenSeq = false;
};

std::mutex g_latchMtx;
std::unordered_map<uint64_t, PadEdgeInfo> g_padEdges;
std::unordered_map<PollKey, PollState, PollKeyHash> g_padPolls;

struct ScriptSite {
  uint32_t thread = 0;
  uint32_t program = 0;
  uint32_t pc = 0;
};

ScriptSite CurrentScriptSite(const mcla::kernel::GuestMemoryHeap &mem) {
  ScriptSite s;
  s.thread = ReadU32BEOr0(mem, kCurrentScriptThread);
  if (s.thread != 0) {
    s.program = ReadU32BEOr0(mem, s.thread + kScriptThreadProgram);
    s.pc = ReadU32BEOr0(mem, s.thread + kScriptThreadPc);
  }
  return s;
}

void PrunePollsLocked(uint64_t nowUs) {
  for (auto it = g_padPolls.begin(); it != g_padPolls.end();) {
    if (nowUs - it->second.lastPollUs > 5'000'000ull) {
      it = g_padPolls.erase(it);
    } else {
      ++it;
    }
  }
}

bool PadNativePoll(uint32_t pad, uint32_t button, bool real) {
  const int32_t latchMs = ScriptLatchMs();
  if (latchMs <= 0 || pad >= kPadCount || button >= kPadButtons) {
    return false;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const ScriptSite s = CurrentScriptSite(mem);
  const uint64_t src = SrcPad(pad, button);
  const uint64_t nowUs = NowMicros();

  std::lock_guard<std::mutex> lk(g_latchMtx);
  if (g_padPolls.size() > kMaxPolls) {
    PrunePollsLocked(nowUs);
  }
  const PadEdgeInfo &e = g_padEdges[src];
  PollState &st = g_padPolls[PollKey{s.thread, s.program, s.pc, src}];
  bool latched = false;

  if (real) {
    // Guest read the real pad state itself and saw the button down: no latch
    // needed. Remember this edge so a later "up" poll cannot replay it.
    st.seenSeq = e.seq;
    st.hasSeenSeq = e.hasEdge;
  } else if (e.hasEdge && (!st.hasSeenSeq || e.seq != st.seenSeq)) {
    // CONSUME-ONCE per (script thread, program, PC, pad, button, edge seq).
    // The old code re-delivered the SAME edge on every later poll while
    // its update-counter gate still matched the current pad update. The pause menu polls a
    // button several times per frame, so one physical press was reported as
    // two or more (the owner's "counted as two presses" symptom).

    const bool armed = st.lastPollUs != 0 && st.lastPollUs <= e.us &&
                       (e.us - st.lastPollUs) <= kPollerWindowUs;
    const uint64_t ageUs = nowUs >= e.us ? (nowUs - e.us) : 0ull;
    latched = armed && ageUs <= static_cast<uint64_t>(latchMs) * 1000ull;
    st.seenSeq = e.seq;
    st.hasSeenSeq = true;
  }
  st.lastPollUs = nowUs;
  return latched;
}

void ScriptPollBlocked() {
  if (ScriptLatchMs() <= 0) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const ScriptSite site = CurrentScriptSite(mem);
  std::lock_guard<std::mutex> lk(g_latchMtx);
  for (auto &kv : g_padPolls) {
    const PollKey &key = kv.first;
    if (key.thread == site.thread && key.program == site.program && key.pc == site.pc) {
      kv.second.lastPollUs = 0;
    }
  }
}

void UpdatePadProbeLatch(uint32_t padRec) {
  if (ScriptLatchMs() <= 0 || padRec < kPadBase) {
    return;
  }
  const uint32_t off = padRec - kPadBase;
  if ((off % kPadStride) != 0u) {
    return;
  }
  const uint32_t pad = off / kPadStride;
  if (pad >= kPadCount) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint8_t connected = 0;
  if (!mem.ReadU8(padRec + 44u, &connected) || connected == 0) {
    return;
  }
  uint32_t cur = 0;
  uint32_t last = 0;
  if (!mem.ReadU32BE(padRec + 8u, &cur) ||
      !mem.ReadU32BE(padRec + 12u, &last)) {
    return;
  }
  const uint32_t pressed = cur & ~last;
  const uint64_t nowUs = NowMicros();
  if (pressed != 0u) {
    std::lock_guard<std::mutex> lk(g_latchMtx);
    for (uint32_t b = 0; b < kPadButtons; ++b) {
      if ((pressed & (1u << b)) != 0u) {
        PadEdgeInfo &e = g_padEdges[SrcPad(pad, b)];
        ++e.seq;
        e.us = nowUs;
        e.hasEdge = true;
      }
    }
  }
}

}

void MclaApplyLaunchFpsSettings() {
  if (StockFpsTimingForced()) return;

  const char *envName = "MCLA_FPS_CAP";
  const char *cap = std::getenv(envName);
  const bool uncapped = cap && std::strcmp(cap, "uncapped") == 0;
  int32_t target = 0;
  if (uncapped || (TryEnvInt(envName, &target) && target != 0)) {
    target = std::clamp(target, 0, 240);
  } else {
    envName = "MCLA_FPS_LIMIT";
    if (!TryEnvInt(envName, &target) || target == INT32_MIN) return;
    target = std::clamp(target, -1, 240);
  }

  (void)mcla::cvar::CVarSystem::Instance().SetInt("mcla_fps", target);
  MCLA_LOG_INFO("SETTINGS-WIRE: {} -> mcla_fps={}", envName, target);
}

extern "C" bool mcla_poll_wait(uint32_t r31, uint32_t r30, uint32_t r29,
                               uint32_t r26, uint32_t r3) {
  if (!RingWakeEnabled() || g_wake.shutdown.load(std::memory_order_acquire)) {
    return false;
  }
  if (PumpWakeEnabled()) {
    WakePumpIfWaiting(r31);
  }
  if (!PollWaitEnabled()) {
    return false;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  static thread_local HrTimer s_timer;
  if (!s_timer.handle) {
    return false;
  }

  uint8_t ringByte = 0;
  if (!mem.ReadU8(r31 + 199u, &ringByte)) {
    return false;
  }
  const uint32_t ring = (static_cast<uint32_t>(ringByte) >> 2) & 0x3FFFFFF8u;
  const uint32_t ringWordVa = r30 + 4u + ring;
  if (!mem.IsValid(ringWordVa, 4u)) {
    return false;
  }

  const int64_t freq = QpcFreq();
  const int64_t entered = QpcNow();
  const int32_t leftUs = static_cast<int32_t>(r26 - r3);
  if (leftUs <= 0) {
    return true;
  }

  const int64_t clampedUs = std::min<int64_t>(leftUs, 10'000);
  const int64_t deadline = entered + freq * clampedUs / 1'000'000;

  const int32_t spinUs = std::clamp(MCLA_CVAR_GET_INT(mcla_poll_spin_us), 0, 2000);
  const int64_t spinEnd = entered + freq * spinUs / 1'000'000;

  HANDLE release = ReleaseEvent();
  if (!release) {
    return false;
  }
  ResetEvent(release);

  auto wordChanged = [&]() -> bool {
    uint32_t cur = 0;
    return mem.ReadU32BE(ringWordVa, &cur) && cur != r29;
  };

  for (;;) {
    for (int i = 0; i < 16; ++i) {
      if (wordChanged()) {
        return true;
      }
      YieldProcessor();
    }
    const int64_t now = QpcNow();
    if (now >= spinEnd || now >= deadline) {
      break;
    }
  }

  const int32_t tailUs = std::clamp(MCLA_CVAR_GET_INT(mcla_poll_tail_us), 0, 1000);
  const int64_t tailTicks = freq * tailUs / 1'000'000;
  const int64_t now = QpcNow();
  const int64_t sleepTicks = deadline - tailTicks - now;
  if (sleepTicks > freq / 5000) {
    LARGE_INTEGER due;
    due.QuadPart = -(sleepTicks * 10'000'000LL / freq);
    if (SetWaitableTimerEx(s_timer.handle, &due, 0, nullptr, nullptr, nullptr, 0)) {
      const HANDLE handles[2] = {release, s_timer.handle};
      const DWORD woke = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
      if (woke == WAIT_OBJECT_0) {
        CancelWaitableTimer(s_timer.handle);
        return true;
      }
    }
  }

  for (;;) {
    for (int i = 0; i < 16; ++i) {
      if (wordChanged() || g_wake.shutdown.load(std::memory_order_acquire)) {
        return true;
      }
      YieldProcessor();
    }
    if (QpcNow() >= deadline) {
      break;
    }
  }
  return true;
}

extern "C" void mcla_poll_release(uint32_t r6) {
  (void)r6;
  if (!PollWaitEnabled()) {
    return;
  }
  HANDLE ev = ReleaseEvent();
  if (ev) {
    SetEvent(ev);
  }
}

extern "C" bool mcla_poll_tick(uint32_t *ms_inout) {
  if (!ms_inout || !RingWakeEnabled()) {
    return false;
  }
  const uint32_t asked = *ms_inout;
  int32_t cap = MCLA_CVAR_GET_INT(mcla_pump_sleep_max_ms);
  int32_t envCap = 0;
  if (TryEnvInt("MCLA_PUMP_SLEEP_MAX_MS", &envCap)) {
    cap = envCap;
  }
  if (cap >= 0 && asked > static_cast<uint32_t>(cap)) {
    *ms_inout = static_cast<uint32_t>(cap);
  }
  return cap < 0 && PumpWakeEnabled() && PumpWait(asked);
}

extern "C" void MclaPumpWakeShutdownBegins() {
  g_wake.shutdown.store(true, std::memory_order_release);
  if (HANDLE pumpEv = PumpWakeEvent()) {
    SetEvent(pumpEv);
  }
  if (HANDLE relEv = ReleaseEvent()) {
    SetEvent(relEv);
  }
}

extern "C" void mcla_cam_boom_scale_outer(double *f13) {
  RescaleCameraFactor(f13);
}

extern "C" void mcla_cam_boom_scale_inner(double *f0) {
  RescaleCameraFactor(f0);
}

extern "C" void mcla_chassis_filter_scale(double *f0) {
  if (!f0 || !PhysicsContinuousEnabled()) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const double rawDt = static_cast<double>(ReadF32BE(mem, kGuestFrameDelta));
  if (rawDt > 0.0) {
    const double dt = SmoothedCamDt(mem, rawDt);
    *f0 = PerFrameToContinuous(0.10, dt);
  }
}

extern "C" void mcla_bike_gyro_scale_lean(double *f13) {
  RescaleBikeGyroFactor(f13);
}

extern "C" void mcla_bike_gyro_scale_damp(double *f0) {
  RescaleBikeGyroFactor(f0);
}

extern "C" void mcla_trigger_line_extend_stack(uint32_t sp, uint32_t trigger,
                                              uint32_t racer) {
  if (!CheckpointSweepEnabled()) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t thread = ReadU32BEOr0(mem, kCurrentScriptThread);
  if (thread == 0) {
    return;
  }
  const uint32_t pc = ReadU32BEOr0(mem, thread + kScriptThreadPc);
  const uint32_t startPtr = sp + 128u;
  const uint32_t endPtr = sp + 144u;
  V3 start{};
  V3 end{};
  if (!ReadGuestV3(mem, startPtr, &start) || !ReadGuestV3(mem, endPtr, &end)) {
    return;
  }
  V3 previous{};
  int64_t gapMs = -1;
  if (!PreviousSweepEnd(thread, pc, trigger, racer, start, end, previous, gapMs)) {
    return;
  }
  (void)WriteGuestV3(mem, startPtr, previous);
  const uint32_t told = g_sweepTold[1].fetch_add(1, std::memory_order_relaxed) + 1;
  if (told <= 4u) {
    const V3 diff = SubV3(previous, start);
    MCLA_LOG_INFO("SWEEP-TRIGGER #{}: trigger={:08X} gap={}ms ext={:.1f}m",
                  told, trigger, gapMs, std::sqrt(DotV3(diff, diff)));
  }
}

// The guest's checkpoint close path writes [effect+464] = dt and

PPC_FUNC(sub_8247A8D0) {
  const uint32_t site = ctx.lr;
  bool patched = false;
  uint32_t effect = 0;
  float dt = 0.0f;
  float guestFade = 0.0f;
  float fixedFade = 0.0f;

  if (CheckpointEffectFadeEnabled() &&
      (site == 0x82264EF0u || site == 0x82266868u || site == 0x82266D78u)) {
    effect = ctx.r3.u32;
    if (effect >= 0x10000u) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      if (mem.IsValid(effect, 492u)) {
        dt = ReadF32BE(mem, kGuestFrameDelta);
        const float step = ReadF32BE(mem, effect + 464u);
        guestFade = ReadF32BE(mem, effect + 468u);
        if (dt > 0.0f && std::isfinite(dt) && step == dt &&
            guestFade == dt * 25.0f) {
          fixedFade = static_cast<float>(
              std::pow(5.0 / 6.0, static_cast<double>(dt) * 30.0));
          patched = std::isfinite(fixedFade) &&
                    WriteF32BE(mem, effect + 468u, fixedFade);
        }
      }
    }
  }

  __imp__sub_8247A8D0(ctx, base);

  if (patched) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    (void)WriteF32BE(mem, effect + 468u, guestFade);
    static std::atomic<uint32_t> told{0};
    const uint32_t n = told.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4u) {
      MCLA_LOG_INFO("CKPT-FADE #{}: site={:08X} dt={:.6f} guest={:.6f} fixed={:.6f}",
                    n, site, dt, guestFade, fixedFade);
    }
  }
}

PPC_FUNC(sub_821BDA90) {
  if (OriginalTiming()) {
    __imp__sub_821BDA90(ctx, base);
    return;
  }

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t timerObj = ctx.r3.u32;
  if (timerObj == 0u || !mem.IsValid(timerObj, 108u)) {
    __imp__sub_821BDA90(ctx, base);
    return;
  }

  g_engineTimerStarted.store(true, std::memory_order_relaxed);

  if (std::getenv("MCLA_FPS_CAP") != nullptr) {
    static uint64_t s_t0 = 0, s_n = 0;
    static float s_g0 = 0.0f;
    const float g = ReadF32BE(mem, timerObj + 20u);
    const uint64_t now = NowMicros();
    if (s_t0 == 0) {
      s_t0 = now;
      s_g0 = g;
    } else if (++s_n % 600u == 0u && now > s_t0) {
      const double wall = static_cast<double>(now - s_t0) / 1e6;
      MCLA_LOG_INFO("FPS-CAP-RATE frames={} wall={:.2f}s fps={:.1f} guestClock={:.2f}s ratio={:.3f}",
                    s_n, wall, s_n / wall, g - s_g0, (g - s_g0) / wall);
    }
  }
  if (!MCLA_CVAR_GET_BOOL(mcla_pace_at_swap)) {
    WaitForFrameDeadline<kPaceAtTimer>();
  }
  g_limiterRanSinceSwap.store(true, std::memory_order_relaxed);

  uint64_t tbNow = 0;
  do {
    tbNow = mcla_guest_timebase_49875();
  } while ((static_cast<uint32_t>(tbNow)) == 0u);

  uint64_t prevTb = 0;
  (void)mem.ReadU64BE(timerObj + 64u, &prevTb);
  (void)mem.WriteU64BE(timerObj + 64u, tbNow);

  int64_t rawTicks = static_cast<int64_t>(tbNow - prevTb);
  const double maxSec = std::clamp(
      static_cast<double>(MCLA_CVAR_GET_FLOAT(mcla_dt_max)), 0.001, 1.0);
  const int64_t maxTicks = static_cast<int64_t>(maxSec * 49875000.0);
  if (rawTicks < 0) {
    rawTicks = 0;
  } else if (rawTicks > maxTicks) {
    rawTicks = maxTicks;
  }

  const float scale = ReadF32BE(mem, timerObj + 84u);
  const float invFreq = ReadF32BE(mem, kInvTimebaseFreqAddr);
  const float oneF = ReadF32BE(mem, kOneFloatAddr);
  const float zeroF = ReadF32BE(mem, kZeroFloatAddr);

  const float f8 = static_cast<float>(
      static_cast<double>(static_cast<float>(static_cast<double>(rawTicks))) *
      static_cast<double>(invFreq));
  (void)WriteF32BE(mem, timerObj + 92u, f8);

  const double f7 = (ctx.f1.f64 >= 0.0) ? ctx.f1.f64 : static_cast<double>(f8);
  (void)WriteF32BE(mem, timerObj + 100u, static_cast<float>(f7));

  const float f6 =
      static_cast<float>(static_cast<double>(scale) * static_cast<double>(f8));
  (void)WriteF32BE(mem, timerObj + 96u, f6);

  (void)WriteF32BE(mem, timerObj + 88u, static_cast<float>(f7));
  const float f0Dt = static_cast<float>(f7 * static_cast<double>(scale));
  (void)WriteF32BE(mem, timerObj + 104u, f0Dt);
  (void)WriteF32BE(mem, timerObj + 8u, f0Dt);

  uint8_t resetFlag = 0;
  uint8_t unscaledFlag = 0;
  (void)mem.ReadU8(timerObj + 56u, &resetFlag);
  (void)mem.ReadU8(timerObj + 72u, &unscaledFlag);
  const bool updateGameTime = (ctx.r5.u32 & 0xFFu) != 0u;

  if (resetFlag != 0u) {

    uint32_t f60 = 0;
    (void)mem.ReadU32BE(timerObj + 60u, &f60);
    float resetDt = ReadF32BE(mem, timerObj + 32u);
    if (static_cast<int32_t>(f60) == 0 && resetDt == zeroF) {
      const float denom = ReadF32BE(mem, timerObj + 28u);
      resetDt = static_cast<float>(static_cast<double>(oneF) /
                                   static_cast<double>(denom));
    }
    (void)WriteF32BE(mem, timerObj + 8u, resetDt);
    ResetTimerClocks(timerObj);
    if (unscaledFlag == 0u) {
      AdvanceTimerAccum(mem, timerObj, 20u, resetDt, false);
      if (updateGameTime) {
        AdvanceTimerAccum(mem, timerObj, 24u, resetDt, true);
      }
    }
    (void)WriteF32BE(mem, timerObj + 88u, resetDt);
    (void)mem.WriteU8(timerObj + 56u, 0u);
  } else {
    const float prev20 = ReadF32BE(mem, timerObj + 20u);
    (void)WriteF32BE(mem, timerObj + 16u, prev20);

    uint8_t f58 = 0;
    uint32_t f60 = 0;
    (void)mem.ReadU8(timerObj + 58u, &f58);
    (void)mem.ReadU32BE(timerObj + 60u, &f60);

    if (f58 != 0u || static_cast<int32_t>(f60) != 0) {

      const float stepUnscaled = ReadF32BE(mem, timerObj + 88u);
      const float scaledStep = static_cast<float>(
          static_cast<double>(stepUnscaled) * static_cast<double>(scale));
      (void)WriteF32BE(mem, timerObj + 88u, stepUnscaled);
      (void)WriteF32BE(mem, timerObj + 8u, scaledStep);
      AdvanceTimerAccum(mem, timerObj, 20u, scaledStep, false);
      if (updateGameTime) {
        AdvanceTimerAccum(mem, timerObj, 24u, scaledStep, true);
      }
    } else {
      if (unscaledFlag == 0u) {
        AdvanceTimerAccum(mem, timerObj, 20u, f0Dt, false);
        if (updateGameTime) {
          AdvanceTimerAccum(mem, timerObj, 24u, f0Dt, true);
        }
      }

    }
  }

  uint32_t c44 = 0;
  (void)mem.ReadU32BE(timerObj + 44u, &c44);
  (void)mem.WriteU32BE(timerObj + 44u, c44 + 1u);
  if (updateGameTime) {
    uint32_t c48 = 0;
    (void)mem.ReadU32BE(timerObj + 48u, &c48);
    (void)mem.WriteU32BE(timerObj + 48u, c48 + 1u);
  }

  const double minDt = static_cast<double>(ReadF32BE(mem, timerObj + 40u));
  const double maxDt = static_cast<double>(ReadF32BE(mem, timerObj + 36u));
  const double v8 = static_cast<double>(ReadF32BE(mem, timerObj + 8u));
  const double v88 = static_cast<double>(ReadF32BE(mem, timerObj + 88u));

  const double lo8 = (v8 - minDt >= 0.0) ? v8 : minDt;
  const double lo88 = (v88 - minDt >= 0.0) ? v88 : minDt;
  const float clamped8 = static_cast<float>((lo8 - maxDt >= 0.0) ? maxDt : lo8);
  const float clamped88 = static_cast<float>((lo88 - maxDt >= 0.0) ? maxDt : lo88);

  (void)WriteF32BE(mem, timerObj + 8u, clamped8);
  (void)WriteF32BE(mem, timerObj + 88u, clamped88);

  if (unscaledFlag != 0u) {
    AdvanceTimerAccum(mem, timerObj, 20u, clamped8, false);
    if (updateGameTime) {
      AdvanceTimerAccum(mem, timerObj, 24u, clamped8, true);
    }
  }

  const float rate = static_cast<float>(static_cast<double>(oneF) /
                                        static_cast<double>(clamped8));
  (void)WriteF32BE(mem, timerObj + 12u, rate);
}

PPC_FUNC(sub_824199B0) {
  if (OriginalTiming()) {
    __imp__sub_824199B0(ctx, base);
    return;
  }

  const bool timed =
      g_limiterRanSinceSwap.exchange(false, std::memory_order_relaxed);
  if (timed && MCLA_CVAR_GET_BOOL(mcla_pace_at_swap)) {
    WaitForFrameDeadline<kPaceAtSwap>();
  }
  PaceUnlimitedSwap(timed);

  const uint32_t dev = ctx.r3.u32;
  uint32_t savedInterval = 0;
  bool swappedInterval = false;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (MCLA_CVAR_GET_BOOL(mcla_swap_unlock) && dev != 0u &&
      mem.ReadU32BE(dev + 13596u, &savedInterval) && savedInterval == 2u) {
    swappedInterval = mem.WriteU32BE(dev + 13596u, 1u);
  }

  __imp__sub_824199B0(ctx, base);

  if (swappedInterval) {
    (void)mem.WriteU32BE(dev + 13596u, savedInterval);
  }
}

PPC_FUNC(sub_825EE188) {
  if (ctx.lr == 0x822124E4u && PhysicsContinuousEnabled()) {
    ApplyHudCountdownDt(ctx.r3.u32, ctx.f1.f64);
  }
  __imp__sub_825EE188(ctx, base);
}

PPC_FUNC(sub_822653A8) {
  const uint32_t checkpoint = ctx.r3.u32;
  const uint32_t endPtr = ctx.r4.u32;
  const uint32_t startPtr = ctx.r5.u32;
  const uint64_t savedLr = ctx.lr;

  __imp__sub_822653A8(ctx, base);

  if (!CheckpointSweepEnabled() || endPtr < 0x10000u || startPtr < 0x10000u) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t thread = ReadU32BEOr0(mem, kCurrentScriptThread);
  if (thread == 0u) {
    return;
  }
  const uint32_t pc = ReadU32BEOr0(mem, thread + kScriptThreadPc);
  V3 start{};
  V3 end{};
  if (!ReadGuestV3(mem, startPtr, &start) || !ReadGuestV3(mem, endPtr, &end)) {
    return;
  }
  V3 previous{};
  int64_t gapMs = -1;
  const bool behind =
      PreviousSweepEnd(thread, pc, checkpoint, 0u, start, end, previous, gapMs);
  if (!behind || (ctx.r3.u32 & 0xFFu) != 0u) {
    return;
  }

  const uint32_t sp = ctx.r1.u32;
  const uint32_t scratch = (sp - 0x80u) & ~15u;
  uint8_t vecBuf[16] = {};
  if (!mem.ReadBytes(startPtr, vecBuf, 16u) ||
      !mem.WriteBytes(scratch, vecBuf, 16u) ||
      !WriteGuestV3(mem, scratch, previous)) {
    return;
  }

  ctx.r1.u32 = sp - 0x100u;
  ctx.lr = savedLr;
  ctx.r3.u64 = checkpoint;
  ctx.r4.u64 = endPtr;
  ctx.r5.u64 = scratch;
  __imp__sub_822653A8(ctx, base);
  ctx.r1.u32 = sp;
  ctx.lr = savedLr;

  if ((ctx.r3.u32 & 0xFFu) != 0u) {
    ctx.r3.u64 = 1;
    const uint32_t told = g_sweepTold[0].fetch_add(1, std::memory_order_relaxed) + 1;
    if (told <= 4u) {
      const V3 diff = SubV3(previous, start);
      MCLA_LOG_INFO("SWEEP-CKPT #{}: cp={:08X} gap={}ms ext={:.1f}m",
                    told, checkpoint, gapMs, std::sqrt(DotV3(diff, diff)));
    }
  } else {
    ctx.r3.u64 = 0;
  }
}

PPC_FUNC(sub_82256220) {
  if (!PhysicsContinuousEnabled()) {
    __imp__sub_82256220(ctx, base);
    return;
  }

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t obj = ctx.r3.u32;
  const uint64_t savedLr = ctx.lr;

  uint8_t active = 0;
  if (obj == 0u || !mem.ReadU8(obj + 3764u, &active)) {
    __imp__sub_82256220(ctx, base);
    return;
  }
  if (active == 0u) {
    return;
  }

  uint32_t mgr = 0;
  if (mem.ReadU32BE(0x828CCEA0u, &mgr) && mgr != 0u) {
    uint8_t b4 = 0;
    uint8_t b10 = 0;
    if (mem.ReadU8(mgr + 4u, &b4) && b4 != 0u &&
        mem.ReadU8(mgr + 10u, &b10) && b10 == 0u) {
      return;
    }
  }

  bool useUnscaled = false;
  if (ReadU32BEOr0(mem, 0x82874810u) != 0u) {
    useUnscaled = true;
  } else {
    sub_82387A18(ctx, base);
    if ((ctx.r3.u32 & 0xFFu) != 0u) {
      useUnscaled = true;
    } else {
      uint32_t curMs = 0;
      if (mem.ReadU32BE(obj + 3748u, &curMs) && static_cast<int32_t>(curMs) < 0) {
        ctx.r3.u64 = ReadU32BEOr0(mem, 0x8286D8F0u);
        sub_823BB408(ctx, base);
        if ((ctx.r3.u32 & 0xFFu) != 0u) {
          useUnscaled = true;
        }
      }
    }
  }
  ctx.lr = savedLr;

  const float dtSec =
      ReadF32BE(mem, useUnscaled ? (kGuestTimerBase + 100u) : (kGuestTimerBase + 8u));
  const float msPerSec = ReadF32BE(mem, kMsPerSecFloatAddr);
  const float frameMsF32 = static_cast<float>(static_cast<double>(dtSec) *
                                              static_cast<double>(msPerSec));

  static double s_carry = 0.0;
  double wholeMs = static_cast<double>(frameMsF32);
  const double ms = wholeMs + s_carry;
  if (!std::isfinite(ms) || std::fabs(ms) > 1.0e9) {
    s_carry = 0.0;
  } else {
    wholeMs = std::trunc(ms);
    s_carry = ms - wholeMs;
  }

  const int32_t deltaMs = (wholeMs > static_cast<double>(INT_MAX))
                              ? INT_MAX
                              : static_cast<int32_t>(wholeMs);
  uint32_t prevMs = 0;
  (void)mem.ReadU32BE(obj + 3748u, &prevMs);
  (void)mem.WriteU32BE(obj + 3768u, static_cast<uint32_t>(deltaMs));
  (void)mem.WriteU32BE(obj + 3748u, prevMs + static_cast<uint32_t>(deltaMs));
}

PPC_FUNC(sub_822C8AF8) {
  const uint32_t argsVa = ctx.r3.u32;
  __imp__sub_822C8AF8(ctx, base);

  if (ScriptLatchMs() <= 0 || argsVa == 0u) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t retPtr = 0;
  uint32_t argVec = 0;
  uint32_t pad = 0;
  uint32_t btn = 0;
  if (!mem.ReadU32BE(argsVa + 0u, &retPtr) ||
      !mem.ReadU32BE(argsVa + 8u, &argVec) ||
      !mem.ReadU32BE(argVec + 0u, &pad) ||
      !mem.ReadU32BE(argVec + 4u, &btn)) {
    return;
  }
  const bool real = (ctx.r3.u32 & 0xFFu) != 0u;
  if (PadNativePoll(pad, btn, real) && !real) {
    (void)mem.WriteU32BE(retPtr, 1u);
    ctx.r3.u64 = 1;
  }
}

PPC_FUNC(sub_822C7FC8) {
  if (ScriptLatchMs() <= 0) {
    __imp__sub_822C7FC8(ctx, base);
    return;
  }

  const uint32_t player = ctx.r3.u32;
  const uint32_t button = ctx.r4.u32;
  const uint64_t savedLr = ctx.lr;

  sub_82207D30(ctx, base);
  if ((ctx.r3.u32 & 0xFFu) != 0u) {
    ScriptPollBlocked();
    ctx.r3.s64 = 0;
    ctx.lr = savedLr;
    return;
  }

  ctx.r3.u64 = player;
  ctx.r4.u64 = button;
  ctx.lr = savedLr;
  __imp__sub_822C7FC8(ctx, base);

  const bool real = (ctx.r3.u32 & 0xFFu) != 0u;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t p1 = 0;
  uint32_t p2 = 0;
  uint32_t p3 = 0;
  uint32_t padIdx = 0;
  if (mem.ReadU32BE(0x8288E5ACu, &p1) && p1 != 0u &&
      mem.ReadU32BE(p1, &p2) && p2 != 0u &&
      mem.ReadU32BE(p2 + player * 4u, &p3) && p3 != 0u &&
      mem.ReadU32BE(p3 + 4u, &padIdx)) {
    if (PadNativePoll(padIdx, button, real) && !real) {
      ctx.r3.u64 = 1;
    }
  }
  ctx.lr = savedLr;
}

PPC_FUNC(sub_82614D30) {
  const uint32_t padRec = ctx.r3.u32;
  __imp__sub_82614D30(ctx, base);
  if (padRec != 0u) {
    UpdatePadProbeLatch(padRec);
  }
}
