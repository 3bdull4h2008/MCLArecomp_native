#pragma once

#include <cstdint>

namespace mcla::port_xam_user {

inline constexpr uint32_t kXErrorSuccess = 0x00000000u;
inline constexpr uint32_t kXErrorInvalidHandle = 0x00000006u;
inline constexpr uint32_t kXErrorNoMoreFiles = 0x00000012u;
inline constexpr uint32_t kXErrorInvalidParameter = 0x00000057u;
inline constexpr uint32_t kXErrorIoPending = 0x000003E5u;
inline constexpr uint32_t kXErrorNotFound = 0x00000490u;
inline constexpr uint32_t kXErrorNotLoggedOn = 0x000004DDu;
inline constexpr uint32_t kXErrorNoSuchUser = 0x00000525u;
inline constexpr uint32_t kXErrorFunctionFailed = 0x0000065Bu;

inline constexpr uint32_t kXStatusInvalidHandle = 0xC0000008u;
inline constexpr uint32_t kXStatusNoMemory = 0xC0000017u;

inline constexpr uint32_t kXEInvalidArg = 0x80070057u;
inline constexpr uint32_t kXENoSuchUser = 0x80070525u;

}

uint32_t XamAlloc(uint32_t unk, uint32_t size, uint32_t outPtr);
uint32_t XamFree(uint32_t ptr);
uint32_t XamTaskShouldExit(uint32_t r3);
uint32_t XamLoaderSetLaunchData(uint32_t data, uint32_t size);
uint32_t XamLoaderGetLaunchDataSize(uint32_t sizePtr);
uint32_t XamLoaderGetLaunchData(uint32_t bufferPtr, uint32_t bufferSize);
uint32_t XamUserGetName(uint32_t userIndex, uint32_t buffer, uint32_t bufferLen);
uint32_t XamUserGetXUID(uint32_t userIndex, uint32_t typeMask, uint32_t xuidPtr);

uint32_t XamCreateEnumeratorHandle(uint32_t a1, uint32_t a2, uint32_t a3,
                                   uint32_t a4, uint32_t a5, uint32_t a6,
                                   uint32_t a7, uint32_t a8);
uint32_t XamGetPrivateEnumStructureFromHandle(uint32_t handle,
                                             uint32_t outObjectPtr);
uint32_t XamUserCreateAchievementEnumerator(uint32_t titleId, uint32_t userIndex,
                                           uint32_t xuid, uint32_t flags,
                                           uint32_t offset, uint32_t count,
                                           uint32_t bufferSizePtr,
                                           uint32_t handlePtr);
uint32_t XamUserCreateStatsEnumerator(uint32_t r3, uint32_t r4, uint32_t r5,
                                     uint32_t r6, uint32_t r7, uint32_t r8,
                                     uint32_t r9, uint32_t r10);
uint32_t XamTaskCloseHandle(uint32_t handle);
uint32_t XamTaskSchedule(uint32_t callback, uint32_t message, uint32_t unknown,
                         uint32_t handlePtr);
uint32_t XamParseGamerTileKey(uint32_t keyPtr, uint32_t out1, uint32_t out2,
                             uint32_t out3);
uint32_t XamReadTileToTexture(uint32_t unknown, uint32_t titleId, uint32_t r4,
                              uint32_t r5, uint32_t userIndex, uint32_t bufferPtr,
                              uint32_t stride, uint32_t height);uint32_t XamWriteGamerTile(uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                          uint32_t a5, uint32_t overlappedPtr);

uint32_t XamShowAchievementsUI(uint32_t r3, uint32_t r4, uint32_t r5,
                               uint32_t r6);
uint32_t XamShowFriendsUI(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6);
uint32_t XamShowPlayerReviewUI(uint32_t r3, uint32_t r4, uint32_t r5,
                               uint32_t r6);
uint32_t XamShowMarketplaceUI(uint32_t r3, uint32_t r4, uint32_t r5,
                              uint32_t r6);
uint32_t XamShowGamerCardUIForXUID(uint32_t r3, uint32_t r4, uint32_t r5,
                                   uint32_t r6);
uint32_t XamUserAreUsersFriends(uint32_t userIndex, uint32_t unk1, uint32_t unk2,
                                uint32_t outValue, uint32_t overlappedPtr);
uint32_t XamUserCheckPrivilege(uint32_t userIndex, uint32_t mask,
                               uint32_t outValue);
