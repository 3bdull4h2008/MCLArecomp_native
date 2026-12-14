#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace mcla::native {

constexpr uint32_t kTraceMagic = 0x414C434D;

constexpr uint32_t kTraceVersion = 2;

#pragma pack(push, 1)

struct TraceHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t headerSize;
    uint32_t packetSize;
    uint32_t packetCount;
    uint32_t reserved;
    uint64_t buildHash;
    uint64_t startTimestamp;
};

struct VertexStreamDesc {
    uint32_t guestAddress;
    uint32_t stride;
    uint32_t offset;
    uint32_t format;
};

struct GrcFvfDesc {
    uint32_t fvfMask;
    uint8_t fvfSize;
    uint8_t flags;
    uint8_t dynamicOrder;
    uint8_t channelCount;
    uint64_t types;
};

struct DrawPacket {

    uint64_t frameIndex;
    uint32_t sequenceNum;
    uint32_t drawInFrame;
    uint64_t cpuTimestamp;

    uint32_t primType;

    uint32_t indexType;
    uint32_t startIndex;
    uint32_t indexCount;
    int32_t  baseVertex;
    uint32_t drawFlags;

    uint32_t colorTargets[4];

    uint32_t depthTarget;

    uint32_t viewportTL;
    uint32_t viewportBR;
    uint32_t scissorTL;
    uint32_t scissorBR;

    uint32_t paClipCntl;
    uint32_t paSuScModeCntl;
    uint32_t paClVteCntl;

    uint32_t sqVsProgram;
    uint32_t sqPsProgram;

    uint32_t sqVsConst;
    uint32_t sqPsConst;

    uint32_t vertexStreamCount;
    VertexStreamDesc vertexStreams[16];
    uint32_t indexBufferAddress;
    uint32_t indexBufferSize;

    uint32_t textureCount;
    uint32_t textureDescriptors[16];

    uint8_t textureDescriptorBytes[16][24];
    uint32_t texturePoolVa[16];

    uint64_t stateHash;
    uint32_t isValid;
    uint32_t validationFlags;

    GrcFvfDesc grcFvf;
    uint32_t hasGrcFvf;
};

#pragma pack(pop)

static_assert(std::is_standard_layout_v<TraceHeader>);
static_assert(std::is_trivial_v<TraceHeader>);
static_assert(std::is_standard_layout_v<DrawPacket>);
static_assert(std::is_trivial_v<DrawPacket>);

}
