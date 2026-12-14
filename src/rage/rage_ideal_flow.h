#pragma once

#include <cstdint>

namespace mcla::rage {

inline constexpr const char* kTextureOwner = "guest DrawPacket -> texture_decode -> D3D12Backend::BindGuestTextures";
inline constexpr const char* kGeometryOwner = "guest DrawPacket -> vertex_decode/grc_fvf_decode -> DrawDynamicMeshWithPipeline";
inline constexpr const char* kShaderOwner = "guest .fxc -> TranslateShaderPinned -> pipeline_cache -> PSO";
inline constexpr const char* kAudioOwner = "guest XMA -> xma framing -> (no bitstream backend) -> true silence";
inline constexpr const char* kNativeRageRole = "offline forensics only: parse + census, never resident on boot path";

}
