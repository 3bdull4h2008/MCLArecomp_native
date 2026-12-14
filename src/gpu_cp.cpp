#include "gpu_cp.h"

#include "render_queue.h"
#include <bit>
#include <windows.h>
#include <dbghelp.h>

#include "gpu_native/gnh_p2.h"
#include "boot_host.h"
#include "generated/ppc_xenon/ppc_recomp_shared.h"
#include "guest_memory.h"
#include "kernel/heap_arena.h"
#include "kernel/memory.h"
#include "logging.h"

void VdDispatchGraphicsInterrupt(uint32_t cpuMask);
#include <cpu/ppc_context.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace mcla::gpu {

namespace {

constexpr uint32_t kMmioBase = 0x7FC80000u;
constexpr uint32_t kMmioMask = 0xFFFF0000u;

constexpr uint32_t kWptrByteOffset = 0x01C5u * 4u;
constexpr uint32_t kVblankStatusRegister = 0x1951u;

constexpr uint32_t kWptrSentinel = 0xBAADF00Du;



constexpr uint32_t kXenosRegCount = 0x5003u;

constexpr uint32_t kType0BaseMask = 0x7FFFu;
constexpr uint32_t kType0PayloadCap = 0x40u;

constexpr uint32_t kRegScratchUmsk = 0x01DCu;
constexpr uint32_t kRegScratchAddr = 0x01DDu;
constexpr uint32_t kRegScratchReg0 = 0x0578u;
constexpr uint32_t kRegScratchReg7 = 0x057Fu;
constexpr uint32_t kRegCoherStatusHost = 0x0A31u;

constexpr uint32_t kCoherStatusBit = 0x80000000u;
constexpr uint32_t kRegDcLutRwIndex = 0x1922u;
constexpr uint32_t kRegDcLutSeqColor = 0x1923u;
constexpr uint32_t kRegDcLutPwlData = 0x1924u;
constexpr uint32_t kRegDcLut30Color = 0x1925u;
constexpr uint32_t kRegDcLutWriteEnMask = 0x1927u;
constexpr uint32_t kRegDcLutLast = kRegDcLutWriteEnMask;

constexpr uint32_t kRegFetchVbFirst = 0x4800u;
constexpr uint32_t kRegFetchVbLast = 0x48C0u;

std::atomic<uint32_t> g_scratchWritebacks{0};
std::atomic<uint32_t> g_coherDirty{0};
std::atomic<uint32_t> g_gammaLutWrites{0};
std::atomic<uint32_t> g_type0CapHits{0};
std::atomic<uint32_t> g_type0WriteOne{0};
std::atomic<uint32_t> g_type0OutOfFile{0};
std::atomic<uint32_t> g_setConstCapHits{0};
std::atomic<uint32_t> g_memWritePackets{0};
std::atomic<uint32_t> g_memWriteDwords{0};
std::atomic<uint32_t> g_memWritePayloadMiss{0};

std::atomic<uint32_t> g_condWriteSeen{0};
std::atomic<uint32_t> g_condWriteMatched{0};
std::atomic<uint32_t> g_condWriteNotMatched{0};
std::atomic<uint32_t> g_condWriteRegWritten{0};
std::atomic<uint32_t> g_condWriteMemWritten{0};
std::atomic<uint32_t> g_condWriteShortBody{0};
std::atomic<uint32_t> g_condWriteUnreadable{0};
std::atomic<uint32_t> g_condWritePollRefused{0};
std::atomic<uint32_t> g_condWriteRegRefused{0};
std::atomic<uint32_t> g_condWriteMemRefused{0};
std::atomic<uint32_t> g_xenosReg[kXenosRegCount]{};

constexpr uint32_t kXenosRegPresentWords = (kXenosRegCount + 31u) / 32u;
std::atomic<uint32_t> g_xenosRegPresent[kXenosRegPresentWords]{};
std::atomic<uint32_t> g_xenosRegWrites{0};

std::atomic<uint32_t> g_xenosRegHiWrites{0};

std::atomic<uint32_t> g_fetchVbWrites{0};

std::atomic<uint32_t> g_bridgeNoIndexBuffer{0};
std::atomic<uint32_t> g_bridgeEmptyIndex{0};
std::atomic<uint32_t> g_bridgeIndexWrap{0};
std::atomic<uint32_t> g_bridgeIndexUnreadable{0};
std::atomic<uint32_t> g_bridgeNoVbDesc{0};
std::atomic<uint32_t> g_bridgeEnqueued{0};

std::atomic<uint32_t> g_bridgeNoVbFetchConst{0};
std::atomic<uint32_t> g_bridgeNoMicrocode{0};
std::atomic<uint32_t> g_bridgeMicrocodeUnsup{0};

std::atomic<uint32_t> g_imLoadVertex{0};
std::atomic<uint32_t> g_imLoadPixel{0};
std::atomic<uint32_t> g_imLoadImmediate{0};
std::atomic<uint32_t> g_imLoadBadType{0};
std::atomic<uint32_t> g_imLoadUnreadable{0};
std::atomic<uint32_t> g_imLoadZeroSize{0};
std::atomic<uint32_t> g_imLoadStartSet{0};
std::atomic<uint32_t> g_imLoadTruncated{0};
std::atomic<uint32_t> g_imLoadDwords{0};
std::atomic<uint32_t> g_microcodeUnsup{0};
std::atomic<uint32_t> g_fetchVbSlots{0};
std::atomic<uint32_t> g_fetchVbDecoded{0};
std::atomic<uint32_t> g_fetchVbNoVertex{0};
std::atomic<uint32_t> g_fetchVbUndecodable{0};
std::atomic<uint32_t> g_t3Unhandled{0};

std::atomic<uint32_t> g_r2mSeen{0};
std::atomic<uint32_t> g_r2mWritten{0};
std::atomic<uint32_t> g_r2mSame{0};
std::atomic<uint32_t> g_r2mRefusedReg{0};
std::atomic<uint32_t> g_r2mUnreadable{0};
std::atomic<uint32_t> g_waitRegMemSeen{0};
std::atomic<uint32_t> g_waitRegMemReg{0};
std::atomic<uint32_t> g_waitRegMemMem{0};

std::atomic<uint32_t> g_waitRegMemSat{0};
std::atomic<uint32_t> g_waitRegMemSatSpin{0};
std::atomic<uint32_t> g_waitRegMemTimeout{0};

std::atomic<uint32_t> g_waitRegMemNativeElided{0};
std::atomic<uint32_t> g_waitRegMemScratchElided{0};
std::atomic<uint32_t> g_waitRegMemNeverWritten{0};

std::atomic<uint32_t> g_waitRegMemWriterMismatch{0};

std::atomic<uint32_t> g_interruptSeen{0};
std::atomic<uint32_t> g_waitRegMemUnmatchable{0};
std::atomic<uint32_t> g_waitRegMemUnreadable{0};
std::atomic<uint32_t> g_waitRegMemEndianSwap{0};

std::atomic<uint32_t> g_waitRegMemNoPoolByte{0};
std::atomic<uint32_t> g_waitRegMemSpins{0};
std::atomic<uint64_t> g_waitRegMemWaitedMs{0};

std::atomic<uint32_t> g_coherentCleared{0};
std::atomic<uint32_t> g_coherentNoop{0};

std::atomic<uint32_t> g_waitRegMemParkPending{0};
std::atomic<uint32_t> g_waitRegMemParked{0};

std::atomic<uint32_t> g_waitRegMemNoWriterBound{0};

constexpr uint32_t kMemWriteDestSlots = 256u;
std::atomic<uint32_t> g_memWriteDest[kMemWriteDestSlots]{};
std::atomic<uint32_t> g_memWriteDestNext{0};
std::atomic<uint64_t> g_memWriteDestStores{0};

std::atomic<uint32_t> g_ringOpCount[128]{};
std::atomic<uint64_t> g_ringDrainWalks{0};
std::atomic<uint64_t> g_ringT3Total{0};
std::atomic<uint64_t> g_ringT3Delegated{0};
std::atomic<uint64_t> g_ringT3WrapRefused{0};

void CpNoteMemWriteDest(uint32_t byteAddr);

constexpr uint32_t kMemWriteValSlots = 256u;
std::atomic<uint32_t> g_memWriteValDest[kMemWriteValSlots]{};
std::atomic<uint32_t> g_memWriteValWord[kMemWriteValSlots]{};

std::atomic<uint8_t> g_memWriteValTag[kMemWriteValSlots]{};
constexpr uint8_t kMwTagScratch = 1;
constexpr uint8_t kMwTagWriteRegToMem = 2;
constexpr uint8_t kMwTagCondWrite = 3;
constexpr uint8_t kMwTagEventShd = 4;
constexpr uint8_t kMwTagMemWrite = 5;
std::atomic<uint32_t> g_memWriteValNext{0};
std::atomic<uint64_t> g_memWriteValStores{0};
void CpNoteMemWriteValue(uint32_t byteAddr, uint32_t value, uint8_t tag);
uint32_t CpMemWriteValuesSeen(uint32_t byteAddr, uint32_t *out, uint32_t maxOut);

uint8_t CpMemWriteLastTag(uint32_t byteAddr);
const char *CpMemWriteTagName(uint8_t tag);
std::atomic<uint32_t> g_waitRegMemWriterValues{0};
std::atomic<uint32_t> g_waitRegMemPktBytes{0};
std::atomic<uint32_t> g_shdSeen{0};
std::atomic<uint32_t> g_shdWritten{0};
std::atomic<uint32_t> g_shdCounterStored{0};
std::atomic<uint32_t> g_shdUnreadable{0};

std::atomic<uint32_t> g_ewSeen{0};
std::atomic<uint32_t> g_ewPoked{0};
std::atomic<uint32_t> g_ewRefusedMulti{0};
std::atomic<uint32_t> g_ewUnreadable{0};

std::atomic<uint32_t> g_bridgeVfetchNone{0};
std::atomic<uint32_t> g_bridgeVfetchUnreadable{0};

std::atomic<uint32_t> g_vfetchNone{0};
std::atomic<uint32_t> g_vfetchUnreadable{0};
std::atomic<uint32_t> g_vfetchFound{0};
std::atomic<uint32_t> g_vfetchDecoded{0};
std::atomic<uint32_t> g_vfetchTrunc{0};
std::atomic<uint32_t> g_vfetchStride0{0};
std::atomic<uint32_t> g_vfetchBadFmt{0};

struct CpVertexFetchSlot {
  uint32_t index = 0;
  uint32_t type = 0;
  uint32_t address = 0;
  uint32_t sizeWords = 0;
  uint32_t endian = 0;
  uint32_t physBase = 0;
  uint32_t vaBase = 0;
  uint64_t sizeBytes = 0;
};

std::atomic<uint32_t> g_microcodeHave{0};

constexpr bool kCpVertexDescriptorComplete = true;

constexpr uint32_t kMicrocodeCaptureDwords = 1024u;
struct CpMicrocodeImage {
  uint32_t present = 0;
  uint32_t type = 0;
  uint32_t srcPhys = 0;
  uint32_t srcVA = 0;
  uint32_t vaIsKernel = 0;
  uint32_t totalDwords = 0;
  uint32_t captured = 0;

  uint32_t embedded = 0;
  uint32_t dwords[kMicrocodeCaptureDwords]{};
};
std::mutex g_microcodeMutex;
CpMicrocodeImage g_microcode[2]{};

struct CpShipBodyStage {
  uint32_t dwords = 0;
  uint32_t cap = 0;
  uint32_t truncated = 0;
  uint32_t embedded = 0;
};

static CpShipBodyStage s_shipBody[2]{};

inline uint32_t PhysToKernelVA(uint32_t addr);

std::atomic<uint64_t> g_cpPoolXlateCalls{0};
std::atomic<uint64_t> g_cpPoolXlateOk{0};
std::atomic<uint64_t> g_cpPoolXlateRefused{0};

uint32_t CpPhysToPoolVa(uint32_t pa, const char *site) {
  const uint64_t n =
      g_cpPoolXlateCalls.fetch_add(1, std::memory_order_relaxed) + 1u;

  if (pa >= mcla::kernel::kConsolePhysicalBytes) {
    return pa;
  }
  uint32_t poolVa = 0;

  const mcla::boot::PhysViewResult r =
      mcla::boot::TranslatePhysViewToPoolVa(pa | 0xC0000000u, &poolVa);
  if (r == mcla::boot::PhysViewResult::kMapped) {
    g_cpPoolXlateOk.fetch_add(1, std::memory_order_relaxed);
    return poolVa;
  }
  const uint64_t d =
      g_cpPoolXlateRefused.fetch_add(1, std::memory_order_relaxed) + 1u;
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN(
        "CP: POOL-XLATE-REFUSED #{} site={} pa={:08X} view={:08X} reason={} "
        "calls={} ok={} refused={} - this tree has NO pool byte for it. NOT "
        "redirected to the untranslated view: for pa<0x400000 that address is "
        "the pool's own live tail (F-640, boot_host.cpp:219-228). Access "
        "dropped.",
        d, site, pa, pa | 0xC0000000u,
        r == mcla::boot::PhysViewResult::kNoPoolByte ? "NO_POOL_BYTE"
                                                      : "NOT_A_VIEW",
        n, g_cpPoolXlateOk.load(std::memory_order_relaxed), d);
  }
  return 0u;
}

constexpr bool kCpDrawMarkerPipe = true;
struct CpRegTraceEntry {
  uint32_t index;
  uint32_t value;
};
constexpr uint32_t kCpTraceSize = 64u;
std::atomic<uint32_t> g_cpTracePos{0};
CpRegTraceEntry g_cpTrace[kCpTraceSize]{};

inline uint32_t CpRegPeek(uint32_t index) {
  if (index >= kXenosRegCount) return 0u;
  return g_xenosReg[index].load(std::memory_order_relaxed);
}

void CpScratchWriteback(uint32_t slot, uint32_t value) {
  const uint32_t umsk =
      g_xenosReg[kRegScratchUmsk].load(std::memory_order_relaxed);
  if (((1u << slot) & umsk) == 0u) {
    return;
  }
  const uint32_t dest =
      g_xenosReg[kRegScratchAddr].load(std::memory_order_relaxed) + slot * 4u;

  const uint32_t destVa = CpPhysToPoolVa(dest, "SCRATCH-WB");

  const bool ok =
      destVa != 0u &&
      mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(destVa, value);

  if (ok) {
    CpNoteMemWriteDest(dest);

    CpNoteMemWriteValue(dest, value, kMwTagScratch);
  }
  const uint32_t n = g_scratchWritebacks.fetch_add(1, std::memory_order_relaxed) + 1;

  if (n <= 400 || (n % 200) == 0) {
    MCLA_LOG_WARN("CP-SCRATCH-WB #{} reg={:04X} slot={} dest={:08X} "
                  "val={:08X} umsk={:08X} {}", n, kRegScratchReg0 + slot, slot,
                  dest, value, umsk, ok ? "STORED" : "WRITE-FAILED");

    const uint32_t poolByte =
        (dest < mcla::kernel::kConsolePhysicalBytes)
            ? (mcla::boot::kPhysLowRegionVa + dest)
            : 0u;
    const bool poolHasByte =
        (poolByte >= mcla::boot::kPhysLowRegionVa) &&
        (poolByte < mcla::kernel::kPhysArenaEndVa);
    MCLA_LOG_WARN("CP-SCRATCH-WB-ADDR #{} reg={:04X} slot={} destPhys={:08X} "
                  "space={} stored={} poolByte={:08X} poolHasByte={} "
                  "onPollByte={} val={:08X} || scratchWB={} stores={} - "
                  "CENSUS, NO CHANGE: destPhys is a GUEST PHYSICAL address "
                  "(Xenia command_processor.cc:351 hands it to "
                  "memory_->TranslatePhysical, and .research/xenia/src/xenia/"
                  "memory.h:336-340 defines that as physical_membase_ + "
                  "(pa & 0x1FFFFFFF), NOT a guest virtual address), and "
                  "space=FLAT is this tree's single 4 GiB window at that "
                  "number. The reference's space is the PHYSICAL byte, "
                  "presented in this tree at poolByte (0xA0000000 + pa, the "
                  "console's own identity for a physical byte -- the A view's "
                  "base IS the physical heap's base, xenia memory.cc:171-180; "
                  "the one implementation is F640MapViewToPool, "
                  "src/boot_host.cpp:312-328, poolVa = kPhysLowRegionVa + pa). "
                  "Those two are 0xA0000000 apart and are DIFFERENT bytes of one window. "
                  "onPollByte=1 only says the numbers coincide. Destination "
                  "now registered with CpNoteMemWriteDest in guest-physical "
                  "units so CP-WAITREG-NEVERWRITTEN can no longer claim no "
                  "writer exists; NOTHING was moved, and no wait outcome "
                  "changes. F-721 UPDATE: the store DID move - space=POOL and "
                  "it lands on poolByte - so the NO-MOVED sentence above "
                  "describes the tree this row was born in, not this one. The "
                  "field set, order and count are unchanged, which is what "
                  "keeps a multiset diff of the row meaningful",
                  n, kRegScratchReg0 + slot, slot, dest, "POOL", ok ? 1 : 0,
                  poolByte, poolHasByte ? 1 : 0,
                  (poolHasByte && dest == poolByte) ? 1 : 0, value, n,
                  g_memWriteDestStores.load(std::memory_order_relaxed));
  }
}

std::atomic<uint32_t> g_gammaLut256[256];
std::atomic<uint32_t> g_gammaLutGen{0};
uint32_t g_gammaLutCursor = 0, g_gammaLutComp = 0;
void CpBuildGammaLut256(uint32_t index, uint32_t value) {
  const uint32_t en = g_xenosReg[kRegDcLutWriteEnMask].load(std::memory_order_relaxed) & 7u;
  if (index == kRegDcLutRwIndex) {
    g_gammaLutCursor = value & 0xFFu;
    g_gammaLutComp = 0;
  } else if (index == kRegDcLut30Color) {
    uint32_t e = g_gammaLut256[g_gammaLutCursor].load(std::memory_order_relaxed);
    for (uint32_t c = 0; c < 3u; ++c)
      if (en & (1u << c)) e = (e & ~(0x3FFu << (10u * c))) | (value & (0x3FFu << (10u * c)));
    g_gammaLut256[g_gammaLutCursor].store(e, std::memory_order_relaxed);
    g_gammaLutGen.fetch_add(1, std::memory_order_release);
    g_gammaLutCursor = (g_gammaLutCursor + 1u) & 0xFFu;
    g_gammaLutComp = 0;
  } else if (index == kRegDcLutSeqColor) {

    const uint32_t shift = 10u * (2u - g_gammaLutComp);
    if (en & (1u << (2u - g_gammaLutComp))) {
      uint32_t e = g_gammaLut256[g_gammaLutCursor].load(std::memory_order_relaxed);
      e = (e & ~(0x3FFu << shift)) | (((value & 0xFFFFu) >> 6) << shift);
      g_gammaLut256[g_gammaLutCursor].store(e, std::memory_order_relaxed);
      g_gammaLutGen.fetch_add(1, std::memory_order_release);
    }
    if (++g_gammaLutComp >= 3u) { g_gammaLutComp = 0; g_gammaLutCursor = (g_gammaLutCursor + 1u) & 0xFFu; }
  }
}
}

uint32_t CpGammaLut256(uint32_t out[256]) {
  const uint32_t gen = g_gammaLutGen.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < 256u; ++i) out[i] = g_gammaLut256[i].load(std::memory_order_relaxed);
  return gen;
}

namespace {
void CpNoteGammaLutWrite(uint32_t index, uint32_t value) {
  CpBuildGammaLut256(index, value);
  const char *name = "?";
  switch (index) {
  case kRegDcLutRwIndex:     name = "DC_LUT_RW_INDEX"; break;
  case kRegDcLutSeqColor:    name = "DC_LUT_SEQ_COLOR"; break;
  case kRegDcLutPwlData:     name = "DC_LUT_PWL_DATA"; break;
  case kRegDcLut30Color:     name = "DC_LUT_30_COLOR"; break;
  case kRegDcLutWriteEnMask: name = "DC_LUT_WRITE_EN_MASK"; break;
  default: break;
  }
  const uint32_t n =
      g_gammaLutWrites.fetch_add(1, std::memory_order_relaxed) + 1;

  if ((index == kRegDcLut30Color || index == kRegDcLutSeqColor || index == kRegDcLutPwlData) &&
      g_xenosReg[kRegDcLutRwIndex].load(std::memory_order_relaxed) >= 0xFFu) {
    MCLA_LOG_ERROR("TEMP-GAMMA n={} reg={:04X} idx={:04X} val={:08X}", n, index,
                   g_xenosReg[kRegDcLutRwIndex].load(std::memory_order_relaxed), value);
  }
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("CP-GAMMA-LUT-UNMODELED #{} reg={:04X} ({}) val={:08X} "
                  "rwIndex={:04X} writeEn={:04X} (register stored; LUT NOT "
                  "built - gamma would be unmodelled)", n, index, name, value,
                  g_xenosReg[kRegDcLutRwIndex].load(std::memory_order_relaxed),
                  g_xenosReg[kRegDcLutWriteEnMask].load(std::memory_order_relaxed));
  }
}

inline void CpRegPoke(uint32_t index, uint32_t value) {
  if (index >= kXenosRegCount) {
    return;
  }
  const uint32_t tp =
      g_cpTracePos.fetch_add(1, std::memory_order_relaxed) % kCpTraceSize;
  g_cpTrace[tp] = {index, value};
  g_xenosReg[index].store(value, std::memory_order_relaxed);

  g_xenosRegPresent[index >> 5].fetch_or(1u << (index & 31u),
                                          std::memory_order_release);
  g_xenosRegWrites.fetch_add(1, std::memory_order_relaxed);
  if (index >= 0x2000u) {
    g_xenosRegHiWrites.fetch_add(1, std::memory_order_relaxed);
  }

  if (index == 0x2201u || index == 0x2202u || index == 0x210Eu) {
    static const bool on = [] { const char* e = std::getenv("MCLA_BLEND_PROBE"); return !(e && e[0] == '0'); }();
    if (on) {
      static std::atomic<uint32_t> total[3]{};
      static std::atomic<uint32_t> seen[3][16]{};
      static std::atomic<uint32_t> nSeen[3]{};
      const uint32_t r = index == 0x2201u ? 0u : (index == 0x2202u ? 1u : 2u);
      const uint32_t tot = total[r].fetch_add(1, std::memory_order_relaxed) + 1u;
      bool isNew = true;
      const uint32_t ns = nSeen[r].load(std::memory_order_relaxed);
      for (uint32_t i = 0; i < ns && i < 16u; ++i)
        if (seen[r][i].load(std::memory_order_relaxed) == value) { isNew = false; break; }
      if (isNew && ns < 16u) {
        seen[r][nSeen[r].fetch_add(1, std::memory_order_relaxed)].store(value, std::memory_order_relaxed);
        MCLA_LOG_WARN("CP-BLEND-WRITE new value reg={:04X} val={:08X} write#{} distinct={}", index, value, tot, ns + 1u);
      }
      if (tot <= 4u || (tot % 100000u) == 0u)
        MCLA_LOG_WARN("CP-BLEND-WRITE reg={:04X} val={:08X} totalWrites={}", index, value, tot);
    }
  }
  if (index >= kRegFetchVbFirst && index < kRegFetchVbLast) {
    const uint32_t w =
        g_fetchVbWrites.fetch_add(1, std::memory_order_relaxed) + 1u;

    if (w <= 8u || (w % 200u) == 0u) {
      MCLA_LOG_WARN("CP-FETCHVB #{} reg={:04X} val={:08X} (fetch/VB block "
                    "0x4800-0x48BF writes={})",
                    w, index, value, w);
    }
  }
  if (index >= kRegScratchReg0 && index <= kRegScratchReg7) {
    CpScratchWriteback(index - kRegScratchReg0, value);
  } else if (index == kRegCoherStatusHost) {

    const uint32_t dirty = value | kCoherStatusBit;
    g_xenosReg[index].store(dirty, std::memory_order_relaxed);
    const uint32_t n = g_coherDirty.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 200) == 0) {
      MCLA_LOG_WARN("CP-COHER-DIRTY #{} val={:08X} -> {:08X}", n, value, dirty);
    }
  } else if (index >= kRegDcLutRwIndex && index <= kRegDcLutLast) {
    CpNoteGammaLutWrite(index, value);
  }
}

void CpNoteType0Refused(uint32_t target, uint32_t base, uint32_t i,
                        uint32_t count, bool writeOne) {
  const uint32_t n = g_type0OutOfFile.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || (n % 200) == 0) {
    MCLA_LOG_WARN("CP-T0-REFUSE #{} target={:04X} base={:04X} i={} count={} "
                  "writeOne={} (out of 0x5003-dword register file - NOT "
                  "written, as upstream)", n, target, base, i, count,
                  writeOne ? 1 : 0);
  }
}

void CpNoteType0Cap(const char *op, uint32_t base, uint32_t count,
                    uint32_t stored, bool writeOne) {
  const uint32_t n = g_type0CapHits.fetch_add(1, std::memory_order_relaxed) + 1;
  MCLA_LOG_WARN("CP-T0-CAP #{} op={} base={:04X} count={} stored={} "
                "TRUNCATED={} writeOne={} (cap {} dwords)", n, op, base, count,
                stored, count - stored, writeOne ? 1 : 0, kType0PayloadCap);
}

template <typename NextWord>
void CpType0Apply(const char *op, uint32_t header, uint32_t count,
                  NextWord &&nextWord) {

  const uint32_t base = header & kType0BaseMask;
  const bool writeOne = ((header >> 15) & 0x1u) != 0u;
  if (writeOne) {
    const uint32_t n =
        g_type0WriteOne.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 200) == 0) {
      MCLA_LOG_WARN("CP-T0-ONE #{} op={} base={:04X} count={} (bit15 alternate "
                    "encoding)", n, op, base, count);
    }
  }
  const uint32_t limit = (count < kType0PayloadCap) ? count : kType0PayloadCap;
  uint32_t consumed = 0;
  uint32_t written = 0;
  for (uint32_t i = 0; i < limit; ++i) {
    uint32_t v = 0;
    if (!nextWord(&v)) {
      break;
    }
    ++consumed;
    const uint32_t target = writeOne ? base : (base + i);
    if (target >= kXenosRegCount) {
      CpNoteType0Refused(target, base, i, count, writeOne);
      continue;
    }
    CpRegPoke(target, v);
    ++written;
  }
  if (count > consumed) {
    CpNoteType0Cap(op, base, count, consumed, writeOne);
  }
  static std::atomic<uint32_t> s_t0{0};
  const uint32_t n = s_t0.fetch_add(1) + 1;
  if (n <= 40 || (n % 250) == 0) {
    MCLA_LOG_WARN("CP-REG-T0 #{} op={} base={:04X} n={} written={} val={:08X} "
                  "writes={}", n, op, base, consumed, written,
                  written ? CpRegPeek(base) : 0u,
                  g_xenosRegWrites.load(std::memory_order_relaxed));
  }

  if (base + consumed > 0x2000u) {
    static uint32_t seenBase[64] = {};
    static uint32_t seenN = 0;
    bool dup = false;
    for (uint32_t i = 0; i < seenN; ++i) {
      if (seenBase[i] == base) {
        dup = true;
        break;
      }
    }
    if (!dup && seenN < 64u) {
      seenBase[seenN++] = base;
      MCLA_LOG_WARN("CP-REG-HI #{} op={} base={:04X} n={} val={:08X} "
                    "hiWrites={}", seenN, op, base, consumed,
                    written ? CpRegPeek(base) : 0u,
                    g_xenosRegHiWrites.load(std::memory_order_relaxed));
    }
  }
}

void CpType0Write(uint32_t header, uint32_t byteAddr, uint32_t count) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t p = byteAddr + 4u;
  CpType0Apply("IB", header, count, [&](uint32_t *out) {
    if (!mem.ReadU32BE(p, out)) {
      return false;
    }
    p += 4u;
    return true;
  });
}

bool CpExecRegRmw(uint32_t byteAddr, uint32_t &outAdvance) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t info = 0, andMask = 0, orMask = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &info) ||
      !mem.ReadU32BE(byteAddr + 8u, &andMask) ||
      !mem.ReadU32BE(byteAddr + 12u, &orMask)) {
    return false;
  }
  const uint32_t idx = info & 0x1FFFu;
  uint32_t value = CpRegPeek(idx);
  if ((info >> 31) & 0x1u) value &= CpRegPeek(andMask & 0x1FFFu);
  else                      value &= andMask;
  if ((info >> 30) & 0x1u) value |= CpRegPeek(orMask & 0x1FFFu);
  else                      value |= orMask;
  CpRegPoke(idx, value);
  static std::atomic<uint32_t> s_rmw{0};
  const uint32_t n = s_rmw.fetch_add(1) + 1;
  if (n <= 40 || (n % 250) == 0) {
    MCLA_LOG_WARN("CP-REG-RMW #{} idx={:03X} and={:08X} or={:08X} -> {:08X} "
                  "(info={:08X})", n, idx, andMask, orMask, value, info);
  }
  outAdvance = 4u;
  return true;
}

constexpr uint32_t kCpCfExecFirst = 1u;
constexpr uint32_t kCpCfExecLast = 6u;
constexpr uint32_t kCpFetchOpcodeVertexFetch = 0u;

struct CpVertexFetchInstr {
  uint32_t execBlock = 0;
  uint32_t execIndex = 0;
  uint32_t slotIndex = 0;
  uint32_t opcode = 0;
  uint32_t formatXenos = 0;
  uint32_t strideDwords = 0;
  int32_t offsetDwords = 0;
  uint32_t destSwizzle = 0;

  uint32_t dstReg = 0;
  uint32_t dstRegAm = 0;
  uint32_t srcReg = 0;
  uint32_t srcRegAm = 0;
  uint32_t srcSwizzle = 0;
  uint32_t isMiniFetch = 0;
  uint32_t isPredicated = 0;
  uint32_t conditional = 0;

  uint32_t predCondition = 0;
  uint32_t indexRounded = 0;
  uint32_t word1 = 0;
};

struct CpVertexDescriptor {
  uint32_t slotIndex = 0;
  uint32_t baseVa = 0;
  uint32_t sizeBytes = 0;
  uint32_t strideBytes = 0;
  int32_t offsetBytes = 0;
  uint32_t formatXenos = 0;
  uint32_t dxgiFormat = 0;
  uint32_t destSwizzle = 0;
  uint32_t vertexCount = 0;
  uint32_t endian = 0;
  uint32_t miniFetch = 0;
  uint32_t predicated = 0;

  uint32_t elementIndex = 0;
  uint32_t dstReg = 0;
  uint32_t dstRegAm = 0;
  uint32_t srcReg = 0;
  uint32_t srcRegAm = 0;
  uint32_t srcSwizzle = 0;
  uint32_t predCondition = 0;
  uint32_t indexRounded = 0;
  uint32_t conditional = 0;

  bool isKnownFormat = false;
};

uint32_t CpXenosFormatToDxgi(uint32_t fmt, bool *known) {
  *known = true;
  switch (fmt) {

    case 6:  return 28;

    case 7:  return 24;

    case 16: return 26;

    case 17: return 26;

    case 25: return 35;

    case 26: return 11;

    case 31: return 34;

    case 32: return 10;

    case 33: return 42;

    case 34: return 17;

    case 35: return 3;

    case 36: return 41;

    case 37: return 16;

    case 38: return 2;

    case 57: return 6;
    default:

      *known = false;
      return 0u;
  }
}

uint32_t CpXenosFormatBytes(uint32_t fmt) {
  switch (fmt) {
    case 6:  return 4;
    case 7:  return 4;
    case 16: return 4;
    case 17: return 4;
    case 25: return 4;
    case 26: return 8;
    case 31: return 4;
    case 32: return 8;
    case 33: return 4;
    case 34: return 8;
    case 35: return 16;
    case 36: return 4;
    case 37: return 8;
    case 38: return 16;
    case 57: return 12;
    default: return 0u;
  }
}

const char *CpXenosFormatName(uint32_t fmt) {
  switch (fmt) {
    case 0:  return "kUndefined";
    case 6:  return "k_8_8_8_8";
    case 7:  return "k_2_10_10_10";
    case 16: return "k_10_11_11";
    case 17: return "k_11_11_10";
    case 25: return "k_16_16";
    case 26: return "k_16_16_16_16";
    case 31: return "k_16_16_FLOAT";
    case 32: return "k_16_16_16_16_FLOAT";
    case 33: return "k_32";
    case 34: return "k_32_32";
    case 35: return "k_32_32_32_32";
    case 36: return "k_32_FLOAT";
    case 37: return "k_32_32_FLOAT";
    case 38: return "k_32_32_32_32_FLOAT";
    case 57: return "k_32_32_32_FLOAT";
    default: return "kUnknown";
  }
}

inline int32_t CpSignExtend23(uint32_t v) {
  const uint32_t b = v & 0x007FFFFFu;
  return (b & 0x00400000u) ? (static_cast<int32_t>(b) - 0x00800000)
                           : static_cast<int32_t>(b);
}

uint32_t CpDecodeVertexFetchWords(const uint32_t *w, uint32_t capDwords,
                                  CpVertexFetchInstr *out, uint32_t maxOut,
                                  uint32_t *blocksOut);
uint32_t CpDecodeVertexFetchProgram(CpVertexFetchInstr *out, uint32_t maxOut,
                                    uint32_t *blocksOut) {
  if (blocksOut != nullptr) {
    *blocksOut = 0u;
  }
  std::lock_guard<std::mutex> lock(g_microcodeMutex);
  if (!g_microcode[0].present || g_microcode[0].captured == 0u) {
    return 0u;
  }
  return CpDecodeVertexFetchWords(g_microcode[0].dwords,
                                  g_microcode[0].captured, out, maxOut,
                                  blocksOut);
}
uint32_t CpDecodeVertexFetchWords(const uint32_t *w, uint32_t capDwords,
                                  CpVertexFetchInstr *out, uint32_t maxOut,
                                  uint32_t *blocksOut) {
  uint32_t blocks = 0u;
  if (blocksOut != nullptr) {
    *blocksOut = 0u;
  }
  const uint32_t slots = capDwords / 3u;
  const uint32_t maxCf = slots * 2u;

  uint32_t found = 0u;
  for (uint32_t cf_index = 0u; cf_index < maxCf; ++cf_index) {

    const uint32_t base = 3u * (cf_index >> 1);
    if (base + 2u >= capDwords) {
      break;
    }
    const uint32_t p0 = w[base];
    const uint32_t p1 = w[base + 1u];
    const uint32_t p2 = w[base + 2u];
    uint32_t cf0 = 0u;
    uint32_t cf1 = 0u;
    if (cf_index & 1u) {
      cf0 = (p1 >> 16) | (p2 << 16);
      cf1 = p2 >> 16;
    } else {
      cf0 = p0;
      cf1 = p1 & 0xFFFFu;
    }
    const uint32_t cfOp = (cf1 >> 12) & 0xFu;
    if (cfOp < kCpCfExecFirst || cfOp > kCpCfExecLast) {
      continue;
    }
    ++blocks;
    const uint32_t addr = cf0 & 0xFFFu;
    const uint32_t count = (cf0 >> 12) & 0x7u;
    const uint32_t seq = (cf0 >> 16) & 0xFFFu;
    for (uint32_t e = 0u; e < count; ++e) {
      if (((seq >> (e << 1)) & 0x1u) == 0u) {
        continue;
      }
      const uint32_t a = addr + e;
      if (a >= slots) {

        g_vfetchTrunc.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      const uint32_t *t = &w[3u * a];
      const uint32_t op = t[0] & 0x1Fu;
      if (op != kCpFetchOpcodeVertexFetch) {
        continue;
      }
      if (found >= maxOut) {
        break;
      }
      CpVertexFetchInstr &v = out[found];
      v.execBlock = cf_index;
      v.execIndex = e;
      v.opcode = op;

      const uint32_t ci = (t[0] >> 20) & 0x1Fu;
      const uint32_t cs = (t[0] >> 25) & 0x3u;
      const uint32_t merged = ci * 3u + cs;
      v.slotIndex = (merged < 96u) ? merged : 95u;

      v.srcReg = (t[0] >> 5) & 0x3Fu;
      v.srcRegAm = (t[0] >> 11) & 0x1u;
      v.dstReg = (t[0] >> 12) & 0x3Fu;
      v.dstRegAm = (t[0] >> 18) & 0x1u;
      v.srcSwizzle = (t[0] >> 30) & 0x3u;
      v.formatXenos = (t[1] >> 16) & 0x3Fu;
      v.word1 = t[1];
      v.strideDwords = t[2] & 0xFFu;
      v.offsetDwords = CpSignExtend23(t[2] >> 8);
      v.destSwizzle = t[1] & 0xFFFu;
      v.indexRounded = (t[1] >> 15) & 0x1u;
      v.isMiniFetch = (t[1] >> 30) & 0x1u;
      v.isPredicated = (t[1] >> 31) & 0x1u;
      v.predCondition = (t[2] >> 31) & 0x1u;
      v.conditional = (cfOp == 2u) ? 0u : 1u;
      ++found;
    }
  }
  if (blocksOut != nullptr) {
    *blocksOut = blocks;
  }
  return found;
}

uint32_t CpDecodeVertexElementsImpl(const uint32_t *w, uint32_t dwords,
                                         mcla::native::CpVertexElement *out,
                                         uint32_t maxOut) {
  CpVertexFetchInstr instrs[32];
  const uint32_t n = CpDecodeVertexFetchWords(w, dwords, instrs, 32u, nullptr);
  uint32_t made = 0u;
  for (uint32_t i = 0u; i < n && made < maxOut; ++i) {
    const CpVertexFetchInstr &v = instrs[i];
    mcla::native::CpVertexElement &el = out[made];
    el = {};
    el.elementIndex = made;
    el.dstReg = v.dstReg;
    el.dstRegAm = v.dstRegAm;
    el.srcReg = v.srcReg;
    el.srcRegAm = v.srcRegAm;
    el.srcSwizzle = v.srcSwizzle;
    el.dstSwizzle = v.destSwizzle;
    el.slotIndex = v.slotIndex;
    el.strideBytes = v.strideDwords * 4u;
    el.offsetBytes = v.offsetDwords * 4;
    el.miniFetch = v.isMiniFetch;
    el.predicated = v.isPredicated;
    el.conditional = v.conditional;
    el.predCondition = v.predCondition;
    el.indexRounded = v.indexRounded;
    el.fetchWord1 = v.word1;
    bool known = false;
    el.fmt.xenos = v.formatXenos;
    el.fmt.dxgi = CpXenosFormatToDxgi(v.formatXenos, &known);
    el.fmt.bytes = CpXenosFormatBytes(v.formatXenos);
    el.fmt.known = known ? 1u : 0u;
    ++made;
  }
  return made;
}

void CpNoteMicrocodeUnsupported(const char *reason, uint32_t slot,
                                uint32_t physBase, uint32_t sizeWords) {

  static std::atomic<uint32_t> s_none{0};
  static std::atomic<uint32_t> s_unreadable{0};
  const bool unreadable = (std::strcmp(reason, "unreadable") == 0);
  std::atomic<uint32_t> &logCounter = unreadable ? s_unreadable : s_none;
  if (!unreadable) {
    g_vfetchNone.fetch_add(1, std::memory_order_relaxed);
  }
  const uint32_t n = logCounter.fetch_add(1, std::memory_order_relaxed) + 1u;
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN(
        "CP-MICROCODE-UNSUPPORTED #{} reason={} slot={} base={:08X} "
        "sizeWords={} - reason=no-instruction means the captured program was "
        "walked and NO ucode::FetchOpcode::kVertexFetch (==0, ucode.h:532) was "
        "found among the fetch words; reason=unreadable means one WAS found but "
        "its stride/format/offset could not be resolved. The field layout is "
        "gpu/ucode.h:745-777 (stride:8 dword_2[0..7], offset:23 dword_2[8..30], "
        "format:6 dword_1[16..21], dst_swiz:12 dword_1[0..11]).",
        n, reason, slot, physBase, sizeWords);
  }

  g_microcodeUnsup.fetch_add(1, std::memory_order_relaxed);
}

uint32_t CpDecodeVertexFetchSlots(CpVertexFetchSlot *out, uint32_t maxOut) {

  uint32_t found = 0;
  for (uint32_t i = 0; i < 96u; ++i) {
    if (found >= maxOut) {
      break;
    }
    const uint32_t d0 = CpRegPeek(kRegFetchVbFirst + 2u * i);
    const uint32_t d1 = CpRegPeek(kRegFetchVbFirst + 2u * i + 1u);
    const uint32_t type = d0 & 0x3u;
    if (type != 3u) {
      continue;
    }
    CpVertexFetchSlot &s = out[found];
    s.index = i;
    s.type = type;
    s.address = d0 >> 2;
    s.endian = d1 & 0x3u;
    s.sizeWords = (d1 >> 2) & 0x00FFFFFFu;
    s.physBase = s.address << 2;

    s.vaBase = CpPhysToPoolVa(s.physBase, "FETCHVB-CONSTANTS");
    s.sizeBytes = static_cast<uint64_t>(s.sizeWords) << 2;
    ++found;
  }
  return found;
}

bool CpReadVertexFetchSlot(uint32_t index, CpVertexFetchSlot *out) {
  if (index >= 96u) {
    return false;
  }

  const uint32_t d0 = CpRegPeek(kRegFetchVbFirst + 2u * index);
  const uint32_t d1 = CpRegPeek(kRegFetchVbFirst + 2u * index + 1u);
  const uint32_t type = d0 & 0x3u;
  if (type != 3u) {
    return false;
  }
  out->index = index;
  out->type = type;
  out->address = d0 >> 2;
  out->endian = d1 & 0x3u;
  out->sizeWords = (d1 >> 2) & 0x00FFFFFFu;
  out->physBase = out->address << 2;

  out->vaBase = CpPhysToPoolVa(out->physBase, "FETCHVB-SLOT");
  out->sizeBytes = static_cast<uint64_t>(out->sizeWords) << 2;
  return true;
}

uint32_t CpDecodeVertexDescriptor(CpVertexDescriptor *out, uint32_t maxOut,
                                  uint32_t vertexCount, const char *why,
                                  uint32_t *blocksOut) {
  CpVertexFetchInstr instrs[32];
  const uint32_t n = CpDecodeVertexFetchProgram(instrs, 32u, blocksOut);
  if (n == 0u) {
    return 0u;
  }
  g_vfetchFound.fetch_add(n, std::memory_order_relaxed);
  uint32_t made = 0u;
  static std::atomic<uint32_t> s_desc{0};
  const uint32_t d = s_desc.fetch_add(1, std::memory_order_relaxed) + 1u;
  for (uint32_t i = 0u; i < n; ++i) {
    const CpVertexFetchInstr &v = instrs[i];
    CpVertexFetchSlot slot;
    if (!CpReadVertexFetchSlot(v.slotIndex, &slot)) {

      const uint32_t c =
          g_vfetchUnreadable.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (c <= 8u || (c % 200u) == 0u) {
        MCLA_LOG_WARN(
            "CP-FETCHVB-INSTR #{} why={} vfetch={} slot={} could-not-resolve - "
            "a kVertexFetch was decoded (opcode=0, ucode.h:532) naming the "
            "fetch-constant slot above, but that slot does not decode to "
            "FetchConstantType::kVertex (xenos.h:1106) in the 0x4800 block.",
            c, why, i, v.slotIndex);
      }
      continue;
    }
    if (made >= maxOut) {
      break;
    }
    CpVertexDescriptor &o = out[made];
    o.slotIndex = v.slotIndex;
    o.baseVa = slot.vaBase;
    o.sizeBytes = static_cast<uint32_t>(slot.sizeBytes);
    o.strideBytes = v.strideDwords * 4u;
    o.offsetBytes = v.offsetDwords * 4;
    o.formatXenos = v.formatXenos;
    o.dxgiFormat = CpXenosFormatToDxgi(v.formatXenos, &o.isKnownFormat);
    o.destSwizzle = v.destSwizzle;
    o.vertexCount = vertexCount;
    o.endian = slot.endian;
    o.miniFetch = v.isMiniFetch;
    o.predicated = v.isPredicated;

    o.elementIndex = made;
    o.dstReg = v.dstReg;
    o.dstRegAm = v.dstRegAm;
    o.srcReg = v.srcReg;
    o.srcRegAm = v.srcRegAm;
    o.srcSwizzle = v.srcSwizzle;
    o.predCondition = v.predCondition;
    o.indexRounded = v.indexRounded;
    o.conditional = v.conditional;
    ++made;
    if (v.strideDwords == 0u) {
      g_vfetchStride0.fetch_add(1, std::memory_order_relaxed);
    }
    if (!o.isKnownFormat) {
      g_vfetchBadFmt.fetch_add(1, std::memory_order_relaxed);
    }
    if (d <= 8u || (d % 200u) == 0u) {
      MCLA_LOG_WARN(
          "CP-FETCHVB-DESC #{} why={} instr={} execBlock={} execIndex={} "
          "slot={} vaBase={:08X} physBase={:08X} sizeBytes={} "
          "strideDwords={} strideBytes={} offsetDwords={} offsetBytes={} "
          "vf={}({}) dxgi={} dstSwizzle={:03X} miniFetch={} predicated={} "
          "conditional={} vertexCount={} endian={}",
          d, why, i, v.execBlock, v.execIndex, v.slotIndex, o.baseVa,
          slot.physBase, o.sizeBytes, v.strideDwords, o.strideBytes,
          v.offsetDwords, o.offsetBytes, v.formatXenos,
          CpXenosFormatName(v.formatXenos), o.dxgiFormat, o.destSwizzle,
          v.isMiniFetch, v.isPredicated, v.conditional, vertexCount, o.endian);
    }
    g_vfetchDecoded.fetch_add(1, std::memory_order_relaxed);
  }
  return made;
}

void CpReportVertexFetchSlots(const char *why) {
  const uint32_t nFetch =
      g_fetchVbWrites.load(std::memory_order_relaxed);
  if (nFetch == 0u) {
    const uint32_t n =
        g_fetchVbNoVertex.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (n <= 8u || (n % 200u) == 0u) {
      MCLA_LOG_WARN(
          "CP-FETCHVB-DECODE #{} why={} slots=0 fetchVbWrites=0 - the block "
          "0x4800-0x48BF has never been written, so there is no vertex "
          "descriptor to decode. NOT a scan result; an absent fact.",
          n, why);
    }
    return;
  }
  CpVertexFetchSlot slots[8];
  const uint32_t n = CpDecodeVertexFetchSlots(slots, 8u);
  g_fetchVbSlots.fetch_add(n, std::memory_order_relaxed);
  if (n == 0u) {
    const uint32_t c =
        g_fetchVbNoVertex.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (c <= 8u || (c % 200u) == 0u) {
      MCLA_LOG_WARN(
          "CP-FETCHVB-DECODE #{} why={} slots=0 fetchVbWrites={} - the block "
          "IS written, but no slot decodes to FetchConstantType::kVertex, so "
          "these are texture/loop constants sharing the window, not a vertex "
          "stream.",
          c, why, nFetch);
    }
    return;
  }
  static std::atomic<uint32_t> s_dec{0};
  const uint32_t d = s_dec.fetch_add(1, std::memory_order_relaxed) + 1u;
  for (uint32_t i = 0; i < n; ++i) {
    const CpVertexFetchSlot &s = slots[i];
    if (d <= 8u || (d % 200u) == 0u) {
      MCLA_LOG_WARN(
          "CP-FETCHVB-DECODE #{} why={} slot={} endian={} physBase={:08X} "
          "vaBase={:08X} sizeWords={} sizeBytes={} addressInDwords={} "
          "count=UNKNOWN stride=UNKNOWN format=UNKNOWN",
          d, why, s.index, s.endian, s.physBase, s.vaBase, s.sizeWords,
          s.sizeBytes, s.address);
    }
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    const bool inRange =
        (s.sizeBytes == 0u) || mem.IsValid(s.vaBase, s.sizeBytes);
    if (inRange) {
      g_fetchVbDecoded.fetch_add(1, std::memory_order_relaxed);
    } else {
      const uint32_t c =
          g_fetchVbUndecodable.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (c <= 8u || (c % 200u) == 0u) {
        MCLA_LOG_WARN("CP-FETCHVB-OUT-OF-RANGE #{} slot={} vaBase={:08X} "
                      "sizeBytes={} (descriptor decoded but the range is not "
                      "in the guest window - NOT read)",
                      c, s.index, s.vaBase, s.sizeBytes);
      }
    }
  }

  if (!(g_microcodeHave.load(std::memory_order_relaxed) & 0x1u)) {
    return;
  }
  uint32_t blocks = 0u;
  CpVertexDescriptor desc[8];

  const uint32_t nDesc = CpDecodeVertexDescriptor(desc, 8u, 0u, why, &blocks);
  if (nDesc == 0u) {

    if (blocks == 0u) {
      CpNoteMicrocodeUnsupported("no-instruction", slots[0].index,
                                 slots[0].physBase, slots[0].sizeWords);
    } else {

      if (g_vfetchUnreadable.load(std::memory_order_relaxed) == 0u) {
        CpNoteMicrocodeUnsupported("no-instruction", slots[0].index,
                                   slots[0].physBase, slots[0].sizeWords);
      }
    }
  }
}

void CpNoteMicrocodeIdentity(uint32_t type, uint32_t total, uint32_t w0,
                             uint32_t w1) {
  struct Seen { uint32_t type, total, w0, w1; };
  static Seen seen[32]{};
  static uint32_t seenN = 0;
  for (uint32_t i = 0; i < seenN; ++i) {
    if (seen[i].type == type && seen[i].total == total && seen[i].w0 == w0 &&
        seen[i].w1 == w1) {
      return;
    }
  }
  if (seenN >= 32u) {
    return;
  }
  seen[seenN] = {type, total, w0, w1};
  const uint32_t id = ++seenN;
  MCLA_LOG_WARN(
      "CP-MICROCODE #{} shader={} totalDwords={} triples={} first={:08X} "
      "{:08X} distinct={} (F-612: the program is CAPTURED and retained, not "
      "discarded; no instruction field is decoded here)",
      id, type, total, total / 3u, w0, w1, seenN);
}

bool CpExecImLoad(uint32_t byteAddr, uint32_t count, uint32_t &outAdvance,
                  bool immediate) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t d0 = 0, hdr1 = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &d0) ||
      !mem.ReadU32BE(byteAddr + 8u, &hdr1)) {
    return false;
  }

  const uint32_t type = d0 & 0x3u;
  const uint32_t srcPhys = immediate ? 0u : (d0 & ~0x3u);
  const uint32_t start = hdr1 >> 16;
  const uint32_t sizeDwords = hdr1 & 0xFFFFu;

  static std::atomic<uint32_t> s_im{0};
  const uint32_t n = s_im.fetch_add(1, std::memory_order_relaxed) + 1u;

  if (start != 0u) {
    g_imLoadStartSet.fetch_add(1, std::memory_order_relaxed);
    if (n <= 8u || (n % 50u) == 0u) {
      MCLA_LOG_WARN("CP-IM-LOAD #{} op=0x{:02X} start={} (non-zero: upstream "
                    "asserts start==0, command_processor.cc:1540,:1571) - "
                    "program NOT loaded",
                    n, immediate ? 0x2Bu : 0x27u, start);
    }
    outAdvance = count + 1u;
    return true;
  }
  if (type > 1u) {
    g_imLoadBadType.fetch_add(1, std::memory_order_relaxed);
    if (n <= 8u || (n % 50u) == 0u) {
      MCLA_LOG_WARN("CP-IM-LOAD #{} op=0x{:02X} shader_type={} (only 0=kVertex "
                    "and 1=kPixel exist, xenos.h:33-36; upstream returns false, "
                    ":1552-1554) - program NOT loaded",
                    n, immediate ? 0x2Bu : 0x27u, type);
    }
    outAdvance = count + 1u;
    return true;
  }
  if (sizeDwords == 0u) {
    g_imLoadZeroSize.fetch_add(1, std::memory_order_relaxed);
    if (n <= 8u || (n % 50u) == 0u) {
      MCLA_LOG_WARN("CP-IM-LOAD #{} op=0x{:02X} shader={} size_dwords=0 "
                    "(empty program) - nothing captured",
                    n, immediate ? 0x2Bu : 0x27u, type);
    }
    outAdvance = count + 1u;
    return true;
  }

  uint32_t bodyAddr = 0;
  uint32_t shownAddr = 0;
  bool kernelForm = false;
  bool ok = false;
  if (immediate) {

    bodyAddr = byteAddr + 12u;
    shownAddr = 0u;

    if (count >= 2u && (count - 2u) >= sizeDwords) {
      const uint64_t end = static_cast<uint64_t>(bodyAddr) +
                           (static_cast<uint64_t>(sizeDwords) << 2);
      if (end <= 0x100000000ull) {
        ok = mem.IsValid(bodyAddr, static_cast<size_t>(sizeDwords) << 2);
      }
    }
    if (!ok && n <= 8u) {
      MCLA_LOG_WARN("CP-IM-LOAD #{} op=0x2B shader={} size_dwords={} "
                    "packet_count={} at {:08X} - body does not fit the packet "
                    "or is unreadable; NOT captured",
                    n, type, sizeDwords, count, bodyAddr);
    }
  } else {
    shownAddr = srcPhys;

    const uint32_t kernel = CpPhysToPoolVa(srcPhys, "IM-LOAD");
    const uint64_t bytes = static_cast<uint64_t>(sizeDwords) << 2;
    const uint64_t end = static_cast<uint64_t>(srcPhys) + bytes;
    const bool poolArm = (kernel != 0u) && (kernel != srcPhys) &&
                         end <= 0x100000000ull &&
                         mem.IsValid(kernel, static_cast<size_t>(bytes));
    if (poolArm) {
      bodyAddr = kernel;
      kernelForm = true;
      ok = true;
    } else if (end <= 0x100000000ull &&
               mem.IsValid(srcPhys, static_cast<size_t>(bytes))) {
      bodyAddr = srcPhys;
      ok = true;
    }
    if (!ok && n <= 8u) {
      MCLA_LOG_WARN("CP-IM-LOAD #{} op=0x27 shader={} phys={:08X} "
                    "size_dwords={} - neither the pool byte {:08X} nor the raw "
                    "physical {:08X} is readable for {} bytes; NOT captured",
                    n, type, srcPhys, sizeDwords, kernel, srcPhys, sizeDwords);
    }
  }
  if (!ok) {
    g_imLoadUnreadable.fetch_add(1, std::memory_order_relaxed);
    outAdvance = count + 1u;
    return true;
  }

  const uint32_t want =
      (sizeDwords < kMicrocodeCaptureDwords) ? sizeDwords : kMicrocodeCaptureDwords;
  CpMicrocodeImage img{};
  img.present = 1u;
  img.type = type;
  img.srcPhys = shownAddr;
  img.srcVA = bodyAddr;
  img.vaIsKernel = kernelForm ? 1u : 0u;
  img.totalDwords = sizeDwords;
  img.embedded = immediate ? 1u : 0u;
  uint32_t captured = 0;
  for (uint32_t i = 0; i < want; ++i) {
    uint32_t w = 0;
    if (!mem.ReadU32BE(bodyAddr + i * 4u, &w)) {
      break;
    }
    img.dwords[i] = w;
    ++captured;
  }
  img.captured = captured;
  if (sizeDwords > want) {
    g_imLoadTruncated.fetch_add(1, std::memory_order_relaxed);
  }
  {
    std::lock_guard<std::mutex> lock(g_microcodeMutex);
    g_microcode[type] = img;
  }
  g_imLoadDwords.fetch_add(captured, std::memory_order_relaxed);
  if (type == 0u) {
    g_imLoadVertex.fetch_add(1, std::memory_order_relaxed);
    g_microcodeHave.fetch_or(0x1u, std::memory_order_relaxed);
  } else {
    g_imLoadPixel.fetch_add(1, std::memory_order_relaxed);
    g_microcodeHave.fetch_or(0x2u, std::memory_order_relaxed);
  }
  if (immediate) {
    g_imLoadImmediate.fetch_add(1, std::memory_order_relaxed);
  }
  CpNoteMicrocodeIdentity(type, sizeDwords,
                          captured > 0u ? img.dwords[0] : 0u,
                          captured > 1u ? img.dwords[1] : 0u);

  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN(
        "CP-IM-LOAD #{} op=0x{:02X} shader={} rawArg0={:08X} totalDwords={} "
        "triples={} captured={} at {:08X} (phys={:08X} kernelForm={}) "
        "first={:08X} {:08X} {:08X} vertexLoads={} pixelLoads={} unreadable={} "
        "zeroSize={} startSet={} truncated={}",
        n, immediate ? 0x2Bu : 0x27u, type, d0, sizeDwords, sizeDwords / 3u,
        captured, bodyAddr, shownAddr, kernelForm ? 1 : 0,
        captured > 0u ? img.dwords[0] : 0u, captured > 1u ? img.dwords[1] : 0u,
        captured > 2u ? img.dwords[2] : 0u,
        g_imLoadVertex.load(std::memory_order_relaxed),
        g_imLoadPixel.load(std::memory_order_relaxed),
        g_imLoadUnreadable.load(std::memory_order_relaxed),
        g_imLoadZeroSize.load(std::memory_order_relaxed),
        g_imLoadStartSet.load(std::memory_order_relaxed),
        g_imLoadTruncated.load(std::memory_order_relaxed));

    constexpr uint32_t kCpShaderBodyDumpDwords = 64u;
    const char *stageName = (type == 0u) ? "kVertex" : "kPixel";
    const uint32_t printN =
        (captured < kCpShaderBodyDumpDwords) ? captured : kCpShaderBodyDumpDwords;
    std::string hexBody;
    hexBody.reserve(static_cast<size_t>(printN) * 9u);
    for (uint32_t i = 0; i < printN; ++i) {

      char word[9];
      std::snprintf(word, sizeof(word), "%08x", img.dwords[i]);
      if (i != 0u) {
        hexBody.push_back(' ');
      }
      hexBody.append(word, 8);
    }
    MCLA_LOG_WARN(
        "CP-SHADER-BODY #{} op=0x{:02X} stage={} totalDwords={} captured={} "
        "capturedBytes={} captureTruncated={} printDwords={} printOmitted={} "
        "loads={} at={:08X} phys={:08X} kernelForm={} embedded={} body=[{}]",
        n, immediate ? 0x2Bu : 0x27u, stageName, sizeDwords, captured,
        captured * 4u, captured < sizeDwords ? 1 : 0, printN,
        captured - printN,
        g_imLoadVertex.load(std::memory_order_relaxed) +
            g_imLoadPixel.load(std::memory_order_relaxed),
        bodyAddr, shownAddr, kernelForm ? 1 : 0, immediate ? 1 : 0, hexBody);
  }
  outAdvance = count + 1u;
  return true;
}

uint32_t CpVertexMicrocodeDwords() {
  std::lock_guard<std::mutex> lock(g_microcodeMutex);
  return g_microcode[0].present ? g_microcode[0].captured : 0u;
}

constexpr uint32_t kPm4XeSwap = 0x64;
constexpr uint32_t kPm4SetConstant = 0x2D;
constexpr uint32_t kPm4SetConstant2 = 0x55;

bool CpExecSetConstant(uint32_t byteAddr, uint32_t count, bool isTwo,
                       uint32_t &outAdvance) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t offType = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &offType)) {
    return false;
  }
  uint32_t index = 0, type = 0;
  if (isTwo) {
    index = offType & 0xFFFFu;
    type = 9;
  } else {
    index = offType & 0x7FFu;
    type = (offType >> 16) & 0xFFu;
    switch (type) {
    case 0: index += 0x4000u; break;
    case 1: index += 0x4800u; break;
    case 2: index += 0x4900u; break;
    case 3: index += 0x4908u; break;
    case 4: index += 0x2000u; break;
    default: break;
    }
  }
  MCLA_LOG_WARN("CP-SETCONST-ENTER op={} isTwo={} type={} offType={:08X} index={:04X} count={} addr={:08X}",
                isTwo ? 0x55 : 0x2D, isTwo ? 1:0, type, offType, index, count, byteAddr);
  uint32_t stored = 0, dropped = 0;
  const uint32_t nData = (count > 0u) ? count - 1u : 0u;
  const uint32_t nCap = (nData > 2048u) ? 2048u : nData;
  for (uint32_t i = 0; i < nCap; ++i) {
    uint32_t data = 0;
    if (!mem.ReadU32BE(byteAddr + 8u + i * 4u, &data)) {
      break;
    }
    const uint32_t idx = index + i;
    if (idx < kXenosRegCount) {
      CpRegPoke(idx, data);
      ++stored;
    } else {
      ++dropped;
    }
  }
  static std::atomic<uint32_t> s_sc{0};
  const uint32_t n = s_sc.fetch_add(1) + 1;
  if (nData > nCap) {
    const uint32_t cn = g_setConstCapHits.fetch_add(1, std::memory_order_relaxed) + 1;
    MCLA_LOG_WARN("CP-SETC-CAP #{} {} type={} base={:04X} ndata={} stored={} "
                  "TRUNCATED={} (cap 2048 dwords)", cn, isTwo ? "2" : "1",
                  type, index, nData, stored, nData - nCap);
  }
  if (n <= 50 || (n % 100) == 0 || (index >= kRegFetchVbFirst && index < kRegFetchVbLast)) {
    MCLA_LOG_WARN("CP-SETCONST #{} {} type={} base={:04X} ndata={} stored={} "
                  "dropped={} first={:08X} isFetch={}",
                  n, isTwo ? "2" : "1", type, index, nData, stored, dropped,
                  (stored > 0u) ? CpRegPeek(index) : 0u,
                  (index >= kRegFetchVbFirst && index < kRegFetchVbLast) ? 1:0);
  }
  outAdvance = count + 1u;
  return true;
}

struct RingState {

  uint32_t baseGuestVA = 0;
  uint32_t capDwords = 0;

  char id = '?';

  std::atomic<uint32_t> rptrIndex{0};
  std::atomic<uint32_t> lastDoorbellWptr{0xFFFFFFFFu};
  std::atomic<uint32_t> writebackVA{0};
  std::atomic<uint32_t> writebackNativeVA{0};
  std::atomic<uint32_t> writebackRaw{0};
  std::atomic<bool> initialized{false};
  std::atomic<bool> writebackEnabled{false};
  std::atomic<bool> draining{false};

  uint64_t EndByte() const { return baseGuestVA + uint64_t(capDwords) * 4u; }
};

constexpr size_t kMaxRings = 4;
constexpr uint32_t kInvalidSlot = 0xFFFFFFFFu;
RingState g_rings[kMaxRings];
std::mutex g_ringMutex;
std::atomic<uint32_t> g_primarySlot{
    kInvalidSlot};
std::atomic<uint32_t> g_nextRingId{0};

std::atomic<uint32_t> g_pushWatermark{0};
std::atomic<uint32_t> g_progressBlk{0};

struct PendingConsume {
  uint32_t startVA;
  uint32_t endVA;
  uint32_t dwords;
};
std::mutex g_pendingMutex;
std::vector<PendingConsume> g_pendingWindows;
std::atomic<uint32_t> g_producedEnd{0};
std::atomic<uint32_t> g_consumedEnd{0};

std::atomic<uint32_t> g_progressPending{0};
void AccumProgress(uint32_t dwords) {
  if (dwords != 0) {
    g_progressPending.fetch_add(dwords, std::memory_order_relaxed);
  }
}
static uint32_t SubmitterBlock() {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t blk = 0;
  if (const PPCContext *c = GetPPCContext()) {
    const uint32_t tls = c->r13.u32;
    uint32_t b = 0;
    if (tls != 0 && mem.ReadU32BE(tls + 256, &b)) {
      blk = b;
    }
  }
  if (blk == 0) {
    blk = g_progressBlk.load(std::memory_order_relaxed);
  }
  return blk;
}

uint32_t FlushProgressAtVblank() {
  const uint32_t add = g_progressPending.exchange(0, std::memory_order_acq_rel);
  if (add == 0) {
    return 0;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t blk = SubmitterBlock();
  if (blk == 0) {
    static std::atomic<uint32_t> s_flushNoBlk{0};
    const uint32_t nb = s_flushNoBlk.fetch_add(1) + 1;
    if (nb <= 8 || (nb % 500) == 0) {
      MCLA_LOG_WARN("CP: PROGRESS-FLUSH #{} blk=0 (no TLS page and no "
                    "cached submitter block) - retrying later",
                    nb);
    }
    g_progressPending.fetch_add(add, std::memory_order_relaxed);
    return 0;
  }
  uint32_t cur = 0;
  if (mem.ReadU32BE(blk + 88, &cur)) {
    (void)mem.WriteU32BE(blk + 88, cur + add);
  }
  static std::atomic<uint32_t> s_flush{0};
  const uint32_t n = s_flush.fetch_add(1) + 1;
  if (n <= 12 || (n % 200) == 0) {
    MCLA_LOG_INFO("CP: PROGRESS-FLUSH #{} +{} -> {}", n, add, cur + add);
  }
  return add;
}

std::atomic<int> g_deferredMode{0};
std::atomic<uint32_t> g_pendingRingWptr{
    0xFFFFFFFFu};

std::atomic<uint32_t> g_gpuIdAddr{0};
std::atomic<uint32_t> g_scbToken{1};

void ScbNoteConsumption() {
  g_scbToken.fetch_add(1, std::memory_order_relaxed);
}

bool DeferredConsumeEnabled() {
  int mode = g_deferredMode.load(std::memory_order_acquire);
  if (mode != 0) {
    return mode == 2;
  }
  const char *e = std::getenv("cp_deferred_consume_experiment");
  const bool on = e != nullptr && e[0] == '1';
  if (g_deferredMode.compare_exchange_strong(mode, on ? 2 : 1)) {
    MCLA_LOG_WARN("CP: deferred-consumption experiment {} (diagnostic only)",
                  on ? "ENABLED" : "disabled");
  }
  return on;
}

inline uint32_t PhysToKernelVA(uint32_t addr) {
  return addr < 0x20000000u ? (addr | 0xC0000000u) : addr;
}

int FindRingSlotLocked(uint32_t base, uint32_t capDwords) {
  for (size_t i = 0; i < kMaxRings; ++i) {
    const RingState &r = g_rings[i];
    if (r.initialized.load(std::memory_order_acquire) &&
        r.baseGuestVA == base && r.capDwords == capDwords) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

RingState *PrimaryRing() {
  const uint32_t slot = g_primarySlot.load(std::memory_order_acquire);
  if (slot >= kMaxRings)
    return nullptr;
  RingState &r = g_rings[slot];
  return r.initialized.load(std::memory_order_acquire) ? &r : nullptr;
}

constexpr size_t kMaxDevices = 4;
std::atomic<uint32_t> g_devices[kMaxDevices]{};
static std::atomic<uint32_t> s_attachedCount{0};

template <typename Fn> void ForEachDevice(Fn &&fn) {
  for (auto &slot : g_devices) {
    if (const uint32_t dev = slot.load(std::memory_order_relaxed); dev != 0) {
      fn(dev);
    }
  }
}

std::atomic<uint64_t> g_drainCount{0};
std::atomic<uint64_t> g_swapCount{0};
std::atomic<uint64_t> g_doorbellCount{0};

uint32_t ReadRingU32(const RingState &ring, uint32_t dwordIndex) {
  const uint32_t addr = ring.baseGuestVA + dwordIndex * 4u;
  uint32_t v = 0;
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(addr, &v);
  return v;
}

void WarnWritebackOverlap(RingState &ring) {
  const uint32_t targets[2] = {
      ring.writebackVA.load(std::memory_order_relaxed),
      ring.writebackNativeVA.load(std::memory_order_relaxed)};
  for (uint32_t i = 0; i < 2u; ++i) {
    const uint32_t wb = targets[i];
    if (wb == 0 || (i == 1u && wb == targets[0]))
      continue;
    for (auto &other : g_rings) {
      if (!other.initialized.load(std::memory_order_acquire))
        continue;
      if (wb >= other.baseGuestVA && wb < other.EndByte()) {
        static std::atomic<bool> warnedLegacy{false}, warnedNative{false};
        std::atomic<bool> &warned = i == 0u ? warnedLegacy : warnedNative;
        if (!warned.exchange(true)) {
          MCLA_LOG_WARN("CP: RING {} {} writeback {:08X} lies inside RING {} "
                        "body [{:08X},{:08X}) - rptr publishes will land "
                        "in ring memory",
                        ring.id, i == 0u ? "legacy" : "native", wb, other.id,
                        other.baseGuestVA, other.EndByte());
        }
        break;
      }
    }
  }
}

namespace {
struct GuestPub {
  uint32_t dev;
  uint32_t count;
};
std::mutex g_pubMutex;
std::vector<GuestPub> g_pubStates;
}

static bool NativeRptrViewEnabled() {
  static const bool disabled = [] {
    const char *e = std::getenv("MCLA_NO_NATIVE_RPTR_VIEW");
    return e && e[0] == '1';
  }();
  return !disabled && !mcla::gnh::Pm4SubmitsDraws();
}

void PublishRptr(RingState &ring) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t rptr = ring.rptrIndex.load(std::memory_order_relaxed);
  const uint32_t wb = ring.writebackVA.load(std::memory_order_relaxed);
  const uint32_t nativeWb = NativeRptrViewEnabled()
                                ? ring.writebackNativeVA.load(std::memory_order_relaxed)
                                : 0u;
  if (!ring.writebackEnabled.load(std::memory_order_acquire))
    return;

  uint32_t legacyCur = 0, mirror = rptr;
  bool legacyWriteOk = true;
  if (wb != 0) {
    (void)mem.ReadU32BE(wb, &legacyCur);
    mirror = (rptr >= legacyCur) ? rptr : legacyCur;
    if (mirror != legacyCur)
      legacyWriteOk = mem.WriteU32BE(wb, mirror);
  }
  bool legacyReadOk = nativeWb != 0 && wb != 0 && mem.ReadU32BE(wb, &mirror);

  if (nativeWb != 0) {
    uint32_t nativeBefore = 0, nativeAfter = mirror;
    const bool nativeReadOk = mem.ReadU32BE(nativeWb, &nativeBefore);
    bool nativeWriteOk = legacyWriteOk;
    bool nativeVerified = nativeReadOk && nativeBefore == mirror;
    if (nativeWb != wb && (!nativeReadOk || nativeBefore != mirror)) {
      nativeWriteOk = mem.WriteU32BE(nativeWb, mirror);
      uint32_t readBack = 0;
      nativeVerified = nativeWriteOk && mem.ReadU32BE(nativeWb, &readBack) &&
                       readBack == mirror;
      nativeAfter = mirror;
    } else if (nativeReadOk) {
      nativeAfter = nativeBefore;
    }
    static std::atomic<uint32_t> s_nativeRptrPub{0};
    const uint32_t n =
        s_nativeRptrPub.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (n <= 8u || (n % 500u) == 0u) {
      MCLA_LOG_INFO("CP-NATIVE-RPTR-PUB #{} ring={} raw={:08X} legacy={:08X} "
                    "native={:08X} rptr={} mirror={:08X} legacyReadOk={} "
                    "nativeBefore={:08X} nativeAfter={:08X} writeOk={} "
                    "verified={}",
                    n, ring.id, ring.writebackRaw.load(std::memory_order_relaxed),
                    wb, nativeWb, rptr, mirror, legacyReadOk ? 1 : 0,
                    nativeBefore, nativeAfter, nativeWriteOk ? 1 : 0,
                    nativeVerified ? 1 : 0);
    }
  }
}

void LogType3Unhandled(uint32_t opcode, uint32_t count, uint32_t headerAddr,
                       int depth) {
  static std::atomic<uint32_t> totals[128]{};
  const uint32_t idx = opcode & 0x7Fu;
  const uint32_t n = totals[idx].fetch_add(1, std::memory_order_relaxed) + 1u;
  const uint32_t all =
      g_t3Unhandled.fetch_add(1, std::memory_order_relaxed) + 1u;

  if (all <= 8u || (all % 4096u) == 0u) {
    MCLA_LOG_WARN("CP-T3-UNHANDLED op=0x{:02X} thisOp={} allUnhandled={} "
                  "(a soak reaching this line has a packet this CP does not "
                  "implement; see CP-T3-CENSUS for the per-opcode breakdown)",
                  idx, n, all);
  }
  if (n > 3u && (n % 512u) != 0u) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t a[6] = {0, 0, 0, 0, 0, 0};
  for (uint32_t i = 0; i < 6u && i < count; ++i)
    (void)mem.ReadU32BE(headerAddr + 4u + i * 4u, &a[i]);
  MCLA_LOG_WARN("CP-T3-CENSUS op=0x{:02X} #{} count={} depth={} addr={:08X} "
                "args={:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                idx, n, count, depth, headerAddr, a[0], a[1], a[2], a[3], a[4],
                a[5]);
}

constexpr uint32_t kPm4MeInit = 0x48;
constexpr uint32_t kPm4IndirectBuffer = 0x3F;
constexpr uint32_t kPm4MemWrite = 0x3D;

constexpr uint32_t kPm4ImLoad = 0x27;
constexpr uint32_t kPm4ImLoadImmediate = 0x2B;
constexpr uint32_t kPm4DrawIndx = 0x22;
constexpr uint32_t kPm4DrawIndx2 = 0x36;

constexpr uint32_t kPm4RegToMem = 0x3E;
constexpr uint32_t kPm4WaitRegMem = 0x3C;
constexpr uint32_t kPm4EventWriteShd = 0x58;
constexpr uint32_t kPm4EventWrite = 0x46;

constexpr uint32_t kPm4InvalidateState = 0x3B;
constexpr uint32_t kPm4SetBinMaskLo = 0x60;
constexpr uint32_t kPm4SetBinMaskHi = 0x61;
constexpr uint32_t kPm4SetBinSelectLo = 0x62;
constexpr uint32_t kPm4SetBinSelectHi = 0x63;

constexpr uint32_t kPm4CondWrite = 0x45;

constexpr uint32_t kPm4Interrupt = 0x54;

std::atomic<uint64_t> g_binMask{0xFFFFFFFFull};
std::atomic<uint64_t> g_binSelect{0xFFFFFFFFull};

std::atomic<uint32_t> g_binRegWrites{0};
std::atomic<uint32_t> g_predicateSkips{0};
std::atomic<uint32_t> g_predicateGated{0};

std::atomic<uint32_t> g_type1Seen{0};
std::atomic<uint32_t> g_type1Unreadable{0};
std::atomic<uint32_t> g_invalidateState{0};
constexpr uint32_t kRegVgtEventInitiator = 0x21F9u;

inline uint32_t DrawInitiatorField(uint32_t v, uint32_t shift, uint32_t bits) {
  return (v >> shift) & ((1u << bits) - 1u);
}

inline uint32_t GpuSwap32(uint32_t value, uint32_t endianBits) {
  switch (endianBits & 0x3) {
  case 1:
    return ((value << 8) & 0xFF00FF00u) | ((value >> 8) & 0x00FF00FFu);
  case 2:
    return ((value >> 24) & 0xFFu) | ((value >> 8) & 0xFF00u) |
           ((value << 8) & 0xFF0000u) | ((value << 24) & 0xFF000000u);
  case 3:

    return ((value >> 16) & 0xFFFFu) | (value << 16);
  default:
    return value;
  }
}

inline uint32_t CpByteSwap32(uint32_t v) { return GpuSwap32(v, 2u); }

inline bool CpWriteU32Raw(uint32_t guestVa, uint32_t rawValue) {
  return mcla::kernel::GuestMemoryHeap::Instance().WriteU32BE(
      guestVa, CpByteSwap32(rawValue));
}

inline bool CpReadU32Raw(uint32_t guestVa, uint32_t *outRaw) {
  uint32_t beVal = 0;
  if (!mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(guestVa, &beVal)) {
    return false;
  }
  *outRaw = CpByteSwap32(beVal);
  return true;
}

bool CpExecRegToMem(uint32_t byteAddr, uint32_t count, uint32_t &outAdvance) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t n = g_r2mSeen.fetch_add(1, std::memory_order_relaxed) + 1u;
  outAdvance = count + 1u;
  if (count < 2u) {
    return true;
  }
  uint32_t regAddr = 0, memWord = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &regAddr) ||
      !mem.ReadU32BE(byteAddr + 8u, &memWord)) {
    g_r2mUnreadable.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  if (regAddr >= kXenosRegCount) {

    const uint32_t r =
        g_r2mRefusedReg.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (r <= 8u || (r % 200u) == 0u) {
      MCLA_LOG_WARN("CP-REG2MEM-REFUSE #{} reg={:08X} is outside the "
                    "{:X}-dword register file (command_processor.cc:1080 "
                    "asserts; CpRegPeek would answer 0). NOTHING stored - "
                    "upstream's assert is a host crash, ours is a count",
                    r, regAddr, kXenosRegCount);
    }
    return true;
  }
  const uint32_t value = CpRegPeek(regAddr);
  const uint32_t dst = memWord & ~0x3u;

  const uint32_t dstVa = CpPhysToPoolVa(dst, "REG2MEM");

  const uint32_t swapped = GpuSwap32(value, memWord & 0x3u);

  uint32_t cur = 0;
  if (dstVa == 0u) {

    g_r2mUnreadable.fetch_add(1, std::memory_order_relaxed);
  } else if (CpReadU32Raw(dstVa, &cur) && cur == swapped) {
    g_r2mSame.fetch_add(1, std::memory_order_relaxed);
  } else if (CpWriteU32Raw(dstVa, swapped)) {
    g_r2mWritten.fetch_add(1, std::memory_order_relaxed);
    CpNoteMemWriteDest(dst);

    CpNoteMemWriteValue(dst, value, kMwTagWriteRegToMem);
  } else {
    g_r2mUnreadable.fetch_add(1, std::memory_order_relaxed);
  }
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN("CP-REG2MEM #{} reg={:04X} dst={:08X} endian={} "
                  "regValue={:08X} stored={:08X} || seen={} written={} "
                  "already-equal={} refused-reg={} unreadable={}",
                  n, regAddr, dst, memWord & 0x3u, value, swapped,
                  g_r2mSeen.load(std::memory_order_relaxed),
                  g_r2mWritten.load(std::memory_order_relaxed),
                  g_r2mSame.load(std::memory_order_relaxed),
                  g_r2mRefusedReg.load(std::memory_order_relaxed),
                  g_r2mUnreadable.load(std::memory_order_relaxed));
  }
  return true;
}

bool CpExecCondWrite(uint32_t byteAddr, uint32_t count, uint32_t &outAdvance) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t n = g_condWriteSeen.fetch_add(1, std::memory_order_relaxed) + 1u;

  outAdvance = count + 1u;
  if (count < 6u) {

    const uint32_t r =
        g_condWriteShortBody.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (r <= 8u || (r % 200u) == 0u) {
      MCLA_LOG_WARN("CP-CONDWRITE-SHORT #{} count={} - the six body dwords "
                    "(command_processor.cc:1114-1119) are not all present; "
                    "consumed, NOTHING written, NOT counted matched",
                    r, count);
    }
    return true;
  }
  uint32_t body[6] = {0, 0, 0, 0, 0, 0};
  for (uint32_t i = 0; i < 6u; ++i) {
    if (!mem.ReadU32BE(byteAddr + 4u + i * 4u, &body[i])) {
      const uint32_t r =
          g_condWriteUnreadable.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (r <= 8u || (r % 200u) == 0u) {
        MCLA_LOG_WARN("CP-CONDWRITE-UNREADABLE #{} body dword {} - consumed, "
                      "NOTHING written, NOT counted matched",
                      r, i);
      }
      return true;
    }
  }
  const uint32_t waitInfo = body[0], pollAddr = body[1], ref = body[2],
                 mask = body[3], writeReg = body[4], writeData = body[5];
  const bool pollIsMemory = (waitInfo & 0x10u) != 0u;
  const bool writeIsMemory = (waitInfo & 0x100u) != 0u;
  static const char *const kCondWriteCmp[8] = {"never", "lt", "le", "eq",
                                              "ne",    "ge", "gt", "always"};

  uint32_t value = 0;
  uint32_t pollVA = 0;
  if (pollIsMemory) {
    const uint32_t pollByte = pollAddr & ~0x3u;
    pollVA = CpPhysToPoolVa(pollByte, "COND-WRITE");
    uint32_t raw = 0;
    if (pollVA == 0u || !CpReadU32Raw(pollVA, &raw)) {

      const uint32_t r =
          g_condWritePollRefused.fetch_add(1, std::memory_order_relaxed) + 1u;
      MCLA_LOG_WARN("CP-CONDWRITE-POLLREFUSED #{} poll={:08X} pollVA={:08X} "
                    "is_memory=1 - no pool byte / unreadable, so the predicate "
                    "cannot be evaluated. Consumed, NOTHING written, NOT counted "
                    "matched (see CP: POOL-XLATE-REFUSED). pollRefused={}",
                    r, pollAddr, pollVA, r);
      return true;
    }

    value = GpuSwap32(raw, pollAddr & 0x3u);
  } else {
    if (pollAddr >= kXenosRegCount) {

      const uint32_t r =
          g_condWritePollRefused.fetch_add(1, std::memory_order_relaxed) + 1u;
      MCLA_LOG_WARN("CP-CONDWRITE-POLLREFUSED #{} poll={:08X} is outside the "
                    "{:X}-dword register file (command_processor.cc:1130 "
                    "asserts; CpRegPeek would answer 0). Consumed, NOTHING "
                    "written, NOT counted matched. pollRefused={}",
                    r, pollAddr, kXenosRegCount, r);
      return true;
    }

    value = CpRegPeek(pollAddr);
  }

  bool matched = false;
  switch (waitInfo & 0x7u) {
  case 0x0: matched = false; break;
  case 0x1: matched = (value & mask) < ref; break;
  case 0x2: matched = (value & mask) <= ref; break;
  case 0x3: matched = (value & mask) == ref; break;
  case 0x4: matched = (value & mask) != ref; break;
  case 0x5: matched = (value & mask) >= ref; break;
  case 0x6: matched = (value & mask) > ref; break;
  default:  matched = true; break;
  }

  if (!matched) {
    const uint32_t r =
        g_condWriteNotMatched.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (r <= 8u || (r % 200u) == 0u) {
      MCLA_LOG_WARN("CP-CONDWRITE-NOTMATCHED #{} waitInfo={:08X} cmp={} "
                    "value={:08X} ref={:08X} mask={:08X} - the predicate is "
                    "FALSE, so the reference writes NOTHING (:1160-1172). "
                    "Consumed, NOT counted matched. notMatched={}",
                    r, waitInfo, kCondWriteCmp[waitInfo & 0x7u], value, ref,
                    mask, r);
    }
    return true;
  }
  g_condWriteMatched.fetch_add(1, std::memory_order_relaxed);

  if (writeIsMemory) {
    const uint32_t dst = writeReg & ~0x3u;
    const uint32_t dstVa = CpPhysToPoolVa(dst, "COND-WRITE");
    if (dstVa == 0u) {
      const uint32_t r =
          g_condWriteMemRefused.fetch_add(1, std::memory_order_relaxed) + 1u;
      MCLA_LOG_WARN("CP-CONDWRITE-MEMREFUSED #{} dst={:08X} - no pool byte for "
                    "that physical address in this tree, so NOTHING stored (see "
                    "CP: POOL-XLATE-REFUSED). memRefused={}",
                    r, dst, r);
      return true;
    }

    const uint32_t swapped = GpuSwap32(writeData, writeReg & 0x3u);
    if (CpWriteU32Raw(dstVa, swapped)) {
      g_condWriteMemWritten.fetch_add(1, std::memory_order_relaxed);

      CpNoteMemWriteDest(dst);
      CpNoteMemWriteValue(dst, writeData, kMwTagCondWrite);
    } else {
      const uint32_t r =
          g_condWriteUnreadable.fetch_add(1, std::memory_order_relaxed) + 1u;
      MCLA_LOG_WARN("CP-CONDWRITE-UNREADABLE #{} dst={:08X} - the store was "
                    "refused, NOTHING stored", r, dst);
    }
  } else {
    if (writeReg >= kXenosRegCount) {

      const uint32_t r =
          g_condWriteRegRefused.fetch_add(1, std::memory_order_relaxed) + 1u;
      MCLA_LOG_WARN("CP-CONDWRITE-REGREFUSED #{} reg={:08X} is outside the "
                    "{:X}-dword register file - NOTHING written "
                    "(command_processor.cc:333-337 logs and returns). "
                    "regRefused={}",
                    r, writeReg, kXenosRegCount, r);
      return true;
    }

    CpRegPoke(writeReg, writeData);
    g_condWriteRegWritten.fetch_add(1, std::memory_order_relaxed);
  }

  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN("CP-CONDWRITE #{} waitInfo={:08X} cmp={} poll={:08X} "
                  "pollIsMemory={} pollVA={:08X} value={:08X} ref={:08X} "
                  "mask={:08X} writeReg={:08X} writeIsMemory={} "
                  "writeData={:08X} didMatch={} || seen={} matched={} "
                  "regWritten={} memWritten={} notMatched={} short={} "
                  "unreadable={} pollRefused={} regRefused={} memRefused={}",
                  n, waitInfo, kCondWriteCmp[waitInfo & 0x7u], pollAddr,
                  pollIsMemory ? 1 : 0, pollVA, value, ref, mask, writeReg,
                  writeIsMemory ? 1 : 0, writeData, matched ? 1 : 0,
                  g_condWriteSeen.load(std::memory_order_relaxed),
                  g_condWriteMatched.load(std::memory_order_relaxed),
                  g_condWriteRegWritten.load(std::memory_order_relaxed),
                  g_condWriteMemWritten.load(std::memory_order_relaxed),
                  g_condWriteNotMatched.load(std::memory_order_relaxed),
                  g_condWriteShortBody.load(std::memory_order_relaxed),
                  g_condWriteUnreadable.load(std::memory_order_relaxed),
                  g_condWritePollRefused.load(std::memory_order_relaxed),
                  g_condWriteRegRefused.load(std::memory_order_relaxed),
                  g_condWriteMemRefused.load(std::memory_order_relaxed));
  }
  return true;
}

constexpr uint32_t kRegCoherBaseHost = 0x0A32u;
constexpr uint32_t kRegCoherSizeHost = 0x0A33u;
constexpr uint32_t kWaitRegMemBudgetMs = 10u;

uint32_t CpWaitRegMemBudgetMs() {
  static const uint32_t v = [] {
    const char *e = std::getenv("cp_wait_regmem_ms");
    if (e) {
      const long x = std::strtol(e, nullptr, 10);
      if (x > 0 && x < 600000)
        return static_cast<uint32_t>(x);
    }
    return kWaitRegMemBudgetMs;
  }();
  return v;
}

constexpr uint32_t kWaitRegMemNoWriterBudgetMs = 2u;

uint32_t CpWaitRegMemNoWriterBudgetMs() {
  static const uint32_t v = [] {
    const char *e = std::getenv("cp_wait_regmem_nowriter_ms");
    if (e) {
      const long x = std::strtol(e, nullptr, 10);
      if (x >= 0 && x < 600000)
        return static_cast<uint32_t>(x);
    }
    return kWaitRegMemNoWriterBudgetMs;
  }();
  return v;
}

inline bool CpRegPresent(uint32_t index) {
  if (index >= kXenosRegCount)
    return false;
  return (g_xenosRegPresent[index >> 5].load(std::memory_order_acquire) &
          (1u << (index & 31u))) != 0u;
}

void CpNoteMemWriteDest(uint32_t byteAddr) {
  const uint32_t i =
      g_memWriteDestNext.fetch_add(1, std::memory_order_relaxed) %
      kMemWriteDestSlots;
  g_memWriteDest[i].store(byteAddr, std::memory_order_relaxed);
  g_memWriteDestStores.fetch_add(1, std::memory_order_relaxed);
}

bool CpMemWriteDestSeen(uint32_t byteAddr) {
  for (uint32_t i = 0; i < kMemWriteDestSlots; ++i) {
    if (g_memWriteDest[i].load(std::memory_order_relaxed) == byteAddr)
      return true;
  }
  return false;
}

void CpNoteMemWriteValue(uint32_t byteAddr, uint32_t value, uint8_t tag) {
  const uint32_t i =
      g_memWriteValNext.fetch_add(1, std::memory_order_relaxed) %
      kMemWriteValSlots;
  g_memWriteValDest[i].store(byteAddr, std::memory_order_relaxed);
  g_memWriteValWord[i].store(value, std::memory_order_relaxed);
  g_memWriteValTag[i].store(tag, std::memory_order_relaxed);
  g_memWriteValStores.fetch_add(1, std::memory_order_relaxed);
}

uint8_t CpMemWriteLastTag(uint32_t byteAddr) {
  for (uint32_t k = 0; k < kMemWriteValSlots; ++k) {
    const uint32_t i = (g_memWriteValNext.load(std::memory_order_relaxed) +
                        kMemWriteValSlots - 1u - k) %
                       kMemWriteValSlots;
    if (g_memWriteValDest[i].load(std::memory_order_relaxed) == byteAddr)
      return g_memWriteValTag[i].load(std::memory_order_relaxed);
  }
  return 0u;
}

const char *CpMemWriteTagName(uint8_t tag) {
  switch (tag) {
  case kMwTagScratch:
    return "scratch";
  case kMwTagWriteRegToMem:
    return "write_reg_to_mem";
  case kMwTagCondWrite:
    return "cond_write";
  case kMwTagEventShd:
    return "event_write_shd";
  case kMwTagMemWrite:
    return "mem_write";
  default:
    return "none";
  }
}

uint32_t CpMemWriteValuesSeen(uint32_t byteAddr, uint32_t *out, uint32_t maxOut) {
  if (out == nullptr || maxOut == 0u)
    return 0u;
  uint32_t n = 0;

  for (uint32_t k = 0; k < kMemWriteValSlots && n < maxOut; ++k) {
    const uint32_t i = (g_memWriteValNext.load(std::memory_order_relaxed) +
                        kMemWriteValSlots - 1u - k) %
                       kMemWriteValSlots;
    if (g_memWriteValDest[i].load(std::memory_order_relaxed) != byteAddr)
      continue;
    const uint32_t v = g_memWriteValWord[i].load(std::memory_order_relaxed);
    bool dup = false;
    for (uint32_t j = 0; j < n; ++j) {
      if (out[j] == v) {
        dup = true;
        break;
      }
    }
    if (!dup)
      out[n++] = v;
  }
  return n;
}

void CpMakeCoherent(const char *from) {
  const uint32_t status = CpRegPeek(kRegCoherStatusHost);
  if ((status & kCoherStatusBit) == 0u) {
    const uint32_t k = g_coherentNoop.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (k <= 8u || (k % 200u) == 0u) {
      MCLA_LOG_WARN("CP-COHERENT #{} NOOP from={} status={:08X} (status bit "
                    "already clear; command_processor.cc:505-507 returns here "
                    "without touching anything)",
                    k, from, status);
    }
    return;
  }
  const uint32_t base = CpRegPeek(kRegCoherBaseHost);
  const uint32_t size = CpRegPeek(kRegCoherSizeHost);
  const char *action = "N/A";
  if ((status & 0x03000000u) == 0x03000000u)
    action = "VC | TC";
  else if (status & 0x02000000u)
    action = "TC";
  else if (status & 0x01000000u)
    action = "VC";
  else if (status & 0x04000000u)
    action = "PGLB";
  const uint32_t k = g_coherentCleared.fetch_add(1, std::memory_order_relaxed) + 1u;
  if (k <= 8u || (k % 200u) == 0u) {
    MCLA_LOG_WARN("CP-COHERENT #{} CLEAR from={} {:08X}->{:08X} base={:08X} "
                  "size={:08X}b action={} - COHER_STATUS_HOST.status (bit 31, "
                  "registers.h:88) zeroed, the whole of MakeCoherent "
                  "(command_processor.cc:523). The VC/TC cache invalidate is "
                  "hardware and is NOT modelled; upstream does not model it "
                  "either (:518 TODO)",
                  k, from, status, 0u, base, size, action);
  }
  g_xenosReg[kRegCoherStatusHost].store(0u, std::memory_order_relaxed);
}

template <typename NextWord>
bool CpExecWaitRegMem(const char *from, uint32_t count, uint32_t headerWord,
                      NextWord &&next, uint32_t pktAddr, uint32_t &outAdvance) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t n =
      g_waitRegMemSeen.fetch_add(1, std::memory_order_relaxed) + 1u;
  outAdvance = count + 1u;
  if (count < 5u) {

    const uint32_t r =
        g_waitRegMemUnreadable.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (r <= 8u || (r % 200u) == 0u) {
      MCLA_LOG_WARN("CP-WAITREG-ISSUED #{} from={} count={} SHORT BODY - the "
                    "five body dwords (command_processor.cc:962-966) are not "
                    "all present; consumed, NOT counted satisfied",
                    r, from, count);
    }
    return true;
  }
  uint32_t body[5] = {0, 0, 0, 0, 0};
  for (uint32_t i = 0; i < 5u; ++i) {
    if (!next(&body[i])) {
      const uint32_t r =
          g_waitRegMemUnreadable.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (r <= 8u || (r % 200u) == 0u) {
        MCLA_LOG_WARN("CP-WAITREG-ISSUED #{} from={} hdr={:08X} body dword {} "
                      "UNREADABLE - consumed, NOT counted satisfied",
                      r, from, headerWord, i);
      }
      return true;
    }
  }
  const uint32_t waitInfo = body[0], poll = body[1], ref = body[2],
                 mask = body[3], wait = body[4];
  const bool isMemory = (waitInfo & 0x10u) != 0u;
  (isMemory ? g_waitRegMemMem : g_waitRegMemReg)
      .fetch_add(1, std::memory_order_relaxed);
  static const char *const kCmp[8] = {"never", "lt",     "le",  "eq",
                                      "ne",    "ge",     "gt",  "always"};
  const uint32_t pollByte = poll & ~0x3u;

  const uint32_t pollVA =
      isMemory ? CpPhysToPoolVa(pollByte, "WAIT-REG-MEM") : poll;
  if (isMemory && pollVA == 0u) {

    const uint32_t r =
        g_waitRegMemNoPoolByte.fetch_add(1, std::memory_order_relaxed) + 1u;
    MCLA_LOG_WARN("CP-WAITREG-NOPOOLBYTE #{} from={} waitInfo={:08X} cmp={} "
                  "poll={:08X} ref={:08X} mask={:08X} - this tree has no pool "
                  "byte for that physical address, so the predicate cannot be "
                  "evaluated. Consumed, NOT counted satisfied, NOT parked (see "
                  "CP: POOL-XLATE-REFUSED). noPoolByte={} issued={}",
                  r, from, waitInfo, kCmp[waitInfo & 0x7u], poll, ref, mask, r,
                  g_waitRegMemSeen.load(std::memory_order_relaxed));
    return true;
  }
  if (n <= 8u || (n % 200u) == 0u) {

    const uint32_t p =
        g_waitRegMemPktBytes.fetch_add(1, std::memory_order_relaxed) + 1u;
    MCLA_LOG_WARN("CP-WAITREG-PKTBYTES #{} from={} n={} hdr={:08X} b1={:08X} "
                  "b2={:08X} b3={:08X} b4={:08X} b5={:08X} - the six reader "
                  "values of this packet verbatim, in stream order. b1..b5 are "
                  "what command_processor.cc:962-966 reads: wait_info, "
                  "poll_addr, ref, mask, wait. hdr must be type3 (top two bits "
                  "11), opcode 0x3C (bits 15:8) and count 4 (bits 27:16) for "
                  "those five to be this packet's body at all",
                  p, from, n, headerWord, body[0], body[1], body[2], body[3],
                  body[4]);
    MCLA_LOG_WARN("CP-WAITREG-ISSUED #{} from={} hdr={:08X} waitInfo={:08X} "
                  "is_memory={} cmp={} poll={:08X} pollVA={:08X} ref={:08X} "
                  "mask={:08X} wait={:08X} || seen={} reg={} mem={}",
                  n, from, headerWord, waitInfo, isMemory ? 1 : 0,
                  kCmp[waitInfo & 0x7u], poll, pollVA, ref, mask, wait,
                  g_waitRegMemSeen.load(std::memory_order_relaxed),
                  g_waitRegMemReg.load(std::memory_order_relaxed),
                  g_waitRegMemMem.load(std::memory_order_relaxed));
  }

  if ((waitInfo & 0x7u) == 0u) {
    const uint32_t r =
        g_waitRegMemUnmatchable.fetch_add(1, std::memory_order_relaxed) + 1u;

    if (pktAddr != 0u && (r <= 10u || (r % 40u) == 0u)) {
      uint32_t nb[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
      char ok[9] = {0};
      for (int32_t k = -3; k <= 5; ++k) {
        const uint32_t a = pktAddr + uint32_t(int32_t(k) * 4);
        ok[k + 3] = mem.ReadU32BE(a, &nb[k + 3]) ? '1' : '0';
      }
      MCLA_LOG_WARN(
          "CP-WAITREG-NEVERDUMP #{} pkt={:08X} hdr={:08X} count={} "
          "|-3..+5 ok={}{}{}{}{}{}{}{}{}| before=[{:08X} {:08X} {:08X}] "
          "hdr+body=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
          r, pktAddr, headerWord, count, ok[0], ok[1], ok[2], ok[3], ok[4],
          ok[5], ok[6], ok[7], ok[8], nb[0], nb[1], nb[2], nb[3], nb[4], nb[5],
          nb[6], nb[7], nb[8]);
    }
    MCLA_LOG_WARN("CP-WAITREG-NEVERWRITTEN #{} from={} waitInfo={:08X} "
                  "cmp=never - command_processor.cc:991-992 can never set "
                  "matched, so this predicate is unsatisfiable BY CONSTRUCTION "
                  "(not by a missing writer).",
                  r, from, waitInfo);

    MCLA_LOG_WARN("CP-WAITREG-NEVER-SKIPPED #{} from={} waitInfo={:08X} "
                  "mask={:08X} ref={:08X} - unsatisfiable predicate, packet "
                  "CONSUMED and rptr ADVANCES (F-891). This is a labelled "
                  "mitigation, not a satisfied wait: nothing polls, nothing is "
                  "stored, and the counter below is the only claim made",
                  r, from, waitInfo, mask, ref);
    g_waitRegMemParked.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  const bool regWritten = isMemory ? false : CpRegPresent(poll);
  const bool memWritten = isMemory ? CpMemWriteDestSeen(pollByte) : false;
  const bool anyWriter = isMemory ? memWritten : regWritten;

  static const bool s_noNativeWaitElide = [] {
    const char *e = std::getenv("MCLA_NO_NATIVE_WAIT_ELIDE");
    return e && e[0] == '1';
  }();
  const bool nativeObsoleteFence = !anyWriter &&
      (pollByte == 0x0u || pollByte == 0x10u || pollByte == 0x14u);
  const uint32_t scratchBase =
      g_xenosReg[kRegScratchAddr].load(std::memory_order_relaxed);
  uint32_t scratchRaw = 0;
  const bool isScratchWbSlot1 = isMemory && scratchBase != 0u &&
      pollByte == (scratchBase + 4u) && (waitInfo & 0x7u) == 3u && ref == 0u &&
      CpReadU32Raw(pollVA, &scratchRaw) &&
      GpuSwap32(scratchRaw, poll & 0x3u) == 1u;
  if (isMemory && (nativeObsoleteFence || isScratchWbSlot1) &&
      !s_noNativeWaitElide && !mcla::gnh::Pm4SubmitsDraws()) {
    const uint32_t ne =
        g_waitRegMemNativeElided.fetch_add(1, std::memory_order_relaxed) + 1u;
    const uint32_t se = isScratchWbSlot1
        ? g_waitRegMemScratchElided.fetch_add(1, std::memory_order_relaxed) + 1u
        : g_waitRegMemScratchElided.load(std::memory_order_relaxed);
    if (ne <= 8u || (ne % 500u) == 0u) {
      MCLA_LOG_WARN("CP-WAITREG-NATIVE-ELIDE #{} reason={} from={} hdr={:08X} "
                    "waitInfo={:08X} poll={:08X} pollVA={:08X} ref={:08X} "
                    "mask={:08X} wait={:08X} anyWriter={} || issued={} "
                    "nativeElided={} scratchElided={} timedOut={} spins={} waitedMs={}",
                    ne, isScratchWbSlot1 ? "scratch_wb_slot1" : "low_physical",
                    from, headerWord, waitInfo, poll, pollVA, ref, mask, wait,
                    anyWriter ? 1 : 0, g_waitRegMemSeen.load(std::memory_order_relaxed),
                    ne, se, g_waitRegMemTimeout.load(std::memory_order_relaxed),
                    g_waitRegMemSpins.load(std::memory_order_relaxed),
                    g_waitRegMemWaitedMs.load(std::memory_order_relaxed));
    }
    return true;
  }

  if (!mcla::gnh::Pm4SubmitsDraws()) {
    g_waitRegMemNativeElided.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  const auto t0 = std::chrono::steady_clock::now();
  const uint32_t budgetMs = CpWaitRegMemBudgetMs();

  const uint32_t effectiveBudgetMs =
      anyWriter ? budgetMs : CpWaitRegMemNoWriterBudgetMs();
  if (!anyWriter)
    g_waitRegMemNoWriterBound.fetch_add(1, std::memory_order_relaxed);
  uint64_t spins = 0;
  uint32_t value = 0;
  uint32_t rawSeen = 0;
  bool matched = false;
  bool timedOut = false;
  for (;;) {
    ++spins;
    if (!isMemory) {

      if (poll == kRegCoherStatusHost) {
        CpMakeCoherent(from);
      }
      value = CpRegPeek(poll);
    } else {
      if (!CpReadU32Raw(pollVA, &rawSeen)) {
        const uint32_t r =
            g_waitRegMemUnreadable.fetch_add(1, std::memory_order_relaxed) + 1u;
        MCLA_LOG_WARN("CP-WAITREG-ISSUED #{} from={} pollVA={:08X} UNREADABLE "
                      "after {} spin(s) - consumed, NOT counted satisfied",
                      r, from, pollVA, spins);
        g_waitRegMemSpins.fetch_add(spins, std::memory_order_relaxed);
        g_waitRegMemWaitedMs.fetch_add(
            static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count()),
            std::memory_order_relaxed);
        return true;
      }

      value = GpuSwap32(rawSeen, poll & 0x3u);
      if ((poll & 0x3u) != 0u) {
        g_waitRegMemEndianSwap.fetch_add(1, std::memory_order_relaxed);
      }
    }
    switch (waitInfo & 0x7u) {
    case 0x0: matched = false; break;
    case 0x1: matched = (value & mask) < ref; break;
    case 0x2: matched = (value & mask) <= ref; break;
    case 0x3: matched = (value & mask) == ref; break;
    case 0x4: matched = (value & mask) != ref; break;
    case 0x5: matched = (value & mask) >= ref; break;
    case 0x6: matched = (value & mask) > ref; break;
    default: matched = true; break;
    }
    if (matched)
      break;
    const auto elapsedMs = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
    if (elapsedMs >= effectiveBudgetMs) {
      timedOut = true;
      break;
    }
    if (wait >= 0x100u) {
      std::this_thread::sleep_for(std::chrono::milliseconds(wait / 0x100u));
    } else {
      std::this_thread::yield();
    }
  }
  const uint32_t waitedMs = static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
  g_waitRegMemSpins.fetch_add(spins, std::memory_order_relaxed);
  g_waitRegMemWaitedMs.fetch_add(waitedMs, std::memory_order_relaxed);

  if (timedOut) {
    const uint32_t r =
        g_waitRegMemTimeout.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (r <= 8u || (r % 200u) == 0u) {
      MCLA_LOG_WARN("CP-WAITREG-TIMEOUT #{} from={} hdr={:08X} waitInfo={:08X} "
                    "is_memory={} cmp={} poll={:08X} pollVA={:08X} ref={:08X} "
                    "mask={:08X} wait={:08X} value={:08X} raw={:08X} "
                    "spins={} waited={}ms budget={}ms anyWriter={} || issued={} "
                    "satisfied={} satAfterSpin={} timedOut={} - PREDICATE FALSE. "
                    "NOT advanced and NOT counted satisfied: returning true "
                    "here would be a silent proceed",
                    r, from, headerWord, waitInfo, isMemory ? 1 : 0,
                    kCmp[waitInfo & 0x7u], poll, pollVA, ref, mask, wait, value,
                    rawSeen, spins, waitedMs, effectiveBudgetMs, anyWriter ? 1 : 0,
                    g_waitRegMemSeen.load(std::memory_order_relaxed),
                    g_waitRegMemSat.load(std::memory_order_relaxed),
                    g_waitRegMemSatSpin.load(std::memory_order_relaxed),
                    g_waitRegMemTimeout.load(std::memory_order_relaxed));
    }
    if (!anyWriter) {
      const uint32_t w = g_waitRegMemNeverWritten.fetch_add(
                             1, std::memory_order_relaxed) +
                         1u;
      if (w <= 8u || (w % 200u) == 0u) {
        MCLA_LOG_WARN("CP-WAITREG-NEVERWRITTEN #{} from={} target={} is_memory={} "
                      "regPresent={} memDestSeen={} - timed out AND no writer "
                      "this host implements could have produced the value "
                      "(register: presence bit clear; memory: not among the "
                      "last {} distinct store destinations, stores={})",
                      w, from, pollVA, isMemory ? 1 : 0, regWritten ? 1 : 0,
                      memWritten ? 1 : 0, kMemWriteDestSlots,
                      g_memWriteDestStores.load(std::memory_order_relaxed));
      }
    } else {

      const uint32_t w = g_waitRegMemWriterMismatch.fetch_add(
                             1, std::memory_order_relaxed) +
                         1u;
      if (w <= 8u || (w % 200u) == 0u) {
        MCLA_LOG_WARN("CP-WAITREG-WRITER-MISMATCH #{} from={} pollVA={:08X} "
                      "pollPhys={:08X} is_memory={} cmp={} value={:08X} "
                      "ref={:08X} mask={:08X} stores={} - a writer this host "
                      "implements DID store to this guest byte (it is among the "
                      "last {} distinct store destinations), but the value it "
                      "left does not satisfy the predicate, so this wait still "
                      "TIMED OUT and STILL PARKED; it is NOT counted satisfied "
                      "and rptr is NOT advanced",
                      w, from, pollVA, pollByte, isMemory ? 1 : 0,
                      kCmp[waitInfo & 0x7u], value, ref, mask,
                      g_memWriteDestStores.load(std::memory_order_relaxed),
                      kMemWriteDestSlots);
      }

      if (isMemory) {

        uint32_t seen[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        const uint32_t nv =
            CpMemWriteValuesSeen(pollByte, seen, static_cast<uint32_t>(8));
        bool refAmong = false;
        for (uint32_t i = 0; i < nv; ++i) {
          if ((seen[i] & mask) == ref) {
            refAmong = true;
            break;
          }
        }
        const uint32_t v =
            g_waitRegMemWriterValues.fetch_add(1, std::memory_order_relaxed) + 1u;

        MCLA_LOG_WARN("CP-WAITREG-WRITER-VALUES #{} from={} pollPhys={:08X} "
                      "cmp={} ref={:08X} mask={:08X} value={:08X} distinct={} "
                      "refAmong={} v0={:08X} v1={:08X} v2={:08X} v3={:08X} "
                      "v4={:08X} v5={:08X} v6={:08X} v7={:08X} ringSlots={} "
                      "ringStores={} - v0..v7 are the DISTINCT words this host "
                      "has ever published at this guest byte, newest first, each "
                      "already in the units the poll compares (the store's own "
                      "GpuSwap cancelled by the poll's, command_processor.cc:982 "
                      "-983 against :1085 / :1101 / :1213 / :351); distinct is "
                      "how many of the eight slots are real. refAmong=0 means the "
                      "word this predicate wants is NOT among them, i.e. NO store "
                      "this file implements has ever produced it here - the "
                      "satisfier is not in this PM4 stream and widening the "
                      "comparison would be a fabrication. ringSlots is the honest "
                      "bound on completeness: a byte written more than that many "
                      "times can have older words overwritten. STILL PARKED: not "
                      "counted satisfied, rptr NOT advanced",
                      v, from, pollByte, kCmp[waitInfo & 0x7u], ref, mask, value,
                      nv, refAmong ? 1 : 0, seen[0], seen[1], seen[2], seen[3],
                      seen[4], seen[5], seen[6], seen[7], kMemWriteValSlots,
                      g_memWriteValStores.load(std::memory_order_relaxed));

        static std::atomic<uint32_t> s_fenceDump{0};
        const uint32_t fd =
            s_fenceDump.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (fd <= 3u || (fd % 10u) == 0u) {
          auto &fm = mcla::kernel::GuestMemoryHeap::Instance();
          uint32_t dw[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                             0, 0, 0, 0, 0, 0, 0, 0};
          char okm[17] = {0};
          for (int32_t k = -8; k < 8; ++k) {
            const uint32_t a = pollVA + uint32_t(int64_t(k) * 4ll);
            okm[k + 8] = fm.ReadU32BE(a, &dw[k + 8]) ? '1' : '0';
          }
          const uint8_t tag = CpMemWriteLastTag(pollByte);
          MCLA_LOG_WARN(
              "CP-FENCE-DUMP #{} pollVA={:08X} phys={:08X} lastWriter={}({}) "
              "ok={} | -8..-1 = [{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
              "{:08X} {:08X}] 0..+7 = [{:08X} {:08X} {:08X} {:08X} {:08X} "
              "{:08X} {:08X} {:08X}]",
              fd, pollVA, pollByte, CpMemWriteTagName(tag),
              static_cast<unsigned>(tag), okm, dw[0], dw[1], dw[2], dw[3], dw[4],
              dw[5], dw[6], dw[7], dw[8], dw[9], dw[10], dw[11], dw[12], dw[13],
              dw[14], dw[15]);
        }
      }
    }

    static std::atomic<uint32_t> s_waitTimeoutSkip{0};
    const uint32_t tn = s_waitTimeoutSkip.fetch_add(1, std::memory_order_relaxed) + 1u;
    MCLA_LOG_WARN("CP-WAITREG-TIMEOUT-SKIPPED #{} from={} waitInfo={:08X} "
                  "poll={:08X} ref={:08X} mask={:08X} value={:08X} - the "
                  "predicate never matched inside the spin budget, so the packet "
                  "is CONSUMED and the rest of the buffer still executes (F-893). "
                  "The reference's only `return false` here is worker shutdown "
                  "(command_processor.cc:1029-1032); a timeout is not a stream "
                  "fault. NOT counted satisfied.",
                  tn, from, waitInfo, poll, ref, mask, value);
    g_waitRegMemParked.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  g_waitRegMemSat.fetch_add(1, std::memory_order_relaxed);
  if (spins > 1u) {
    g_waitRegMemSatSpin.fetch_add(1, std::memory_order_relaxed);
  }
  const uint32_t s =
      g_waitRegMemSat.load(std::memory_order_relaxed);
  if (s <= 8u || (s % 200u) == 0u) {
    MCLA_LOG_WARN("CP-WAITREG-SATISFIED #{} from={} hdr={:08X} is_memory={} "
                  "cmp={} poll={:08X} pollVA={:08X} ref={:08X} mask={:08X} "
                  "value={:08X} spins={} waited={}ms || issued={} reg={} "
                  "mem={} satisfied={} satAfterSpin={} timedOut={} "
                  "neverWritten={} coherCleared={} coherNoop={}",
                  s, from, headerWord, isMemory ? 1 : 0, kCmp[waitInfo & 0x7u],
                  poll, pollVA, ref, mask, value, spins, waitedMs,
                  g_waitRegMemSeen.load(std::memory_order_relaxed),
                  g_waitRegMemReg.load(std::memory_order_relaxed),
                  g_waitRegMemMem.load(std::memory_order_relaxed),
                  g_waitRegMemSat.load(std::memory_order_relaxed),
                  g_waitRegMemSatSpin.load(std::memory_order_relaxed),
                  g_waitRegMemTimeout.load(std::memory_order_relaxed),
                  g_waitRegMemNeverWritten.load(std::memory_order_relaxed),
                  g_coherentCleared.load(std::memory_order_relaxed),
                  g_coherentNoop.load(std::memory_order_relaxed));
  }
  return true;
}

bool CpExecWaitRegMemAt(uint32_t byteAddr, uint32_t count, uint32_t &outAdvance) {
  uint32_t hdr = 0;
  (void)mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(byteAddr, &hdr);
  uint32_t p = byteAddr + 4u;
  return CpExecWaitRegMem(
      "IB", count, hdr,
      [&](uint32_t *out) {
        if (!mcla::kernel::GuestMemoryHeap::Instance().ReadU32BE(p, out))
          return false;
        p += 4u;
        return true;
      },
      byteAddr, outAdvance);
}

bool CpExecEventWriteShd(uint32_t byteAddr, uint32_t count,
                         uint32_t &outAdvance) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t n = g_shdSeen.fetch_add(1, std::memory_order_relaxed) + 1u;
  outAdvance = count + 1u;
  if (count < 3u) {
    return true;
  }
  uint32_t initiator = 0, address = 0, value = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &initiator) ||
      !mem.ReadU32BE(byteAddr + 8u, &address) ||
      !mem.ReadU32BE(byteAddr + 12u, &value)) {
    g_shdUnreadable.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  CpRegPoke(kRegVgtEventInitiator, initiator & 0x3Fu);

  const bool counterForm = (initiator & 0x80000000u) != 0u;
  const uint32_t packetValue = value;
  if (counterForm) {
    value = static_cast<uint32_t>(CpSwapCount());
  }
  const uint32_t dst = address & ~0x3u;

  const uint32_t dstVa = CpPhysToPoolVa(dst, "EVENTSHD");
  if (dstVa == 0u) {

    g_shdUnreadable.fetch_add(1, std::memory_order_relaxed);
  } else if (CpWriteU32Raw(dstVa, GpuSwap32(value, address & 0x3u))) {

    (counterForm ? g_shdCounterStored : g_shdWritten)
        .fetch_add(1, std::memory_order_relaxed);
    CpNoteMemWriteDest(dst);

    CpNoteMemWriteValue(dst, value, kMwTagEventShd);
    if (counterForm) {
      const uint32_t c = g_shdCounterStored.load(std::memory_order_relaxed);
      if (c <= 8u || (c % 200u) == 0u) {
        MCLA_LOG_WARN("CP-EVENTSHD-COUNTER #{} dst={:08X} initiator={:08X} "
                      "value={:08X} swaps={} endian={} - STORED the CP's own "
                      "swap counter (command_processor.cc:1206 counter_ = "
                      "++counter_ per PM4_XE_SWAP at :939), not the packet's "
                      "{:08X} placeholder",
                      c, dst, initiator, value,
                      g_swapCount.load(std::memory_order_relaxed),
                      address & 0x3u, packetValue);
      }
    }
  } else {
    g_shdUnreadable.fetch_add(1, std::memory_order_relaxed);
  }
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN("CP-EVENTSHD #{} initiator={:08X} dst={:08X} endian={} "
                  "value={:08X} || seen={} written={} counter={} "
                  "unreadable={}",
                  n, initiator, dst, address & 0x3u, value,
                  g_shdSeen.load(std::memory_order_relaxed),
                  g_shdWritten.load(std::memory_order_relaxed),
                  g_shdCounterStored.load(std::memory_order_relaxed),
                  g_shdUnreadable.load(std::memory_order_relaxed));
  }
  return true;
}

bool CpExecEventWriteZpd(uint32_t byteAddr, uint32_t count,
                         uint32_t &outAdvance) {
  static const bool off = [] { const char *e = std::getenv("MCLA_NO_ZPD"); return e && e[0] == '1'; }();
  static const bool probe = [] { const char *e = std::getenv("MCLA_TEMP_ZPD"); return e && e[0] == '1'; }();
  static std::atomic<uint32_t> nTot{0}, nEnd{0};
  outAdvance = count + 1u;
  const uint32_t n = nTot.fetch_add(1, std::memory_order_relaxed) + 1u;
  uint32_t initiator = 0;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (count >= 1u && mem.ReadU32BE(byteAddr + 4u, &initiator))
    CpRegPoke(kRegVgtEventInitiator, initiator & 0x3Fu);
  const uint32_t phys = CpRegPeek(0x2325u);
  uint32_t va = phys ? CpPhysToPoolVa(phys, "ZPD") : 0u;
  uint32_t zA = 0, zB = 0, fA = 0, fB = 0;
  bool end = false;
  if (va && !off) {
    constexpr uint32_t kFin = 0xEDFEFFFFu;
    CpReadU32Raw(va + 16u, &zA); CpReadU32Raw(va + 20u, &zB);
    CpReadU32Raw(va + 8u, &fA); CpReadU32Raw(va + 12u, &fB);
    end = (zA == kFin && zB == kFin) || (fA == kFin && fB == kFin);
    for (uint32_t i = 0; i < 32u; i += 4u) CpWriteU32Raw(va + i, 0u);
    if (end) {
      CpWriteU32Raw(va + 16u, 1000u);
      CpWriteU32Raw(va, 1000u);
      nEnd.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (probe && (n <= 12u || (n % 500u) == 0u))
    MCLA_LOG_ERROR("ZPD #{} count={} init={:08X} addr={:08X} va={:08X} zpass={:08X}/{:08X} zfail={:08X}/{:08X} end={} nEnd={} off={}",
                   n, count, initiator, phys, va, zA, zB, fA, fB, end, nEnd.load(), off);
  return true;
}

bool CpExecEventWrite(uint32_t byteAddr, uint32_t count,
                      uint32_t &outAdvance) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  const uint32_t n = g_ewSeen.fetch_add(1, std::memory_order_relaxed) + 1u;
  outAdvance = count + 1u;
  if (count < 1u) {
    return true;
  }
  uint32_t initiator = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &initiator)) {
    g_ewUnreadable.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  if (count > 1u) {
    const uint32_t c =
        g_ewRefusedMulti.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (c <= 8u || (c % 200u) == 0u) {
      MCLA_LOG_WARN("CP-EVENTWRITE-MULTI #{} op=0x46 count={} initiator={:08X} - "
                    "REFUSED, nothing stored: command_processor.cc:1188 "
                    "assert_always()s on the count>1 form, so its address/value "
                    "layout is UNKNOWN upstream and will not be guessed here. "
                    "Consumed {} dwords",
                    c, count, initiator, count + 1u);
    }
    return true;
  }
  CpRegPoke(kRegVgtEventInitiator, initiator & 0x3Fu);
  g_ewPoked.fetch_add(1, std::memory_order_relaxed);
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN("CP-EVENTWRITE #{} op=0x46 count={} initiator={:08X} "
                  "vgtInitiator={:08X} addrWritten=NONE valueWritten=NONE || "
                  "seen={} poked={} refusedMulti={} unreadable={} - the count==1 "
                  "form carries NO address and NO value operand "
                  "(command_processor.cc:1184-1185 is an empty block; "
                  "packet_disassembler.cc:208-214 reads 1 dword), so NOTHING was "
                  "stored and this opcode cannot satisfy a PM4_WAIT_REG_MEM",
                  n, count, initiator, initiator & 0x3Fu,
                  g_ewSeen.load(std::memory_order_relaxed),
                  g_ewPoked.load(std::memory_order_relaxed),
                  g_ewRefusedMulti.load(std::memory_order_relaxed),
                  g_ewUnreadable.load(std::memory_order_relaxed));
  }
  return true;
}

template <typename NextWord>
void ExecuteMemWrite(const char *op, uint32_t wordAddr, uint32_t count,
                     NextWord &&nextWord) {

  uint32_t addr = wordAddr;
  uint32_t written = 0, first = 0;

  for (uint32_t i = 1; i < count; ++i) {
    uint32_t data = 0;
    if (!nextWord(&data)) {
      break;
    }
    if (written == 0) {
      first = data;
    }
    const uint32_t rawAddr = addr & ~0x3u;
    const uint32_t dstVa = CpPhysToPoolVa(rawAddr, "MEM-WRITE");
    if (dstVa == 0u) {

      addr += 4;
      ++written;
      continue;
    }

    const uint32_t swapped = GpuSwap32(data, addr & 0x3);
    (void)CpWriteU32Raw(dstVa, swapped);
    CpNoteMemWriteDest(rawAddr);

    CpNoteMemWriteValue(rawAddr, data, kMwTagMemWrite);
    addr += 4;
    ++written;
  }
  const uint32_t n = g_memWritePackets.fetch_add(1, std::memory_order_relaxed) + 1;
  g_memWriteDwords.fetch_add(written, std::memory_order_relaxed);
  if (written == 0u) {
    const uint32_t m =
        g_memWritePayloadMiss.fetch_add(1, std::memory_order_relaxed) + 1;
    MCLA_LOG_WARN("CP-MEMWRITE-EMPTY #{} op={} dest={:08X} count={} payload "
                  "UNREADABLE (nothing stored)", m, op, wordAddr & ~0x3u, count);
  }

  if (wordAddr < 0x20000000u) {
    static std::atomic<bool> warnedPhys{0};
    if (!warnedPhys.exchange(true)) {
      MCLA_LOG_WARN("CP-MEMWRITE-DEST-PHYS #{} op={} dest={:08X} is below the "
                    "0x20000000 physical window - SUPERSEDED BY F-721: this "
                    "destination now goes through CpPhysToPoolVa to the POOL "
                    "byte, NOT the flat guest view. The condition that fires "
                    "this row (dest < 0x20000000) is unchanged, so the row is "
                    "still a true census of how many 0x3D destinations are "
                    "below the window; only the sentence about where they are "
                    "written is now out of date",
                    n, op, wordAddr);
    }
  }
  if (n <= 12 || (n % 200) == 0) {
    MCLA_LOG_WARN("CP-MEMWRITE #{} op={} dest={:08X} count={} stored={} "
                  "first={:08X} totalDwords={}", n, op, wordAddr & ~0x3u, count,
                  written, first,
                  g_memWriteDwords.load(std::memory_order_relaxed));
  }
}

void CpSnapshotDrawState(mcla::native::CpShaderProgram &vs,
                         mcla::native::CpShaderProgram &ps,
                         mcla::native::CpRenderStateSnapshot &rs) {
  vs = {};
  ps = {};
  rs = {};

  {
    std::lock_guard<std::mutex> lock(g_microcodeMutex);
    for (uint32_t stage = 0; stage < 2u; ++stage) {
      const CpMicrocodeImage &img = g_microcode[stage];
      mcla::native::CpShaderProgram &dst = (stage == 0u) ? vs : ps;
      if (!img.present) {

        dst.addrSpace = mcla::native::kCpShaderAddrAbsent;

        s_shipBody[stage].dwords = 0u;
        s_shipBody[stage].cap = mcla::native::kCpShaderBodyDwords;
        continue;
      }
      dst.present = 1u;
      dst.guestAddr = img.srcPhys;
      dst.dwords = img.totalDwords;
      dst.captured = img.captured;
      dst.embedded = img.embedded;

      dst.addrSpace = img.vaIsKernel ? mcla::native::kCpShaderAddrKernel
                                     : mcla::native::kCpShaderAddrGuest;

      const uint32_t cap = mcla::native::kCpShaderBodyDwords;
      const uint32_t n = (img.captured < cap) ? img.captured : cap;
      for (uint32_t i = 0; i < n; ++i) {
        dst.body[i] = img.dwords[i];
      }

      s_shipBody[stage].dwords = n;
      s_shipBody[stage].cap = cap;
      if (img.captured > cap) {

        s_shipBody[stage].truncated += 1u;
      }
      if (img.embedded != 0u) {
        s_shipBody[stage].embedded += 1u;
      }
    }
  }

  static constexpr uint32_t kSnapIndices[mcla::native::kCpSnapRegCount] = {
      kCpRegPaClipCntl,
      kCpRegPaSuScModeCntl,
      kCpRegPaClVteCntl,
      0x2380u,
      0x2381u,
      0x2382u,
      0x2383u,
      0x2002u,
      0x2001u,
      0x2201u,
      0x2104u,
      0x2200u,
      0x2202u,
      0x210Eu,
      0x210Fu, 0x2110u, 0x2111u, 0x2112u,
      0x2113u, 0x2114u,
      0x2081u, 0x2082u,
      0x2080u,
      0x231Du,
      0x210Du, 0x210Cu,
      0x2209u, 0x220Au, 0x220Bu,
  };
  for (uint32_t i = 0; i < mcla::native::kCpSnapRegCount; ++i) {
    const uint32_t idx = kSnapIndices[i];

    if (idx >= kXenosRegCount) {
      rs.regs[i] = 0u;
      continue;
    }
    const uint32_t word =
        g_xenosRegPresent[idx >> 5].load(std::memory_order_acquire);
    if (word & (1u << (idx & 31u))) {
      rs.presentMask |= (1u << i);
    }
    rs.regs[i] = g_xenosReg[idx].load(std::memory_order_relaxed);
  }
}

namespace {

void CpShaderConstantState(CpShaderConstantInfo &out) {

  static constexpr uint32_t kIdx[2] = {kCpRegSqVsConst, kCpRegSqPsConst};
  uint32_t val[2] = {0, 0};
  uint32_t pres[2] = {0, 0};
  (void)CpReadGuestRegisters(kIdx, 2u, val, pres);
  out.vsRegPresent = pres[0] != 0u;
  out.psRegPresent = pres[1] != 0u;
  out.vsBase = val[0] & 0x1FFu;
  out.vsSize = (val[0] >> 12) & 0x1FFu;
  out.psBase = val[1] & 0x1FFu;
  out.psSize = (val[1] >> 12) & 0x1FFu;

  uint32_t present = 0;
  constexpr uint32_t kFirstWord = kCpShaderConstantRegBase >> 5;
  constexpr uint32_t kLastWord =
      (kCpShaderConstantRegBase + kCpShaderConstantDwords) >> 5;
  for (uint32_t w = kFirstWord; w < kLastWord; ++w) {
    uint32_t bits = g_xenosRegPresent[w].load(std::memory_order_acquire);
    while (bits != 0u) {
      bits &= (bits - 1u);
      ++present;
    }
  }
  out.aluDwordsPresent = present;
}

void CpWriteShaderConstantFloat4(uint8_t *out, uint32_t entry) {
  const uint32_t reg = kCpShaderConstantRegBase + 4u * entry;
  for (uint32_t c = 0; c < 4u; ++c) {
    const uint32_t v = g_xenosReg[reg + c].load(std::memory_order_relaxed);
    out[c * 4u + 0u] = static_cast<uint8_t>(v >> 24);
    out[c * 4u + 1u] = static_cast<uint8_t>(v >> 16);
    out[c * 4u + 2u] = static_cast<uint8_t>(v >> 8);
    out[c * 4u + 3u] = static_cast<uint8_t>(v);
  }
}

}

void CpBridgeDraw(uint32_t seq, uint32_t opcode, uint32_t di, uint32_t prim,
                  uint32_t src, uint32_t idxSize, uint32_t numIdx,
                  uint32_t dmaBase, uint32_t dmaSize) {

  static const bool s_keepPm4Census = [] { const char *e = std::getenv("MCLA_PM4_CENSUS"); return e && e[0] == '1'; }();
  if (!s_keepPm4Census && !mcla::gnh::Pm4SubmitsDraws()) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  const uint32_t dmaWords = dmaSize & 0x00FFFFFFu;
  const uint32_t dmaSwap = (dmaSize >> 30) & 0x3u;

  const uint32_t idxBytes = (idxSize != 0u) ? 4u : 2u;

  const uint32_t ibVa = dmaBase & ~(idxBytes - 1u);
  const uint32_t ibBytes = dmaWords * idxBytes;
  const uint32_t fetchVbWrites =
      g_fetchVbWrites.load(std::memory_order_relaxed);

  auto refuse = [&](const char *what, std::atomic<uint32_t> &counter,
                    std::string_view detail) {
    const uint32_t n = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n % 200) == 0) {
      MCLA_LOG_WARN("CP-DRAW-REFUSE #{} what={} op=0x{:02X} src={} prim={} "
                    "numIdx={} idxFmt={} idxVa={:08X} idxBytes={} swap={} "
                    "initiator={:08X} fetchVbWrites={} {}",
                    n, what, opcode, src, prim, numIdx, idxSize, ibVa, ibBytes,
                    dmaSwap, di, fetchVbWrites, detail);
    }
  };

  static std::atomic<uint32_t> s_census{0};

  static std::atomic<uint32_t> g_bridgeMiniOnly{0};
  static std::atomic<uint32_t> g_bridgeStride0{0};

  static std::atomic<uint32_t> g_bridgeVfetchMulti{0};

  std::atomic<uint32_t> g_bridgeProgVsPresent{0};
  std::atomic<uint32_t> g_bridgeProgPsPresent{0};
  std::atomic<uint32_t> g_bridgeProgVsAbsent{0};
  std::atomic<uint32_t> g_bridgeProgPsAbsent{0};
  std::atomic<uint32_t> g_bridgeProgVsEmbedded{0};
  std::atomic<uint32_t> g_bridgeProgPsEmbedded{0};

  std::atomic<uint32_t> g_bridgeSnapCover[mcla::native::kCpSnapRegCount] = {};

  static std::atomic<uint32_t> g_bridgeTexCaptured{0};
  static std::atomic<uint32_t> g_bridgeTexTotal{0};
  static std::atomic<uint32_t> g_bridgeTexOverBind{0};
  static std::atomic<uint32_t> g_bridgeTexNoWindow{0};

  constexpr uint32_t kBridgeFetchWindowDwords =
      kRegFetchVbLast - kRegFetchVbFirst;
  static_assert(kBridgeFetchWindowDwords == 192u, "fetch window size drifted");
  const uint32_t cn = s_census.fetch_add(1, std::memory_order_relaxed) + 1u;

  if (cn <= 4u || (cn % 200u) == 0u) {
    CpVertexFetchSlot probe[1];

    const uint32_t slot0 = CpDecodeVertexFetchSlots(probe, 1u);
    MCLA_LOG_WARN(
        "CP-DRAW-CENSUS #{} src={} prim={} | no-index-buffer={} "
        "empty-index-buffer={} index-range-wrap={} index-unreadable={} "
        "no-vb-desc={} no-vertex-fetch-const={} microcode-absent={} "
        "vfetch-none={} vfetch-unreadable={} microcode-unsupported={} "
        "vfetch-mini-only={} vfetch-stride0={} vfetch-multi={} "
        "enqueued={} || fetchVbWrites={} "
        "vbSlot0Present={} vbSlotsTotal={} vbDecoded={} vbUndecodable={} "
        "fetchVbNoVertex={} || vfetch(found={} decoded={} none={} unreadable={} "
        "trunc={} stride0={} badFmt={}) || imLoad(vertex={} pixel={} immediate={} "
        "unreadable={} zeroSize={} startSet={} truncated={} dwords={}) "
        "ucodeVertexDwords={} || t3Unhandled={} scratchWB={} coherDirty={} || "
        "reg2mem(seen={} written={} same={} refuseReg={} unreadable={}) "
        "waitRegMem(seen={} reg={} mem={} sat={} satSpin={} timedOut={} "
        "neverWritten={} unmatchable={} unreadable={} spins={} waitedMs={} "
        "parked={} coherCleared={} coherNoop={}) "
        "eventShd(seen={} written={} "

        "counterStored={} unreadable={}) || prog(vs={} vsAbsent={} vsEmbedded={} "
        "ps={} psAbsent={} psEmbedded={}) || snapCover(2204={} 2205={} 2206={} "

        "2380={} 2381={} 2382={} 2383={} 2002={} 2001={})",
        cn, src, prim,
        g_bridgeNoIndexBuffer.load(std::memory_order_relaxed),
        g_bridgeEmptyIndex.load(std::memory_order_relaxed),
        g_bridgeIndexWrap.load(std::memory_order_relaxed),
        g_bridgeIndexUnreadable.load(std::memory_order_relaxed),
        g_bridgeNoVbDesc.load(std::memory_order_relaxed),
        g_bridgeNoVbFetchConst.load(std::memory_order_relaxed),
        g_bridgeNoMicrocode.load(std::memory_order_relaxed),
        g_bridgeVfetchNone.load(std::memory_order_relaxed),
        g_bridgeVfetchUnreadable.load(std::memory_order_relaxed),
        g_bridgeMicrocodeUnsup.load(std::memory_order_relaxed),
        g_bridgeMiniOnly.load(std::memory_order_relaxed),
        g_bridgeStride0.load(std::memory_order_relaxed),
        g_bridgeVfetchMulti.load(std::memory_order_relaxed),
        g_bridgeEnqueued.load(std::memory_order_relaxed), fetchVbWrites,
        slot0, g_fetchVbSlots.load(std::memory_order_relaxed),
        g_fetchVbDecoded.load(std::memory_order_relaxed),
        g_fetchVbUndecodable.load(std::memory_order_relaxed),
        g_fetchVbNoVertex.load(std::memory_order_relaxed),
        g_vfetchFound.load(std::memory_order_relaxed),
        g_vfetchDecoded.load(std::memory_order_relaxed),
        g_vfetchNone.load(std::memory_order_relaxed),
        g_vfetchUnreadable.load(std::memory_order_relaxed),
        g_vfetchTrunc.load(std::memory_order_relaxed),
        g_vfetchStride0.load(std::memory_order_relaxed),
        g_vfetchBadFmt.load(std::memory_order_relaxed),
        g_imLoadVertex.load(std::memory_order_relaxed),
        g_imLoadPixel.load(std::memory_order_relaxed),
        g_imLoadImmediate.load(std::memory_order_relaxed),
        g_imLoadUnreadable.load(std::memory_order_relaxed),
        g_imLoadZeroSize.load(std::memory_order_relaxed),
        g_imLoadStartSet.load(std::memory_order_relaxed),
        g_imLoadTruncated.load(std::memory_order_relaxed),
        g_imLoadDwords.load(std::memory_order_relaxed),
        CpVertexMicrocodeDwords(), g_t3Unhandled.load(std::memory_order_relaxed),
        g_scratchWritebacks.load(std::memory_order_relaxed),
        g_coherDirty.load(std::memory_order_relaxed),

        g_r2mSeen.load(std::memory_order_relaxed),
        g_r2mWritten.load(std::memory_order_relaxed),
        g_r2mSame.load(std::memory_order_relaxed),
        g_r2mRefusedReg.load(std::memory_order_relaxed),
        g_r2mUnreadable.load(std::memory_order_relaxed),
        g_waitRegMemSeen.load(std::memory_order_relaxed),
        g_waitRegMemReg.load(std::memory_order_relaxed),
        g_waitRegMemMem.load(std::memory_order_relaxed),
        g_waitRegMemSat.load(std::memory_order_relaxed),
        g_waitRegMemSatSpin.load(std::memory_order_relaxed),
        g_waitRegMemTimeout.load(std::memory_order_relaxed),
        g_waitRegMemNeverWritten.load(std::memory_order_relaxed),
        g_waitRegMemUnmatchable.load(std::memory_order_relaxed),
        g_waitRegMemUnreadable.load(std::memory_order_relaxed),
        g_waitRegMemSpins.load(std::memory_order_relaxed),
        g_waitRegMemWaitedMs.load(std::memory_order_relaxed),
        g_waitRegMemParked.load(std::memory_order_relaxed),
        g_coherentCleared.load(std::memory_order_relaxed),
        g_coherentNoop.load(std::memory_order_relaxed),
        g_shdSeen.load(std::memory_order_relaxed),
        g_shdWritten.load(std::memory_order_relaxed),
        g_shdCounterStored.load(std::memory_order_relaxed),
        g_shdUnreadable.load(std::memory_order_relaxed),

        g_bridgeProgVsPresent.load(std::memory_order_relaxed),
        g_bridgeProgVsAbsent.load(std::memory_order_relaxed),
        g_bridgeProgVsEmbedded.load(std::memory_order_relaxed),
        g_bridgeProgPsPresent.load(std::memory_order_relaxed),
        g_bridgeProgPsAbsent.load(std::memory_order_relaxed),
        g_bridgeProgPsEmbedded.load(std::memory_order_relaxed),

        g_bridgeSnapCover[mcla::native::kCpSnapPaClipCntl].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapPaSuScModeCntl].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapPaClVteCntl].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapPolyOffFrontScale].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapPolyOffFrontOffset].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapPolyOffBackScale].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapPolyOffBackOffset].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapDepthInfo].load(std::memory_order_relaxed),
        g_bridgeSnapCover[mcla::native::kCpSnapColorInfo].load(std::memory_order_relaxed));
  }

  CpReportVertexFetchSlots("draw");

  {
    static std::atomic<uint32_t> g_shaderConstCensus{0};
    const uint32_t scn =
        g_shaderConstCensus.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (scn <= 8u || (scn % 200u) == 0u) {
      CpShaderConstantInfo info;
      CpShaderConstantState(info);
      MCLA_LOG_WARN(
          "CP-SHADERCONST #{} vsRegPresent={} vsBase={} vsSize={} "
          "psRegPresent={} psBase={} psSize={} aluDwordsPresent={} "
          "aluDwords={} | console: cN(vs)=array[vsBase+N], cN(ps)="
          "array[psBase+N] (shader_interpreter.cc:260-284)",
          scn, info.vsRegPresent ? 1 : 0, info.vsBase, info.vsSize,
          info.psRegPresent ? 1 : 0, info.psBase, info.psSize,
          info.aluDwordsPresent, kCpShaderConstantDwords);
    }
  }

  const bool isIndexed = (src == 0u);
  if (src != 0u && src != 2u) {

    refuse("no-index-buffer", g_bridgeNoIndexBuffer,
           src == 1u
               ? "- source_select is kImmediate: unsupported upstream too "
                 "(command_processor.cc:1348-1356, draw_succeeded = 0). The VGT "
                 "immediate-data field is not decoded anywhere in this tree."
               : "- source_select is the invalid class 3: upstream takes the "
                 "default arm, draw_succeeded = 0 (command_processor.cc:"
                 "1362-1366). NOT treated as kAutoIndex, because upstream does "
                 "not either.");
    return;
  }

  if (isIndexed && ibBytes == 0u) {

    refuse("empty-index-buffer", g_bridgeEmptyIndex,
           "- kDMA draw with VGT_DMA_SIZE.num_words == 0: no index elements.");
    return;
  }

  if (isIndexed &&
      static_cast<uint64_t>(ibVa) + static_cast<uint64_t>(ibBytes) >
          0x100000000ull) {
    refuse("index-range-wrap", g_bridgeIndexWrap,
           "- VGT_DMA_BASE + VGT_DMA_SIZE.num_words*elemSize leaves the 4 GiB "
             "guest window (would wrap); NOT read.");
    return;
  }
  if (isIndexed && !mem.IsValid(ibVa, ibBytes)) {
    refuse("index-unreadable", g_bridgeIndexUnreadable,
           "- resolved index buffer is outside the guest window.");
    return;
  }

  CpVertexFetchSlot slots[8];
  const uint32_t nSlots = CpDecodeVertexFetchSlots(slots, 8u);
  if (fetchVbWrites == 0u) {
    refuse("no-vb-desc", g_bridgeNoVbDesc,
           "- index buffer validated, but the fetch/VB constant block "
             "0x4800-0x48BF has ZERO writes, so the guest has never described a "
             "vertex buffer. That block holds the fetch CONSTANTS "
             "(SHADER_CONSTANT_FETCH_00_0 .. _31_5, register_table.inc:2697+); "
             "nothing in it was written, so no descriptor exists.");
    return;
  }
  if (nSlots == 0u) {
    refuse("no-vertex-fetch-const", g_bridgeNoVbFetchConst,
           "- the fetch/VB block IS written (fetchVbWrites>0) but no slot "
             "decodes to FetchConstantType::kVertex (xenos.h:1106), so the "
             "writes are texture/loop constants sharing the window, not a "
             "vertex stream.");
    return;
  }
  const uint32_t ucodeDwords = CpVertexMicrocodeDwords();
  if (ucodeDwords == 0u) {
    refuse("microcode-absent", g_bridgeNoMicrocode,
           "- a kVertex fetch constant EXISTS and is decoded (base, length and "
             "endian are known) but no PM4_IM_LOAD has delivered a vertex "
             "program, so no attribute is bound to a stride or a format.");
    return;
  }

  uint32_t blocks = 0u;
  CpVertexDescriptor desc[8];
  const uint32_t nDesc =
      CpDecodeVertexDescriptor(desc, 8u, numIdx, "bridge", &blocks);
  if (nDesc == 0u) {
    if (blocks == 0u) {
      refuse("vfetch-none", g_bridgeVfetchNone,
             "- a kVertex fetch constant is decoded and a vertex program of " +
                 std::to_string(ucodeDwords) +
                 " dwords is captured, but the walk found NO exec block (no "
                 "kExec/kCondExec among the control-flow words), so no fetch word "
                 "could be selected. Either the walk is wrong or this is not a "
                 "vertex program. CP-MICROCODE-UNSUPPORTED "
                 "reason=no-instruction.");
      CpNoteMicrocodeUnsupported("no-instruction", slots[0].index,
                                 slots[0].physBase, slots[0].sizeWords);
    } else if (g_vfetchUnreadable.load(std::memory_order_relaxed) > 0u) {
      refuse("vfetch-unreadable", g_bridgeVfetchUnreadable,
             "- exec blocks were found and a kVertexFetch WAS decoded, but its "
               "fetch-constant slot did not resolve to FetchConstantType::kVertex "
               "in the 0x4800 block. NO descriptor is emitted. See "
               "CP-FETCHVB-INSTR could-not-resolve.");
      CpNoteMicrocodeUnsupported("unreadable", slots[0].index,
                                 slots[0].physBase, slots[0].sizeWords);
    } else {
      refuse("vfetch-none", g_bridgeVfetchNone,
             "- " + std::to_string(blocks) +
                 " exec block(s) walked, every fetch word examined, and none had "
                 "opcode 0 (ucode::FetchOpcode::kVertexFetch, ucode.h:532). This "
                 "program does not fetch vertices. CP-MICROCODE-UNSUPPORTED "
                 "reason=no-instruction.");
      CpNoteMicrocodeUnsupported("no-instruction", slots[0].index,
                                 slots[0].physBase, slots[0].sizeWords);
    }
    return;
  }

  const CpVertexDescriptor *stream = nullptr;
  uint32_t nFull = 0u;
  bool multi_stream = false;
  for (uint32_t i = 0u; i < nDesc; ++i) {
    if (desc[i].miniFetch != 0u) {
      continue;
    }
    ++nFull;
    if (stream == nullptr) {
      stream = &desc[i];
    } else if (desc[i].slotIndex != stream->slotIndex
               || desc[i].baseVa != stream->baseVa
               || desc[i].strideBytes != stream->strideBytes) {

      multi_stream = true;
    }
  }
  if (stream == nullptr) {
    refuse("vfetch-mini-only", g_bridgeMiniOnly,
           "- " + std::to_string(nDesc) +
               " descriptor(s) decoded, every one a vfetch_mini (opcode 0 with "
               "the is_mini_fetch bit set, ucode.h:769 - the bit gpu_cp.cpp:920 "
               "reads as t[1] bit 30). A mini fetch reuses the address its "
               "vfetch_full computed and its stride()/offset() do not apply "
               "(ucode.h:701-702, :737-739), so there is no stream to name. NOT "
               "drawn as a zero-stride stream.");
    return;
  }

  if (multi_stream) {
    static uint32_t s_logMultiStream = 0;
    if (++s_logMultiStream <= 10) {
      MCLA_LOG_INFO("CP-VFETCH-MULTI: carrying {} full fetches across multiple streams", nFull);
    }
  }

  if (stream->strideBytes == 0u) {
    refuse("vfetch-stride0", g_bridgeStride0,
           "- slot " + std::to_string(stream->slotIndex) +
               " decodes to a vfetch_full whose stride() is 0 dwords, so "
               "consecutive vertices are not addressable. Measured, not "
               "assumed; NOT drawn as a zero-stride stream.");
    return;
  }

  if (stream->endian > 3u) {
    static std::atomic<uint32_t> g_bridgeVbEndian{0};
    refuse("vb-endian-unarchitected", g_bridgeVbEndian,
           "- fetch-constant slot " + std::to_string(stream->slotIndex) +
               " carries endianness=" + std::to_string(stream->endian) +
               " (k8in32, xenos.h:196 / :1061-1064), so every 32-bit word of "
               "this stream is stored by the guest big-endian and must be "
               "byte-reversed before a host float can read it. The reference "
               "reverses it: raw dword load at shader_interpreter.cc:1031-1032 "
               "then GpuSwap(dword, fetch_constant.endian) at :1048-1049, the "
               "same shape at draw_util.cc:839-849. This tree copies the "
               "stream verbatim (mem.ReadBytes in the DRAW_CAPTURED case, "
               "src/render_thread.cpp:2131) and the backend reads those bytes "
               "straight into a host float "
               "(src/d3d12_backend.cpp:2975), so every lane arrives reversed: "
               "vertex 0 lane 0 reads 0x000000BF = 2.68e-43 where the "
               "architected value is 0xBF000000 = -0.5. The selector now "
               "crosses the queue boundary (CpVertexElement::endianness, "
               "render_queue.h, filled at the element loop below) and the "
               "index half's equivalent already works (dc.ibSwap), so the "
               "vertex half now matches it. This line fires only for a "
               "selector OUTSIDE the guest's 2-bit field, which is a producer "
               "value rather than a guest one. NOT masked, and no value is "
               "substituted. base=" +
               std::to_string(stream->baseVa) +
               " size=" + std::to_string(stream->sizeBytes) +
               " stride=" + std::to_string(stream->strideBytes) +
               " elements=" + std::to_string(nDesc) + ".");
    return;
  }

  const CpVertexDescriptor &d0 = *stream;
  if (kCpVertexDescriptorComplete) {
    mcla::native::RenderCommand cmd;
    cmd.type = mcla::native::RenderCommand::DRAW_CAPTURED;
    auto &dc = cmd.data.emplace<mcla::native::DrawCapturedCommand>();
    dc.vbBase = d0.baseVa;
    dc.vbSize = d0.sizeBytes;

    dc.vbStride = d0.strideBytes;

    dc.vbFormat.xenos = d0.formatXenos;
    dc.vbFormat.dxgi = d0.dxgiFormat;
    dc.vbFormat.bytes = CpXenosFormatBytes(d0.formatXenos);
    dc.vbFormat.known = d0.isKnownFormat ? 1u : 0u;
    dc.vbDescCount = nDesc;
    dc.vbFullCount = nFull;
    dc.vbStreamCount = 0u;
    for (uint32_t i = 0u; i < nDesc; ++i) {
      if (desc[i].miniFetch != 0u) continue;
      bool found = false;
      for (uint32_t s = 0u; s < dc.vbStreamCount; ++s) {
        if (dc.vbStreams[s].slotIndex == desc[i].slotIndex &&
            dc.vbStreams[s].vbBase == desc[i].baseVa &&
            dc.vbStreams[s].vbStride == desc[i].strideBytes) {
          found = true;
          break;
        }
      }
      if (!found && dc.vbStreamCount < 4u) {
        dc.vbStreams[dc.vbStreamCount].slotIndex = desc[i].slotIndex;
        dc.vbStreams[dc.vbStreamCount].vbBase = desc[i].baseVa;
        dc.vbStreams[dc.vbStreamCount].vbStride = desc[i].strideBytes;
        dc.vbStreams[dc.vbStreamCount].vbSize = desc[i].sizeBytes;
        ++dc.vbStreamCount;
      }
    }

    dc.vbElementCount = 0u;
    for (uint32_t i = 0u; i < nDesc; ++i) {
      if (dc.vbElementCount >= mcla::native::kCpVertexElementMax) {
        break;
      }
      const CpVertexDescriptor &e = desc[i];
      mcla::native::CpVertexElement &el = dc.vbElements[dc.vbElementCount];
      el.elementIndex = e.elementIndex;
      el.dstReg = e.dstReg;
      el.dstRegAm = e.dstRegAm;
      el.srcReg = e.srcReg;
      el.srcRegAm = e.srcRegAm;
      el.srcSwizzle = e.srcSwizzle;
      el.dstSwizzle = e.destSwizzle;
      el.slotIndex = e.slotIndex;
      el.strideBytes = e.strideBytes;
      el.offsetBytes = e.offsetBytes;
      el.miniFetch = e.miniFetch;
      el.predicated = e.predicated;
      el.conditional = e.conditional;
      el.predCondition = e.predCondition;
      el.indexRounded = e.indexRounded;

      el.endianness = e.endian;

      el.fmt.xenos = e.formatXenos;
      el.fmt.dxgi = e.dxgiFormat;
      el.fmt.bytes = CpXenosFormatBytes(e.formatXenos);
      el.fmt.known = e.isKnownFormat ? 1u : 0u;
      ++dc.vbElementCount;
    }

    dc.ibBase = ibVa;
    dc.ibSize = ibBytes;
    dc.frameId = 0u;

    dc.ibFmt = idxSize;
    dc.ibSwap = dmaSwap;
    dc.numIndices = numIdx;
    dc.idxOffset = CpRegPeek(0x02102u);
    dc.primitiveTopology = prim;
    dc.sourceSelect = src;
    if (prim == 8u && src == 2u && numIdx == 3u && dc.vbStreamCount == 1u) {
      const uint64_t offset = uint64_t(dc.idxOffset) * dc.vbStride;
      const uint64_t length = uint64_t(numIdx) * dc.vbStride;
      if (length != 0 && length <= sizeof(dc.rectVertexBytes) &&
          offset + length <= dc.vbSize && uint64_t(dc.vbBase) + offset + length <= (1ull << 32) &&
          mem.ReadBytes(dc.vbBase + static_cast<uint32_t>(offset), dc.rectVertexBytes, static_cast<uint32_t>(length))) {
        dc.rectVertexByteCount = static_cast<uint32_t>(length);
        dc.rectVertexByteOffset = static_cast<uint32_t>(offset);
      }
    }
    dc.cpSeq = seq;
    dc.opcode = opcode;
    dc.initiator = di;
    dc.psoHash = 0u;

    {
      constexpr uint32_t kWinDwords = kRegFetchVbLast - kRegFetchVbFirst;
      uint32_t win[kWinDwords];
      uint32_t pres[kWinDwords];

      uint32_t idx[kWinDwords];
      for (uint32_t i = 0; i < kWinDwords; ++i) idx[i] = kRegFetchVbFirst + i;
      const bool ok = CpReadGuestRegisters(idx, kWinDwords, win, pres);
      uint32_t found = 0;
      uint32_t overBind = 0;
      uint32_t texSlots = 0;
      uint32_t vertexSlots = 0;
      uint32_t baseAddrs[32] = {};
      if (ok) {
        for (uint32_t slot = 0; slot < 32u; ++slot) {
          const uint32_t base = slot * 6u;
          if (!pres[base]) continue;
          const uint32_t d0 = win[base];
          const uint32_t type = d0 & 3u;
          if (type == 2u) ++texSlots;
          else if (type == 3u) ++vertexSlots;
          if (type != 2u) continue;
          if (found >= mcla::native::kCpMaxTextureDescriptors) { ++overBind; continue; }

          baseAddrs[found] = win[base + 1] & 0xFFFFF000u;

          uint32_t phys = win[base + 1] & 0xFFFFF000u;
          uint32_t poolVa = 0;
          if (phys < 0x20000000u) {
            poolVa = CpPhysToPoolVa(phys, "TEX-DESC");
          } else {
            uint32_t out = 0;
            if (mcla::boot::TranslatePhysViewToPoolVa(phys, &out) ==
                mcla::boot::PhysViewResult::kMapped) {
              poolVa = out;
            } else {
              poolVa = 0;
            }
          }
          dc.texturePoolVa[found] = poolVa;
          {
            const uint32_t mipPhys = win[base + 5] & 0xFFFFF000u;
            uint32_t mipVa = 0;
            if (mipPhys != 0u) {
              if (mipPhys < 0x20000000u) {
                mipVa = CpPhysToPoolVa(mipPhys, "TEX-MIP");
              } else if (mcla::boot::TranslatePhysViewToPoolVa(mipPhys, &mipVa) !=
                         mcla::boot::PhysViewResult::kMapped) {
                mipVa = 0;
              }
            }
            dc.texturePoolVaMip[found] = mipVa;
          }
          dc.textureFetchSlot[found] = static_cast<uint8_t>(slot);

          for (uint32_t d = 0; d < 6u; ++d) {
            const uint32_t w = win[base + d];
            dc.textureDescriptorBytes[found][d * 4u + 0u] =
                static_cast<uint8_t>((w >> 24) & 0xFFu);
            dc.textureDescriptorBytes[found][d * 4u + 1u] =
                static_cast<uint8_t>((w >> 16) & 0xFFu);
            dc.textureDescriptorBytes[found][d * 4u + 2u] =
                static_cast<uint8_t>((w >> 8) & 0xFFu);
            dc.textureDescriptorBytes[found][d * 4u + 3u] =
                static_cast<uint8_t>(w & 0xFFu);
          }
          ++found;
        }
      }
      dc.textureCount = found;
      if (found > 0u) {
        g_bridgeTexCaptured.fetch_add(1, std::memory_order_relaxed);
      }
      g_bridgeTexTotal.fetch_add(found, std::memory_order_relaxed);
      g_bridgeTexOverBind.fetch_add(overBind, std::memory_order_relaxed);
      if (!ok) {
        g_bridgeTexNoWindow.fetch_add(1, std::memory_order_relaxed);
      }
      if (found > 0u && (g_bridgeTexCaptured.load(std::memory_order_relaxed) <= 8u ||
          (g_bridgeTexCaptured.load(std::memory_order_relaxed) % 200u) == 0u)) {

        char addrBuf[256] = {};
        int pos = 0;
        for (uint32_t i = 0; i < found && pos < 240; ++i) {
          if (i > 0) pos += std::snprintf(addrBuf + pos, 256 - pos, ",");
          pos += std::snprintf(addrBuf + pos, 256 - pos, "0x%08X", baseAddrs[i]);
        }
        MCLA_LOG_INFO("CP-TEXDESC-CAPTURE #{} draw={} texSlots={} vertexSlots={} "
                      "carried={} overBind={} windowReadOk={} baseAddrs=[{}] "
                      "| totals captured={} total={} overBind={} noWindow={}",
                      g_bridgeTexCaptured.load(std::memory_order_relaxed), seq,
                      texSlots, vertexSlots, found, overBind, ok ? 1 : 0, addrBuf,
                      g_bridgeTexCaptured.load(std::memory_order_relaxed),
                      g_bridgeTexTotal.load(std::memory_order_relaxed),
                      g_bridgeTexOverBind.load(std::memory_order_relaxed),
                      g_bridgeTexNoWindow.load(std::memory_order_relaxed));
      }
    }

    CpSnapshotDrawState(dc.vsProgram, dc.psProgram, dc.rasterState);

    const bool vsHasAddr =
        (dc.vsProgram.present != 0u && dc.vsProgram.embedded == 0u);
    const bool psHasAddr =
        (dc.psProgram.present != 0u && dc.psProgram.embedded == 0u);
    (vsHasAddr ? g_bridgeProgVsPresent : g_bridgeProgVsAbsent)
        .fetch_add(1, std::memory_order_relaxed);
    (psHasAddr ? g_bridgeProgPsPresent : g_bridgeProgPsAbsent)
        .fetch_add(1, std::memory_order_relaxed);
    if (dc.vsProgram.embedded != 0u) {
      g_bridgeProgVsEmbedded.fetch_add(1, std::memory_order_relaxed);
    }
    if (dc.psProgram.embedded != 0u) {
      g_bridgeProgPsEmbedded.fetch_add(1, std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < mcla::native::kCpSnapRegCount; ++i) {
      if (dc.rasterState.presentMask & (1u << i)) {
        g_bridgeSnapCover[i].fetch_add(1, std::memory_order_relaxed);
      }
    }

    if (mcla::gnh::Pm4BridgeDraw(dc)) {
      mcla::native::g_commandQueue.push(std::move(cmd));
    }
    const uint32_t n =
        g_bridgeEnqueued.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (n <= 8u || (n % 200u) == 0u) {

      MCLA_LOG_WARN("CP-DRAW-BRIDGE #{} op=0x{:02X} prim={} numIdx={} "
                    "vb={:08X}+{} stride={} fmtB={} ib={:08X}+{} elem={}B "
                    "swap={} idxOff={:08X} vf={} dxgi={} vbOff={} swiz={:03X} "
                    "nDesc={} nFull={} indexed={} | vsProg={:08X}/sp{}/{}d "
                    "psProg={:08X}/sp{}/{}d rsPresent={:08X} -> render thread"
                    " bodyVs={}/{} bodyPs={}/{} bodyTruncVs={} bodyTruncPs={}",
                    n, opcode, prim, numIdx, dc.vbBase, dc.vbSize, dc.vbStride,
                    dc.vbFormat.bytes, ibVa, ibBytes, idxBytes, dmaSwap,
                    dc.idxOffset, d0.formatXenos, d0.dxgiFormat, d0.offsetBytes,
                    d0.destSwizzle, nDesc, nFull, isIndexed ? 1u : 0u,
                    dc.vsProgram.guestAddr, dc.vsProgram.addrSpace,
                    dc.vsProgram.dwords, dc.psProgram.guestAddr,
                    dc.psProgram.addrSpace, dc.psProgram.dwords,
                    dc.rasterState.presentMask,
                    s_shipBody[0].dwords, s_shipBody[0].cap,
                    s_shipBody[1].dwords, s_shipBody[1].cap,
                    s_shipBody[0].truncated, s_shipBody[1].truncated);

      for (uint32_t ei = 0u; ei < dc.vbElementCount; ++ei) {
        const mcla::native::CpVertexElement &el = dc.vbElements[ei];
        MCLA_LOG_WARN(
            "CP-FETCHVB-ELEM #{} elem={}/{} dstReg={} dstAm={} srcReg={} "
            "srcAm={} srcSwiz={} dstSwiz={:03X} slot={} vf={} dxgi={} "
            "fmtB={} known={} strideB={} offB={} mini={} pred={} cond={} "
            "predCond={} idxRnd={}",
            n, el.elementIndex, dc.vbElementCount, el.dstReg, el.dstRegAm,
            el.srcReg, el.srcRegAm, el.srcSwizzle, el.dstSwizzle, el.slotIndex,
            el.fmt.xenos, el.fmt.dxgi, el.fmt.bytes, el.fmt.known,
            el.strideBytes, el.offsetBytes, el.miniFetch, el.predicated,
            el.conditional, el.predCondition, el.indexRounded);
      }
    }
  }
}

void CpDrainIndirectBufferByPhys(uint32_t listPtr, uint32_t listLen, int depth);

bool CpLutRegRange(uint32_t reg) {
  return reg >= kRegDcLutRwIndex && reg <= kRegDcLutLast;
}

void CpLutScanBuffer(uint32_t byteAddr, uint32_t dwordCount, int depth) {
  static const bool s_off = [] {
    const char *e = std::getenv("MCLA_NO_CP_LUT_SCAN");
    return e && e[0] == '1';
  }();
  if (s_off || depth > 4 || dwordCount == 0u || byteAddr == 0u) return;
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t p = 0;
  while (p < dwordCount) {
    uint32_t h = 0;
    if (!mem.ReadU32BE(byteAddr + 4u * p, &h)) return;
    const uint32_t t = h >> 30;
    if (t == 2u) { ++p; continue; }
    const uint32_t n = ((h >> 16) & 0x3FFFu) + 1u;
    if (t == 0u) {
      const uint32_t base = h & kType0BaseMask;
      const bool one = ((h >> 15) & 0x1u) != 0u;
      if (CpLutRegRange(base) || CpLutRegRange(base + n - 1u)) {
        for (uint32_t i = 0; i < n && p + 1u + i < dwordCount; ++i) {
          uint32_t v = 0;
          if (!mem.ReadU32BE(byteAddr + 4u * (p + 1u + i), &v)) break;
          const uint32_t reg = one ? base : (base + i);
          if (CpLutRegRange(reg)) CpRegPoke(reg, v);
        }
      }
      p += 1u + n;
      continue;
    }
    if (t == 3u) {
      const uint32_t op = (h >> 8) & 0x7Fu;
      if (op == kPm4IndirectBuffer && n >= 2u && p + 2u < dwordCount) {
        uint32_t ptr = 0, ln = 0;
        if (mem.ReadU32BE(byteAddr + 4u * (p + 1u), &ptr) &&
            mem.ReadU32BE(byteAddr + 4u * (p + 2u), &ln))
          CpDrainIndirectBufferByPhys(ptr, ln, depth + 1);
      }
      p += 1u + n;
      continue;
    }
    break;
  }
}

std::atomic<uint32_t> g_zpdWatchLo[8]{}, g_zpdWatchHi[8]{}, g_zpdWatchN{0};
void CpDrainIndirectBufferByPhys(uint32_t listPtr, uint32_t listLen, int depth) {
  const uint32_t pv = CpPhysToPoolVa(listPtr, "LUT_SCAN_IB");
  if (pv != 0u) CpLutScanBuffer(pv & ~0x3u, listLen & 0xFFFFFu, depth);
}

bool CpExecInvalidateState(uint32_t byteAddr, uint32_t count,
                           uint32_t &outAdvanceDwords) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  outAdvanceDwords = count + 1u;
  if (count < 1u) {
    return true;
  }
  uint32_t mask = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &mask)) {

    return true;
  }
  const uint32_t n = g_invalidateState.fetch_add(1, std::memory_order_relaxed) + 1u;
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN(
        "CP-INVALIDATE-STATE #{} mask={:08X} - operand READ AND DISCARDED, "
        "nothing invalidated: command_processor.cc:1597's "
        "driver_->InvalidateState(mask) is COMMENTED OUT in the reference "
        "too, so this host is not skipping work the reference does || seen={} "
        "binMask={:016X} binSelect={:016X}",
        n, mask, n, g_binMask.load(std::memory_order_relaxed),
        g_binSelect.load(std::memory_order_relaxed));
  }
  return true;
}

bool CpExecSetBinReg(uint32_t opcode, uint32_t byteAddr, uint32_t count,
                     uint32_t &outAdvanceDwords) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  outAdvanceDwords = count + 1u;
  if (count < 1u) {
    return true;
  }
  uint32_t value = 0;
  if (!mem.ReadU32BE(byteAddr + 4u, &value)) {

    return true;
  }
  const bool isMask = (opcode == kPm4SetBinMaskLo || opcode == kPm4SetBinMaskHi);
  const bool isLo = (opcode == kPm4SetBinMaskLo || opcode == kPm4SetBinSelectLo);
  std::atomic<uint64_t> &reg = isMask ? g_binMask : g_binSelect;
  const uint64_t old = reg.load(std::memory_order_relaxed);

  const uint64_t merged =
      isLo ? ((old & 0xFFFFFFFF00000000ull) | (uint64_t)value)
           : ((old & 0xFFFFFFFFull) | (static_cast<uint64_t>(value) << 32));
  reg.store(merged, std::memory_order_relaxed);
  const uint32_t n = g_binRegWrites.fetch_add(1, std::memory_order_relaxed) + 1u;
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN(
        "CP-BINREG #{} op={:02X} name={} value={:08X} old={:016X} "
        "new={:016X} - {} half of the 64-bit PFP {} register, merged exactly as "
        "command_processor.cc:{} does (LO preserves the high half, HI the low "
        "half). READER: the predicate gate at command_processor.cc:708-709, "
        "which skips a packet whose header bit 0 is set when "
        "(binSelect & binMask)==0 - implemented in DrainPacketAt || writes={}",
        n, opcode, isMask ? "BIN_MASK" : "BIN_SELECT", value, old, merged,
        isLo ? "LOW" : "HIGH", isMask ? "BIN_MASK" : "BIN_SELECT",
        isMask ? (isLo ? "793-797" : "798-803") : (isLo ? "804-808" : "809-814"),
        n);
  }
  return true;
}

bool CpExecInterrupt(uint32_t byteAddr, uint32_t count, uint32_t header,
                     uint32_t &outAdvanceDwords) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  outAdvanceDwords = count + 1u;
  uint32_t cpuMask = 0;
  const bool read = mem.ReadU32BE(byteAddr + 4u, &cpuMask);

  uint32_t cpus = 0;
  for (uint32_t n = 0; n < 6u; ++n) {
    if (cpuMask & (1u << n)) {
      cpus |= (1u << n);
    }
  }
  const uint32_t n = g_interruptSeen.fetch_add(1, std::memory_order_relaxed) + 1u;

  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN(
        "CP-INTERRUPT #{} hdr={:08X} mask={:08X} cpus={:08X} operands={} "
        "read={} - decoded from the packet's own words: mask is operand dword 1 "
        "(command_processor.cc:906) and cpus is the set of CPU indices its loop "
        "at :907-911 would pass as the second argument to "
        "graphics_system.cc:241. F-818: NOW DISPATCHED via "
        "VdDispatchGraphicsInterrupt (imports.cpp) -- the consumer's r3==1 arm "
        "is fully measured (0x82411490-0x824114FC) and clears the "
        "PM4_WAIT_REG_MEM fence byte at [mb+0], which is what un-parks ring A. "
        "The handler does not advance the reader, the caller does.",
        n, header, cpuMask, cpus, count, read ? 1 : 0);
  }

  if (read && cpus != 0) {
    VdDispatchGraphicsInterrupt(cpus);
  }
  return true;
}

static void LogXeSwap(uint32_t magic, uint32_t fb, uint32_t width, uint32_t height) {
  constexpr uint32_t kSwapMagic = 0x53574150u;
  const uint64_t n = g_swapCount.fetch_add(1) + 1;
  if (n <= 10 || (n % 300) == 0) {
    MCLA_LOG_INFO("CP: XE_SWAP #{} magic={:08X} magicOk={} fb={:08X} {}x{}", n,
                  magic, magic == kSwapMagic ? 1 : 0, fb, width, height);
  }
}

std::atomic<uint32_t> g_zpdLastHdr{0}, g_zpdLastAddr{0};
bool DrainPacketAt(uint32_t byteAddr, int depth, uint32_t &outAdvanceDwords) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  uint32_t header = 0;
  if (!mem.ReadU32BE(byteAddr, &header)) {
    return false;
  }

  const uint32_t type = header >> 30;
  if (type == 2) {
    outAdvanceDwords = 1;
    return true;
  }

  if (type == 1) {
    const uint32_t reg1 = header & 0x7FFu;
    const uint32_t reg2 = (header >> 11) & 0x7FFu;
    uint32_t d1 = 0, d2 = 0;
    const bool ok1 = mem.ReadU32BE(byteAddr + 4u, &d1);
    const bool ok2 = mem.ReadU32BE(byteAddr + 8u, &d2);
    outAdvanceDwords = 3;
    if (!ok1 || !ok2) {
      const uint32_t n =
          g_type1Unreadable.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (n <= 8u || (n % 200u) == 0u) {
        MCLA_LOG_WARN("CP-TYPE1-UNREADABLE #{} at {:08X} reg1={:04X} reg2={:04X} "
                      "ok1={} ok2={} - packet length is fixed (3 dwords) so the "
                      "buffer still advances; NOTHING stored for the failed word",
                      n, byteAddr, reg1, reg2, ok1 ? 1 : 0, ok2 ? 1 : 0);
      }
      return true;
    }
    CpRegPoke(reg1, d1);
    CpRegPoke(reg2, d2);
    const uint32_t n = g_type1Seen.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (n <= 12u || (n % 500u) == 0u) {
      MCLA_LOG_WARN("CP-TYPE1 #{} at {:08X} reg1={:04X} val1={:08X} reg2={:04X} "
                    "val2={:08X} advance=3 (command_processor.cc:663-675) || "
                    "type1={} unreadable={}",
                    n, byteAddr, reg1, d1, reg2, d2, n,
                    g_type1Unreadable.load(std::memory_order_relaxed));
    }
    return true;
  }

  if (type == 0) {
    const uint32_t count = ((header >> 16) & 0x3FFFu) + 1u;
    static std::atomic<uint32_t> ibType0Seen{0};
    if (ibType0Seen.fetch_add(1) < 20) {
      MCLA_LOG_INFO("CP[IB]: TYPE0 base={:04X} count={} writeOne={}",
                    header & kType0BaseMask, count,
                    ((header >> 15) & 0x1u) ? 1 : 0);
    }
    CpType0Write(header, byteAddr, count);
    outAdvanceDwords = count + 1u;
    return true;
  }

  if (type != 3) {
    MCLA_LOG_WARN("CP[IB]: unsupported packet type={} at {:08X}", type,
                  byteAddr);
    return false;
  }

  const uint32_t count = ((header >> 16) & 0x3FFFu) + 1u;
  const uint32_t opcode = (header >> 8) & 0x7Fu;
  {
    static const bool zp = [] { const char *e = std::getenv("MCLA_TEMP_ZPD"); return e && e[0] == '1'; }();
    static std::atomic<uint32_t> hist[128]{}; static std::atomic<uint32_t> tot{0};
    if (zp) { g_zpdLastHdr.store(header); g_zpdLastAddr.store(byteAddr); hist[opcode].fetch_add(1); const uint32_t t = tot.fetch_add(1) + 1;
      if (t > 820000 && (t % 500) == 0) MCLA_LOG_ERROR("ZPD-IBTICK t={} 5B={} 58={} 3C={} 22={}", t, hist[0x5B].load(), hist[0x58].load(), hist[0x3C].load(), hist[0x22].load());
      if (t == 20000 || (t % 20000) == 0) {
        std::string r; for (int i = 0; i < 128; ++i) if (hist[i].load()) r += fmt::format(" {:02X}={}", i, hist[i].load());
        MCLA_LOG_ERROR("ZPD-IBHIST total={}{}", t, r); } }
  }

  if ((header & 1u) != 0u) {
    g_predicateGated.fetch_add(1, std::memory_order_relaxed);
    const uint64_t mask = g_binMask.load(std::memory_order_relaxed);
    const uint64_t sel = g_binSelect.load(std::memory_order_relaxed);
    const bool anyPass = ((sel & mask) != 0u);
    if (!anyPass && opcode != kPm4XeSwap) {
      const uint32_t n =
          g_predicateSkips.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (n <= 8u || (n % 200u) == 0u) {
        MCLA_LOG_WARN(
            "CP-PREDICATE-SKIP #{} opcode={:02X} count={} hdr={:08X} "
            "binMask={:016X} binSelect={:016X} and={:016X} - (binSelect & "
            "binMask)==0, so command_processor.cc:710 skips this packet "
            "WITHOUT executing it. Packet consumed, rptr NOT advanced over "
            "any operand || gated={} skips={}",
            n, opcode, count, header, mask, sel, sel & mask,
            g_predicateGated.load(std::memory_order_relaxed), n);
      }
      outAdvanceDwords = count + 1u;
      return true;
    }
  }

  switch (opcode) {
  case kPm4IndirectBuffer: {
    if (depth >= 4) {
      MCLA_LOG_WARN("CP[IB]: nested INDIRECT_BUFFER beyond depth limit");
      return false;
    }
    uint32_t listPtr = 0, listLen = 0;
    if (!mem.ReadU32BE(byteAddr + 4, &listPtr) ||
        !mem.ReadU32BE(byteAddr + 8, &listLen)) {
      return false;
    }

    CpDrainIndirectBufferByPhys(listPtr, listLen, depth + 1);
    outAdvanceDwords = count + 1u;
    return true;
  }
  case kPm4MeInit: {
    static std::atomic<uint32_t> meInitSeen{0};
    if (meInitSeen.fetch_add(1) < 4) {
      MCLA_LOG_INFO("CP[IB]: ME_INIT count={}", count);
    }
    outAdvanceDwords = count + 1u;
    return true;
  }
  case kPm4MemWrite: {
    uint32_t wordAddr = 0;
    if (!mem.ReadU32BE(byteAddr + 4, &wordAddr)) {
      return false;
    }

    uint32_t p = byteAddr + 8u;
    ExecuteMemWrite("IB", wordAddr, count, [&](uint32_t *out) {
      if (!mem.ReadU32BE(p, out)) {
        return false;
      }
      p += 4u;
      return true;
    });
    outAdvanceDwords = count + 1u;
    return true;
  }
  case kPm4DrawIndx:
  case kPm4DrawIndx2: {

    const uint32_t initOff = (opcode == kPm4DrawIndx) ? 8u : 4u;
    uint32_t di = 0;
    if (!mem.ReadU32BE(byteAddr + initOff, &di)) {
      return false;
    }
    const uint32_t prim = DrawInitiatorField(di, 0, 6);
    const uint32_t src = DrawInitiatorField(di, 6, 2);
    const uint32_t idxSize = DrawInitiatorField(di, 11, 1);
    const uint32_t numIdx = DrawInitiatorField(di, 16, 16);
    uint32_t dmaBase = 0, dmaSize = 0;

    const uint32_t kdmaWords = (opcode == kPm4DrawIndx) ? 4u : 3u;
    if (src == 0 && count >= kdmaWords) {
      (void)mem.ReadU32BE(byteAddr + initOff + 4u, &dmaBase);
      (void)mem.ReadU32BE(byteAddr + initOff + 8u, &dmaSize);
    }

    {
      static std::atomic<uint32_t> s_dcTotal{0};
      static std::atomic<uint32_t> s_dcTri{0};
      static std::atomic<uint32_t> s_dcPrim0{0};
      static std::atomic<uint32_t> s_dcEmpty{0};
      static std::atomic<uint32_t> s_dcDma{0};
      const uint32_t dn =
          s_dcTotal.fetch_add(1, std::memory_order_relaxed) + 1u;
      const bool isTri = (prim >= 4u && prim <= 8u);
      if (isTri) s_dcTri.fetch_add(1, std::memory_order_relaxed);
      if (prim == 0u) s_dcPrim0.fetch_add(1, std::memory_order_relaxed);
      if (numIdx == 0u) s_dcEmpty.fetch_add(1, std::memory_order_relaxed);
      if (src == 0u) s_dcDma.fetch_add(1, std::memory_order_relaxed);
      if ((dn % 4096u) == 0u) {
        MCLA_LOG_WARN(
            "CP-DRAWCLASS #{} total={} tri(prim4..8)={} prim0={} emptyIdx={} "
            "srcDma={} lastPrim={} lastNumIdx={} lastSrc={} fetchVbWrites={}",
            dn, dn, s_dcTri.load(std::memory_order_relaxed),
            s_dcPrim0.load(std::memory_order_relaxed),
            s_dcEmpty.load(std::memory_order_relaxed),
            s_dcDma.load(std::memory_order_relaxed), prim, numIdx, src,
            g_fetchVbWrites.load(std::memory_order_relaxed));
      }
    }

    CpRegPoke(0x21FAu, dmaBase);
    CpRegPoke(0x21FBu, dmaSize);
    CpRegPoke(0x21FCu, di);
    static std::atomic<uint32_t> s_drawSeen{0};
    const uint32_t n = s_drawSeen.fetch_add(1) + 1;

    if (kCpDrawMarkerPipe && src == 2u && mcla::gnh::Pm4SubmitsDraws() &&
        (opcode == kPm4DrawIndx || opcode == kPm4DrawIndx2)) {
      mcla::native::RenderCommand cmd;
      cmd.type = mcla::native::RenderCommand::DRAW_MARKER;
      auto &mk = cmd.data.emplace<mcla::native::DrawMarkerCommand>();
      mk.seq = n;
      mk.prim = prim;
      mk.numIdx = numIdx;
      mcla::native::g_commandQueue.push(std::move(cmd));
    }

    {
      LARGE_INTEGER tp0, tp1; const bool tp = mcla::gnh::TempProducerOn(); if (tp) QueryPerformanceCounter(&tp0);
      CpBridgeDraw(n, opcode, di, prim, src, idxSize, numIdx, dmaBase, dmaSize);
      if (tp) { QueryPerformanceCounter(&tp1); mcla::gnh::ProdTime(1, tp1.QuadPart - tp0.QuadPart); }
    }
    if (n <= 24 || (n % 64) == 0) {
      uint32_t hdr = 0;
      (void)mem.ReadU32BE(byteAddr, &hdr);
      MCLA_LOG_WARN("CP-DRAW #{} op=0x{:02X} src={} prim={} numIdx={} "
                    "idxSize={} dmaBase={:08X} dmaSize={:08X} initiator={:08X} "
                    "hdr={:08X} at {:08X}",
                    n, opcode, src, prim, numIdx, idxSize, dmaBase, dmaSize, di,
                    hdr, byteAddr);
    }

    if (n <= 8 || (n % 200) == 0) {
      MCLA_LOG_WARN("CP-DRAW-STATE #{} initiator={:08X} writes={} r08B={:08X} "
                    "r08C={:08X} r0DD={:08X} r0D2={:08X} r0A2={:08X} "
                    "r1DC={:08X} r1DD={:08X} fetchVbWrites={}",
                    n, di, g_xenosRegWrites.load(std::memory_order_relaxed),
                    CpRegPeek(0x08Bu), CpRegPeek(0x08Cu), CpRegPeek(0x0DDu),
                    CpRegPeek(0x0D2u), CpRegPeek(0x0A2u), CpRegPeek(0x1DCu),
                    CpRegPeek(0x1DDu),
                    g_fetchVbWrites.load(std::memory_order_relaxed));
      const uint32_t vpXs = CpRegPeek(0x210Fu);
      const uint32_t vpXo = CpRegPeek(0x2110u);
      const uint32_t vpYs = CpRegPeek(0x2111u);
      const uint32_t vpYo = CpRegPeek(0x2112u);
      const uint32_t vpZs = CpRegPeek(0x2113u);
      const uint32_t vpZo = CpRegPeek(0x2114u);
      const uint32_t vpPresent =
          (CpRegPresent(0x210Fu) ? 1u : 0u) |
          (CpRegPresent(0x2110u) ? 2u : 0u) |
          (CpRegPresent(0x2111u) ? 4u : 0u) |
          (CpRegPresent(0x2112u) ? 8u : 0u) |
          (CpRegPresent(0x2113u) ? 16u : 0u) |
          (CpRegPresent(0x2114u) ? 32u : 0u);
      MCLA_LOG_WARN(
          "CP-DRAW-VPORT #{} clip={:08X}/{} vte={:08X}/{} vpPresent={:02X} "
          "xs={:08X} xo={:08X} ys={:08X} yo={:08X} zs={:08X} zo={:08X} "
          "screenScissorTL={:08X}/{} screenScissorBR={:08X}/{} "
          "surfaceInfo={:08X}/{} -- raw guest registers at draw submission; "
          "vpPresent bits 0..5 are X/Y/Z scale/offset presence",
          n, CpRegPeek(0x2204u), CpRegPresent(0x2204u) ? 1u : 0u,
          CpRegPeek(0x2206u), CpRegPresent(0x2206u) ? 1u : 0u, vpPresent,
          vpXs, vpXo, vpYs, vpYo, vpZs, vpZo, CpRegPeek(0x200Eu),
          CpRegPresent(0x200Eu) ? 1u : 0u, CpRegPeek(0x200Fu),
          CpRegPresent(0x200Fu) ? 1u : 0u, CpRegPeek(0x2000u),
          CpRegPresent(0x2000u) ? 1u : 0u);
    }

    if (n <= 3) {
      const uint32_t total = g_cpTracePos.load(std::memory_order_relaxed);
      const uint32_t first =
          total > kCpTraceSize ? total - kCpTraceSize : 0u;
      for (uint32_t i = first; i < total; ++i) {
        const CpRegTraceEntry &e = g_cpTrace[i % kCpTraceSize];
        if (e.value == 0u)
          continue;
        MCLA_LOG_WARN("CP-DRAW-REGS #{} [{:02}/{:02}] r{:04X}={:08X} {}", n,
                      i - first, total - first, e.index, e.value,
                      (e.value >= 0x40000000u) ? "PTR?" : "");
      }
    }
    outAdvanceDwords = count + 1u;
    return true;
  }
  case 0x21:
    return CpExecRegRmw(byteAddr, outAdvanceDwords);

  case kPm4RegToMem:
    return CpExecRegToMem(byteAddr, count, outAdvanceDwords);
  case kPm4WaitRegMem:
    return CpExecWaitRegMemAt(byteAddr, count, outAdvanceDwords);
  case kPm4EventWriteShd:
    return CpExecEventWriteShd(byteAddr, count, outAdvanceDwords);

  case 0x5B:
    return CpExecEventWriteZpd(byteAddr, count, outAdvanceDwords);
  case kPm4EventWrite:
    return CpExecEventWrite(byteAddr, count, outAdvanceDwords);
  case kPm4ImLoad:
    return CpExecImLoad(byteAddr, count, outAdvanceDwords, false);
  case kPm4ImLoadImmediate:
    return CpExecImLoad(byteAddr, count, outAdvanceDwords, true);
  case kPm4SetConstant:
    return CpExecSetConstant(byteAddr, count, false, outAdvanceDwords);
  case kPm4SetConstant2:
    return CpExecSetConstant(byteAddr, count, true, outAdvanceDwords);

  case kPm4InvalidateState:
    return CpExecInvalidateState(byteAddr, count, outAdvanceDwords);
  case kPm4SetBinMaskLo:
  case kPm4SetBinMaskHi:
  case kPm4SetBinSelectLo:
  case kPm4SetBinSelectHi:
    return CpExecSetBinReg(opcode, byteAddr, count, outAdvanceDwords);

  case kPm4Interrupt:
    return CpExecInterrupt(byteAddr, count, header, outAdvanceDwords);

  case kPm4CondWrite:
    return CpExecCondWrite(byteAddr, count, outAdvanceDwords);

  case kPm4XeSwap: {
    uint32_t magic = 0, fb = 0, w = 0, h = 0;
    if (!mem.ReadU32BE(byteAddr + 4, &magic) ||
        !mem.ReadU32BE(byteAddr + 8, &fb) ||
        !mem.ReadU32BE(byteAddr + 12, &w) ||
        !mem.ReadU32BE(byteAddr + 16, &h)) {
      return false;
    }
    LogXeSwap(magic, fb, w, h);
    outAdvanceDwords = count + 1u;
    return true;
  }
  default:
    LogType3Unhandled(opcode, count, byteAddr, depth);
    outAdvanceDwords = count + 1u;
    return true;
  }
}

static const bool s_emuCostProbe = [] {
  const char *e = std::getenv("MCLA_EMU_COST_PROBE");
  return e && e[0] == '1';
}();

static std::atomic<uint64_t> g_pm4WalkUs{0};
static std::atomic<uint64_t> g_pm4WalkCalls{0};
static std::atomic<uint64_t> g_mmioHandlerUs{0};
static std::atomic<uint64_t> g_mmioWriteCalls{0};
static std::atomic<uint64_t> g_mmioReadCalls{0};
static std::atomic<int64_t> g_pm4LastLogTimeQpc{0};

thread_local int t_pm4Depth = 0;
thread_local int t_mmioDepth = 0;
thread_local uint64_t t_nestedPm4UsInMmio = 0;

static int64_t GetQpcFrequency() {
  static const int64_t s_freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  return s_freq;
}

static void CheckEmuCostLog(int64_t nowQpc) {
  int64_t lastLog = g_pm4LastLogTimeQpc.load(std::memory_order_relaxed);
  if (lastLog == 0) {
    g_pm4LastLogTimeQpc.store(nowQpc, std::memory_order_relaxed);
    return;
  }
  const int64_t freq = GetQpcFrequency();
  if (nowQpc - lastLog >= freq * 2) {
    if (g_pm4LastLogTimeQpc.compare_exchange_strong(lastLog, nowQpc, std::memory_order_relaxed)) {
      const uint64_t pm4Us = g_pm4WalkUs.exchange(0, std::memory_order_relaxed);
      const uint64_t pm4Calls = g_pm4WalkCalls.exchange(0, std::memory_order_relaxed);
      const uint64_t mmioUs = g_mmioHandlerUs.exchange(0, std::memory_order_relaxed);
      const uint64_t mmioW = g_mmioWriteCalls.exchange(0, std::memory_order_relaxed);
      const uint64_t mmioR = g_mmioReadCalls.exchange(0, std::memory_order_relaxed);
      const double winMs = (static_cast<double>(nowQpc - lastLog) * 1000.0) / static_cast<double>(freq);
      MCLA_LOG_INFO("[EMU-COST-PM4-MMIO] winMs={:.1f} pm4WalkUs={} pm4Calls={} mmioUs={} mmioW={} mmioR={}",
                    winMs, pm4Us, pm4Calls, mmioUs, mmioW, mmioR);
    }
  }
}

static void EmuCostEnd(LARGE_INTEGER qpc0) {
  LARGE_INTEGER qpc1;
  QueryPerformanceCounter(&qpc1);
  t_pm4Depth = 0;
  const int64_t freq = GetQpcFrequency();
  const uint64_t elapsedUs = static_cast<uint64_t>(
      ((qpc1.QuadPart - qpc0.QuadPart) * 1000000LL) / freq);
  g_pm4WalkUs.fetch_add(elapsedUs, std::memory_order_relaxed);
  g_pm4WalkCalls.fetch_add(1, std::memory_order_relaxed);
  if (t_mmioDepth > 0) {
    t_nestedPm4UsInMmio += elapsedUs;
  }
  CheckEmuCostLog(qpc1.QuadPart);
}

void CpLutScanRing(RingState &ring, uint32_t wptr) {
  static const bool s_off = [] {
    const char *e = std::getenv("MCLA_NO_CP_LUT_SCAN");
    return e && e[0] == '1';
  }();
  const uint32_t cap = ring.capDwords;
  if (s_off || cap == 0u || g_gammaLutGen.load(std::memory_order_relaxed) != 0u) return;
  uint32_t p = ring.rptrIndex.load(std::memory_order_relaxed);
  uint32_t guard = cap;
  while (p != wptr && guard--) {
    const uint32_t h = ReadRingU32(ring, p);
    const uint32_t t = h >> 30;
    if (t == 2u) { p = (p + 1u) % cap; continue; }
    const uint32_t n = ((h >> 16) & 0x3FFFu) + 1u;
    if (t == 0u) {
      const uint32_t base = h & kType0BaseMask;
      const bool one = ((h >> 15) & 0x1u) != 0u;
      if (CpLutRegRange(base) || CpLutRegRange(base + n - 1u)) {
        for (uint32_t i = 0; i < n; ++i) {
          const uint32_t reg = one ? base : (base + i);
          if (CpLutRegRange(reg))
            CpRegPoke(reg, ReadRingU32(ring, (p + 1u + i) % cap));
        }
      }
      p = (p + 1u + n) % cap;
      continue;
    }
    if (t == 3u) {
      const uint32_t op = (h >> 8) & 0x7Fu;
      if (op == kPm4IndirectBuffer && n >= 2u) {
        const uint32_t ptr = ReadRingU32(ring, (p + 1u) % cap);
        const uint32_t ln = ReadRingU32(ring, (p + 2u) % cap);
        CpDrainIndirectBufferByPhys(ptr, ln, 1);
      }
      p = (p + 1u + n) % cap;
      continue;
    }
    break;
  }
}

void DrainRingInternal(RingState &ring, uint32_t wptr, const char *source) {
  const uint32_t cap = ring.capDwords;
  if (cap == 0 || wptr >= cap) {

    static std::atomic<bool> warnedBadWptr{false};
    if (!warnedBadWptr.exchange(true)) {
      MCLA_LOG_WARN("CP: RING {} doorbell wptr={:08X} rejected (cap={})",
                    ring.id, wptr, cap);
    }
    return;
  }

  uint32_t rptr = ring.rptrIndex.load(std::memory_order_relaxed);
  const uint32_t startRptr = rptr;
  uint32_t guard = cap * 2u + 16u;

  if (rptr != wptr) {
    static std::atomic<uint32_t> ringSpanSeen{0};
    const uint32_t rn = ringSpanSeen.fetch_add(1) + 1u;
    if (rn <= 32u) {
      std::string raw;
      raw.reserve(160);
      const uint32_t span = (wptr + cap - rptr) % cap;
      const uint32_t shown = (span < 8u) ? span : 8u;
      for (uint32_t i = 0; i < shown; ++i) {
        if (i)
          raw += ' ';
        raw += fmt::format("{:08X}", ReadRingU32(ring, (rptr + i) % cap));
      }
      MCLA_LOG_INFO("CP: RING {} SPAN #{} rptr={:04X} wptr={:04X} span={} "
                    "raw[0..{}]={}",
                    ring.id, rn, rptr, wptr, span, shown, raw);
    }
  }

  while (rptr != wptr && guard--) {
    const uint32_t header = ReadRingU32(ring, rptr);
    const uint32_t type = header >> 30;

    if (type == 2) {

      rptr = (rptr + 1u) % cap;
      continue;
    }

    if (type == 3) {
      const uint32_t count = ((header >> 16) & 0x3FFFu) + 1u;
      const uint32_t opcode = (header >> 8) & 0x7Fu;
      if (opcode < 128u) {
        g_ringOpCount[opcode].fetch_add(1, std::memory_order_relaxed);
        g_ringT3Total.fetch_add(1, std::memory_order_relaxed);
      }

      if (rptr + count + 1u <= cap) {
        g_waitRegMemParkPending.store(0u, std::memory_order_relaxed);
        uint32_t advance = 0;
        g_ringT3Delegated.fetch_add(1, std::memory_order_relaxed);
        if (DrainPacketAt(ring.baseGuestVA + rptr * 4u, -1, advance) &&
            advance != 0u &&
            g_waitRegMemParkPending.load(std::memory_order_relaxed) == 0u) {
          rptr = (rptr + advance) % cap;
          continue;
        }
        if (g_waitRegMemParkPending.load(std::memory_order_relaxed) != 0u) {

          const uint32_t p = g_waitRegMemParked.fetch_add(1,
                                                         std::memory_order_relaxed) +
                              1u;
          MCLA_LOG_ERROR("CP: RING {} PARKED at rptr={:04X} header={:08X} on an "
                         "unsatisfied PM4_WAIT_REG_MEM (op=0x3C) - rptr NOT "
                         "advanced, NOT published; see CP-WAITREG-TIMEOUT / "
                         "CP-WAITREG-NEVERWRITTEN. parkEvents={}",
                         ring.id, rptr, header, p);
          return;
        }

      } else {
        const uint64_t wr =
            g_ringT3WrapRefused.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (wr <= 8u || (wr % 200u) == 0u) {
          MCLA_LOG_WARN("CP: RING {} type3 op=0x{:02X} count={} at rptr={:04X} "
                        "WOULD WRAP the ring end (cap={} dwords) - NOT decoded: "
                        "a linear read would return bytes that are not this "
                        "packet. Falls through to the legacy ladder. "
                        "wrapRefused={}",
                        ring.id, opcode, count, rptr, cap, wr);
        }
      }

      if (opcode == kPm4XeSwap && count >= 4) {

        const uint32_t magic = ReadRingU32(ring, (rptr + 1u) % cap);
        const uint32_t fb = ReadRingU32(ring, (rptr + 2u) % cap);
        const uint32_t width = ReadRingU32(ring, (rptr + 3u) % cap);
        const uint32_t height = ReadRingU32(ring, (rptr + 4u) % cap);
        LogXeSwap(magic, fb, width, height);
      } else if (opcode == kPm4IndirectBuffer && count >= 2) {

        uint32_t listPtr = ReadRingU32(ring, (rptr + 1u) % cap);
        uint32_t listLen = ReadRingU32(ring, (rptr + 2u) % cap);

        CpDrainIndirectBufferByPhys(listPtr, listLen, 0);
      } else if (opcode == kPm4MeInit) {

        static std::atomic<uint32_t> meInitSeen{0};
        if (meInitSeen.fetch_add(1) < 4) {
          MCLA_LOG_INFO("CP: ME_INIT count={}", count);
        }
      } else if (opcode == kPm4MemWrite && count >= 2) {

        const uint32_t wordAddr = ReadRingU32(ring, (rptr + 1u) % cap);
        uint32_t k = rptr + 2u;
        ExecuteMemWrite("RING", wordAddr, count, [&](uint32_t *out) {
          *out = ReadRingU32(ring, k % cap);
          ++k;
          return true;
        });
      } else {
        LogType3Unhandled(opcode, count, ring.baseGuestVA + rptr * 4u, -1);
      }

      rptr = (rptr + count + 1u) % cap;
      continue;
    }

    if (type == 0) {

      const uint32_t count = ((header >> 16) & 0x3FFFu) + 1u;
      static std::atomic<uint32_t> type0Seen{0};
      if (type0Seen.fetch_add(1) < 8) {
        MCLA_LOG_INFO("CP: TYPE0 base={:04X} count={} writeOne={}",
                      header & kType0BaseMask, count,
                      ((header >> 15) & 0x1u) ? 1 : 0);
      }
      uint32_t k = rptr + 1u;
      CpType0Apply("RING", header, count, [&](uint32_t *out) {
        *out = ReadRingU32(ring, k % cap);
        ++k;
        return true;
      });
      rptr = (rptr + count + 1u) % cap;
      continue;
    }

    static std::atomic<bool> warnedDesync{false};
    if (!warnedDesync.exchange(true)) {
      MCLA_LOG_ERROR("CP: RING {} desync at rptr={} header={:08X} - dropping "
                     "to wptr {:04X}",
                     ring.id, rptr, header, wptr);
    }
    rptr = wptr;
    break;
  }

  ring.rptrIndex.store(rptr, std::memory_order_relaxed);
  ring.lastDoorbellWptr.store(wptr, std::memory_order_relaxed);
  PublishRptr(ring);
  g_drainCount.fetch_add(1);

  {
    const uint64_t w = g_ringDrainWalks.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (w <= 32u || (w % 100u) == 0u) {
      std::string ops;
      ops.reserve(512);
      uint64_t t3 = 0;
      for (uint32_t i = 0; i < 128u; ++i) {
        const uint32_t c =
            g_ringOpCount[i].load(std::memory_order_relaxed);
        if (c == 0)
          continue;
        ops += fmt::format(" op=0x{:02X} count={}", i, c);
        t3 += c;
      }
      MCLA_LOG_INFO("CP: RING-OPC-CENSUS #{} walks={} t3={} delegated={} "
                    "wrapRefused={} ||{}",
                    w, g_ringDrainWalks.load(std::memory_order_relaxed), t3,
                    g_ringT3Delegated.load(std::memory_order_relaxed),
                    g_ringT3WrapRefused.load(std::memory_order_relaxed), ops);
    }
  }

  if (const uint32_t advanced = (rptr - startRptr + cap) % cap; advanced != 0) {
    if (DeferredConsumeEnabled()) {

      AccumProgress(advanced);
      if (PPCContext *ctx0 = GetPPCContext()) {
        const uint32_t tls0 = ctx0->r13.u32;
        uint32_t blk0 = 0;
        auto &mem0 = mcla::kernel::GuestMemoryHeap::Instance();
        if (tls0 != 0 && mem0.ReadU32BE(tls0 + 256, &blk0) && blk0 != 0) {
          g_progressBlk.store(blk0, std::memory_order_relaxed);
        }
      }
    } else if (PPCContext *ctx = GetPPCContext()) {
      auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
      const uint32_t tls = ctx->r13.u32;
      uint32_t blk = 0;
      if (tls != 0 && mem.ReadU32BE(tls + 256, &blk) && blk != 0) {
        g_progressBlk.store(blk, std::memory_order_relaxed);
        uint32_t cur = 0;
        if (mem.ReadU32BE(blk + 88, &cur)) {
          (void)mem.WriteU32BE(blk + 88, cur + advanced);
        }
      }
    }
  }
}

void DrainRing(RingState &ring, uint32_t wptr, const char *source) {
  if (!s_emuCostProbe) {
    DrainRingInternal(ring, wptr, source);
    return;
  }
  if (t_pm4Depth > 0) {
    DrainRingInternal(ring, wptr, source);
    return;
  }
  t_pm4Depth = 1;
  LARGE_INTEGER qpc0;
  QueryPerformanceCounter(&qpc0);

  DrainRingInternal(ring, wptr, source);

  EmuCostEnd(qpc0);
}

}
void ZpdWatch(uint32_t va, uint32_t cur) {
  const uint32_t i = g_zpdWatchN.fetch_add(1) % 8u;
  g_zpdWatchLo[i].store(va & 0x1FFFFFFFu); g_zpdWatchHi[i].store(cur & 0x1FFFFFFFu);
}
uint32_t ZpdLastHdr(uint32_t *addr) { *addr = g_zpdLastAddr.load(); return g_zpdLastHdr.load(); }

bool CpReadGuestRegisters(const uint32_t *indices, uint32_t count,
                          uint32_t *values, uint32_t *present) {
  static std::atomic<uint64_t> s_regExportCalls{0};
  static std::atomic<uint64_t> s_regExportRegs{0};
  static std::atomic<uint64_t> s_regExportPresent{0};
  static std::atomic<uint64_t> s_regExportOob{0};

  uint32_t hits = 0;
  uint32_t oob = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t idx = indices[i];
    if (idx >= kXenosRegCount) {

      if (values) values[i] = 0u;
      if (present) present[i] = 0u;
      ++oob;
      continue;
    }
    const uint32_t word =
        g_xenosRegPresent[idx >> 5].load(std::memory_order_acquire);
    const bool isPresent = (word & (1u << (idx & 31u))) != 0u;
    if (values) values[i] = g_xenosReg[idx].load(std::memory_order_relaxed);
    if (present) present[i] = isPresent ? 1u : 0u;
    if (isPresent) ++hits;
  }

  const uint64_t calls =
      s_regExportCalls.fetch_add(1, std::memory_order_relaxed) + 1u;
  s_regExportRegs.fetch_add(count, std::memory_order_relaxed);
  s_regExportPresent.fetch_add(hits, std::memory_order_relaxed);
  s_regExportOob.fetch_add(oob, std::memory_order_relaxed);

  if (calls <= 8u || (calls % 5000u) == 0u) {
    char regs[192] = {};
    size_t at = 0;
    for (uint32_t i = 0; i < count && at + 24 < sizeof(regs); ++i) {
      const int w = std::snprintf(
          regs + at, sizeof(regs) - at, "%s%04X=%08X%s", i ? " " : "", indices[i],
          values ? values[i] : 0u, (present && present[i]) ? "*" : "!");
      if (w < 0) break;
      at += static_cast<size_t>(w);
    }
    MCLA_LOG_WARN(
        "CP-REGS-EXPORT #{} regs={} present={}/{} oob={} | {} "
        "| totals calls={} regs={} present={}",
        static_cast<uint32_t>(calls), count, hits, count,
        static_cast<uint32_t>(oob), regs,
        s_regExportCalls.load(std::memory_order_relaxed),
        s_regExportRegs.load(std::memory_order_relaxed),
        s_regExportPresent.load(std::memory_order_relaxed));
  }
  return oob == 0u;
}

CpGuestRenderTarget CpGuestRenderTargetInfo() {

  static constexpr uint32_t kIdx[8] = {
      kCpRegRbSurfaceInfo,   kCpRegRbColorInfo,     kCpRegPaScScreenScissorBr,
      kCpRegRbModeControl,   kCpRegRbCopyControl,   kCpRegRbCopyDestBase,
      kCpRegRbCopyDestPitch, kCpRegRbCopyDestInfo};
  uint32_t val[8] = {0};
  uint32_t pres[8] = {0};
  (void)CpReadGuestRegisters(kIdx, 8u, val, pres);

  const uint32_t surface = val[0];
  const uint32_t color = val[1];
  const uint32_t scissor = val[2];
  const uint32_t mode = val[3];
  const uint32_t copyControl = val[4];
  const uint32_t copyDestBase = val[5];
  const uint32_t copyDestPitch = val[6];
  const uint32_t copyDestInfo = val[7];

  CpGuestRenderTarget out;
  out.surfacePitch = surface & 0x3FFFu;
  out.msaaSamples = (surface >> 16) & 0x3u;
  out.hizPitch = (surface >> 18) & 0x3FFFu;
  out.colorBase = color & 0x7FFu;
  out.colorFormat = (color >> 16) & 0xFu;
  out.scissorBrX = scissor & 0x7FFFu;
  out.scissorBrY = (scissor >> 16) & 0x7FFFu;
  out.edramMode = mode & 0x7u;
  out.copyControl = copyControl;
  out.copyDestBase = copyDestBase;
  out.copyDestPitch = copyDestPitch;
  out.copyDestInfo = copyDestInfo;
  return out;
}

bool CpEmitXeSwap(uint32_t ringVa, const uint32_t fetch[6], uint32_t physAddr,
                  uint32_t width, uint32_t height) {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  if (ringVa == 0u || fetch == nullptr) {
    return false;
  }

  constexpr uint32_t kFetchReg = 0x4800u;
  constexpr uint32_t kSwapOpcode = 0x64u;
  constexpr uint32_t kSwapMagic = 0x53574150u;
  constexpr uint32_t kNop2 = 0x80000000u;
  constexpr uint32_t kPacketDwords = 12u;

  uint32_t pkt[kPacketDwords];
  pkt[0] = ((6u - 1u) << 16) | kFetchReg;

  pkt[1] = fetch[0];
  pkt[2] = (fetch[1] & 0x00000FFFu) | (physAddr & 0xFFFFF000u);
  pkt[3] = fetch[2];
  pkt[4] = fetch[3];
  pkt[5] = fetch[4];
  pkt[6] = fetch[5];
  pkt[7] = (3u << 30) | ((4u - 1u) << 16) | (kSwapOpcode << 8);
  pkt[8] = kSwapMagic;
  pkt[9] = physAddr;
  pkt[10] = width;
  pkt[11] = height;

  constexpr uint32_t kBlockDwords = 64u;

  uint32_t written = 0;
  for (uint32_t i = 0; i < kBlockDwords; ++i) {
    uint32_t v = kNop2;
    if (i < kPacketDwords) {
      v = pkt[i];
    }

    if (!mem.WriteU32BE(ringVa + i * 4u, v)) {
      break;
    }
    ++written;
  }
  const bool ok = (written == kBlockDwords);

  static std::atomic<uint64_t> g_xeSwapEmitCalls{0};
  static std::atomic<uint64_t> g_xeSwapEmitOk{0};
  const uint64_t n = g_xeSwapEmitCalls.fetch_add(1, std::memory_order_relaxed) + 1u;
  if (ok) {
    g_xeSwapEmitOk.fetch_add(1, std::memory_order_relaxed);
  }
  if (n <= 8u || (n % 200u) == 0u) {
    MCLA_LOG_WARN(
        "CP: XE_SWAP-EMIT #{} ring={:08X} dwords={}/{} ok={} magic={:08X} "
        "fb={:08X} wh={}x{} fetchD1={:08X} emitOk={}/{}",
        n, ringVa, written, kBlockDwords, ok ? 1 : 0, kSwapMagic, physAddr, width,
        height, fetch[1], g_xeSwapEmitOk.load(std::memory_order_relaxed),
        g_xeSwapEmitCalls.load(std::memory_order_relaxed));
  }
  return ok;
}

bool CpBuildShaderConstantBank(CpShaderStage stage, uint8_t *out,
                                uint32_t outBytes, CpShaderConstantInfo *info) {
  if (out == nullptr || outBytes < 16u) {
    return false;
  }
  CpShaderConstantInfo local{};
  CpShaderConstantInfo &inf = (info != nullptr) ? *info : local;
  CpShaderConstantState(inf);
  const bool pixel = (stage == CpShaderStage::kPixel);
  const uint32_t base = pixel ? inf.psBase : inf.vsBase;
  const uint32_t size = pixel ? inf.psSize : inf.vsSize;
  const uint32_t entries = outBytes / 16u;

  std::memset(out, 0, entries * 16u);
  uint32_t filled = 0;
  for (uint32_t i = 0; i < entries; ++i) {
    if (i > size) {
      break;
    }
    const uint32_t idx = base + i;
    if (idx >= kCpShaderConstantCount) {
      break;
    }
    CpWriteShaderConstantFloat4(out + i * 16u, idx);
    ++filled;
  }
  inf.entriesFilled = filled;
  return true;
}

void CpAdvanceGuestPublication(uint32_t windowsCompleted) {
  if (windowsCompleted == 0) {
    return;
  }
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
  std::lock_guard<std::mutex> lock(g_pubMutex);
  ForEachDevice([&](uint32_t dev) {
    uint32_t subctx = 0;
    if (!mem.ReadU32BE(dev + 10896, &subctx) || subctx == 0) {
      return;
    }
    uint32_t put = 0;
    (void)mem.ReadU32BE(dev + 10908, &put);
    GuestPub *st = nullptr;
    for (auto &s : g_pubStates) {
      if (s.dev == dev) {
        st = &s;
        break;
      }
    }
    if (st == nullptr) {
      uint32_t seed = 0;
      (void)mem.ReadU32BE(subctx, &seed);
      g_pubStates.push_back({dev, seed});
      st = &g_pubStates.back();
    }
    uint32_t next = st->count + 2u * windowsCompleted;
    if (next < st->count || next > put) next = put;
    if (next != st->count) {
      const uint32_t prev = st->count;
      st->count = next;
      (void)mem.WriteU32BE(subctx + 0, next);
      static std::atomic<uint32_t> s_pubLog{0};
      const uint32_t n = s_pubLog.fetch_add(1) + 1;
      if (n <= 24 || (n % 500) == 0) {
        MCLA_LOG_INFO("CP: GUEST-PUB #{} dev={:08X} pub {}->{} put={}", n, dev,
                      prev, next, put);
      }
    }
  });
}

bool CpDeferredConsumeEnabled() { return DeferredConsumeEnabled(); }

void CpDeferredSnapshot(uint32_t *producedEnd, uint32_t *consumedEnd,
                        uint32_t *outstandingDwords, uint32_t *pendingWindows) {
  uint32_t outstanding = 0;
  {
    std::lock_guard<std::mutex> lock(g_pendingMutex);
    for (const auto &w : g_pendingWindows) {
      outstanding += w.dwords;
    }
    if (pendingWindows) {
      *pendingWindows = static_cast<uint32_t>(g_pendingWindows.size());
    }
  }
  if (producedEnd)
    *producedEnd = g_producedEnd.load(std::memory_order_relaxed);
  if (consumedEnd)
    *consumedEnd = g_consumedEnd.load(std::memory_order_relaxed);
  if (outstandingDwords)
    *outstandingDwords = outstanding;
}

uint32_t CpScbToken() { return g_scbToken.load(std::memory_order_relaxed); }

uint32_t CpGpuIdentifierAddress() {
  return g_gpuIdAddr.load(std::memory_order_relaxed);
}

void CpRegisterGpuIdentifierAddress(uint32_t addr) {
  g_gpuIdAddr.store(addr, std::memory_order_relaxed);
}

void CpInitializeRingBuffer(uint32_t physAddr, uint32_t sizeLog2) {

  if (sizeLog2 > 28) {
    MCLA_LOG_ERROR("CP: VdInitializeRingBuffer base={:08X} sizeLog2={} "
                   "out of range (>28) - REJECTED",
                   physAddr, sizeLog2);
    return;
  }

  const uint32_t sizeBytes = 1u << (sizeLog2 + 3);
  const uint32_t capDwords = sizeBytes >> 2;

  std::lock_guard<std::mutex> lock(g_ringMutex);

  RingState *ring = nullptr;
  int slot = FindRingSlotLocked(physAddr, capDwords);
  if (slot < 0) {

    for (size_t i = 0; i < kMaxRings; ++i) {
      if (!g_rings[i].initialized.load(std::memory_order_acquire)) {
        slot = static_cast<int>(i);
        break;
      }
    }
    if (slot < 0) {
      MCLA_LOG_ERROR("CP: ring registry full - VdInitializeRingBuffer "
                     "base={:08X} cap={} REJECTED",
                     physAddr, capDwords);
      return;
    }
    ring = &g_rings[slot];
    ring->baseGuestVA = physAddr;
    ring->capDwords = capDwords;
    ring->id = static_cast<char>('A' + g_nextRingId.fetch_add(1) % 26);
    ring->rptrIndex.store(0, std::memory_order_relaxed);
    ring->lastDoorbellWptr.store(0xFFFFFFFFu, std::memory_order_relaxed);
    ring->writebackVA.store(0, std::memory_order_relaxed);
    ring->writebackNativeVA.store(0, std::memory_order_relaxed);
    ring->writebackRaw.store(0, std::memory_order_relaxed);
    ring->writebackEnabled.store(false, std::memory_order_relaxed);
    ring->initialized.store(true, std::memory_order_release);

    for (auto &other : g_rings) {
      if (&other == ring || !other.initialized.load(std::memory_order_acquire))
        continue;
      const bool overlap =
          physAddr < other.EndByte() && other.baseGuestVA < ring->EndByte();
      if (overlap) {
        MCLA_LOG_WARN("CP: RING {} [{:08X},{:08X}) overlaps RING {} "
                      "[{:08X},{:08X}) - guest re-used ring memory with "
                      "a different identity",
                      ring->id, ring->baseGuestVA, ring->EndByte(), other.id,
                      other.baseGuestVA, other.EndByte());
      }
    }

    g_primarySlot.store(static_cast<uint32_t>(slot), std::memory_order_release);
    MCLA_LOG_INFO("CP: RING {} NEW base={:08X} cap={} dwords", ring->id,
                  physAddr, capDwords);
  } else {

    ring = &g_rings[slot];
    const uint32_t rptr = ring->rptrIndex.load(std::memory_order_acquire);
    const uint32_t lastWptr =
        ring->lastDoorbellWptr.load(std::memory_order_acquire);
    const bool quiescent = lastWptr == 0xFFFFFFFFu || rptr == lastWptr;
    g_primarySlot.store(static_cast<uint32_t>(slot), std::memory_order_release);
    if (quiescent) {
      ring->rptrIndex.store(0, std::memory_order_relaxed);
      ring->lastDoorbellWptr.store(0xFFFFFFFFu, std::memory_order_relaxed);

      uint32_t gpuCtx = 0, guestPut = 0, wbVa = ring->writebackVA.load();
      auto &memR = mcla::kernel::GuestMemoryHeap::Instance();
      (void)memR.ReadU32BE(0x82839254u, &gpuCtx);
      if (gpuCtx != 0)
        (void)memR.ReadU32BE(gpuCtx + 10908u, &guestPut);
      MCLA_LOG_INFO("CP: RING {} REINIT (idle) base={:08X} cap={} - rptr "
                    "reset lastRptr={:04X} lastWptr={:08X} guestPut={} "
                    "wb={:08X}",
                    ring->id, physAddr, capDwords, rptr, lastWptr, guestPut,
                    wbVa);

      bool legacyWriteOk = true;
      if (guestPut != 0 && wbVa != 0) {
        legacyWriteOk = memR.WriteU32BE(wbVa, guestPut);
        MCLA_LOG_WARN("CP: RING {} REINIT writeback {:08X} 0 -> guestPut "
                      "{} (unpark KWFSO rptrWB poll)",
                      ring->id, wbVa, guestPut);
      }

      if (NativeRptrViewEnabled()) {
        const uint32_t nativeWb =
            ring->writebackNativeVA.load(std::memory_order_relaxed);
        if (nativeWb != 0) {
          bool acquired = false;
          for (int spin = 0; spin < 64; ++spin) {
            if (!ring->draining.exchange(true, std::memory_order_acq_rel)) {
              acquired = true;
              break;
            }
            std::this_thread::yield();
          }
          uint32_t mirror = guestPut, before = 0, after = 0;
          bool legacyReadOk = false, nativeReadOk = false;
          bool writeOk = false, verified = false;
          if (acquired) {
            legacyReadOk = wbVa != 0 && memR.ReadU32BE(wbVa, &mirror);
            nativeReadOk = memR.ReadU32BE(nativeWb, &before);
            writeOk = legacyWriteOk;
            verified = nativeReadOk && before == mirror;
            if (nativeWb != wbVa && (!nativeReadOk || before != mirror)) {
              writeOk = memR.WriteU32BE(nativeWb, mirror);
              verified = writeOk && memR.ReadU32BE(nativeWb, &after) &&
                         after == mirror;
            } else if (nativeReadOk) {
              after = before;
            }
            ring->draining.store(false, std::memory_order_release);
          }
          MCLA_LOG_INFO("CP-NATIVE-RPTR-REINIT ring={} native={:08X} "
                        "guestPut={} mirror={:08X} legacyReadOk={} "
                        "before={:08X} after={:08X} writeOk={} verified={} "
                        "drainAcquired={}",
                        ring->id, nativeWb, guestPut, mirror,
                        legacyReadOk ? 1 : 0, before, after, writeOk ? 1 : 0,
                        verified ? 1 : 0, acquired ? 1 : 0);
        }
      }
    } else {

      MCLA_LOG_WARN("CP: RING {} REINIT while ACTIVE base={:08X} cap={} "
                    "rptr={} pendingWptr={} - state RETAINED",
                    ring->id, physAddr, capDwords, rptr, lastWptr);
    }
  }
}

void CpEnableRPtrWriteBack(uint32_t rptrWritebackAddr, uint32_t blockSizeLog2) {
  (void)
      blockSizeLog2;

  std::lock_guard<std::mutex> lock(g_ringMutex);
  RingState *ring = PrimaryRing();
  if (!ring) {

    MCLA_LOG_WARN("CP: rptr writeback {:08X} arrived before any ring init",
                  rptrWritebackAddr);
    return;
  }

  const uint32_t vaForm = PhysToKernelVA(rptrWritebackAddr);
  const uint32_t nativeVa = NativeRptrViewEnabled()
                                ? CpPhysToPoolVa(rptrWritebackAddr, "RPTR-WB")
                                : 0u;
  ring->writebackRaw.store(rptrWritebackAddr, std::memory_order_relaxed);
  ring->writebackVA.store(vaForm, std::memory_order_relaxed);
  ring->writebackNativeVA.store(nativeVa, std::memory_order_relaxed);
  ring->writebackEnabled.store(true, std::memory_order_release);
  g_primarySlot.store(FindRingSlotLocked(ring->baseGuestVA, ring->capDwords),
                      std::memory_order_release);

  WarnWritebackOverlap(*ring);

  uint32_t guestPut = 0, gpuCtx = 0;
  auto &memBind = mcla::kernel::GuestMemoryHeap::Instance();
  if (vaForm != 0) {
    (void)memBind.ReadU32BE(0x82839254u, &gpuCtx);
    if (gpuCtx != 0)
      (void)memBind.ReadU32BE(gpuCtx + 10908u, &guestPut);
  }

  if (nativeVa == 0) {

    if (vaForm != 0) {
      const uint32_t publish = guestPut ? guestPut : 0u;
      (void)memBind.WriteU32BE(vaForm, publish);
      if (publish != 0) {
        MCLA_LOG_WARN("CP: RING {} rptr writeback @ {:08X} publish={} "
                      "(guest put; unpark after reinit)",
                      ring->id, vaForm, publish);
      }
    }
  } else {

    uint32_t mirror = guestPut ? guestPut : 0u;
    bool legacyWriteOk = true;
    if (vaForm != 0) {
      legacyWriteOk = memBind.WriteU32BE(vaForm, mirror);
      if (mirror != 0) {
        MCLA_LOG_WARN("CP: RING {} rptr writeback @ {:08X} publish={} "
                      "(guest put; unpark after reinit)",
                      ring->id, vaForm, mirror);
      }
    }
    const bool legacyReadOk = vaForm != 0 && memBind.ReadU32BE(vaForm, &mirror);
    uint32_t nativeBefore = 0, nativeAfter = mirror;
    const bool nativeReadOk = memBind.ReadU32BE(nativeVa, &nativeBefore);
    bool nativeWriteOk = legacyWriteOk;
    bool nativeVerified = nativeReadOk && nativeBefore == mirror;
    if (nativeVa != vaForm && (!nativeReadOk || nativeBefore != mirror)) {
      nativeWriteOk = memBind.WriteU32BE(nativeVa, mirror);
      uint32_t readBack = 0;
      nativeVerified = nativeWriteOk && memBind.ReadU32BE(nativeVa, &readBack) &&
                       readBack == mirror;
      nativeAfter = mirror;
    } else if (nativeReadOk) {
      nativeAfter = nativeBefore;
    }
    MCLA_LOG_INFO("CP-NATIVE-RPTR-BIND ring={} raw={:08X} legacy={:08X} "
                  "native={:08X} guestPut={} mirror={:08X} legacyReadOk={} "
                  "before={:08X} after={:08X} writeOk={} verified={}",
                  ring->id, rptrWritebackAddr, vaForm, nativeVa, guestPut,
                  mirror, legacyReadOk ? 1 : 0, nativeBefore, nativeAfter,
                  nativeWriteOk ? 1 : 0, nativeVerified ? 1 : 0);
  }
  if (vaForm != rptrWritebackAddr) {
    MCLA_LOG_INFO("CP: RING {} rptr writeback raw={:08X} (phys) -> publish @ "
                  "{:08X} (kernel VA)",
                  ring->id, rptrWritebackAddr, vaForm);
  } else {
    MCLA_LOG_INFO("CP: RING {} rptr writeback @ {:08X}", ring->id, vaForm);
  }
}

uint32_t CpPrimaryWritebackVA() {
  const uint32_t slot = g_primarySlot.load(std::memory_order_acquire);
  if (slot >= kMaxRings) {
    return 0;
  }
  const RingState &r = g_rings[slot];
  if (!r.writebackEnabled.load(std::memory_order_acquire)) {
    return 0;
  }
  if (NativeRptrViewEnabled()) {
    const uint32_t nativeVa = r.writebackNativeVA.load(std::memory_order_relaxed);
    if (nativeVa != 0)
      return nativeVa;
  }
  return r.writebackVA.load(std::memory_order_relaxed);
}

void CpAttachDriverCtx(uint32_t devVA) {
  if (devVA == 0) {
    return;
  }
  for (auto &slot : g_devices) {
    if (slot.load(std::memory_order_relaxed) == devVA) {
      return;
    }
  }
  for (auto &slot : g_devices) {
    uint32_t expected = 0;
    if (slot.compare_exchange_strong(expected, devVA,
                                     std::memory_order_relaxed)) {
      const uint32_t n = s_attachedCount.fetch_add(1) + 1;
      MCLA_LOG_INFO("CP: attached GuestDevice {:08X} ({}/{})", devVA, n,
                    kMaxDevices);
      if (n == kMaxDevices) {
        MCLA_LOG_WARN("CP: device registry full - further devices untracked");
      }
      return;
    }
  }
}

void CpConsumePushWindowInternal(uint32_t endVA, uint32_t dwords) {
  if (DeferredConsumeEnabled()) {

    std::lock_guard<std::mutex> lock(g_pendingMutex);
    const uint32_t prevEnd = g_producedEnd.load(std::memory_order_relaxed);
    if (endVA > prevEnd) {
      if (g_pendingWindows.size() >= 4096) {
        g_pendingWindows.erase(g_pendingWindows.begin());
      }
      g_pendingWindows.push_back({prevEnd, endVA, dwords});
      g_producedEnd.store(endVA, std::memory_order_relaxed);

      if (g_pendingWindows.size() > 4096) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
          MCLA_LOG_WARN("CP: DEFER pending windows > 4096 - consumer "
                        "not draining?");
        }
      }
    }
    return;
  }

  uint32_t prev = g_pushWatermark.load(std::memory_order_relaxed);
  while (endVA > prev && !g_pushWatermark.compare_exchange_weak(
                             prev, endVA, std::memory_order_relaxed)) {
  }

  if (dwords == 0)
    return;

  CpAdvanceGuestPublication(1);
  if (PPCContext *ctx = GetPPCContext()) {
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    const uint32_t tls = ctx->r13.u32;
    uint32_t blk = 0;
    if (tls != 0 && mem.ReadU32BE(tls + 256, &blk) && blk != 0) {
      uint32_t cur = 0;
      if (mem.ReadU32BE(blk + 88, &cur)) {
        (void)mem.WriteU32BE(blk + 88, cur + dwords);
      }
    }
  }
}

void CpConsumePushWindow(uint32_t endVA, uint32_t dwords) {
  if (!s_emuCostProbe) {
    CpConsumePushWindowInternal(endVA, dwords);
    return;
  }
  if (t_pm4Depth > 0) {
    CpConsumePushWindowInternal(endVA, dwords);
    return;
  }
  t_pm4Depth = 1;
  LARGE_INTEGER qpc0;
  QueryPerformanceCounter(&qpc0);

  CpConsumePushWindowInternal(endVA, dwords);

  EmuCostEnd(qpc0);
}

void ConsumePendingAtVblank() {
  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  RingState *ring = PrimaryRing();
  if (!ring) {
    return;
  }
  const uint32_t wptrIdx =
      ring->lastDoorbellWptr.load(std::memory_order_relaxed);
  if (wptrIdx == 0xFFFFFFFFu) {
    return;
  }

  const uint32_t producedVA =
      ring->baseGuestVA + wptrIdx * 4u;

  std::vector<PendingConsume> ready;
  {
    std::lock_guard<std::mutex> lock(g_pendingMutex);
    size_t count = 0;
    while (count < g_pendingWindows.size() &&
           g_pendingWindows[count].endVA <= producedVA) {
      ready.push_back(g_pendingWindows[count]);
      count++;
    }
    g_pendingWindows.erase(g_pendingWindows.begin(),
                           g_pendingWindows.begin() + count);
  }
  if (ready.empty()) {
    return;
  }

  uint32_t credited = 0, lastEnd = 0;
  for (const auto &w : ready) {
    credited += w.dwords;
    lastEnd = w.endVA;
  }

  uint32_t prevMark = g_pushWatermark.load(std::memory_order_relaxed);
  while (lastEnd > prevMark &&
         !g_pushWatermark.compare_exchange_weak(prevMark, lastEnd,
                                                std::memory_order_relaxed)) {
  }
  g_consumedEnd.store(lastEnd, std::memory_order_relaxed);
  ScbNoteConsumption();
  CpAdvanceGuestPublication(static_cast<uint32_t>(ready.size()));

  const uint32_t blk = SubmitterBlock();
  uint32_t pcBefore = 0;
  if (blk != 0) {
    uint32_t cur = 0;
    if (mem.ReadU32BE(blk + 88, &cur)) {
      pcBefore = cur;
      AccumProgress(credited);
    }
  }

  static std::atomic<uint32_t> s_deferCount{0};
  const uint32_t n = s_deferCount.fetch_add(1) + 1;
  uint32_t outstandingNow = 0, pendN = 0;
  CpDeferredSnapshot(nullptr, nullptr, &outstandingNow, &pendN);
  if (n <= 24 || (n % 500) == 0) {
    MCLA_LOG_INFO("CP: DEFER-CONSUME #{} produced={:08X} consumed->{:08X} "
                  "windows={} credited={} outstanding={} pendN={} "
                  "pc {}->{}",
                  n, producedVA, lastEnd, ready.size(), credited,
                  outstandingNow, pendN, pcBefore, pcBefore + credited);
  }
}

namespace {
std::mutex g_chainMutex;
std::vector<std::pair<uint32_t, uint32_t>> g_chainQ;
std::atomic<uint32_t> g_chainEnq{0}, g_chainExec{0}, g_chainDrop{0};
bool ChainFollowOff() {
  static const bool off = [] { const char *e = std::getenv("MCLA_CHAIN_FOLLOW"); return !(e && e[0] == '1'); }();
  return off;
}
}

void CpChainEnqueue(uint32_t phys, uint32_t dwords) {
  if (ChainFollowOff() || dwords == 0u) return;
  std::lock_guard<std::mutex> lk(g_chainMutex);
  if (g_chainQ.size() >= 8192u) { g_chainDrop.fetch_add(1, std::memory_order_relaxed); return; }
  g_chainQ.emplace_back(phys, dwords);
  g_chainEnq.fetch_add(1, std::memory_order_relaxed);
}

static void CpChainDrain() {
  std::vector<std::pair<uint32_t, uint32_t>> work;
  {
    std::lock_guard<std::mutex> lk(g_chainMutex);
    if (g_chainQ.empty()) return;
    work.swap(g_chainQ);
  }
  RingState *ring = PrimaryRing();

  if (!ring || ring->draining.exchange(true)) {
    std::lock_guard<std::mutex> lk(g_chainMutex);
    g_chainQ.insert(g_chainQ.begin(), work.begin(), work.end());
    return;
  }
  for (const auto &w : work) {
    CpDrainIndirectBufferByPhys(w.first, w.second, 1);
    g_chainExec.fetch_add(1, std::memory_order_relaxed);
  }
  ring->draining.store(false, std::memory_order_release);
  static std::atomic<uint32_t> s_log{0};
  const uint32_t n = s_log.fetch_add(1) + 1;
  if (n <= 8 || (n % 500) == 0)
    MCLA_LOG_WARN("CP: CHAIN-FOLLOW #{} ran {} chained IB(s) enq={} exec={} drop={}", n, work.size(),
                  g_chainEnq.load(), g_chainExec.load(), g_chainDrop.load());
}

static std::atomic<uint32_t> s_vdInvocations{0};
static std::atomic<uint32_t> s_vdNoCtx{0};
static std::atomic<uint32_t> s_vdNoCtx30{0};
static std::atomic<uint32_t> s_vdNoRing{0};
static std::atomic<uint32_t> s_vdSameWptr{0};
static std::atomic<uint32_t> s_vdBusy{0};
static std::atomic<uint32_t> s_vdRejected{0};

void CpVblankDrainToWptr() {
  const uint32_t vdN = s_vdInvocations.fetch_add(1) + 1;
  if (vdN <= 16 || (vdN % 500) == 0) {
    auto &memC = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t gpuCtxC = 0, ctx30Val = 0;
    (void)memC.ReadU32BE(0x82839254u, &gpuCtxC);
    if (gpuCtxC != 0) {
      (void)memC.ReadU32BE(gpuCtxC + 0x30u, &ctx30Val);
    }
    RingState *pring = PrimaryRing();
    const uint32_t primaryWptr =
        pring ? pring->lastDoorbellWptr.load(std::memory_order_relaxed)
              : 0xFFFFFFFFu;
    std::string ringDump;
    {
      std::lock_guard<std::mutex> dumpLock(g_ringMutex);
      for (size_t i = 0; i < kMaxRings; ++i) {
        const RingState &r = g_rings[i];
        if (!r.initialized.load(std::memory_order_acquire))
          continue;
        ringDump += fmt::format(
            " {}[base={:08X} cap={} rptr={:04X} db={:08X} wb={:08X}]", r.id,
            r.baseGuestVA, r.capDwords,
            r.rptrIndex.load(std::memory_order_relaxed),
            r.lastDoorbellWptr.load(std::memory_order_relaxed),
            r.writebackVA.load(std::memory_order_relaxed));
      }
    }
    MCLA_LOG_INFO("CP: VDRAIN-CENSUS #{} def={} gpuCtx={:08X} ctx+30={:08X} "
                  "primaryWptr={:08X} "
                  "doorbells={} drains={} swaps={} exits[noCtx={} noCtx30={} "
                  "noRing={} sameWptr={} busy={} rejected={}]{}",
                  vdN, DeferredConsumeEnabled() ? 1 : 0, gpuCtxC, ctx30Val,
                  primaryWptr,
                  g_doorbellCount.load(std::memory_order_relaxed),
                  g_drainCount.load(std::memory_order_relaxed),
                  g_swapCount.load(std::memory_order_relaxed),
                  s_vdNoCtx.load(std::memory_order_relaxed),
                  s_vdNoCtx30.load(std::memory_order_relaxed),
                  s_vdNoRing.load(std::memory_order_relaxed),
                  s_vdSameWptr.load(std::memory_order_relaxed),
                  s_vdBusy.load(std::memory_order_relaxed),
                  s_vdRejected.load(std::memory_order_relaxed), ringDump);

    if ((vdN % 100) == 1) {
      uint32_t flag = 0, g1 = 0, g2 = 0, g3 = 0, ioCredits = 0;
      auto &memP = mcla::kernel::GuestMemoryHeap::Instance();
      memP.ReadU32BE(0x828309A0u, &flag);
      memP.ReadU32BE(0x8283099Cu, &g1);
      memP.ReadU32BE(0x828309A4u, &g2);
      memP.ReadU32BE(0x828309A8u, &g3);
      memP.ReadU32BE(0x827D74E0u, &ioCredits);
      MCLA_LOG_INFO("GATE-PROBE #{:04X} [828309A0]={:08X} [A4]={:08X} "
                    "[A8]={:08X} [9C]={:08X} IOCREDITS[827D74E0]={:08X}",
                    vdN, flag, g2, g3, g1, ioCredits);

      uint32_t jcount = 0, jentries = 0;
      memP.ReadU32BE(0x8283D1A8u, &jcount);
      memP.ReadU32BE(0x8283D1C4u, &jentries);
      if (jentries != 0 && jcount != 0) {
        for (uint32_t ji = 0; ji < 6 && ji < jcount; ++ji) {
          uint32_t eBase = jentries + ji * 28u;
          uint32_t key = 0, obj = 0, busy = 0, vt = 0, rd = 0;
          memP.ReadU32BE(eBase + 0, &key);
          memP.ReadU32BE(eBase + 8, &obj);
          memP.ReadU32BE(eBase + 12, &busy);
          if (obj != 0) {
            memP.ReadU32BE(obj, &vt);
            if (vt != 0) memP.ReadU32BE(vt + 28, &rd);
          }
          MCLA_LOG_INFO("JOIN[{}] @ {:08X} key={:08X} obj={:08X} busy={:08X} "
                        "vt={:08X} readFn={:08X}",
                        ji, eBase, key, obj, busy, vt, rd);
        }
      }
    }
  }
  CpChainDrain();

  if (DeferredConsumeEnabled()) {
    ConsumePendingAtVblank();

    const uint32_t pendingW =
        g_pendingRingWptr.exchange(0xFFFFFFFFu, std::memory_order_acq_rel);
    if (pendingW != 0xFFFFFFFFu) {
      if (RingState *pring = PrimaryRing()) {
        if (!pring->draining.exchange(true)) {
          const uint32_t startR =
              pring->rptrIndex.load(std::memory_order_relaxed);
          DrainRing(*pring, pendingW, "vblank-deferred");
          const uint32_t endR =
              pring->rptrIndex.load(std::memory_order_relaxed);
          MCLA_LOG_INFO("CP: RING {} VDRAIN-DEFERRED rptr {:04X}->{:04X} "
                        "wptr={:04X} consumed={}",
                        pring->id, startR, endR, pendingW,
                        (endR - startR + pring->capDwords) % pring->capDwords);
          pring->draining.store(false, std::memory_order_release);
        }
      }
    }

    FlushProgressAtVblank();
  }

  auto &mem = mcla::kernel::GuestMemoryHeap::Instance();

  RingState *ring = PrimaryRing();
  if (!ring) {
    s_vdNoRing.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  const uint32_t wptr =
      ring->lastDoorbellWptr.load(std::memory_order_relaxed);
  if (wptr == 0xFFFFFFFFu) {
    s_vdNoCtx30.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  const uint32_t cap = ring->capDwords;
  const uint32_t oldRptr = ring->rptrIndex.load(std::memory_order_relaxed);
  if (wptr == oldRptr) {
    s_vdSameWptr.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  if (ring->draining.exchange(true)) {
    s_vdBusy.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  uint32_t probeDev = 0, pubBefore = 0;
  ForEachDevice([&](uint32_t dev) {
    if (probeDev != 0)
      return;
    uint32_t subctx = 0;
    probeDev = dev;
    if (mem.ReadU32BE(dev + 10896, &subctx) && subctx != 0)
      (void)mem.ReadU32BE(subctx, &pubBefore);
  });

  const uint64_t drainsBefore = g_drainCount.load(std::memory_order_relaxed);
  CpLutScanRing(*ring, wptr);
  ring->rptrIndex.store(wptr % cap, std::memory_order_relaxed);
  PublishRptr(*ring);
  g_drainCount.fetch_add(1, std::memory_order_relaxed);
  const bool ran = g_drainCount.load(std::memory_order_relaxed) != drainsBefore;
  if (!ran) {
    s_vdRejected.fetch_add(1, std::memory_order_relaxed);
    ring->draining.store(false, std::memory_order_release);
    return;
  }

  const uint32_t newRptr = ring->rptrIndex.load(std::memory_order_relaxed);
  const uint32_t consumed = (newRptr - oldRptr + cap) % cap;

  if (consumed > 0) {
    CpAdvanceGuestPublication(1);
  }

  uint32_t pubAfter = 0;
  {
    uint32_t subctx = 0;
    if (probeDev != 0 && mem.ReadU32BE(probeDev + 10896, &subctx) &&
        subctx != 0)
      (void)mem.ReadU32BE(subctx, &pubAfter);
  }

  static std::atomic<uint32_t> s_vdrain{0};
  const uint32_t n = s_vdrain.fetch_add(1) + 1;
  if (n <= 24 || (n % 500) == 0) {
    MCLA_LOG_INFO("CP: VDRAIN #{} RING {} base={:08X} cap={} dev={:08X} "
                  "wptr={:04X} rptr {:04X}->{:04X} consumed={} "
                  "wb={:08X} pub {:X}->{}",
                  n, ring->id, ring->baseGuestVA, cap, probeDev, wptr,
                  oldRptr, newRptr, consumed,
                  ring->writebackVA.load(std::memory_order_relaxed), pubBefore,
                  pubAfter);
  }
  ring->draining.store(false, std::memory_order_release);
}

bool CpMmioWriteInternal(uint32_t guestAddr, uint32_t value) {
  if ((guestAddr & kMmioMask) != kMmioBase) {
    return false;
  }

  const uint32_t offset = guestAddr - kMmioBase;
  if (offset != kWptrByteOffset) return false;

  const uint64_t n = g_doorbellCount.fetch_add(1) + 1;

  RingState *ring = PrimaryRing();
  const uint32_t rptrBefore =
      ring ? ring->rptrIndex.load(std::memory_order_relaxed) : 0;
  if (n <= 16 || (n % 500) == 0) {
    if (ring) {
      MCLA_LOG_INFO(
          "CP: doorbell RING {} base={:08X} cap={} wptr={:08X} (rptr={})",
          ring->id, ring->baseGuestVA, ring->capDwords, value, rptrBefore);
    } else {
      MCLA_LOG_WARN("CP: doorbell wptr={:08X} with NO registered ring",
                    value);
    }
  }
  if (value != kWptrSentinel) {

    if (DeferredConsumeEnabled()) {
      uint32_t prevW = g_pendingRingWptr.load(std::memory_order_relaxed);
      while (prevW == 0xFFFFFFFFu || value > prevW) {
        if (g_pendingRingWptr.compare_exchange_weak(
                prevW, value, std::memory_order_relaxed)) {
          break;
        }
      }
      const uint64_t n2 = g_doorbellCount.load(std::memory_order_relaxed);
      if (n2 <= 16) {
        MCLA_LOG_INFO("CP: DOORBELL-DEFER RING {} wptr={:04X} "
                      "(drain deferred to vblank)",
                      ring ? ring->id : '?', value);
      }
      return true;
    }

    bool acquired = false;
    if (ring) {
      for (int spin = 0; spin < 64; ++spin) {
        if (!ring->draining.exchange(true)) {
          acquired = true;
          break;
        }
        std::this_thread::yield();
      }
      if (!acquired) {
        static std::atomic<bool> warnedBusy{false};
        if (!warnedBusy.exchange(true)) {
          MCLA_LOG_WARN("CP: RING {} drain guard held - doorbell "
                        "wptr={:08X} deferred to next submission",
                        ring->id, value);
        }
      }
    }
    if (ring && acquired) {
      const uint32_t startRptr =
          ring->rptrIndex.load(std::memory_order_relaxed);
      uint32_t callerLr = 0;
      if (const PPCContext *c = GetPPCContext())
        callerLr = static_cast<uint32_t>(c->lr);
      CpLutScanRing(*ring, value);
      ring->rptrIndex.store(value % ring->capDwords,
                            std::memory_order_relaxed);
      PublishRptr(*ring);
      g_drainCount.fetch_add(1, std::memory_order_relaxed);
      const uint32_t endRptr =
          ring->rptrIndex.load(std::memory_order_relaxed);
      const uint32_t consumed =
          (endRptr - startRptr + ring->capDwords) % ring->capDwords;

      if (consumed > 0) {
        CpAdvanceGuestPublication(1);
      }

      if (n <= 16 || (n % 500) == 0) {
        MCLA_LOG_INFO("CP: RING {} DRAIN src=doorbell base={:08X} cap={} "
                      "rptr {:04X}->{:04X} wptr={:04X} consumed={} wb={:08X} "
                      "published={} lr={:08X}",
                      ring->id, ring->baseGuestVA, ring->capDwords, startRptr,
                      endRptr, value, consumed,
                      ring->writebackVA.load(std::memory_order_relaxed),
                      consumed != 0, callerLr);
      }
      ring->draining.store(false, std::memory_order_release);
    } else if (!ring) {
      static std::atomic<bool> warnedNoRing{false};
      if (!warnedNoRing.exchange(true)) {
        MCLA_LOG_WARN("CP: doorbell dropped - no RingState yet "
                      "(wptr={:08X})",
                      value);
      }
    }
  }
  return true;
}

bool CpMmioWrite(uint32_t guestAddr, uint32_t value) {
  if (!s_emuCostProbe) {
    return CpMmioWriteInternal(guestAddr, value);
  }
  if (t_mmioDepth > 0) {
    return CpMmioWriteInternal(guestAddr, value);
  }
  t_mmioDepth = 1;
  t_nestedPm4UsInMmio = 0;
  LARGE_INTEGER qpc0;
  QueryPerformanceCounter(&qpc0);

  const bool ret = CpMmioWriteInternal(guestAddr, value);

  LARGE_INTEGER qpc1;
  QueryPerformanceCounter(&qpc1);
  t_mmioDepth = 0;

  const int64_t freq = GetQpcFrequency();
  const uint64_t totalUs = static_cast<uint64_t>(
      ((qpc1.QuadPart - qpc0.QuadPart) * 1000000LL) / freq);
  const uint64_t netUs = (totalUs > t_nestedPm4UsInMmio) ? (totalUs - t_nestedPm4UsInMmio) : 0;
  t_nestedPm4UsInMmio = 0;

  g_mmioHandlerUs.fetch_add(netUs, std::memory_order_relaxed);
  g_mmioWriteCalls.fetch_add(1, std::memory_order_relaxed);
  CheckEmuCostLog(qpc1.QuadPart);
  return ret;
}

bool CpMmioReadInternal(uint32_t guestAddr, uint32_t *outValue) {
  if ((guestAddr & kMmioMask) != kMmioBase) {
    return false;
  }

  const uint32_t offset = guestAddr - kMmioBase;
  const uint32_t regIndex = offset >> 2;
  if (regIndex == kVblankStatusRegister) {
    *outValue = 1u;
    return true;
  }
  return false;
}

bool CpMmioRead(uint32_t guestAddr, uint32_t *outValue) {
  if (!s_emuCostProbe) {
    return CpMmioReadInternal(guestAddr, outValue);
  }
  if (t_mmioDepth > 0) {
    return CpMmioReadInternal(guestAddr, outValue);
  }
  t_mmioDepth = 1;
  t_nestedPm4UsInMmio = 0;
  LARGE_INTEGER qpc0;
  QueryPerformanceCounter(&qpc0);

  const bool ret = CpMmioReadInternal(guestAddr, outValue);

  LARGE_INTEGER qpc1;
  QueryPerformanceCounter(&qpc1);
  t_mmioDepth = 0;

  const int64_t freq = GetQpcFrequency();
  const uint64_t totalUs = static_cast<uint64_t>(
      ((qpc1.QuadPart - qpc0.QuadPart) * 1000000LL) / freq);
  const uint64_t netUs = (totalUs > t_nestedPm4UsInMmio) ? (totalUs - t_nestedPm4UsInMmio) : 0;
  t_nestedPm4UsInMmio = 0;

  g_mmioHandlerUs.fetch_add(netUs, std::memory_order_relaxed);
  g_mmioReadCalls.fetch_add(1, std::memory_order_relaxed);
  CheckEmuCostLog(qpc1.QuadPart);
  return ret;
}

uint64_t CpSwapCount() { return g_swapCount.load(std::memory_order_relaxed); }
uint64_t CpDrainCount() { return g_drainCount.load(std::memory_order_relaxed); }

void HeapInstanceStoreReport(uint32_t guestAddr, uint32_t value) {
  static std::atomic<uint32_t> s_hi{0};
  const uint32_t n = s_hi.fetch_add(1) + 1;
  if (n > 8) return;
  uint32_t lr = 0, sp = 0, r3 = 0, r4 = 0, r5 = 0, r6 = 0, r7 = 0, r13 = 0;
  if (const PPCContext *c = GetPPCContext()) {
    lr = static_cast<uint32_t>(c->lr);
    sp = c->r1.u32;
    r3 = c->r3.u32;
    r4 = c->r4.u32;
    r5 = c->r5.u32;
    r6 = c->r6.u32;
    r7 = c->r7.u32;
    r13 = c->r13.u32;
  }
  MCLA_LOG_ERROR("F375-HEAPSTORE #{} guest={:08X} val={:08X} lr={:08X} sp={:08X} r3={:08X} "
                 "r4={:08X} r5={:08X} r6={:08X} r7={:08X} r13={:08X}",
                 n, guestAddr, value, lr, sp, r3, r4, r5, r6, r7, r13);
  if (n == 1 && r13 != 0) {

    auto &gt = mcla::kernel::GuestMemoryHeap::Instance();
    uint32_t vec = 0, obj = 0, meth = 0, fn = 0;
    (void)gt.ReadU32BE(r13, &vec);
    if (vec != 0 && vec != 0xCDCDCDCDu) {
      (void)gt.ReadU32BE(vec + 28u, &obj);
      if (obj != 0 && obj != 0xCDCDCDCDu) {
        (void)gt.ReadU32BE(obj, &meth);
        if (meth != 0 && meth != 0xCDCDCDCDu)
          (void)gt.ReadU32BE(meth + 8u, &fn);
      }
    }
    MCLA_LOG_ERROR(
        "F389-XTLCHAIN r13={:08X} [r13]={:08X} obj=[[r13]+28]={:08X} vt=[obj]={:08X} "
        "allocFn=[vt+8]={:08X}",
        r13, vec, obj, meth, fn);

    uint32_t bank = obj, a1 = 0, vt1 = 0, fn1 = 0, w[8] = {0};
    if (bank != 0 && bank != 0xCDCDCDCDu) {
      (void)gt.ReadU32BE(bank + 4u, &a1);
      if (a1 != 0 && a1 != 0xCDCDCDCDu) {
        (void)gt.ReadU32BE(a1, &vt1);
        if (vt1 != 0 && vt1 != 0xCDCDCDCDu)
          (void)gt.ReadU32BE(vt1 + 8u, &fn1);
        for (uint32_t i = 0; i < 8; ++i)
          (void)gt.ReadU32BE(a1 + i * 4u, &w[i]);
      }
    }
    MCLA_LOG_ERROR("F389-BANK bank={:08X} alloc=[bank+4]={:08X} vt={:08X} fn={:08X} "
                   "head=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                   bank, a1, vt1, fn1, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  }
  if (n == 1) {

    void *frames[20] = {};
    const WORD nf = RtlCaptureStackBackTrace(0, 20, frames, nullptr);
    const uintptr_t mb = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    for (WORD i = 0; i < nf; ++i) {
      const uintptr_t f = reinterpret_cast<uintptr_t>(frames[i]);
      const uintptr_t rva = mb ? f - mb : f;
      const bool inModule = mb && f >= mb && f < mb + 0x08000000u;
      MCLA_LOG_ERROR("F379-HEAPSTORE-BT frame={}/{} rva={:x} inmod={}", static_cast<int>(i),
                     static_cast<int>(nf), static_cast<unsigned long long>(rva),
                     inModule ? 1 : 0);
    }

    if (nf > 3) {
      DWORD64 ib = 0;
      const uintptr_t f3 = reinterpret_cast<uintptr_t>(frames[3]);
      const uintptr_t mb3 = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
      const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)f3, &ib, nullptr);
      MCLA_LOG_ERROR("F383-WRITEROWNER frame3={:x} owner={:x} off={:x} have={}",
                     static_cast<unsigned long long>(mb3 ? f3 - mb3 : f3),
                     static_cast<unsigned long long>(rf && ib ? (mb3 ? ib + rf->BeginAddress - mb3
                                                                      : ib + rf->BeginAddress)
                                                              : 0),
                     static_cast<unsigned long long>(rf ? f3 - (ib + rf->BeginAddress) : 0),
                     rf ? 1 : 0);
    }

    static constexpr uint32_t kXcCtx = 0x4000FD80u;
    {
      auto &gm = mcla::kernel::GuestMemoryHeap::Instance();
      uint32_t c4 = 0, c8 = 0;
      (void)gm.ReadU32BE(kXcCtx + 4u, &c4);
      (void)gm.ReadU32BE(kXcCtx + 8u, &c8);
      uint32_t st[11] = {0};
      for (uint32_t i = 0; i < 11; ++i)
        (void)gm.ReadU32BE(kXcCtx + 20u + 12264u + i * 4u, &st[i]);
      MCLA_LOG_ERROR("F381-XCSTATE ctx={:08X} c4={:08X} c8={:08X} st=[{:08X} {:08X} {:08X} {:08X} "
                     "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                     kXcCtx, c4, c8, st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7], st[8],
                     st[9], st[10]);
      uint32_t low[8] = {0};
      for (uint32_t i = 0; i < 8; ++i)
        (void)gm.ReadU32BE(i * 4u, &low[i]);
      MCLA_LOG_ERROR("F381-LOWVA head=[{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}]",
                     low[0], low[1], low[2], low[3], low[4], low[5], low[6], low[7]);
    }

    static constexpr uint32_t kRecBase = 0x8284AD68u;
    static constexpr uint32_t kRecSize = 1556u;
    auto &mem = mcla::kernel::GuestMemoryHeap::Instance();
    for (uint32_t i = 0; i < 8; ++i) {
      const uint32_t rec = kRecBase + i * kRecSize;
      uint32_t f0 = 0, f4 = 0, f8 = 0, f24 = 0, f1540 = 0, f1548 = 0;
      (void)mem.ReadU32BE(rec + 0u, &f0);
      (void)mem.ReadU32BE(rec + 4u, &f4);
      (void)mem.ReadU32BE(rec + 8u, &f8);
      (void)mem.ReadU32BE(rec + 24u, &f24);
      (void)mem.ReadU32BE(rec + 1540u, &f1540);
      (void)mem.ReadU32BE(rec + 1548u, &f1548);
      MCLA_LOG_ERROR("F376-REC #{} rec={:08X} [+0]={:08X} [+4]={:08X} [+8]={:08X} [+24]={:08X} "
                     "[+1540]={:08X} [+1548]={:08X}{}",
                     i, rec, f0, f4, f8, f24, f1540, f1548, (r3 == rec) ? " <=r3" : "");
    }
    if (sp != 0) {
      for (uint32_t i = 0; i < 24; ++i) {
        uint32_t w = 0;
        if (!mem.ReadU32BE(sp + i * 4u, &w)) break;
        const bool code = w >= 0x82000000u && w < 0x82800000u;
        MCLA_LOG_ERROR("F378-HEAPSTACK #{} sp={:08X} [{}]=+{:#x} {:08X} {}", i, sp, i, i * 4u, w,
                       code ? "CODE?" : "raw");
      }
    }
  }
}

constexpr uint32_t kT44WipeBands[2][2] = {
    {0xBD800000u, 0xBDC00000u},
    {0xBE000000u, 0xBE400000u},
};
constexpr uint32_t kT44WipeNumBands = 2u;

constexpr uint32_t kT44PrioPages[4] = {0xBDA1F000u, 0xBE12A000u, 0xBDA2A000u, 0xBE135000u};
constexpr uint32_t kT44NumPrioPages = 4u;

static std::atomic<uint32_t> s_t44WipeHits{0};

static std::atomic<uint32_t> s_t44BandHits[kT44WipeNumBands]{};

static std::atomic<uint32_t> s_t44PrioHits[kT44NumPrioPages]{};
static std::atomic<uint32_t> s_t44PrioRows[kT44NumPrioPages]{};
static std::atomic<uint32_t> s_t44PrioWipes{0};

static std::atomic<uint32_t> s_t44BandRows{0};

struct T44PrioRec
{
    uint32_t seq;
    const char* op;
    uint32_t addr;
    uint32_t len;
    uint64_t val;
    uint64_t pre;
    uint32_t preN;
    uint32_t lr;
    uint32_t sp;
    uint32_t band;
    uint32_t prio;
    uint32_t seqn;
    uint32_t pad;
    const void* host;
};
constexpr uint32_t kT44PrioRingN = 16u;
static T44PrioRec s_t44PrioRing[kT44PrioRingN]{};
static std::atomic<uint32_t> s_t44PrioRingNext{0};

int T44WipeBandOf(uint32_t guestAddr) {
  for (uint32_t i = 0; i < kT44WipeNumBands; ++i)
    if (guestAddr >= kT44WipeBands[i][0] && guestAddr < kT44WipeBands[i][1])
      return (int)i;
  return -1;
}

bool T44WipeOverlaps(uint32_t guestAddr, uint32_t len) {
  if (len == 0) return false;
  const uint64_t end = static_cast<uint64_t>(guestAddr) + len;
  for (uint32_t i = 0; i < kT44WipeNumBands; ++i) {
    const uint64_t lo = kT44WipeBands[i][0];
    if (guestAddr < kT44WipeBands[i][1] && lo < end) return true;
  }
  return false;
}

bool T44WipeSpan(uint32_t guestAddr, uint32_t len, uint32_t* outStart,
                 uint32_t* outLen) {
  if (len == 0) return false;
  const uint64_t end = static_cast<uint64_t>(guestAddr) + len;
  for (uint32_t i = 0; i < kT44WipeNumBands; ++i) {
    const uint64_t lo = kT44WipeBands[i][0];
    const uint64_t hi = kT44WipeBands[i][1];
    if (guestAddr < hi && lo < end) {
      const uint64_t s = guestAddr > lo ? guestAddr : lo;
      const uint64_t e = end < hi ? end : hi;
      if (outStart) *outStart = static_cast<uint32_t>(s);
      if (outLen) *outLen = static_cast<uint32_t>(e - s);
      return true;
    }
  }
  return false;
}

uint32_t T44WipeHits() { return s_t44WipeHits.load(std::memory_order_relaxed); }

int T44WipePrioOf(uint32_t guestAddr, uint32_t len)
{
    if (len == 0u) return -1;
    const uint64_t end = static_cast<uint64_t>(guestAddr) + len;
    for (uint32_t i = 0; i < kT44NumPrioPages; ++i)
    {
        const uint64_t lo = kT44PrioPages[i];
        if (guestAddr < (lo + 0x1000u) && lo < end) return (int)i;
    }
    return -1;
}

void T44WipePrioRingPush(const char* op, uint32_t addr, uint32_t len, uint64_t val, uint64_t pre,
                         uint32_t preN, uint32_t seqn, uint32_t band, uint32_t prio,
                         const void* host)
{
    const uint32_t slot =
        s_t44PrioRingNext.fetch_add(1, std::memory_order_relaxed) % kT44PrioRingN;
    T44PrioRec& r = s_t44PrioRing[slot];

    std::atomic_ref<uint32_t> mark(r.seq);
    uint32_t lr = 0, sp = 0;
    if (const PPCContext* c = GetPPCContext())
    {
        lr = static_cast<uint32_t>(c->lr);
        sp = c->r1.u32;
    }
    const uint32_t s0 = mark.load(std::memory_order_relaxed);
    mark.store(s0 + 1u, std::memory_order_release);
    r.op = op;
    r.addr = addr;
    r.len = len;
    r.val = val;
    r.pre = pre;
    r.preN = preN;
    r.lr = lr;
    r.sp = sp;
    r.band = band;
    r.prio = prio;
    r.seqn = seqn;
    r.host = host;
    mark.store(s0 + 2u, std::memory_order_release);
}

void T44WipeTotalsLine(uint32_t probeN)
{
    MCLA_LOG_WARN(
        "T44-TOTALS probe#{} hits={} band0={} band1={} band_rows={} "
        "prio_pages=[{:08X},{:08X},{:08X},{:08X}] prio_hits=[{},{},{},{}] "
        "prio_rows=[{},{},{},{}] prio_wipes={} ring_next={}",
        probeN, T44WipeHits(), s_t44BandHits[0].load(std::memory_order_relaxed),
        s_t44BandHits[1].load(std::memory_order_relaxed),
        s_t44BandRows.load(std::memory_order_relaxed), kT44PrioPages[0], kT44PrioPages[1],
        kT44PrioPages[2], kT44PrioPages[3], s_t44PrioHits[0].load(std::memory_order_relaxed),
        s_t44PrioHits[1].load(std::memory_order_relaxed),
        s_t44PrioHits[2].load(std::memory_order_relaxed),
        s_t44PrioHits[3].load(std::memory_order_relaxed),
        s_t44PrioRows[0].load(std::memory_order_relaxed),
        s_t44PrioRows[1].load(std::memory_order_relaxed),
        s_t44PrioRows[2].load(std::memory_order_relaxed),
        s_t44PrioRows[3].load(std::memory_order_relaxed),
        s_t44PrioWipes.load(std::memory_order_relaxed),
        s_t44PrioRingNext.load(std::memory_order_relaxed));

    for (uint32_t i = 0; i < kT44PrioRingN; ++i)
    {
        T44PrioRec& r = s_t44PrioRing[i];
        std::atomic_ref<uint32_t> mark(r.seq);
        const uint32_t s1 = mark.load(std::memory_order_acquire);
        if (s1 == 0u || (s1 & 1u) != 0u) continue;
        const T44PrioRec c = r;
        if (mark.load(std::memory_order_acquire) != s1) continue;
        MCLA_LOG_WARN(
            "T44-PRIO-RING #{} slot={} kind={} op={} @ {:08X} len={} val={:X} pre={:X} "
            "pre_n={} band={} prio={} lr={:08X} sp={:08X} host={} seq={}",
            i, i, (c.preN > 0u && c.val == 0u && c.pre != 0u) ? "wipe" : "hit", c.op, c.addr,
            c.len, c.val, c.pre, c.preN, c.band, c.prio, c.lr, c.sp, c.host, c.seqn);
    }
}

void T44WipeNote(const char* op, uint32_t guestAddr, uint32_t len, uint64_t val,
                 uint64_t pre, uint32_t preN, const void* hostPc) {
  const uint32_t seq = s_t44WipeHits.fetch_add(1, std::memory_order_relaxed) + 1;
  const int band = T44WipeBandOf(guestAddr);

  const bool wipe = (preN > 0u && val == 0u && pre != 0u);
  bool first = false;
  if (band >= 0)
    first = (s_t44BandHits[band].fetch_add(1, std::memory_order_relaxed) == 0);
  uint32_t lr = 0, sp = 0;
  if (const PPCContext* c = GetPPCContext()) {
    lr = static_cast<uint32_t>(c->lr);
    sp = c->r1.u32;
  }

  if (const int prio = T44WipePrioOf(guestAddr, len); prio >= 0) {
    s_t44PrioHits[prio].fetch_add(1, std::memory_order_relaxed);
    if (wipe) s_t44PrioWipes.fetch_add(1, std::memory_order_relaxed);
    T44WipePrioRingPush(op, guestAddr, len, val, pre, preN, seq,
                        static_cast<uint32_t>(band), static_cast<uint32_t>(prio), hostPc);
    const uint32_t r = s_t44PrioRows[prio].fetch_add(1, std::memory_order_relaxed) + 1;
    if (r > 128u && (r % 256u) != 0u) return;
    MCLA_LOG_WARN("T44-WIPE-STORE #{:04} kind=prio band={} page={} op={} @ {:08X} len={} "
                  "val={:X} pre={:X} pre_n={} lr={:08X} sp={:08X} host={} seq={}",
                  r, band, prio, op, guestAddr, len, val, pre, preN, lr, sp, hostPc, seq);
    return;
  }

  const bool cadence = (seq % 65536u) == 0u;
  if (!(wipe || first || cadence)) return;
  const uint32_t n = s_t44BandRows.fetch_add(1) + 1;
  if (n > 400u && (n % 4096u) != 0u) return;
  MCLA_LOG_WARN("T44-WIPE-STORE #{:04} kind={} band={} op={} @ {:08X} len={} "
                "val={:X} pre={:X} pre_n={} lr={:08X} sp={:08X} host={} seq={}",
                n, wipe ? "wipe" : (first ? "first" : "cadence"), band, op,
                guestAddr, len, val, pre, preN, lr, sp, hostPc, seq);
}

void T44WipeSelfTest() {
  mcla::native::GuestMemoryView& mem = mcla::native::GetActiveGuestMemoryView();
  const uint32_t seq0 = T44WipeHits();
  uint32_t readOk = 0, wrote32 = 0, wroteU8 = 0, wroteBulk = 0;
  uint32_t hdr[kT44NumPrioPages][2] = {};
  for (uint32_t i = 0; i < kT44NumPrioPages; ++i) {
    const uint32_t page = kT44PrioPages[i];
    uint32_t w0 = 0, w1 = 0;
    const bool r0 = mem.ReadU32BE(page, &w0);
    const bool r1 = mem.ReadU32BE(page + 4u, &w1);
    hdr[i][0] = w0;
    hdr[i][1] = w1;
    if (r0 && r1) ++readOk;
    if (r0 && mem.WriteU32BE(page, w0)) ++wrote32;
    uint8_t b = 0;
    if (mem.ReadU8(page + 8u, &b) && mem.WriteU8(page + 8u, b)) ++wroteU8;
    uint8_t buf[16] = {};
    if (mem.ReadBytes(page + 0x10u, buf, sizeof(buf)) &&
        mem.WriteBytes(page + 0x10u, buf, sizeof(buf)))
      ++wroteBulk;
  }
  MCLA_LOG_WARN("T44-WIPE-SELFTEST bands=[{:08X},{:08X})+[{:08X},{:08X}) "
                "prio=[{:08X},{:08X},{:08X},{:08X}] read={}/4 "
                "hdr=[{:08X},{:08X}][{:08X},{:08X}][{:08X},{:08X}][{:08X},{:08X}] "
                "w32={} wu8={} wbulk={} hits={} expect_hits=12",
                kT44WipeBands[0][0], kT44WipeBands[0][1], kT44WipeBands[1][0],
                kT44WipeBands[1][1], kT44PrioPages[0], kT44PrioPages[1],
                kT44PrioPages[2], kT44PrioPages[3], readOk, hdr[0][0], hdr[0][1],
                hdr[1][0], hdr[1][1], hdr[2][0], hdr[2][1], hdr[3][0], hdr[3][1],
                wrote32, wroteU8, wroteBulk, T44WipeHits() - seq0);
}

void PageWatchOnWrite(uint32_t guestAddr, uint32_t value) {
  static std::atomic<uint32_t> s_watchWrites{0};
  if ((guestAddr >= 0x827E0E30u && guestAddr < 0x827E0E58u) || (guestAddr >= 0x8287C7E8u && guestAddr < 0x8287C7F0u)) {
    static std::atomic<uint32_t> s_sw{0};
    static std::mutex s_swMu; static std::set<std::pair<uint32_t, uint64_t>> s_seen;
    uint32_t lr0 = 0; if (const PPCContext *c = GetPPCContext()) lr0 = static_cast<uint32_t>(c->lr);
    { std::lock_guard<std::mutex> lk(s_swMu); if (!s_seen.insert({guestAddr, (uint64_t(value) << 32) | lr0}).second) return; }
    const uint32_t n = s_sw.fetch_add(1) + 1;
    if (n <= 200) {
      uint32_t lr = 0;
      if (const PPCContext *c = GetPPCContext()) lr = static_cast<uint32_t>(c->lr);
      MCLA_LOG_ERROR("STREAM-WATCH-W #{} @{:08X} = {:08X} lr={:08X}", n, guestAddr, value, lr);
    }
    return;
  }

  if (T44WipeOverlaps(guestAddr, 4u))
    T44WipeNote("PW", guestAddr, 4u, value, 0, 0, _ReturnAddress());

  if (value == 0x80010000u || value == 0x00020037u) {
    static std::atomic<uint32_t> s_refStores{0};
    const uint32_t rn = s_refStores.fetch_add(1) + 1;
    if (rn <= 40) {
      uint32_t lr = 0, sp = 0;
      if (const PPCContext *c = GetPPCContext()) {
        lr = static_cast<uint32_t>(c->lr);
        sp = c->r1.u32;
      }
      MCLA_LOG_WARN("RSC-REF-STORE #{:03} @ {:08X} = {:08X} lr={:08X} "
                    "sp={:08X}",
                    rn, guestAddr, value, lr, sp);
    }
    return;
  }

  if (value == 0xCDCDCDCDu) {
    static std::atomic<uint32_t> s_cdcdStores{0};
    const uint32_t n = s_cdcdStores.fetch_add(1) + 1;
    if (n <= 24 || (n % 20000) == 0) {
      uint32_t lr = 0;
      if (const PPCContext *c = GetPPCContext())
        lr = static_cast<uint32_t>(c->lr);
      MCLA_LOG_WARN("CDCD-FILL #{:09} @ {:08X} = CDCDCDCD lr={:08X}", n,
                    guestAddr, lr);
    }

    if (guestAddr >= mcla::kernel::kPhysArenaBeginVa) {
      static std::mutex s_pgMtx;
      static std::unordered_set<uint32_t> s_checkedPages;
      const uint32_t page = guestAddr >> 12;
      bool report = false;
      {
        std::lock_guard<std::mutex> lock(s_pgMtx);
        report = s_checkedPages.insert(page).second;
      }
      if (report) {
        if (!mcla::kernel::MclaPhysRangeEverAllocated(guestAddr)) {
          static std::atomic<uint32_t> s_overruns{0};
          const uint32_t ov = s_overruns.fetch_add(1) + 1;
          if (ov <= 64) {
            uint32_t lr = 0;
            if (const PPCContext *c = GetPPCContext())
              lr = static_cast<uint32_t>(c->lr);
            uint32_t nb = 0, ns = 0;
            const bool haveNb =
                mcla::kernel::MclaPhysNearestAllocBelow(guestAddr, &nb, &ns);
            MCLA_LOG_WARN("PHYS-OVERRUN #{:03} @ {:08X} = CDCDCDCD lr={:08X} "
                          "nearestAlloc={} size={:#x} gap={:#x}",
                          ov, guestAddr, lr,
                          haveNb ? nb : 0u, haveNb ? ns : 0u,
                          haveNb ? (guestAddr - (nb + ns)) : 0u);
          }
        }
      }
    }
    return;
  }

  if (value == 0xFF00FF00u &&
      ((guestAddr >= 0xA0418028u && guestAddr < 0xA0418030u) ||
       (guestAddr >= 0xA008261Cu && guestAddr < 0xA0082624u))) {
    static std::atomic<uint32_t> s_ffbt{0};
    if (s_ffbt.fetch_add(1) < 1) {
      SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
      static std::once_flag symOnce76j;
      std::call_once(symOnce76j, []() {
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
      });
      void *frames[16] = {};
      const USHORT nCap = CaptureStackBackTrace(0, 16, frames, nullptr);
      for (USHORT fi = 0; fi < nCap; ++fi) {
        alignas(8) char scratch[sizeof(SYMBOL_INFO) + 160];
        SYMBOL_INFO *si = (SYMBOL_INFO *)scratch;
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 159;
        DWORD64 disp = 0;
        char nameBuf[200];
        const char *name = "???";
        if (SymFromAddr(GetCurrentProcess(), (DWORD64)frames[fi], &disp, si)) {
          snprintf(nameBuf, sizeof(nameBuf), "%s+0x%llx", si->Name,
                   (unsigned long long)disp);
          name = nameBuf;
        }
        MCLA_LOG_WARN("FFBT frame {:02d} {} {}", fi, (void *)frames[fi], name);
      }
    }
  }

  if ((guestAddr >= 0xA0106000u && guestAddr < 0xA0107000u) ||
      (guestAddr >= 0xA0197E00u && guestAddr < 0xA0197F00u)) {
    static std::atomic<uint32_t> s_paramProbe{0};
    const uint32_t pn = s_paramProbe.fetch_add(1) + 1;
    if (pn <= 400 || (pn % 5000) == 0) {
      uint32_t lr = 0;
      if (const PPCContext *c = GetPPCContext())
        lr = static_cast<uint32_t>(c->lr);
      MCLA_LOG_WARN("PARAM-STORE #{:06} @ {:08X} = {:08X} lr={:08X}", pn,
                    guestAddr, value, lr);
    }
    return;
  }

  if (guestAddr >= mcla::kernel::kPhysArenaBeginVa &&
      guestAddr < mcla::kernel::kPhysArenaBeginVa + 0x100000u) {
    static std::atomic<uint32_t> s_heapHdrStores{0};
    const uint32_t hn = s_heapHdrStores.fetch_add(1) + 1;
    if (hn <= 200 || (hn % 256) == 0) {
      uint32_t lr = 0;
      if (const PPCContext *c = GetPPCContext())
        lr = static_cast<uint32_t>(c->lr);
      MCLA_LOG_WARN("HEAPHDR-STORE #{:06} @ {:08X} = {:08X} lr={:08X}", hn,
                    guestAddr, value, lr);
    }
    return;
  }

  if (guestAddr >= 0x40004B40u && guestAddr < 0x40004DC0u) {
    static std::atomic<uint32_t> s_qStores{0};
    const uint32_t qn = s_qStores.fetch_add(1) + 1;
    if (qn <= 32 || (qn % 500) == 0) {
      uint32_t lr = 0;
      if (const PPCContext *c = GetPPCContext())
        lr = static_cast<uint32_t>(c->lr);
      MCLA_LOG_WARN("F441-QUEUE-STORE #{:05} @ {:08X} = {:08X} lr={:08X}", qn, guestAddr, value,
                    lr);
    }
    return;
  }

  const uint32_t n = s_watchWrites.fetch_add(1) + 1;

  static std::atomic<uint32_t> s_watchStripe[1024] = {};
  if (n <= 64 || (n % 5000) == 0) {
    if (s_watchStripe[(guestAddr >> 4) & 0x3FFu].fetch_add(1) < 4) {
      uint32_t lr = 0;
      if (const PPCContext *c = GetPPCContext())
        lr = static_cast<uint32_t>(c->lr);
      MCLA_LOG_WARN("PAGEWATCH W #{:03} @ {:08X} = {:08X} lr={:08X}", n,
                    guestAddr, value, lr);
    }
  }
}

void PageWatchOnRead(uint32_t guestAddr, uint32_t value) {

  if (guestAddr >= 0x82102AA0u && guestAddr < 0x82118000u) {
    static std::atomic<uint32_t> s_regReads{0};
    const uint32_t rn = s_regReads.fetch_add(1) + 1;
    if (rn <= 24 || (rn % 500) == 0) {
      uint32_t lr = 0;
      if (const PPCContext *c = GetPPCContext())
        lr = static_cast<uint32_t>(c->lr);
      MCLA_LOG_WARN("F440-REGREAD #{:06} @ {:08X} -> {:08X} lr={:08X}", rn, guestAddr, value, lr);
    }
    return;
  }
  static std::atomic<uint32_t> s_watchReads{0};
  const uint32_t n = s_watchReads.fetch_add(1) + 1;
  if (n <= 8) {
    uint32_t lr = 0;
    if (const PPCContext *c = GetPPCContext())
      lr = static_cast<uint32_t>(c->lr);
    MCLA_LOG_WARN("PAGEWATCH R #{:02} @ {:08X} -> {:08X} lr={:08X}", n,
                  guestAddr, value, lr);
  }
}

void CpInstallMmioRouting() {
  mcla::native::SetGpuMmioHandlers(&CpMmioWrite, &CpMmioRead);
  MCLA_LOG_INFO("CP: MMIO routing installed (XGPU window 0x7FC80000)");
}

uint32_t CpDecodeVertexElementsFromWords(const uint32_t *w, uint32_t dwords,
                                         mcla::native::CpVertexElement *out,
                                         uint32_t maxOut) {
  return CpDecodeVertexElementsImpl(w, dwords, out, maxOut);
}

}
