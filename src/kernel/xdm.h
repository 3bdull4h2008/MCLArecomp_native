#pragma once

#include <atomic>
#include <spdlog/spdlog.h>
#include <unordered_map>
#include "heap.h"
#include "memory.h"
#include "xbox.h"

extern std::atomic<uint32_t> g_mainGuestThreadId;

extern std::atomic<uint32_t> g_mainParkHandle;
extern std::atomic<uint32_t> g_mainParkLr;
extern std::atomic<uint64_t> g_mainParkNs;

#define OBJECT_SIGNATURE           (uint32_t)'XBOX'
#define GUEST_INVALID_HANDLE_VALUE 0xFFFFFFFF

struct KernelObject
{

    XDISPATCHER_HEADER header{};

    KernelObject()
    {
        header.WaitListHead.Flink = OBJECT_SIGNATURE;
        header.WaitListHead.Blink = 0;
    }

    virtual ~KernelObject()
    {
        header.WaitListHead.Flink = 0;
    }

    uint32_t identityHdrAddr = 0;

    virtual uint32_t Wait(uint32_t timeout)
    {
        assert(false && "Wait not implemented for this kernel object.");
        return STATUS_TIMEOUT;
    }

    bool IsValid() const { return header.WaitListHead.Flink == OBJECT_SIGNATURE; }
};

inline uint32_t& KernelObjectHeaderOffset()
{
    static uint32_t s_offset = sizeof(void *);
    return s_offset;
}

template<typename T, typename... Args>
inline T* CreateKernelObject(Args&&... args)
{
    static_assert(std::is_base_of_v<KernelObject, T>);
    T* obj = g_userHeap.AllocPhysical<T>(std::forward<Args>(args)...);

    KernelObjectHeaderOffset() = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(&obj->header) -
        reinterpret_cast<uintptr_t>(obj));
    return obj;
}

inline KernelObject* LookupKernelObjectByDispatcher(XDISPATCHER_HEADER& header);

template<typename T = KernelObject>
inline T* GetKernelObject(uint32_t handle)
{
    assert(handle != GUEST_INVALID_HANDLE_VALUE);

    void* raw = mcla::kernel::GuestMemoryHeap::Instance().Translate(handle);
    if (!raw) return nullptr;
    auto* hdr = reinterpret_cast<XDISPATCHER_HEADER*>(raw);
    auto* wrapper = TryQueryKernelObject<T>(*hdr);
    if (wrapper) return wrapper;
    if (LookupKernelObjectByDispatcher(*hdr)) return nullptr;
    if (g_userHeap.IsPhysicalArenaPtr(raw))
        return reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(raw) -
                                   KernelObjectHeaderOffset());
    return reinterpret_cast<T*>(raw);
}

uint32_t GetKernelHandle(KernelObject* obj);

void DestroyKernelObject(KernelObject* obj);
void DestroyKernelObject(uint32_t handle);

bool IsKernelObject(uint32_t handle);
bool IsKernelObject(void* obj);

bool IsInvalidKernelObject(void* obj);

template<typename T = void>
inline T* GetInvalidKernelObject()
{
    return reinterpret_cast<T*>(mcla::kernel::GuestMemoryHeap::Instance().Translate(GUEST_INVALID_HANDLE_VALUE));
}

extern Mutex g_kernelLock;

struct WrapperRecord
{
    KernelObject* obj;
    uint8_t type;
};
inline std::unordered_map<uint32_t, WrapperRecord>& WrapperIdentityMap()
{
    static std::unordered_map<uint32_t, WrapperRecord> s_map;
    return s_map;
}

template<typename T, typename... Args>
inline uint32_t CreateRegisteredKernelObject(uint8_t type, Args&&... args)
{
    static_assert(std::is_base_of_v<KernelObject, T>);
    T* obj = CreateKernelObject<T>(std::forward<Args>(args)...);

    if (obj == nullptr)
    {
        return GUEST_INVALID_HANDLE_VALUE;
    }
    obj->header.Type = type;

    const uint32_t handle = GetKernelHandle(obj);
    obj->identityHdrAddr = handle;
    {
        std::lock_guard guard{ g_kernelLock };
        WrapperIdentityMap()[handle] = { obj, type };
    }
    return handle;
}

inline KernelObject* LookupIdentityKernelObject(uint32_t handle)
{
    std::lock_guard guard{ g_kernelLock };
    auto it = WrapperIdentityMap().find(handle);
    if (it == WrapperIdentityMap().end())
        return nullptr;
    return it->second.obj;
}

inline KernelObject* LookupKernelObjectByDispatcher(XDISPATCHER_HEADER& header)
{
    std::lock_guard guard{ g_kernelLock };
    const uint32_t hdrAddr = mcla::kernel::g_memory.MapVirtual(&header);
    auto it = WrapperIdentityMap().find(hdrAddr);
    if (it == WrapperIdentityMap().end())
        return nullptr;
    return it->second.obj;
}

inline thread_local bool t_inSafeExcept = false;

template<typename T, typename Base>
inline T* SafeDynamicCast(Base* obj)
{
    if (!obj) return nullptr;
#if defined(_WIN32)
    t_inSafeExcept = true;
    T* res = nullptr;
    __try {
        res = dynamic_cast<T*>(obj);
    } __except (1) {
        t_inSafeExcept = false;
        return nullptr;
    }
    t_inSafeExcept = false;
    return res;
#else
    return dynamic_cast<T*>(obj);
#endif
}

template<typename T = KernelObject>
inline T* TryQueryKernelObject(XDISPATCHER_HEADER& header)
{
    std::lock_guard guard{ g_kernelLock };
    const uint32_t hdrAddr = mcla::kernel::g_memory.MapVirtual(&header);
    auto it = WrapperIdentityMap().find(hdrAddr);
    if (it == WrapperIdentityMap().end())
        return nullptr;
    return SafeDynamicCast<T>(it->second.obj);
}

template<typename T = KernelObject>
inline T* QueryKernelObject(XDISPATCHER_HEADER& header)
{
    std::lock_guard guard{ g_kernelLock };
    const uint32_t hdrAddr = mcla::kernel::g_memory.MapVirtual(&header);

    auto it = WrapperIdentityMap().find(hdrAddr);
    if (it != WrapperIdentityMap().end())
    {

        if (auto* typed = SafeDynamicCast<T>(it->second.obj))
            return typed;

        static std::atomic<uint32_t> s_classFlips{0};
        const uint32_t n = s_classFlips.fetch_add(1) + 1;
        if (n <= 20 || (n % 500) == 0)
            spdlog::warn("KOBJ-CLASSFLIP #{0} hdr={1:08X} want={2} have={3} - "
                         "unregistered view minted; the canonical wrapper is kept",
                         n, hdrAddr, sizeof(T), it->second.type);

        auto* obj = CreateKernelObject<T>(reinterpret_cast<typename T::guest_type*>(&header));
        obj->identityHdrAddr = 0;
        header.WaitListHead.Flink = OBJECT_SIGNATURE;
        header.WaitListHead.Blink = mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(obj);
        return obj;
    }

    auto* obj = CreateKernelObject<T>(reinterpret_cast<typename T::guest_type*>(&header));
    obj->identityHdrAddr = hdrAddr;
    WrapperIdentityMap()[hdrAddr] = {obj, header.Type};

    header.WaitListHead.Flink = OBJECT_SIGNATURE;
    header.WaitListHead.Blink = mcla::kernel::GuestMemoryHeap::Instance().MapVirtual(obj);

    return obj;
}

uint32_t KeTlsAlloc();
uint32_t KeTlsFree(uint32_t dwTlsIndex);
uint32_t KeTlsGetValue(uint32_t dwTlsIndex);
uint32_t KeTlsSetValue(uint32_t dwTlsIndex, uint32_t lpTlsValue);

void NotifyWaitMultipleGeneration();
uint32_t WaitMultipleGenerationLoad();
bool WaitMultipleGenerationWait(uint32_t observedGen, uint32_t timeoutMs);
void AddKernelHandleRef(uint32_t handle);
bool ReleaseKernelHandleRef(uint32_t handle);

struct GuestThreadHandle;
GuestThreadHandle* GetCurrentGuestThreadHandle();
bool IsGuestThreadFinished(const GuestThreadHandle* handle);
