#include <stdafx.h>
#include "xdm.h"
#include <chrono>
#include <condition_variable>
#include <mutex>

Mutex g_kernelLock;

namespace
{
std::mutex g_waitMultMu;
std::condition_variable g_waitMultCv;
std::atomic<uint32_t> g_waitMultGen{0};

std::mutex g_handleRefMu;
std::unordered_map<uint32_t, uint32_t> g_kernelHandleExtraRefs;
}

void NotifyWaitMultipleGeneration()
{
    {
        std::lock_guard<std::mutex> lock(g_waitMultMu);
        g_waitMultGen.fetch_add(1, std::memory_order_release);
    }
    g_waitMultCv.notify_all();
}

uint32_t WaitMultipleGenerationLoad()
{
    return g_waitMultGen.load(std::memory_order_acquire);
}

bool WaitMultipleGenerationWait(uint32_t observedGen, uint32_t timeoutMs)
{
    if (g_waitMultGen.load(std::memory_order_acquire) != observedGen)
        return true;
    if (timeoutMs == 0)
        return false;

    std::unique_lock<std::mutex> lock(g_waitMultMu);
    if (g_waitMultGen.load(std::memory_order_acquire) != observedGen)
        return true;

    if (timeoutMs == INFINITE)
    {
        g_waitMultCv.wait(lock, [&]() {
            return g_waitMultGen.load(std::memory_order_acquire) != observedGen;
        });
        return true;
    }

    return g_waitMultCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() {
        return g_waitMultGen.load(std::memory_order_acquire) != observedGen;
    });
}

void AddKernelHandleRef(uint32_t handle)
{
    if (handle == 0 || handle == GUEST_INVALID_HANDLE_VALUE)
        return;
    std::lock_guard<std::mutex> lock(g_handleRefMu);
    ++g_kernelHandleExtraRefs[handle];
}

bool ReleaseKernelHandleRef(uint32_t handle)
{
    if (handle == 0 || handle == GUEST_INVALID_HANDLE_VALUE)
        return false;
    std::lock_guard<std::mutex> lock(g_handleRefMu);
    auto it = g_kernelHandleExtraRefs.find(handle);
    if (it == g_kernelHandleExtraRefs.end() || it->second == 0)
        return false;
    if (--(it->second) == 0)
        g_kernelHandleExtraRefs.erase(it);
    return true;
}

void DestroyKernelObject(KernelObject* obj)
{
    if (!obj) return;
    const uint32_t handle = mcla::kernel::g_memory.MapVirtual(&obj->header);
    {
        std::lock_guard<std::mutex> refLock(g_handleRefMu);
        g_kernelHandleExtraRefs.erase(handle);
    }
    std::lock_guard lock(g_kernelLock);

    if (obj->identityHdrAddr != 0)
        WrapperIdentityMap().erase(obj->identityHdrAddr);

    obj->~KernelObject();
    g_userHeap.Free(obj);
}

uint32_t GetKernelHandle(KernelObject* obj)
{
    assert(obj != GetInvalidKernelObject());
    return mcla::kernel::g_memory.MapVirtual(&obj->header);
}

void DestroyKernelObject(uint32_t handle)
{
    auto* obj = GetKernelObject(handle);
    if (!obj) return;
    DestroyKernelObject(obj);
}

bool IsKernelObject(uint32_t handle)
{
    if (handle == GUEST_INVALID_HANDLE_VALUE)
        return false;

    void* translated = mcla::kernel::GuestMemoryHeap::Instance().Translate(handle);
    return translated != nullptr;
}

bool IsKernelObject(void* obj)
{
    return IsKernelObject(mcla::kernel::g_memory.MapVirtual(obj));
}

bool IsInvalidKernelObject(void* obj)
{
    return obj == GetInvalidKernelObject();
}
