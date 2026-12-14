#pragma once
#include <intrin.h>
#include <stdint.h>
extern "C" uint64_t mcla_guest_timebase_49875();
#define __rdtsc() mcla_guest_timebase_49875()
