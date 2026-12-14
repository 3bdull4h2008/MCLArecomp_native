#include <cstdlib>
#include <cstdio>
#include <signal.h>
#include <windows.h>
#include <timeapi.h>

extern "C" uintptr_t g_mclaMemWindowBase;
extern "C" unsigned long g_mclaMemWindowBranch;
extern "C" unsigned long g_mclaMemWindowState;
extern "C" unsigned long g_mclaMemWindowProtect;

static LONG WINAPI EarlyVeh(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0u;
    if (code == 0x406D1388u || code == 0xE06D7363u || code == 0x40010006u || code == 0x4001000Au ||
        code == 0x4001000Bu) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    FILE* f = nullptr;
    fopen_s(&f, "crash_log_early.txt", "w");
    if (f) {
        fprintf(f, "VEH exception: code=0x%08lX addr=0x%p\n",
                static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode),
                ep->ExceptionRecord->ExceptionAddress);
        for (ULONG i = 0; i < ep->ExceptionRecord->NumberParameters && i < 15; i++) {
            fprintf(f, "  param[%lu] = 0x%llX\n", i, ep->ExceptionRecord->ExceptionInformation[i]);
        }
        {
            fprintf(f, "  mem_window base=0x%llX branch=%lu state=0x%lX protect=0x%lX\n",
                    (unsigned long long)g_mclaMemWindowBase, g_mclaMemWindowBranch,
                    g_mclaMemWindowState, g_mclaMemWindowProtect);
        }
        if (ep->ContextRecord) {

            const uintptr_t modBase = (uintptr_t)GetModuleHandle(nullptr);
            const uintptr_t rip = (uintptr_t)ep->ContextRecord->Rip;
            fprintf(f, "RIP=0x%llX RSP=0x%llX\n",
                    (unsigned long long)rip, (unsigned long long)ep->ContextRecord->Rsp);
            fprintf(f, "  module_base=0x%llX rva=0x%llX tid=%lu\n",
                    (unsigned long long)modBase,
                    (unsigned long long)(rip - modBase), GetCurrentThreadId());

            void* frames[24];
            const USHORT nf = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
            for (USHORT i = 0; i < nf; ++i) {
                fprintf(f, "  bt[%u] rva=0x%llX\n", (unsigned)i,
                        (unsigned long long)((uintptr_t)frames[i] - modBase));
            }
        }
        fflush(f);
        fclose(f);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void EarlyInvalidParam(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
}

static void EarlyAbortSignal(int) {
}

#pragma init_seg(lib)
struct EarlyCrashInit {
    EarlyCrashInit() {
        _set_abort_behavior(0, _CALL_REPORTFAULT);
        _set_invalid_parameter_handler(EarlyInvalidParam);
        signal(SIGABRT, EarlyAbortSignal);
        AddVectoredExceptionHandler(1, EarlyVeh);

        timeBeginPeriod(1);
    }
} g_earlyCrashInit;
