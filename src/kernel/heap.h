#pragma once
#include <kernel/mutex.h>
#include <kernel/heap_arena.h>

#include <kernel/o1heap.h>
#include <cstdint>

struct Heap
{
    Mutex mutex;
    O1HeapInstance* heap;

    Mutex physicalMutex;
    O1HeapInstance* physicalHeap;

    uint8_t* heapArenaBase = nullptr;
    size_t heapArenaSize = 0;
    uint8_t* physArenaBase = nullptr;
    size_t physArenaSize = 0;

    void Init();

    void AttachPhysicalArena(void* base, size_t size);

    void* Alloc(size_t size);
    void* AllocPhysical(size_t size, size_t alignment);
    void Free(void* ptr);

    struct LiveProbe
    {
        enum class Reason : uint8_t
        {
            Ok,
            Null,
            OutOfArena,
            Misaligned,
            BadSize,
            NotUsed,
            BadPointers,
        };
        Reason reason = Reason::Null;
        void* next = nullptr;
        void* prev = nullptr;
        size_t size = 0;
        bool used = false;
    };

    [[nodiscard]] bool IsLiveAllocation(uint8_t* arenaBase, size_t arenaSize, void* ptr,
                                        LiveProbe* out = nullptr) const;

    [[nodiscard]] bool IsPhysicalArenaPtr(void* ptr) const {
        if (!physArenaBase || !ptr) return false;
        auto *p = static_cast<uint8_t*>(ptr);
        return p >= physArenaBase && p < physArenaBase + physArenaSize;
    }

    size_t Size(void* ptr);

    template<typename T, typename... Args>
    T* Alloc(Args&&... args)
    {
        T* obj = (T*)Alloc(sizeof(T));

        if (obj == nullptr)
            return nullptr;
        new (obj) T(std::forward<Args>(args)...);
        return obj;
    }

    template<typename T, typename... Args>
    T* AllocPhysical(Args&&... args)
    {
        T* obj = (T*)AllocPhysical(sizeof(T), alignof(T));
        if (obj == nullptr)
            return nullptr;
        new (obj) T(std::forward<Args>(args)...);
        return obj;
    }
};

extern Heap g_userHeap;

uint8_t* UserHeapInstanceMem(void);
uint8_t* PhysHeapInstanceMem(void);
