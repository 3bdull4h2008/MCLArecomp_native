#pragma once

#include <xmem_lzx.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "xma_decoder.h"

namespace apu {
namespace audlo {

inline uint16_t LeU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t LeU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t BeU16R(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t GtaOLeafHash(const char* leaf) {
    uint32_t h = 0;
    for (const char* q = leaf; *q; ++q) {
        h = (h + static_cast<uint8_t>(*q)) & 0xFFFFFFFFu;
        h = (h + (h << 10)) & 0xFFFFFFFFu;
        h ^= (h >> 6);
    }
    h = (h + (h << 3)) & 0xFFFFFFFFu;
    h ^= (h >> 11);
    return (h + (h << 15)) & 0xFFFFFFFFu;
}

struct Rpf3Header {
    uint32_t tocSize = 0;
    uint32_t entryCount = 0;
    uint32_t unknown1 = 0;
    uint32_t dataBaseAddress = 0;
    static constexpr uint32_t kHeaderOffset = 0x0000;
    static constexpr uint32_t kTocOffset = 0x0800;
    static constexpr uint32_t kTocRecordBytes = 16;
    static constexpr uint32_t kMagic = 0x52504633u;

    static bool Parse(const uint8_t* archive, size_t size, Rpf3Header* out) {
        if (archive == nullptr || out == nullptr) return false;
        if (size < kTocOffset) return false;
        uint32_t magic = 0;
        for (int i = 0; i < 4; ++i) {
            magic = (magic << 8) | archive[kHeaderOffset + static_cast<size_t>(i)];
        }
        if (magic != kMagic) return false;
        out->tocSize = LeU32(archive + kHeaderOffset + 4);
        out->entryCount = LeU32(archive + kHeaderOffset + 8);
        out->unknown1 = LeU32(archive + kHeaderOffset + 12);
        out->dataBaseAddress = LeU32(archive + kHeaderOffset + 16);
        return true;
    }

    bool toc_in_range(size_t archiveSize) const {
        return static_cast<uint64_t>(kTocOffset) + tocSize <= archiveSize;
    }
};

struct TocRecord {
    uint32_t nameHash = 0;
    uint32_t a = 0;
    uint32_t b = 0;
    uint32_t c = 0;
    bool is_directory = false;

    static TocRecord Parse(const uint8_t* rec) {
        TocRecord r;
        r.nameHash = xma::BeU32(rec + 0);
        r.a = xma::BeU32(rec + 4);
        r.b = xma::BeU32(rec + 8);
        r.c = xma::BeU32(rec + 12);
        r.is_directory = (r.b & 0x80000000u) != 0;
        return r;
    }
    uint32_t uncompressed_size() const { return a; }
    uint32_t file_offset() const { return b; }
    uint32_t index() const { return c & 0x0FFFFFFFu; }
};

class TocDump {
public:
    bool Load(const uint8_t* data, size_t size, uint32_t entryCount) {
        if (data == nullptr) return false;
        if (static_cast<uint64_t>(entryCount) * 16u > size) return false;
        records_.resize(entryCount);
        for (uint32_t i = 0; i < entryCount; ++i) {
            records_[i] = TocRecord::Parse(data + static_cast<size_t>(i) * 16u);
        }
        return true;
    }
    size_t size() const { return records_.size(); }
    const TocRecord& operator[](size_t i) const { return records_[i]; }
    const std::vector<TocRecord>& records() const { return records_; }

    const TocRecord* FindLeaf(uint32_t leafHash, bool* foundDir = nullptr) const {
        for (const TocRecord& r : records_) {
            if (r.nameHash == leafHash) {
                if (foundDir) *foundDir = r.is_directory;
                return &r;
            }
        }
        if (foundDir) *foundDir = false;
        return nullptr;
    }

private:
    std::vector<TocRecord> records_;
};

struct XmaMember {
    uint32_t leafHash = 0;
    uint32_t fileOffset = 0;
    uint32_t storedSize = 0;
    uint32_t uncompressedSize = 0;
    uint32_t index = 0;
    bool storedUncompressed = false;
};

inline bool SelectXmaMembers(const TocDump& toc, const std::vector<uint32_t>& xmaLeafHashes,
                             std::vector<XmaMember>* out, uint32_t archiveSize) {
    if (out == nullptr) return false;
    out->clear();
    for (const TocRecord& r : toc.records()) {
        if (r.is_directory) continue;
        bool wanted = false;
        for (uint32_t h : xmaLeafHashes) {
            if (h == r.nameHash) { wanted = true; break; }
        }
        if (!wanted) continue;
        XmaMember m;
        m.leafHash = r.nameHash;
        m.fileOffset = r.file_offset();
        m.uncompressedSize = r.uncompressed_size();

        if (static_cast<uint64_t>(m.fileOffset) + m.uncompressedSize > archiveSize) continue;

        m.storedSize = m.uncompressedSize;
        m.storedUncompressed = true;
        m.index = r.index();
        out->push_back(m);
    }
    return true;
}

enum class MemberStatus : int { kOk = 0, kNeedsInflate = 1, kOutOfRange = 2, kBadToc = 3 };

inline MemberStatus MemberBytes(const uint8_t* archive, size_t archiveSize,
                                const XmaMember& member, const uint8_t** payload,
                                size_t* payloadSize) {
    if (archive == nullptr || payload == nullptr || payloadSize == nullptr) {
        return MemberStatus::kBadToc;
    }
    if (member.storedUncompressed) {
        const uint64_t end =
            static_cast<uint64_t>(member.fileOffset) + member.uncompressedSize;
        if (end > archiveSize) return MemberStatus::kOutOfRange;
        *payload = archive + member.fileOffset;
        *payloadSize = member.uncompressedSize;
        return MemberStatus::kOk;
    }

    return MemberStatus::kNeedsInflate;
}

inline bool MemberInflate(const uint8_t* src, size_t srcSize, std::vector<uint8_t>& dst,
                           size_t dstSize) {
    if (src == nullptr || dstSize == 0) return false;

    mcla_lzx::Decoder d(17);
    dst.clear();
    return d.decompress(src, srcSize, static_cast<uint32_t>(dstSize), dst);
}

struct XmaFileView {

    static constexpr uint16_t kWavFormatXma1 = 0x000A;
    static constexpr uint16_t kWavFormatXma2 = 0x0165;

    static constexpr uint32_t kXma2FmtChunkBytes = 34;

    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t loopBegin = 0;
    uint16_t loopEnd = 0;
    uint8_t loopCount = 0;
    uint8_t subframeData = 0;
    uint32_t packetBytes = 0;
    uint32_t packetCount = 0;
    const uint8_t* packets = nullptr;

    uint32_t sample_rate_hz() const { return sampleRate; }

    inline bool Parse(const uint8_t* file, size_t size) {
        if (file == nullptr || size < 12) return false;
        if (std::memcmp(file, "RIFF", 4) != 0) return false;
        if (std::memcmp(file + 8, "WAVE", 4) != 0) return false;

        size_t pos = 12;
        bool haveFmt = false;
        while (pos + 8 <= size) {
            char id[5] = {0, 0, 0, 0, 0};
            std::memcpy(id, file + pos, 4);
            const uint32_t chunkBytes = LeU32(file + pos + 4);
            const size_t body = pos + 8;
            if (static_cast<uint64_t>(body) + chunkBytes > size) break;

            if (std::memcmp(id, "fmt ", 4) == 0) {
                if (chunkBytes < 18) return false;
                formatTag = LeU16(file + body + 0);
                channels = LeU16(file + body + 2);
                sampleRate = LeU32(file + body + 4);
                if (formatTag != kWavFormatXma1 && formatTag != kWavFormatXma2) {
                    return false;
                }
                if (formatTag == kWavFormatXma2 && chunkBytes >= kXma2FmtChunkBytes) {
                    loopBegin = LeU16(file + body + 20);
                    loopEnd = LeU16(file + body + 22);
                    loopCount = file[body + 24];
                    subframeData = file[body + 25];

                    const uint32_t fixed = LeU32(file + body + 30);
                    if (fixed != 0) sampleRate = fixed >> 8;
                }
                haveFmt = true;
            } else if (std::memcmp(id, "data", 4) == 0) {
                if (!haveFmt) return false;
                packets = file + body;
                packetBytes = chunkBytes;
            }

            pos = body + chunkBytes + (chunkBytes & 1u);
        }
        if (!haveFmt || packets == nullptr || packetBytes == 0) return false;

        packetCount = packetBytes / xma::kBytesPerPacket;
        return packetCount > 0;
    }
};

inline void SeedContextFromFile(xma::ContextData* data, const XmaFileView& view,
                                uint32_t sampleRateEnum) {
    if (data == nullptr) return;
    std::memset(data, 0, sizeof(*data));
    data->set_input_buffer_0_valid(1);

    const uint32_t pkts =
        (view.packetCount > 4095u) ? 4095u : view.packetCount;
    data->set_input_buffer_0_packet_count(pkts);
    data->set_sample_rate(sampleRateEnum & 0x3u);
    data->set_is_stereo(view.channels >= 2 ? 1u : 0u);

    if (view.loopCount != 0 && view.loopBegin != 0) {
        data->set_loop_count(view.loopCount);
    }
}

}
}
