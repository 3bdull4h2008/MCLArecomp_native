#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include <memory>
#include <mutex>
#include <filesystem>

#include "guest_memory.h"
#include "fs/rpf3_nested.h"

namespace mcla::vfs {

struct VirtualRpfSegment {
    uint64_t virtual_offset = 0;
    uint64_t size = 0;
    std::string physical_path;
    void* host_handle = nullptr;
};

struct VirtualRpf {
    std::vector<uint8_t> preamble;
    std::vector<VirtualRpfSegment> segments;
    uint64_t total_size = 0;

    ~VirtualRpf();
};

class VfsInstrMutex {
public:
    void lock();
    bool try_lock() { return m_mtx.try_lock(); }
    void unlock() { m_mtx.unlock(); }
private:
    std::mutex m_mtx;
};

class RpfVirtualFileSystem {
public:
    struct FileEntry {
        std::string virtual_path;
        std::string physical_path;
        uint64_t size = 0;
        bool is_directory = false;
        std::vector<std::string> children;
    };

    struct OpenFileHandle {
        std::string virtual_path;
        std::string physical_path;
        uint64_t size = 0;
        uint64_t position = 0;
        void* handle = nullptr;
        std::shared_ptr<VirtualRpf> virtual_rpf;

        std::shared_ptr<NestedRpfArchive> nested_rpf;

        bool raw_positional = false;

        uint64_t read_member_off = 0;

        uint64_t handle_id = 0;
    };

    RpfVirtualFileSystem();
    ~RpfVirtualFileSystem();

    static RpfVirtualFileSystem& Instance() {
        static RpfVirtualFileSystem instance;
        return instance;
    }

    bool Initialize(const std::string& extracted_cache_root);
    void Mount();
    void Unmount();

    bool Exists(const std::string& virtual_path) const;
    bool IsDirectory(const std::string& virtual_path) const;
    uint64_t GetFileSize(const std::string& virtual_path) const;

    bool OpenFile(const std::string& virtual_path, OpenFileHandle& out_file);
    bool ReadFile(OpenFileHandle& file, void* buffer, uint64_t size, uint64_t& bytes_read);

    bool ReadFileAt(OpenFileHandle& file, uint64_t offset, void* buffer,
                    uint64_t size, uint64_t& bytes_read);
    bool CloseFile(OpenFileHandle& file);
    bool ListDirectory(const std::string& virtual_path, std::vector<std::string>& entries) const;

    std::string GameDataRoot() const;

private:
    void BuildIndex(const std::string& root);
    void LoadMods();
    void ScanModTree(const std::filesystem::path& root_path, const std::string& mod_label);
    bool OpenHostFile(const std::string& norm, const std::string& physical_path,
                      uint64_t size, OpenFileHandle& out_file);
    void ScanDirectory(const std::string& physical_root, const std::string& virtual_root, FileEntry& entry);
    std::string NormalizePath(const std::string& path) const;
    bool BuildVirtualRpf(const FileEntry& dir_entry, VirtualRpf& out);
    std::shared_ptr<VirtualRpf> GetOrBuildVirtualRpf(const std::string& dir_key);

    std::string m_extracted_root;
    std::string m_game_data_root;
    std::unordered_map<std::string, FileEntry> m_file_index;
    std::unordered_map<std::string, FileEntry> m_mod_overrides;
    std::vector<std::string> m_loaded_mods;
    std::unordered_map<uint64_t, std::unique_ptr<OpenFileHandle>> m_open_files;
    std::unordered_map<std::string, std::shared_ptr<VirtualRpf>> m_virtual_rpfs;
    struct RealHandleCacheEntry {
        void* handle = nullptr;
        uint32_t refcount = 0;
    };
    std::unordered_map<std::string, RealHandleCacheEntry> m_real_handle_cache;
    uint64_t m_next_handle = 1;
    mutable VfsInstrMutex m_mutex;
    bool m_mounted = false;
};

struct ExpandedSpan {

    std::string packfile;
    uint64_t off = 0;
    uint32_t storedLen = 0;
    uint32_t logicalLen = 0;
    std::vector<uint8_t> bytes;
    bool resolved = false;
    bool failed = false;
    bool uncompressed = false;

    bool named = false;

    bool overrunNamed = false;
};

enum class TailClaim {
    kInStoredRange,
    kContinuation,
    kBoundaryByte,
    kNeighbour,
    kReadMemberHead,

};

TailClaim ClassifyTailClaim(const std::vector<ExpandedSpan>& spans,
                            const ExpandedSpan& s, uint64_t head,
                            const std::string& packKey,
                            uint64_t readMemberOff = 0);

void MarkMemberExpandedIn(const std::string& packfile, uint64_t offset,
                          uint32_t storedLen, uint32_t logicalLen);

void RegisterTocMemberStarts(const std::string& packfile,
                             std::vector<uint64_t> starts);

void RegisterNestedRpf(const std::string& packfile, const std::string& name,
                       uint64_t storedOffset, uint32_t storedLen,
                       uint32_t logicalLen);

void RegisterNestedMember(const std::string& name, const std::string& path,
                          uint32_t logicalLen, uint32_t storedLen);

std::shared_ptr<NestedRpfArchive> FindNestedRpf(const std::string& name);

bool SplitNestedPath(const std::string& path, std::string* archive,
                     std::string* inner);

inline std::string GuestPathToVirtual(const std::string& guest_path) {
    std::string path = guest_path;
    size_t pos = path.find("t:\\");
    if (pos != std::string::npos) {
        path = path.substr(pos + 3);
    }

    if (path.rfind("game:\\", 0) == 0) {
        path = path.substr(6);
    } else if (path.rfind("game:/", 0) == 0) {
        path = path.substr(6);
    } else if (path.rfind("game:", 0) == 0) {
        path = path.substr(5);
    }
    for (char& c : path) {
        if (c == '\\') c = '/';
    }
    return path;
}

}
