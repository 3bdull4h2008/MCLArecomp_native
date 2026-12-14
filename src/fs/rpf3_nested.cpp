#include "fs/rpf3_nested.h"
#include "logging.h"
#include "raw_inflate.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace mcla::vfs {

namespace {

std::string LowerAscii(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool PreadRange(const std::string& path, uint64_t offset, uint8_t* dst,
                size_t size) {
    if (size == 0) return true;
    HANDLE h = CreateFileA(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    const bool ok =
        ::ReadFile(h, dst, static_cast<DWORD>(size), &got, &ov) != FALSE &&
        got == size;
    CloseHandle(h);
    return ok;
}

}

bool NestedRpfArchive::Materialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (materialized_) return true;
    if (error_.empty() == false) return false;

    if (logical_length_ == 0 || stored_length_ == 0) {
        error_ = "no guest-published size (logical=0 or stored=0)";
        return false;
    }

    constexpr uint32_t kMaxNestedRpfBytes = 64u << 20;
    if (logical_length_ > kMaxNestedRpfBytes) {
        error_ = "logical length implausible";
        return false;
    }
    if (stored_length_ > kMaxNestedRpfBytes) {
        error_ = "stored length implausible";
        return false;
    }

    const uint64_t want = static_cast<uint64_t>(stored_length_) + 64u;
    std::vector<uint8_t> stored(static_cast<size_t>(want));
    if (!PreadRange(source_path_, stored_offset_, stored.data(), stored.size())) {
        error_ = "pread of the member from the outer packfile failed";
        return false;
    }

    std::vector<uint8_t> out;
    if (!RawInflate(stored.data(), stored.size(), out,
                    static_cast<size_t>(logical_length_) + 4096u) ||
        out.empty()) {
        error_ = "RawInflate of the member failed (not raw DEFLATE)";
        return false;
    }

    if (out.size() != logical_length_) {
        error_ = "inflated length " + std::to_string(out.size()) + " != guest w1 " +
                 std::to_string(logical_length_);
        return false;
    }
    if (!ParseRpf3Header(out.data(), out.size(), &header_)) {
        error_ = "inflated member has no RPF3 header";
        return false;
    }

    image_.swap(out);
    materialized_ = true;
    MCLA_LOG_WARN("NESTED-RPF-MOUNT name='{}' outer='{}' storedOff={:08X} "
                  "stored={} logical={} tocLen={} entries={}",
                  name_, source_path_, stored_offset_, stored_length_,
                  logical_length_, header_.toc_length, header_.entry_count);
    return true;
}

bool NestedRpfArchive::Read(uint64_t offset, void* buffer, size_t size) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!materialized_ || buffer == nullptr) return false;
    if (offset >= image_.size()) return false;
    const size_t n = std::min(size, image_.size() - static_cast<size_t>(offset));
    std::memcpy(buffer, image_.data() + offset, n);
    return n == size;
}

void NestedRpfArchive::RecordMember(const std::string& relative_path,
                                    uint32_t logical, uint32_t stored) {
    if (logical == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    Member m;
    m.logical = logical;
    m.stored = stored;
    members_[LowerAscii(relative_path)] = m;
}

}
