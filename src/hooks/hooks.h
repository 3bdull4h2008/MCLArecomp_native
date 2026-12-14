#pragma once

#include "ppc_context.h"
#include "kernel/memory.h"

PPC_FUNC(sub_821C29A0);
PPC_FUNC(sub_82130B50);
PPC_FUNC(sub_82130010);
PPC_FUNC(sub_82130048);
PPC_FUNC(sub_8218DCE8);
PPC_FUNC(sub_8218DE38);
PPC_FUNC(sub_821C22D0);
PPC_FUNC(sub_821C1BB0);
PPC_FUNC(sub_821DE9D8);
PPC_FUNC(sub_821DE908);
PPC_FUNC(sub_821C09C8);

PPC_FUNC(sub_82177EB0);
PPC_FUNC(sub_8218CC70);

PPC_FUNC(sub_8221BE98);
PPC_FUNC(sub_822BC658);
PPC_FUNC(sub_821E1598);
PPC_FUNC(sub_821E4B20);

PPC_FUNC(sub_821BDA90);
PPC_FUNC(sub_824199B0);
PPC_FUNC(sub_825EE188);
PPC_FUNC(sub_822653A8);
PPC_FUNC(sub_82256220);
PPC_FUNC(sub_822C8AF8);
PPC_FUNC(sub_822C7FC8);
PPC_FUNC(sub_82614D30);

PPC_FUNC(sub_823EC8C8);

PPC_FUNC(sub_825EE0E0);
PPC_FUNC(sub_825EE970);

PPC_FUNC(sub_822C8118);

PPC_FUNC(sub_821C06C8);
PPC_FUNC(sub_823794E0);
PPC_FUNC(sub_823793E8);
PPC_FUNC(sub_8259AA28);
PPC_FUNC(sub_8230D988);
PPC_FUNC(sub_822E5B00);

PPC_FUNC(sub_82220308);
PPC_FUNC(sub_82631FD0);
PPC_FUNC(sub_82630E40);
PPC_FUNC(sub_826309E0);
PPC_FUNC(sub_8260EBB8);
PPC_FUNC(sub_8260E9A0);

void MclaApplyAspectRatio();
void MclaSetGuestAspect(float aspect);
void MclaFeProbeCount(int which);
void MclaFeProbeTick();
bool MclaGameplaySeen();
bool MclaGameplayHudRecent();
void MclaNotePauseScreen();
bool MclaPauseScreenRecent();
bool MclaMouseLookEnabled();
bool MclaMouseLookAvailable();
void MclaMouseLookCapture(bool captured);
void MclaMouseLookMotion(float x, float y);

static constexpr bool kPool16CensusEnabled = false;

inline uint32_t OomCensusReadU32(uint32_t addr, bool *ok = nullptr) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t val = 0;
  const bool read = mem.IsValid(addr, 4) && mem.ReadU32BE(addr, &val);
  if (ok)
    *ok = read;
  return val;
}
