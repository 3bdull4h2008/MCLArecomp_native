#pragma once

#include <cstdint>

namespace mcla::kernel::netport
{

uint32_t LastError();
void SetLastError(uint32_t error);

inline constexpr const char* kRealMarker = "NETPORT-REAL";
inline constexpr const char* kRefuseMarker = "NETPORT-REFUSE";

}
