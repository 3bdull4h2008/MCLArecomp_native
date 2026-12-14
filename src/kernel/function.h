#pragma once

#include <cpu/ppc_context.h>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include "xbox.h"
#include "memory.h"
#include <logging.h>

template <typename R, typename... T>
constexpr std::tuple<T...> function_args(R(*)(T...)) noexcept
{
    return std::tuple<T...>();
}

template<auto V>
static constexpr decltype(V) constant_v = V;

template<typename T>
static constexpr bool is_precise_v = std::is_same_v<T, float> || std::is_same_v<T, double>;

template<auto Func>
struct arg_count_t
{
    static constexpr size_t value = std::tuple_size_v<decltype(function_args(Func))>;
};

template<typename TCallable, int I = 0, typename ...TArgs>
std::enable_if_t<(I >= sizeof...(TArgs)), void> _tuple_for(std::tuple<TArgs...>&, const TCallable& callable) noexcept
{

}

template<typename TCallable, int I = 0, typename ...TArgs>
std::enable_if_t<(I < sizeof...(TArgs)), void> _tuple_for(std::tuple<TArgs...>& tpl, const TCallable& callable) noexcept
{
    callable(std::get<I>(tpl), I);

    _tuple_for<TCallable, I + 1>(tpl, callable);
}

struct ArgTranslator
{

    static bool IsGuestVa(uint32_t va, size_t size) noexcept
    {
        return mcla::kernel::GuestMemoryHeap::Instance().IsValid(va, size);
    }

    static bool ReadGuestU32(uint32_t va, uint32_t* out) noexcept
    {
        if (!out)
            return false;

        return mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(va, out);
    }

    static bool WriteGuestU32(uint32_t va, uint32_t value) noexcept
    {
        return mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(va, value);
    }

    static void* GuestPtr(uint32_t va) noexcept
    {
        if (!IsGuestVa(va, 1))
            return nullptr;

        return mcla::kernel::GuestMemoryHeap::Instance().Translate(va);
    }

    static uint32_t HostPtrToGuestVa(const void* host) noexcept
    {
        if (!host)
            return 0;

        if (!mcla::kernel::g_memory.IsInMemoryRange(host))
        {
            static std::atomic<uint32_t> s_oobRet{0};
            const uint32_t n = s_oobRet.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8 || (n % 1000) == 0)
                MCLA_LOG_WARN("F611-RET-OOB #{} host={} base={} - returning guest "
                              "NULL instead of a wrapped VA",
                              n, host, static_cast<const void*>(mcla::kernel::g_memory.base));
            return 0;
        }

        return mcla::kernel::g_memory.MapVirtual(host);
    }

    static uint32_t StackArgVa(const PPCContext& ctx, size_t arg) noexcept
    {
        const uint64_t va = static_cast<uint64_t>(ctx.r1.u32) + 0x54 +
                            (static_cast<uint64_t>(arg - 8) * 8);
        return va <= 0xFFFFFFFFull ? static_cast<uint32_t>(va) : 0;
    }

    static uint64_t GetIntegerArgumentValue(const PPCContext& ctx, uint8_t* base, size_t arg) noexcept
    {
        if (arg <= 7)
        {
            switch (arg)
            {
                case 0: return ctx.r3.u32;
                case 1: return ctx.r4.u32;
                case 2: return ctx.r5.u32;
                case 3: return ctx.r6.u32;
                case 4: return ctx.r7.u32;
                case 5: return ctx.r8.u32;
                case 6: return ctx.r9.u32;
                case 7: return ctx.r10.u32;
                default: break;
            }
        }

        const uint32_t va = StackArgVa(ctx, arg);
        uint32_t value = 0;
        if (va != 0 && ReadGuestU32(va, &value))
            return value;

        static std::atomic<uint32_t> s_badStackArg{0};
        const uint32_t n = s_badStackArg.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 1000) == 0)
            MCLA_LOG_WARN("F611-STACKARG-READ #{} arg={} r1={:08X} va={:08X} "
                          "base={} - passing 0",
                          n, arg, static_cast<uint32_t>(ctx.r1.u32), va,
                          static_cast<const void*>(base));
        return 0;
    }

    static double GetPrecisionArgumentValue(const PPCContext& ctx, uint8_t* base, size_t arg) noexcept
    {
        switch (arg)
        {
            case 0: return ctx.f1.f64;
            case 1: return ctx.f2.f64;
            case 2: return ctx.f3.f64;
            case 3: return ctx.f4.f64;
            case 4: return ctx.f5.f64;
            case 5: return ctx.f6.f64;
            case 6: return ctx.f7.f64;
            case 7: return ctx.f8.f64;
            case 8: return ctx.f9.f64;
            case 9: return ctx.f10.f64;
            case 10: return ctx.f11.f64;
            case 11: return ctx.f12.f64;
            case 12: return ctx.f13.f64;
            [[unlikely]] default: break;
        }

        const uint32_t va = StackArgVa(ctx, arg + 8);
        uint64_t bits = 0;
        if (va != 0 && mcla::kernel::GuestMemoryHeap::Instance().IsValid(va, 8) &&
            mcla::kernel::GuestMemoryHeap::Instance().ReadU64BE(va, &bits))
        {
            double d = 0;
            std::memcpy(&d, &bits, sizeof(d));
            return d;
        }

        static std::atomic<uint32_t> s_badFpGet{0};
        const uint32_t n = s_badFpGet.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 1000) == 0)
            MCLA_LOG_WARN("F611-FPSTACKARG-READ #{} arg={} r1={:08X} va={:08X} - "
                          "passing 0",
                          n, arg, static_cast<uint32_t>(ctx.r1.u32), va);
        return 0;
    }

    static void SetIntegerArgumentValue(PPCContext& ctx, uint8_t* base, size_t arg, uint64_t value) noexcept
    {
        if (arg <= 7)
        {
            switch (arg)
            {
                case 0: ctx.r3.u64 = value; return;
                case 1: ctx.r4.u64 = value; return;
                case 2: ctx.r5.u64 = value; return;
                case 3: ctx.r6.u64 = value; return;
                case 4: ctx.r7.u64 = value; return;
                case 5: ctx.r8.u64 = value; return;
                case 6: ctx.r9.u64 = value; return;
                case 7: ctx.r10.u64 = value; return;
                [[unlikely]] default: break;
            }
        }

        const uint32_t va = StackArgVa(ctx, arg);
        if (va != 0 && WriteGuestU32(va, static_cast<uint32_t>(value)))
            return;

        static std::atomic<uint32_t> s_badStackPush{0};
        const uint32_t n = s_badStackPush.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 1000) == 0)
            MCLA_LOG_WARN("F611-STACKARG-WRITE #{} arg={} r1={:08X} va={:08X} - "
                          "argument NOT delivered to the guest",
                          n, arg, static_cast<uint32_t>(ctx.r1.u32), va);
    }

    static void SetPrecisionArgumentValue(PPCContext& ctx, uint8_t* base, size_t arg, double value) noexcept
    {
        switch (arg)
        {
            case 0: ctx.f1.f64 = value; return;
            case 1: ctx.f2.f64 = value; return;
            case 2: ctx.f3.f64 = value; return;
            case 3: ctx.f4.f64 = value; return;
            case 4: ctx.f5.f64 = value; return;
            case 5: ctx.f6.f64 = value; return;
            case 6: ctx.f7.f64 = value; return;
            case 7: ctx.f8.f64 = value; return;
            case 8: ctx.f9.f64 = value; return;
            case 9: ctx.f10.f64 = value; return;
            case 10: ctx.f11.f64 = value; return;
            case 11: ctx.f12.f64 = value; return;
            case 12: ctx.f13.f64 = value; return;
            [[unlikely]] default: break;
        }

        const uint32_t va = StackArgVa(ctx, arg + 8);
        if (va != 0 && mcla::kernel::GuestMemoryHeap::Instance().IsValid(va, 8))
        {
            uint64_t bits = 0;
            static_assert(sizeof(bits) == sizeof(value));
            std::memcpy(&bits, &value, sizeof(bits));
            if (mcla::kernel::GuestMemoryHeap::Instance().WriteU64BE(va, bits))
                return;
        }

        static std::atomic<uint32_t> s_badFpPush{0};
        const uint32_t n = s_badFpPush.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n % 1000) == 0)
            MCLA_LOG_WARN("F611-FPSTACKARG-WRITE #{} arg={} r1={:08X} va={:08X} - "
                          "argument NOT delivered to the guest",
                          n, arg, static_cast<uint32_t>(ctx.r1.u32), va);
    }

    template<typename T>
    static std::enable_if_t<!std::is_pointer_v<T>, T> GetValue(PPCContext& ctx, uint8_t* base, size_t idx) noexcept
    {
        if constexpr (is_precise_v<T>)
        {
            return static_cast<T>(GetPrecisionArgumentValue(ctx, base, idx));
        }
        else
        {
            return static_cast<T>(GetIntegerArgumentValue(ctx, base, idx));
        }
    }

    template<typename T>
    static std::enable_if_t<std::is_pointer_v<T>, T> GetValue(PPCContext& ctx, uint8_t* base, size_t idx) noexcept
    {
        const auto v = GetIntegerArgumentValue(ctx, base, idx);
        if (!v)
        {
            return nullptr;
        }

        void* host = GuestPtr(static_cast<uint32_t>(v));
        if (host == nullptr)
        {
            static std::atomic<uint32_t> s_badArgPtr{0};
            const uint32_t n = s_badArgPtr.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8 || (n % 1000) == 0)
                MCLA_LOG_WARN("F611-ARGPTR #{} arg={} guestVa={:08X} - passing "
                              "nullptr to the host callee",
                              n, idx, static_cast<uint32_t>(v));
            return nullptr;
        }

        return static_cast<T>(host);
    }

    template<typename T>
    static std::enable_if_t<!std::is_pointer_v<T>, void> SetValue(PPCContext& ctx, uint8_t* base, size_t idx, T value) noexcept
    {
        if constexpr (is_precise_v<T>)
        {
            SetPrecisionArgumentValue(ctx, base, idx, value);
        }
        else if constexpr (std::is_null_pointer_v<T>)
        {
            SetIntegerArgumentValue(ctx, base, idx, 0);
        }
        else if constexpr (std::is_pointer_v<T>)
        {
            SetIntegerArgumentValue(ctx, base, idx, HostPtrToGuestVa(value));
        }
        else
        {
            SetIntegerArgumentValue(ctx, base, idx, value);
        }
    }

    template<typename T>
    static std::enable_if_t<std::is_pointer_v<T>, void> SetValue(PPCContext& ctx, uint8_t* base, size_t idx, T value) noexcept
    {

        SetIntegerArgumentValue(ctx, base, idx, HostPtrToGuestVa((const void*)value));
    }
};

struct Argument
{
    int type{};
    int ordinal{};
};

template<typename T1>
constexpr std::array<Argument, std::tuple_size_v<T1>> GatherFunctionArguments(const T1& tpl)
{
    std::array<Argument, std::tuple_size_v<T1>> args{};

    int floatOrdinal{};
    size_t i{};

    if constexpr (!args.empty())
    {
        std::apply([&](const auto& first, const auto&... rest)
            {
                auto append = [&]<typename T2>(const T2& v)
                {
                    if constexpr (is_precise_v<T2>)
                    {
                        args[i] = { 1, floatOrdinal++ };
                    }
                    else
                    {
                        args[i] = { 0, static_cast<int>(i) };
                    }

                    i++;
                };

                append(first);
                (append(rest), ...);
            }, tpl);
    }

    return args;
}

template<auto Func>
constexpr std::array<Argument, arg_count_t<Func>::value> GatherFunctionArguments()
{
    return GatherFunctionArguments(function_args(Func));
}

template<auto Func, size_t I>
struct arg_ordinal_t
{
    static constexpr size_t value = GatherFunctionArguments<Func>()[I].ordinal;
};

template<auto Func, int I = 0, typename ...TArgs>
void _translate_args_to_host(PPCContext& ctx, uint8_t* base, std::tuple<TArgs...>&) noexcept
    requires (I >= sizeof...(TArgs))
{
}

template <auto Func, int I = 0, typename ...TArgs>
std::enable_if_t<(I < sizeof...(TArgs)), void> _translate_args_to_host(PPCContext& ctx, uint8_t* base, std::tuple<TArgs...>& tpl) noexcept
{
    using T = std::tuple_element_t<I, std::remove_reference_t<decltype(tpl)>>;
    std::get<I>(tpl) = ArgTranslator::GetValue<T>(ctx, base, arg_ordinal_t<Func, I>::value);

    _translate_args_to_host<Func, I + 1>(ctx, base, tpl);
}

template<int I = 0, typename ...TArgs>
void _translate_args_to_guest(PPCContext& ctx, uint8_t* base, std::tuple<TArgs...>&) noexcept
    requires (I >= sizeof...(TArgs))
{
}

template <int I = 0, typename ...TArgs>
std::enable_if_t<(I < sizeof...(TArgs)), void> _translate_args_to_guest(PPCContext& ctx, uint8_t* base, std::tuple<TArgs...>& tpl) noexcept
{
    using T = std::tuple_element_t<I, std::remove_reference_t<decltype(tpl)>>;
    ArgTranslator::SetValue<T>(ctx, base, GatherFunctionArguments(std::tuple<TArgs...>{})[I].ordinal, std::get<I>(tpl));

    _translate_args_to_guest<I + 1>(ctx, base, tpl);
}

template<auto Func>
PPC_FUNC(HostToGuestFunction)
{
    using ret_t = decltype(std::apply(Func, function_args(Func)));

    auto args = function_args(Func);
    _translate_args_to_host<Func>(ctx, base, args);

    if constexpr (std::is_same_v<ret_t, void>)
    {
        std::apply(Func, args);
    }
    else
    {
        auto v = std::apply(Func, args);

        if constexpr (std::is_pointer<ret_t>())
        {

            ctx.r3.u64 = ArgTranslator::HostPtrToGuestVa(v);
        }
        else if constexpr (is_precise_v<ret_t>)
        {
            ctx.f1.f64 = v;
        }
        else
        {
            ctx.r3.u64 = (uint64_t)v;
        }
    }
}

struct ScopedPPCContext
{
    PPCContext& saved;
    ScopedPPCContext(PPCContext& current, PPCContext& next) : saved(current)
    {
        SetPPCContext(next);
    }
    ~ScopedPPCContext()
    {
        SetPPCContext(saved);
    }
    ScopedPPCContext(const ScopedPPCContext&) = delete;
    ScopedPPCContext& operator=(const ScopedPPCContext&) = delete;
};

template<typename T, typename TFunction, typename... TArgs>
T GuestToHostFunction(const TFunction& func, TArgs&&... argv)
{
    auto args = std::make_tuple(std::forward<TArgs>(argv)...);
    auto& currentCtx = *GetPPCContext();

    PPCContext newCtx{};
    newCtx.r1 = currentCtx.r1;
    newCtx.r13 = currentCtx.r13;
    newCtx.fpscr = currentCtx.fpscr;
    newCtx.msr = currentCtx.msr;
    newCtx.lr = currentCtx.lr;

    _translate_args_to_guest(newCtx, mcla::kernel::g_memory.base, args);

    {
        ScopedPPCContext scope(currentCtx, newCtx);

        if constexpr (std::is_function_v<TFunction>)
            func(newCtx, mcla::kernel::g_memory.base);
        else
        {
            auto* guestFn = mcla::kernel::g_memory.FindFunction(func);
            if (guestFn == nullptr)
            {

                static std::atomic<uint32_t> s_unmapped{0};
                const uint32_t n = s_unmapped.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8 || (n % 1000) == 0)
                    MCLA_LOG_WARN("F611-NOFUNC #{} guest={:08X} - no host function "
                                  "to call; the guest sees a zeroed r3/f1",
                                  n, static_cast<uint32_t>(func));
                return T{};
            }
            guestFn(newCtx, mcla::kernel::g_memory.base);
        }
    }

    currentCtx.fpscr = newCtx.fpscr;

    if constexpr (std::is_pointer_v<T>)
    {

        void* host = ArgTranslator::GuestPtr(newCtx.r3.u32);
        if (host == nullptr && newCtx.r3.u32 != 0)
        {
            static std::atomic<uint32_t> s_badRet{0};
            const uint32_t n = s_badRet.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8 || (n % 1000) == 0)
                MCLA_LOG_WARN("F611-RET-PTR #{} guestVa={:08X} - returning nullptr "
                              "to the host caller",
                              n, static_cast<uint32_t>(newCtx.r3.u32));
        }
        return static_cast<T>(host);
    }
    else if constexpr (is_precise_v<T>)
    {
        return static_cast<T>(newCtx.f1.f64);
    }
    else if constexpr (std::is_integral_v<T>)
    {
        return static_cast<T>(newCtx.r3.u64);
    }
    else
    {
        static_assert(std::is_void_v<T>, "Unsupported return type.");
    }
}

#define GUEST_FUNCTION_HOOK(subroutine, function) \
    PPC_FUNC(subroutine) { \
        static std::atomic<uint32_t> s_censusCount{0}; \
        HostToGuestFunction<function>(ctx, base); \
    }

#define GUEST_FUNCTION_STUB(subroutine) \
    PPC_FUNC(subroutine) { }
