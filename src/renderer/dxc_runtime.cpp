#include "dxc_runtime.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>
#include <dxc/dxcapi.h>
#include <d3d12shader.h>
#include <wrl/client.h>

#include <atomic>
#include "common/logging.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcla::renderer {

namespace {

template <typename T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

static_assert(DxcRuntime::kSitCbuffer == D3D_SIT_CBUFFER);
static_assert(DxcRuntime::kSitTexture == D3D_SIT_TEXTURE);
static_assert(DxcRuntime::kSitSampler == D3D_SIT_SAMPLER);
static_assert(DxcRuntime::kSitStructuredBuffer == D3D_SIT_STRUCTURED);
static_assert(DxcRuntime::kSitByteAddressBuffer == D3D_SIT_BYTEADDRESS);

std::wstring ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                      nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string WinErrorText(DWORD code) {
    char buf[512] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, buf, static_cast<DWORD>(sizeof(buf)), nullptr);
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

std::string HexHr(HRESULT hr) {
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

enum class Stage { Unknown, Vertex, Pixel, Compute };

Stage StageOf(std::string_view profile) {
    if (profile.rfind("vs_", 0) == 0) return Stage::Vertex;
    if (profile.rfind("ps_", 0) == 0) return Stage::Pixel;
    if (profile.rfind("cs_", 0) == 0) return Stage::Compute;
    return Stage::Unknown;
}

const char* StageName(Stage s) {
    switch (s) {
    case Stage::Vertex: return "vs";
    case Stage::Pixel: return "ps";
    case Stage::Compute: return "cs";
    case Stage::Unknown: return "unknown";
    }
    return "unknown";
}

struct StageCounters {
    std::atomic<uint64_t> submitted{0};
    std::atomic<uint64_t> ok{0};
    std::atomic<uint64_t> failed{0};
    std::atomic<bool> firstFailureLogged{false};
};

StageCounters g_vert, g_pix, g_comp, g_unknown;

constexpr uint32_t kCensusFirstN = 4;
constexpr uint32_t kCensusEvery = 200;

bool ShouldLog(uint64_t n) { return n <= kCensusFirstN || (n % kCensusEvery) == 0; }

int64_t QpcNowUs() {
    static const LONGLONG freqHz = [] {
        LARGE_INTEGER f{};
        return QueryPerformanceFrequency(&f) && f.QuadPart > 0 ? f.QuadPart : 0LL;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (freqHz == 0) return 0;
    return static_cast<int64_t>((now.QuadPart * 1000000LL) / freqHz);
}
std::atomic<uint64_t> g_dxLatencyN{0};
std::atomic<uint64_t> g_dxLatencyUsTotal{0};
std::atomic<uint64_t> g_dxLatencyMax{0};
std::atomic<uint64_t> g_dxCacheHits{0};
std::atomic<uint64_t> g_scBypasses{0};

constexpr size_t kDxilCacheMax = 512;

uint64_t DxilCacheKeyOf(std::string_view hlsl, std::string_view entry,
                        std::string_view profile, bool keepReflection) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](std::string_view s) {
        for (char ch : s) {
            h ^= static_cast<unsigned char>(ch);
            h *= 1099511628211ull;
        }
        h ^= 0xFFull;
        h *= 1099511628211ull;
    };
    mix(hlsl);
    mix(entry);
    mix(profile);
    h ^= keepReflection ? 1ull : 2ull;
    h *= 1099511628211ull;
    return h;
}

std::string ResolveShaderCachePath(std::string_view relative, bool allowOverride) {
    static const bool s_oldCwdPaths = [] {
        const char* e = std::getenv("MCLA_NO_SHADER_CACHE_PATH_FIX");
        return e && e[0] == '1';
    }();
    std::string path(relative);
    const char* mode = "cwd";
    if (allowOverride) {
        if (const char* env = std::getenv("MCLA_SHADER_CACHE"); env && *env) {
            path = env;
            mode = "override";
        }
    }
    if (std::string_view(mode) == "cwd" && !s_oldCwdPaths) {
        std::vector<char> exe(32768, '\0');
        const DWORD n = GetModuleFileNameA(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        if (n > 0 && n < exe.size()) {
            const std::filesystem::path dir =
                std::filesystem::path(std::string(exe.data(), n)).parent_path();
            if (!dir.empty()) {
                path = (dir / std::filesystem::path(path)).string();
                mode = "exe";
            }
        }
    }
    static std::atomic<uint64_t> s_pathResolutions{0};
    const uint64_t n = s_pathResolutions.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ShouldLog(n)) {
        MCLA_LOG_INFO("SHADER-CACHE-PATH #{} mode={} path={} positiveControl=1",
                      n, mode, path);
    }
    return path;
}

struct DiskShader { std::vector<uint8_t> dxil, refl; };
std::mutex g_diskMutex;
std::unordered_map<uint64_t, DiskShader> g_disk;
bool g_diskLoaded = false;
std::atomic<uint64_t> g_scHits{0}, g_scMisses{0};

void LoadDiskCacheLocked() {
    g_diskLoaded = true;
    const std::string path = ResolveShaderCachePath("shader_cache.bin", true);
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        MCLA_LOG_WARN("SHADER-CACHE load path={} -- file absent, every shader is a miss", path);
        return;
    }
    f.seekg(0, std::ios::end);
    const std::streamoff end = f.tellg();
    f.seekg(0, std::ios::beg);
    if (end < 12) {
        MCLA_LOG_ERROR("SHADER-CACHE load path={} -- truncated header, ignored", path);
        return;
    }
    const uint64_t fileSize = static_cast<uint64_t>(end);
    char magic[4]; uint32_t ver = 0, count = 0;
    f.read(magic, 4); f.read(reinterpret_cast<char*>(&ver), 4); f.read(reinterpret_cast<char*>(&count), 4);
    if (!f || std::memcmp(magic, "MCSC", 4) != 0 || ver != 1) {
        MCLA_LOG_ERROR("SHADER-CACHE load path={} -- bad header, ignored", path);
        return;
    }
    if (count > (fileSize - 12) / 16) {
        MCLA_LOG_ERROR("SHADER-CACHE load path={} -- count={} exceeds file bounds, ignored",
                       path, count);
        return;
    }
    uint64_t offset = 12;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t key = 0; uint32_t ds = 0, rs = 0;
        f.read(reinterpret_cast<char*>(&key), 8);
        f.read(reinterpret_cast<char*>(&ds), 4);
        f.read(reinterpret_cast<char*>(&rs), 4);
        const uint64_t payload = static_cast<uint64_t>(ds) + rs;
        if (!f || ds == 0 || payload > fileSize - offset) {
            MCLA_LOG_ERROR("SHADER-CACHE load path={} -- truncated/invalid entry {}, ignored tail",
                           path, i);
            break;
        }
        DiskShader e; e.dxil.resize(ds); e.refl.resize(rs);
        f.read(reinterpret_cast<char*>(e.dxil.data()), ds);
        f.read(reinterpret_cast<char*>(e.refl.data()), rs);
        if (!f) {
            MCLA_LOG_ERROR("SHADER-CACHE load path={} -- truncated entry {}, ignored tail", path, i);
            break;
        }
        offset += 16 + payload;
        g_disk.emplace(key, std::move(e));
    }
    if (offset != fileSize) {
        MCLA_LOG_ERROR("SHADER-CACHE load path={} -- {} trailing byte(s) ignored",
                       path, fileSize - offset);
    }
    MCLA_LOG_INFO("SHADER-CACHE load path={} entries={}", path, g_disk.size());
}

std::string Flatten(std::string_view s, size_t maxLen = 220) {
    std::string out;
    out.reserve(std::min(s.size(), maxLen));
    bool sp = false;
    for (char ch : s) {
        const bool ws = (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ');
        if (ws) {
            sp = !out.empty();
            continue;
        }
        if (sp) {
            out += ' ';
            sp = false;
        }
        out += ch;
        if (out.size() >= maxLen) {
            out += "...";
            break;
        }
    }
    return out;
}

void RecordOutcome(Stage stage, bool ok, const char* reason, const char* detail) {
    StageCounters& c = stage == Stage::Vertex     ? g_vert
                       : stage == Stage::Pixel   ? g_pix
                       : stage == Stage::Compute ? g_comp
                                                 : g_unknown;
    const uint64_t n = c.submitted.fetch_add(1) + 1;
    if (ok) {
        const uint64_t k = c.ok.fetch_add(1) + 1;
        if (ShouldLog(k)) {
            MCLA_LOG_INFO("PC-TRANSLATE stage={} ok#{} submitted={} failed=0",
                          StageName(stage), k, n);
        }
        return;
    }
    const uint64_t k = c.failed.fetch_add(1) + 1;
    if (ShouldLog(k)) {
        MCLA_LOG_ERROR("PC-TRANSLATE stage={} FAILED reason={} failed#{} submitted={} detail={}",
                       StageName(stage), reason, k, n, detail ? detail : "<none>");
    }
    if (!c.firstFailureLogged.exchange(true)) {

        MCLA_LOG_ERROR("PC-TRANSLATE-FIRST-FAILURE stage={} reason={} detail={}",
                       StageName(stage), reason, detail ? detail : "<none>");
    }
}

}

static std::atomic<uint32_t> s_reflectMissing{0};

struct DxcRuntime::Impl {
    HMODULE dxil = nullptr;
    HMODULE dxcompiler = nullptr;
    DxcCreateInstanceProc createInstance = nullptr;
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;

    ComPtr<IDxcBlob> lastReflection;
    uint64_t lastReflectionKey = 0;
    uint64_t lastReflectionSize = 0;

    struct DxilCacheEntry {
        std::string hlsl;
        std::string entry;
        std::string profile;
        bool keepReflection = false;
        std::vector<uint8_t> dxil;
        ComPtr<IDxcBlob> reflection;
        uint64_t reflectionSize = 0;
    };
    std::unordered_map<uint64_t, DxilCacheEntry> dxilCache;
    std::deque<uint64_t> dxilCacheOrder;

    std::mutex dxilCacheMutex;
};

uint64_t DxcHashBytes(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

DxcRuntime::DxcRuntime() : impl_(new Impl{}) {}

DxcRuntime::~DxcRuntime() {
    if (!impl_) return;
    impl_->utils.Reset();
    impl_->compiler.Reset();

    impl_->dxilCache.clear();
    impl_->dxilCacheOrder.clear();

    impl_->lastReflection.Reset();
    if (impl_->dxcompiler) FreeLibrary(impl_->dxcompiler);
    if (impl_->dxil) FreeLibrary(impl_->dxil);

    delete impl_;
    impl_ = nullptr;
}

bool DxcRuntime::Load(std::string_view dllDir, std::string& usedDir, std::string& error) {
    usedDir.clear();
    error.clear();
    if (loaded_) {
        usedDir = usedDir_;
        return true;
    }
    if (!impl_) return false;
    const int64_t loadT0 = QpcNowUs();
    uint32_t candidatesProbed = 0;

    struct Candidate { std::string dir; const char* origin; };
    std::vector<Candidate> candidates;
    if (!dllDir.empty()) candidates.push_back({std::string(dllDir), "explicit dir"});
    if (const char* env = std::getenv("MCLA_DXC_DIR"); env && *env)
        candidates.push_back({env, "MCLA_DXC_DIR"});

    std::string exeDir;
    {
        char exe[1024] = {};
        const DWORD n = GetModuleFileNameA(nullptr, exe, sizeof(exe));
        if (n > 0 && n < sizeof(exe)) {
            std::string exePath(exe, n);
            const size_t sep = exePath.find_last_of("/\\");
            if (sep != std::string::npos) {
                exeDir = exePath.substr(0, sep);
                candidates.push_back({exeDir, "exe dir"});
                candidates.push_back({exeDir + "\\dxc", "exe dir/dxc"});
            }
        }
    }

    const auto addAnchored = [&](const char* rel, const char* origin) {
        candidates.push_back({rel, origin});
        if (exeDir.empty()) return;
        std::string a = exeDir + "\\" + rel;
        candidates.push_back({a, "exe-anchored"});
        const size_t up = exeDir.find_last_of("/\\");
        if (up != std::string::npos) {
            candidates.push_back({exeDir.substr(0, up) + "\\" + rel, "repo-anchored"});
        }
    };

    addAnchored("third_party\\dxc\\bin\\x64", "repo-relative (inc-only tree)");
    addAnchored("build\\third_party\\dxc\\bin\\x64", "repo-relative (build dir)");

    addAnchored(".research\\XenosRecomp\\thirdparty\\dxc-bin\\bin\\x64",
                "XenosRecomp thirdparty checkout");

    std::string dir;
    std::string rejected;
    for (const auto& c : candidates) {
        if (c.dir.empty()) continue;
        ++candidatesProbed;
        const std::string sep =
            (c.dir.back() == '/' || c.dir.back() == '\\') ? "" : "\\";
        const std::string compilerPath = c.dir + sep + "dxcompiler.dll";
        const std::string dxilPath = c.dir + sep + "dxil.dll";
        const DWORD compilerAttr = GetFileAttributesA(compilerPath.c_str());
        const DWORD dxilAttr = GetFileAttributesA(dxilPath.c_str());
        if (compilerAttr != INVALID_FILE_ATTRIBUTES && dxilAttr != INVALID_FILE_ATTRIBUTES) {
            dir = c.dir + sep;
            break;
        }
        if (!rejected.empty()) rejected += "; ";
        rejected += c.dir;
        rejected += " (";
        rejected += c.origin;
        rejected += "): ";
        if (compilerAttr == INVALID_FILE_ATTRIBUTES && dxilAttr == INVALID_FILE_ATTRIBUTES)
            rejected += "no dxcompiler.dll and no dxil.dll";
        else if (compilerAttr == INVALID_FILE_ATTRIBUTES)
            rejected += "no dxcompiler.dll";
        else
            rejected += "no dxil.dll";
    }
    if (dir.empty()) {
        error = "DXC DLLs not found. Set MCLA_DXC_DIR to a directory containing "
                "dxcompiler.dll AND dxil.dll, or put that pair beside mcla.exe. "
                "Tried: ";
        error += rejected.empty() ? std::string("(no candidate directory)") : rejected;
        MCLA_LOG_ERROR("DXC-RUNTIME-LOAD-FAILED reason=dll-pair-not-found tried={}",
                       rejected.empty() ? "(no candidate directory)" : rejected);
        return false;
    }

    char absCompilerPath[MAX_PATH] = {};
    char absDxilPath[MAX_PATH] = {};
    GetFullPathNameA((dir + "dxcompiler.dll").c_str(), MAX_PATH, absCompilerPath, nullptr);
    GetFullPathNameA((dir + "dxil.dll").c_str(), MAX_PATH, absDxilPath, nullptr);
    const std::string resolvedDxil = absDxilPath[0] ? std::string(absDxilPath) : (dir + "dxil.dll");
    const std::string resolvedCompiler = absCompilerPath[0] ? std::string(absCompilerPath) : (dir + "dxcompiler.dll");

    impl_->dxil = LoadLibraryA(resolvedDxil.c_str());
    if (!impl_->dxil) {
        error = "LoadLibrary(dxil.dll) failed: " + WinErrorText(GetLastError());
        MCLA_LOG_ERROR("DXC-RUNTIME-LOAD-FAILED reason=loadlibrary-dxil-failed "
                       "path={} detail={}",
                       resolvedDxil, error);
        return false;
    }
    impl_->dxcompiler =
        LoadLibraryExA(resolvedCompiler.c_str(), nullptr,
                       LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                           LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!impl_->dxcompiler) {
        impl_->dxcompiler = LoadLibraryA(resolvedCompiler.c_str());
    }
    if (!impl_->dxcompiler) {
        error = "LoadLibrary(dxcompiler.dll) failed: " + WinErrorText(GetLastError());
        MCLA_LOG_ERROR("DXC-RUNTIME-LOAD-FAILED reason=loadlibrary-dxcompiler-failed "
                       "path={} detail={}",
                       resolvedCompiler, error);
        return false;
    }
    impl_->createInstance = reinterpret_cast<DxcCreateInstanceProc>(
        GetProcAddress(impl_->dxcompiler, "DxcCreateInstance"));
    if (!impl_->createInstance) {
        error = "DxcCreateInstance export not found in dxcompiler.dll";
        MCLA_LOG_ERROR("DXC-RUNTIME-LOAD-FAILED reason=missing-dxccreateinstance-export "
                       "path={}",
                       dir + "dxcompiler.dll");
        return false;
    }

    HRESULT hr = impl_->createInstance(
        CLSID_DxcCompiler, __uuidof(IDxcCompiler3),
        reinterpret_cast<void**>(impl_->compiler.GetAddressOf()));
    if (FAILED(hr)) {
        error = "DxcCreateInstance(CLSID_DxcCompiler) failed " + HexHr(hr);
        MCLA_LOG_ERROR("DXC-RUNTIME-LOAD-FAILED reason=createinstance-compiler-failed "
                       "path={} hr={}",
                       dir, HexHr(hr));
        return false;
    }
    hr = impl_->createInstance(CLSID_DxcUtils, __uuidof(IDxcUtils),
                               reinterpret_cast<void**>(impl_->utils.GetAddressOf()));
    if (FAILED(hr)) {
        error = "DxcCreateInstance(CLSID_DxcUtils) failed " + HexHr(hr);
        MCLA_LOG_ERROR("DXC-RUNTIME-LOAD-FAILED reason=createinstance-utils-failed "
                       "path={} hr={}",
                       dir, HexHr(hr));
        return false;
    }

    usedDir = dir;
    usedDir_ = dir;
    loaded_ = true;

    MCLA_LOG_INFO("DXC-RUNTIME-LOADED path={}", dir);

    MCLA_LOG_INFO("DXC-LOAD-TIME ms={} candidatesProbed={} -- DLL search + "
                  "LoadLibrary + DxcCreateInstance cost",
                  static_cast<uint64_t>((QpcNowUs() - loadT0) / 1000),
                  candidatesProbed);
    return true;
}

bool DxcRuntime::TryLookupPrecompiledDxil(std::string_view hlsl, std::string_view entry,
                                          std::string_view profile, bool keepReflection,
                                          std::vector<uint8_t>& outDxil) const {
    outDxil.clear();
    const Stage stage = StageOf(profile);
    const std::string_view effEntry = entry.empty() ? std::string_view("main") : entry;
    const uint64_t cacheKey = DxilCacheKeyOf(hlsl, effEntry, profile, keepReflection);

    static const bool s_noPrecompiled = [] {
        const char* e = std::getenv("MCLA_NO_PRECOMPILED_SHADERS");
        return e && e[0] == '1';
    }();
    if (s_noPrecompiled) {
        const uint64_t n = g_scBypasses.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLog(n)) {
            MCLA_LOG_INFO("SHADER-CACHE-BYPASS #{} key={:016X} stage={} total={} "
                          "-- MCLA_NO_PRECOMPILED_SHADERS=1; DXIL/runtime fallback retained",
                          n, cacheKey, StageName(stage), n);
        }
        return false;
    }

    const DiskShader* d = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_diskMutex);
        if (!g_diskLoaded) LoadDiskCacheLocked();
        auto it = g_disk.find(cacheKey);
        if (it != g_disk.end()) d = &it->second;
    }
    if (d && !d->dxil.empty()) {
        ComPtr<IDxcBlobEncoding> rb;
        if (!d->refl.empty() && impl_ && impl_->utils) {
            impl_->utils->CreateBlob(d->refl.data(), static_cast<uint32_t>(d->refl.size()),
                                     DXC_CP_ACP, rb.GetAddressOf());
        }
        outDxil = d->dxil;
        if (impl_) {
            impl_->lastReflection = rb;
            impl_->lastReflectionKey = rb ? DxcHashBytes(outDxil.data(), outDxil.size()) : 0;
            impl_->lastReflectionSize = d->refl.size();
        }
        const uint64_t n = g_scHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLog(n))
            MCLA_LOG_INFO("SHADER-CACHE hit #{} key={:016X} stage={} misses={}", n, cacheKey,
                          StageName(stage), g_scMisses.load(std::memory_order_relaxed));
        return true;
    }
    const uint64_t n = g_scMisses.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ShouldLog(n))
        MCLA_LOG_INFO("SHADER-CACHE miss #{} key={:016X} stage={} hits={} -- DXC fallback",
                      n, cacheKey, StageName(stage), g_scHits.load(std::memory_order_relaxed));

    const char* dump = std::getenv("MCLA_DUMP_SHADER_HLSL");
    if (dump && dump[0] == '1') {
        const std::string dumpPath = ResolveShaderCachePath(
            fmt::format("shader_hlsl/{:016X}.{}.{}.{}.hlsl", cacheKey, effEntry,
                        profile, keepReflection ? 1 : 0), false);
        std::error_code ec;
        const std::filesystem::path parent = std::filesystem::path(dumpPath).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
        std::ofstream out(dumpPath, std::ios::binary);
        out.write(hlsl.data(), static_cast<std::streamsize>(hlsl.size()));
    }
    return false;
}

bool DxcRuntime::Compile(std::string_view hlsl, std::string_view entry,
                          std::string_view profile, std::vector<uint8_t>& dxil,
                          std::string& error, bool keepReflection,
                          bool checkPrecompiled) const {
    dxil.clear();
    error.clear();

    static const std::string s_patch = [] { const char* e = std::getenv("MCLA_HLSL_PATCH"); return std::string(e ? e : ""); }();
    std::string patched;
    if (const size_t bar = s_patch.find('|'); bar != std::string::npos) {
        const std::string find = s_patch.substr(0, bar);
        if (const size_t at = hlsl.find(find); !find.empty() && at != std::string_view::npos) {
            patched.assign(hlsl);
            patched.replace(at, find.size(), s_patch.substr(bar + 1));
            hlsl = patched;
            MCLA_LOG_WARN("HLSL-PATCH applied ({} bytes)", patched.size());
        }
    }
    const Stage stage = StageOf(profile);
    if (!impl_ || !impl_->compiler || !impl_->utils || !loaded_) {
        error = "DxcRuntime not loaded";

        RecordOutcome(stage, false, "runtime-not-loaded", "DxcRuntime::Load never succeeded");
        return false;
    }

    const int64_t compileT0 = QpcNowUs();
    const std::string_view effEntry = entry.empty() ? std::string_view("main") : entry;
    const uint64_t cacheKey = DxilCacheKeyOf(hlsl, effEntry, profile, keepReflection);
    bool cacheHit = false;
    std::vector<uint8_t> cachedDxil;
    ComPtr<IDxcBlob> cachedReflection;
    uint64_t cachedReflectionSize = 0;
    {
        std::lock_guard<std::mutex> lk(impl_->dxilCacheMutex);
        auto hit = impl_->dxilCache.find(cacheKey);
        if (hit != impl_->dxilCache.end() && hit->second.keepReflection == keepReflection &&
            std::string_view(hit->second.hlsl) == hlsl &&
            std::string_view(hit->second.entry) == effEntry &&
            std::string_view(hit->second.profile) == profile) {
            cachedDxil = hit->second.dxil;
            cachedReflection = hit->second.reflection;
            cachedReflectionSize = hit->second.reflectionSize;
            cacheHit = true;
        }
    }
    if (cacheHit) {
        dxil = std::move(cachedDxil);
        if (cachedReflection) {
            impl_->lastReflection = cachedReflection;
            impl_->lastReflectionKey = DxcHashBytes(dxil.data(), dxil.size());
            impl_->lastReflectionSize = cachedReflectionSize;
        } else {
            impl_->lastReflection.Reset();
            impl_->lastReflectionKey = 0;
            impl_->lastReflectionSize = 0;
        }
        const uint64_t n = g_dxCacheHits.fetch_add(1) + 1;
        if (ShouldLog(n)) {
            MCLA_LOG_INFO("DXC-CACHE-HIT #{} stage={} -- DXIL served from the "
                          "cache without an IDxcCompiler3::Compile call for "
                          "the same HLSL+entry+profile; PC-TRANSLATE "
                          "submitted still counts real DXC compilations only",
                          n, StageName(stage));
        }

        return true;
    }

    if (checkPrecompiled) {
        if (TryLookupPrecompiledDxil(hlsl, effEntry, profile, keepReflection, dxil)) {
            return true;
        }
    }

    ComPtr<IDxcBlobEncoding> sourceBlob;
    HRESULT hr = impl_->utils->CreateBlobFromPinned(
        hlsl.data(), static_cast<uint32_t>(hlsl.size()), DXC_CP_UTF8,
        sourceBlob.GetAddressOf());
    if (FAILED(hr) || !sourceBlob) {
        error = "IDxcUtils::CreateBlobFromPinned failed " + HexHr(hr);
        RecordOutcome(stage, false, "source-blob-create-failed", error.c_str());
        return false;
    }

    DxcBuffer source{};
    source.Ptr = sourceBlob->GetBufferPointer();
    source.Size = sourceBlob->GetBufferSize();

    const std::wstring wEntry = ToWide(entry.empty() ? "main" : entry);
    const std::wstring wProfile = ToWide(profile);
    std::vector<const wchar_t*> args;
    args.push_back(L"-E");
    args.push_back(wEntry.c_str());
    args.push_back(L"-T");
    args.push_back(wProfile.c_str());
    args.push_back(L"-HV");
    args.push_back(L"2021");
    args.push_back(L"-all-resources-bound");
    args.push_back(L"-Wno-ignored-attributes");
    if (!keepReflection) {
        args.push_back(L"-Qstrip_reflect");
        args.push_back(L"-Qstrip_debug");
    }

    ComPtr<IDxcResult> result;
    hr = impl_->compiler->Compile(&source, args.data(), static_cast<uint32_t>(args.size()),
                                  nullptr, __uuidof(IDxcResult),
                                  reinterpret_cast<void**>(result.GetAddressOf()));
    if (FAILED(hr) || !result) {
        error = "IDxcCompiler3::Compile failed " + HexHr(hr);
        RecordOutcome(stage, false, "compiler-call-failed", error.c_str());
        return false;
    }

    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) {
        ComPtr<IDxcBlobEncoding> errBlob;
        if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobEncoding),
                                        reinterpret_cast<void**>(errBlob.GetAddressOf()),
                                        nullptr)) &&
            errBlob && errBlob->GetBufferSize() > 0) {
            error.assign(static_cast<const char*>(errBlob->GetBufferPointer()),
                         errBlob->GetBufferSize());
        }
        if (error.empty()) error = "DXC compile failed (no diagnostics)";

        RecordOutcome(stage, false, "dxc-diagnostic-rejected", Flatten(error).c_str());
        return false;
    }

    ComPtr<IDxcBlob> obj;
    hr = result->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob),
                           reinterpret_cast<void**>(obj.GetAddressOf()), nullptr);
    if (FAILED(hr) || !obj || obj->GetBufferSize() == 0) {
        error = "no DXIL object produced by DXC";
        RecordOutcome(stage, false, "no-dxil-object", error.c_str());
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(obj->GetBufferPointer());
    dxil.assign(p, p + obj->GetBufferSize());

    impl_->lastReflection.Reset();
    impl_->lastReflectionKey = 0;
    impl_->lastReflectionSize = 0;
    ComPtr<IDxcBlob> reflection;
    hr = result->GetOutput(DXC_OUT_REFLECTION, __uuidof(IDxcBlob),
                           reinterpret_cast<void**>(reflection.GetAddressOf()),
                           nullptr);
    if (SUCCEEDED(hr) && reflection && reflection->GetBufferSize() > 0) {
        impl_->lastReflection = reflection;
        impl_->lastReflectionKey = DxcHashBytes(dxil.data(), dxil.size());
        impl_->lastReflectionSize = reflection->GetBufferSize();
    } else {
        const uint32_t n = s_reflectMissing.fetch_add(1) + 1;
        if (n <= 4 || (n % 200) == 0) {
            MCLA_LOG_WARN("DXC-REFLECT-MISSING #{} stage={} hr={} -- the compile "
                          "SUCCEEDED and the DXIL was returned; only the "
                          "reflection output is absent, so ReflectBindings will "
                          "fall back to the container path",
                          n, StageName(stage), HexHr(hr));
        }
    }

    {
        ComPtr<IDxcBlobEncoding> errBlob;

        const HRESULT errHr = result->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobEncoding),
                                                reinterpret_cast<void**>(errBlob.GetAddressOf()),
                                                nullptr);
        const uint32_t errBytes = errBlob ? errBlob->GetBufferSize() : 0u;
        static std::atomic<uint32_t> s_outputs{0};
        const uint32_t n = s_outputs.fetch_add(1) + 1;
        if (n <= 4 || (n % 200) == 0) {
            MCLA_LOG_INFO("DXC-OUTPUTS #{} stage={} keepReflection={} objectBytes={} "
                          "errorsBytes={} errorsHr={} reflectionBytes={} "
                          "-- what DXC returned for a compile it ACCEPTED; "
                          "errorsBytes=0 means DXC had no diagnostic, so a later "
                          "CreateGraphicsPipelineState failure is NOT a compile "
                          "failure",
                          n, StageName(stage), keepReflection ? 1 : 0,
                          static_cast<uint32_t>(dxil.size()),
                          errBytes, HexHr(errHr),
                          static_cast<uint32_t>(impl_->lastReflectionSize));
        }
    }

    {
        const int64_t usDelta = QpcNowUs() - compileT0;
        const uint64_t us = usDelta > 0 ? static_cast<uint64_t>(usDelta) : 0u;
        const uint64_t n = g_dxLatencyN.fetch_add(1) + 1;
        const uint64_t totalUs = g_dxLatencyUsTotal.fetch_add(us) + us;
        uint64_t maxUs = g_dxLatencyMax.load(std::memory_order_relaxed);
        while (us > maxUs && !g_dxLatencyMax.compare_exchange_weak(
                                 maxUs, us, std::memory_order_relaxed)) {
        }
        if (ShouldLog(n)) {
            MCLA_LOG_INFO("DXC-LATENCY #{} stage={} compileUs={} avgUs={} "
                          "maxUs={} -- wall time of one successful "
                          "DxcRuntime::Compile (blob + DXC + reflection + "
                          "errors); PC-TRANSLATE counts the compile, this "
                          "says what it cost",
                          n, StageName(stage), us, totalUs / n, maxUs);
        }
    }

    {
        std::lock_guard<std::mutex> lk(impl_->dxilCacheMutex);
        if (impl_->dxilCache.find(cacheKey) == impl_->dxilCache.end()) {
            while (impl_->dxilCache.size() >= kDxilCacheMax) {
                const uint64_t oldKey = impl_->dxilCacheOrder.front();
                impl_->dxilCacheOrder.pop_front();
                impl_->dxilCache.erase(oldKey);
            }
        }
        Impl::DxilCacheEntry fresh;
        fresh.hlsl = std::string(hlsl);
        fresh.entry = std::string(effEntry);
        fresh.profile = std::string(profile);
        fresh.keepReflection = keepReflection;
        fresh.dxil = dxil;
        fresh.reflection = impl_->lastReflection;
        fresh.reflectionSize = impl_->lastReflectionSize;
        auto inserted = impl_->dxilCache.insert_or_assign(cacheKey, std::move(fresh));
        if (inserted.second) {
            impl_->dxilCacheOrder.push_back(cacheKey);
        }
    }

    RecordOutcome(stage, true, nullptr, nullptr);
    return true;
}

bool ReflectFromShader(ID3D12ShaderReflection* reflector,
                       std::vector<DxcRuntime::ResourceBinding>& out);

bool DxcRuntime::ReflectBindings(const std::vector<uint8_t>& dxil,
                                 std::vector<ResourceBinding>& out,
                                 std::string& error) const {
    out.clear();
    error.clear();

    if (!impl_ || !impl_->utils || !loaded_) {
        error = "DxcRuntime not loaded";
        return false;
    }

    ComPtr<IDxcBlobEncoding> dxilBlob;
    HRESULT hr = impl_->utils->CreateBlobFromPinned(
        dxil.data(), static_cast<uint32_t>(dxil.size()), DXC_CP_UTF8,
        dxilBlob.GetAddressOf());
    if (FAILED(hr) || !dxilBlob) {
        error = "CreateBlobFromPinned failed " + HexHr(hr);
        return false;
    }

    {
        const uint32_t boundRefuse =
            static_cast<uint32_t>(impl_->lastReflectionSize);

        if (impl_->lastReflection && impl_->lastReflectionKey != 0 &&
            impl_->lastReflectionKey ==
                DxcHashBytes(dxil.data(), dxil.size()) && dxil.size() > 0) {
            DxcBuffer rdat{};
            rdat.Ptr = impl_->lastReflection->GetBufferPointer();
            rdat.Size = impl_->lastReflection->GetBufferSize();
            ComPtr<ID3D12ShaderReflection> rdatReflection;
            hr = impl_->utils->CreateReflection(&rdat, __uuidof(ID3D12ShaderReflection),
                                                reinterpret_cast<void**>(
                                                    rdatReflection.GetAddressOf()));
            if (SUCCEEDED(hr) && rdatReflection) {
                static std::atomic<uint32_t> s_reflectRdatOk{0};
                const uint32_t n = s_reflectRdatOk.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0) {
                    MCLA_LOG_INFO("DXC-REFLECT-SOURCE #{} kind=DXC_OUT_REFLECTION "
                                  "bytes={} iid=ID3D12ShaderReflection -- reflected "
                                  "from the compile's own reflection output",
                                  n, boundRefuse);
                }
                if (ReflectFromShader(rdatReflection.Get(), out)) return true;
            } else {
                static std::atomic<uint32_t> s_reflectRdatFail{0};
                const uint32_t n = s_reflectRdatFail.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0) {
                    MCLA_LOG_WARN("DXC-REFLECT-RDAT-FAILED #{} hr={} bytes={} -- "
                                  "falling back to the DXIL container",
                                  n, HexHr(hr), boundRefuse);
                }
            }
        }

        {
            DxcBuffer buffer{};
            buffer.Ptr = dxilBlob->GetBufferPointer();
            buffer.Size = dxilBlob->GetBufferSize();
            ComPtr<ID3D12ShaderReflection> refl;
            hr = impl_->utils->CreateReflection(
                &buffer, __uuidof(ID3D12ShaderReflection),
                reinterpret_cast<void**>(refl.GetAddressOf()));
            if (SUCCEEDED(hr) && refl) {
                static std::atomic<uint32_t> s_reflectContainerOk{0};
                const uint32_t n = s_reflectContainerOk.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0) {
                    MCLA_LOG_INFO("DXC-REFLECT-SOURCE #{} kind=DXIL-container "
                                  "bytes={} iid=ID3D12ShaderReflection",
                                  n, static_cast<uint32_t>(dxil.size()));
                }
                if (ReflectFromShader(refl.Get(), out)) return true;
            } else {
                error = "CreateReflection failed " + HexHr(hr);
                return false;
            }
        }
    }
    return true;
}

bool DxcRuntime::ReflectSignature(
    const std::vector<uint8_t>& dxil,
    std::vector<SignatureParameter>& inputs,
    std::vector<SignatureParameter>& outputs,
    std::string& error) const {
    inputs.clear();
    outputs.clear();
    error.clear();

    if (!impl_ || !impl_->utils || !loaded_) {
        error = "DxcRuntime not loaded";
        return false;
    }

    ComPtr<ID3D12ShaderReflection> reflection;
    const uint64_t key = DxcHashBytes(dxil.data(), dxil.size());
    if (impl_->lastReflection && impl_->lastReflectionKey != 0 &&
        impl_->lastReflectionKey == key && !dxil.empty()) {
        DxcBuffer reflectionBuffer{};
        reflectionBuffer.Ptr = impl_->lastReflection->GetBufferPointer();
        reflectionBuffer.Size = impl_->lastReflection->GetBufferSize();
        const HRESULT reflectionHr = impl_->utils->CreateReflection(
            &reflectionBuffer, __uuidof(ID3D12ShaderReflection),
            reinterpret_cast<void**>(reflection.GetAddressOf()));
        if (FAILED(reflectionHr)) reflection.Reset();
    }

    if (!reflection) {
        ComPtr<IDxcBlobEncoding> dxilBlob;
        HRESULT hr = impl_->utils->CreateBlobFromPinned(
            dxil.data(), static_cast<uint32_t>(dxil.size()), DXC_CP_UTF8,
            dxilBlob.GetAddressOf());
        if (FAILED(hr) || !dxilBlob) {
            error = "CreateBlobFromPinned failed " + HexHr(hr);
            return false;
        }

        DxcBuffer dxilBuffer{};
        dxilBuffer.Ptr = dxilBlob->GetBufferPointer();
        dxilBuffer.Size = dxilBlob->GetBufferSize();
        hr = impl_->utils->CreateReflection(
            &dxilBuffer, __uuidof(ID3D12ShaderReflection),
            reinterpret_cast<void**>(reflection.GetAddressOf()));
        if (FAILED(hr) || !reflection) {
            error = "CreateReflection failed " + HexHr(hr);
            return false;
        }
    }

    D3D12_SHADER_DESC shaderDesc = {};
    HRESULT hr = reflection->GetDesc(&shaderDesc);
    if (FAILED(hr)) {
        error = "ID3D12ShaderReflection::GetDesc failed " + HexHr(hr);
        return false;
    }

    auto readParameters = [&](UINT count, bool isInput,
                              std::vector<SignatureParameter>& destination) {
        destination.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            D3D12_SIGNATURE_PARAMETER_DESC desc = {};
            const HRESULT parameterHr =
                isInput ? reflection->GetInputParameterDesc(i, &desc)
                        : reflection->GetOutputParameterDesc(i, &desc);
            if (FAILED(parameterHr)) {
                error = std::string(isInput ? "GetInputParameterDesc"
                                            : "GetOutputParameterDesc") +
                        " failed " + HexHr(parameterHr);
                return false;
            }
            SignatureParameter parameter;
            parameter.semanticName = desc.SemanticName ? desc.SemanticName : "";
            parameter.semanticIndex = desc.SemanticIndex;
            parameter.systemValueType =
                static_cast<uint32_t>(desc.SystemValueType);
            parameter.componentType = static_cast<uint32_t>(desc.ComponentType);
            parameter.register_ = desc.Register;
            parameter.mask = desc.Mask;
            parameter.readWriteMask = desc.ReadWriteMask;
            parameter.stream = desc.Stream;
            destination.push_back(std::move(parameter));
        }
        return true;
    };

    if (!readParameters(shaderDesc.InputParameters, true, inputs) ||
        !readParameters(shaderDesc.OutputParameters, false, outputs)) {
        inputs.clear();
        outputs.clear();
        return false;
    }
    return true;
}

bool ReflectFromShader(ID3D12ShaderReflection* reflector,
                       std::vector<DxcRuntime::ResourceBinding>& out) {
    using ResourceBinding = DxcRuntime::ResourceBinding;
    if (reflector == nullptr) return false;

    D3D12_SHADER_DESC shaderDesc;
    HRESULT hr = reflector->GetDesc(&shaderDesc);
    if (FAILED(hr)) return false;

    for (UINT i = 0; i < shaderDesc.BoundResources; ++i) {
        D3D12_SHADER_INPUT_BIND_DESC bindDesc;
        hr = reflector->GetResourceBindingDesc(i, &bindDesc);
        if (FAILED(hr)) continue;

        ResourceBinding rb;
        rb.type = static_cast<uint32_t>(bindDesc.Type);
        rb.register_ = bindDesc.BindPoint;
        rb.space_ = bindDesc.Space;

        if (bindDesc.Type == D3D_SIT_CBUFFER) {

            D3D12_SHADER_BUFFER_DESC cbDesc = {};
            ID3D12ShaderReflectionConstantBuffer* cbuf =
                reflector->GetConstantBufferByIndex(bindDesc.BindPoint);

            if (cbuf != nullptr && SUCCEEDED(cbuf->GetDesc(&cbDesc)) &&
                cbDesc.Size != 0) {
                rb.byteSize = cbDesc.Size;
                rb.firstVariableRegister = 0;
                if (ID3D12ShaderReflectionVariable* rv = cbuf->GetVariableByIndex(0)) {
                    D3D12_SHADER_VARIABLE_DESC varDesc = {};
                    if (SUCCEEDED(rv->GetDesc(&varDesc)) &&
                        varDesc.StartOffset != 0xFFFFFFFF)
                        rb.firstVariableRegister = varDesc.StartOffset;
                }
            } else {
                static std::atomic<uint32_t> s_cbvNoBuf{0};
                const uint32_t n = s_cbvNoBuf.fetch_add(1) + 1;
                if (n <= 4 || (n % 200) == 0)
                    MCLA_LOG_WARN("DXC-CBV-NOSIZE #{} bind b{} s{} -- byteSize left 0",
                                  n, bindDesc.BindPoint, bindDesc.Space);
            }
        }
        out.push_back(rb);
    }

    return true;
}

}
