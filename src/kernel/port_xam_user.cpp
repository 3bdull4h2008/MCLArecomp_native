#include <stdafx.h>

#include <cpu/ppc_context.h>

#include "function.h"
#include "memory.h"
#include "xbox.h"
#include "port_xam_user.h"
#include "logging.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using mcla::kernel::GuestMemoryHeap;

uint32_t XamUserGetSigninInfo(uint32_t userIndex, uint32_t flags,
                              XUSER_SIGNIN_INFO* info);

namespace {

using namespace mcla::port_xam_user;

inline uint32_t Glr() {
  if (const PPCContext* pc = GetPPCContext())
    return static_cast<uint32_t>(pc->lr);
  return 0u;
}

enum Fn : size_t {
  kXamAlloc = 0,
  kXamFree,
  kXamCreateEnumeratorHandle,
  kXamGetPrivateEnumStructureFromHandle,
  kXamUserCreateAchievementEnumerator,
  kXamUserCreateStatsEnumerator,
  kXamTaskCloseHandle,
  kXamTaskSchedule,
  kXamTaskShouldExit,
  kXamLoaderGetLaunchData,
  kXamLoaderGetLaunchDataSize,
  kXamLoaderSetLaunchData,
  kXamParseGamerTileKey,
  kXamReadTileToTexture,
  kXamWriteGamerTile,
  kXamShowAchievementsUI,
  kXamShowFriendsUI,
  kXamShowPlayerReviewUI,
  kXamShowMarketplaceUI,
  kXamShowGamerCardUIForXUID,
  kXamUserAreUsersFriends,
  kXamUserCheckPrivilege,
  kXamUserGetName,
  kXamUserGetXUID,
  kFnCount
};

const char* const kFnName[kFnCount] = {
    "XamAlloc",
    "XamFree",
    "XamCreateEnumeratorHandle",
    "XamGetPrivateEnumStructureFromHandle",
    "XamUserCreateAchievementEnumerator",
    "XamUserCreateStatsEnumerator",
    "XamTaskCloseHandle",
    "XamTaskSchedule",
    "XamTaskShouldExit",
    "XamLoaderGetLaunchData",
    "XamLoaderGetLaunchDataSize",
    "XamLoaderSetLaunchData",
    "XamParseGamerTileKey",
    "XamReadTileToTexture",
    "XamWriteGamerTile",
    "XamShowAchievementsUI",
    "XamShowFriendsUI",
    "XamShowPlayerReviewUI",
    "XamShowMarketplaceUI",
    "XamShowGamerCardUIForXUID",
    "XamUserAreUsersFriends",
    "XamUserCheckPrivilege",
    "XamUserGetName",
    "XamUserGetXUID",
};

struct Counters {
  std::atomic<uint64_t> attempts{0};
  std::atomic<uint64_t> refusals{0};
};
Counters g_counters[kFnCount];

uint32_t Refuse(Fn fn, uint32_t code, const char* why, uint32_t detail) {
  const uint64_t n = g_counters[fn].attempts.fetch_add(
                         1, std::memory_order_relaxed) +
                     1;
  const uint64_t r = g_counters[fn].refusals.fetch_add(
                         1, std::memory_order_relaxed) +
                     1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN(
        "XAMPORT-REFUSE #{:04} fn={} code=0x{:08X} arg={:08X} attempts={} "
        "refusals={} -- {} glr={:08X}",
        n, kFnName[fn], code, detail, n, r, why, Glr());
  }
  return code;
}

uint32_t Real(Fn fn, uint32_t code, const char* what, uint32_t detail) {
  const uint64_t n = g_counters[fn].attempts.fetch_add(
                         1, std::memory_order_relaxed) +
                     1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_INFO("XAMPORT-REAL-OK #{:04} fn={} code=0x{:08X} arg={:08X} -- {} "
                  "glr={:08X}",
                  n, kFnName[fn], code, detail, what, Glr());
  }
  return code;
}

bool PutU32(uint32_t va, uint32_t value) {
  if (va == 0 || !GuestMemoryHeap::Instance().IsValid(va, 4))
    return false;
  return GuestMemoryHeap::Instance().WriteU32BE(va, value);
}

bool PutU64(uint32_t va, uint64_t value) {
  if (va == 0 || !GuestMemoryHeap::Instance().IsValid(va, 8))
    return false;
  return GuestMemoryHeap::Instance().WriteU64BE(va, value);
}

bool PutBytes(uint32_t va, const void* src, uint32_t size) {
  if (va == 0 || size == 0)
    return false;
  if (!GuestMemoryHeap::Instance().IsValid(va, size))
    return false;
  return GuestMemoryHeap::Instance().WriteBytes(va, src, size);
}

std::mutex g_allocMutex;
std::unordered_map<uint32_t, uint32_t> g_allocLive;
std::atomic<uint64_t> g_allocCalls{0};
std::atomic<uint64_t> g_freeCalls{0};
std::atomic<uint64_t> g_allocLiveCount{0};

std::mutex g_launchDataMutex;
std::vector<uint8_t> g_launchData;
bool g_launchDataPresent = false;
std::atomic<uint64_t> g_launchDataSets{0};

}

uint32_t XamAlloc(uint32_t unk, uint32_t size, uint32_t outPtr) {
  if (outPtr == 0 || !GuestMemoryHeap::Instance().IsValid(outPtr, 4)) {
    return Refuse(kXamAlloc, kXErrorInvalidParameter,
                  "out-pointer is not a valid guest dword; nothing written",
                  outPtr);
  }
  if (unk != 0) {
    return Refuse(kXamAlloc, kXErrorInvalidParameter,
                  "first argument is not 0; the reference asserts this and this "
                  "port refuses instead of asserting on a guest value",
                  unk);
  }
  if (size == 0) {
    return Refuse(kXamAlloc, kXStatusNoMemory,
                  "zero-size allocation refused: no block, no pointer written",
                  size);
  }

  const uint32_t want = (size + 7u) & ~7u;
  const uint32_t va = GuestMemoryHeap::Instance().Alloc(want, 8);
  if (va == 0) {
    return Refuse(kXamAlloc, kXStatusNoMemory,
                  "the arena returned 0; out-pointer left untouched", size);
  }
  {
    std::lock_guard<std::mutex> lock(g_allocMutex);
    g_allocLive[va] = want;
  }
  g_allocLiveCount.fetch_add(1, std::memory_order_relaxed);
  const uint64_t n = g_allocCalls.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!PutU32(outPtr, va)) {

    {
      std::lock_guard<std::mutex> lock(g_allocMutex);
      g_allocLive.erase(va);
    }
    GuestMemoryHeap::Instance().Free(va, want);
    g_allocLiveCount.fetch_sub(1, std::memory_order_relaxed);
    return Refuse(kXamAlloc, kXErrorInvalidParameter,
                  "out-pointer rejected at write time; block released again",
                  va);
  }
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_INFO("XAMPORT-REAL-OK XamAlloc #{:04} va={:08X} size={} "
                  "live={} glr={:08X}",
                  n, va, want,
                  g_allocLiveCount.load(std::memory_order_relaxed), Glr());
  }
  return Real(kXamAlloc, kXErrorSuccess, "real arena allocation", va);
}

uint32_t XamFree(uint32_t ptr) {
  if (ptr == 0) {
    return Refuse(kXamFree, kXErrorInvalidHandle,
                  "null pointer; nothing freed", 0);
  }
  uint32_t want = 0;
  {
    std::lock_guard<std::mutex> lock(g_allocMutex);
    auto it = g_allocLive.find(ptr);
    if (it == g_allocLive.end()) {
      return Refuse(kXamFree, kXErrorInvalidHandle,
                    "pointer was not handed out by XamAlloc; refused rather "
                    "than released, because GuestMemoryHeap::Free "
                    "(memory.cpp:346) would free whatever the guest named",
                    ptr);
    }
    want = it->second;
    g_allocLive.erase(it);
  }
  GuestMemoryHeap::Instance().Free(ptr, want);
  g_allocLiveCount.fetch_sub(1, std::memory_order_relaxed);
  const uint64_t n = g_freeCalls.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_INFO("XAMPORT-REAL-OK XamFree #{:04} va={:08X} size={} live={} "
                  "glr={:08X}",
                  n, ptr, want, g_allocLiveCount.load(std::memory_order_relaxed),
                  Glr());
  }
  return Real(kXamFree, kXErrorSuccess, "released a block this port allocated",
              ptr);
}

uint32_t XamTaskShouldExit(uint32_t r3) {
  (void)r3;
  return Real(kXamTaskShouldExit, 0u,
              "no exit has ever been requested for any task on this host, so "
              "the truthful answer is 0 (xam_task.cc:72)",
              r3);
}

uint32_t XamLoaderSetLaunchData(uint32_t data, uint32_t size) {
  std::vector<uint8_t> blob;
  if (size != 0) {
    if (data == 0 || !GuestMemoryHeap::Instance().IsValid(data, size)) {
      return Refuse(kXamLoaderSetLaunchData, kXErrorInvalidParameter,
                    "source range is not wholly valid; store left unchanged",
                    data);
    }
    blob.resize(size);
    if (!GuestMemoryHeap::Instance().ReadBytes(data, blob.data(), size)) {
      return Refuse(kXamLoaderSetLaunchData, kXErrorInvalidParameter,
                    "source range could not be read; store left unchanged", data);
    }
  }
  {
    std::lock_guard<std::mutex> lock(g_launchDataMutex);
    g_launchData.swap(blob);
    g_launchDataPresent = (size != 0);
  }
  const uint64_t n = g_launchDataSets.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_INFO("XAMPORT-REAL-OK XamLoaderSetLaunchData #{:04} size={} "
                  "present={} glr={:08X}",
                  n, size, size != 0 ? 1 : 0, Glr());
  }
  return Real(kXamLoaderSetLaunchData, 0u,
              "stored exactly the bytes the title supplied; nothing invented",
              size);
}

uint32_t XamLoaderGetLaunchDataSize(uint32_t sizePtr) {
  if (sizePtr == 0 || !GuestMemoryHeap::Instance().IsValid(sizePtr, 4)) {
    return Refuse(kXamLoaderGetLaunchDataSize, kXErrorInvalidParameter,
                  "size out-pointer is not a valid guest dword; nothing written",
                  sizePtr);
  }
  bool present = false;
  uint32_t size = 0;
  {
    std::lock_guard<std::mutex> lock(g_launchDataMutex);
    present = g_launchDataPresent;
    size = static_cast<uint32_t>(g_launchData.size());
  }
  if (!present) {

    if (!PutU32(sizePtr, 0)) {
      return Refuse(kXamLoaderGetLaunchDataSize, kXErrorInvalidParameter,
                    "size out-pointer rejected at write time", sizePtr);
    }
    return Refuse(kXamLoaderGetLaunchDataSize, kXErrorNotFound,
                  "no launch data has ever been set on this host (no dashboard, "
                  "no command line, no second title); wrote the truthful 0 per "
                  "xam_info.cc:265",
                  size);
  }
  if (!PutU32(sizePtr, size)) {
    return Refuse(kXamLoaderGetLaunchDataSize, kXErrorInvalidParameter,
                  "size out-pointer rejected at write time", sizePtr);
  }
  return Real(kXamLoaderGetLaunchDataSize, kXErrorSuccess,
              "reported the size the title itself stored", size);
}

uint32_t XamLoaderGetLaunchData(uint32_t bufferPtr, uint32_t bufferSize) {
  std::vector<uint8_t> blob;
  {
    std::lock_guard<std::mutex> lock(g_launchDataMutex);
    if (!g_launchDataPresent) {
      return Refuse(kXamLoaderGetLaunchData, kXErrorNotFound,
                    "no launch data has ever been set on this host; 0 bytes "
                    "written (xam_info.cc:278-280)",
                    bufferPtr);
    }
    blob = g_launchData;
  }
  const uint32_t copy =
      blob.size() < bufferSize ? static_cast<uint32_t>(blob.size()) : bufferSize;
  if (copy != 0 && !PutBytes(bufferPtr, blob.data(), copy)) {
    return Refuse(kXamLoaderGetLaunchData, kXErrorInvalidParameter,
                  "caller buffer is not wholly valid; refused rather than "
                  "partially written",
                  bufferPtr);
  }
  return Real(kXamLoaderGetLaunchData, kXErrorSuccess,
              "copied back only what the title itself stored", copy);
}

uint32_t XamUserGetName(uint32_t userIndex, uint32_t buffer,
                        uint32_t bufferLen) {
  if (userIndex >= 4) {
    return Refuse(kXamUserGetName, kXEInvalidArg,
                  "slot >= 4 is X_E_INVALIDARG per xam_user.cc:107-109", userIndex);
  }
  if (bufferLen == 0) {
    return Refuse(kXamUserGetName, kXEInvalidArg,
                  "zero-length buffer; nothing written", bufferLen);
  }

  const uint32_t cap = bufferLen < 16 ? bufferLen : 16;
  if (!GuestMemoryHeap::Instance().IsValid(buffer, cap)) {
    return Refuse(kXamUserGetName, kXEInvalidArg,
                  "caller buffer is not wholly valid; refused rather than "
                  "partially written",
                  buffer);
  }
  XUSER_SIGNIN_INFO info;

  const uint32_t rc = XamUserGetSigninInfo(userIndex, 0, &info);
  if (rc != 0) {
    return Refuse(kXamUserGetName, kXENoSuchUser,
                  "slot not signed in per XamUserGetSigninInfo", rc);
  }
  char name[sizeof(info.Name) + 1];
  std::memcpy(name, info.Name, sizeof(info.Name));
  name[sizeof(info.Name)] = '\0';
  const size_t len = std::strlen(name);
  const size_t copy = len < cap - 1 ? len : cap - 1;
  if (!PutBytes(buffer, name, static_cast<uint32_t>(copy) + 1)) {
    return Refuse(kXamUserGetName, kXEInvalidArg,
                  "caller buffer rejected at write time", buffer);
  }
  return Real(kXamUserGetName, 0u,
              "name read from the existing labelled synthetic profile via its "
              "own accessor XamUserGetSigninInfo (imports.cpp:809); no second "
              "value originates here",
              static_cast<uint32_t>(copy));
}

uint32_t XamUserGetXUID(uint32_t userIndex, uint32_t typeMask, uint32_t xuidPtr) {
  if (xuidPtr == 0 || !GuestMemoryHeap::Instance().IsValid(xuidPtr, 8)) {
    return Refuse(kXamUserGetXUID, kXEInvalidArg,
                  "xuid out-pointer is not a valid guest qword; nothing written",
                  xuidPtr);
  }
  if (typeMask != 1 && typeMask != 2 && typeMask != 3 && typeMask != 4 &&
      typeMask != 7) {

    (void)PutU64(xuidPtr, 0);
    return Refuse(kXamUserGetXUID, kXEInvalidArg,
                  "type_mask is outside {1,2,3,4,7}; the reference asserts this "
                  "and this port refuses instead of asserting on a guest value "
                  "(xam_user.cc:31-32). Wrote the truthful 0 per :55",
                  typeMask);
  }
  if (userIndex >= 4) {
    (void)PutU64(xuidPtr, 0);
    return Refuse(kXamUserGetXUID, kXEInvalidArg,
                  "slot >= 4 is X_E_INVALIDARG per xam_user.cc:52-54; wrote the "
                  "truthful 0 per :55",
                  userIndex);
  }
  XUSER_SIGNIN_INFO info;

  const uint32_t rc = XamUserGetSigninInfo(userIndex, 0, &info);
  if (rc != 0) {
    (void)PutU64(xuidPtr, 0);
    return Refuse(kXamUserGetXUID, kXENoSuchUser,
                  "slot not signed in per XamUserGetSigninInfo; X_E_NO_SUCH_USER "
                  "per xam_user.cc:36-37; wrote the truthful 0 per :55",
                  rc);
  }
  if (!PutU64(xuidPtr, static_cast<uint64_t>(info.xuid.get()))) {
    return Refuse(kXamUserGetXUID, kXEInvalidArg,
                  "xuid out-pointer rejected at write time", xuidPtr);
  }
  return Real(kXamUserGetXUID, 0u,
              "xuid read from the existing labelled synthetic profile via its "
              "own accessor XamUserGetSigninInfo (imports.cpp:809); no second "
              "value originates here",
              userIndex);
}

uint32_t XamCreateEnumeratorHandle(uint32_t a1, uint32_t a2, uint32_t a3,
                                   uint32_t a4, uint32_t a5, uint32_t a6,
                                   uint32_t a7, uint32_t a8) {
  (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7; (void)a8;
  return Refuse(kXamCreateEnumeratorHandle, kXErrorInvalidParameter,
                "this host has no XEnumerator factory and no enumerator object "
                "table; the reference also returns X_ERROR_INVALID_PARAMETER "
                "unconditionally (xam_enum.cc:86-91), so no handle was created",
                a1);
}

uint32_t XamGetPrivateEnumStructureFromHandle(uint32_t handle,
                                             uint32_t outObjectPtr) {
  (void)outObjectPtr;
  return Refuse(kXamGetPrivateEnumStructureFromHandle, kXStatusInvalidHandle,
                "no XEnumerator object exists on this host, so the reference's "
                "LookupObject<XEnumerator> (xam_enum.cc:96) has nothing to find; "
                "no reference was taken and no guest object address written",
                handle);
}

uint32_t XamUserCreateAchievementEnumerator(uint32_t titleId, uint32_t userIndex,
                                           uint32_t xuid, uint32_t flags,
                                           uint32_t offset, uint32_t count,
                                           uint32_t bufferSizePtr,
                                           uint32_t handlePtr) {
  (void)titleId; (void)userIndex; (void)xuid; (void)flags; (void)offset;
  (void)bufferSizePtr; (void)handlePtr;
  return Refuse(kXamUserCreateAchievementEnumerator, kXErrorFunctionFailed,
                "no XDBF achievement table and no achievements service on this "
                "host, so xam_user.cc:677-698 has nothing to read; neither the "
                "buffer size (:666-668) nor the handle (:700) was written",
                count);
}

uint32_t XamUserCreateStatsEnumerator(uint32_t r3, uint32_t r4, uint32_t r5,
                                      uint32_t r6, uint32_t r7, uint32_t r8,
                                      uint32_t r9, uint32_t r10) {
  (void)r4; (void)r5; (void)r6; (void)r7; (void)r8; (void)r9; (void)r10;
  return Refuse(kXamUserCreateStatsEnumerator, kXErrorFunctionFailed,
                "the reference has NO implementation of this export "
                "(xam_table.inc:555 only; no DECLARE_XAM_EXPORT, no _entry), so "
                "Xenia raises here; stats are an Xbox Live service and this "
                "host has no network. No handle and no buffer size written",
                r3);
}

uint32_t XamTaskCloseHandle(uint32_t handle) {
  return Refuse(kXamTaskCloseHandle, kXErrorInvalidHandle,
                "no task handle exists to close (XamTaskSchedule refuses), and "
                "DestroyKernelObject(uint32_t) (xdm.cpp:25-30) would release "
                "whatever guest address it were handed via the raw fallback at "
                "xdm.h:76; declined rather than free guest-named memory",
                handle);
}

uint32_t XamTaskSchedule(uint32_t callback, uint32_t message, uint32_t unknown,
                         uint32_t handlePtr) {
  (void)message; (void)unknown; (void)handlePtr;
  return Refuse(kXamTaskSchedule, kXErrorFunctionFailed,
                "no task object exists on this host; the reference's handle is "
                "the literal 12345 (xam_task.cc:46) and its two siblings "
                "(CloseHandle, and a pollable exit) are not implementable, so "
                "starting the thread half alone would fabricate a lifecycle. "
                "Positive status: the guest's `blt` at 0x8244EB2C+4 is "
                "unchanged from the empty stub",
                callback);
}

uint32_t XamParseGamerTileKey(uint32_t keyPtr, uint32_t out1, uint32_t out2,
                              uint32_t out3) {
  (void)out1; (void)out2; (void)out3;
  return Refuse(kXamParseGamerTileKey, kXErrorNotFound,
                "no gamer-tile key store on this host, so xam_user.cc:709-711 "
                "would be three invented constants returned as SUCCESS; wrote "
                "nothing to any of the four pointers (the title will read its "
                "own uninitialised values, which is the honest outcome)",
                keyPtr);
}

uint32_t XamReadTileToTexture(uint32_t unknown, uint32_t titleId, uint32_t r4,
                              uint32_t r5, uint32_t userIndex, uint32_t bufferPtr,
                              uint32_t stride, uint32_t height) {
  (void)unknown; (void)titleId; (void)r4; (void)r5; (void)userIndex;
  (void)stride; (void)height;
  return Refuse(kXamReadTileToTexture, kXErrorNotFound,
                "no tile store, no avatar service and no network on this host; "
                "the reference memsets stride*height bytes to 0xFF and returns "
                "SUCCESS (xam_user.cc:726-727), which would manufacture a "
                "texture from a tile that does not exist. 0 bytes written and "
                "the overlapped was NOT completed",
                bufferPtr);
}

uint32_t XamWriteGamerTile(uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                          uint32_t a5, uint32_t overlappedPtr) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return Refuse(kXamWriteGamerTile, kXErrorNotFound,
                "no tile store on this host; the reference completes the "
                "overlapped with SUCCESS (xam_user.cc:741-744) for a write that "
                "does not happen here. Nothing written, and the overlapped was "
                "NOT completed, so a polling guest keeps waiting",
                overlappedPtr);
}

uint32_t XamShowAchievementsUI(uint32_t r3, uint32_t r4, uint32_t r5,
                               uint32_t r6) {
  (void)r4; (void)r5; (void)r6;
  return Refuse(kXamShowAchievementsUI, kXErrorNotLoggedOn,
                "no dashboard and no achievements service on this host, and the "
                "reference has no implementation (xam_table.inc:505 only -- on "
                "Xenia this raises). NO UI WAS SHOWN and no XN_SYS_UI was "
                "broadcast; NOT_LOGGED_ON is the reference's own code for this "
                "family (xam_user.cc:486)",
                r3);
}

uint32_t XamShowFriendsUI(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
  (void)r4; (void)r5; (void)r6;
  return Refuse(kXamShowFriendsUI, kXErrorNotLoggedOn,
                "no dashboard and no friends service on this host, and the "
                "reference has no implementation (xam_table.inc:499 only). NO UI "
                "WAS SHOWN and no XN_SYS_UI was broadcast",
                r3);
}

uint32_t XamShowPlayerReviewUI(uint32_t r3, uint32_t r4, uint32_t r5,
                               uint32_t r6) {
  (void)r4; (void)r5; (void)r6;
  return Refuse(kXamShowPlayerReviewUI, kXErrorNotLoggedOn,
                "no dashboard and no review service on this host, and the "
                "reference has no implementation (xam_table.inc:506 only). NO UI "
                "WAS SHOWN and no XN_SYS_UI was broadcast",
                r3);
}

uint32_t XamShowMarketplaceUI(uint32_t r3, uint32_t r4, uint32_t r5,
                              uint32_t r6) {
  (void)r4; (void)r5; (void)r6;
  return Refuse(kXamShowMarketplaceUI, kXErrorNotLoggedOn,
                "no dashboard and no marketplace on this host, and the "
                "reference has no implementation (xam_table.inc:507 only). NO UI "
                "WAS SHOWN and no XN_SYS_UI was broadcast",
                r3);
}

uint32_t XamShowGamerCardUIForXUID(uint32_t r3, uint32_t r4, uint32_t r5,
                                   uint32_t r6) {
  (void)r4; (void)r5; (void)r6;
  return Refuse(kXamShowGamerCardUIForXUID, kXErrorNotFound,
                "no dashboard, no gamer-card service and no such XUID on this "
                "host, and the reference has no implementation (xam_table.inc:"
                "521 only). NO UI WAS SHOWN and no XN_SYS_UI was broadcast. "
                "r4:r5 are the reference's 64-bit xuid argument as an EABI "
                "register pair (xam_table.inc:521 names the export only; no "
                "parameter list is claimed)",
                r3);
}

uint32_t XamUserAreUsersFriends(uint32_t userIndex, uint32_t unk1, uint32_t unk2,
                                uint32_t outValue, uint32_t overlappedPtr) {
  (void)unk1; (void)unk2; (void)overlappedPtr;
  if (userIndex >= 4) {
    if (outValue != 0) {
      (void)PutU32(outValue, 0);
    }
    return Refuse(kXamUserAreUsersFriends, kXErrorInvalidParameter,
                  "slot >= 4 is X_ERROR_INVALID_PARAMETER per xam_user.cc:480-481",
                  userIndex);
  }
  if (outValue != 0 && !PutU32(outValue, 0)) {
    return Refuse(kXamUserAreUsersFriends, kXErrorInvalidParameter,
                  "out_value is not a valid guest dword; nothing written",
                  outValue);
  }
  return Refuse(kXamUserAreUsersFriends, kXErrorNotLoggedOn,
                "no signed-in Live profile and no friends service on this host, "
                "so there is no relationship to answer about; "
                "X_ERROR_NOT_LOGGED_ON is the reference's own code for this "
                "case (xam_user.cc:486). Wrote the truthful out_value=0 per "
                ":501 and did NOT complete the overlapped (the reference "
                "completes it on its own failure path at :505-509)",
                userIndex);
}

uint32_t XamUserCheckPrivilege(uint32_t userIndex, uint32_t mask,
                               uint32_t outValue) {
  if (outValue != 0 && !PutU32(outValue, 0)) {
    return Refuse(kXamUserCheckPrivilege, kXErrorInvalidParameter,
                  "out_value is not a valid guest dword; nothing written",
                  outValue);
  }
  if (userIndex != 0xFFu) {
    if (userIndex >= 4) {
      return Refuse(kXamUserCheckPrivilege, kXErrorInvalidParameter,
                    "slot >= 4 is X_ERROR_INVALID_PARAMETER per xam_user.cc:402-404",
                    userIndex);
    }
    if (userIndex != 0) {
      return Refuse(kXamUserCheckPrivilege, kXErrorNoSuchUser,
                    "only slot 0 can hold a profile; X_ERROR_NO_SUCH_USER per "
                    "xam_user.cc:406-408",
                    userIndex);
    }
  }
  return Refuse(kXamUserCheckPrivilege, kXErrorNotLoggedOn,
                "no signed-in account on this host, so no privilege can be "
                "confirmed; returning SUCCESS would assert the check completed. "
                "out_value=0 is the reference's own deny-everything value "
                "(xam_user.cc:412) and grants nothing. REACHABLE from the "
                "no-signed-in-slot fallback at guest 0x82457680",
                mask);
}

GUEST_FUNCTION_HOOK(__imp__XamAlloc, XamAlloc);
GUEST_FUNCTION_HOOK(__imp__XamFree, XamFree);
GUEST_FUNCTION_HOOK(__imp__XamTaskShouldExit, XamTaskShouldExit);
GUEST_FUNCTION_HOOK(__imp__XamLoaderSetLaunchData, XamLoaderSetLaunchData);
GUEST_FUNCTION_HOOK(__imp__XamLoaderGetLaunchDataSize, XamLoaderGetLaunchDataSize);
GUEST_FUNCTION_HOOK(__imp__XamLoaderGetLaunchData, XamLoaderGetLaunchData);
GUEST_FUNCTION_HOOK(__imp__XamUserGetName, XamUserGetName);
GUEST_FUNCTION_HOOK(__imp__XamUserGetXUID, XamUserGetXUID);

GUEST_FUNCTION_HOOK(__imp__XamCreateEnumeratorHandle, XamCreateEnumeratorHandle);
GUEST_FUNCTION_HOOK(__imp__XamGetPrivateEnumStructureFromHandle,
                    XamGetPrivateEnumStructureFromHandle);
GUEST_FUNCTION_HOOK(__imp__XamUserCreateAchievementEnumerator,
                    XamUserCreateAchievementEnumerator);
GUEST_FUNCTION_HOOK(__imp__XamUserCreateStatsEnumerator,
                    XamUserCreateStatsEnumerator);
GUEST_FUNCTION_HOOK(__imp__XamTaskCloseHandle, XamTaskCloseHandle);
GUEST_FUNCTION_HOOK(__imp__XamTaskSchedule, XamTaskSchedule);
GUEST_FUNCTION_HOOK(__imp__XamParseGamerTileKey, XamParseGamerTileKey);
GUEST_FUNCTION_HOOK(__imp__XamReadTileToTexture, XamReadTileToTexture);
GUEST_FUNCTION_HOOK(__imp__XamWriteGamerTile, XamWriteGamerTile);
GUEST_FUNCTION_HOOK(__imp__XamShowAchievementsUI, XamShowAchievementsUI);
GUEST_FUNCTION_HOOK(__imp__XamShowFriendsUI, XamShowFriendsUI);
GUEST_FUNCTION_HOOK(__imp__XamShowPlayerReviewUI, XamShowPlayerReviewUI);
GUEST_FUNCTION_HOOK(__imp__XamShowMarketplaceUI, XamShowMarketplaceUI);
GUEST_FUNCTION_HOOK(__imp__XamShowGamerCardUIForXUID, XamShowGamerCardUIForXUID);
GUEST_FUNCTION_HOOK(__imp__XamUserAreUsersFriends, XamUserAreUsersFriends);
GUEST_FUNCTION_HOOK(__imp__XamUserCheckPrivilege, XamUserCheckPrivilege);
