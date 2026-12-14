#pragma once

#include <cstdint>
#include "app.h"

namespace mcla::gpu {

struct GpuHooks {
    void (*onGpuKick)(mcla::native::PPCContext&) = nullptr;
    void (*onDrawCall)(mcla::native::PPCContext&) = nullptr;
};

void NotifyGpuSubmit(mcla::native::PPCContext& ctx, uint8_t* base);

void InstallGpuHooks(mcla::App::FunctionDispatcher* dispatcher, const GpuHooks& hooks);

}
