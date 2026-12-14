#include "app.h"
#include "logging.h"
#include "common/cvar.h"
#include "d3d12_backend.h"

#include <cstdlib>
#include <cstring>
#include <thread>
#include <chrono>
#ifdef _WIN32
#include <windows.h>
#endif
#ifdef MCLA_GUEST_DIRECT_CALLS
#include <cstdio>
struct MclaDirectCallPair { const void* weak; const void* impl; unsigned va; };
extern "C" const MclaDirectCallPair g_mclaDirectCallPairs[];
extern "C" const unsigned g_mclaDirectCallPairCount;
#endif

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--precache-pipelines") != 0) continue;
        mcla::log::Initialize();
        const bool ready = argc == 2 && mcla::native::D3D12Backend::PrecachePipelines();
        if (argc != 2) MCLA_LOG_ERROR("--precache-pipelines must be the only argument");
        MCLA_LOG_INFO("PSO-PRECACHE result={} MCLA-PSO-PRECACHE-CLI-v1", ready ? "ready" : "incomplete");
        mcla::log::Shutdown();
        return ready ? 0 : 4;
    }
#ifdef MCLA_GUEST_DIRECT_CALLS
    for (unsigned i = 0; i < g_mclaDirectCallPairCount; ++i) {
        if (g_mclaDirectCallPairs[i].weak != g_mclaDirectCallPairs[i].impl) {
            std::fprintf(stderr, "DIRECT-CALL-STALE sub_%08X is overridden by host code but guest code calls its body directly; re-run CMake configure\n", g_mclaDirectCallPairs[i].va);
            return 3;
        }
    }
#endif

    const char* dumpPath = std::getenv("MCLA_DUMP_CVARS");
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--dump-cvars") == 0) dumpPath = argv[i + 1];
    if (dumpPath && *dumpPath)
        return mcla::cvar::CVarSystem::Instance().WriteJsonDump(dumpPath) ? 0 : 2;
#ifdef _WIN32
    if (HWND c = GetConsoleWindow()) {
        const char* d = std::getenv("MCLA_DEBUG_CONSOLE");
        if (!d || d[0] != '1') ShowWindow(c, SW_HIDE);
    }
#endif
#ifdef MCLA_REQUIRE_AVX2

    if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)) {
        MessageBoxA(nullptr, "This build requires a CPU with AVX2 (x86-64-v3). Rebuild with -DMCLA_GUEST_OPT=B.", "MCLA", MB_OK | MB_ICONERROR);
        return 1;
    }
#endif

    mcla::App app("MCLA Native");

    if (!app.Initialize()) {

        MCLA_LOG_ERROR("Initialize failed — keeping process alive if window exists");
        while (true) {
            std::this_thread::sleep_for(std::chrono::hours(24));
        }
    }

    app.Run();
    app.Shutdown();
    std::exit(0);
}
