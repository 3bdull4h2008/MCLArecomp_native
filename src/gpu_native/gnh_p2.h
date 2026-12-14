#pragma once
#include <cstdint>

namespace mcla::native { struct DrawCapturedCommand; }

namespace mcla::gnh {

enum class Mode : uint32_t { kPm4 = 0, kNative = 1, kBoth = 2 };
Mode GetMode();

bool Pm4BridgeDraw(const mcla::native::DrawCapturedCommand &dc);
bool Pm4SubmitsDraws();

bool TempProducerOn();
void ProdTime(int which, long long ticks);

int FillNativeImmVertexRange(uint32_t seq, uint32_t base, uint8_t *dst, uint32_t len,
                             uint32_t &hitOff, uint32_t &hitLen);

void OnResolve(uint32_t dev, uint32_t flags, uint32_t rectVa, uint32_t destPointVa);

float LastGuestZClear();

}
