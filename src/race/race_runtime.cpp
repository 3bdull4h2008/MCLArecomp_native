#include "race/race_runtime.h"
#include "race/highland_cut.h"

#include "race/race_course.h"
#include "race/race_overlay.h"
#include "guest_memory.h"
#include "logging.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace mcla::race {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kGameObjectGlobal = 0x8286D804u;
constexpr uint32_t kPlayerPositionOffset = 0x10A0u;
constexpr uint32_t kPlayerVehicleGlobal = 0x8288DCF8u;
constexpr uint32_t kVehicleEntityOffset = 20u;
constexpr uint32_t kEntityMatrixOffset = 144u;
constexpr uint32_t kEntityMatrixPositionOffset = 48u;
constexpr float kDefaultGateRadius = 14.0f;
constexpr float kVerticalTolerance = 5.0f;
constexpr double kPoseSampleSeconds = 1.0 / 120.0;
constexpr double kOverlayRefreshSeconds = 0.1;
constexpr double kAuthoringBannerSeconds = 6.0;
constexpr double kStatusBannerSeconds = 3.0;
constexpr float kHeadingMinMove = 0.6f;
constexpr double kHeadingMinSeconds = 0.12;
constexpr std::size_t kMaxOverlayLines = 10;

enum class Phase { Authoring, ToStart, Racing, Finished };

struct Pose {
    bool valid = false;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    double time = 0.0;
};

Course g_course;
bool g_configured = false;
bool g_loaded = false;
std::filesystem::path g_storageDir;
std::string g_coursePath;

Phase g_phase = Phase::Authoring;
std::size_t g_nextGate = 0;
bool g_startExitSeen = false;
double g_raceStart = 0.0;
double g_finishSeconds = 0.0;
double g_bestBefore = 0.0;
bool g_finishWasBest = false;

Pose g_previousPose;
double g_lastPoseSample = 0.0;
double g_lastOverlayRefresh = 0.0;
bool g_overlayVisible = true;
bool g_active = false;

bool g_haveHeading = false;
float g_headingX = 0.0f;
float g_headingZ = 1.0f;
float g_headingSampleX = 0.0f;
float g_headingSampleZ = 0.0f;
double g_headingSampleTime = 0.0;

std::wstring g_bannerText;
double g_bannerUntil = 0.0;

double NowSeconds() {
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

template <typename... Args>
void RaceEvent(fmt::format_string<Args...> format, Args&&... args) {
    static const bool trace = [] {
        const char* value = std::getenv("MCLA_RACE_TRACE");
        return value && value[0] == '1';
    }();
    if (trace) {
        const std::string row = fmt::format(format, std::forward<Args>(args)...);
        std::fprintf(stdout, "%s\n", row.c_str());
        std::fflush(stdout);
    } else {
        MCLA_LOG_INFO(format, std::forward<Args>(args)...);
    }
}

std::wstring Widen(const std::string& text) {
    return std::wstring(text.begin(), text.end());
}

bool ReadFloatTriplet(uint32_t address, float out[3]) {
    if (address > 0xFFFFFFF0u - 16u) return false;
    mcla::native::GuestMemoryView& memory = mcla::native::GetActiveGuestMemoryView();
    uint8_t raw[16] = {};
    if (memory.ReadBytes(address, raw, 16)) {
        for (int i = 0; i < 3; ++i) {
            const uint32_t bits = (static_cast<uint32_t>(raw[i * 4 + 0]) << 24) |
                                  (static_cast<uint32_t>(raw[i * 4 + 1]) << 16) |
                                  (static_cast<uint32_t>(raw[i * 4 + 2]) << 8) |
                                  static_cast<uint32_t>(raw[i * 4 + 3]);
            std::memcpy(&out[i], &bits, sizeof(float));
        }
        return true;
    }
    for (int i = 0; i < 3; ++i) {
        if (!memory.ReadF32BE(address + static_cast<uint32_t>(i * 4), &out[i])) return false;
    }
    return true;
}

bool PlausiblePosition(const float position[3]) {
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(position[i])) return false;
    if (std::fabs(position[0]) > 200000.0f || std::fabs(position[2]) > 200000.0f) return false;
    if (std::fabs(position[1]) > 20000.0f) return false;
    return std::fabs(position[0]) + std::fabs(position[1]) + std::fabs(position[2]) > 0.001f;
}

bool ReadGameObjectPosition(float out[3]) {
    mcla::native::GuestMemoryView& memory = mcla::native::GetActiveGuestMemoryView();
    uint32_t object = 0;
    if (!memory.ReadU32BE(kGameObjectGlobal, &object)) return false;
    if (object < 0x10000u || object > 0xFFFFFFF0u - (kPlayerPositionOffset + 16u)) return false;
    return ReadFloatTriplet(object + kPlayerPositionOffset, out);
}

bool ReadVehiclePosition(float out[3]) {
    mcla::native::GuestMemoryView& memory = mcla::native::GetActiveGuestMemoryView();
    uint32_t vehicle = 0;
    if (!memory.ReadU32BE(kPlayerVehicleGlobal, &vehicle)) return false;
    if (vehicle < 0x10000u || vehicle > 0xFFFFFFF0u - (kVehicleEntityOffset + 4u)) return false;
    uint32_t entity = 0;
    if (!memory.ReadU32BE(vehicle + kVehicleEntityOffset, &entity)) return false;
    if (entity < 0x10000u ||
        entity > 0xFFFFFFF0u - (kEntityMatrixOffset + kEntityMatrixPositionOffset + 16u))
        return false;
    return ReadFloatTriplet(entity + kEntityMatrixOffset + kEntityMatrixPositionOffset, out);
}

bool ReadPosition(float out[3]) {
    static const bool gameOnly = [] {
        const char* value = std::getenv("MCLA_RACE_POSE");
        return value && std::strcmp(value, "game") == 0;
    }();
    if (!gameOnly && ReadVehiclePosition(out) && PlausiblePosition(out)) return true;
    return ReadGameObjectPosition(out) && PlausiblePosition(out);
}

float DistanceXZ(float ax, float az, float bx, float bz) {
    const float dx = ax - bx;
    const float dz = az - bz;
    return std::sqrt(dx * dx + dz * dz);
}

bool InsideGate(const Gate& gate, const Pose& pose) {
    if (!pose.valid) return false;
    if (std::fabs(pose.y - gate.y) > kVerticalTolerance) return false;
    return DistanceXZ(pose.x, pose.z, gate.x, gate.z) <= gate.radius;
}

void SetBanner(const std::wstring& text, double now, double seconds) {
    g_bannerText = text;
    g_bannerUntil = now + seconds;
}

void SaveCourse() {
    std::string error;
    if (!SaveCourseFile(g_coursePath, g_course, error))
        MCLA_LOG_WARN("RACE-SAVE fail path={} error={}", g_coursePath, error);
}

void EnsureLoaded() {
    if (!g_configured) Configure(std::filesystem::current_path() / "cache");
    if (g_loaded) return;
    g_loaded = true;
    std::string error;
    if (LoadCourseFile(g_coursePath, g_course, error)) {
        MCLA_LOG_INFO("RACE-LOAD path={} gates={} best={}", g_coursePath, g_course.gates.size(),
                      g_course.bestValid ? FormatRaceTime(g_course.bestSeconds) : "none");
    } else {
        std::error_code ec;
        const char* builtin = std::getenv("MCLA_RACE_BUILTIN");
        const bool useBuiltin = !builtin || std::strcmp(builtin, "0") != 0;
        if (!std::filesystem::exists(g_coursePath, ec) && !ec) {
            if (useBuiltin) {
                g_course.gates.assign(kHighlandCut.begin(), kHighlandCut.end());
                RaceEvent("RACE-LOAD builtIn={} gates={}", kHighlandCutName, g_course.gates.size());
            } else {
                MCLA_LOG_INFO("RACE-LOAD no saved course path={} builtIn=disabled", g_coursePath);
            }
        } else {
            MCLA_LOG_WARN("RACE-LOAD fail path={} error={}", g_coursePath, error);
        }
    }
}

void UpdateHeading(const Pose& pose, double now) {
    if (g_headingSampleTime <= 0.0) {
        g_headingSampleX = pose.x;
        g_headingSampleZ = pose.z;
        g_headingSampleTime = now;
        return;
    }
    const float dx = pose.x - g_headingSampleX;
    const float dz = pose.z - g_headingSampleZ;
    const float distanceSq = dx * dx + dz * dz;
    if (distanceSq >= kHeadingMinMove * kHeadingMinMove &&
        now - g_headingSampleTime >= kHeadingMinSeconds) {
        const float length = std::sqrt(distanceSq);
        g_headingX = dx / length;
        g_headingZ = dz / length;
        g_haveHeading = true;
        g_headingSampleX = pose.x;
        g_headingSampleZ = pose.z;
        g_headingSampleTime = now;
    }
}

int BearingDegrees(const Pose& pose, const Gate& gate, bool& haveBearing) {
    haveBearing = false;
    if (!g_haveHeading) return 0;
    float tx = gate.x - pose.x;
    float tz = gate.z - pose.z;
    const float length = std::sqrt(tx * tx + tz * tz);
    if (length < 0.01f) return 0;
    tx /= length;
    tz /= length;
    const float dot = g_headingX * tx + g_headingZ * tz;
    const float cross = g_headingZ * tx - g_headingX * tz;
    haveBearing = true;
    return static_cast<int>(std::lround(std::atan2(cross, dot) * 57.2957795f));
}

void BeginToStart(double now) {
    g_phase = Phase::ToStart;
    g_nextGate = 0;
    g_raceStart = 0.0;
    g_finishSeconds = 0.0;
    g_startExitSeen = g_previousPose.valid && !InsideGate(g_course.gates.front(), g_previousPose);
    SetBanner(L"TIME TRIAL ARMED - CROSS THE START GATE", now, 4.0);
    RaceEvent("RACE-ARM gates={} startInside={}", g_course.gates.size(),
                  g_startExitSeen ? 0 : 1);
}

void FinishRace(const Pose& previous, const Pose& current, float segmentT) {
    const double span = current.time - previous.time;
    const double crossingTime = current.time - span * static_cast<double>(1.0f - segmentT);
    double total = crossingTime - g_raceStart;
    if (!std::isfinite(total) || total < 0.0) total = current.time - g_raceStart;
    g_finishSeconds = total;
    g_bestBefore = g_course.bestSeconds;
    g_finishWasBest = !g_course.bestValid || total < g_course.bestSeconds;
    if (g_finishWasBest) {
        g_course.bestValid = true;
        g_course.bestSeconds = total;
        SaveCourse();
    }
    g_phase = Phase::Finished;
    RaceEvent("RACE-FINISH time={} best={} newBest={} gates={}", FormatRaceTime(total),
                  g_course.bestValid ? FormatRaceTime(g_course.bestSeconds) : "none",
                  g_finishWasBest ? 1 : 0, g_course.gates.size());
}

void AdvanceToStart(const Pose& previous, const Pose& current, double now) {
    const Gate& start = g_course.gates.front();
    if (!g_startExitSeen) {
        if (!InsideGate(start, current)) {
            g_startExitSeen = true;
            SetBanner(L"CROSS THE START GATE TO BEGIN", now, kStatusBannerSeconds);
        }
        return;
    }
    const Crossing crossing =
        SweptGateCrossing(start, previous.x, previous.z, current.x, current.z, previous.y,
                          current.y, kVerticalTolerance);
    if (!crossing.hit) return;
    const double span = current.time - previous.time;
    g_raceStart = current.time - span * static_cast<double>(1.0f - crossing.segmentT);
    g_phase = Phase::Racing;
    g_nextGate = 1;
    SetBanner(L"GO", now, 1.5);
    RaceEvent("RACE-START gate=0 pos=({:.1f},{:.1f},{:.1f})", current.x, current.y, current.z);
}

void AdvanceRacing(const Pose& previous, const Pose& current, double now) {
    if (g_course.gates.size() < 2) return;
    const bool finalLeg = g_nextGate + 1 == g_course.gates.size();
    const Gate& target = g_course.gates[g_nextGate];
    const Crossing crossing =
        SweptGateCrossing(target, previous.x, previous.z, current.x, current.z, previous.y,
                          current.y, kVerticalTolerance);
    if (!crossing.hit) return;

    if (finalLeg) {
        FinishRace(previous, current, crossing.segmentT);
        return;
    }

    RaceEvent("RACE-GATE index={} time={} dist={:.1f}", g_nextGate,
                  FormatRaceTime(current.time - g_raceStart), crossing.distance);
    ++g_nextGate;
    SetBanner(L"CHECKPOINT CLEARED", now, 1.2);
}

void Advance(const Pose& current, double now) {
    const Pose previous = g_previousPose;
    if (!previous.valid || now - previous.time > 0.5 ||
        DistanceXZ(previous.x, previous.z, current.x, current.z) > 45.0f) return;
    if (g_phase == Phase::ToStart) AdvanceToStart(previous, current, now);
    else if (g_phase == Phase::Racing) AdvanceRacing(previous, current, now);
}

void PushLine(std::vector<overlay::Line>& lines, const std::string& text, uint8_t r, uint8_t g,
              uint8_t b) {
    if (lines.size() >= kMaxOverlayLines) return;
    overlay::Line line;
    line.text = Widen(text);
    line.r = r;
    line.g = g;
    line.b = b;
    lines.push_back(std::move(line));
}

std::vector<overlay::Line> BuildLines(double now) {
    std::vector<overlay::Line> lines;
    char buffer[192];
    const uint8_t kBrightR = 238, kBrightG = 241, kBrightB = 246;
    const uint8_t kDimR = 168, kDimG = 176, kDimB = 188;
    const uint8_t kGoodR = 118, kGoodG = 218, kGoodB = 142;
    const uint8_t kWarnR = 250, kWarnG = 192, kWarnB = 96;
    const std::size_t total = g_course.gates.size();
    const std::size_t checkpoints = total > 0 ? total - 1 : 0;

    if (g_phase == Phase::Authoring) {
        std::snprintf(buffer, sizeof(buffer), "CHECKPOINTS AUTHORED %zu", total);
        PushLine(lines, buffer, kBrightR, kBrightG, kBrightB);
        if (g_course.bestValid)
            std::snprintf(buffer, sizeof(buffer), "BEST %s",
                          FormatRaceTime(g_course.bestSeconds).c_str());
        else
            std::snprintf(buffer, sizeof(buffer), "BEST --:--.---");
        PushLine(lines, buffer, kDimR, kDimG, kDimB);
        PushLine(lines, "F6 ADD CHECKPOINT AT CAR", kDimR, kDimG, kDimB);
        PushLine(lines, "SHIFT+F6 UNDO    SHIFT+F7 CLEAR", kDimR, kDimG, kDimB);
        if (CourseStartable(g_course))
            PushLine(lines, "F7 START TIME TRIAL", kGoodR, kGoodG, kGoodB);
        else
            PushLine(lines, "AUTHOR AT LEAST 2 CHECKPOINTS", kWarnR, kWarnG, kWarnB);
    } else if (g_phase == Phase::ToStart) {
        const Gate& start = g_course.gates.front();
        const float distance = g_previousPose.valid
                                   ? DistanceXZ(g_previousPose.x, g_previousPose.z, start.x, start.z)
                                   : 0.0f;
        PushLine(lines, "DRIVE TO THE START GATE", kBrightR, kBrightG, kBrightB);
        std::snprintf(buffer, sizeof(buffer), "START %d m", static_cast<int>(std::lround(distance)));
        PushLine(lines, buffer, kGoodR, kGoodG, kGoodB);
        bool haveBearing = false;
        const int bearing = g_previousPose.valid ? BearingDegrees(g_previousPose, start, haveBearing) : 0;
        if (haveBearing)
            std::snprintf(buffer, sizeof(buffer), "BEARING %+d DEG", bearing);
        else
            std::snprintf(buffer, sizeof(buffer), "BEARING --");
        PushLine(lines, buffer, kDimR, kDimG, kDimB);
        PushLine(lines, "TIMER STARTS WHEN YOU CROSS START", kDimR, kDimG, kDimB);
        if (!g_startExitSeen) PushLine(lines, "LEAVE THE START CIRCLE FIRST", kWarnR, kWarnG, kWarnB);
    } else if (g_phase == Phase::Racing) {
        std::snprintf(buffer, sizeof(buffer), "TIME %s",
                      FormatRaceTime(now - g_raceStart).c_str());
        PushLine(lines, buffer, kBrightR, kBrightG, kBrightB);
        const bool finalLeg = g_nextGate + 1 == total;
        const Gate& target = g_course.gates[g_nextGate];
        if (finalLeg)
            std::snprintf(buffer, sizeof(buffer), "FINAL LEG");
        else
            std::snprintf(buffer, sizeof(buffer), "CHECKPOINT %zu OF %zu", g_nextGate, checkpoints);
        PushLine(lines, buffer, kDimR, kDimG, kDimB);
        const float distance = g_previousPose.valid
                                   ? DistanceXZ(g_previousPose.x, g_previousPose.z, target.x, target.z)
                                   : 0.0f;
        bool haveBearing = false;
        const int bearing = g_previousPose.valid ? BearingDegrees(g_previousPose, target, haveBearing) : 0;
        if (finalLeg)
            std::snprintf(buffer, sizeof(buffer), "FINISH %d m", static_cast<int>(std::lround(distance)));
        else
            std::snprintf(buffer, sizeof(buffer), "NEXT %d m", static_cast<int>(std::lround(distance)));
        PushLine(lines, buffer, kGoodR, kGoodG, kGoodB);
        if (haveBearing)
            std::snprintf(buffer, sizeof(buffer), "BEARING %+d DEG", bearing);
        else
            std::snprintf(buffer, sizeof(buffer), "BEARING --");
        PushLine(lines, buffer, kDimR, kDimG, kDimB);
        if (g_course.bestValid)
            std::snprintf(buffer, sizeof(buffer), "BEST %s",
                          FormatRaceTime(g_course.bestSeconds).c_str());
        else
            std::snprintf(buffer, sizeof(buffer), "BEST --:--.---");
        PushLine(lines, buffer, kDimR, kDimG, kDimB);
    } else {
        if (g_finishWasBest)
            std::snprintf(buffer, sizeof(buffer), "FINISH %s  NEW BEST",
                          FormatRaceTime(g_finishSeconds).c_str());
        else
            std::snprintf(buffer, sizeof(buffer), "FINISH %s",
                          FormatRaceTime(g_finishSeconds).c_str());
        PushLine(lines, buffer, g_finishWasBest ? kGoodR : kBrightR,
                 g_finishWasBest ? kGoodG : kBrightG, g_finishWasBest ? kGoodB : kBrightB);
        if (g_finishWasBest && g_bestBefore > 0.0)
            std::snprintf(buffer, sizeof(buffer), "PREVIOUS BEST %s",
                          FormatRaceTime(g_bestBefore).c_str());
        else
            std::snprintf(buffer, sizeof(buffer), "BEST %s",
                          FormatRaceTime(g_course.bestSeconds).c_str());
        PushLine(lines, buffer, kDimR, kDimG, kDimB);
        PushLine(lines, "F7 RESTART    F6 AUTHOR MORE", kDimR, kDimG, kDimB);
    }

    if (now < g_bannerUntil && !g_bannerText.empty()) {
        overlay::Line banner;
        banner.text = g_bannerText;
        banner.r = kWarnR;
        banner.g = kWarnG;
        banner.b = kWarnB;
        if (lines.size() < kMaxOverlayLines) lines.push_back(std::move(banner));
    }
    return lines;
}

void RefreshOverlay(void* hostWindow, double now) {
    if (!g_overlayVisible) {
        overlay::Hide();
        return;
    }
    const bool transient = g_phase == Phase::Authoring && now >= g_bannerUntil;
    if (transient) {
        overlay::Hide();
        return;
    }
    const bool highland = std::equal(g_course.gates.begin(), g_course.gates.end(),
                                    kHighlandCut.begin(), kHighlandCut.end(), [](const Gate& a, const Gate& b) {
        return a.x == b.x && a.y == b.y && a.z == b.z && a.radius == b.radius;
    });
    overlay::Show(hostWindow, highland ? L"HIGHLAND CUT" : L"MCLA TIME TRIAL", BuildLines(now));
}

}

void Configure(const std::filesystem::path& cacheRoot) {
    g_storageDir = cacheRoot / "race";
    const char* course = std::getenv("MCLA_RACE_COURSE_PATH");
    g_coursePath = course && *course ? course : (g_storageDir / "course.txt").string();
    g_configured = true;
    g_loaded = false;
    MCLA_LOG_INFO("RACE-CONFIG path={}", g_coursePath);
}

void OnCommand(Command command) {
    EnsureLoaded();
    const double now = NowSeconds();
    if (!g_active) {
        g_active = true;
        float position[3] = {};
        if (ReadPosition(position) && PlausiblePosition(position))
            g_previousPose = Pose{true, position[0], position[1], position[2], now};
    }

    switch (command) {
    case Command::AddGate: {
        if (g_phase == Phase::Racing || g_phase == Phase::ToStart) {
            SetBanner(L"FINISH OR RESTART BEFORE EDITING THE COURSE", now, kStatusBannerSeconds);
            break;
        }
        g_phase = Phase::Authoring;
        if (!g_previousPose.valid) {
            SetBanner(L"NO CAR POSITION YET - DRIVE IN FREE ROAM", now, kStatusBannerSeconds);
            break;
        }
        const float x = g_previousPose.x;
        const float y = g_previousPose.y;
        const float z = g_previousPose.z;
        if (!g_course.gates.empty() &&
            !GatesSeparated(Gate{x, y, z, kDefaultGateRadius}, g_course.gates.back(),
                            kMinGateSpacing)) {
            char buffer[128];
            std::snprintf(buffer, sizeof(buffer), "TOO CLOSE TO THE LAST GATE - DRIVE %.0f m MORE",
                          static_cast<double>(kMinGateSpacing));
            SetBanner(Widen(buffer), now, kStatusBannerSeconds);
            break;
        }
        if (!AddGate(g_course, x, y, z, kDefaultGateRadius)) {
            SetBanner(L"GATE NOT ADDED - LIMIT OR INVALID POSITION", now, kStatusBannerSeconds);
            break;
        }
        SaveCourse();
        SetBanner(L"CHECKPOINT ADDED", now, kAuthoringBannerSeconds);
        MCLA_LOG_INFO("RACE-ADD index={} pos=({:.2f},{:.2f},{:.2f}) radius={:.1f} count={}",
                      g_course.gates.size() - 1, x, y, z, kDefaultGateRadius,
                      g_course.gates.size());
        break;
    }
    case Command::RemoveLastGate:
        if (g_phase == Phase::Racing || g_phase == Phase::ToStart) {
            SetBanner(L"FINISH OR RESTART BEFORE EDITING THE COURSE", now, kStatusBannerSeconds);
            break;
        }
        g_phase = Phase::Authoring;
        if (RemoveLastGate(g_course)) {
            SaveCourse();
            SetBanner(L"LAST CHECKPOINT REMOVED", now, kAuthoringBannerSeconds);
            MCLA_LOG_INFO("RACE-REMOVE count={}", g_course.gates.size());
        } else {
            SetBanner(L"NOTHING TO REMOVE", now, kStatusBannerSeconds);
        }
        break;
    case Command::ClearCourse:
        if (g_phase == Phase::Racing || g_phase == Phase::ToStart) {
            SetBanner(L"FINISH OR RESTART BEFORE EDITING THE COURSE", now, kStatusBannerSeconds);
            break;
        }
        g_phase = Phase::Authoring;
        ClearCourse(g_course);
        SaveCourse();
        SetBanner(L"COURSE CLEARED", now, kAuthoringBannerSeconds);
        MCLA_LOG_INFO("RACE-CLEAR");
        break;
    case Command::StartOrRestart:
        if (!CourseStartable(g_course)) {
            SetBanner(L"NEED AT LEAST 2 CHECKPOINTS", now, kStatusBannerSeconds);
            break;
        }
        BeginToStart(now);
        break;
    case Command::ToggleOverlay:
        g_overlayVisible = !g_overlayVisible;
        MCLA_LOG_INFO("RACE-OVERLAY visible={}", g_overlayVisible ? 1 : 0);
        break;
    }
}

void Tick(void* hostWindow) {
    static const bool autoArm = [] {
        const char* value = std::getenv("MCLA_RACE_AUTO_ARM");
        return value && value[0] == '1';
    }();
    const double now = NowSeconds();
    if (!g_active) {
        if (!autoArm || now - g_lastPoseSample < 0.1) return;
        g_lastPoseSample = now;
        float position[3] = {};
        if (!ReadPosition(position) || !PlausiblePosition(position)) return;
        OnCommand(Command::StartOrRestart);
        return;
    }

    if (now - g_lastPoseSample >= kPoseSampleSeconds) {
        g_lastPoseSample = now;
        float position[3] = {};
        Pose pose;
        pose.time = now;
        if (ReadPosition(position) && PlausiblePosition(position)) {
            pose.valid = true;
            pose.x = position[0];
            pose.y = position[1];
            pose.z = position[2];
            UpdateHeading(pose, now);
            Advance(pose, now);
            g_previousPose = pose;
        } else {
            g_previousPose = Pose{};
            g_previousPose.time = now;
        }
    }

    if (now - g_lastOverlayRefresh >= kOverlayRefreshSeconds) {
        g_lastOverlayRefresh = now;
        RefreshOverlay(hostWindow, now);
    }
}

void Shutdown() {
    overlay::Shutdown();
    g_previousPose = Pose{};
    g_bannerText.clear();
    g_phase = Phase::Authoring;
    g_nextGate = 0;
}

}
