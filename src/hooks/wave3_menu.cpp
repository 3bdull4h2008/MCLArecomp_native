#include "hooks/hooks.h"
#include "hooks/wave3_midhooks.h"
#include "ppc_context.h"
#include "kernel/memory.h"
#include "common/cvar.h"
#include "common/generated_settings_manifest.h"
#include "app.h"
#include "logging.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

PPC_FUNC_IMPL(__imp__sub_82220308);
PPC_FUNC_IMPL(__imp__sub_82631FD0);
PPC_FUNC_IMPL(__imp__sub_826309E0);
PPC_FUNC_IMPL(__imp__sub_82630318);
PPC_FUNC_IMPL(__imp__sub_82630580);
PPC_FUNC_IMPL(__imp__sub_8264D770);
PPC_FUNC_IMPL(__imp__sub_8260EBB8);
PPC_FUNC_IMPL(__imp__sub_8260E9A0);
PPC_FUNC_IMPL(__imp__sub_8260FAA0);
PPC_FUNC_IMPL(__imp__sub_821FC588);

PPC_FUNC_IMPL(__imp__sub_82660310);
PPC_FUNC_IMPL(__imp__sub_82668660);
PPC_FUNC(sub_82660310);

namespace {

bool EnvOptedOut() {
    static const bool optedOut = []() {
        const char* e = std::getenv("MCLA_NO_WAVE3_MENU");
        return e != nullptr && std::strcmp(e, "0") != 0;
    }();
    return optedOut;
}

bool MclaMenuEnabled() {
    if (EnvOptedOut()) return false;
    const auto& cv = mcla::cvar::CVarSystem::Instance();

    return cv.Has("mcla_settings_menu") && cv.GetBool("mcla_settings_menu");
}

thread_local PPCContext* t_ctx = nullptr;
thread_local uint8_t* t_base = nullptr;

struct HookScope {
    PPCContext* prevCtx;
    uint8_t* prevBase;
    HookScope(PPCContext& ctx, uint8_t* base) : prevCtx(t_ctx), prevBase(t_base) {
        t_ctx = &ctx;
        t_base = base;
    }
    ~HookScope() {
        t_ctx = prevCtx;
        t_base = prevBase;
    }
};

template <typename... Args>
uint32_t CallGuest(uint32_t guestFnVa, Args... args) {
    if (!t_ctx || !t_base) return 0;
    auto* app = mcla::GetApp();
    auto fn = (app && app->GetFunctionDispatcher())
                  ? app->GetFunctionDispatcher()->GetFunction(guestFnVa)
                  : nullptr;
    if (!fn) fn = mcla::kernel::g_memory.FindFunction(guestFnVa);
    if (!fn) {
        MCLA_LOG_WARN("SETTINGS-MENU: missing guest fn 0x{:08X}", guestFnVa);
        return 0;
    }

    PPCContext& callerCtx = *t_ctx;
    PPCContext child{};
    const uint32_t sp = (callerCtx.r1.u32 - 256u) & ~15u;
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(sp, callerCtx.r1.u32);
    child.r1.u64 = sp;
    child.fpscr = callerCtx.fpscr;
    child.msr = callerCtx.msr;
    child.lr = callerCtx.lr;

    const uint32_t argVals[8] = {static_cast<uint32_t>(args)...};
    PPCRegister* regs[] = {&child.r3, &child.r4, &child.r5, &child.r6,
                           &child.r7, &child.r8, &child.r9, &child.r10};
    for (size_t i = 0; i < sizeof...(Args) && i < 8; ++i) regs[i]->u64 = argVals[i];

    HookScope scope(child, t_base);
    fn(child, t_base);
    return child.r3.u32;
}

uint32_t Read32(uint32_t ea) { return PPC_LOAD_U32(ea); }
uint16_t Read16(uint32_t ea) { return PPC_LOAD_U16(ea); }
void Write32(uint32_t ea, uint32_t v) { PPC_STORE_U32(ea, v); }
void Write8(uint32_t ea, uint8_t v) { PPC_STORE_U8(ea, v); }

constexpr uint32_t kStringTableGlobal = 0x8286D7FCu;
constexpr uint32_t kMenuSystemGlobal = 0x8286D804u;
constexpr uint32_t kAllocStateFn = 0x8268D578u;
constexpr uint32_t kUIObjectCtorFn = 0x8263AD60u;
constexpr uint32_t kUIMenuVtable = 0x82020654u;
constexpr uint32_t kGuestMallocFn = 0x82130528u;
constexpr uint32_t kStackPushFn = 0x8268F6A8u;
constexpr uint32_t kStackPopFn = 0x8268DFF0u;
constexpr uint32_t kIsButtonClickedFn = 0x82661508u;
constexpr uint32_t kFindMovieFn = 0x821F9FB8u;
constexpr uint32_t kSetFlashIntFn = 0x825EE0E0u;
constexpr uint32_t kGetFlashObjFn = 0x825ED480u;
constexpr uint32_t kSetFlashStrFn = 0x827227B8u;
constexpr uint32_t kCopyFlashStringFn = 0x825EFA10u;
constexpr uint32_t kOptionRowCtorFn = 0x826349F0u;
constexpr uint32_t kLabelRowCtorFn = 0x82633D40u;
constexpr uint32_t kStrListVtable = 0x82091D04u;
constexpr uint32_t kToggleRowVtable = 0x8209788Cu;
constexpr uint32_t kStrPauseMovie = 0x8201D028u;
constexpr uint32_t kStrMenu = 0x82030A34u;
constexpr uint32_t kStrTabsCount = 0x8208D4DCu;
constexpr uint32_t kStrName = 0x8200CC24u;

constexpr uint32_t kRowObjectSize = 240u;
constexpr uint32_t kRowChecked = 208u;
constexpr uint32_t kRowHasBox = 209u;
constexpr uint32_t kRowEnabled = 212u;
constexpr uint32_t kRowProperty1 = 216u;
constexpr uint32_t kRowSelect = 208u;

constexpr uint32_t kListRows = 176u;
constexpr uint32_t kListCountCap = 180u;
constexpr uint32_t kListSelect = 184u;
constexpr uint32_t kListTableSource = 192u;
constexpr uint32_t kListStateSource = 196u;
constexpr uint32_t kListScroll = 256u;
constexpr uint32_t kOptionsFormVtable = 0x82098874u;
constexpr uint32_t kOptionsList = 672u;
constexpr uint32_t kOptionsStockRows = 4u;
constexpr uint32_t kOptionsExtraRows = 2u;
constexpr uint32_t kOptionsRows = kOptionsStockRows + kOptionsExtraRows;
constexpr uint32_t kFormActive = 16u;
constexpr uint32_t kAcceptKey = 55u;
constexpr uint32_t kBackKey = 56u;
constexpr uint32_t kSelectListRow = 648u;
constexpr uint32_t kOptionsKeyHandler = 0x8264D770u;

struct OptionsPointer {
    int row = -1;
    bool activate = false;
};

std::mutex s_optionsPointerMutex;
OptionsPointer s_optionsPointer;
std::atomic<bool> s_optionsPointerActive{false};

bool OptionsPointerEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("MCLA_OPTIONS_MOUSE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

int OptionsPointerRow(float x, float y, int width, int height) {
    if (width <= 0 || height <= 0 ||
        std::abs(static_cast<double>(width) / height - 16.0 / 9.0) > 0.01) return -1;
    const float cardX = x * 1280.0f / static_cast<float>(width);
    const float cardY = y * 720.0f / static_cast<float>(height);
    if (!(cardX >= 216.0f && cardX <= 530.0f)) return -1;
    const float across = (cardX - 225.0f) / 300.0f;
    const float firstCenter = 335.0f + 3.0f * across;
    const float rowSpacing = 25.5f - 2.5f * across;
    const float index = (cardY - firstCenter) / rowSpacing + 0.5f;
    return index >= 0.0f && index < static_cast<float>(kOptionsRows) ? static_cast<int>(index) : -1;
}

uint32_t AllocGuestString(const char* text) {
    const uint32_t size = static_cast<uint32_t>(std::strlen(text) + 1u);
    const uint32_t buffer = CallGuest(kGuestMallocFn, size);
    if (buffer && !mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(buffer, text, size)) return 0;
    return buffer;
}

uint32_t HashString(const char* text) {
    uint32_t hash = 0;
    const bool quoted = *text == '"';
    if (quoted) ++text;
    while (*text) {
        const char c = *text;
        if (quoted && c == '"') break;
        ++text;
        uint8_t ch = static_cast<uint8_t>(c);
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        else if (ch == '\\') ch = '/';
        const uint32_t v = ch + hash;
        hash = ((1025u * v) >> 6) ^ (1025u * v);
    }
    return 32769u * (((9u * hash) >> 11) ^ (9u * hash));
}

uint32_t HashMapLookup(uint32_t map, uint32_t hash) {
    const uint32_t buckets = Read32(map);
    const uint16_t bucketCount = Read16(map + 4u);
    if (!bucketCount || !buckets) return 0;
    for (uint32_t node = Read32(buckets + 4u * (hash % bucketCount)); node; node = Read32(node + 8u))
        if (Read32(node) == hash) return Read32(node + 4u);
    return 0;
}

bool HashMapInsert(uint32_t map, uint32_t hash, uint32_t value) {
    const uint32_t buckets = Read32(map);
    const uint16_t bucketCount = Read16(map + 4u);
    if (!bucketCount || !buckets) return false;
    const uint32_t node = CallGuest(kGuestMallocFn, 12u);
    if (!node) return false;
    const uint32_t slot = buckets + 4u * (hash % bucketCount);
    Write32(node + 0u, hash);
    Write32(node + 4u, value);
    Write32(node + 8u, Read32(slot));
    Write32(slot, node);
    return true;
}

void SetStringTableText(const char* key, const char* text) {
    const uint32_t table = Read32(kStringTableGlobal);
    if (!table) return;
    char buf[132] = {};
    std::strncpy(buf, text, sizeof(buf) - 1u);
    const uint32_t hash = HashString(key);
    uint32_t buffer = HashMapLookup(table + 16u, hash);
    if (!buffer) {
        buffer = CallGuest(kGuestMallocFn, 132u);
        if (!buffer || !HashMapInsert(table + 16u, hash, buffer)) return;
    }
    (void)mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(
        buffer, buf, static_cast<uint32_t>(std::strlen(buf) + 1u));
}

void AppendMenuItem(uint32_t parent, uint32_t child) {
    if (!parent || !child || Read32(child + 32u) != 0) return;
    const uint32_t head = Read32(parent + 44u);
    if (!head) {
        Write32(parent + 44u, child);
        Write32(child + 40u, 0);
    } else {
        uint32_t last = head;
        for (uint32_t next; (next = Read32(last + 36u)) != 0; last = next) {
        }
        Write32(last + 36u, child);
        Write32(child + 40u, last);
    }
    Write32(child + 32u, parent);
    Write32(child + 36u, 0);
}

uint32_t MenuRootNode() {
    const uint32_t root = Read32(kMenuSystemGlobal);
    return root ? Read32(root + 52u) : 0;
}

uint32_t MenuEngine() {
    const uint32_t node = MenuRootNode();
    return node ? node + 4u : 0;
}

void SetStateName(uint32_t state, const char* name) {
    if (const uint32_t buffer = AllocGuestString(name)) Write32(state + 20u, buffer);
}

uint32_t CreateMenuState(const char* name) {
    const uint32_t engine = MenuEngine();
    if (!engine) return 0;
    const uint32_t state = CallGuest(kAllocStateFn, engine);
    if (!state) return 0;
    const uint32_t index = Read32(engine + 80u) - 1u;
    (void)HashMapInsert(engine + 88u, HashString(name), index);
    SetStateName(state, name);
    Write32(state + 16u, 0x42u);
    for (uint32_t offset = 24u; offset <= 44u; offset += 4u) Write32(state + offset, 0);
    return state;
}

uint32_t CreateUIMenuState(const char* name) {
    const uint32_t engine = MenuEngine();
    if (!engine) return 0;
    const uint32_t state = CallGuest(kGuestMallocFn, 56u);
    if (!state) return 0;
    (void)CallGuest(kUIObjectCtorFn, state);
    Write32(state, kUIMenuVtable);
    const uint32_t array = Read32(engine + 76u);
    const uint32_t count = Read32(engine + 80u);
    if (!array) return 0;
    Write32(array + 4u * count, state);
    Write32(engine + 80u, count + 1u);
    (void)HashMapInsert(engine + 88u, HashString(name), count);
    SetStateName(state, name);
    return state;
}

void MenuStackPush(uint32_t state) {
    if (const uint32_t node = MenuRootNode()) (void)CallGuest(kStackPushFn, node + 776u, node + 4u, state, 0u);
}

void MenuStackPop() {
    if (const uint32_t node = MenuRootNode()) (void)CallGuest(kStackPopFn, node + 776u, node + 4u, 1u);
}

enum class ItemKind { kToggle, kStringChoice, kNumberChoice };

struct ItemDef {
    const char* key;
    ItemKind kind;
    const char* option;
    const char* label;
    const char* const* values = nullptr;
    const char* const* valueLabels = nullptr;
    const double* numbers = nullptr;
    int valueCount = 0;
    const char* numberFormat = nullptr;
    const char* zeroLabel = nullptr;
};

constexpr const char* kPresetValues[] = {"custom", "low", "medium", "high", "ultra"};
constexpr const char* kPresetLabels[] = {"CUSTOM", "LOW", "MEDIUM", "HIGH", "ULTRA"};
constexpr const char* kDisplayModeValues[] = {"windowed", "borderless", "fullscreen", "borderless_fullscreen"};
constexpr const char* kDisplayModeLabels[] = {"WINDOWED", "BORDERLESS", "FULLSCREEN", "BORDERLESS FULLSCREEN"};
constexpr const char* kAspectValues[] = {"auto", "4:3", "16:9", "16:10", "21:9", "32:9", "43:18"};
constexpr const char* kAspectLabels[] = {"AUTO", "4:3", "16:9", "16:10", "21:9", "32:9", "43:18"};
constexpr const char* kWidescreenValues[] = {"auto", "on", "off"};
constexpr const char* kWidescreenLabels[] = {"AUTO", "ON", "OFF"};
constexpr const char* kPromptValues[] = {"auto", "xbox", "ps"};
constexpr const char* kPromptLabels[] = {"AUTO", "XBOX", "PLAYSTATION"};
constexpr const char* kIntroValues[] = {"normal", "skip"};
constexpr const char* kIntroLabels[] = {"NORMAL", "SKIP"};
constexpr double kFpsTargets[] = {30.0, 60.0, 120.0, 0.0};
constexpr double kAnisoLevels[] = {0.0, 2.0, 4.0, 8.0, 16.0};
constexpr double kRenderScales[] = {1.0, 2.0, 3.0};
constexpr double kLodScales[] = {0.75, 1.0, 1.5};
constexpr double kDeadzones[] = {0.0, 8.0, 16.0, 24.0, 30.0};

const ItemDef kDisplayItems[] = {
    {"PM_MxPreset", ItemKind::kStringChoice, "mcla_quality_preset", "QUALITY PRESET", kPresetValues, kPresetLabels, nullptr, 5},
    {"PM_MxDisplayMode", ItemKind::kStringChoice, "display_mode", "DISPLAY MODE", kDisplayModeValues, kDisplayModeLabels, nullptr, static_cast<int>(std::size(kDisplayModeValues))},
    {"PM_MxAspect", ItemKind::kStringChoice, "mcla_aspect_ratio", "ASPECT RATIO", kAspectValues, kAspectLabels, nullptr, static_cast<int>(std::size(kAspectValues))},
    {"PM_MxFps", ItemKind::kNumberChoice, "mcla_fps", "FRAME RATE", nullptr, nullptr, kFpsTargets, 4, "%.0f", "UNCAPPED"},
    {"PM_MxVsync", ItemKind::kToggle, "vsync", "VSYNC"},
    {"PM_MxMotionBlur", ItemKind::kToggle, "mcla_motion_blur", "MOTION BLUR"},
    {"PM_MxDof", ItemKind::kToggle, "mcla_depth_of_field", "DEPTH OF FIELD"},
    {"PM_MxMouseLook", ItemKind::kToggle, "mcla_mouse_look", "MOUSE CAMERA (HOLD RMB)"},
    {"PM_MxWidescreen", ItemKind::kStringChoice, "mcla_widescreen", "WIDESCREEN", kWidescreenValues, kWidescreenLabels, nullptr, 3},
    {"PM_MxWideHud", ItemKind::kToggle, "mcla_widescreen_hud", "WIDESCREEN HUD"},
    {"PM_MxAniso", ItemKind::kNumberChoice, "mcla_anisotropic_filter", "ANISOTROPIC FILTER", nullptr, nullptr, kAnisoLevels, 5, "%.0fX", "GAME"},
    {"PM_MxScale", ItemKind::kNumberChoice, "resolution_scale", "RENDER SCALE (NEXT START)", nullptr, nullptr, kRenderScales, 3, "%.0fX"},
    {"PM_MxAo", ItemKind::kToggle, "mcla_ambient_occlusion", "AMBIENT OCCLUSION (NEXT START)"},
    {"PM_MxShadows", ItemKind::kToggle, "mcla_shadows", "SHADOWS (NEXT START)"},
};

const ItemDef kPerformanceItems[] = {
    {"PM_MxRaceShadows", ItemKind::kToggle, "mcla_race_shadows", "RACE SHADOWS (NEXT START)"},
    {"PM_MxFastCarShadows", ItemKind::kToggle, "mcla_fast_car_shadows", "FAST CAR SHADOWS (NEXT START)"},
    {"PM_MxImpostors", ItemKind::kToggle, "mcla_foliage_impostors", "DISTANT TREES (NEXT START)"},
    {"PM_MxFsBlur", ItemKind::kToggle, "mcla_fullscreen_blur", "FULLSCREEN BLUR (NEXT START)"},
    {"PM_MxLod", ItemKind::kNumberChoice, "mcla_lod_scale", "DETAIL DISTANCE (NEXT START)", nullptr, nullptr, kLodScales, 3, "%.2f"},
};

const ItemDef kControlItems[] = {
    {"PM_MxPrompts", ItemKind::kStringChoice, "mcla_button_prompts", "BUTTON PROMPTS", kPromptValues, kPromptLabels, nullptr, 3},
    {"PM_MxVibration", ItemKind::kToggle, "mcla_vibration", "VIBRATION"},
    {"PM_MxLeftDead", ItemKind::kNumberChoice, "mcla_left_stick_deadzone", "LEFT STICK DEADZONE", nullptr, nullptr, kDeadzones, 5, "%.0f"},
    {"PM_MxRightDead", ItemKind::kNumberChoice, "mcla_right_stick_deadzone", "RIGHT STICK DEADZONE", nullptr, nullptr, kDeadzones, 5, "%.0f"},
    {"PM_MxIntro", ItemKind::kStringChoice, "mcla_intro", "INTRO (NEXT START)", kIntroValues, kIntroLabels, nullptr, 2},
    {"PM_MxHideCursor", ItemKind::kToggle, "mcla_hide_cursor", "HIDE CURSOR"},
};

struct MenuDef {
    const char* buttonKey;
    const char* label;
    const char* menuKey;
    const ItemDef* items;
    int itemCount;
};

const MenuDef kMenus[] = {
    {"PM_MxTabDisplay", "DISPLAY", "MxDisplayMenu", kDisplayItems, static_cast<int>(std::size(kDisplayItems))},
    {"PM_MxTabPerf", "PERFORMANCE", "MxPerfMenu", kPerformanceItems, static_cast<int>(std::size(kPerformanceItems))},
    {"PM_MxTabControls", "CONTROLS", "MxControlsMenu", kControlItems, static_cast<int>(std::size(kControlItems))},
};
constexpr int kMenuCount = static_cast<int>(std::size(kMenus));
constexpr int kMaxRows = 16;
constexpr int kRowWindow = 3;

bool Truthy(std::string_view v) { return v == "true" || v == "1" || v == "yes" || v == "on"; }

std::string OptionGet(const char* name) {
    return std::string(mcla::cvar::CVarSystem::Instance().GetString(name));
}

std::atomic<bool> s_settingsDirty{false};

void OptionSet(const char* name, const char* value) {
    const bool ok = mcla::cvar::CVarSystem::Instance().SetString(name, value);
    MCLA_LOG_INFO("SETTINGS-MENU: {} -> {} ok={}", name, value, ok ? 1 : 0);
    if (ok) s_settingsDirty.store(true, std::memory_order_relaxed);
}

int ItemValueCount(const ItemDef& item) { return item.kind == ItemKind::kToggle ? 2 : item.valueCount; }

std::string ItemValueLabel(const ItemDef& item, int index) {
    switch (item.kind) {
        case ItemKind::kToggle: return index ? "ON" : "OFF";
        case ItemKind::kStringChoice: return item.valueLabels[index];
        case ItemKind::kNumberChoice: {
            if (item.zeroLabel && item.numbers[index] == 0.0) return item.zeroLabel;
            char buffer[48];
            std::snprintf(buffer, sizeof buffer, item.numberFormat, item.numbers[index]);
            return buffer;
        }
    }
    return "";
}

int ItemCurrentIndex(const ItemDef& item) {
    const std::string value = OptionGet(item.option);
    switch (item.kind) {
        case ItemKind::kToggle: return Truthy(value) ? 1 : 0;
        case ItemKind::kStringChoice:
            for (int i = 0; i < item.valueCount; ++i)
                if (value == item.values[i]) return i;
            return 0;
        case ItemKind::kNumberChoice: {
            const double number = std::strtod(value.c_str(), nullptr);
            int best = 0;
            double bestDistance = -1.0;
            for (int i = 0; i < item.valueCount; ++i) {
                const double distance = std::fabs(number - item.numbers[i]);
                if (bestDistance < 0.0 || distance < bestDistance) {
                    bestDistance = distance;
                    best = i;
                }
            }
            return best;
        }
    }
    return 0;
}

void ItemSetIndex(const ItemDef& item, int index) {
    if (index < 0 || index >= ItemValueCount(item)) return;
    switch (item.kind) {
        case ItemKind::kToggle: OptionSet(item.option, index ? "true" : "false"); break;
        case ItemKind::kStringChoice: OptionSet(item.option, item.values[index]); break;
        case ItemKind::kNumberChoice: {
            char buffer[32];
            std::snprintf(buffer, sizeof buffer, "%g", item.numbers[index]);
            OptionSet(item.option, buffer);
            break;
        }
    }
}

struct MenuRows {
    uint32_t array = 0;
    uint32_t row[kMaxRows] = {};
    int lastIndex[kMaxRows] = {};
    int count = 0;
};

MenuRows s_rows[kMenuCount];
std::atomic<uint32_t> s_menuButtonKey[kMenuCount] = {};
std::atomic<uint32_t> s_menuState[kMenuCount] = {};
std::atomic<uint32_t> s_menuTitle[kMenuCount] = {};
std::atomic<int> s_activeMenu{-1};
uint32_t s_activeOptionsForm = 0;
uint32_t s_optionsRows = 0;
uint32_t s_optionsOriginalRows = 0;
uint32_t s_optionsOriginalCountCap = 0;
uint32_t s_extendedOptionsForm = 0;
std::atomic<uint32_t> s_menusCreatedFor{0};
std::atomic<uint32_t> s_settingsState{0};
std::atomic<uint32_t> s_lastList{0};
std::atomic<uint32_t> s_pauseList{0};

struct SavedList {
    uint32_t rows, countCap, table, state, select, scroll;
};
SavedList s_savedList{};

void WindowKey(const ItemDef& item, int slot, char* out, size_t size) {
    std::snprintf(out, size, "%s_w%d", item.key, slot);
}

void CentreRowWindow(MenuRows& rows, int i, const ItemDef& item, int index) {
    const int count = ItemValueCount(item);
    for (int slot = 0; slot < kRowWindow; ++slot) {
        char key[96];
        WindowKey(item, slot, key, sizeof key);
        const int value = ((index + slot - 1) % count + count) % count;
        SetStringTableText(key, ItemValueLabel(item, value).c_str());
    }
    rows.lastIndex[i] = index;
    Write32(rows.row[i] + kRowSelect, 1u);
}

uint32_t BuildValueSet(const ItemDef& item) {
    const uint32_t keys = CallGuest(kGuestMallocFn, static_cast<uint32_t>(4 * kRowWindow));
    if (!keys) return 0;
    for (int slot = 0; slot < kRowWindow; ++slot) {
        char key[96];
        WindowKey(item, slot, key, sizeof key);
        SetStringTableText(key, "");
        const uint32_t keyString = AllocGuestString(key);
        if (!keyString) return 0;
        Write32(keys + static_cast<uint32_t>(4 * slot), keyString);
    }
    const uint32_t set = CallGuest(kGuestMallocFn, 16u);
    if (!set) return 0;
    Write32(set + 0u, kStrListVtable);
    Write32(set + 4u, keys);
    Write32(set + 8u, static_cast<uint32_t>(kRowWindow));
    Write32(set + 12u, 1u);
    return set;
}

bool BuildRows(int menu) {
    MenuRows& rows = s_rows[menu];
    if (rows.array) return true;
    const MenuDef& def = kMenus[menu];
    if (def.itemCount > kMaxRows) return false;
    const uint32_t array = CallGuest(kGuestMallocFn, static_cast<uint32_t>(4 * def.itemCount));
    if (!array) return false;
    static const uint8_t zeros[kRowObjectSize] = {};
    for (int i = 0; i < def.itemCount; ++i) {
        const ItemDef& item = def.items[i];
        SetStringTableText(item.key, item.label);
        const uint32_t name = AllocGuestString(item.key);
        const uint32_t row = CallGuest(kGuestMallocFn, kRowObjectSize);
        if (!name || !row) return false;
        if (!mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(row, zeros, kRowObjectSize)) return false;
        if (item.kind == ItemKind::kToggle) {
            (void)CallGuest(kLabelRowCtorFn, row, name, 0u);
            Write32(row, kToggleRowVtable);
            Write8(row + kRowChecked, static_cast<uint8_t>(ItemCurrentIndex(item)));
            Write8(row + kRowHasBox, 1u);
            Write32(row + kRowEnabled, 1u);
            Write32(row + kRowProperty1, 0xFFFFFFFFu);
            rows.row[i] = row;
            rows.lastIndex[i] = ItemCurrentIndex(item);
        } else {
            const uint32_t set = BuildValueSet(item);
            if (!set) return false;
            (void)CallGuest(kOptionRowCtorFn, row, name, set, 1u);
            rows.row[i] = row;
            CentreRowWindow(rows, i, item, ItemCurrentIndex(item));
        }
        Write32(array + static_cast<uint32_t>(4 * i), row);
    }
    rows.count = def.itemCount;
    rows.array = array;
    MCLA_LOG_INFO("SETTINGS-MENU: '{}' built with {} rows", def.label, rows.count);
    return true;
}

void InstallRows(int menu, uint32_t list) {
    const MenuRows& rows = s_rows[menu];
    if (!list || !rows.array || rows.count <= 0) return;
    Write32(list + kListStateSource, 0);
    Write32(list + kListTableSource, 0);
    Write32(list + kListRows, rows.array);
    Write32(list + kListCountCap, (static_cast<uint32_t>(rows.count) << 16) | static_cast<uint32_t>(rows.count));
}

void SyncRowsFromOptions(int menu) {
    MenuRows& rows = s_rows[menu];
    const MenuDef& def = kMenus[menu];
    for (int i = 0; i < rows.count; ++i) {
        const ItemDef& item = def.items[i];
        const int index = ItemCurrentIndex(item);
        if (item.kind == ItemKind::kToggle) {
            rows.lastIndex[i] = index;
            Write8(rows.row[i] + kRowChecked, static_cast<uint8_t>(index));
        } else {
            CentreRowWindow(rows, i, item, index);
        }
    }
}

void PollRows(int menu) {
    MenuRows& rows = s_rows[menu];
    const MenuDef& def = kMenus[menu];
    bool changed = false;
    for (int i = 0; i < rows.count; ++i) {
        const ItemDef& item = def.items[i];
        const int count = ItemValueCount(item);
        if (item.kind == ItemKind::kToggle) {
            const int checked = ItemCurrentIndex(item);
            if (checked != rows.lastIndex[i]) {
                rows.lastIndex[i] = checked;
                Write8(rows.row[i] + kRowChecked, static_cast<uint8_t>(checked));
            }
            continue;
        }
        const int slot = static_cast<int>(Read32(rows.row[i] + kRowSelect));
        if (slot != 1) {
            const int direction = slot < 1 ? -1 : +1;
            const int index = ((rows.lastIndex[i] + direction) % count + count) % count;
            ItemSetIndex(item, index);
            CentreRowWindow(rows, i, item, index);
            changed = true;
        }
    }
    if (changed) SyncRowsFromOptions(menu);
}

uint32_t PauseMovieContext() {
    const uint32_t root = Read32(kMenuSystemGlobal);
    if (!root) return 0;
    const uint32_t movie = CallGuest(kFindMovieFn, root, kStrPauseMovie);
    return movie ? Read32(movie + 56u) : 0;
}

uint32_t FindPauseClip(uint32_t parent, std::string_view name) {
    if (!parent || name.size() >= 16u) return 0;
    auto& memory = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t child = 0;
    if (!memory.ReadU32BE(parent + 188u, &child)) return 0;
    for (uint32_t remaining = 128; child && remaining; --remaining) {
        uint32_t address = 0;
        char label[16] = {};
        if (memory.ReadU32BE(child + 196u, &address) && address &&
            memory.ReadBytes(address, label, static_cast<uint32_t>(name.size() + 1u)) &&
            label[name.size()] == '\0' && name == std::string_view(label, name.size())) return child;
        if (!memory.ReadU32BE(child + 192u, &child)) break;
    }
    return 0;
}

void ProbePauseList(PPCContext& ctx, uint8_t* base, uint32_t list) {
    static const bool enabled = [] {
        const char* value = std::getenv("MCLA_WIDESCREEN_PROBE");
        return value && value[0] == '1';
    }();
    if (!enabled || !list) return;
    const bool options = s_extendedOptionsForm && list == s_extendedOptionsForm + kOptionsList;
    if (!options && !MclaPauseScreenRecent()) return;
    HookScope scope(ctx, base);
    static thread_local uint32_t lastList = 0;
    static thread_local uint32_t lastSelection = UINT32_MAX;
    static thread_local uint32_t samples = 0;
    const uint32_t selection = Read32(list + kListSelect);
    if (samples >= 24 || (list == lastList && selection == lastSelection)) return;
    const uint32_t context = PauseMovieContext();
    if (!context) return;
    auto& memory = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t root = 0;
    if (!memory.ReadU32BE(context + 32u, &root) || !root) return;
    const uint32_t screen = FindPauseClip(root, "screen");
    const uint32_t menu = FindPauseClip(screen, "menu");
    const uint32_t slots = FindPauseClip(menu, "slotsA");
    MCLA_LOG_ERROR("MENU-POINTER-PROBE: list={:08X} options={} submenu={} selected={} context={:08X} root={:08X} screen={:08X} menu={:08X} slots={:08X}",
                   list, options, s_activeMenu.load(std::memory_order_relaxed), selection,
                   context, root, screen, menu, slots);
    for (uint32_t i = 0; slots && i < 12; ++i) {
        char name[8];
        std::snprintf(name, sizeof(name), "slot%u", i);
        const uint32_t slot = FindPauseClip(slots, name);
        float x = 0.0f, y = 0.0f;
        uint8_t alpha = 0;
        if (slot && memory.ReadF32BE(slot + 48u, &x) &&
            memory.ReadF32BE(slot + 52u, &y) && memory.ReadU8(slot + 79u, &alpha))
            MCLA_LOG_ERROR("MENU-POINTER-PROBE: slot={} clip={:08X} world={:.3f},{:.3f} alpha={}", i, slot, x, y, alpha);
    }
    ++samples;
    lastList = list;
    lastSelection = selection;
}

struct PauseChrome {
    uint32_t movie = 0;
    uint32_t tabs = 0;
    uint32_t titleBuffer = 0;
};
PauseChrome s_pauseChrome;

uint32_t PauseMenuValue(uint32_t movie) {
    return CallGuest(kGetFlashObjFn, movie, HashString("menu"), kStrMenu);
}

void CapturePauseChrome() {
    s_pauseChrome.movie = 0;
    const uint32_t movie = PauseMovieContext();
    if (!movie) return;
    const uint32_t tabs = CallGuest(kGetFlashObjFn, movie, HashString("tabs_count"), kStrTabsCount);
    const uint32_t menu = PauseMenuValue(movie);
    if (!tabs || Read32(tabs + 8u) != 3u || !menu || Read32(menu + 8u) != 5u) return;
    const uint32_t tabsCount = Read32(tabs);
    const uint32_t object = Read32(menu);
    const uint32_t vtable = object ? Read32(object) : 0;
    const uint32_t getMember = vtable ? Read32(vtable + 36u) : 0;
    if (!getMember) return;

    const uint32_t key = t_ctx->r1.u32 - 64u;
    const uint32_t value = key + 16u;
    Write32(key, kStrName);
    Write32(key + 4u, HashString("name"));
    Write32(key + 8u, 1u);
    Write32(value, 0);
    Write32(value + 8u, 7u);
    if ((CallGuest(getMember, object, key, value) & 0xffu) == 0) return;

    constexpr uint32_t capacity = 256u;
    const uint32_t title = Read32(value);
    const uint32_t type = Read32(value + 8u);
    if (!title || type > 1u) return;
    if (!s_pauseChrome.titleBuffer) s_pauseChrome.titleBuffer = CallGuest(kGuestMallocFn, capacity);
    const uint32_t buffer = s_pauseChrome.titleBuffer;
    if (!buffer) return;
    if (type == 0u) {
        if (!CallGuest(kCopyFlashStringFn, title, buffer, capacity)) return;
    } else {
        auto& heap = mcla::kernel::GuestMemoryHeap::Instance();
        uint8_t byte = 0;
        uint32_t i = 0;
        do {
            if (i == capacity || !heap.ReadU8(title + i, &byte)) return;
            Write8(buffer + i++, byte);
        } while (byte != 0);
    }
    s_pauseChrome.movie = movie;
    s_pauseChrome.tabs = tabsCount;
}

void RestorePauseChrome() {
    const uint32_t movie = s_pauseChrome.movie;
    s_pauseChrome.movie = 0;
    if (!movie || movie != PauseMovieContext()) return;
    (void)CallGuest(kSetFlashIntFn, movie, kStrTabsCount, s_pauseChrome.tabs);
    if (const uint32_t menu = PauseMenuValue(movie))
        (void)CallGuest(kSetFlashStrFn, menu, kStrName, s_pauseChrome.titleBuffer);
}

void RefreshPauseList() {
    const uint32_t list = s_pauseList.load(std::memory_order_relaxed);
    if (!list) return;
    const uint32_t vtable = Read32(list);
    const uint32_t function = vtable ? Read32(vtable + 176u) : 0;
    if (function) (void)CallGuest(function, list);
}

void ShowSubmenu() {
    const int menu = s_activeMenu.load(std::memory_order_relaxed);
    const uint32_t list = s_pauseList.load(std::memory_order_relaxed);
    if (menu < 0 || !list) return;
    InstallRows(menu, list);
    RefreshPauseList();
    const uint32_t context = PauseMovieContext();
    if (!context || context != s_pauseChrome.movie) return;
    (void)CallGuest(kSetFlashIntFn, context, kStrTabsCount, 0u);
    uint32_t title = s_menuTitle[menu].load(std::memory_order_relaxed);
    if (!title) {
        title = AllocGuestString(kMenus[menu].label);
        s_menuTitle[menu].store(title, std::memory_order_relaxed);
    }
    const uint32_t menuObject = PauseMenuValue(context);
    if (menuObject && title) (void)CallGuest(kSetFlashStrFn, menuObject, kStrName, title);
}

void RestorePauseList() {
    const uint32_t list = s_pauseList.load(std::memory_order_relaxed);
    if (!list) return;
    Write32(list + kListRows, s_savedList.rows);
    Write32(list + kListCountCap, s_savedList.countCap);
    Write32(list + kListTableSource, s_savedList.table);
    Write32(list + kListStateSource, s_savedList.state);
    Write32(list + kListSelect, s_savedList.select);
    Write32(list + kListScroll, s_savedList.scroll);
    RefreshPauseList();
}

bool OpenSettingList(int menu, uint32_t list, uint32_t submenu, uint32_t optionsForm) {
    if (!list || !BuildRows(menu)) return false;
    s_pauseList.store(list, std::memory_order_relaxed);
    s_savedList = {Read32(list + kListRows), Read32(list + kListCountCap), Read32(list + kListTableSource),
                   Read32(list + kListStateSource), Read32(list + kListSelect), Read32(list + kListScroll)};
    CapturePauseChrome();
    Write32(list + kListSelect, 0);
    Write32(list + kListScroll, 0);
    s_activeOptionsForm = optionsForm;
    s_activeMenu.store(menu, std::memory_order_relaxed);
    SyncRowsFromOptions(menu);
    if (submenu) MenuStackPush(submenu);
    ShowSubmenu();
    MCLA_LOG_INFO("SETTINGS-MENU: opened '{}' list={:08X} fromOptions={}", kMenus[menu].label, list,
                  optionsForm != 0);
    return true;
}

void AcceptSetting(int menu) {
    const uint32_t list = s_pauseList.load(std::memory_order_relaxed);
    const uint32_t index = list ? Read32(list + kListSelect) : 0xFFFFFFFFu;
    const MenuDef& def = kMenus[menu];
    if (index >= static_cast<uint32_t>(def.itemCount)) return;
    const ItemDef& item = def.items[index];
    ItemSetIndex(item, (ItemCurrentIndex(item) + 1) % ItemValueCount(item));
    SyncRowsFromOptions(menu);
    ShowSubmenu();
}

void ExtendOptionsList(uint32_t form) {
    const uint32_t list = form + kOptionsList;
    const uint32_t countCap = Read32(list + kListCountCap);
    const uint32_t rows = Read32(list + kListRows);
    if (!rows || (countCap >> 16) != kOptionsStockRows || s_extendedOptionsForm) return;
    if (!s_optionsRows) {
        const uint32_t expanded = CallGuest(kGuestMallocFn, 4u * kOptionsRows);
        if (!expanded) return;
        for (uint32_t i = 0; i < kOptionsExtraRows; ++i) {
            const MenuDef& def = kMenus[i];
            SetStringTableText(def.buttonKey, def.label);
            const uint32_t key = AllocGuestString(def.buttonKey);
            const uint32_t row = CallGuest(kGuestMallocFn, kRowObjectSize);
            static const uint8_t zeros[kRowObjectSize] = {};
            if (!key || !row ||
                !mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(row, zeros, kRowObjectSize)) return;
            (void)CallGuest(kLabelRowCtorFn, row, key, 0u);
            Write32(expanded + 4u * (kOptionsStockRows + i), row);
        }
        s_optionsRows = expanded;
    }
    for (uint32_t i = 0; i < kOptionsStockRows; ++i)
        Write32(s_optionsRows + 4u * i, Read32(rows + 4u * i));
    s_optionsOriginalRows = rows;
    s_optionsOriginalCountCap = countCap;
    s_extendedOptionsForm = form;
    Write32(list + kListRows, s_optionsRows);
    Write32(list + kListCountCap, (kOptionsRows << 16) | kOptionsRows);
    MCLA_LOG_INFO("SETTINGS-MENU: extended stock OPTIONS list at {:08X}", list);
}

void SaveSettingsIfChanged() {
    if (!s_settingsDirty.exchange(false, std::memory_order_relaxed)) return;
    auto* app = mcla::GetApp();
    if (!app) return;
    const char* overridePath = std::getenv("MCLA_MENU_SAVE_PATH");
    const std::filesystem::path path = overridePath && *overridePath ? std::filesystem::path(overridePath)
                                                                       : app->GetConfigPath();
    const bool ok = mcla::cvar::CVarSystem::Instance().SaveConfigValues(path, mcla::ConfigSaveNames());
    MCLA_LOG_INFO("SETTINGS-MENU: saved to {} ok={}", path.string(), ok ? 1 : 0);
}

void CreateSubmenus() {
    const uint32_t settings = s_settingsState.load(std::memory_order_relaxed);
    if (!settings || s_menusCreatedFor.load(std::memory_order_relaxed) == settings) return;
    for (int menu = 0; menu < kMenuCount; ++menu) {
        const MenuDef& def = kMenus[menu];
        if (menu < static_cast<int>(kOptionsExtraRows)) {
            SetStringTableText(def.buttonKey, def.label);
            SetStringTableText(def.menuKey, def.label);
            continue;
        }
        const uint32_t button = CreateMenuState(def.buttonKey);
        if (!button) return;
        AppendMenuItem(settings, button);
        SetStringTableText(def.buttonKey, def.label);
        if (!s_menuButtonKey[menu].load(std::memory_order_relaxed))
            s_menuButtonKey[menu].store(AllocGuestString(def.buttonKey), std::memory_order_relaxed);
        const uint32_t submenu = CreateUIMenuState(def.menuKey);
        if (!submenu) return;
        Write32(submenu + 32u, settings);
        s_menuState[menu].store(submenu, std::memory_order_relaxed);
        SetStringTableText(def.menuKey, def.label);
        for (int i = 0; i < def.itemCount; ++i)
            if (const uint32_t state = CreateMenuState(def.items[i].key)) AppendMenuItem(submenu, state);
        (void)BuildRows(menu);
    }
    s_menusCreatedFor.store(settings, std::memory_order_relaxed);
    MCLA_LOG_INFO("SETTINGS-MENU: {} submenus added under settings state {:08X}", kMenuCount, settings);
}

bool ButtonClicked(uint32_t key) { return key && CallGuest(kIsButtonClickedFn, key, 1u) != 0; }

bool NodeReachesList(uint32_t node, uint32_t list, int depth, int& budget) {
    if (!node || depth > 8 || --budget < 0) return false;
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    for (const uint32_t offset : {68u, 180u}) {
        uint32_t array = 0;
        uint16_t count = 0;
        if (!mem.ReadU32BE(node + offset, &array) || !mem.ReadU16BE(node + offset + 4u, &count) ||
            !array || !count || count > 64) continue;
        for (uint16_t i = 0; i < count; ++i) {
            uint32_t child = 0;
            if (!mem.ReadU32BE(array + 4u * i, &child)) break;
            if (child == list) return true;
            if (child && NodeReachesList(child, list, depth + 1, budget)) return true;
        }
    }
    return false;
}

}

void MclaClearOptionsPointer() {
    if (!OptionsPointerEnabled()) return;
    std::lock_guard lock(s_optionsPointerMutex);
    s_optionsPointer = {};
}

bool MclaOptionsPointerAvailable() {
    return s_optionsPointerActive.load(std::memory_order_relaxed);
}

void MclaOptionsPointer(float x, float y, int width, int height, bool activate) {
    const int row = OptionsPointerRow(x, y, width, height);
    std::lock_guard lock(s_optionsPointerMutex);
    if (s_optionsPointerActive.load(std::memory_order_relaxed) && !s_optionsPointer.activate)
        s_optionsPointer = {row, activate && row >= 0};
}

uint32_t g_wave3_blurObj = 0;
uint32_t g_wave3_savedTintFade = 0;
uint32_t g_wave3_savedDesatScale = 0;

void mcla_menu_capture_continue(PPCRegister tabNode) { (void)tabNode; }

bool mcla_menu_enable_save(PPCContext& ctx, uint8_t* base) {
    if (!MclaMenuEnabled()) return false;
    HookScope scope(ctx, base);
    const uint32_t saveButton = ctx.r3.u32;
    if (saveButton) {
        if (const uint32_t parent = Read32(saveButton + 32u)) {
            if (s_settingsState.exchange(parent, std::memory_order_relaxed) != parent)
                MCLA_LOG_INFO("SETTINGS-MENU: settings state {:08X}", parent);
        }
    }
    CreateSubmenus();
    return false;
}

bool mcla_menu_click(PPCContext& ctx, uint8_t* base, PPCRegister controller) {
    (void)controller;
    if (!MclaMenuEnabled() || s_menusCreatedFor.load(std::memory_order_relaxed) == 0) return false;
    HookScope scope(ctx, base);
    const int active = s_activeMenu.load(std::memory_order_relaxed);
    if (active >= 0) {
        if (s_activeOptionsForm) return false;
        AcceptSetting(active);
        return true;
    }
    for (int menu = 0; menu < kMenuCount; ++menu) {
        if (!ButtonClicked(s_menuButtonKey[menu].load(std::memory_order_relaxed))) continue;
        const uint32_t submenu = s_menuState[menu].load(std::memory_order_relaxed);
        const uint32_t list = s_lastList.load(std::memory_order_relaxed);
        return submenu && OpenSettingList(menu, list, submenu, 0u);
    }
    return false;
}

bool mcla_menu_cancel(PPCContext& ctx, uint8_t* base) {
    if (s_activeMenu.exchange(-1, std::memory_order_relaxed) < 0) return false;
    HookScope scope(ctx, base);
    if (!s_activeOptionsForm) MenuStackPop();
    s_activeOptionsForm = 0;
    RestorePauseList();
    RestorePauseChrome();
    SaveSettingsIfChanged();
    MCLA_LOG_INFO("SETTINGS-MENU: closed");
    return true;
}

bool mcla_menu_null_table_guard(PPCRegister table) {
    return MclaMenuEnabled() && table.u32 == 0;
}

bool mcla_menu_list_vtable_guard(PPCRegister list) {
    return MclaMenuEnabled() && list.u32 != 0 && Read32(list.u32) == 0;
}

PPC_FUNC(sub_82668660) {
    const uint32_t event = ctx.r4.u32;
    if (event == 17u && s_activeMenu.load(std::memory_order_relaxed) >= 0) {
        MCLA_LOG_INFO("SETTINGS-MENU: pause closed (event 17) with a submenu open");
        (void)mcla_menu_cancel(ctx, base);
    }
    __imp__sub_82668660(ctx, base);
}

PPC_FUNC(sub_82630318) {
    const uint32_t form = ctx.r3.u32;
    if (form && Read32(form) == kOptionsFormVtable && MclaMenuEnabled()) {
        HookScope scope(ctx, base);
        ExtendOptionsList(form);
        ProbePauseList(ctx, base, form + kOptionsList);
    }
    __imp__sub_82630318(ctx, base);
}

PPC_FUNC(sub_82630580) {
    const uint32_t form = ctx.r3.u32;
    if (s_extendedOptionsForm && s_extendedOptionsForm == form) {
        s_optionsPointerActive.store(false, std::memory_order_relaxed);
        MclaClearOptionsPointer();
        if (s_activeOptionsForm == form) (void)mcla_menu_cancel(ctx, base);
        const uint32_t list = form + kOptionsList;
        if (Read32(list + kListRows) == s_optionsRows) {
            Write32(list + kListRows, s_optionsOriginalRows);
            Write32(list + kListCountCap, s_optionsOriginalCountCap);
            if (Read32(list + kListSelect) >= kOptionsStockRows) Write32(list + kListSelect, 0);
            Write32(list + kListScroll, 0);
        }
        s_extendedOptionsForm = 0;
    }
    __imp__sub_82630580(ctx, base);
}

PPC_FUNC(sub_8264D770) {
    const uint32_t form = ctx.r3.u32;
    const uint32_t key = ctx.r4.u32;
    if (s_extendedOptionsForm && s_extendedOptionsForm == form && (Read32(form + kFormActive) & 0x20u)) {
        HookScope scope(ctx, base);
        const int menu = s_activeMenu.load(std::memory_order_relaxed);
        const uint32_t list = form + kOptionsList;
        ProbePauseList(ctx, base, list);
        if (s_activeOptionsForm == form && menu >= 0) {
            if (key == kAcceptKey) {
                AcceptSetting(menu);
                ctx.r3.u64 = 1;
                return;
            }
            if (key == kBackKey && mcla_menu_cancel(ctx, base)) {
                ctx.r3.u64 = 1;
                return;
            }
        } else if (menu < 0 && key == kAcceptKey && Read32(list + kListRows) == s_optionsRows) {
            const uint32_t selected = Read32(list + kListSelect);
            if (selected >= kOptionsStockRows && selected < kOptionsRows) {
                (void)OpenSettingList(static_cast<int>(selected - kOptionsStockRows), list, 0u, form);
                ctx.r3.u64 = 1;
                return;
            }
        }
    }
    __imp__sub_8264D770(ctx, base);
}

PPC_FUNC(sub_82220308) {
    const int menu = s_activeMenu.load(std::memory_order_relaxed);
    const uint32_t settings = s_settingsState.load(std::memory_order_relaxed);
    if (menu >= 0 && !s_activeOptionsForm && settings != 0 && ctx.r3.u32 == settings) {
        if (const uint32_t submenu = s_menuState[menu].load(std::memory_order_relaxed)) ctx.r3.u64 = submenu;
    }
    __imp__sub_82220308(ctx, base);
}

PPC_FUNC(sub_82631FD0) {
    const uint32_t list = ctx.r3.u32;
    if (list != 0 && MclaMenuEnabled()) {
        s_lastList.store(list, std::memory_order_relaxed);
        const int menu = s_activeMenu.load(std::memory_order_relaxed);
        if (menu >= 0 && list == s_pauseList.load(std::memory_order_relaxed)) {
            HookScope scope(ctx, base);
            PollRows(menu);
            InstallRows(menu, list);
        }
    }
    __imp__sub_82631FD0(ctx, base);
    ProbePauseList(ctx, base, list);
}

PPC_FUNC(sub_821FC588) {
    __imp__sub_821FC588(ctx, base);
    if (!OptionsPointerEnabled()) return;
    const uint32_t form = s_extendedOptionsForm;
    if (!form) return;
    const uint32_t list = form + kOptionsList;
    const bool active = (Read32(form + kFormActive) & 0x20u) && (Read32(list + kFormActive) & 0x20u) &&
                        s_activeMenu.load(std::memory_order_relaxed) < 0 &&
                        Read32(list + kListRows) == s_optionsRows && Read32(list + kListScroll) == 0;
    if (s_optionsPointerActive.exchange(active, std::memory_order_relaxed) != active) {
        if (!active) MclaClearOptionsPointer();
        MCLA_LOG_ERROR("OPTIONS-MOUSE: active={} form={:08X}", active, form);
    }
    if (!active) return;
    OptionsPointer pointer;
    {
        std::lock_guard lock(s_optionsPointerMutex);
        pointer = s_optionsPointer;
        s_optionsPointer = {};
    }
    if (pointer.row < 0) return;
    HookScope scope(ctx, base);
    const uint32_t row = static_cast<uint32_t>(pointer.row);
    const bool changed = Read32(list + kListSelect) != row;
    if (changed) {
        const uint32_t vtable = Read32(list);
        const uint32_t select = vtable ? Read32(vtable + kSelectListRow) : 0;
        if (!select) return;
        (void)CallGuest(select, list, row);
    }
    if (Read32(list + kListSelect) != row) return;
    if (pointer.activate) {
        const uint32_t handled = CallGuest(kOptionsKeyHandler, form, kAcceptKey);
        MCLA_LOG_ERROR("OPTIONS-MOUSE: click row={} handled={}", row, handled);
    } else if (changed) {
        MCLA_LOG_ERROR("OPTIONS-MOUSE: hover row={}", row);
    }
}

PPC_FUNC(sub_82660310) {
    const uint32_t controller = ctx.r3.u32;
    uint32_t vt = 0;
    if (controller != 0 && (vt = Read32(controller)) != 0 && (vt == 0x820A1FB0u || vt == 0x820A2E54u))
        MclaNotePauseScreen();
    __imp__sub_82660310(ctx, base);
}

PPC_FUNC(sub_826309E0) {
    const uint32_t key = ctx.r4.u32 & 0xFFu;
    const uint32_t list = s_pauseList.load(std::memory_order_relaxed);
    if (s_activeMenu.load(std::memory_order_relaxed) >= 0 && key >= '3' && key <= '6' && list != 0 &&
        ctx.r3.u32 != 0) {
        HookScope scope(ctx, base);
        const uint32_t container = ctx.r3.u32;
        const uint32_t arg = ctx.r5.u32;
        int budget = 512;
        const uint32_t containerVt = Read32(container);
        const uint32_t activeFn = containerVt ? Read32(containerVt + 60u) : 0;
        const uint32_t listVt = Read32(list);
        const uint32_t keyFn = listVt ? Read32(listVt + 32u) : 0;
        if (activeFn && keyFn && (CallGuest(activeFn, container) & 0xFFu) != 0 &&
            NodeReachesList(container, list, 0, budget)) {
            (void)CallGuest(keyFn, list, key, arg);
            ctx.r3.u64 = 1;
            return;
        }
    }
    __imp__sub_826309E0(ctx, base);
}

PPC_FUNC(sub_8260EBB8) {
    MclaFeProbeCount(1);
    const auto& cv = mcla::cvar::CVarSystem::Instance();
    if (MclaMenuEnabled() && cv.Has("mcla_depth_of_field") &&
        !cv.GetBool("mcla_depth_of_field") && ctx.r3.u32 != 0) {
        const uint8_t zeros[16] = {};
        (void)mcla::kernel::GuestMemoryHeap::Instance().WriteBytes(ctx.r3.u32 + 0xF0u, zeros, 16u);
    }
    __imp__sub_8260EBB8(ctx, base);
}

static bool MotionBlurDisabled() {
    static const int env = [] { const char* e = std::getenv("MCLA_MOTION_BLUR"); return e ? (e[0] == '0' ? 1 : 0) : -1; }();
    if (env >= 0) return env == 1;
    return !mcla::cvar::CVarSystem::Instance().GetBool("mcla_motion_blur");
}

PPC_FUNC(sub_8260FAA0) {
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    static const bool garageLightProbe = [] {
        const char* value = std::getenv("MCLA_GARAGE_LIGHT_PROBE");
        return value && value[0] == '1';
    }();
    if (garageLightProbe) {
        constexpr uint32_t lightingManager = 0x8287E26Cu;
        constexpr uint32_t weatherIndex = 0x8287E134u;
        constexpr uint32_t garageModeOffset = 14546u;
        static thread_local uint32_t previousManager = 0;
        static thread_local uint32_t previousWeather = UINT32_MAX;
        static thread_local uint8_t previousGarage = UINT8_MAX;
        uint32_t manager = 0, weather = 0;
        uint8_t garage = 0;
        if (mem.ReadU32BE(lightingManager, &manager) && manager &&
            mem.ReadU8(manager + garageModeOffset, &garage) && mem.ReadU32BE(weatherIndex, &weather) &&
            (manager != previousManager || garage != previousGarage || weather != previousWeather)) {
            previousManager = manager;
            previousGarage = garage;
            previousWeather = weather;
            MCLA_LOG_ERROR("GARAGE-LIGHT-PROBE manager={:08X} garageMode={} weatherIndex={}", manager, garage, weather);
        }
    }
    const uint32_t rec = ctx.r3.u32;
    uint32_t blurRt = 0, sceneRt = 0;
    const bool swap = MotionBlurDisabled() && rec != 0 && mem.ReadU32BE(rec + 56u, &blurRt) &&
                      mem.ReadU32BE(rec + 92u, &sceneRt) && sceneRt != 0 &&
                      mem.WriteU32BE(rec + 56u, sceneRt);
    __imp__sub_8260FAA0(ctx, base);
    if (swap) (void)mem.WriteU32BE(rec + 56u, blurRt);
}

PPC_FUNC(sub_8260E9A0) {
    MclaFeProbeCount(0);
    if (MotionBlurDisabled() && ctx.r3.u32 != 0) {
        static std::atomic<uint32_t> s_n{0};
        if (s_n.fetch_add(1) == 0)
            MCLA_LOG_INFO("MOTION-BLUR: off -- sub_8260E9A0 streak pass skipped, "
                          "sub_8260FAA0 RenderMap [rec+56] -> scene [rec+92]");
        return;
    }
    const uint32_t obj = g_wave3_blurObj;
    if (MclaMenuEnabled() && obj != 0 && ctx.r3.u32 == obj) {
        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
        const bool blur = mcla::cvar::CVarSystem::Instance().GetBool("mcla_motion_blur");
        (void)mem.WriteU32BE(obj + 3400u, blur ? g_wave3_savedTintFade : 0u);
        (void)mem.WriteU32BE(obj + 3404u, blur ? g_wave3_savedDesatScale : 0u);
    }
    __imp__sub_8260E9A0(ctx, base);
}
