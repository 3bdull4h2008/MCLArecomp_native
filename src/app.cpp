#ifdef MCLA_PGO_GEN
extern "C" int __llvm_profile_write_file(void);
#endif
#include "diag_threads.h"
#include <cpu/ppc_context.h>
#include "app.h"
#include "logging.h"
#include "patches.h"
#include "boot_host.h"
#include "native_renderer.h"
#include "renderer_mode.h"
#include "render_thread.h"
#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "fs/vfs_rpf.h"
#include "kernel/memory.h"
#include "kernel/xam.h"
#include "apu/audio.h"
#include "hooks/hooks.h"
#include "common/generated_settings_manifest.h"
#include "renderer/mod_textures.h"
#include "race/race_runtime.h"

void StartGpuContextPoller();
void MclaApplyLaunchFpsSettings();
bool MclaOptionsPointerAvailable();
void MclaOptionsPointer(float x, float y, int width, int height, bool activate);
void MclaClearOptionsPointer();

bool McHasUnclosedSaveBackups();
bool McHasOpenContentWriteHandles();

extern "C" void MclaPumpWakeShutdownBegins();

#include <fmt/format.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>

namespace mcla {

MCLA_CVAR_BOOL(mcla_hide_cursor, true, "Controls", "Auto-hide the mouse cursor after idle / on gamepad input");

MCLA_CVAR_BOOL(mcla_settings_menu, true, "UI", "In-game PC settings menu");

MCLA_CVAR_BOOL(mcla_race_shadows, true, "Display", "Dynamic race shadows (game dev switch noraceshadows when off)");
MCLA_CVAR_BOOL(mcla_fast_car_shadows, false, "Display", "Fast (cheaper) car shadows");
MCLA_CVAR_BOOL(mcla_foliage_impostors, true, "Display", "Foliage impostors for distant trees");
MCLA_CVAR_BOOL(mcla_fullscreen_blur, true, "Display", "Fullscreen blur post effect");
MCLA_CVAR_BOOL(mcla_ambient_occlusion, true, "Display", "Ambient occlusion (game dev switch noao when off)");
MCLA_CVAR_BOOL(mcla_shadows, true, "Display", "Guest shadows (game dev switch noshadows when off)");

MCLA_CVAR_STRING(mcla_profile_name, "SWA", "Profile", "Synthetic local profile name (startup only)");
MCLA_CVAR_BOOL(mcla_depth_of_field, true, "Display", "Depth of field (live toggle)");
MCLA_CVAR_STRING(display_mode, "windowed", "Display", "Window mode: windowed | fullscreen | borderless | borderless_fullscreen");
MCLA_CVAR_BOOL(fullscreen, false, "Display", "Fullscreen window (live toggle)");
MCLA_CVAR_BOOL(vsync, false, "Display", "D3D12 present vsync (live toggle)");
MCLA_CVAR_INT(resolution_scale, 1, "Display", "Internal render scale 1..3 (next start)");
MCLA_CVAR_FLOAT(mcla_lod_scale, 1.0f, "Display", "Guest LOD distance scale (next start)");
MCLA_CVAR_INT(mcla_texture_cache_soft_mb, 3072, "Performance", "Texture cache soft budget in MB (next start)");
MCLA_CVAR_INT(mcla_texture_cache_hard_mb, 3584, "Performance", "Texture cache hard budget in MB (next start)");
MCLA_CVAR_STRING(mcla_button_prompts, "auto", "Controls", "Button prompts: auto (Xbox fallback) | xbox | playstation");
MCLA_CVAR_STRING(mcla_intro, "normal", "Controls", "Intro: normal | skip (next start)");
MCLA_CVAR_BOOL(mcla_render_2stage, true, "Performance", "Two-stage render pipeline (next start)");
MCLA_CVAR_BOOL(mcla_lean_census, true, "Performance", "Lean shared census counters (next start)");
MCLA_CVAR_BOOL(mcla_lean_copy, true, "Performance", "Lean per-draw copy path (next start)");
MCLA_CVAR_STRING(mcla_quality_preset, "custom", "Display", "Quality preset: custom | low | medium | high | ultra (writes the rows it covers)");
MCLA_CVAR_INT(mcla_anisotropic_filter, 0, "Display", "Anisotropic filtering: 0 = game decides, 2 | 4 | 8 | 16 = forced on trilinear samplers (live)");
MCLA_CVAR_BOOL(mcla_widescreen_hud, true, "Display", "Widescreen: keep swf HUD/menus in a centred 16:9 area (live)");

struct QualityPreset {
    const char* name;
    int scale;
    bool motionBlur, dof, ao, shadows, raceShadows, fastCarShadows;
    float lod;
    int aniso;
};
static const QualityPreset kQualityPresets[] = {
    {"low", 1, false, false, false, false, false, true, 0.75f, 0},
    {"medium", 1, true, true, false, true, true, true, 1.0f, 4},
    {"high", 1, true, true, true, true, true, false, 1.0f, 8},
    {"ultra", 2, true, true, true, true, true, false, 1.5f, 16},
};

static void ApplyQualityPreset(std::string_view name) {
    for (const auto& p : kQualityPresets) {
        if (name != p.name) continue;
        auto& cv = mcla::cvar::CVarSystem::Instance();
        (void)cv.SetInt("resolution_scale", p.scale);
        (void)cv.SetBool("mcla_motion_blur", p.motionBlur);
        (void)cv.SetBool("mcla_depth_of_field", p.dof);
        (void)cv.SetBool("mcla_ambient_occlusion", p.ao);
        (void)cv.SetBool("mcla_shadows", p.shadows);
        (void)cv.SetBool("mcla_race_shadows", p.raceShadows);
        (void)cv.SetBool("mcla_fast_car_shadows", p.fastCarShadows);
        (void)cv.SetFloat("mcla_lod_scale", p.lod);
        (void)cv.SetInt("mcla_anisotropic_filter", p.aniso);
        MCLA_LOG_ERROR("SETTINGS-MENU: quality preset {} -> scale={} motion_blur={} dof={} ao={} shadows={} race_shadows={} fast_car_shadows={} lod={:.2f} aniso={}",
                       p.name, p.scale, p.motionBlur, p.dof, p.ao, p.shadows, p.raceShadows,
                       p.fastCarShadows, p.lod, p.aniso);
        return;
    }
}

static bool MenuEnvBridgeDisabled() {
    static const bool disabled = [] {
        const char* e = std::getenv("MCLA_NO_MENU_ENV_BRIDGE");
        return e != nullptr && e[0] == '1';
    }();
    return disabled;
}

static bool MenuDisplayApplyDisabled() {
    static const bool disabled = [] {
        const char* e = std::getenv("MCLA_NO_MENU_DISPLAY_APPLY");
        return e != nullptr && e[0] == '1';
    }();
    return disabled;
}

static std::string SanitizeProfileName(std::string_view value) {
    std::string out;
    for (unsigned char c : value) {
        if (c >= 0x20u && c < 0x7Fu && out.size() < 15u) out.push_back(static_cast<char>(c));
    }
    return out;
}

static int s_envRenderScale = 0;

static void SetProcessEnv(const char* name, const char* value) {
    (void)SetEnvironmentVariableA(name, value);
    (void)_putenv_s(name, value ? value : "");
}

static bool UnquoteTomlValue(std::string_view value, std::string& out) {
    const size_t first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return false;
    value = value.substr(first);
    const size_t last = value.find_last_not_of(" \t\r");
    if (last == std::string_view::npos) return false;
    value = value.substr(0, last + 1u);
    if (value.size() < 2u || value.front() != '"' || value.back() != '"') return false;
    out.clear();
    for (size_t i = 1; i + 1 < value.size(); ++i) {
        if (value[i] == '\\' && i + 2 < value.size() &&
            (value[i + 1] == '"' || value[i + 1] == '\\')) {
            out.push_back(value[++i]);
        } else {
            out.push_back(value[i]);
        }
    }
    return true;
}

static void NormalizeQuotedMenuConfig(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in.is_open()) return;
    auto& cv = mcla::cvar::CVarSystem::Instance();
    size_t changed = 0;
    std::string line;
    while (std::getline(in, line)) {
        const size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == '#') continue;
        const size_t eq = line.find('=', start);
        if (eq == std::string::npos) continue;
        std::string key = line.substr(start, eq - start);
        while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back()))) key.pop_back();
        std::string value;
        if (!cv.Has(key.c_str()) || !UnquoteTomlValue(std::string_view(line).substr(eq + 1u), value)) continue;
        (void)cv.SetString(key.c_str(), value);
        ++changed;
    }
    if (changed != 0u)
        MCLA_LOG_INFO("SETTINGS-WIRE: normalized {} quoted TOML CVar value(s)", changed);
}

static void BridgeLauncherEnvToCvars() {
    if (MenuEnvBridgeDisabled()) return;
    auto& cv = mcla::cvar::CVarSystem::Instance();

    if (const char* e = std::getenv("MCLA_QUALITY_PRESET"); e && *e) {
        (void)cv.SetString("mcla_quality_preset", e);
        ApplyQualityPreset(e);
    }
    if (const char* e = std::getenv("MCLA_DEPTH_OF_FIELD"); e && *e)
        (void)cv.SetBool("mcla_depth_of_field", e[0] != '0');

    if (const char* e = std::getenv("MCLA_PROFILE_NAME"); e && e[0] != '\0') {
        const std::string name = SanitizeProfileName(e);
        (void)cv.SetString("mcla_profile_name", name);
        MCLA_LOG_INFO("SETTINGS-WIRE: MCLA_PROFILE_NAME -> mcla_profile_name=\"{}\"", name);
    } else {
        const std::string name = SanitizeProfileName(cv.GetString("mcla_profile_name"));
        SetProcessEnv("MCLA_PROFILE_NAME", name.empty() ? nullptr : name.c_str());
    }

    if (const char* e = std::getenv("MCLA_DISPLAY_MODE"); e && e[0] != '\0') {
        (void)cv.SetString("display_mode", e);
        (void)cv.SetBool("fullscreen", std::strcmp(e, "fullscreen") == 0 ||
                                      std::strcmp(e, "borderless_fullscreen") == 0 ||
                                      std::strcmp(e, "borderless") == 0);
        MCLA_LOG_INFO("SETTINGS-WIRE: MCLA_DISPLAY_MODE={} -> display_mode/fullscreen", e);
    } else if (cv.GetSource("display_mode") == mcla::cvar::CVarSystem::Source::Default) {
        (void)cv.SetString("display_mode", cv.GetBool("fullscreen") ? "borderless_fullscreen" : "windowed");
    } else {
        const std::string_view mode = cv.GetString("display_mode");
        (void)cv.SetBool("fullscreen", mode == "fullscreen" || mode == "borderless_fullscreen" || mode == "borderless");
    }
    SetProcessEnv("MCLA_DISPLAY_MODE", std::string(cv.GetString("display_mode")).c_str());

    if (const char* e = std::getenv("MCLA_VSYNC"); e && e[0] != '\0')
        (void)cv.SetBool("vsync", e[0] == '1');
    SetProcessEnv("MCLA_VSYNC", cv.GetBool("vsync") ? "1" : "0");

    if (const char* e = std::getenv("MCLA_RENDER_SCALE"); e && e[0] != '\0') {
        char* end = nullptr;
        const unsigned long v = std::strtoul(e, &end, 10);
        if (end != e && *end == '\0' && v >= 1ul && v <= 3ul && cv.GetInt("resolution_scale") != static_cast<int>(v)) {
            (void)cv.SetInt("resolution_scale", static_cast<int>(v));
            s_envRenderScale = static_cast<int>(v);
        }
    }
    SetProcessEnv("MCLA_RENDER_SCALE", std::to_string(cv.GetInt("resolution_scale")).c_str());

    if (const char* e = std::getenv("MCLA_AMBIENT_OCCLUSION"); e && e[0] != '\0') {
        const bool on = e[0] != '0';
        (void)cv.SetBool("mcla_ambient_occlusion", on);
        MCLA_LOG_INFO("SETTINGS-WIRE: MCLA_AMBIENT_OCCLUSION={} -> mcla_ambient_occlusion={}",
                      e, on ? "true" : "false");
    }
    if (const char* e = std::getenv("MCLA_SHADOWS"); e && e[0] != '\0') {
        const bool on = e[0] != '0';
        (void)cv.SetBool("mcla_shadows", on);
        MCLA_LOG_INFO("SETTINGS-WIRE: MCLA_SHADOWS={} -> mcla_shadows={}",
                      e, on ? "true" : "false");
    }

    SetProcessEnv("MCLA_DEV_NOAO", cv.GetBool("mcla_ambient_occlusion") ? nullptr : "1");
    SetProcessEnv("MCLA_DEV_NOSHADOWS", cv.GetBool("mcla_shadows") ? nullptr : "1");

    if (const char* e = std::getenv("MCLA_WIDESCREEN"); e && *e) {
        (void)cv.SetString("mcla_widescreen", e[0] == '1' ? "on" : e[0] == '0' ? "off" : "auto");
        MCLA_LOG_INFO("SETTINGS-WIRE: MCLA_WIDESCREEN={} -> mcla_widescreen={}", e, cv.GetString("mcla_widescreen"));
    }
    if (const char* e = std::getenv("MCLA_WIDESCREEN_HUD"); e && *e)
        (void)cv.SetBool("mcla_widescreen_hud", e[0] != '0');
    if (const char* e = std::getenv("MCLA_ANISOTROPIC_FILTER"); e && *e)
        (void)cv.SetInt("mcla_anisotropic_filter", std::atoi(e));

    if (const char* e = std::getenv("MCLA_MOTION_BLUR"); e && e[0] != '\0') {
        const bool on = e[0] != '0';
        (void)cv.SetBool("mcla_motion_blur", on);

        SetProcessEnv("MCLA_MOTION_BLUR", nullptr);
        MCLA_LOG_INFO("SETTINGS-WIRE: MCLA_MOTION_BLUR={} -> mcla_motion_blur={}", e, on ? "true" : "false");
    }

    if (const char* e = std::getenv("MCLA_LOD_SCALE"); e && e[0] != '\0') {
        char* end = nullptr;
        const float v = std::strtof(e, &end);
        const float safe = (end != e && *end == '\0' && std::isfinite(v) && v > 0.0f && v <= 16.0f) ? v : 1.0f;
        (void)cv.SetFloat("mcla_lod_scale", safe);
        MCLA_LOG_INFO("SETTINGS-WIRE: MCLA_LOD_SCALE={} -> mcla_lod_scale={}", e, safe);
    }
    SetProcessEnv("MCLA_LOD_SCALE", std::to_string(cv.GetFloat("mcla_lod_scale")).c_str());

    auto readCacheMb = [](const char* name, int fallback) {
        if (const char* e = std::getenv(name); e && e[0] != '\0') {
            char* end = nullptr;
            const unsigned long v = std::strtoul(e, &end, 10);
            if (end != e && *end == '\0' && v >= 256ul && v <= 8192ul) return static_cast<int>(v);
        }
        return fallback;
    };
    int softMb = readCacheMb("MCLA_TEXTURE_CACHE_SOFT_MB", cv.GetInt("mcla_texture_cache_soft_mb"));
    int hardMb = readCacheMb("MCLA_TEXTURE_CACHE_HARD_MB", cv.GetInt("mcla_texture_cache_hard_mb"));
    if (hardMb < softMb) hardMb = softMb;
    (void)cv.SetInt("mcla_texture_cache_soft_mb", softMb);
    (void)cv.SetInt("mcla_texture_cache_hard_mb", hardMb);
    SetProcessEnv("MCLA_TEXTURE_CACHE_SOFT_MB", std::to_string(softMb).c_str());
    SetProcessEnv("MCLA_TEXTURE_CACHE_HARD_MB", std::to_string(hardMb).c_str());
    MCLA_LOG_INFO("SETTINGS-WIRE: texture cache budgets soft={}MB hard={}MB", softMb, hardMb);

    if (const char* e = std::getenv("MCLA_BTN_PROMPTS_PS"); e && e[0] != '\0')
        (void)cv.SetString("mcla_button_prompts", e[0] == '1' ? "ps" : "xbox");
    if (std::string_view(cv.GetString("mcla_button_prompts")) == "playstation")
        (void)cv.SetString("mcla_button_prompts", "ps");
    const std::string_view prompts = cv.GetString("mcla_button_prompts");
    const bool psPrompts = prompts == "playstation" || prompts == "ps";
    if (const char* fix = std::getenv("MCLA_BTN_PROMPTS_FIX"); !(fix && fix[0] != '\0'))
        SetProcessEnv("MCLA_BTN_PROMPTS_FIX", psPrompts ? "1" : "0");
    SetProcessEnv("MCLA_BTN_PROMPTS_PS", psPrompts ? "1" : "0");

    if (const char* e = std::getenv("MCLA_INTRO"); e && e[0] != '\0') {
        if (std::strcmp(e, "skip") == 0) (void)cv.SetString("mcla_intro", "skip");
        else if (std::strcmp(e, "normal") == 0 || std::strcmp(e, "fast") == 0)
            (void)cv.SetString("mcla_intro", "normal");
    }
    if (std::string_view(cv.GetString("mcla_intro")) == "fast")
        (void)cv.SetString("mcla_intro", "normal");
    const char* skipIntroEnv = std::getenv("MCLA_SKIP_INTRO");
    const bool skipIntro = std::string_view(cv.GetString("mcla_intro")) == "skip" ||
                           (skipIntroEnv && skipIntroEnv[0] == '1');
    SetProcessEnv("MCLA_INTRO", skipIntro ? "skip" : "normal");
    SetProcessEnv("MCLA_SKIP_INTRO_MASK", skipIntro ? "1" : "0");

    const char* noTwoStage = std::getenv("MCLA_NO_RENDER_2STAGE");
    const char* twoStage = std::getenv("MCLA_RENDER_2STAGE");
    if (noTwoStage && noTwoStage[0] == '1') (void)cv.SetBool("mcla_render_2stage", false);
    else if (twoStage && twoStage[0] != '\0') (void)cv.SetBool("mcla_render_2stage", twoStage[0] == '1');
    SetProcessEnv("MCLA_RENDER_2STAGE", cv.GetBool("mcla_render_2stage") ? "1" : "0");
    SetProcessEnv("MCLA_NO_RENDER_2STAGE", nullptr);

    const char* noLeanCensus = std::getenv("MCLA_NO_LEAN_CENSUS");
    const char* noLeanCopy = std::getenv("MCLA_NO_LEAN_COPY");
    if (noLeanCensus && noLeanCensus[0] != '\0') (void)cv.SetBool("mcla_lean_census", noLeanCensus[0] != '1');
    if (noLeanCopy && noLeanCopy[0] != '\0') (void)cv.SetBool("mcla_lean_copy", noLeanCopy[0] != '1');
    SetProcessEnv("MCLA_NO_LEAN_CENSUS", cv.GetBool("mcla_lean_census") ? "0" : "1");
    SetProcessEnv("MCLA_NO_LEAN_COPY", cv.GetBool("mcla_lean_copy") ? "0" : "1");
}

enum class WindowDisplayMode { None, Windowed, Borderless, Fullscreen, BorderlessFullscreen };

static std::atomic<WindowDisplayMode> s_pendingDisplayMode{WindowDisplayMode::None};

static WindowDisplayMode ParseWindowDisplayMode(std::string_view mode) {
    if (mode == "borderless") return WindowDisplayMode::Borderless;
    if (mode == "fullscreen") return WindowDisplayMode::Fullscreen;
    if (mode == "borderless_fullscreen") return WindowDisplayMode::BorderlessFullscreen;
    return WindowDisplayMode::Windowed;
}

static bool ApplyWindowDisplayMode(SDL_Window* window, WindowDisplayMode mode, int width, int height) {
    const bool fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    const bool exclusive = mode == WindowDisplayMode::Fullscreen;
    if (exclusive || mode == WindowDisplayMode::BorderlessFullscreen) {
        const bool currentExclusive = SDL_GetWindowFullscreenMode(window) != nullptr;
        if (!fullscreen || exclusive != currentExclusive) {
            SDL_DisplayMode displayMode{};
            if (exclusive && !SDL_GetClosestFullscreenDisplayMode(
                    SDL_GetDisplayForWindow(window), width, height, 0.0f, true, &displayMode)) {
                return false;
            }
            if (!SDL_SetWindowFullscreenMode(window, exclusive ? &displayMode : nullptr)) return false;
        }
        return fullscreen || SDL_SetWindowFullscreen(window, true);
    }
    if (fullscreen && (!SDL_SetWindowFullscreen(window, false) || !SDL_SyncWindow(window))) return false;
    return SDL_SetWindowBordered(window, mode == WindowDisplayMode::Windowed);
}

static void InstallMenuCvarCallbacks() {
    auto& cv = mcla::cvar::CVarSystem::Instance();
    cv.AddChangeCallback("mcla_profile_name", [](std::string_view, std::string_view value) {
        const std::string name = SanitizeProfileName(value);
        SetProcessEnv("MCLA_PROFILE_NAME", name.empty() ? nullptr : name.c_str());
        MCLA_LOG_INFO("SETTINGS-MENU: profile name saved; takes effect next start");
    });
    cv.AddChangeCallback("fullscreen", [](std::string_view, std::string_view value) {
        const bool on = value == "true" || value == "1" || value == "yes" || value == "on";
        auto& cvSys = mcla::cvar::CVarSystem::Instance();
        const std::string_view curMode = cvSys.GetString("display_mode");
        const std::string_view targetMode = on ? "borderless_fullscreen" : "windowed";
        if (curMode != targetMode && (!on || (curMode != "fullscreen" && curMode != "borderless"))) {
            (void)cvSys.SetString("display_mode", targetMode);
            SetProcessEnv("MCLA_DISPLAY_MODE", std::string(targetMode).c_str());
        }
        if (!MenuDisplayApplyDisabled()) {
            s_pendingDisplayMode.store(ParseWindowDisplayMode(cvSys.GetString("display_mode")));
        }
    });
    cv.AddChangeCallback("display_mode", [](std::string_view, std::string_view value) {
        const bool on = value == "fullscreen" || value == "borderless_fullscreen" || value == "borderless";
        auto& cvSys = mcla::cvar::CVarSystem::Instance();
        if (cvSys.GetBool("fullscreen") != on) {
            (void)cvSys.SetBool("fullscreen", on);
        }
        SetProcessEnv("MCLA_DISPLAY_MODE", std::string(value).c_str());
        if (!MenuDisplayApplyDisabled()) s_pendingDisplayMode.store(ParseWindowDisplayMode(value));
    });
    cv.AddChangeCallback("vsync", [](std::string_view, std::string_view value) {
        const bool on = value == "true" || value == "1" || value == "yes" || value == "on";
        SetProcessEnv("MCLA_VSYNC", on ? "1" : "0");
        if (MenuDisplayApplyDisabled()) return;
        auto* app = GetApp();
        auto* backend = app ? app->GetD3D12Backend() : nullptr;
        if (backend && backend->IsInitialized()) {
            auto settings = backend->GetGraphicsSettings();
            if (settings.vsync != on) {
                settings.vsync = on;
                backend->SetGraphicsSettings(settings);
            }
        }
    });
    cv.AddChangeCallback("resolution_scale", [](std::string_view, std::string_view value) {
        SetProcessEnv("MCLA_RENDER_SCALE", std::string(value).c_str());
        MCLA_LOG_INFO("SETTINGS-MENU: resolution scale saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_quality_preset", [](std::string_view, std::string_view value) {
        ApplyQualityPreset(value);
    });
    cv.AddChangeCallback("mcla_lod_scale", [](std::string_view, std::string_view value) {
        SetProcessEnv("MCLA_LOD_SCALE", std::string(value).c_str());
        MCLA_LOG_INFO("SETTINGS-MENU: LOD scale saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_texture_cache_soft_mb", [](std::string_view, std::string_view value) {
        SetProcessEnv("MCLA_TEXTURE_CACHE_SOFT_MB", std::string(value).c_str());
        MCLA_LOG_INFO("SETTINGS-MENU: texture cache soft budget saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_texture_cache_hard_mb", [](std::string_view, std::string_view value) {
        SetProcessEnv("MCLA_TEXTURE_CACHE_HARD_MB", std::string(value).c_str());
        MCLA_LOG_INFO("SETTINGS-MENU: texture cache hard budget saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_ambient_occlusion", [](std::string_view, std::string_view value) {
        const bool on = value == "true" || value == "1" || value == "yes" || value == "on";
        SetProcessEnv("MCLA_DEV_NOAO", on ? nullptr : "1");
        MCLA_LOG_INFO("SETTINGS-MENU: ambient occlusion saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_shadows", [](std::string_view, std::string_view value) {
        const bool on = value == "true" || value == "1" || value == "yes" || value == "on";
        SetProcessEnv("MCLA_DEV_NOSHADOWS", on ? nullptr : "1");
        MCLA_LOG_INFO("SETTINGS-MENU: shadows saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_button_prompts", [](std::string_view, std::string_view value) {
        const bool ps = value == "playstation" || value == "ps";
        SetProcessEnv("MCLA_BTN_PROMPTS_FIX", ps ? "1" : "0");
        SetProcessEnv("MCLA_BTN_PROMPTS_PS", ps ? "1" : "0");
    });
    cv.AddChangeCallback("mcla_intro", [](std::string_view, std::string_view value) {
        const bool skip = value == "skip";
        SetProcessEnv("MCLA_INTRO", skip ? "skip" : "normal");
        SetProcessEnv("MCLA_SKIP_INTRO_MASK", skip ? "1" : "0");
        SetProcessEnv("MCLA_SKIP_INTRO", nullptr);
        MCLA_LOG_INFO("SETTINGS-MENU: intro saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_render_2stage", [](std::string_view, std::string_view value) {
        const bool on = value == "true" || value == "1" || value == "yes" || value == "on";
        SetProcessEnv("MCLA_RENDER_2STAGE", on ? "1" : "0");
        SetProcessEnv("MCLA_NO_RENDER_2STAGE", nullptr);
        MCLA_LOG_INFO("SETTINGS-MENU: two-stage render saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_lean_census", [](std::string_view, std::string_view value) {
        const bool on = value == "true" || value == "1" || value == "yes" || value == "on";
        SetProcessEnv("MCLA_NO_LEAN_CENSUS", on ? "0" : "1");
        MCLA_LOG_INFO("SETTINGS-MENU: lean census saved; takes effect next start");
    });
    cv.AddChangeCallback("mcla_lean_copy", [](std::string_view, std::string_view value) {
        const bool on = value == "true" || value == "1" || value == "yes" || value == "on";
        SetProcessEnv("MCLA_NO_LEAN_COPY", on ? "0" : "1");
        MCLA_LOG_INFO("SETTINGS-MENU: lean copy saved; takes effect next start");
    });
}

struct RelaunchWaitResult {
    bool          hadArg = false;
    unsigned long pid = 0;
    bool          completed = false;
    bool          timedOut = false;
};
static RelaunchWaitResult s_relaunchWaitResult;

static void MclaWaitForLauncherPid()
{
    const char* cmd = GetCommandLineA();
    constexpr const char* kArg = "--mcla_wait_pid=";
    const char* p = std::strstr(cmd, kArg);
    if (!p) return;
    p += std::strlen(kArg);
    const unsigned long pidValue = std::strtoul(p, nullptr, 16);
    if (pidValue == 0 || pidValue > 0xFFFFFFFFul) return;
    s_relaunchWaitResult.hadArg = true;
    s_relaunchWaitResult.pid = pidValue;

    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pidValue));
    if (!h) {
        MCLA_LOG_WARN("RELAUNCH-WAIT pid={} OpenProcess failed (err={}) - starting anyway",
                      pidValue, GetLastError());
        return;
    }
    MCLA_LOG_INFO("RELAUNCH-WAIT pid={} waiting for previous instance to exit", pidValue);

    constexpr DWORD kWaitStepMs = 100;
    constexpr DWORD kWaitLimitMs = 30000;
    for (DWORD waited = 0; waited < kWaitLimitMs; waited += kWaitStepMs) {
        if (WaitForSingleObject(h, kWaitStepMs) == WAIT_OBJECT_0) {
            s_relaunchWaitResult.completed = true;
            MCLA_LOG_INFO("RELAUNCH-WAIT pid={} exited after {} ms", pidValue, waited + kWaitStepMs);
            CloseHandle(h);
            return;
        }
    }
    s_relaunchWaitResult.timedOut = true;
    MCLA_LOG_WARN("RELAUNCH-WAIT pid={} still alive after {} ms - starting anyway",
                  pidValue, kWaitLimitMs);
    CloseHandle(h);
}

static App* g_appInstance = nullptr;

App::App(const char* name) : m_name(name) {
    g_appInstance = this;
}

App::~App() {
    Shutdown();
    g_appInstance = nullptr;
}

App* GetApp() {
    return g_appInstance;
}

std::vector<std::string> ConfigSaveNames() {
    std::vector<std::string> names = kGeneratedMenuSaveNames;
    if (mcla::cvar::CVarSystem::Instance().GetSource("mcla_mouse_look") != mcla::cvar::CVarSystem::Source::Default)
        names.emplace_back("mcla_mouse_look");
    if (s_envRenderScale != 0 && mcla::cvar::CVarSystem::Instance().GetInt("resolution_scale") == s_envRenderScale)
        names.erase(std::remove(names.begin(), names.end(), "resolution_scale"), names.end());
    return names;
}

bool App::Initialize() {

    MclaWaitForLauncherPid();

    if (!InitSDL()) return false;
    if (!InitPaths()) return false;

    const char* noLogFile = std::getenv("MCLA_LOG_NO_FILE");
    const std::string logPath = (m_cacheRoot / "mcla.log").string();
    mcla::log::Initialize(m_name.c_str(), mcla::log::Level::Info,
                          noLogFile && std::strcmp(noLogFile, "1") == 0 ? nullptr : logPath.c_str());

    const char* logLevel = std::getenv("MCLA_LOG_LEVEL");
    mcla::log::SetLevel(logLevel && logLevel[0] >= '0' && logLevel[0] <= '6'
                            ? static_cast<mcla::log::Level>(logLevel[0] - '0')
                            : mcla::log::Level::Off);

    MCLA_LOG_INFO("Initializing {}...", m_name);

    if (s_relaunchWaitResult.hadArg)
        MCLA_LOG_INFO("RELAUNCH-WAIT-SUM pid={} completed={} timedOut={}",
                      s_relaunchWaitResult.pid, s_relaunchWaitResult.completed ? 1 : 0,
                      s_relaunchWaitResult.timedOut ? 1 : 0);

    SetActiveGuestMemoryView(&m_guestMemoryView);

    mcla::cvar::CVarSystem::Instance().LoadConfig(m_cacheRoot / "mcla.toml");
    NormalizeQuotedMenuConfig(m_cacheRoot / "mcla.toml");
    MclaApplyLaunchFpsSettings();
    BridgeLauncherEnvToCvars();
    InstallMenuCvarCallbacks();
    if (!CreateSDLWindow()) return false;

    if (!InitD3D12()) return false;

    MCLA_LOG_INFO("Game data root: {}", m_gameDataRoot.string());
    MCLA_LOG_INFO("Cache root: {}", m_cacheRoot.string());

    mcla::race::Configure(m_cacheRoot);

    apu::Init();

    XamInputInit();

    const std::filesystem::path xexPath = m_gameDataRoot / "default.xex";
    if (std::filesystem::exists(xexPath) && boot::LoadAndPrepare(xexPath.string(), m_bootEntry)) {
        MCLA_LOG_INFO("Guest image loaded; entry @0x{:08X}", m_bootEntry);
    } else {
        MCLA_LOG_WARN("Boot host not started: {} missing or load failed", xexPath.string());
    }

    MclaApplyAspectRatio();

    m_dispatcher = std::make_unique<FunctionDispatcher>();
    if (m_dispatcher) {
        mcla_ApplyPatches(m_dispatcher.get());

        mcla::native::InstallNativeRenderer(m_dispatcher.get());
    }

    mcla::vfs::RpfVirtualFileSystem& vfs = mcla::vfs::RpfVirtualFileSystem::Instance();
    std::filesystem::path extractedRoot = m_gameDataRoot / "mcla extracted cache";

    if (vfs.Initialize(extractedRoot.string())) {
        vfs.Mount();
        MCLA_LOG_INFO("VFS initialized and mounted");
    } else {
        MCLA_LOG_ERROR("VFS: Initialize FAILED for '{}' -- guest file IO "
                       "will refuse every archive open (audlo fatal follows)",
                       extractedRoot.string());
    }

m_running = true;

    StartGpuContextPoller();

    mcla::native::g_renderThread.start();

    if (m_bootEntry != 0) {
        std::thread([entry = m_bootEntry]() { mcla::diag::NameThisThread("boot-launcher");
            boot::Start(entry);
        }).detach();
    }

    return true;
}

void App::Run() {
    MainLoop();
}

static void WaitForSavesBeforeShutdown() {
    using Clock = std::chrono::steady_clock;
    auto saveInProgress = []() {
        return ::McHasUnclosedSaveBackups() || ::McHasOpenContentWriteHandles();
    };
    if (!saveInProgress()) {
        return;
    }
    const auto start = Clock::now();
    MCLA_LOG_INFO("SAVE-SHUTDOWN: save in progress; waiting up to 10 s for completion");
    while (saveInProgress() && (Clock::now() - start) < std::chrono::seconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const auto waitedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    if (saveInProgress()) {
        MCLA_LOG_WARN("SAVE-SHUTDOWN: save still in progress after {} ms", waitedMs);
    } else {
        MCLA_LOG_INFO("SAVE-SHUTDOWN: save finished after {} ms", waitedMs);
    }
}

void App::Shutdown() {
    if (!m_running && m_window == nullptr) return;

    m_running = false;
    MclaPumpWakeShutdownBegins();
    WaitForSavesBeforeShutdown();

    apu::Shutdown();

    mcla::native::g_renderThread.stop();

    if (!mcla::cvar::CVarSystem::Instance().SaveConfigValues(GetConfigPath(), ConfigSaveNames())) {
        MCLA_LOG_WARN("CONFIG-SAVE: no registered menu CVars to save at {}",
                      GetConfigPath().string());
    }

    mcla::vfs::RpfVirtualFileSystem::Instance().Unmount();

    mcla::race::Shutdown();

    XamInputShutdown();

    if (m_window) {
        SDL_DestroyWindow(m_window);
        m_window = nullptr;
        m_hwnd = nullptr;
    }

    SDL_Quit();
    mcla::log::Shutdown();

    MCLA_LOG_INFO("Shutdown complete");
}

bool App::InitSDL() {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS)) {
        MCLA_LOG_ERROR("SDL_Init failed: {}", SDL_GetError());
        return false;
    }
    MCLA_LOG_INFO("SDL initialized");
    return true;
}

bool App::InitPaths() {

    char exePath[MAX_PATH];
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();

    std::string gameDataCvar(MCLA_CVAR_GET_STRING(game_data_root));
    if (!gameDataCvar.empty()) {
        m_gameDataRoot = gameDataCvar;
    } else {
        m_gameDataRoot = exeDir / "game_data";
        if (!std::filesystem::exists(m_gameDataRoot)) {
            m_gameDataRoot = "game_data";
        }
    }

    std::string cacheCvar(MCLA_CVAR_GET_STRING(cache_root));
    if (!cacheCvar.empty()) {
        m_cacheRoot = cacheCvar;
    } else {
        m_cacheRoot = exeDir / "cache";
    }

    std::error_code ec;
    std::filesystem::create_directories(m_cacheRoot, ec);
    mcla::renderer::ModTextureManager::Instance().Configure(m_gameDataRoot, m_cacheRoot);

    return true;
}

bool App::CreateSDLWindow() {

    Uint32 flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    std::string mode(MCLA_CVAR_GET_STRING(display_mode));
    if (const char* e = std::getenv("MCLA_DISPLAY_MODE")) mode = e;
    if (mode.empty() && MCLA_CVAR_GET_BOOL(fullscreen)) mode = "borderless_fullscreen";
    const bool exclusive = mode == "fullscreen", borderlessFs = mode == "borderless_fullscreen";
    if (exclusive || borderlessFs) flags |= SDL_WINDOW_FULLSCREEN;
    if (mode == "borderless") flags |= SDL_WINDOW_BORDERLESS;

    if (const char* ew = std::getenv("MCLA_WINDOW_W")) if (const char* eh = std::getenv("MCLA_WINDOW_H")) {
        const long w = std::strtol(ew, nullptr, 10), h = std::strtol(eh, nullptr, 10);
        if (w >= 640 && w <= 7680 && h >= 480 && h <= 4320) { m_width = uint32_t(w); m_height = uint32_t(h); }
    }
    m_window = SDL_CreateWindow(m_name.c_str(), m_width, m_height, flags);
    if (!m_window) {
        MCLA_LOG_ERROR("SDL_CreateWindow failed: {}", SDL_GetError());
        return false;
    }
    if (exclusive) {
        SDL_DisplayMode dm{};
        if (!SDL_GetClosestFullscreenDisplayMode(SDL_GetDisplayForWindow(m_window), int(m_width), int(m_height), 0.0f, true, &dm)) {
            MCLA_LOG_ERROR("FS-DISPLAY-FIX closest-mode FAILED req={}x{} sdlerr={}", m_width, m_height, SDL_GetError());
        } else if (!SDL_SetWindowFullscreenMode(m_window, &dm)) {

            MCLA_LOG_ERROR("FS-DISPLAY-FIX SetWindowFullscreenMode FAILED mode={}x{} sdlerr={}", dm.w, dm.h, SDL_GetError());
        } else {
            SDL_SyncWindow(m_window);
            const SDL_DisplayMode* stored = SDL_GetWindowFullscreenMode(m_window);
            MCLA_LOG_ERROR("FS-DISPLAY-FIX exclusive OK req={}x{} mode={}x{} stored={}x{}",
                           m_width, m_height, dm.w, dm.h, stored ? stored->w : 0, stored ? stored->h : 0);
        }
    }
    MCLA_LOG_ERROR("DISPLAY-MODE {} ({}x{})", mode.empty() ? "windowed" : mode, m_width, m_height);

    SDL_PropertiesID props = SDL_GetWindowProperties(m_window);
    m_hwnd = (HWND)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (!m_hwnd) {
        MCLA_LOG_ERROR("Failed to get HWND from SDL window");
        return false;
    }

    int w, h;
    SDL_GetWindowSizeInPixels(m_window, &w, &h);
    m_width = static_cast<uint32_t>(w);
    m_height = static_cast<uint32_t>(h);

    SDL_ShowWindow(m_window);

    SDL_RaiseWindow(m_window);
#if defined(_WIN32)
    {

        static const bool s_forceFocus = [] {
            const char* e = std::getenv("MCLA_NO_FORCE_FOCUS");
            return !(e && e[0] == '1');
        }();
        HWND hw = reinterpret_cast<HWND>(m_hwnd);
        HWND fg = GetForegroundWindow();
        if (s_forceFocus && fg && fg != hw) {
            DWORD fgThread = GetWindowThreadProcessId(fg, nullptr);
            DWORD me = GetCurrentThreadId();
            if (fgThread && fgThread != me) AttachThreadInput(me, fgThread, TRUE);
            SetForegroundWindow(hw);
            BringWindowToTop(hw);
            if (fgThread && fgThread != me) AttachThreadInput(me, fgThread, FALSE);
        } else if (!s_forceFocus) {
            SetForegroundWindow(hw);
        }
    }
#endif
    MCLA_LOG_ERROR("WINDOW-FOCUS requested focused={}", SDL_GetKeyboardFocus() == m_window ? 1 : 0);

    MCLA_LOG_ERROR("FS-DISPLAY-FIX window visible fullscreen={} size={}x{}",
                   (SDL_GetWindowFlags(m_window) & SDL_WINDOW_FULLSCREEN) ? 1 : 0, m_width, m_height);

    mcla::native::SetSdlWindowFlags(static_cast<uint64_t>(SDL_GetWindowFlags(m_window)));
    MCLA_LOG_INFO("Window created: {}x{} HWND=0x{:X}", m_width, m_height, reinterpret_cast<uintptr_t>(m_hwnd));
    return true;
}

bool App::InitD3D12() {

    if (mcla::renderer::GetRendererMode() == mcla::renderer::RendererMode::Native) {
        mcla::native::g_renderThread.SetWindowParams(m_hwnd, m_width, m_height);
        MCLA_LOG_INFO("D3D12 deferred to render thread (HWND=0x{:X} {}x{})",
                      reinterpret_cast<uintptr_t>(m_hwnd), m_width, m_height);
    } else {
        MCLA_LOG_INFO("Renderer mode is legacy/capture; D3D12 not needed");
    }
    return true;
}

void App::MainLoop() {
    MCLA_LOG_INFO("Entering main loop");

    while (m_running) {

        const auto mode = s_pendingDisplayMode.exchange(WindowDisplayMode::None);
        if (mode != WindowDisplayMode::None && m_window && !MenuDisplayApplyDisabled()) {
            if (!ApplyWindowDisplayMode(m_window, mode, static_cast<int>(m_width), static_cast<int>(m_height)) ||
                !SDL_SyncWindow(m_window)) {
                MCLA_LOG_ERROR("SETTINGS-MENU: display mode change failed: {}", SDL_GetError());
            } else {
                int w = 0, h = 0;
                SDL_GetWindowSizeInPixels(m_window, &w, &h);
                if (w > 0 && h > 0 &&
                    (static_cast<uint32_t>(w) != m_width || static_cast<uint32_t>(h) != m_height)) {
                    OnResize(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
                }
                const auto flags = SDL_GetWindowFlags(m_window);
                mcla::native::SetSdlWindowFlags(static_cast<uint64_t>(flags));
                MCLA_LOG_INFO("SETTINGS-MENU: fullscreen={} borderless={} size={}x{}",
                              (flags & SDL_WINDOW_FULLSCREEN) != 0, (flags & SDL_WINDOW_BORDERLESS) != 0, w, h);
            }
        }
        HandleEvents();

        {
            static const bool s_legalsState = [] {
                const char* e = std::getenv("MCLA_LEGALS_STATE");
                return e && e[0] == '1';
            }();
            if (s_legalsState) {
                static uint64_t s_lastMs = 0;
                const uint64_t now = SDL_GetTicks();
                if (now - s_lastMs >= 2000u) {
                    s_lastMs = now;
                    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
                    uint32_t obj = 0, count = 0, vis = 0;
                    const bool ok = mem.ReadU32BE(0x82830B14u, &obj);
                    if (ok && obj) {
                        (void)mem.ReadU32BE(obj + 8u, &count);
                        (void)mem.ReadU32BE(obj + 12u, &vis);
                    }
                    MCLA_LOG_ERROR("LEGALS-STATE obj={:08X} count={} vis={} ok={}", obj, count, vis, ok ? 1 : 0);

                    static const bool s_legalsFix = [] {
                        const char* e = std::getenv("MCLA_LEGALS_FIX");
                        return e && e[0] == '1';
                    }();
                    if (s_legalsFix && ok && obj && count != 0u && now >= 12000u) {
                        (void)mem.WriteU32BE(obj + 8u, 0u);
                        MCLA_LOG_ERROR("LEGALS-FIX zeroed +8 obj={:08X} after {} ms", obj, now);
                    }
                }
            }
        }

        if (!m_running) break;

        if (m_window) {
            const bool captured = SDL_GetWindowRelativeMouseMode(m_window);
            const bool wantsCapture = MclaMouseLookEnabled() && !m_isMinimized &&
                (SDL_GetWindowFlags(m_window) & SDL_WINDOW_INPUT_FOCUS) &&
                (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_RMASK) && MclaMouseLookAvailable();
            if (captured != wantsCapture && SDL_SetWindowRelativeMouseMode(m_window, wantsCapture)) {
                m_lastMouseMs = SDL_GetTicks();
                m_cursorHidden = false;
            }
            MclaMouseLookCapture(wantsCapture && SDL_GetWindowRelativeMouseMode(m_window));
        }
        if (m_window && SDL_GetWindowRelativeMouseMode(m_window)) {
            m_cursorHidden = false;
        } else if (!MCLA_CVAR_GET_BOOL(mcla_hide_cursor)) {
            if (m_cursorHidden) {
                SDL_ShowCursor();
                m_cursorHidden = false;
            }
        } else if (m_window && !m_isMinimized && !m_cursorHidden &&
                   (SDL_GetWindowFlags(m_window) & SDL_WINDOW_MOUSE_FOCUS)) {
            const uint64_t now = SDL_GetTicks();
            if ((now - m_lastMouseMs) >= 3300u ||
                XamInputHadRecentGamepadActivity(m_lastMouseMs)) {
                SDL_HideCursor();
                m_cursorHidden = true;
            }
        }

        if (m_frameCallback) {
            m_frameCallback();
        }

        mcla::race::Tick(m_hwnd);

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    MCLA_LOG_INFO("Main loop exited");
}

static bool F9ProbeDisabled() {
    static const bool v = [] { const char* e = std::getenv("MCLA_NO_F9_PROBE"); return e && e[0] == '1'; }();
    return v;
}

void App::HandleEvents() {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
            case SDL_EVENT_QUIT:
                MCLA_LOG_ERROR("APP-QUIT reason=SDL_EVENT_QUIT");
                m_running = false;
                break;

            case SDL_EVENT_WINDOW_RESIZED:
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                OnResize(static_cast<uint32_t>(event.window.data1),
                         static_cast<uint32_t>(event.window.data2));
                break;

            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                MCLA_LOG_ERROR("APP-QUIT reason=WINDOW_CLOSE_REQUESTED");
                m_running = false;
                break;

            case SDL_EVENT_GAMEPAD_ADDED:
                XamInputGamepadAdded(event.gdevice.which);
                break;

            case SDL_EVENT_GAMEPAD_REMOVED:
                XamInputGamepadRemoved(event.gdevice.which);
                break;

            case SDL_EVENT_MOUSE_MOTION:
                if (m_window && event.motion.windowID == SDL_GetWindowID(m_window) &&
                    SDL_GetWindowRelativeMouseMode(m_window)) {
                    MclaMouseLookMotion(event.motion.xrel, event.motion.yrel);
                    break;
                }
                [[fallthrough]];
            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                const bool motion = event.type == SDL_EVENT_MOUSE_MOTION;
                if (MclaOptionsPointerAvailable() && m_window &&
                    (motion ? event.motion.windowID : event.button.windowID) == SDL_GetWindowID(m_window) &&
                    (SDL_GetWindowFlags(m_window) & SDL_WINDOW_INPUT_FOCUS) &&
                    !SDL_GetWindowRelativeMouseMode(m_window) &&
                    (motion || event.button.button == SDL_BUTTON_LEFT)) {
                    int width = 0, height = 0;
                    SDL_GetWindowSize(m_window, &width, &height);
                    MclaOptionsPointer(motion ? event.motion.x : event.button.x,
                                       motion ? event.motion.y : event.button.y, width, height, !motion);
                }
                [[fallthrough]];
            }
            case SDL_EVENT_MOUSE_WHEEL:
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                m_lastMouseMs = SDL_GetTicks();
                if (m_cursorHidden) {
                    SDL_ShowCursor();
                    m_cursorHidden = false;
                }
                break;

            case SDL_EVENT_WINDOW_FOCUS_LOST:
                MclaMouseLookCapture(false);
                [[fallthrough]];
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                MclaClearOptionsPointer();
                if (m_cursorHidden) {
                    SDL_ShowCursor();
                    m_cursorHidden = false;
                }
                break;

            case SDL_EVENT_KEY_DOWN:
                if (event.key.key == SDLK_F9 && !event.key.repeat && !F9ProbeDisabled()) {
                    float mx = 0.0f, my = 0.0f;
                    int ww = 0, wh = 0;
                    SDL_GetMouseState(&mx, &my);
                    SDL_GetWindowSize(m_window, &ww, &wh);
                    if (ww > 0 && wh > 0)
                        mcla::native::D3D12Backend::F9RequestCapture(mx / static_cast<float>(ww), my / static_cast<float>(wh));
                }
                if (!event.key.repeat) {
                    const bool shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
                    switch (event.key.key) {
                        case SDLK_F6:
                            mcla::race::OnCommand(shift ? mcla::race::Command::RemoveLastGate
                                                        : mcla::race::Command::AddGate);
                            break;
                        case SDLK_F7:
                            mcla::race::OnCommand(shift ? mcla::race::Command::ClearCourse
                                                        : mcla::race::Command::StartOrRestart);
                            break;
                        case SDLK_F10:
                            mcla::race::OnCommand(mcla::race::Command::ToggleOverlay);
                            break;
                        default:
                            break;
                    }
                }
                break;

            default:
                break;
        }
    }

    {
#ifdef MCLA_PGO_GEN
        static const uint64_t s_pgoAtMs = [] { const char* e = std::getenv("MCLA_PGO_DUMP_AT"); return e && *e ? std::strtoull(e, nullptr, 10) * 1000ull : 0ull; }();
        static bool s_pgoDone = false;
        if (s_pgoAtMs && !s_pgoDone && SDL_GetTicks() >= s_pgoAtMs) {
            s_pgoDone = true;
            MCLA_LOG_ERROR("PGO-DUMP rc={}", __llvm_profile_write_file());
        }
#endif
#ifdef MCLA_STACK_VERIFY
        {
            static uint64_t s_stkNext = 30000;
            if (SDL_GetTicks() >= s_stkNext) {
                s_stkNext += 10000;
                MCLA_LOG_ERROR("STACK-VERIFY slow={}", mcla::native::g_stackSlowCount.load(std::memory_order_relaxed));
            }
        }
#endif
        static const uint64_t s_autoMs = [] { const char* e = std::getenv("MCLA_F9_AUTO_MS"); return e && *e ? std::strtoull(e, nullptr, 10) : 0ull; }();

        static const uint64_t s_everyMs = [] { const char* e = std::getenv("MCLA_F9_AUTO_EVERY_MS"); return e && *e ? std::strtoull(e, nullptr, 10) : 0ull; }();
        static uint64_t s_nextMs = s_autoMs;
        static uint32_t s_fires = 0;
        if (s_nextMs && SDL_GetTicks() >= s_nextMs) {
            s_nextMs = (s_everyMs && s_fires < 39) ? s_nextMs + s_everyMs : 0;
            int pw = 0, ph = 0;
            SDL_GetWindowSizeInPixels(m_window, &pw, &ph);
            auto pick = [](const char* e, uint32_t k, double def) {
                if (!e) return def;
                int n = 1;
                for (const char* p = e; *p; ++p) n += (*p == ',');
                const char* p = e;
                for (uint32_t i = 0; i < k % n; ++i) p = std::strchr(p, ',') + 1;
                return std::atof(p);
            };
            if (pw > 0 && ph > 0)
                mcla::native::D3D12Backend::F9RequestCapture(
                    static_cast<float>(pick(std::getenv("MCLA_F9_AUTO_X"), s_fires, pw * 0.5)) / static_cast<float>(pw),
                    static_cast<float>(pick(std::getenv("MCLA_F9_AUTO_Y"), s_fires, ph * 0.5)) / static_cast<float>(ph));
            ++s_fires;
        }
    }

    XamInputPoll();
}

void App::OnResize(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return;

    m_width = width;
    m_height = height;

    if (mcla::renderer::GetRendererMode() == mcla::renderer::RendererMode::Native) {
        mcla::native::RenderCommand cmd;
        cmd.type = mcla::native::RenderCommand::RESIZE;
        auto& resize = cmd.data.emplace<mcla::native::ResizeCommand>();
        resize.width = width;
        resize.height = height;
        mcla::native::g_commandQueue.push(cmd);
    }

    MCLA_LOG_INFO("Window resized to {}x{}", width, height);
}

App::FunctionDispatcher::PPCFunc App::FunctionDispatcher::GetFunction(uint32_t addr) const {

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_functions.find(addr);
        if (it != m_functions.end())
            return it->second;
    }

    return kernel::g_memory.FindFunction(addr);
}

void App::FunctionDispatcher::SetFunction(uint32_t addr, PPCFunc func) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_functions[addr] = func;

    if (addr < static_cast<uint32_t>(PPC_CODE_BASE) ||
        addr >= static_cast<uint32_t>(PPC_CODE_BASE + PPC_CODE_SIZE)) {
        static std::atomic<uint32_t> s_refused{0};
        const uint32_t n = s_refused.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 100) == 0)
            MCLA_LOG_ERROR("DISPATCH-SETFUNC-OOR #{} addr={:08X} is outside "
                           "[{:08X},{:08X}) - hook kept in the map only, table "
                           "NOT written",
                           n, addr, static_cast<uint32_t>(PPC_CODE_BASE),
                           static_cast<uint32_t>(PPC_CODE_BASE + PPC_CODE_SIZE));
        return;
    }
    kernel::g_memory.InsertFunction(addr, func);
}

uint32_t App::FunctionDispatcher::AllocateThunk(PPCFunc func, uint32_t originalAddr) {
    std::lock_guard<std::mutex> lock(m_mutex);

    const uint32_t thunkAddr =
        kernel::AllocateSyntheticGuestThunk(func, "dispatcher-thunk");
    if (thunkAddr == 0)
        return 0;
    m_thunks[thunkAddr] = {func, originalAddr};
    m_functions[thunkAddr] = func;
    return thunkAddr;
}

}
