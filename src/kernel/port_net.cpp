#include <stdafx.h>
#include <cpu/ppc_context.h>
#include "function.h"
#include "memory.h"
#include "guest_thread.h"
#include "port_net.h"
#include "logging.h"
#include <atomic>
#include <cstdint>

namespace {

constexpr uint32_t kWsaENotSock = 0x2736u;

constexpr uint32_t kSocketError = 0xFFFFFFFFu;

constexpr uint32_t kXErrorInvalidParameter = 0x00000057u;
constexpr uint32_t kXErrorNotFound = 0x00000490u;
constexpr uint32_t kXErrorNotLoggedOn = 0x000004DDu;
constexpr uint32_t kXErrorFunctionFailed = 0x0000065Bu;

constexpr uint32_t kXStatusInvalidParameter = 0xC000000Du;

constexpr uint32_t kTebOffset = 0xBB0u;
constexpr uint32_t kTebWin32LastError = 0x160u;

std::atomic<uint32_t> g_lastError{0};

struct NetPortCensus
{
    std::atomic<uint64_t> attempts{0};
    std::atomic<uint64_t> outcomes{0};
};

void NetPortCount(NetPortCensus& census, const char* fn, bool real,
                  uint32_t code) {
    const uint64_t n = census.attempts.fetch_add(1, std::memory_order_relaxed) + 1;
    census.outcomes.fetch_add(1, std::memory_order_relaxed);

    if (n > 8 && (n % 200) != 0)
        return;

    const uint32_t glr = g_ppcContext ? static_cast<uint32_t>(g_ppcContext->lr) : 0u;
    const char* marker = real ? mcla::kernel::netport::kRealMarker
                              : mcla::kernel::netport::kRefuseMarker;
    if (real) {
        MCLA_LOG_WARN(
            "{} #{} fn={} -> real answer from host state: value=0x{:X} "
            "(attempts={} outcomes={}) glr={:08X}",
            marker, n, fn, code,
            census.attempts.load(std::memory_order_relaxed),
            census.outcomes.load(std::memory_order_relaxed), glr);
    } else {
        MCLA_LOG_WARN(
            "{} #{} fn={} code=0x{:X} -> refusing; no socket, no Live session, "
            "no QoS provider, no key store, no console NIC on this host; "
            "nothing fabricated (attempts={} outcomes={}) glr={:08X}",
            marker, n, fn, code,
            census.attempts.load(std::memory_order_relaxed),
            census.outcomes.load(std::memory_order_relaxed), glr);
    }
}

uint32_t NetPortRefuseAs(NetPortCensus& census, const char* fn,
                         uint32_t errorSet, uint32_t ret) {
    mcla::kernel::netport::SetLastError(errorSet);
    GuestThread::SetLastError(errorSet);
    NetPortCount(census, fn, false, errorSet);
    return ret;
}

uint32_t NetPortRefuse(NetPortCensus& census, const char* fn, uint32_t code) {
    return NetPortRefuseAs(census, fn, code, code);
}

uint32_t NetPortRefuseSocket(NetPortCensus& census, const char* fn) {
    return NetPortRefuseAs(census, fn, kWsaENotSock, kSocketError);
}

NetPortCensus g_cWsaGetLastError;
NetPortCensus g_cGetsockname;
NetPortCensus g_cIoctlsocket;
NetPortCensus g_cRecvfrom;
NetPortCensus g_cSendto;
NetPortCensus g_cXNetCleanup;
NetPortCensus g_cXNetConnect;
NetPortCensus g_cXNetGetConnectStatus;
NetPortCensus g_cXNetGetEthernetLinkStatus;
NetPortCensus g_cXNetQosListen;
NetPortCensus g_cXNetQosLookup;
NetPortCensus g_cXNetQosRelease;
NetPortCensus g_cXNetRegisterKey;
NetPortCensus g_cXNetServerToInAddr;
NetPortCensus g_cXNetUnregisterInAddr;
NetPortCensus g_cXNetUnregisterKey;
NetPortCensus g_cXNetXnAddrToInAddr;
NetPortCensus g_cXNetLogonGetTitleID;

}

namespace mcla::kernel::netport {

uint32_t LastError() {
    return g_lastError.load(std::memory_order_relaxed);
}

void SetLastError(uint32_t error) {
    g_lastError.store(error, std::memory_order_relaxed);
}

}

int NetDll_WSAGetLastError() {
    uint32_t tebError = 0;
    bool fromTeb = false;
    if (g_ppcContext) {
        const uint32_t r13 = g_ppcContext->r13.u32;
        const uint64_t cell = static_cast<uint64_t>(r13) + kTebOffset +
                              kTebWin32LastError;
        if (cell <= 0xFFFFFFFFull) {
            fromTeb = mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(
                static_cast<uint32_t>(cell), &tebError);
        }
    }

    const uint32_t value = fromTeb ? tebError : mcla::kernel::netport::LastError();
    NetPortCount(g_cWsaGetLastError, "WSAGetLastError", true, value);
    return static_cast<int>(value);
}

uint32_t NetDll_getsockname(uint32_t dllSelector, uint32_t s, void* name,
                            int* namelen) {
    (void)dllSelector; (void)s; (void)name; (void)namelen;
    return NetPortRefuseSocket(g_cGetsockname, "getsockname");
}

uint32_t NetDll_ioctlsocket(uint32_t dllSelector, uint32_t s, int cmd,
                            void* argPtr) {
    (void)dllSelector; (void)s; (void)cmd; (void)argPtr;
    return NetPortRefuseSocket(g_cIoctlsocket, "ioctlsocket");
}

uint32_t NetDll_recvfrom(uint32_t dllSelector, uint32_t s, void* buf, int len,
                         int flags, void* from, int* fromlen) {
    (void)dllSelector; (void)s; (void)buf; (void)len;
    (void)flags; (void)from; (void)fromlen;
    return NetPortRefuseSocket(g_cRecvfrom, "recvfrom");
}

uint32_t NetDll_sendto(uint32_t dllSelector, uint32_t s, const void* buf, int len,
                       int flags, const void* to, int tolen) {
    (void)dllSelector; (void)s; (void)buf; (void)len;
    (void)flags; (void)to; (void)tolen;
    return NetPortRefuseSocket(g_cSendto, "sendto");
}

uint32_t NetDll_XNetCleanup(uint32_t dllSelector) {
    (void)dllSelector;
    return NetPortRefuse(g_cXNetCleanup, "XNetCleanup", kXErrorFunctionFailed);
}

uint32_t NetDll_XNetConnect(uint32_t dllSelector, void* xnAddr) {
    (void)dllSelector; (void)xnAddr;
    return NetPortRefuse(g_cXNetConnect, "XNetConnect", kXErrorNotLoggedOn);
}

uint32_t NetDll_XNetGetConnectStatus(uint32_t dllSelector, void* xnAddr) {
    (void)dllSelector; (void)xnAddr;
    return NetPortRefuse(g_cXNetGetConnectStatus, "XNetGetConnectStatus",
                         kXErrorNotLoggedOn);
}

uint32_t NetDll_XNetGetEthernetLinkStatus(uint32_t dllSelector) {
    (void)dllSelector;

    return NetPortRefuse(g_cXNetGetEthernetLinkStatus,
                         "XNetGetEthernetLinkStatus", 0u);
}

uint32_t NetDll_XNetQosListen(uint32_t dllSelector, void* id, void* data,
                              uint32_t dataSize, uint32_t r7, uint32_t flags) {
    (void)dllSelector; (void)id; (void)data;
    (void)dataSize; (void)r7; (void)flags;
    return NetPortRefuse(g_cXNetQosListen, "XNetQosListen",
                         kXErrorFunctionFailed);
}

uint32_t NetDll_XNetQosLookup(uint32_t dllSelector, void* xnAddr,
                              uint32_t qosFlags, void* probe, uint32_t arg5,
                              uint32_t arg6, uint32_t arg7, uint32_t arg8) {
    (void)dllSelector; (void)xnAddr; (void)qosFlags; (void)probe;
    (void)arg5; (void)arg6; (void)arg7; (void)arg8;
    return NetPortRefuse(g_cXNetQosLookup, "XNetQosLookup",
                         kXErrorFunctionFailed);
}

uint32_t NetDll_XNetQosRelease(uint32_t dllSelector, void* qos) {
    (void)dllSelector;
    if (qos == nullptr) {

        NetPortCount(g_cXNetQosRelease, "XNetQosRelease[NULL]", true,
                     kXStatusInvalidParameter);
        mcla::kernel::netport::SetLastError(kXStatusInvalidParameter);
        GuestThread::SetLastError(kXStatusInvalidParameter);
        return kXStatusInvalidParameter;
    }
    return NetPortRefuse(g_cXNetQosRelease, "XNetQosRelease",
                         kXErrorNotFound);
}

uint32_t NetDll_XNetRegisterKey(uint32_t dllSelector, uint32_t keyType,
                                void* key, uint32_t keyLen) {
    (void)dllSelector; (void)keyType; (void)key; (void)keyLen;
    return NetPortRefuse(g_cXNetRegisterKey, "XNetRegisterKey",
                         kXErrorFunctionFailed);
}

uint32_t NetDll_XNetUnregisterKey(uint32_t dllSelector, uint32_t keyType) {
    (void)dllSelector; (void)keyType;
    return NetPortRefuse(g_cXNetUnregisterKey, "XNetUnregisterKey",
                         kXErrorNotFound);
}

uint32_t NetDll_XNetServerToInAddr(uint32_t dllSelector, void* xnAddr,
                                   void* inAddr, void* xnkid) {
    (void)dllSelector; (void)xnAddr; (void)inAddr; (void)xnkid;
    return NetPortRefuse(g_cXNetServerToInAddr, "XNetServerToInAddr",
                         kXErrorNotFound);
}

uint32_t NetDll_XNetUnregisterInAddr(uint32_t dllSelector, void* inAddr) {
    (void)dllSelector; (void)inAddr;
    return NetPortRefuse(g_cXNetUnregisterInAddr, "XNetUnregisterInAddr",
                         kXErrorNotFound);
}

uint32_t NetDll_XNetXnAddrToInAddr(uint32_t dllSelector, void* xnAddr,
                                   void* xnkid, void* inAddr) {
    (void)dllSelector; (void)xnAddr; (void)xnkid; (void)inAddr;
    return NetPortRefuse(g_cXNetXnAddrToInAddr, "XNetXnAddrToInAddr", 1u);
}

uint32_t XNetLogonGetTitleID(uint32_t userIndex) {

    return NetPortRefuse(g_cXNetLogonGetTitleID, "XNetLogonGetTitleID", 0u);
}

GUEST_FUNCTION_HOOK(__imp__NetDll_WSAGetLastError, NetDll_WSAGetLastError);
GUEST_FUNCTION_HOOK(__imp__NetDll_getsockname, NetDll_getsockname);
GUEST_FUNCTION_HOOK(__imp__NetDll_ioctlsocket, NetDll_ioctlsocket);
GUEST_FUNCTION_HOOK(__imp__NetDll_recvfrom, NetDll_recvfrom);
GUEST_FUNCTION_HOOK(__imp__NetDll_sendto, NetDll_sendto);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetCleanup, NetDll_XNetCleanup);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetConnect, NetDll_XNetConnect);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetGetConnectStatus, NetDll_XNetGetConnectStatus);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetGetEthernetLinkStatus, NetDll_XNetGetEthernetLinkStatus);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetQosListen, NetDll_XNetQosListen);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetQosLookup, NetDll_XNetQosLookup);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetQosRelease, NetDll_XNetQosRelease);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetRegisterKey, NetDll_XNetRegisterKey);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetServerToInAddr, NetDll_XNetServerToInAddr);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetUnregisterInAddr, NetDll_XNetUnregisterInAddr);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetUnregisterKey, NetDll_XNetUnregisterKey);
GUEST_FUNCTION_HOOK(__imp__NetDll_XNetXnAddrToInAddr, NetDll_XNetXnAddrToInAddr);
GUEST_FUNCTION_HOOK(__imp__XNetLogonGetTitleID, XNetLogonGetTitleID);
