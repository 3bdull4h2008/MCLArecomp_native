

#include <stdafx.h>

#include "port_kobj.h"

#include <cpu/ppc_context.h>

#include "function.h"
#include "heap.h"
#include "kernel_objects.h"
#include "logging.h"
#include "memory.h"
#include "xdm.h"

#include <cstdio>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <typeinfo>
#include <vector>

namespace {

struct RefusalTally
{
    std::atomic<uint64_t> attempt{0};
    std::atomic<uint64_t> outcome{0};
};

RefusalTally g_refIoControl{};
RefusalTally g_refSetTimerEx{};
RefusalTally g_refDismount{};
RefusalTally g_refSpinTry{};
RefusalTally g_refCancelIo{};
RefusalTally g_refMutant{};
RefusalTally g_refMutantRelease{};
RefusalTally g_refTimer{};
RefusalTally g_refCancelTimer{};
RefusalTally g_refFormat{};

RefusalTally g_refIoctlPartition{};
RefusalTally g_refIoctlScsiPassThrough{};
RefusalTally g_refIoctlUnknown{};

struct Census
{
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> ok{0};
};

Census g_censusMutant{};
Census g_censusMutantRelease{};
Census g_censusTimer{};
Census g_censusCancelTimer{};
Census g_censusCancelIo{};
Census g_censusSpinTry{};
Census g_censusBoost{};
Census g_censusFormat{};

uint32_t GuestLr()
{
    return g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
}

uint32_t GuestPcr()
{
    return g_ppcContext ? static_cast<uint32_t>(g_ppcContext->r13.u32) : 0u;
}

std::string Hex(uint32_t v)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", v);
    return buf;
}

std::string Dec(uint32_t v)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u", v);
    return buf;
}

uint32_t Refuse(RefusalTally& tally, const char* fn, uint32_t status,
                const std::string& why)
{
    tally.attempt.fetch_add(1, std::memory_order_relaxed);
    const uint64_t o = tally.outcome.fetch_add(1, std::memory_order_relaxed) + 1;
    if (o <= 20 || (o % 200) == 0)
    {
        MCLA_LOG_WARN("KOBJPORT-REFUSE #{} fn={} status={} why=\"{}\" lr={}",
                      o, fn, Hex(status), why, Hex(GuestLr()));
    }
    return status;
}

void Note(RefusalTally& tally, const char* fn, uint32_t status,
          const std::string& why)
{
    tally.attempt.fetch_add(1, std::memory_order_relaxed);
    const uint64_t o = tally.outcome.fetch_add(1, std::memory_order_relaxed) + 1;
    if (o <= 20 || (o % 200) == 0)
    {
        MCLA_LOG_WARN("KOBJPORT-REFUSE #{} fn={} status={} why=\"{}\" lr={}", o, fn,
                      Hex(status), why, Hex(GuestLr()));
    }
}

int32_t RefuseFormatAs(const char* fn, const char* why)
{
    return static_cast<int32_t>(Refuse(g_refFormat, fn, 0xFFFFFFFFu, why));
}

int32_t RefuseFormat(const char* why)
{
    return RefuseFormatAs("FormatCore", why);
}

void CountCall(Census& c)
{
    c.calls.fetch_add(1, std::memory_order_relaxed);
}

void CountOk(Census& c, const char* fn, const std::string& detail)
{
    const uint64_t n = c.ok.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (n % 200) == 0)
    {
        MCLA_LOG_INFO("KOBJPORT-OK #{} fn={} {}", n, fn, detail);
    }
}

struct IoctlTally
{
    std::atomic<uint64_t> attempt{0};
    std::atomic<uint64_t> answer{0};
    std::atomic<uint64_t> sinceAnswer{0};
};

IoctlTally g_ioctlGeometry{};
IoctlTally g_ioctlPartition{};
IoctlTally g_ioctlScsiPassThrough{};

void EnterIoctl(IoctlTally& tally, uint32_t code)
{
    const uint64_t attempt = tally.attempt.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t answered = tally.answer.load(std::memory_order_acquire);
    if (answered == 0)
    {
        return;
    }
    const uint64_t gap = tally.sinceAnswer.fetch_add(1, std::memory_order_relaxed) + 1;
    if (gap <= 20 || (gap % 200) == 0)
    {
        MCLA_LOG_WARN(
            "IOCTL-RETRY-AFTER-OK code={} attempts={} answers={} gap={} lr={}",
            Hex(code), attempt, answered, gap, Hex(GuestLr()));
    }
}

void ReportIoctlOk(IoctlTally& tally, uint32_t code, const std::string& detail)
{
    const uint64_t n = tally.answer.fetch_add(1, std::memory_order_relaxed) + 1;
    tally.sinceAnswer.store(0, std::memory_order_relaxed);
    if (n <= 20 || (n % 200) == 0)
    {
        MCLA_LOG_INFO("KOBJPORT-IOCTL-OK #{} code={} {}", n, Hex(code), detail);
    }
}

bool WriteIoStatus(uint32_t ioStatusBlock, uint32_t status, uint32_t information)
{
    if (ioStatusBlock == 0)
    {
        return true;
    }
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    return mem.WriteU32BE(ioStatusBlock, status) &&
           mem.WriteU32BE(ioStatusBlock + 4, information);
}

uint32_t RefuseUnknownIoctl(uint32_t ioControlCode, uint32_t ioStatusBlock)
{
    g_refIoctlUnknown.attempt.fetch_add(1, std::memory_order_relaxed);
    const uint64_t o = g_refIoctlUnknown.outcome.fetch_add(1, std::memory_order_relaxed) + 1;
    if (o <= 20 || (o % 200) == 0)
    {
        MCLA_LOG_WARN(
            "KOBJPORT-IOCTL-UNKNOWN #{} code={} status={} why=\"no such control "
            "code in the reference dispatch (xboxkrnl_io.cc:686-687) and none "
            "invented here\" lr={}",
            o, Hex(ioControlCode), Hex(STATUS_INVALID_PARAMETER), Hex(GuestLr()));
    }
    if (!WriteIoStatus(ioStatusBlock, STATUS_INVALID_PARAMETER, 0))
    {
        Note(g_refIoControl, "NtDeviceIoControlFile", STATUS_INVALID_PARAMETER,
             ("io status block at " + Hex(ioStatusBlock) +
              " is outside the guest window; the REFUSAL still stands, only its "
              "duplicate report was lost"));
    }
    return STATUS_INVALID_PARAMETER;
}

constexpr uint32_t Bswap32(uint32_t v)
{
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) |
           ((v >> 24) & 0xFFu);
}

}

Mutant::Mutant(bool initialOwner)
{
    header.Type = initialOwner ? 3  : 2 ;
    if (initialOwner)
    {
        owner_ = CurrentThreadToken();
        recursion_ = 1;
    }
}

uint32_t Mutant::CurrentThreadToken()
{

    return GuestPcr();
}

uint32_t Mutant::Wait(uint32_t timeout)
{

    std::unique_lock<std::mutex> lock(m_);
    const uint32_t me = CurrentThreadToken();
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout == INFINITE ? 0 : timeout);

    while (true)
    {
        if (owner_ == 0)
        {

            owner_ = me;
            recursion_ = 1;
            return STATUS_SUCCESS;
        }
        if (owner_ == me)
        {
            ++recursion_;
            return STATUS_SUCCESS;
        }
        if (timeout == 0)
        {
            return STATUS_TIMEOUT;
        }
        if (timeout != INFINITE && std::chrono::steady_clock::now() >= deadline)
        {
            return STATUS_TIMEOUT;
        }
        if (timeout == INFINITE)
        {
            cv_.wait(lock);
        }
        else
        {
            cv_.wait_until(lock, deadline);
        }
    }
}

bool Mutant::Release(uint32_t ownerThread)
{
    std::lock_guard<std::mutex> lock(m_);
    if (owner_ == 0 || owner_ != ownerThread || recursion_ == 0)
    {
        return false;
    }
    --recursion_;
    if (recursion_ == 0)
    {
        owner_ = 0;
        cv_.notify_all();
        NotifyWaitMultipleGeneration();
    }
    return true;
}

TimerObject::TimerObject(uint32_t timerType)
{
    header.Type = timerType == 0 ? 6  : 9 ;
    timerType_ = timerType;
    signalled_.store(false, std::memory_order_release);
}

uint32_t TimerObject::Wait(uint32_t timeout)
{
    std::unique_lock<std::mutex> lock(m_);
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout == INFINITE ? 0 : timeout);
    while (!signalled_.load(std::memory_order_acquire))
    {
        if (!armed_.load(std::memory_order_acquire) || timeout == 0)
        {

            return STATUS_TIMEOUT;
        }
        if (timeout != INFINITE && std::chrono::steady_clock::now() >= deadline)
        {
            return STATUS_TIMEOUT;
        }
        if (timeout == INFINITE)
        {
            cv_.wait(lock);
        }
        else
        {
            cv_.wait_until(lock, deadline);
        }
    }
    if (timerType_ == 1)
    {

        signalled_.store(false, std::memory_order_release);
    }
    return STATUS_SUCCESS;
}

bool TimerObject::Cancel()
{

    armed_.store(false, std::memory_order_release);
    signalled_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_);
        cv_.notify_all();
    }
    return true;
}

bool McHostRawDeviceLength(uint32_t handle, uint64_t* length);

namespace kobjport {
namespace {

enum FormatState
{
    FS_Invalid = 0,
    FS_Unknown,
    FS_Start,
    FS_Flags,
    FS_Width,
    FS_PrecisionStart,
    FS_Precision,
    FS_Size,
    FS_Type,
    FS_End,
};

enum FormatFlags
{
    FF_LeftJustify = 1 << 0,
    FF_AddLeadingZeros = 1 << 1,
    FF_AddPositive = 1 << 2,
    FF_AddPositiveAsSpace = 1 << 3,
    FF_AddNegative = 1 << 4,
    FF_AddPrefix = 1 << 5,
    FF_IsShort = 1 << 6,
    FF_IsLong = 1 << 7,
    FF_IsLongLong = 1 << 8,
    FF_IsWide = 1 << 9,
    FF_IsSigned = 1 << 10,
    FF_ForceLeadingZero = 1 << 11,
    FF_InvertWide = 1 << 12,
};

constexpr int32_t kMaxStringScan = 0x10000;
constexpr int32_t kWork8Size = 512;

}

uint16_t GuestFormatData::get()
{
    if (unreadable_)
    {
        return 0;
    }
    uint8_t byte = 0;
    if (!mcla::kernel::GuestMemoryHeap::Instance().ReadU8(formatVa_ + cursor_,
                                                          &byte))
    {

        unreadable_ = true;
        return 0;
    }
    if (byte == 0)
    {
        return 0;
    }
    ++cursor_;
    return byte;
}

uint16_t GuestFormatData::peek(int32_t offset)
{
    if (unreadable_ || offset < 0)
    {
        return 0;
    }
    uint8_t byte = 0;
    if (!mcla::kernel::GuestMemoryHeap::Instance().ReadU8(
            formatVa_ + cursor_ + static_cast<uint32_t>(offset), &byte))
    {
        return 0;
    }
    return byte;
}

void GuestFormatData::skip(int32_t count)
{
    while (count-- > 0)
    {
        if (!get())
        {
            break;
        }
    }
}

bool GuestFormatData::put(uint16_t c)
{
    if (c >= 0x100)
    {
        return false;
    }
    output_.push_back(static_cast<char>(c));
    return true;
}

uint64_t GuestStackArgs::get64()
{
    const PPCContext* ctx = g_ppcContext;
    if (ctx == nullptr)
    {

        g_refFormat.attempt.fetch_add(1, std::memory_order_relaxed);
        const uint64_t n =
            g_refFormat.outcome.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 20 || (n % 200) == 0)
        {
            MCLA_LOG_WARN("KOBJPORT-REFUSE #{} fn=FormatCore status=0xFFFFFFFF "
                          "why=\"no live PPCContext for a stack vararg - argument "
                          "taken as 0\" lr={}",
                          n, Hex(GuestLr()));
        }
        return 0;
    }

    const uint32_t index = static_cast<uint32_t>(index_++);
    if (index <= 7)
    {
        const PPCRegister* regs[] = {&ctx->r3, &ctx->r4, &ctx->r5, &ctx->r6,
                                     &ctx->r7, &ctx->r8, &ctx->r9, &ctx->r10};
        return regs[index]->u64;
    }
    const uint32_t va = ArgTranslator::StackArgVa(*ctx, index);
    uint64_t value = 0;
    if (va == 0 || !mcla::kernel::GuestMemoryHeap::Instance().ReadU64BE(va, &value))
    {
        g_refFormat.attempt.fetch_add(1, std::memory_order_relaxed);
        const uint64_t n =
            g_refFormat.outcome.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 20 || (n % 200) == 0)
        {
            MCLA_LOG_WARN("KOBJPORT-REFUSE #{} fn=FormatCore status=0xFFFFFFFF "
                          "why=\"stack vararg slot {} at {} unreadable - taken as 0\" lr={}",
                          n, index, Hex(va), Hex(GuestLr()));
        }
        return 0;
    }
    return value;
}

uint64_t GuestArrayArgs::get64()
{
    uint64_t value = 0;
    const uint32_t va = argListVa_ + index_ * 8u;
    if (!mcla::kernel::GuestMemoryHeap::Instance().ReadU64BE(va, &value))
    {
        g_refFormat.attempt.fetch_add(1, std::memory_order_relaxed);
        const uint64_t n =
            g_refFormat.outcome.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 20 || (n % 200) == 0)
        {
            MCLA_LOG_WARN("KOBJPORT-REFUSE #{} fn=FormatCore status=0xFFFFFFFF "
                          "why=\"va_list slot {} at {} unreadable - argument taken "
                          "as 0\" lr={}",
                          n, index_, Hex(va), Hex(GuestLr()));
        }
    }
    ++index_;
    return value;
}

std::string FormatDouble(double value, int32_t precision, uint16_t c,
                         uint32_t flags)
{
    if (precision < 0)
    {
        precision = 6;
    }
    else if (precision == 0 && c == 'g')
    {
        precision = 1;
    }

    std::ostringstream temp;
    temp << std::setprecision(precision);

    if (c == 'f')
    {
        temp << std::fixed;
    }
    else if (c == 'e' || c == 'E')
    {
        temp << std::scientific;
    }
    else if (c == 'a' || c == 'A')
    {
        temp << std::hexfloat;
    }
    else if (c == 'g' || c == 'G')
    {
        temp << std::defaultfloat;
    }

    if (c == 'E' || c == 'G' || c == 'A')
    {
        temp << std::uppercase;
    }

    if (flags & FF_AddPrefix)
    {
        temp << std::showpoint;
    }

    temp << value;
    return temp.str();
}

int32_t FormatCore(GuestFormatData& data, ArgList& args, bool wide)
{
    int32_t count = 0;

    char work8[kWork8Size];
    char16_t work16[4];

    std::string text8;
    std::vector<char16_t> text16;

    struct
    {
        const void* buffer;
        int32_t length;
        bool is_wide;
        bool swap_wide;
    } text;
    text.buffer = nullptr;
    text.is_wide = false;
    text.swap_wide = true;
    text.length = 0;

    struct
    {
        char buffer[2];
        int32_t length;
    } prefix;
    prefix.buffer[0] = '\0';
    prefix.length = 0;

    auto state = FS_Unknown;
    uint32_t flags = 0;
    int32_t width = 0;
    int32_t precision = -1;
    int32_t radix = 0;
    const char* digits = nullptr;

    for (uint16_t c = data.get();; c = data.get())
    {

        bool emitLiteral = false;

        if (state == FS_Unknown)
        {
            if (!c)
            {

                return data.formatUnreadable() ? -1 : count;
            }
            else if (c != '%')
            {
                emitLiteral = true;
            }
            else
            {
                state = FS_Start;
                c = data.get();
            }
        }

        if (emitLiteral)
        {
            if (!data.put(c))
            {
                return -1;
            }
            ++count;
            continue;
        }

        if (!c)
        {
            return -1;
        }

    restart:
        switch (state)
        {
            case FS_Invalid:
            case FS_Unknown:
            case FS_End:
            default:

                return RefuseFormat("format state machine reached an invalid state");

            case FS_Start:
            {
                if (c == '%')
                {

                    state = FS_Unknown;
                    emitLiteral = true;
                    break;
                }

                state = FS_Flags;

                flags = 0;
                width = 0;
                precision = -1;
                radix = 0;
                digits = nullptr;

                text.buffer = nullptr;
                text.is_wide = false;
                text.swap_wide = true;
                text.length = 0;
                prefix.buffer[0] = '\0';
                prefix.length = 0;

            }

            case FS_Flags:
            {
                if (c == '-')
                {
                    flags |= FF_LeftJustify;
                    continue;
                }
                else if (c == '+')
                {
                    flags |= FF_AddPositive;
                    continue;
                }
                else if (c == '0')
                {
                    flags |= FF_AddLeadingZeros;
                    continue;
                }
                else if (c == ' ')
                {
                    flags |= FF_AddPositiveAsSpace;
                    continue;
                }
                else if (c == '#')
                {
                    flags |= FF_AddPrefix;
                    continue;
                }
                state = FS_Width;

            }

            case FS_Width:
            {
                if (c == '*')
                {
                    width = static_cast<int32_t>(args.get32());
                    if (width < 0)
                    {
                        flags |= FF_LeftJustify;
                        width = -width;
                    }
                    state = FS_PrecisionStart;
                    continue;
                }
                else if (c >= '0' && c <= '9')
                {
                    width *= 10;
                    width += c - '0';
                    continue;
                }
                state = FS_PrecisionStart;

            }

            case FS_PrecisionStart:
            {
                if (c == '.')
                {
                    state = FS_Precision;
                    precision = 0;
                    continue;
                }
                state = FS_Size;
                goto restart;
            }

            case FS_Precision:
            {
                if (c == '*')
                {
                    precision = static_cast<int32_t>(args.get32());
                    if (precision < 0)
                    {
                        precision = -1;
                    }
                    state = FS_Size;
                    continue;
                }
                else if (c >= '0' && c <= '9')
                {
                    precision *= 10;
                    precision += c - '0';
                    continue;
                }
                state = FS_Size;

            }

            case FS_Size:
            {
                if (c == 'l')
                {
                    if (data.peek(0) == 'l')
                    {
                        data.skip(1);
                        flags |= FF_IsLongLong;
                    }
                    else
                    {
                        flags |= FF_IsLong;
                    }
                    state = FS_Type;
                    continue;
                }
                else if (c == 'L')
                {

                    state = FS_Type;
                    continue;
                }
                else if (c == 'h')
                {
                    flags |= FF_IsShort;
                    state = FS_Type;
                    continue;
                }
                else if (c == 'w')
                {
                    flags |= FF_IsWide;
                    state = FS_Type;
                    continue;
                }
                else if (c == 'I')
                {
                    if (data.peek(0) == '6' && data.peek(1) == '4')
                    {
                        data.skip(2);
                        flags |= FF_IsLongLong;
                        state = FS_Type;
                        continue;
                    }
                    else if (data.peek(0) == '3' && data.peek(1) == '2')
                    {
                        data.skip(2);
                        state = FS_Type;
                        continue;
                    }
                    else
                    {
                        state = FS_Type;
                        continue;
                    }
                }

            }

            case FS_Type:
            {
                switch (c)
                {
                    case 'C':
                    {
                        flags |= FF_InvertWide;

                    }

                    case 'c':
                    {
                        bool is_wide;
                        if (flags & (FF_IsLong | FF_IsWide))
                        {
                            is_wide = true;
                        }
                        else if (flags & FF_IsShort)
                        {
                            is_wide = false;
                        }
                        else
                        {
                            is_wide = ((flags & FF_InvertWide) != 0) != wide;
                        }

                        const auto value = args.get32();

                        if (!is_wide)
                        {
                            work8[0] = static_cast<char>(value);
                            text.buffer = &work8[0];
                            text.length = 1;
                            text.is_wide = false;
                        }
                        else
                        {
                            work16[0] = static_cast<char16_t>(value);
                            text.buffer = &work16[0];
                            text.length = 1;
                            text.is_wide = true;

                            text.swap_wide = false;
                        }
                        break;
                    }

                    case 'd':
                    case 'i':
                    {
                        flags |= FF_IsSigned;
                        digits = "0123456789";
                        radix = 10;
                        goto integer;
                    }

                    case 'o':
                    {
                        digits = "01234567";
                        radix = 8;
                        if (flags & FF_AddPrefix)
                        {
                            flags |= FF_ForceLeadingZero;
                        }
                        goto integer;
                    }

                    case 'u':
                    {
                        digits = "0123456789";
                        radix = 10;
                        goto integer;
                    }

                    case 'x':
                    case 'X':
                    {
                        digits = (c == 'x') ? "0123456789abcdef"
                                            : "0123456789ABCDEF";
                        radix = 16;
                        if (flags & FF_AddPrefix)
                        {
                            prefix.buffer[0] = '0';
                            prefix.buffer[1] = (c == 'x') ? 'x' : 'X';
                            prefix.length = 2;
                        }
                        goto integer;
                    }

                    case 'e':
                    case 'E':
                    {

                    }

                    case 'f':
                    {
                    floatingpoint:
                        flags |= FF_IsSigned;

                        const uint64_t bits = args.get64();
                        double value = 0.0;
                        std::memcpy(&value, &bits, sizeof(value));

                        if (value < 0)
                        {
                            value = -value;
                            flags |= FF_AddNegative;
                        }

                        const std::string s =
                            FormatDouble(value, precision, c, flags);
                        const int32_t length = static_cast<int32_t>(s.size());
                        if (length >= kWork8Size)
                        {

                            return RefuseFormat(
                                "double expansion longer than the work buffer");
                        }
                        std::memcpy(&work8[0], s.c_str(),
                                    static_cast<size_t>(length));
                        work8[length] = '\0';
                        text.buffer = &work8[0];
                        text.length = length;
                        text.is_wide = false;
                        break;
                    }

                    case 'g':
                    case 'G':
                    {
                        goto floatingpoint;
                    }

                    case 'a':
                    case 'A':
                    {
                        goto floatingpoint;
                    }

                    case 'n':
                    {

                        const auto pointer = static_cast<uint32_t>(args.get32());
                        if (flags & FF_IsShort)
                        {
                            if (!mcla::kernel::GuestMemoryHeap::Instance()
                                     .WriteU16BE(pointer,
                                                 static_cast<uint16_t>(count)))
                            {
                                return RefuseFormat(
                                    "%n destination outside the guest window");
                            }
                        }
                        else
                        {
                            if (!mcla::kernel::GuestMemoryHeap::Instance()
                                     .WriteU32BE(pointer,
                                                 static_cast<uint32_t>(count)))
                            {
                                return RefuseFormat(
                                    "%n destination outside the guest window");
                            }
                        }
                        continue;
                    }

                    case 'p':
                    {
                        digits = "0123456789ABCDEF";
                        radix = 16;
                        precision = 8;
                        flags &= ~(FF_IsLongLong | FF_IsShort);
                        flags |= FF_IsLong;
                        goto integer;
                    }

                    case 'S':
                    {
                        flags |= FF_InvertWide;

                    }

                    case 's':
                    {
                        const auto pointer = static_cast<uint32_t>(args.get32());
                        const int32_t cap =
                            precision < 0 ? kMaxStringScan : precision;

                        if (pointer == 0)
                        {
                            static const char kNullString[] = "(null)";
                            text.buffer = kNullString;
                            text.length = std::min<int32_t>(6, cap);
                            text.is_wide = false;
                            text.swap_wide = false;
                            break;
                        }

                        bool is_wide;
                        if (flags & (FF_IsLong | FF_IsWide))
                        {
                            is_wide = true;
                        }
                        else if (flags & FF_IsShort)
                        {
                            is_wide = false;
                        }
                        else
                        {
                            is_wide = ((flags & FF_InvertWide) != 0) != wide;
                        }

                        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
                        int32_t length = 0;
                        bool outOfWindow = false;
                        text16.clear();
                        text8.clear();
                        if (!is_wide)
                        {
                            for (int32_t i = 0; i < cap; ++i)
                            {
                                uint8_t b = 0;
                                if (!mem.ReadU8(pointer + static_cast<uint32_t>(i), &b))
                                {
                                    outOfWindow = true;
                                    break;
                                }
                                if (b == 0)
                                {
                                    break;
                                }
                                text8.push_back(static_cast<char>(b));
                                ++length;
                            }
                        }
                        else
                        {
                            for (int32_t i = 0; i < cap; ++i)
                            {
                                uint16_t b = 0;
                                if (!mem.ReadU16BE(
                                        pointer + static_cast<uint32_t>(i) * 2u, &b))
                                {
                                    outOfWindow = true;
                                    break;
                                }
                                if (b == 0)
                                {
                                    break;
                                }
                                text16.push_back(static_cast<char16_t>(b));
                                ++length;
                            }
                        }

                        if (outOfWindow)
                        {
                            return RefuseFormat(
                                "%s target outside the guest window before its NUL");
                        }

                        if (!is_wide)
                        {
                            text.buffer = text8.c_str();
                            text.is_wide = false;

                            text.swap_wide = false;
                        }
                        else
                        {
                            text.buffer = text16.data();
                            text.is_wide = true;

                            text.swap_wide = false;
                        }
                        text.length = length;

                        if (length == cap && cap == kMaxStringScan)
                        {

                            Note(g_refFormat, "FormatCore", 0xFFFFFFFFu,
                                 "%s reached the 0x10000-byte scan cap with no NUL "
                                 "- output truncated");
                        }
                        break;
                    }

                    case 'Z':
                    {

                        return RefuseFormat("%Z (ANSI_STRING) is not implemented");
                    }

                    default:
                    {
                        return RefuseFormat("unknown conversion character");
                    }
                }

                break;
            }

        integer:
            if (digits == nullptr || radix <= 0)
            {
                return RefuseFormat("integer conversion reached with no radix");
            }

            {
                int64_t value;
                if (flags & FF_IsLongLong)
                {
                    value = static_cast<int64_t>(args.get64());
                }
                else if (flags & FF_IsLong)
                {
                    value = static_cast<int32_t>(args.get32());
                }
                else if (flags & FF_IsShort)
                {
                    value = static_cast<int16_t>(args.get32());
                }
                else
                {
                    value = static_cast<int32_t>(args.get32());
                }

                if (precision >= 0)
                {
                    precision = std::min(precision, kWork8Size);
                }
                else
                {
                    precision = 1;
                }

                if ((flags & FF_IsSigned) && value < 0)
                {
                    value = -value;
                    flags |= FF_AddNegative;
                }

                if (!(flags & FF_IsLongLong))
                {
                    value &= 0xFFFFFFFF;
                }

                if (value == 0)
                {
                    prefix.length = 0;
                }

                char* end = &work8[kWork8Size - 1];
                char* start = end;
                start[0] = '\0';

                while (precision-- > 0 || value != 0)
                {
                    if (start <= &work8[0])
                    {
                        return RefuseFormat("integer wider than the work buffer");
                    }
                    const auto digit = static_cast<int32_t>(value % radix);
                    value /= radix;
                    if (digit < 0 || digit >= 16 || digits[digit] == '\0')
                    {
                        return RefuseFormat("digit out of range for the radix");
                    }
                    *--start = digits[digit];
                }

                if ((flags & FF_ForceLeadingZero) && (start == end || *start != '0'))
                {
                    if (start <= &work8[0])
                    {
                        return RefuseFormat("no room for the forced leading zero");
                    }
                    *--start = '0';
                }

                text.buffer = start;
                text.length = static_cast<int32_t>(end - start);
                text.is_wide = false;
            }
            break;
        }

        if (emitLiteral)
        {
            if (!data.put(c))
            {
                return -1;
            }
            ++count;
            continue;
        }

        if (flags & FF_IsSigned)
        {
            if (flags & FF_AddNegative)
            {
                prefix.buffer[0] = '-';
                prefix.length = 1;
            }
            else if (flags & FF_AddPositive)
            {
                prefix.buffer[0] = '+';
                prefix.length = 1;
            }
            else if (flags & FF_AddPositiveAsSpace)
            {
                prefix.buffer[0] = ' ';
                prefix.length = 1;
            }
        }

        int32_t padding = width - text.length - prefix.length;

        if (!(flags & (FF_LeftJustify | FF_AddLeadingZeros)) && padding > 0)
        {
            count += padding;
            while (padding-- > 0)
            {
                if (!data.put(' '))
                {
                    return -1;
                }
            }
        }

        if (prefix.length > 0)
        {
            count += prefix.length;
            for (int32_t i = 0; i < prefix.length; ++i)
            {
                if (!data.put(static_cast<uint16_t>(prefix.buffer[i])))
                {
                    return -1;
                }
            }
        }

        if ((flags & FF_AddLeadingZeros) && !(flags & FF_LeftJustify) && padding > 0)
        {
            count += padding;
            while (padding-- > 0)
            {
                if (!data.put('0'))
                {
                    return -1;
                }
            }
        }

        {
            if (text.buffer == nullptr)
            {
                return RefuseFormat("conversion produced no text");
            }
            int32_t remaining = text.length;
            if (!text.is_wide)
            {
                const auto* b = static_cast<const uint8_t*>(text.buffer);
                for (int32_t i = 0; i < remaining; ++i)
                {
                    if (!data.put(b[i]))
                    {
                        return -1;
                    }
                }
            }
            else if (text.swap_wide)
            {

                const auto* b = static_cast<const uint8_t*>(text.buffer);
                for (int32_t i = 0; i < remaining; ++i)
                {
                    const uint16_t unit =
                        static_cast<uint16_t>((static_cast<uint16_t>(b[i * 2]) << 8) |
                                              b[i * 2 + 1]);
                    if (!data.put(unit))
                    {
                        return -1;
                    }
                }
            }
            else
            {
                const auto* b = static_cast<const uint16_t*>(text.buffer);
                for (int32_t i = 0; i < remaining; ++i)
                {
                    if (!data.put(b[i]))
                    {
                        return -1;
                    }
                }
            }
            count += text.length;
        }

        if ((flags & FF_LeftJustify) && padding > 0)
        {
            count += padding;
            while (padding-- > 0)
            {
                if (!data.put(' '))
                {
                    return -1;
                }
            }
        }

        state = FS_Unknown;
    }
}

namespace {

template <typename T, typename... Args>
bool CreateRegisteredChecked(uint32_t* outHandle, Args&&... args)
{
    T* obj = CreateKernelObject<T>(std::forward<Args>(args)...);
    if (obj == nullptr)
    {
        *outHandle = 0;
        return false;
    }
    const uint8_t type = obj->header.Type;
    const uint32_t handle = GetKernelHandle(obj);
    obj->identityHdrAddr = handle;
    {
        std::lock_guard guard{g_kernelLock};
        WrapperIdentityMap()[handle] = { obj, type };
    }
    *outHandle = handle;
    return true;
}

template <typename T>
T* ResolveTyped(uint32_t handle)
{
    if (handle == 0 || handle == GUEST_INVALID_HANDLE_VALUE)
    {
        return nullptr;
    }
    KernelObject* obj = LookupIdentityKernelObject(handle);
    if (obj == nullptr)
    {
        return nullptr;
    }
    if (typeid(*obj) != typeid(T))
    {
        return nullptr;
    }
    return static_cast<T*>(obj);
}

int32_t TailBuffer(uint32_t bufferVa, int32_t bufferCount, const std::string& text)
{
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const int32_t count = static_cast<int32_t>(text.size());

    if (count <= bufferCount)
    {
        if (count > 0 && !mem.WriteBytes(bufferVa, text.c_str(),
                                         static_cast<uint32_t>(count)))
        {
            return RefuseFormat("destination write failed");
        }
        if (count < bufferCount)
        {

            if (!mem.WriteU8(bufferVa + static_cast<uint32_t>(count), 0))
            {
                return RefuseFormat("terminator write failed");
            }
        }
        return count;
    }

    if (bufferCount > 0 &&
        !mem.WriteBytes(bufferVa, text.c_str(), static_cast<uint32_t>(bufferCount)))
    {
        return RefuseFormat("destination write failed");
    }
    return count;
}

}

uint32_t XMsgCancelIORequest(void* overlapped, uint32_t wait)
{
    CountCall(g_censusCancelIo);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t overlappedVa = overlapped ? mem.MapVirtual(overlapped) : 0;

    if (overlappedVa == 0)
    {
        return Refuse(g_refCancelIo, "XMsgCancelIORequest", STATUS_INVALID_PARAMETER,
                      "overlapped pointer is null or outside the guest window");
    }

    uint32_t eventHandle = 0;
    if (!mem.ReadU32BE(overlappedVa + 0xC, &eventHandle))
    {
        return Refuse(g_refCancelIo, "XMsgCancelIORequest", STATUS_INVALID_PARAMETER,
                      "overlapped+0xC unreadable");
    }

    if (eventHandle == 0 || !wait)
    {

        CountOk(g_censusCancelIo, "XMsgCancelIORequest",
                "event=0 wait=" + Dec(wait) + " -> nothing to poll");
        return 0;
    }

    Event* ev = ResolveTyped<Event>(eventHandle);
    if (ev == nullptr)
    {

        CountOk(g_censusCancelIo, "XMsgCancelIORequest",
                "event=" + Hex(eventHandle) +
                    " is not a host Event -> poll skipped, nothing cancelled");
        return 0;
    }

    const uint32_t st = ev->Wait(0);
    CountOk(g_censusCancelIo, "XMsgCancelIORequest",
            "event=" + Hex(eventHandle) + " poll=" + Hex(st) +
                " (no request was removed from any queue: none exists on this "
                "host, same as the reference)");
    return 0;
}

uint32_t KeTryToAcquireSpinLockAtRaisedIrql(uint32_t* spinLock)
{
    CountCall(g_censusSpinTry);
    if (spinLock == nullptr)
    {
        return Refuse(g_refSpinTry, "KeTryToAcquireSpinLockAtRaisedIrql", 0,
                      "lock pointer is null or outside the guest window - "
                      "reporting NOT acquired (no lock taken, so none can be "
                      "left held)");
    }

    std::atomic_ref<uint32_t> lockRef(*spinLock);
    const uint32_t selfBe = Bswap32(GuestPcr());
    uint32_t expected = 0;
    if (lockRef.compare_exchange_strong(expected, selfBe, std::memory_order_acquire,
                                        std::memory_order_relaxed))
    {
        CountOk(g_censusSpinTry, "KeTryToAcquireSpinLockAtRaisedIrql",
                "ACQUIRED owner_r13be=" + Hex(selfBe));
        return 1;
    }

    Note(g_refSpinTry, "KeTryToAcquireSpinLockAtRaisedIrql", 0,
         "CAS 0->owner failed, holder r13be=" +
             Hex(Bswap32(lockRef.load(std::memory_order_relaxed))) +
             " - reporting NOT acquired (correct try-lock semantics, not a "
             "livelock: the holder is a real thread)");
    return 0;
}

uint32_t KeSetDisableBoostThread(uint32_t thread, uint32_t disabled)
{
    CountCall(g_censusBoost);
    CountOk(g_censusBoost, "KeSetDisableBoostThread",
            "thread=" + Hex(thread) + " disabled=" + Dec(disabled) +
                " -> 0 (previous boost state; the reference resolves the thread "
                "and deliberately does nothing with it)");
    return 0;
}

uint32_t NtCreateMutant(uint32_t handleOut, uint32_t objectAttributes,
                        uint32_t initialOwner)
{
    CountCall(g_censusMutant);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();

    if (handleOut == 0)
    {
        return Refuse(g_refMutant, "NtCreateMutant", STATUS_INVALID_PARAMETER,
                      "null handle-out pointer");
    }

    uint32_t nameVa = 0;
    if (objectAttributes != 0 && !mem.ReadU32BE(objectAttributes + 4, &nameVa))
    {
        return Refuse(g_refMutant, "NtCreateMutant", STATUS_INVALID_PARAMETER,
                      "object attributes unreadable at the supplied VA");
    }
    if (nameVa != 0)
    {
        Note(g_refMutant, "NtCreateMutant", kStatusObjectNameExists,
             ("named create (Name=" + Hex(nameVa) +
              ") served as a PRIVATE object: this host has no named-object "
              "table, so Xenia's X_STATUS_OBJECT_NAME_EXISTS collision cannot "
              "be detected")
             );
    }

    uint32_t handle = 0;
    if (!CreateRegisteredChecked<Mutant>(&handle, initialOwner != 0))
    {
        return Refuse(g_refMutant, "NtCreateMutant", STATUS_NO_MEMORY,
                      "Mutant allocation returned null (honest OOM); NO handle "
                      "was written");
    }

    if (!mem.WriteU32BE(handleOut, handle))
    {

        DestroyKernelObject(handle);
        return Refuse(g_refMutant, "NtCreateMutant", STATUS_INVALID_PARAMETER,
                      "handle-out slot outside the guest window; object destroyed");
    }

    CountOk(g_censusMutant, "NtCreateMutant",
            "handle=" + Hex(handle) + " initialOwner=" + Dec(initialOwner) +
                " dispatcherType=" + Dec(initialOwner ? 3u : 2u));
    return STATUS_SUCCESS;
}

uint32_t NtReleaseMutant(uint32_t mutantHandle, uint32_t unknown)
{
    CountCall(g_censusMutantRelease);
    (void)unknown;

    Mutant* m = ResolveTyped<Mutant>(mutantHandle);
    if (m == nullptr)
    {
        return Refuse(g_refMutantRelease, "NtReleaseMutant", STATUS_INVALID_HANDLE,
                      "handle is not a live Mutant in the identity map");
    }
    if (!m->IsValid())
    {
        return Refuse(g_refMutantRelease, "NtReleaseMutant", STATUS_INVALID_HANDLE,
                      "object header is invalidated (already destroyed)");
    }

    if (!m->Release(Mutant::CurrentThreadToken()))
    {
        return Refuse(g_refMutantRelease, "NtReleaseMutant", kStatusMutantNotOwned,
                      "the calling thread owns no count on this mutant - the "
                      "reference's X_STATUS_MUTANT_NOT_OWNED; the guest's wrapper "
                      "treats a negative status as fatal");
    }

    CountOk(g_censusMutantRelease, "NtReleaseMutant",
            "handle=" + Hex(mutantHandle) + " released one count");
    return STATUS_SUCCESS;
}

uint32_t NtCreateTimer(uint32_t handleOut, uint32_t objectAttributes,
                       uint32_t timerType)
{
    CountCall(g_censusTimer);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();

    if (handleOut == 0)
    {
        return Refuse(g_refTimer, "NtCreateTimer", STATUS_INVALID_PARAMETER,
                      "null handle-out pointer");
    }
    if (timerType > 1)
    {
        return Refuse(g_refTimer, "NtCreateTimer", STATUS_INVALID_PARAMETER,
                      "timer_type must be 0 (Notification) or 1 (Synchronization)");
    }

    uint32_t nameVa = 0;
    if (objectAttributes != 0 && !mem.ReadU32BE(objectAttributes + 4, &nameVa))
    {
        return Refuse(g_refTimer, "NtCreateTimer", STATUS_INVALID_PARAMETER,
                      "object attributes unreadable at the supplied VA");
    }
    if (nameVa != 0)
    {
        Note(g_refTimer, "NtCreateTimer", kStatusObjectNameExists,
             ("named create (Name=" + Hex(nameVa) +
              ") served as a PRIVATE object: no named-object table on this host")
             );
    }

    uint32_t handle = 0;
    if (!CreateRegisteredChecked<TimerObject>(&handle, timerType))
    {
        return Refuse(g_refTimer, "NtCreateTimer", STATUS_NO_MEMORY,
                      "TimerObject allocation returned null; NO handle written");
    }
    if (!mem.WriteU32BE(handleOut, handle))
    {
        DestroyKernelObject(handle);
        return Refuse(g_refTimer, "NtCreateTimer", STATUS_INVALID_PARAMETER,
                      "handle-out slot outside the guest window; object destroyed");
    }

    CountOk(g_censusTimer, "NtCreateTimer",
            "handle=" + Hex(handle) + " type=" + Dec(timerType) +
                " (armable only once NtSetTimerEx stops refusing)");
    return STATUS_SUCCESS;
}

uint32_t NtSetTimerEx(uint32_t timerHandle, uint32_t dueTimePtr, uint32_t routine,
                      uint32_t unkOne, uint32_t routineArg, uint32_t resume,
                      uint32_t periodMs, uint32_t unkZero)
{
    CountCall(g_censusTimer);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();

    uint64_t dueTime = 0;
    if (dueTimePtr == 0 || !mem.ReadU64BE(dueTimePtr, &dueTime))
    {
        return Refuse(g_refSetTimerEx, "NtSetTimerEx", kStatusNotImplemented,
                      "due-time pointer unreadable; nothing armed, and the refusal "
                      "is the same one the missing APC path forces");
    }

    if (unkOne != 1 || unkZero != 0)
    {
        Note(g_refSetTimerEx, "NtSetTimerEx", kStatusNotImplemented,
             ("unk_one=" + Dec(unkOne) + " (Xenia asserts 1) unk_zero=" +
              Dec(unkZero) + " (Xenia asserts 0) - the shape differs from the "
              "reference")
             );
    }

    TimerObject* t = ResolveTyped<TimerObject>(timerHandle);

    g_refSetTimerEx.attempt.fetch_add(1, std::memory_order_relaxed);
    const uint64_t o = g_refSetTimerEx.outcome.fetch_add(1, std::memory_order_relaxed) + 1;
    if (o <= 20 || (o % 200) == 0)
    {
        MCLA_LOG_WARN(
            "KOBJPORT-REFUSE #{} fn=NtSetTimerEx status={} "
            "why=\"expiry delivery needs XThread::EnqueueApc (xtimer.cc:79-81) and "
            "this host has NO APC queue (measured: zero hits in src/), so arming "
            "would be a timer that never fires; NOTHING WAS ARMED and the timer is "
            "still in state 0\" handle={} liveTimer={} dueTime={} periodMs={} "
            "routine={} routineArg={} resume={} lr={}",
            o, Hex(kStatusNotImplemented), Hex(timerHandle), t != nullptr,
            static_cast<uint64_t>(dueTime), periodMs, Hex(routine),
            Hex(routineArg), Dec(resume), Hex(GuestLr()));
    }
    return kStatusNotImplemented;
}

uint32_t NtCancelTimer(uint32_t timerHandle, uint32_t currentStateOut)
{
    CountCall(g_censusCancelTimer);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();

    uint32_t result = STATUS_SUCCESS;
    TimerObject* t = ResolveTyped<TimerObject>(timerHandle);
    if (t != nullptr && t->IsValid())
    {
        result = t->Cancel() ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
        CountOk(g_censusCancelTimer, "NtCancelTimer",
                "handle=" + Hex(timerHandle) +
                    " cancelled (it was not armed: NtSetTimerEx refuses to arm)");
    }
    else
    {
        result = Refuse(g_refCancelTimer, "NtCancelTimer", STATUS_INVALID_HANDLE,
                        "handle is not a live Timer in the identity map");
    }

    if (currentStateOut != 0 && !mem.WriteU32BE(currentStateOut, 0))
    {

        Note(g_refCancelTimer, "NtCancelTimer", result,
             ("current-state slot " + Hex(currentStateOut) +
              " is outside the guest window; the CANCEL DID HAPPEN, only the "
              "report was lost")
             );
    }

    return result;
}

constexpr uint32_t kIoctlDiskGetDriveGeometry = 0x00070000u;
constexpr uint32_t kIoctlDiskGetPartitionInfo = 0x00074004u;
constexpr uint32_t kIoctlScsiPassThrough = 0x00024400u;

constexpr uint32_t kGeometryReplyBytes = 8;

constexpr uint32_t kConsoleBytesPerSector = 512u;

constexpr uint32_t kConsoleVolumeSectors = 0u;

uint32_t NtDeviceIoControlFile(uint32_t handle, uint32_t event, uint32_t apcRoutine,
                               uint32_t apcContext, uint32_t ioStatusBlock,
                               uint32_t ioControlCode, uint32_t inputBuffer,
                               uint32_t inputBufferLength, uint32_t outputBuffer,
                               uint32_t outputBufferLength)
{
    (void)apcRoutine;
    (void)apcContext;
    (void)inputBuffer;
    (void)inputBufferLength;
    (void)event;
    uint64_t hostDeviceBytes = 0;
    const bool hostDevice = McHostRawDeviceLength(handle, &hostDeviceBytes);

    if (ioControlCode == kIoctlDiskGetDriveGeometry)
    {
        EnterIoctl(g_ioctlGeometry, ioControlCode);

        if (outputBuffer == 0 || outputBufferLength < kGeometryReplyBytes)
        {
            const uint32_t tooSmall = Refuse(
                g_refIoControl, "NtDeviceIoControlFile", kStatusBufferTooSmall,
                "IOCTL 0x00070000 GET_DRIVE_GEOMETRY needs a non-NULL 8-byte reply "
                "buffer (xboxkrnl_io.cc:690-693); the caller offered out=" +
                    Hex(outputBuffer) + " out_len=" + Dec(outputBufferLength));
            WriteIoStatus(ioStatusBlock, tooSmall, 0);
            return tooSmall;
        }

        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();

        const uint32_t sectors =
            hostDevice ? static_cast<uint32_t>(hostDeviceBytes / kConsoleBytesPerSector)
                       : kConsoleVolumeSectors;
        const bool wrote = mem.WriteU32BE(outputBuffer, sectors) &&
                           mem.WriteU32BE(outputBuffer + 4, kConsoleBytesPerSector);
        if (!wrote)
        {

            const uint32_t undeliverable = Refuse(
                g_refIoControl, "NtDeviceIoControlFile", kStatusNoSuchDevice,
                "IOCTL 0x00070000 GET_DRIVE_GEOMETRY ANSWERED, but the caller's "
                "reply buffer at " +
                    Hex(outputBuffer) +
                    " is outside the guest window; NOTHING WAS WRITTEN");
            WriteIoStatus(ioStatusBlock, undeliverable, 0);
            return undeliverable;
        }

        WriteIoStatus(ioStatusBlock, 0, kGeometryReplyBytes);

        ReportIoctlOk(g_ioctlGeometry, ioControlCode,
                      std::string("GET_DRIVE_GEOMETRY total_sectors=") +
                          (hostDevice ? Dec(sectors) + "(F-949 host cache file)"
                                      : "0(CAPACITY-UNVERIFIED,read-by-nobody)") +
                          " bytes_per_sector=512 reply_bytes=8 out=" +
                          Hex(outputBuffer) + " out_len=" +
                          Dec(outputBufferLength));
        return 0;
    }

    if (ioControlCode == kIoctlDiskGetPartitionInfo && hostDevice)
    {
        EnterIoctl(g_ioctlPartition, ioControlCode);
        auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
        uint32_t status = 0;
        if (outputBuffer == 0 || outputBufferLength < 16)
            status = kStatusBufferTooSmall;
        else if (!mem.WriteU64BE(outputBuffer, 0) ||
                 !mem.WriteU64BE(outputBuffer + 8, hostDeviceBytes))
            status = kStatusNoSuchDevice;
        WriteIoStatus(ioStatusBlock, status, status == 0 ? 16u : 0u);
        static std::atomic<uint32_t> s_partInfo{0};
        const uint32_t n = s_partInfo.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 32 || (n % 500) == 0)
            MCLA_LOG_WARN("CACHE-PART-INFO #{} h=0x{:08X} offset=0 length={:#x} "
                          "out=0x{:08X} out_len={} -> status=0x{:08X} lr=0x{:08X}",
                          n, handle, hostDeviceBytes, outputBuffer,
                          outputBufferLength, status,
                          static_cast<uint32_t>(g_ppcContext ? g_ppcContext->lr : 0));
        return status;
    }
    if (ioControlCode == kIoctlDiskGetPartitionInfo)
    {
        EnterIoctl(g_ioctlPartition, ioControlCode);
        const uint32_t status = Refuse(
            g_refIoctlPartition, "NtDeviceIoControlFile", kStatusNoSuchDevice,
            "IOCTL 0x00074004 GET_PARTITION_INFO: the title reads the partition "
            "LENGTH (reply+8, ppc_recomp.82.cpp:10853-10854) and rejects a volume "
            "shorter than one 4 KiB chunk with 0xC000007F (:10906-10916). A "
            "partition LENGTH is a property of ONE volume; no source in "
            ".research/** establishes the console's utility/cache capacity, and "
            "Xenia's hardcoded 0xFF000 (xboxkrnl_io.cc:702) is a size for a disk "
            "that does not exist. NOT FABRICATED, NOT ANSWERED");
        WriteIoStatus(ioStatusBlock, status, 0);
        return status;
    }

    if (ioControlCode == kIoctlScsiPassThrough)
    {
        EnterIoctl(g_ioctlScsiPassThrough, ioControlCode);
        const uint32_t status = Refuse(
            g_refIoctlScsiPassThrough, "NtDeviceIoControlFile", kStatusNotSupported,
            "IOCTL 0x00024400 IOCTL_SCSI_PASS_THROUGH (device 2 = CD_ROM, "
            "function 0x100, METHOD_BUFFERED, FILE_READ_DATA): a SCSI CDB for a "
            "physical optical drive, and this host has no drive to pass it to; the "
            "title's only read of the 4-byte reply tests bit 28 of it as a "
            "real-disc decision (ppc_recomp.81.cpp:3529-3536). ASYNC at its only "
            "call site (STATUS_PENDING test :3497-3498, then a park on the event "
            ":3501-3511), so it is refused NOT_SUPPORTED and never PENDING");
        WriteIoStatus(ioStatusBlock, status, 0);
        return status;
    }

    return RefuseUnknownIoctl(ioControlCode, ioStatusBlock);
}

uint32_t IoDismountVolume(uint32_t unknown0, uint32_t unknown1)
{
    (void)unknown0;
    (void)unknown1;
    return Refuse(g_refDismount, "IoDismountVolume", kStatusNotImplemented,
                  "NO REFERENCE EXISTS (0 hits for IoDismountVolume in the whole "
                  "Xenia kernel tree) and the call is DESTRUCTIVE: the guest "
                  "discards r3 and immediately ObDereferenceObject's the same "
                  "handle (ppc_recomp.80.cpp:11599-11606), so a success would claim "
                  "a live volume was torn down. NOTHING WAS UNMOUNTED");
}

uint32_t IoDismountVolumeByFileHandle(uint32_t fileHandle, uint32_t unknown1)
{
    (void)unknown1;
    static std::atomic<uint64_t> s_dismountOk{0};
    const uint64_t n = s_dismountOk.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (n % 200) == 0)
    {
        MCLA_LOG_INFO("DISMOUNT-OK #{} fn=IoDismountVolumeByFileHandle handle={} "
                      "lr={}",
                      n, Hex(fileHandle), Hex(GuestLr()));
    }
    return 0;
}

int32_t XkSnprintf(void* buffer, int32_t bufferCount, const void* format)
{
    CountCall(g_censusFormat);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t bufferVa = buffer ? mem.MapVirtual(buffer) : 0;
    const uint32_t formatVa = format ? mem.MapVirtual(format) : 0;

    if (bufferVa == 0 || bufferCount <= 0 || formatVa == 0)
    {
        return RefuseFormatAs("__snprintf",
                              "null buffer, non-positive count, or null format "
                              "(the reference returns -1 here too)");
    }

    GuestFormatData data(formatVa);

    GuestStackArgs args(3, mcla::kernel::g_memory.base);
    const int32_t produced = FormatCore(data, args, false);

    int32_t result;
    if (produced < 0)
    {

        if (!mem.WriteU8(bufferVa, 0))
        {
            return RefuseFormatAs("__snprintf",
                                  "could not write the safety terminator after a "
                                  "format error");
        }
        result = produced;
    }
    else
    {
        result = TailBuffer(bufferVa, bufferCount, data.str());
        if (result > bufferCount)
        {
            result = -1;
        }
    }

    CountOk(g_censusFormat, "__snprintf",
            "produced=" + std::to_string(produced) +
                " returned=" + std::to_string(result) +
                " bufferCount=" + std::to_string(bufferCount));
    return result;
}

int32_t XkVsnprintf(void* buffer, int32_t bufferCount, const void* format,
                    uint32_t argList)
{
    CountCall(g_censusFormat);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t bufferVa = buffer ? mem.MapVirtual(buffer) : 0;
    const uint32_t formatVa = format ? mem.MapVirtual(format) : 0;

    if (bufferVa == 0 || bufferCount <= 0 || formatVa == 0)
    {
        return RefuseFormatAs("__vsnprintf",
                              "null buffer, non-positive count, or null format "
                              "(the reference returns -1 here too)");
    }

    GuestFormatData data(formatVa);
    GuestArrayArgs args(argList);
    const int32_t produced = FormatCore(data, args, false);

    int32_t result;
    if (produced < 0)
    {
        if (!mem.WriteU8(bufferVa, 0))
        {
            return RefuseFormatAs("__vsnprintf",
                                  "could not write the safety terminator after a "
                                  "format error");
        }
        result = produced;
    }
    else
    {

        result = TailBuffer(bufferVa, bufferCount, data.str());
    }

    CountOk(g_censusFormat, "__vsnprintf",
            "produced=" + std::to_string(produced) +
                " returned=" + std::to_string(result) + " vaList=" + Hex(argList));
    return result;
}

int32_t XkSprintf(void* buffer, const void* format)
{
    CountCall(g_censusFormat);
    auto& mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t bufferVa = buffer ? mem.MapVirtual(buffer) : 0;
    const uint32_t formatVa = format ? mem.MapVirtual(format) : 0;

    if (bufferVa == 0 || formatVa == 0)
    {
        return RefuseFormatAs("sprintf",
                              "null buffer or null format (the reference returns "
                              "-1 here too)");
    }

    GuestFormatData data(formatVa);

    GuestStackArgs args(2, mcla::kernel::g_memory.base);
    const int32_t produced = FormatCore(data, args, false);

    int32_t result;
    if (produced <= 0)
    {
        if (!mem.WriteU8(bufferVa, 0))
        {
            return RefuseFormatAs("sprintf", "could not write the empty-result terminator");
        }
        result = produced;
    }
    else
    {
        const std::string& text = data.str();
        if (!mem.WriteBytes(bufferVa, text.c_str(), static_cast<uint32_t>(produced)))
        {
            result = RefuseFormat("destination write failed");
        }
        else if (!mem.WriteU8(bufferVa + static_cast<uint32_t>(produced), 0))
        {
            result = RefuseFormat("terminator write failed");
        }
        else
        {
            result = produced;
        }
    }

    CountOk(g_censusFormat, "sprintf",
            "produced=" + std::to_string(produced) +
                " returned=" + std::to_string(result));
    return result;
}

}

GUEST_FUNCTION_HOOK(__imp__XMsgCancelIORequest, ::kobjport::XMsgCancelIORequest);
GUEST_FUNCTION_HOOK(__imp__KeTryToAcquireSpinLockAtRaisedIrql,
                    ::kobjport::KeTryToAcquireSpinLockAtRaisedIrql);
GUEST_FUNCTION_HOOK(__imp__KeSetDisableBoostThread, ::kobjport::KeSetDisableBoostThread);
GUEST_FUNCTION_HOOK(__imp__NtCreateMutant, ::kobjport::NtCreateMutant);
GUEST_FUNCTION_HOOK(__imp__NtReleaseMutant, ::kobjport::NtReleaseMutant);
GUEST_FUNCTION_HOOK(__imp__NtCreateTimer, ::kobjport::NtCreateTimer);
GUEST_FUNCTION_HOOK(__imp__NtSetTimerEx, ::kobjport::NtSetTimerEx);
GUEST_FUNCTION_HOOK(__imp__NtCancelTimer, ::kobjport::NtCancelTimer);
GUEST_FUNCTION_HOOK(__imp__NtDeviceIoControlFile, ::kobjport::NtDeviceIoControlFile);
GUEST_FUNCTION_HOOK(__imp__IoDismountVolume, ::kobjport::IoDismountVolume);
GUEST_FUNCTION_HOOK(__imp__IoDismountVolumeByFileHandle,
                    ::kobjport::IoDismountVolumeByFileHandle);
GUEST_FUNCTION_HOOK(__imp___snprintf, ::kobjport::XkSnprintf);
GUEST_FUNCTION_HOOK(__imp___vsnprintf, ::kobjport::XkVsnprintf);
GUEST_FUNCTION_HOOK(__imp__sprintf, ::kobjport::XkSprintf);
