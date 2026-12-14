#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <thread>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <tuple>
#include <vector>

namespace apu {
namespace xma {

inline constexpr uint32_t kBytesPerPacket = 2048;
inline constexpr uint32_t kBitsPerPacket = 16384;
inline constexpr uint32_t kBitsPerHeader = 33;
inline constexpr uint32_t kBytesPerSample = 2;
inline constexpr uint32_t kSamplesPerFrame = 512;
inline constexpr uint32_t kSamplesPerSubframe = 128;
inline constexpr uint32_t kBytesPerFrameChannel =
    kSamplesPerFrame * kBytesPerSample;
inline constexpr uint32_t kBytesPerSubframeChannel =
    kSamplesPerSubframe * kBytesPerSample;
inline constexpr uint32_t kMaxFrameLength = 0x7FFF;

inline uint16_t BeU16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t BeU32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline void StoreBeU32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

class BitReader {
public:
    BitReader() = default;
    BitReader(const uint8_t* data, size_t sizeBytes, size_t offsetBits = 0)
        : data_(data), sizeBits_(sizeBytes * 8), offset_(offsetBits) {}

    size_t offset_bits() const { return offset_; }
    size_t size_bits() const { return sizeBits_; }
    size_t bits_remaining() const { return offset_ < sizeBits_ ? sizeBits_ - offset_ : 0; }
    void set_offset(size_t bits) { offset_ = bits; }
    const uint8_t* data() const { return data_; }

    bool peek(uint32_t count, uint32_t* out) const {
        if (count > 32 || count > bits_remaining()) return false;
        uint32_t v = 0;
        size_t o = offset_;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t bit = o + i;
            const uint32_t byteIdx = static_cast<uint32_t>(bit >> 3);
            const uint32_t bitIdx = 7u - static_cast<uint32_t>(bit & 7u);
            if (byteIdx >= (sizeBits_ >> 3)) return false;
            v = (v << 1) | ((data_[byteIdx] >> bitIdx) & 1u);
        }
        *out = v;
        return true;
    }

    bool read(uint32_t count, uint32_t* out) {
        if (!peek(count, out)) return false;
        offset_ += count;
        return true;
    }

    bool advance(uint32_t count) {
        if (count > bits_remaining()) {
            offset_ = sizeBits_;
            return false;
        }
        offset_ += count;
        return true;
    }

    uint32_t copy_bits(uint8_t* dst, uint32_t count) const {
        const uint32_t pad = static_cast<uint32_t>(offset_ & 7u);
        const uint32_t needed = (pad + count + 7u) / 8u;
        std::memset(dst, 0, needed);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t bit = offset_ + i;
            const uint32_t byteIdx = static_cast<uint32_t>(bit >> 3);
            const uint32_t shift = 7u - static_cast<uint32_t>(bit & 7u);
            if (byteIdx >= (sizeBits_ >> 3)) break;
            if ((data_[byteIdx] >> shift) & 1u) {
                const uint32_t dstBit = pad + i;
                dst[dstBit >> 3] |= static_cast<uint8_t>(0x80u >> (dstBit & 7u));
            }
        }
        return pad;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t sizeBits_ = 0;
    size_t offset_ = 0;
};

inline uint32_t PacketFrameCount(const uint8_t* packet) {
    return static_cast<uint32_t>(packet[0] >> 2);
}

inline uint32_t PacketFrameOffset(const uint8_t* packet) {
    const uint32_t v = (static_cast<uint32_t>(packet[0] & 0x3u) << 13) |
                       (static_cast<uint32_t>(packet[1]) << 5) |
                       (static_cast<uint32_t>(packet[2]) >> 3);
    return v + 32;
}

inline uint32_t PacketMetadata(const uint8_t* packet) {
    return static_cast<uint32_t>(packet[2] & 0x7u);
}

inline uint32_t PacketSkipCount(const uint8_t* packet) {
    return static_cast<uint32_t>(packet[3]);
}

struct ContextData {
    uint32_t d[16] = {};

    static constexpr size_t kSizeBytes = 64;

    void load(const uint8_t* guest) {
        for (size_t i = 0; i < 16; ++i) d[i] = BeU32(guest + i * 4);
    }
    void store(uint8_t* guest) const {
        for (size_t i = 0; i < 16; ++i) StoreBeU32(guest + i * 4, d[i]);
    }

    uint32_t input_buffer_0_packet_count() const { return d[0] & 0xFFFu; }
    void set_input_buffer_0_packet_count(uint32_t v) { d[0] = (d[0] & ~0xFFFu) | (v & 0xFFFu); }
    uint32_t loop_count() const { return (d[0] >> 12) & 0xFFu; }
    void set_loop_count(uint32_t v) { d[0] = (d[0] & ~(0xFFu << 12)) | ((v & 0xFFu) << 12); }
    uint32_t input_buffer_0_valid() const { return (d[0] >> 20) & 1u; }
    void set_input_buffer_0_valid(uint32_t v) { d[0] = (d[0] & ~(1u << 20)) | ((v & 1u) << 20); }
    uint32_t input_buffer_1_valid() const { return (d[0] >> 21) & 1u; }
    void set_input_buffer_1_valid(uint32_t v) { d[0] = (d[0] & ~(1u << 21)) | ((v & 1u) << 21); }
    uint32_t output_buffer_block_count() const { return (d[0] >> 22) & 0x1Fu; }
    void set_output_buffer_block_count(uint32_t v) {
        d[0] = (d[0] & ~(0x1Fu << 22)) | ((v & 0x1Fu) << 22);
    }
    uint32_t output_buffer_write_offset() const { return (d[0] >> 27) & 0x1Fu; }
    void set_output_buffer_write_offset(uint32_t v) { d[0] = (d[0] & ~(0x1Fu << 27)) | ((v & 0x1Fu) << 27); }

    uint32_t input_buffer_1_packet_count() const { return d[1] & 0xFFFu; }
    void set_input_buffer_1_packet_count(uint32_t v) { d[1] = (d[1] & ~0xFFFu) | (v & 0xFFFu); }
    uint32_t loop_subframe_start() const { return (d[1] >> 12) & 0x3u; }
    void set_loop_subframe_start(uint32_t v) { d[1] = (d[1] & ~(0x3u << 12)) | ((v & 0x3u) << 12); }
    uint32_t loop_subframe_end() const { return (d[1] >> 14) & 0x7u; }
    void set_loop_subframe_end(uint32_t v) { d[1] = (d[1] & ~(0x7u << 14)) | ((v & 0x7u) << 14); }
    uint32_t loop_subframe_skip() const { return (d[1] >> 17) & 0x7u; }
    void set_loop_subframe_skip(uint32_t v) { d[1] = (d[1] & ~(0x7u << 17)) | ((v & 0x7u) << 17); }
    uint32_t subframe_decode_count() const { return (d[1] >> 20) & 0xFu; }
    void set_subframe_decode_count(uint32_t v) { d[1] = (d[1] & ~(0xFu << 20)) | ((v & 0xFu) << 20); }
    uint32_t subframe_skip_count() const { return (d[1] >> 24) & 0x7u; }
    void set_subframe_skip_count(uint32_t v) { d[1] = (d[1] & ~(0x7u << 24)) | ((v & 0x7u) << 24); }
    uint32_t sample_rate() const { return (d[1] >> 27) & 0x3u; }
    void set_sample_rate(uint32_t v) { d[1] = (d[1] & ~(0x3u << 27)) | ((v & 0x3u) << 27); }
    uint32_t is_stereo() const { return (d[1] >> 29) & 1u; }
    void set_is_stereo(uint32_t v) { d[1] = (d[1] & ~(1u << 29)) | ((v & 1u) << 29); }
    uint32_t output_buffer_valid() const { return (d[1] >> 31) & 1u; }
    void set_output_buffer_valid(uint32_t v) { d[1] = (d[1] & ~(1u << 31)) | ((v & 1u) << 31); }

    uint32_t input_buffer_read_offset() const { return d[2] & 0x3FFFFFFu; }
    void set_input_buffer_read_offset(uint32_t v) { d[2] = (d[2] & ~0x3FFFFFFu) | (v & 0x3FFFFFFu); }

    uint32_t loop_start() const { return d[3] & 0x3FFFFFFu; }
    void set_loop_start(uint32_t v) { d[3] = (d[3] & ~0x3FFFFFFu) | (v & 0x3FFFFFFu); }

    uint32_t loop_end() const { return d[4] & 0x3FFFFFFu; }
    void set_loop_end(uint32_t v) { d[4] = (d[4] & ~0x3FFFFFFu) | (v & 0x3FFFFFFu); }
    uint32_t packet_metadata() const { return (d[4] >> 26) & 0x1Fu; }
    uint32_t current_buffer() const { return (d[4] >> 31) & 1u; }
    void set_current_buffer(uint32_t v) { d[4] = (d[4] & ~(1u << 31)) | ((v & 1u) << 31); }

    uint32_t input_buffer_0_ptr() const { return d[5]; }
    void set_input_buffer_0_ptr(uint32_t v) { d[5] = v; }
    uint32_t input_buffer_1_ptr() const { return d[6]; }
    void set_input_buffer_1_ptr(uint32_t v) { d[6] = v; }
    uint32_t output_buffer_ptr() const { return d[7]; }
    void set_output_buffer_ptr(uint32_t v) { d[7] = v; }
    uint32_t work_buffer_ptr() const { return d[8]; }
    void set_work_buffer_ptr(uint32_t v) { d[8] = v; }

    uint32_t output_buffer_read_offset() const { return d[9] & 0x1Fu; }
    void set_output_buffer_read_offset(uint32_t v) { d[9] = (d[9] & ~0x1Fu) | (v & 0x1Fu); }
    uint32_t stop_when_done() const { return (d[9] >> 30) & 1u; }
    uint32_t interrupt_when_done() const { return (d[9] >> 31) & 1u; }

    uint32_t sample_rate_hz() const { return SampleRateHz(sample_rate()); }
    static uint32_t SampleRateHz(uint32_t id) {
        switch (id) {
            case 0: return 24000;
            case 1: return 32000;
            case 2: return 44100;
            case 3: return 48000;
            default: return 0;
        }
    }
};
static_assert(sizeof(ContextData) <= 64, "ContextData must not exceed the 64-byte guest struct");

inline int FramePacketNumber(size_t sizeBytes, uint64_t bitOffset) {
    const uint64_t sizeBits = static_cast<uint64_t>(sizeBytes) * 8;
    if (bitOffset >= sizeBits) return -1;
    return static_cast<int>((bitOffset >> 3) / kBytesPerPacket);
}

inline std::tuple<int, int> FrameNumber(const uint8_t* block, size_t sizeBytes,
                                        uint32_t bitOffset) {
    const int packetIdx = FramePacketNumber(sizeBytes, bitOffset);
    if (packetIdx < 0 ||
        (static_cast<size_t>(packetIdx) + 1) * kBytesPerPacket > sizeBytes) {
        return {packetIdx, -2};
    }
    if (bitOffset == 0) return {packetIdx, -1};

    const uint8_t* packet = block + static_cast<size_t>(packetIdx) * kBytesPerPacket;
    const uint32_t firstFrameOffset = PacketFrameOffset(packet);
    BitReader stream(block, sizeBytes, static_cast<size_t>(packetIdx) * kBitsPerPacket +
                                              firstFrameOffset);

    int frameIdx = 0;
    while (true) {
        if (stream.bits_remaining() < 15) break;
        if (stream.offset_bits() == bitOffset) break;
        uint32_t len = 0;
        if (!stream.read(15, &len)) break;
        if ((len - 15) > stream.bits_remaining()) break;
        if (len == 0x7FFFu) break;
        if (!stream.advance(len - 16u)) break;
        uint32_t more = 0;
        if (!stream.read(1, &more)) break;
        if (more == 0) break;
        ++frameIdx;
    }
    return {packetIdx, frameIdx};
}

inline std::tuple<int, bool> PacketFrameCountAndSplit(const uint8_t* packet) {
    const uint32_t firstFrameOffset = PacketFrameOffset(packet);

    if (firstFrameOffset > kBitsPerPacket - kBitsPerHeader) return {0, false};

    BitReader stream(packet, kBytesPerPacket, firstFrameOffset);
    int count = 0;
    while (true) {
        ++count;
        if (stream.bits_remaining() < 15) return {count, true};
        uint32_t len = 0;
        if (!stream.read(15, &len)) return {count, true};
        if ((len - 15) > stream.bits_remaining()) return {count, true};
        if (len == 0x7FFFu) return {count, true};
        if (!stream.advance(len - 16u)) return {count, true};
        uint32_t more = 0;
        if (!stream.read(1, &more)) return {count, true};
        if (more == 0) return {count, false};
    }
}

inline uint32_t NextFrame(const uint8_t* block, size_t sizeBytes, uint32_t bitOffset) {
    const int packetIdx = FramePacketNumber(sizeBytes, bitOffset);
    BitReader stream(block, sizeBytes, bitOffset);

    if (stream.bits_remaining() < 15) return 0;
    uint32_t len = 0;
    if (!stream.read(15, &len)) return 0;
    if ((len - 15) > stream.bits_remaining()) return 0;
    if (len >= kMaxFrameLength) return 0;

    if (!stream.advance(len - 16u)) return 0;
    uint32_t more = 0;
    if (!stream.read(1, &more)) return 0;
    if (more == 0) return 0;

    const uint32_t next = bitOffset + len;
    if (packetIdx < FramePacketNumber(sizeBytes, next)) return 0;
    return next;
}

inline bool ValidFrameOffset(const uint8_t* block, size_t sizeBytes,
                             uint32_t frameOffsetBits) {
    const int packetNum = FramePacketNumber(sizeBytes, frameOffsetBits);
    if (packetNum < 0) return false;

    const uint8_t* packet = block + static_cast<size_t>(packetNum) * kBytesPerPacket;
    const uint32_t relativeOffsetBits = frameOffsetBits % kBitsPerPacket;
    const uint32_t firstFrameOffset = PacketFrameOffset(packet);
    if (firstFrameOffset > kBitsPerPacket) return false;

    BitReader stream(packet, kBytesPerPacket, firstFrameOffset);
    while (true) {
        if (stream.offset_bits() == relativeOffsetBits) return true;
        if (stream.bits_remaining() < 15) return false;
        uint32_t size = 0;
        if (!stream.read(15, &size)) return false;
        if ((size - 15) > stream.bits_remaining()) return false;
        if (size == 0x7FFFu) return false;
        if (!stream.advance(size - 16u)) return false;
        uint32_t more = 0;
        if (!stream.read(1, &more)) return false;
        if (more == 0) return false;
    }
}

using FrameDecoderFn = int (*)(void* user, uint32_t contextId, const uint8_t* frame, size_t frameBytes,
                               uint32_t sampleRateHz, uint32_t channels, float* out,
                               size_t outSampleCapacity);

enum class WorkStatus : int {
    kOk = 0,
    kNoWork = 1,
    kNoBackend = 2,
    kNoOutputBuffer = 3,
    kNoInput = 4,
    kFramingError = 5,
    kDecodeError = 6,
};

class Context {
public:
    static constexpr uint32_t kStateBytes = 64;

    void setup(uint32_t id, uint8_t* guestPtr, uint32_t guestVa) {
        id_ = id;
        guestPtr_ = guestPtr;
        guestVa_ = guestVa;
        std::memset(scratch_.data(), 0, sizeof(scratch_));
        std::memset(pcm_.data(), 0, sizeof(pcm_));
        reset_split();
    }

    uint32_t id() const { return id_; }
    uint32_t guest_va() const { return guestVa_; }
    uint8_t* guest_ptr() const { return guestPtr_; }
    bool is_allocated() const { return allocated_; }
    bool is_enabled() const { return enabled_; }
    void set_allocated(bool v) { allocated_ = v; }
    void set_enabled(bool v) { enabled_ = v; }

    std::mutex& mutex() { return lock_; }

    ContextData read() const {
        ContextData c;
        if (guestPtr_) c.load(guestPtr_);
        return c;
    }
    void write(const ContextData& c) const {
        if (guestPtr_) c.store(guestPtr_);
    }

    void Clear() {
        if (!guestPtr_) return;
        ContextData c;
        c.load(guestPtr_);
        c.set_input_buffer_0_valid(0);
        c.set_input_buffer_1_valid(0);
        c.set_output_buffer_valid(0);
        c.set_output_buffer_read_offset(0);
        c.set_output_buffer_write_offset(0);
        c.store(guestPtr_);
    }

    void Release() {
        if (guestPtr_) std::memset(guestPtr_, 0, kStateBytes);
        reset_split();
    }

    bool Block(bool poll) {
        if (!lock_.try_lock()) {
            if (poll) return false;
            lock_.lock();
        }
        lock_.unlock();
        return true;
    }

    void reset_split() {
        packetsSkip_ = 0;
        splitFrameLen_ = 0;
        splitFrameLenPartial_ = 0;
        splitFramePaddingStart_ = 0;
    }

    WorkStatus Work(FrameDecoderFn backend, void* backendUser, uint8_t* guestMemoryBase,
                    std::atomic<uint32_t>* framesDecoded) {
        if (backend == nullptr) return WorkStatus::kNoBackend;

        std::lock_guard<std::mutex> guard(lock_);
        if (!allocated_ || !enabled_) return WorkStatus::kNoWork;
        set_enabled(false);
        if (!guestPtr_ || guestMemoryBase == nullptr) return WorkStatus::kFramingError;

        ContextData data;
        data.load(guestPtr_);
        const ContextData initialData = data;

        if (!data.output_buffer_valid()) return WorkStatus::kNoOutputBuffer;
        if (!data.input_buffer_0_valid() && !data.input_buffer_1_valid()) {
            data.set_output_buffer_valid(0);
            StoreContextMergedAtomic(data, initialData, guestPtr_);
            return WorkStatus::kNoInput;
        }

        const uint32_t in0va = data.input_buffer_0_valid() ? data.input_buffer_0_ptr() : 0;
        const uint32_t in1va = data.input_buffer_1_valid() ? data.input_buffer_1_ptr() : 0;
        const uint8_t* in0 = in0va ? guestMemoryBase + in0va : nullptr;
        const uint8_t* in1 = in1va ? guestMemoryBase + in1va : nullptr;
        const uint8_t* currentInput = data.current_buffer() ? in1 : in0;

        const size_t size0 =
            static_cast<size_t>(data.input_buffer_0_packet_count()) * kBytesPerPacket;
        const size_t size1 =
            static_cast<size_t>(data.input_buffer_1_packet_count()) * kBytesPerPacket;
        const size_t currentSize = data.current_buffer() ? size1 : size0;
        if (currentInput == nullptr || currentSize == 0) return WorkStatus::kNoInput;
        const size_t currentPacketCount = currentSize / kBytesPerPacket;

        const uint32_t outva = data.output_buffer_ptr();
        if (outva == 0) return WorkStatus::kNoOutputBuffer;
        uint8_t* outBase = guestMemoryBase + outva;
        const size_t outCapacity =
            static_cast<size_t>(data.output_buffer_block_count()) * kBytesPerSubframeChannel;
        if (outCapacity == 0) return WorkStatus::kNoOutputBuffer;
        size_t outRead = static_cast<size_t>(data.output_buffer_read_offset()) *
                         kBytesPerSubframeChannel;
        size_t outWrite = static_cast<size_t>(data.output_buffer_write_offset()) *
                          kBytesPerSubframeChannel;
        if (outRead > outCapacity || outWrite > outCapacity) return WorkStatus::kFramingError;

        size_t outRemaining = outWrite - outRead;
        if (outRemaining == 0) {
            outRemaining = outCapacity;
        } else if (outWrite < outRead) {
            outRemaining = outCapacity - outRead + outWrite;
        }
        const size_t frameBytes = kBytesPerFrameChannel << data.is_stereo();
        outRemaining -= outRemaining % frameBytes;

        const uint32_t channels = data.is_stereo() ? 2u : 1u;
        WorkStatus result = WorkStatus::kOk;

        while (outRemaining > 0) {
            if (!data.input_buffer_0_valid() && !data.input_buffer_1_valid()) break;

            const uint32_t preDecodeOffset = data.input_buffer_read_offset();
            const uint32_t preSplitLen = splitFrameLen_;
            const uint32_t preBuf = data.current_buffer();
            const uint32_t preValid0 = data.input_buffer_0_valid();
            const uint32_t preValid1 = data.input_buffer_1_valid();

            const bool reuseInputBuffer = TrySetupNextLoop(&data, false);

            int packetIdx = 0;
            int frameIdx = 0;
            int frameCount = 0;
            bool frameLastSplit = false;
            const uint8_t* packet = nullptr;

            if (splitFrameLen_ != 0) {

                packetIdx = FramePacketNumber(currentSize, data.input_buffer_read_offset());
                if (packetIdx < 0) {
                    result = WorkStatus::kFramingError;
                    break;
                }
                packet = currentInput + static_cast<size_t>(packetIdx) * kBytesPerPacket;
                std::tie(frameCount, frameLastSplit) = PacketFrameCountAndSplit(packet);
                frameIdx = -1;

                BitReader stream(currentInput,
                                 static_cast<size_t>(packetIdx + 1) * kBytesPerPacket,
                                 static_cast<size_t>(packetIdx) * kBitsPerPacket + 32);

                if (splitFrameLen_ > kMaxFrameLength) {

                    const size_t at = stream.offset_bits();
                    stream.copy_bits(scratch_.data() + 1 +
                                         ((splitFrameLenPartial_ + splitFramePaddingStart_) / 8),
                                     15u - splitFrameLenPartial_);
                    stream.set_offset(at);
                    BitReader slen(scratch_.data() + 1, 15u + splitFramePaddingStart_);
                    slen.set_offset(splitFramePaddingStart_);
                    uint32_t nextLen = 0;
                    if (!slen.read(15, &nextLen)) {
                        result = WorkStatus::kFramingError;
                        break;
                    }
                    splitFrameLen_ = nextLen;
                }
                (void)frameCount;
                (void)frameLastSplit;
                stream.copy_bits(
                    scratch_.data() + 1 + ((splitFrameLenPartial_ + splitFramePaddingStart_) / 8),
                    splitFrameLen_ - splitFrameLenPartial_);
            } else {
                if (data.input_buffer_read_offset() % kBitsPerPacket == 0) {

                    const int packetNumber =
                        FramePacketNumber(currentSize, data.input_buffer_read_offset());
                    if (packetNumber < 0) {
                        result = WorkStatus::kFramingError;
                        break;
                    }
                    const uint32_t snap =
                        PacketFrameOffset(currentInput +
                                          static_cast<size_t>(packetNumber) * kBytesPerPacket) +
                        data.input_buffer_read_offset();
                    data.set_input_buffer_read_offset(snap);
                }

                if (!ValidFrameOffset(currentInput, currentSize,
                                      data.input_buffer_read_offset())) {

                    SwapInputBuffer(&data);
                    result = WorkStatus::kFramingError;
                    break;
                }

                std::tie(packetIdx, frameIdx) =
                    FrameNumber(currentInput, currentSize, data.input_buffer_read_offset());
                if (packetIdx < 0 || frameIdx < 0) {
                    result = WorkStatus::kFramingError;
                    break;
                }
                packet = currentInput + static_cast<size_t>(packetIdx) * kBytesPerPacket;
                std::tie(frameCount, frameLastSplit) = PacketFrameCountAndSplit(packet);

                BitReader stream(currentInput,
                                 static_cast<size_t>(packetIdx + 1) * kBytesPerPacket,
                                 data.input_buffer_read_offset());
                splitFrameLenPartial_ = static_cast<uint32_t>(stream.bits_remaining());
                splitFrameLen_ = 0;
                if (splitFrameLenPartial_ >= 15) {
                    uint32_t len = 0;
                    if (!stream.peek(15, &len)) {
                        result = WorkStatus::kFramingError;
                        break;
                    }
                    splitFrameLen_ = len;
                } else {
                    splitFrameLen_ = kMaxFrameLength + 1;
                }

                std::memset(scratch_.data(), 0, sizeof(scratch_));
                splitFramePaddingStart_ = stream.copy_bits(
                    scratch_.data() + 1, (std::min)(splitFrameLen_, splitFrameLenPartial_));

                const bool frameIsSplit = frameLastSplit && (frameIdx >= frameCount - 1);
                if (frameIsSplit) {

                    int skip = static_cast<int>(PacketSkipCount(packet)) + 1;
                    while (skip-- > 0) {
                        ++packetIdx;
                        if (packetIdx >= static_cast<int>(currentPacketCount)) {
                            if (!reuseInputBuffer && !TrySetupNextLoop(&data, true)) {
                                SwapInputBuffer(&data);
                            }
                            StoreContextMergedAtomic(data, initialData, guestPtr_);
                            return WorkStatus::kOk;
                        }
                        packet += kBytesPerPacket;
                    }
                    data.set_input_buffer_read_offset(
                        static_cast<uint32_t>(packetIdx) * kBitsPerPacket);
                    if (preSplitLen == 0 && splitFrameLen_ == 0 &&
                        data.input_buffer_read_offset() == preDecodeOffset &&
                        data.current_buffer() == preBuf &&
                        data.input_buffer_0_valid() == preValid0 &&
                        data.input_buffer_1_valid() == preValid1) {
                        break;
                    }
                    continue;
                }
            }

            const size_t frameTotalBits = splitFramePaddingStart_ + splitFrameLen_;
            const size_t packetBytes = 1u + ((frameTotalBits + 7u) / 8u);
            const size_t paddingEnd = packetBytes * 8u - (8u + frameTotalBits);
            scratch_[0] = static_cast<uint8_t>(((splitFramePaddingStart_ & 7u) << 5) |
                                                ((paddingEnd & 7u) << 2));
            reset_split();

            const int rc = backend(backendUser, id_, scratch_.data(), packetBytes,
                                   data.sample_rate_hz(), channels, pcm_.data(),
                                   kSamplesPerFrame * 2);
            if (rc != 0) {
                result = WorkStatus::kDecodeError;
                break;
            }

            const size_t pcmBytes = frameBytes;
            const size_t bytesPerSample = 2u * channels;
            if (outWrite + pcmBytes <= outCapacity) {
                WritePcmBe(outBase + outWrite, pcm_.data(), channels);
            } else {

                const size_t first = outCapacity - outWrite;
                WritePcmBe(outBase + outWrite, pcm_.data(), channels,
                           first / bytesPerSample);
                WritePcmBe(outBase, pcm_.data(), channels,
                           (pcmBytes - first) / bytesPerSample, first / bytesPerSample);
            }
            outWrite = (outWrite + pcmBytes) % outCapacity;
            outRemaining -= pcmBytes;
            data.set_output_buffer_write_offset(
                static_cast<uint32_t>(outWrite / kBytesPerSubframeChannel));
            if (framesDecoded) framesDecoded->fetch_add(1, std::memory_order_relaxed);

            uint32_t offset = NextFrame(currentInput, currentSize,
                                        data.input_buffer_read_offset());
            if (frameIdx + 1 >= frameCount) {
                int skip = static_cast<int>(PacketSkipCount(packet)) + 1;
                bool done = false;
                while (skip-- > 0) {
                    ++packetIdx;
                    if (packetIdx >= static_cast<int>(currentPacketCount)) {
                        if (!reuseInputBuffer && !TrySetupNextLoop(&data, true)) {
                            SwapInputBuffer(&data);
                        }
                        done = true;
                        break;
                    }
                    packet += kBytesPerPacket;
                }
                if (done) break;
                offset = PacketFrameOffset(packet) +
                         static_cast<uint32_t>(packetIdx) * kBitsPerPacket;
            }
            if (offset == 0 || frameIdx == -1) {
                if (packetIdx >= static_cast<int>(currentPacketCount)) {
                    if (!reuseInputBuffer && !TrySetupNextLoop(&data, true)) {
                        SwapInputBuffer(&data);
                    }
                    break;
                }
                offset = PacketFrameOffset(packet) +
                         static_cast<uint32_t>(packetIdx) * kBitsPerPacket;
            }
            data.set_input_buffer_read_offset(offset);
            if (preSplitLen == 0 && splitFrameLen_ == 0 &&
                data.input_buffer_read_offset() == preDecodeOffset &&
                data.current_buffer() == preBuf &&
                data.input_buffer_0_valid() == preValid0 &&
                data.input_buffer_1_valid() == preValid1) {
                break;
            }
        }

        if (outWrite == static_cast<size_t>(data.output_buffer_read_offset()) *
                            kBytesPerSubframeChannel) {
            data.set_output_buffer_valid(0);
        }
        StoreContextMergedAtomic(data, initialData, guestPtr_);
        return result;
    }

private:

    static void StoreContextMergedAtomic(const ContextData& data,
                                         const ContextData& initialData,
                                         uint8_t* guestPtr) {
        constexpr int kWords = 16;
        auto* words = reinterpret_cast<uint32_t*>(guestPtr);

        auto merge = [&](ContextData& fresh) {

            fresh.set_loop_count(data.loop_count());
            fresh.set_output_buffer_write_offset(data.output_buffer_write_offset());
            if (initialData.input_buffer_0_valid() && !data.input_buffer_0_valid()) {
                fresh.set_input_buffer_0_valid(0);
            }
            if (initialData.input_buffer_1_valid() && !data.input_buffer_1_valid()) {
                fresh.set_input_buffer_1_valid(0);
            }

            if (initialData.output_buffer_valid() && !data.output_buffer_valid()) {
                fresh.set_output_buffer_valid(0);
            }

            fresh.set_input_buffer_read_offset(data.input_buffer_read_offset());
            fresh.set_current_buffer(data.current_buffer());

        };

        for (int attempt = 0; attempt < 16; ++attempt) {
            uint32_t beforeRaw[kWords];
            ContextData fresh;
            for (int i = 0; i < kWords; ++i) {
                beforeRaw[i] = std::atomic_ref<uint32_t>(words[i]).load(std::memory_order_acquire);
                fresh.d[i] = BeU32(reinterpret_cast<const uint8_t*>(&beforeRaw[i]));
            }
            merge(fresh);
            uint32_t afterRaw[kWords];
            for (int i = 0; i < kWords; ++i) {
                StoreBeU32(reinterpret_cast<uint8_t*>(&afterRaw[i]), fresh.d[i]);
            }
            bool stored = true;
            for (int i = 0; i < kWords; ++i) {
                if (afterRaw[i] == beforeRaw[i]) continue;
                uint32_t expected = beforeRaw[i];
                if (!std::atomic_ref<uint32_t>(words[i]).compare_exchange_strong(
                        expected, afterRaw[i],
                        std::memory_order_seq_cst, std::memory_order_relaxed)) {
                    stored = false;
                }
            }
            if (stored) return;
        }

        ContextData fresh;
        fresh.load(guestPtr);
        merge(fresh);
        fresh.store(guestPtr);
    }

    static void SwapInputBuffer(ContextData* d) {
        if (d->current_buffer() == 0) {
            d->set_input_buffer_0_valid(0);
        } else {
            d->set_input_buffer_1_valid(0);
        }
        d->set_current_buffer(d->current_buffer() ^ 1u);
        d->set_input_buffer_read_offset(0);
    }

    static bool TrySetupNextLoop(ContextData* d, bool ignoreInputBufferOffset) {
        if (d->loop_count() > 0 && d->loop_start() < d->loop_end() &&
            (ignoreInputBufferOffset ||
             d->input_buffer_read_offset() >= d->loop_end())) {
            d->set_input_buffer_read_offset(d->loop_start());
            if (d->loop_count() < 255) d->set_loop_count(d->loop_count() - 1);
            return true;
        }
        return false;
    }

    static void WritePcmBe(uint8_t* dst, const float* pcm, uint32_t channels,
                           size_t sampleCount = kSamplesPerFrame,
                           size_t sampleOffset = 0) {
        constexpr float kScale = 32767.0f;
        for (size_t i = 0; i < sampleCount; ++i) {
            for (uint32_t c = 0; c < channels; ++c) {
                float v = pcm[(sampleOffset + i) * channels + c] * kScale;
                if (v > 32767.0f) v = 32767.0f;
                if (v < -32768.0f) v = -32768.0f;
                const auto s = static_cast<int16_t>(v);
                dst[0] = static_cast<uint8_t>((static_cast<uint16_t>(s) >> 8) & 0xFFu);
                dst[1] = static_cast<uint8_t>(static_cast<uint16_t>(s) & 0xFFu);
                dst += 2;
            }
        }
    }

    uint32_t id_ = 0;
    uint32_t guestVa_ = 0;
    uint8_t* guestPtr_ = nullptr;
    std::mutex lock_;
    bool allocated_ = false;
    bool enabled_ = false;

    std::array<uint8_t, 1 + 4096> scratch_{};
    std::array<float, kSamplesPerFrame * 2> pcm_{};
    uint32_t packetsSkip_ = 0;
    uint32_t splitFrameLen_ = 0;
    uint32_t splitFrameLenPartial_ = 0;
    uint8_t splitFramePaddingStart_ = 0;
};

class Decoder {
public:

    static constexpr uint32_t kContextCount = 320;
    static constexpr uint32_t kContextStride = 64;
    static constexpr uint32_t kApertureBase = 0x7FEA0000u;
    static constexpr uint32_t kRegisterCount = 0x1000u;

    void Setup(uint8_t* guestMemoryBase, uint8_t* contextDataHost, uint32_t contextDataVa,
               bool mirrorLegacyAperture = false) {
        base_ = guestMemoryBase;
        dataHost_ = contextDataHost;
        dataVa_ = contextDataVa;
        for (uint32_t i = 0; i < kContextCount; ++i) {
            const uint32_t va = contextDataVa + i * kContextStride;
            contexts_[i].setup(i, contextDataHost + i * kContextStride, va);
        }
        framesDecoded_ = 0;
        register_file_.fill(0);
        register_file_[0x0600] = contextDataVa;
        register_file_[0x0606] = 0;
        register_file_[0x0607] = 1;
        registerFileReady_ = true;
        if (mirrorLegacyAperture && guestMemoryBase != nullptr) {
            legacyApertureMirror_ = reinterpret_cast<uint32_t*>(guestMemoryBase + kApertureBase);
            std::memset(legacyApertureMirror_, 0, kRegisterCount * sizeof(uint32_t));
            legacyApertureMirror_[0x0600] = contextDataVa;
            legacyApertureMirror_[0x0606] = 0;
            legacyApertureMirror_[0x0607] = 1;
        } else {
            legacyApertureMirror_ = nullptr;
        }
    }

    uint32_t ReadRegister(uint32_t addr) {
        uint32_t r = (addr & 0xFFFFu) / 4u;
        if (r >= kRegisterCount || !registerFileReady_) return 0;
        switch (r) {
            case 0x0600:
                break;
            case 0x0606: {
                uint32_t& current = register_file_[0x0606];
                uint32_t& next = register_file_[0x0607];
                current = next;
                next = (next + 1) % kContextCount;
                if (legacyApertureMirror_) {
                    legacyApertureMirror_[0x0606] = current;
                    legacyApertureMirror_[0x0607] = next;
                }
                return current;
            }
            default:
                break;
        }
        return register_file_[r];
    }

    void WriteRegister(uint32_t addr, uint32_t value) {
        uint32_t r = (addr & 0xFFFFu) / 4u;
        if (r >= kRegisterCount || !registerFileReady_) return;
        register_file_[r] = value;
        if (legacyApertureMirror_) {
            legacyApertureMirror_[r] = value;
        }

        if (r >= 0x0650u && r <= 0x0659u) {
            uint32_t base = (r - 0x0650u) * 32u;
            for (int i = 0; value && i < 32; ++i, value >>= 1) {
                if (value & 1u) {
                    uint32_t cid = base + i;
                    if (cid < kContextCount) contexts_[cid].set_enabled(true);
                }
            }

            static const bool s_sync = [] { const char* e = std::getenv("MCLA_XMA_SYNC"); return e && e[0] == '1'; }();
            if (s_sync) WorkOnce(); else KickAsync();
        } else if (r >= 0x0690u && r <= 0x0699u) {

            uint32_t base = (r - 0x0690u) * 32u;
            for (int i = 0; value && i < 32; ++i, value >>= 1) {
                if (value & 1u) {
                    uint32_t cid = base + i;
                    if (cid < kContextCount) contexts_[cid].set_enabled(false);
                }
            }
        } else if (r >= 0x06A0u && r <= 0x06A9u) {

            uint32_t base = (r - 0x06A0u) * 32u;
            for (int i = 0; value && i < 32; ++i, value >>= 1) {
                if (value & 1u) {
                    uint32_t cid = base + i;
                    if (cid < kContextCount) contexts_[cid].Clear();
                }
            }
        }
    }

    void KickAsync() {
        {
            std::lock_guard<std::mutex> g(asyncLock_);
            asyncPending_ = true;
            if (!asyncThread_.joinable()) {
                asyncStop_ = false;
                asyncThread_ = std::thread([this] {
                    std::unique_lock<std::mutex> lk(asyncLock_);
                    for (;;) {
                        asyncCv_.wait(lk, [this] { return asyncPending_ || asyncStop_; });
                        if (asyncStop_) {
                            asyncDoneCv_.notify_all();
                            return;
                        }
                        asyncPending_ = false;
                        asyncWorking_ = true;
                        lk.unlock();
                        WorkOnce();
                        lk.lock();
                        asyncWorking_ = false;
                        ++asyncEpoch_;
                        asyncDoneCv_.notify_all();
                    }
                });
            }
        }
        asyncCv_.notify_one();
    }

    bool WaitAsyncWork(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock<std::mutex> lk(asyncLock_);
        if (!asyncPending_ && !asyncWorking_) return false;
        const uint64_t startEpoch = asyncEpoch_;
        return asyncDoneCv_.wait_until(lk, deadline, [this, startEpoch] {
            return asyncStop_ || (!asyncPending_ && !asyncWorking_) || asyncEpoch_ != startEpoch;
        });
    }

    void StopAsync() {
        {
            std::lock_guard<std::mutex> g(asyncLock_);
            asyncStop_ = true;
        }
        asyncCv_.notify_all();
        asyncDoneCv_.notify_all();
        if (asyncThread_.joinable()) asyncThread_.join();
    }

    ~Decoder() { StopAsync(); }

    void Shutdown() {
        StopAsync();
        workerRunning_ = false;
        base_ = nullptr;
        dataHost_ = nullptr;
        dataVa_ = 0;
        register_file_.fill(0);
        registerFileReady_ = false;
        if (legacyApertureMirror_) {
            std::memset(legacyApertureMirror_, 0, kRegisterCount * sizeof(uint32_t));
            legacyApertureMirror_ = nullptr;
        }
    }

    void set_frame_decoder(FrameDecoderFn fn, void* user) {
        backend_ = fn;
        backendUser_ = user;
    }
    bool has_frame_decoder() const { return backend_ != nullptr; }

    uint32_t context_array_ptr() const { return dataVa_; }

    int ContextId(uint32_t guestPtr) const {
        const uint32_t first = dataVa_;
        const uint32_t last = dataVa_ + (kContextCount * kContextStride) - 1;
        if (guestPtr < first || guestPtr > last) return -1;
        if (guestPtr & 0x3Fu) return -1;
        return static_cast<int>((guestPtr - first) >> 6);
    }

    uint32_t AllocateContext() {
        std::lock_guard<std::mutex> guard(allocLock_);
        for (uint32_t i = 0; i < kContextCount; ++i) {
            if (bitmap_[i]) continue;
            bitmap_[i] = 1;
            Context& ctx = contexts_[i];
            ctx.set_allocated(true);
            return ctx.guest_va();
        }
        return 0;
    }

    void ReleaseContext(uint32_t guestPtr) {
        const int id = ContextId(guestPtr);
        if (id < 0) return;
        Context& ctx = contexts_[id];
        {
            std::lock_guard<std::mutex> guard(ctx.mutex());
            ctx.Release();
        }
        {
            std::lock_guard<std::mutex> guard(allocLock_);
            bitmap_[id] = 0;
        }
        ctx.set_allocated(false);
    }

    bool BlockOnContext(uint32_t guestPtr, bool poll) {
        const int id = ContextId(guestPtr);
        if (id < 0) return false;
        return contexts_[id].Block(poll);
    }

    void Enable(uint32_t guestPtr) {
        const int id = ContextId(guestPtr);
        if (id < 0) return;
        Context& ctx = contexts_[id];
        std::lock_guard<std::mutex> guard(ctx.mutex());
        ctx.set_enabled(true);
    }
    void Disable(uint32_t guestPtr) {
        const int id = ContextId(guestPtr);
        if (id < 0) return;
        Context& ctx = contexts_[id];
        std::lock_guard<std::mutex> guard(ctx.mutex());
        ctx.set_enabled(false);
    }
    void Clear(uint32_t guestPtr) {
        const int id = ContextId(guestPtr);
        if (id < 0) return;
        Context& ctx = contexts_[id];
        std::lock_guard<std::mutex> guard(ctx.mutex());
        ctx.Clear();
    }

    uint32_t WorkOnce() {
        uint32_t didWork = 0;
        for (uint32_t i = 0; i < kContextCount; ++i) {
            const WorkStatus st =
                contexts_[i].Work(backend_, backendUser_, base_, &framesDecoded_);
            if (st == WorkStatus::kOk) ++didWork;
        }
        return didWork;
    }

    uint32_t frames_decoded() const { return framesDecoded_.load(std::memory_order_relaxed); }
    bool worker_running() const { return workerRunning_; }
    void set_worker_running(bool v) { workerRunning_ = v; }

private:
    uint8_t* base_ = nullptr;
    uint8_t* dataHost_ = nullptr;
    uint32_t dataVa_ = 0;
    FrameDecoderFn backend_ = nullptr;
    void* backendUser_ = nullptr;

    std::array<uint32_t, kRegisterCount> register_file_{};
    bool registerFileReady_ = false;
    uint32_t* legacyApertureMirror_ = nullptr;
    std::array<Context, kContextCount> contexts_{};
    std::array<bool, kContextCount> bitmap_{};
    std::mutex allocLock_;
    std::atomic<uint32_t> framesDecoded_{0};
    bool workerRunning_ = false;
    std::mutex asyncLock_;
    std::condition_variable asyncCv_;
    std::condition_variable asyncDoneCv_;
    std::thread asyncThread_;
    bool asyncPending_ = false;
    bool asyncWorking_ = false;
    bool asyncStop_ = false;
    uint64_t asyncEpoch_ = 0;
};

}
}
