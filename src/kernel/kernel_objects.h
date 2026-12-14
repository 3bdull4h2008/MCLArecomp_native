#pragma once

#include "xdm.h"
#include "xbox.h"
#include "fs/vfs_rpf.h"
#include <spdlog/spdlog.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

inline void SemaphoreProbeLog(const void* self, const char* site, uint32_t count)
{
    static std::atomic<uint32_t> s_semaProbeLogs{0};
    const uint32_t n = s_semaProbeLogs.fetch_add(1) + 1;
    if (n <= 60 || (n % 2000) == 0)
        spdlog::info("SEMA-{} this={} count={}", site, self, count);
}

void KernelWaitOnAddress(volatile void* address, void* undesired, size_t size, uint32_t ms);

struct Event final : KernelObject, HostObject<XKEVENT>
{
    bool manualReset;
    std::atomic<bool> signaled;

    Event(xpointer<XKEVENT> header)
    {
        uint8_t type = header->Type;
        manualReset = (type == 0);

        uint32_t signalState = header->SignalState.get();
        signaled = !!signalState;
    }

    Event(bool manualReset, bool initialState)
        : manualReset(manualReset), signaled(initialState)
    {
    }

    uint32_t Wait(uint32_t timeout) override
    {
        if (timeout == 0)
        {
            if (manualReset)
            {
                if (!signaled)
                    return STATUS_TIMEOUT;
            }
            else
            {
                bool expected = true;
                if (!signaled.compare_exchange_strong(expected, false))
                    return STATUS_TIMEOUT;
            }
        }
        else if (timeout == INFINITE)
        {
            if (manualReset)
            {
                signaled.wait(false);
            }
            else
            {
                while (true)
                {
                    bool expected = true;
                    if (signaled.compare_exchange_weak(expected, false))
                        break;

                    signaled.wait(expected);
                }
            }
        }
        else
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
            for (;;)
            {
                bool expected = true;
                if (manualReset ? signaled.load(std::memory_order_acquire)
                                : signaled.compare_exchange_strong(expected, false))
                    break;
                const auto left = deadline - std::chrono::steady_clock::now();
                if (left <= std::chrono::steady_clock::duration::zero())
                    return STATUS_TIMEOUT;
                bool undesired = false;
                KernelWaitOnAddress(&signaled, &undesired, sizeof(bool),
                    static_cast<uint32_t>(std::chrono::ceil<std::chrono::milliseconds>(left).count()));
            }
        }

        return STATUS_SUCCESS;
    }

    bool Set()
    {
        signaled = true;

        if (manualReset)
            signaled.notify_all();
        else
            signaled.notify_one();

        return TRUE;
    }

    bool Reset()
    {
        signaled = false;
        return TRUE;
    }
};

inline thread_local bool g_semWaitBlocked = false;

struct Semaphore final : KernelObject, HostObject<XKSEMAPHORE>
{
    std::atomic<uint32_t> count;
    uint32_t maximumCount;

    std::atomic<uint32_t> blockedWaiters{0};

    uint32_t LiveCount() const { return count.load(std::memory_order_relaxed); }
    uint32_t BlockedWaiters() const
    {
        return blockedWaiters.load(std::memory_order_relaxed);
    }

    Semaphore(xpointer<XKSEMAPHORE> semaphore)
    {
        count = semaphore->Header.SignalState.get();
        maximumCount = semaphore->Limit.get();
    }

    Semaphore(uint32_t count, uint32_t maximumCount)
        : count(count), maximumCount(maximumCount)
    {
    }

    uint32_t Wait(uint32_t timeout) override
    {

        SemaphoreProbeLog(this, "wait", count.load());

        g_semWaitBlocked = false;
        if (timeout == 0)
        {
            uint32_t currentCount = count.load();
            if (currentCount != 0)
            {
                if (count.compare_exchange_weak(currentCount, currentCount - 1))
                    return STATUS_SUCCESS;
            }

            return STATUS_TIMEOUT;
        }
        else if (timeout == INFINITE)
        {
            uint32_t currentCount;
            while (true)
            {
                currentCount = count.load();
                if (currentCount != 0)
                {
                    if (count.compare_exchange_weak(currentCount, currentCount - 1))
                        return STATUS_SUCCESS;
                }
                else
                {

                    blockedWaiters.fetch_add(1, std::memory_order_acq_rel);
                    g_semWaitBlocked = true;
                    count.wait(0);
                    blockedWaiters.fetch_sub(1, std::memory_order_acq_rel);
                }
            }

            return STATUS_SUCCESS;
        }
        else
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
            while (true)
            {
                uint32_t currentCount = count.load();
                if (currentCount != 0)
                {
                    if (count.compare_exchange_weak(currentCount, currentCount - 1))
                        return STATUS_SUCCESS;
                    continue;
                }
                const auto left = deadline - std::chrono::steady_clock::now();
                if (left <= std::chrono::steady_clock::duration::zero())
                    return STATUS_TIMEOUT;
                uint32_t undesired = 0;
                KernelWaitOnAddress(&count, &undesired, sizeof(uint32_t),
                    static_cast<uint32_t>(std::chrono::ceil<std::chrono::milliseconds>(left).count()));
            }
        }
    }

    void Release(uint32_t releaseCount, uint32_t* previousCount)
    {
        SemaphoreProbeLog(this, "release", count.load());

        if (previousCount != nullptr)
            *previousCount = count;

        assert(count + releaseCount <= maximumCount);

        count += releaseCount;
        count.notify_all();
    }
};

struct FileObject final : KernelObject
{
    mcla::vfs::RpfVirtualFileSystem::OpenFileHandle fileHandle;

    FileObject(mcla::vfs::RpfVirtualFileSystem::OpenFileHandle&& handle)
        : fileHandle(std::move(handle))
    {
    }

    uint32_t Wait(uint32_t timeout) override
    {
        (void)timeout;
        return STATUS_SUCCESS;
    }
};

struct SectionObject final : KernelObject
{
    uint32_t fileHandle;
    uint64_t maximumSize;

    SectionObject(uint32_t fh, uint64_t maxSize)
        : fileHandle(fh), maximumSize(maxSize)
    {
    }

    uint32_t Wait(uint32_t timeout) override
    {
        (void)timeout;
        return STATUS_SUCCESS;
    }
};

inline void CloseKernelObject(XDISPATCHER_HEADER& header)
{
    if (header.WaitListHead.Flink != OBJECT_SIGNATURE)
    {
        return;
    }

    DestroyKernelObject(mcla::kernel::g_memory.MapVirtual(&header));
}

inline uint32_t GuestTimeoutToMilliseconds(be<int64_t>* timeout)
{
    return timeout ? (*timeout * -1) / 10000 : INFINITE;
}
