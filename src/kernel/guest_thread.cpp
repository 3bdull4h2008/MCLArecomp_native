#include "diag_threads.h"
#include <stdafx.h>
#include "guest_thread.h"
#include <kernel/memory.h>
#include <kernel/heap.h>
#include <kernel/function.h>
#include "ppc_context.h"
#include <boot_host.h>
#include "logging.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

constexpr size_t PCR_SIZE = 0xAB0;
constexpr size_t TLS_SIZE = 0x100;
constexpr size_t TEB_SIZE = 0x2E0;
constexpr size_t STACK_SIZE = 0x40000;
constexpr size_t TOTAL_SIZE = PCR_SIZE + TLS_SIZE + TEB_SIZE + STACK_SIZE;

constexpr size_t TEB_OFFSET = PCR_SIZE + TLS_SIZE;

static std::atomic<uint32_t> g_nextGuestThreadId{1};

static uint32_t AllocGuestThreadId() noexcept
{
    uint32_t id = g_nextGuestThreadId.fetch_add(1, std::memory_order_relaxed);
    if (id == 0)
    {

        id = g_nextGuestThreadId.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}

static thread_local uint32_t t_currentGuestThreadId = 0;

static void SetCurrentGuestThreadId(uint32_t id) noexcept
{
    t_currentGuestThreadId = id;
}

struct GuestThreadRecord
{
    uint32_t threadId = 0;
    uint32_t exitStatus = 0;
    std::atomic<bool> finished{false};
    uint8_t* pcr = nullptr;
};
static thread_local GuestThreadRecord* t_currentRecord = nullptr;
static thread_local GuestThreadHandle* t_currentThreadHandle = nullptr;

static std::mutex& ThreadTableMutex()
{
    static std::mutex s_mutex;
    return s_mutex;
}

static std::unordered_map<const GuestThreadHandle*, std::shared_ptr<GuestThreadRecord>>& ThreadTable()
{
    static std::unordered_map<const GuestThreadHandle*, std::shared_ptr<GuestThreadRecord>> s_table;
    return s_table;
}

static std::shared_ptr<GuestThreadRecord> FindThreadRecord(const GuestThreadHandle* handle)
{
    std::lock_guard<std::mutex> lock{ ThreadTableMutex() };
    const auto it = ThreadTable().find(handle);
    return it != ThreadTable().end() ? it->second : nullptr;
}

static bool WriteThreadBlockU8(uint8_t* block, size_t offset, uint8_t value);

bool GuestThreadSetCpu(const GuestThreadHandle* h, uint8_t cpu, uint8_t* prevCpu)
{
    if (!h) return false;
    std::lock_guard<std::mutex> lock{ ThreadTableMutex() };
    const auto it = ThreadTable().find(h);
    if (it == ThreadTable().end() || !it->second->pcr) return false;
    *prevCpu = it->second->pcr[0x10C];
    return WriteThreadBlockU8(it->second->pcr, 0x10C, cpu);
}

static bool WriteThreadBlockU32(uint8_t* block, size_t offset, uint32_t value)
{
    return mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(
        mcla::kernel::g_memory.MapVirtual(block + offset), value);
}

static bool WriteThreadBlockU8(uint8_t* block, size_t offset, uint8_t value)
{
    return mcla::kernel::GuestMemoryHeap::Instance().WriteU8(
        mcla::kernel::g_memory.MapVirtual(block + offset), value);
}

GuestThreadContext::GuestThreadContext(uint32_t cpuNumber)
{
    assert(thread == nullptr);

    thread = (uint8_t*)g_userHeap.Alloc(TOTAL_SIZE);
    if (thread == nullptr)
    {

        static std::atomic<uint32_t> s_ctxNull{0};
        const uint32_t n = s_ctxNull.fetch_add(1) + 1;
        if (n <= 16 || (n % 100) == 0)
            MCLA_LOG_ERROR("F370-THREAD-CTX-NULL #{} size=0x{:X} cpu={} - thread NOT started", n,
                           static_cast<unsigned>(TOTAL_SIZE), cpuNumber);
        return;
    }
    memset(thread, 0, TOTAL_SIZE);

    const uint32_t tlsVa = mcla::kernel::g_memory.MapVirtual(thread + PCR_SIZE);
    const uint32_t tebVa = mcla::kernel::g_memory.MapVirtual(thread + PCR_SIZE + TLS_SIZE);
    const uint32_t blockVa = mcla::kernel::g_memory.MapVirtual(thread);
    if (tlsVa == 0 || tebVa == 0 || blockVa == 0)
    {
        static std::atomic<uint32_t> s_badBlockVa{0};
        const uint32_t n = s_badBlockVa.fetch_add(1) + 1;
        if (n <= 8 || (n % 100) == 0)
            MCLA_LOG_ERROR("F612-THREAD-BLOCK-VA #{} block={} tls={:08X} teb={:08X} "
                           "- TLS/TEB links NOT written; the guest faults on its "
                           "first TLS access",
                           n, static_cast<const void*>(thread), tlsVa, tebVa);
    }
    else
    {
        (void)WriteThreadBlockU32(thread, 0x000, tlsVa);
        (void)WriteThreadBlockU32(thread, 0x100, tebVa);
        (void)WriteThreadBlockU8(thread, 0x10C, cpuNumber);
        if (t_currentRecord)
        {
            std::lock_guard<std::mutex> lock{ ThreadTableMutex() };
            t_currentRecord->pcr = thread;
        }

        (void)WriteThreadBlockU32(thread, TEB_OFFSET + 0x14C,
                                  GuestThread::GetCurrentThreadId());
    }

    (void)WriteThreadBlockU32(thread, PCR_SIZE + 0x10, 0xFFFFFFFF);

    ppcContext.r1.u64 = mcla::kernel::g_memory.MapVirtual(thread + PCR_SIZE + TLS_SIZE + TEB_SIZE + STACK_SIZE);
    ppcContext.r13.u64 = mcla::kernel::g_memory.MapVirtual(thread);
    ppcContext.fpscr.loadFromHost();

    assert(GetPPCContext() == nullptr);
    SetPPCContext(ppcContext);
}

GuestThreadContext::~GuestThreadContext()
{
    if (t_currentRecord)
    {
        std::lock_guard<std::mutex> lock{ ThreadTableMutex() };
        if (t_currentRecord->pcr == thread) t_currentRecord->pcr = nullptr;
    }
    g_userHeap.Free(thread);
}

#ifdef USE_PTHREAD
static size_t GetStackSize()
{

    static size_t stackSize = 0;
    if (stackSize == 0)
    {

        constexpr auto defaultSize = 8 * 1024 * 1024;
        struct rlimit lim;
        const auto ret = getrlimit(RLIMIT_STACK, &lim);
        if (ret == 0 && lim.rlim_cur < defaultSize)
        {

            stackSize = lim.rlim_cur;
        }
        else
        {
            stackSize = defaultSize;
        }
    }
    return stackSize;
}

static void* GuestThreadFunc(void* arg)
{
    GuestThreadHandle* hThread = (GuestThreadHandle*)arg;
#else
static void GuestThreadFunc(GuestThreadHandle* hThread)
{
#endif
    mcla::boot::B1ArmGuestThread();

    auto record = FindThreadRecord(hThread);
    t_currentRecord = record.get();
    t_currentThreadHandle = hThread;
    SetCurrentGuestThreadId(record ? record->threadId : AllocGuestThreadId());

    { char nm[32]; snprintf(nm, sizeof nm, "guest-%08X", hThread->params.function); mcla::diag::NameThisThread(nm); }
    hThread->suspended.wait(true);
    {
        static std::atomic<uint32_t> s_run{0};
        if (s_run.fetch_add(1) < 16)
            MCLA_LOG_WARN("RESUME-TRACE thread-run start={:08X} ctx={:08X}",
                          hThread->params.function, hThread->params.value);
    }

    const uint32_t status = GuestThread::Start(hThread->params);

    if (record)
    {
        record->exitStatus = status;
        record->finished.store(true, std::memory_order_release);
        NotifyWaitMultipleGeneration();
        MCLA_LOG_INFO("THREAD-EXIT id={} fn={:08X} r3={:08X} cpu-flag={:08X}",
                      record->threadId, hThread->params.function, status,
                      hThread->params.flags);
    }
    else
    {
        static std::atomic<uint32_t> s_noRecord{0};
        const uint32_t n = s_noRecord.fetch_add(1) + 1;
        if (n <= 8 || (n % 100) == 0)
            MCLA_LOG_WARN("F612-THREAD-NO-RECORD #{} fn={:08X} r3={:08X} - "
                          "exited with no registered record (Wait cannot time "
                          "out on it)",
                          n, hThread->params.function, status);
    }
    t_currentThreadHandle = nullptr;
    t_currentRecord = nullptr;
#ifdef USE_PTHREAD
    return nullptr;
#endif
}

GuestThreadHandle::GuestThreadHandle(const GuestThreadParams& params)
    : params(params), suspended((params.flags & 0x1) != 0)
#ifdef USE_PTHREAD
    , threadCreated(false)
#endif
{

    auto record = std::make_shared<GuestThreadRecord>();
    record->threadId = AllocGuestThreadId();
    {
        std::lock_guard<std::mutex> lock{ ThreadTableMutex() };
        ThreadTable()[this] = record;
    }

#ifdef USE_PTHREAD
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, GetStackSize());
    const auto ret = pthread_create(&thread, &attr, GuestThreadFunc, this);
    pthread_attr_destroy(&attr);
    if (ret != 0) {
        fprintf(stderr, "pthread_create failed with error code 0x%X.\n", ret);
        record->finished.store(true, std::memory_order_release);
        return;
    }
    threadCreated = true;
#else
    thread = std::thread(GuestThreadFunc, this);
#endif
}

GuestThreadHandle::~GuestThreadHandle()
{

#ifdef USE_PTHREAD
    if (threadCreated)
        pthread_join(thread, nullptr);
#else
    if (thread.joinable())
        thread.join();
#endif
    {
        std::lock_guard<std::mutex> lock{ ThreadTableMutex() };
        ThreadTable().erase(this);
    }
}

uint32_t GuestThreadHandle::GetThreadId() const
{
    auto record = FindThreadRecord(this);
    if (!record)
    {

        record = std::make_shared<GuestThreadRecord>();
        record->threadId = AllocGuestThreadId();
        std::lock_guard<std::mutex> lock{ ThreadTableMutex() };
        ThreadTable()[this] = record;
        MCLA_LOG_WARN("F612-THREAD-ID-REALLOC {} - record missing, id={}",
                      static_cast<const void*>(this), record->threadId);
    }

    return record->threadId;
}

uint32_t GuestThreadHandle::Wait(uint32_t timeout)
{

    auto record = FindThreadRecord(this);

    if (timeout != INFINITE)
    {
        if (!record)
        {

            static std::atomic<uint32_t> s_noRecWait{0};
            const uint32_t n = s_noRecWait.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8 || (n % 100) == 0)
                MCLA_LOG_WARN("F612-WAIT-NO-RECORD #{} to={}ms - STATUS_TIMEOUT "
                              "without waiting",
                              n, timeout);
            return STATUS_TIMEOUT;
        }

        bool done;
#ifdef _WIN32

        const auto hThread = thread.native_handle();
        if (hThread != nullptr)
        {
            const DWORD r = WaitForSingleObject(hThread, timeout);
            if (r == WAIT_TIMEOUT && !record->finished.load(std::memory_order_acquire))
            {
                done = false;
            }
            else if (r == WAIT_OBJECT_0 || r == WAIT_TIMEOUT)
            {
                done = true;
            }
            else
            {
                MCLA_LOG_WARN("F612-WAIT-FAILED tid={} to={}ms err={} - "
                              "STATUS_UNSUCCESSFUL",
                              record->threadId, timeout, GetLastError());
                return STATUS_UNSUCCESSFUL;
            }
        }
        else
        {
            done = record->finished.load(std::memory_order_acquire);
        }
#else

        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(timeout);
        for (;;)
        {
            done = record->finished.load(std::memory_order_acquire);
            if (done || std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
#endif

        if (!done)
        {
            static std::atomic<uint32_t> s_timeouts{0};
            const uint32_t n = s_timeouts.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 16 || (n % 500) == 0)
                MCLA_LOG_WARN("WAIT-TIMEOUT[TID] #{} tid={} to={}ms -> "
                              "STATUS_TIMEOUT (still running; NOT joined)",
                              n, record->threadId, timeout);
            return STATUS_TIMEOUT;
        }
    }

#ifdef USE_PTHREAD
    if (threadCreated)
        pthread_join(thread, nullptr);
#else
    if (thread.joinable())
        thread.join();
#endif

    if (record)
    {
        static std::atomic<uint32_t> s_waits{0};
        const uint32_t n = s_waits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || (n % 500) == 0)
            MCLA_LOG_INFO("WAIT-OK[TID] #{} tid={} r3={:08X}", n, record->threadId,
                          record->exitStatus);
    }

    return STATUS_WAIT_0;
}

uint32_t GuestThread::Start(const GuestThreadParams& params)
{
    const auto procMask = (uint8_t)(params.flags >> 24);

    static std::atomic<uint32_t> s_nextCpu{0};
    const auto cpuNumber = procMask == 0 ? (s_nextCpu.fetch_add(1) + 1) % 6 : 7 - std::countl_zero(procMask);

    GuestThreadContext ctx(cpuNumber);
    ctx.ppcContext.r3.u64 = params.value;

    if (ctx.thread == nullptr)
        return 0;

    auto func = mcla::kernel::g_memory.FindFunction(params.function);
    if (!func)
    {

        static std::atomic<uint32_t> s_noEntry{0};
        const uint32_t n = s_noEntry.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 100) == 0)
            MCLA_LOG_WARN("F612-THREAD-NOFUNC #{} entry={:08X} ctx={:08X} - thread "
                          "did not run",
                          n, params.function, params.value);
        return 0;
    }
    func(ctx.ppcContext, mcla::kernel::g_memory.base);

    return ctx.ppcContext.r3.u32;
}

GuestThreadHandle* GuestThread::Start(const GuestThreadParams& params, uint32_t* threadId)
{
    auto hThread = CreateKernelObject<GuestThreadHandle>(params);
    if (!hThread)
        return nullptr;

    if (threadId != nullptr)
    {

        *threadId = hThread->GetThreadId();
    }

    return hThread;
}

uint32_t GuestThread::GetCurrentThreadId()
{
    if (t_currentGuestThreadId == 0)
    {
        t_currentGuestThreadId = AllocGuestThreadId();
    }

    return t_currentGuestThreadId;
}

void GuestThread::SetLastError(uint32_t error)
{

    auto* ctx = GetPPCContext();
    if (ctx == nullptr)
        return;

    auto& heap = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t teb = ctx->r13.u32 + TEB_OFFSET;
    if (teb < ctx->r13.u32)
        return;

    uint32_t optedOut = 0;
    if (!heap.ReadU32BE(teb - (TEB_OFFSET - 0x150), &optedOut))
        return;
    if (optedOut)
    {

        return;
    }

    (void)heap.WriteU32BE(teb + 0x160, error);
}

#ifdef _WIN32
void GuestThread::SetThreadName(uint32_t threadId, const char* name)
{
#pragma pack(push,8)
    const DWORD MS_VC_EXCEPTION = 0x406D1388;

    typedef struct tagTHREADNAME_INFO
    {
        DWORD dwType;
        LPCSTR szName;
        DWORD dwThreadID;
        DWORD dwFlags;
    } THREADNAME_INFO;
#pragma pack(pop)

    THREADNAME_INFO info;
    info.dwType = 0x1000;
    info.szName = name;
    info.dwThreadID = threadId;
    info.dwFlags = 0;

    __try
    {
        RaiseException(MS_VC_EXCEPTION, 0, sizeof(info) / sizeof(ULONG_PTR), (ULONG_PTR*)&info);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}
#endif

void SetThreadNameImpl(uint32_t a1, uint32_t threadId, uint32_t* name)
{
#ifdef _WIN32
    GuestThread::SetThreadName(threadId, (const char*)mcla::kernel::g_memory.Translate(ByteSwap(*name)));
#endif
}

int GetThreadPriorityImpl(GuestThreadHandle* hThread)
{
#ifdef _WIN32
    return GetThreadPriority(hThread == GetKernelObject(CURRENT_THREAD_HANDLE) ? GetCurrentThread() : hThread->thread.native_handle());
#else
    return 0;
#endif
}

uint32_t SetThreadIdealProcessorImpl(GuestThreadHandle* hThread, uint32_t dwIdealProcessor)
{
    return 0;
}

GuestThreadHandle* GetCurrentGuestThreadHandle()
{
    return t_currentThreadHandle;
}

bool IsGuestThreadFinished(const GuestThreadHandle* handle)
{
    if (!handle)
        return false;
    auto record = FindThreadRecord(handle);
    return record && record->finished.load(std::memory_order_acquire);
}

GUEST_FUNCTION_HOOK(sub_82DFA2E8, SetThreadNameImpl);
GUEST_FUNCTION_HOOK(sub_82BD57A8, GetThreadPriorityImpl);
GUEST_FUNCTION_HOOK(sub_82BD5910, SetThreadIdealProcessorImpl);

GUEST_FUNCTION_STUB(sub_82BD58F8);

void KernelWaitOnAddress(volatile void* address, void* undesired, size_t size, uint32_t ms)
{
    WaitOnAddress(address, undesired, size, ms);
}
