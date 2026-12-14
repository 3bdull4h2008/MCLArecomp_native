#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mcla::vfs {

constexpr uint32_t kRpf3Magic = 0x52504633u;
constexpr uint64_t kRpf3HeaderOffset = 0x0;
constexpr uint64_t kRpf3TocOffset = 0x800;
constexpr uint64_t kRpf3TocRecordSize = 16;

struct Rpf3Header {
    uint32_t magic = 0;
    uint32_t toc_length = 0;
    uint32_t entry_count = 0;
};

inline uint32_t Rpf3ReadU32LE(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline bool ParseRpf3Header(const uint8_t *bytes, size_t n, Rpf3Header *out) {
    if (bytes == nullptr || out == nullptr) return false;
    if (n < 12u) return false;
    if (std::memcmp(bytes + kRpf3HeaderOffset, "RPF3", 4) != 0) return false;
    out->magic = kRpf3Magic;
    out->toc_length = Rpf3ReadU32LE(bytes + kRpf3HeaderOffset + 4);
    out->entry_count = Rpf3ReadU32LE(bytes + kRpf3HeaderOffset + 8);
    return true;
}

class NestedRpfArchive {
public:

    NestedRpfArchive(std::string name, std::string source_path,
                     uint64_t stored_offset, uint32_t stored_length,
                     uint32_t logical_length)
        : name_(std::move(name)), source_path_(std::move(source_path)),
          stored_offset_(stored_offset), stored_length_(stored_length),
          logical_length_(logical_length) {}

    NestedRpfArchive(const NestedRpfArchive&) = delete;
    NestedRpfArchive& operator=(const NestedRpfArchive&) = delete;

    void ResetContract(uint64_t stored_offset, uint32_t stored_length,
                       uint32_t logical_length) {
        std::lock_guard<std::mutex> lock(mutex_);
        stored_offset_ = stored_offset;
        stored_length_ = stored_length;
        logical_length_ = logical_length;
        materialized_ = false;
        error_.clear();
    }

    const std::string& name() const { return name_; }
    uint64_t stored_offset() const { return stored_offset_; }
    uint32_t stored_length() const { return stored_length_; }
    uint32_t logical_length() const { return logical_length_; }
    const Rpf3Header& header() const { return header_; }
    const std::vector<uint8_t>& image() const { return image_; }
    bool materialized() const { return materialized_; }

    const std::string& error() const { return error_; }

    bool Materialize();

    bool Read(uint64_t offset, void *buffer, size_t size) const;

    void RecordMember(const std::string &relative_path, uint32_t logical,
                      uint32_t stored);

    struct Member {
        uint32_t logical = 0;
        uint32_t stored = 0;
    };

private:
    std::string name_;
    std::string source_path_;
    uint64_t stored_offset_ = 0;
    uint32_t stored_length_ = 0;
    uint32_t logical_length_ = 0;
    Rpf3Header header_{};
    std::vector<uint8_t> image_;
    std::map<std::string, Member> members_;
    bool materialized_ = false;
    std::string error_;
    mutable std::mutex mutex_;
};

}
