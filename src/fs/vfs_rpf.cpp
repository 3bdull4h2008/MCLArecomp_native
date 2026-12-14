#include "fs/vfs_rpf.h"
#include "logging.h"
#include "guest_memory.h"
#include "raw_inflate.h"

#include <fstream>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>

namespace mcla::vfs {

std::shared_ptr<NestedRpfArchive> FindNestedRpf(const std::string& name);

namespace {

constexpr uint32_t kSynthRpf3Magic = 0x52504633u;
constexpr uint64_t kTocOffset = 0x1000;
constexpr uint64_t kHeaderOffset = 0x800;

constexpr unsigned kIndexMaxDepth = 64;

std::mutex g_nestedMtx;
std::map<std::string, std::shared_ptr<NestedRpfArchive>> g_nested;

static inline bool VfsTraceEnabled() {
    static const bool enabled = [] {
        const char* e = std::getenv("MCLA_VFS_TRACE");
        return e && e[0] == '1';
    }();
    return enabled;
}

std::string NormalizeNestedKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool last_slash = false;
    for (unsigned char uc : s) {
        char c = static_cast<char>(std::tolower(uc));
        if (c == '\\') c = '/';
        if (c == '/') {
            if (!last_slash) {
                out.push_back(c);
                last_slash = true;
            }
        } else {
            out.push_back(c);
            last_slash = false;
        }
    }

    static const char* kPrefixes[] = {"a:/archive/", "game:/", "game:"};
    for (const char* pfx : kPrefixes) {
        const size_t n = std::strlen(pfx);
        if (out.size() >= n && _strnicmp(out.c_str(), pfx, n) == 0) {
            out = out.substr(n);
            break;
        }
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out;
}

struct RpfNode {
    std::string name;
    bool is_dir = false;
    uint64_t size = 0;
    std::string physical_path;
    std::vector<RpfNode> children;
};

void CollectTree(const std::filesystem::path& dir, RpfNode& out) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        RpfNode child;
        child.name = e.path().filename().generic_string();
        child.is_dir = e.is_directory(ec);
        if (!child.is_dir) {
            child.size = std::filesystem::file_size(e.path(), ec);
        }
        child.physical_path = e.path().generic_string();
        if (child.is_dir) {
            CollectTree(e.path(), child);
        }
        out.children.push_back(std::move(child));
    }
}

struct TocEntry {
    uint32_t name_offset = 0;
    bool is_dir = false;
    uint32_t a = 0;
    uint32_t b = 0;
    uint32_t c = 0;
};

uint32_t AppendTree(std::vector<TocEntry>& entries, const RpfNode& node,
                    std::vector<uint8_t>& names, VirtualRpf& out,
                    uint64_t& data_cursor) {

    const uint32_t self_index = static_cast<uint32_t>(entries.size());

    TocEntry entry;
    entry.is_dir = node.is_dir;
    entry.name_offset = static_cast<uint32_t>(names.size());
    names.insert(names.end(), node.name.begin(), node.name.end());
    names.push_back(0);

    if (!node.is_dir) {
        VirtualRpfSegment seg;
        seg.virtual_offset = data_cursor;
        seg.size = node.size;
        seg.physical_path = node.physical_path;
        out.segments.push_back(seg);
        entry.a = static_cast<uint32_t>(data_cursor);
        entry.b = static_cast<uint32_t>(node.size);
        entry.c = static_cast<uint32_t>(node.size);
        data_cursor += (node.size + 15ull) & ~15ull;
    }

    entries.push_back(entry);

    if (node.is_dir) {
        const uint32_t first_child = static_cast<uint32_t>(entries.size());
        for (const auto& c : node.children) {
            AppendTree(entries, c, names, out, data_cursor);
        }
        const uint32_t count = static_cast<uint32_t>(entries.size()) - first_child;
        entries[self_index].a = first_child;
        entries[self_index].b = count;
        entries[self_index].c = count;
    }
    return self_index;
}

}

void VfsInstrMutex::lock() {
    static const bool s_off = [] { const char* e = std::getenv("MCLA_NO_VFS_LOCK_WAIT"); return e && e[0] == '1'; }();
    if (s_off) { m_mtx.lock(); return; }
    static std::atomic<uint64_t> s_acq{0}, s_cont{0}, s_waitUs{0}, s_maxUs{0};
    const uint64_t acq = s_acq.fetch_add(1, std::memory_order_relaxed) + 1;
    if (m_mtx.try_lock()) {
        if (acq == 1 || (acq & 0x3FFFu) == 0)
            MCLA_LOG_INFO("VFS-LOCK-WAIT acq={} contended={} waitUs={} maxUs={}", acq,
                          s_cont.load(), s_waitUs.load(), s_maxUs.load());
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    m_mtx.lock();
    const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count());
    const uint64_t c = s_cont.fetch_add(1, std::memory_order_relaxed) + 1;
    s_waitUs.fetch_add(us, std::memory_order_relaxed);
    uint64_t m = s_maxUs.load(std::memory_order_relaxed);
    while (us > m && !s_maxUs.compare_exchange_weak(m, us, std::memory_order_relaxed)) {}
    if (c <= 8 || (c & 0x3FFu) == 0)
        MCLA_LOG_INFO("VFS-LOCK-WAIT acq={} contended={} waitUs={} maxUs={} lastUs={}", acq, c,
                      s_waitUs.load(), s_maxUs.load(), us);
}

VirtualRpf::~VirtualRpf() {
    for (auto& seg : segments) {
        if (seg.host_handle) {
            CloseHandle(static_cast<HANDLE>(seg.host_handle));
            seg.host_handle = nullptr;
        }
    }
}

RpfVirtualFileSystem::RpfVirtualFileSystem() = default;

RpfVirtualFileSystem::~RpfVirtualFileSystem() {
    Unmount();
}

std::string RpfVirtualFileSystem::NormalizePath(const std::string& path) const {
    std::string result = path;
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::replace(result.begin(), result.end(), '\\', '/');
    std::string result2;
    bool last_slash = false;
    for (char c : result) {
        if (c == '/') {
            if (!last_slash) {
                result2 += c;
                last_slash = true;
            }
        } else {
            result2 += c;
            last_slash = false;
        }
    }
    if (result2.size() > 1 && result2.back() == '/') {
        result2.pop_back();
    }
    return result2;
}

bool RpfVirtualFileSystem::Initialize(const std::string& extracted_cache_root) {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);

    if (m_mounted) {
        MCLA_LOG_WARN("VFS: Already initialized");
        return true;
    }

    m_extracted_root = extracted_cache_root;

    std::filesystem::path root_path(extracted_cache_root);
    const bool haveExtracted = std::filesystem::exists(root_path);
    if (!haveExtracted) {
        MCLA_LOG_DEBUG("VFS: extracted cache dir absent (not required): {} -- "
                       "indexing game_data root only", extracted_cache_root);
    } else {
        MCLA_LOG_INFO("VFS: Initializing with extracted cache root: {}",
                      extracted_cache_root);
    }

    if (haveExtracted) {
        BuildIndex(extracted_cache_root);
    }

    std::filesystem::path extracted_path(extracted_cache_root);
    std::filesystem::path game_data_root = extracted_path.parent_path();
    if (std::filesystem::exists(game_data_root)) {
        m_game_data_root = game_data_root.string();
        MCLA_LOG_DEBUG("VFS: Also scanning game_data root for loose files: {}",
                       m_game_data_root);
        BuildIndex(m_game_data_root);
    }

    LoadMods();

    MCLA_LOG_INFO("VFS: Indexed {} files/directories", m_file_index.size());

    size_t dumped = 0;
    size_t xcount = 0;
    for (const auto& [key, e] : m_file_index) {
        if (dumped < 10 && !key.empty()) {
            MCLA_LOG_DEBUG("VFS: sample key='{}' is_dir={}", key, e.is_directory);
            ++dumped;
        }
        if (key.rfind("xarchive", 0) == 0) ++xcount;
    }
    MCLA_LOG_DEBUG("VFS: probe 'xarchive_audlo' count={} xarchive* entries={}",
                   m_file_index.count(std::string("xarchive_audlo")), xcount);

    Mount();
    return true;
}

void RpfVirtualFileSystem::Mount() {
    if (m_mounted) return;
    m_mounted = true;
    MCLA_LOG_INFO("VFS: Mounted virtual t:\\ drive");
}

std::string RpfVirtualFileSystem::GameDataRoot() const {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    return m_game_data_root;
}

void RpfVirtualFileSystem::Unmount() {
    for (auto& [handle, file] : m_open_files) {
        if (file->handle) {
            CloseHandle(static_cast<HANDLE>(file->handle));
        }
    }
    m_open_files.clear();
    m_file_index.clear();
    m_mod_overrides.clear();
    m_loaded_mods.clear();
    m_game_data_root.clear();
    m_mounted = false;

    {
        std::lock_guard<std::mutex> lk(g_nestedMtx);
        g_nested.clear();
    }
    MCLA_LOG_INFO("VFS: Unmounted virtual t:\\ drive");
}

void RpfVirtualFileSystem::BuildIndex(const std::string& root) {
    if (root.empty()) return;

    const std::filesystem::path root_path(root);
    std::error_code exists_ec;
    if (!std::filesystem::is_directory(root_path, exists_ec)) {
        MCLA_LOG_WARN("VFS: BuildIndex root '{}' is not a directory, skipped", root);
        return;
    }

    if (m_file_index.find("") == m_file_index.end()) {
        FileEntry root_entry;
        root_entry.virtual_path = "";
        root_entry.physical_path = root;
        root_entry.is_directory = true;
        m_file_index[""] = root_entry;
    }

    std::error_code iter_ec;

    std::filesystem::recursive_directory_iterator it(
        root_path,

        std::filesystem::directory_options::follow_directory_symlink |
            std::filesystem::directory_options::skip_permission_denied,
        iter_ec);
    std::filesystem::recursive_directory_iterator end_it;

    std::vector<std::string> vstack;

    while (!iter_ec && it != end_it) {
        if (it.depth() > kIndexMaxDepth) {
            MCLA_LOG_WARN("VFS: BuildIndex depth cap {} hit under '{}', stopping",
                          kIndexMaxDepth, root);
            break;
        }
        const auto& dir_entry = *it;
        std::error_code ec;

        while (vstack.size() > it.depth()) {
            vstack.pop_back();
        }

        const std::string name = dir_entry.path().filename().generic_string();
        if (name.empty() || name == "." || name == "..") {
            it.increment(iter_ec);
            continue;
        }
        std::string virtual_norm;
        for (const auto& part : vstack) {
            virtual_norm += part;
            virtual_norm += '/';
        }
        virtual_norm += name;
        virtual_norm = NormalizePath(virtual_norm);

        bool is_dir = dir_entry.is_directory(ec);
        uint64_t fsize = 0;
        if (!ec && !is_dir) {
            fsize = std::filesystem::file_size(dir_entry.path(), ec);
        }
        if (!ec) {
            FileEntry entry;
            entry.virtual_path = virtual_norm;
            entry.physical_path = dir_entry.path().generic_string();
            entry.is_directory = is_dir;
            entry.size = fsize;

            m_file_index[virtual_norm] = entry;

            std::string parent = virtual_norm;
            const size_t last_slash = parent.find_last_of('/');
            parent = (last_slash == std::string::npos) ? "" : parent.substr(0, last_slash);
            auto pit = m_file_index.find(parent);
            if (pit != m_file_index.end()) {
                pit->second.children.push_back(name);
            }

            if (is_dir) {
                vstack.push_back(name);
            }
        }
        it.increment(iter_ec);
    }
}

namespace {

bool HasTraversalComponent(const std::string& s) {
    if (s.empty()) return false;
    size_t pos = 0;
    while (pos <= s.size()) {
        const size_t sep = s.find_first_of("/\\", pos);
        const std::string_view part(s.data() + pos,
            (sep == std::string::npos ? s.size() : sep) - pos);
        if (part == "..") return true;
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return false;
}

bool IsBlockedModExtension(const std::filesystem::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const char* const kBlocked[] = {
        ".exe", ".dll", ".xex", ".sys", ".bat", ".cmd", ".ps1"
    };
    for (const char* b : kBlocked) {
        if (ext == b) return true;
    }
    return false;
}

std::string TrimModLine(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    return s;
}

} // namespace

void RpfVirtualFileSystem::ScanModTree(const std::filesystem::path& root_path, const std::string& mod_label) {
    std::error_code iter_ec;
    std::filesystem::recursive_directory_iterator it(
        root_path,
        std::filesystem::directory_options::follow_directory_symlink |
            std::filesystem::directory_options::skip_permission_denied,
        iter_ec);
    std::filesystem::recursive_directory_iterator end_it;

    std::vector<std::string> vstack;
    size_t files_added = 0;

    auto ensure_dir = [&](const std::string& vdir) {
        auto [dit, inserted] = m_mod_overrides.try_emplace(vdir);
        if (inserted) {
            dit->second.virtual_path = vdir;
            dit->second.is_directory = true;
        }
    };
    ensure_dir("");

    while (!iter_ec && it != end_it) {
        if (it.depth() > kIndexMaxDepth) {
            MCLA_LOG_WARN("MODS: depth cap {} hit under '{}', stopping", kIndexMaxDepth, mod_label);
            break;
        }
        const auto& dir_entry = *it;
        std::error_code ec;

        while (vstack.size() > it.depth()) {
            vstack.pop_back();
        }

        const std::string name = dir_entry.path().filename().generic_string();
        if (name.empty() || name == "." || name == ".." || HasTraversalComponent(name)) {
            it.increment(iter_ec);
            continue;
        }

        const bool is_dir = dir_entry.is_directory(ec);
        if (ec) {
            it.increment(iter_ec);
            continue;
        }

        if (!is_dir && IsBlockedModExtension(dir_entry.path())) {
            MCLA_LOG_WARN("MODS: skipping blocked file '{}'", dir_entry.path().generic_string());
            it.increment(iter_ec);
            continue;
        }

        std::string virtual_norm;
        for (const auto& part : vstack) {
            virtual_norm += part;
            virtual_norm += '/';
        }
        virtual_norm += name;
        virtual_norm = NormalizePath(virtual_norm);
        if (HasTraversalComponent(virtual_norm)) {
            it.increment(iter_ec);
            continue;
        }

        uint64_t fsize = 0;
        if (!is_dir) {
            fsize = std::filesystem::file_size(dir_entry.path(), ec);
            if (ec) {
                it.increment(iter_ec);
                continue;
            }
        }

        FileEntry entry;
        entry.virtual_path = virtual_norm;
        entry.physical_path = dir_entry.path().generic_string();
        entry.is_directory = is_dir;
        entry.size = fsize;

        if (is_dir) {
            auto [dit, inserted] = m_mod_overrides.try_emplace(virtual_norm, entry);
            if (!inserted) {
                dit->second.physical_path = entry.physical_path;
                dit->second.is_directory = true;
            }
            vstack.push_back(name);
        } else {
            m_mod_overrides[virtual_norm] = std::move(entry);
            ++files_added;
        }

        const size_t last_slash = virtual_norm.find_last_of('/');
        const std::string parent = (last_slash == std::string::npos) ? "" : virtual_norm.substr(0, last_slash);
        ensure_dir(parent);
        auto& children = m_mod_overrides[parent].children;
        if (std::find(children.begin(), children.end(), name) == children.end()) {
            children.push_back(name);
        }

        it.increment(iter_ec);
    }

    if (files_added > 0) {
        m_loaded_mods.push_back(mod_label);
    }
}

void RpfVirtualFileSystem::LoadMods() {
    if (const char* no_mods = std::getenv("MCLA_NO_MODS"); no_mods && no_mods[0] == '1') {
        MCLA_LOG_INFO("MODS: disabled via MCLA_NO_MODS=1");
        return;
    }
    if (m_game_data_root.empty()) {
        return;
    }

    const std::filesystem::path mods_root = std::filesystem::path(m_game_data_root) / "mods";
    std::error_code ec;
    if (!std::filesystem::is_directory(mods_root, ec)) {
        return;
    }

    // 1. Loose files directly in mods/<virtual_path> and directories matching known virtual roots.
    std::vector<std::filesystem::path> loose_files;
    std::vector<std::filesystem::path> mod_folders;
    std::vector<std::filesystem::path> direct_vdirs;

    for (const auto& entry : std::filesystem::directory_iterator(mods_root, ec)) {
        const std::string name = entry.path().filename().generic_string();
        if (name.empty() || name == "." || name == ".." || HasTraversalComponent(name)) continue;

        std::error_code item_ec;
        if (entry.is_directory(item_ec)) {
            const std::string norm_name = NormalizePath(name);
            auto base_it = m_file_index.find(norm_name);
            if (base_it != m_file_index.end() && base_it->second.is_directory) {
                direct_vdirs.push_back(entry.path());
            } else {
                mod_folders.push_back(entry.path());
            }
        } else if (entry.is_regular_file(item_ec)) {
            if (_stricmp(name.c_str(), "modlist.txt") == 0) continue;
            if (!IsBlockedModExtension(entry.path())) {
                loose_files.push_back(entry.path());
            } else {
                MCLA_LOG_WARN("MODS: skipping blocked file '{}'", entry.path().generic_string());
            }
        }
    }

    // Load direct virtual-root folders (mods/<virtual_dir>/...)
    std::sort(direct_vdirs.begin(), direct_vdirs.end());
    for (const auto& d : direct_vdirs) {
        // Scan from mods_root? Only this subtree: prefix virtual_norm with d's name.
        const std::string dir_name = d.filename().generic_string();
        std::error_code rec_ec;
        std::filesystem::recursive_directory_iterator it(
            d,
            std::filesystem::directory_options::follow_directory_symlink |
                std::filesystem::directory_options::skip_permission_denied,
            rec_ec);
        std::filesystem::recursive_directory_iterator end_it;
        std::vector<std::string> vstack{dir_name};
        size_t added = 0;

        auto ensure_dir = [&](const std::string& vdir) {
            auto [dit, inserted] = m_mod_overrides.try_emplace(vdir);
            if (inserted) {
                dit->second.virtual_path = vdir;
                dit->second.is_directory = true;
            }
        };
        ensure_dir("");
        ensure_dir(NormalizePath(dir_name));
        auto& root_children = m_mod_overrides[""].children;
        if (std::find(root_children.begin(), root_children.end(), dir_name) == root_children.end()) {
            root_children.push_back(dir_name);
        }

        while (!rec_ec && it != end_it) {
            if (it.depth() > kIndexMaxDepth) break;
            while (vstack.size() > 1u + it.depth()) vstack.pop_back();
            const auto& de = *it;
            const std::string fname = de.path().filename().generic_string();
            if (fname.empty() || fname == "." || fname == ".." || HasTraversalComponent(fname)) {
                it.increment(rec_ec);
                continue;
            }
            std::error_code fec;
            const bool is_dir = de.is_directory(fec);
            if (fec || (!is_dir && IsBlockedModExtension(de.path()))) {
                it.increment(rec_ec);
                continue;
            }
            std::string vnorm;
            for (const auto& part : vstack) { vnorm += part; vnorm += '/'; }
            vnorm += fname;
            vnorm = NormalizePath(vnorm);
            if (is_dir) {
                ensure_dir(vnorm);
                vstack.push_back(fname);
            } else {
                const uint64_t fsz = std::filesystem::file_size(de.path(), fec);
                if (!fec) {
                    FileEntry fe;
                    fe.virtual_path = vnorm;
                    fe.physical_path = de.path().generic_string();
                    fe.size = fsz;
                    fe.is_directory = false;
                    m_mod_overrides[vnorm] = std::move(fe);
                    ++added;
                }
            }
            const size_t sl = vnorm.find_last_of('/');
            const std::string parent = (sl == std::string::npos) ? "" : vnorm.substr(0, sl);
            ensure_dir(parent);
            auto& ch = m_mod_overrides[parent].children;
            if (std::find(ch.begin(), ch.end(), fname) == ch.end()) ch.push_back(fname);
            it.increment(rec_ec);
        }
        if (added > 0) m_loaded_mods.push_back(dir_name);
    }

    // 2. Load named mod folders: mods/<mod_name>/<virtual_path>, ordered by mods/modlist.txt or sorted.
    const std::filesystem::path modlist_path = mods_root / "modlist.txt";
    std::vector<std::filesystem::path> ordered_mods;
    if (std::filesystem::is_regular_file(modlist_path, ec)) {
        std::ifstream mf(modlist_path);
        std::string line;
        while (std::getline(mf, line)) {
            line = TrimModLine(std::move(line));
            if (line.empty() || line[0] == '#' || line[0] == ';') continue;
            if (HasTraversalComponent(line) || line.find_first_of("/\\:") != std::string::npos) {
                MCLA_LOG_WARN("MODS: ignoring unsafe modlist entry '{}'", line);
                continue;
            }
            const std::filesystem::path candidate = mods_root / line;
            if (std::filesystem::is_directory(candidate, ec)) {
                ordered_mods.push_back(candidate);
            } else {
                MCLA_LOG_WARN("MODS: modlist entry '{}' not found under mods/", line);
            }
        }
    } else {
        std::sort(mod_folders.begin(), mod_folders.end());
        ordered_mods = std::move(mod_folders);
    }

    for (const auto& mf : ordered_mods) {
        ScanModTree(mf, mf.filename().generic_string());
    }

    // 3. Loose files directly in mods/<virtual_path> (highest priority).
    std::sort(loose_files.begin(), loose_files.end());
    if (!loose_files.empty()) {
        auto [rit, rins] = m_mod_overrides.try_emplace("");
        if (rins) { rit->second.virtual_path = ""; rit->second.is_directory = true; }
        size_t loose_added = 0;
        for (const auto& lf : loose_files) {
            const std::string fname = lf.filename().generic_string();
            const std::string vnorm = NormalizePath(fname);
            std::error_code fec;
            const uint64_t fsz = std::filesystem::file_size(lf, fec);
            if (fec) continue;
            FileEntry fe;
            fe.virtual_path = vnorm;
            fe.physical_path = lf.generic_string();
            fe.size = fsz;
            fe.is_directory = false;
            m_mod_overrides[vnorm] = std::move(fe);
            if (std::find(rit->second.children.begin(), rit->second.children.end(), fname) == rit->second.children.end()) {
                rit->second.children.push_back(fname);
            }
            ++loose_added;
        }
        if (loose_added > 0) m_loaded_mods.push_back("<loose>");
    }

    if (!m_loaded_mods.empty()) {
        std::string names;
        for (size_t i = 0; i < m_loaded_mods.size(); ++i) {
            if (i > 0) names += ", ";
            names += m_loaded_mods[i];
        }
        size_t file_count = 0;
        for (const auto& [k, v] : m_mod_overrides) {
            if (!v.is_directory) ++file_count;
        }
        MCLA_LOG_INFO("MODS: loaded {} mod(s), {} file override(s): [{}]",
                      m_loaded_mods.size(), file_count, names);
    }
}

bool RpfVirtualFileSystem::OpenHostFile(const std::string& norm, const std::string& physical_path,
                                        uint64_t size, OpenFileHandle& out_file) {
    HANDLE handle = INVALID_HANDLE_VALUE;
    auto cache_it = m_real_handle_cache.find(physical_path);
    if (cache_it != m_real_handle_cache.end()) {
        handle = static_cast<HANDLE>(cache_it->second.handle);
        ++cache_it->second.refcount;
    } else {
        handle = CreateFileA(
            physical_path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        m_real_handle_cache[physical_path] = {handle, 1};
    }
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    const uint64_t handle_id = m_next_handle++;
    out_file.virtual_path = norm;
    out_file.physical_path = physical_path;
    out_file.size = size;
    out_file.position = 0;
    out_file.handle = handle;
    out_file.virtual_rpf.reset();
    out_file.nested_rpf.reset();
    out_file.handle_id = handle_id;

    m_open_files[handle_id] = std::make_unique<OpenFileHandle>(out_file);
    return true;
}

void RpfVirtualFileSystem::ScanDirectory(const std::string& physical_root, const std::string& virtual_root, FileEntry& entry) {
    (void)physical_root;
    (void)virtual_root;
    (void)entry;
}

bool RpfVirtualFileSystem::BuildVirtualRpf(const FileEntry& dir_entry, VirtualRpf& out) {
    RpfNode root;
    root.name = "/";
    root.is_dir = true;
    root.physical_path = dir_entry.physical_path;
    CollectTree(std::filesystem::path(dir_entry.physical_path), root);

    std::vector<TocEntry> entries;
    std::vector<uint8_t> names;
    uint64_t data_cursor = 0;

    AppendTree(entries, root, names, out, data_cursor);

    const uint64_t entry_count = entries.size();
    uint64_t toc_size = entry_count * 16ull;
    if (toc_size < 2048ull) toc_size = 2048ull;

    uint64_t names_offset = kTocOffset + toc_size;
    uint64_t data_start = (names_offset + names.size() + 2047ull) & ~2047ull;

    for (auto& seg : out.segments) {
        seg.virtual_offset += data_start;
    }
    for (auto& e : entries) {
        if (!e.is_dir) {
            e.a = static_cast<uint32_t>(e.a + data_start);
        }
    }
    out.total_size = data_start + data_cursor;

    out.preamble.assign(static_cast<size_t>(data_start), 0);
    auto w32 = [&](uint64_t at, uint32_t v) {
        out.preamble[at + 0] = static_cast<uint8_t>(v >> 24);
        out.preamble[at + 1] = static_cast<uint8_t>(v >> 16);
        out.preamble[at + 2] = static_cast<uint8_t>(v >> 8);
        out.preamble[at + 3] = static_cast<uint8_t>(v);
    };
    w32(kHeaderOffset + 0, kSynthRpf3Magic);
    w32(kHeaderOffset + 4, static_cast<uint32_t>(toc_size));
    w32(kHeaderOffset + 8, static_cast<uint32_t>(entry_count));

    uint64_t toc_at = kTocOffset;
    size_t byte_at = static_cast<size_t>(toc_at);
    for (const auto& e : entries) {
        if (byte_at + 16 > out.preamble.size()) break;
        out.preamble[byte_at + 0] = static_cast<uint8_t>(e.name_offset >> 16);
        out.preamble[byte_at + 1] = static_cast<uint8_t>(e.name_offset >> 8);
        out.preamble[byte_at + 2] = static_cast<uint8_t>(e.name_offset);
        out.preamble[byte_at + 3] = e.is_dir ? 0x80 : 0x00;
        auto put32 = [&](size_t at, uint32_t v) {
            out.preamble[at + 0] = static_cast<uint8_t>(v >> 24);
            out.preamble[at + 1] = static_cast<uint8_t>(v >> 16);
            out.preamble[at + 2] = static_cast<uint8_t>(v >> 8);
            out.preamble[at + 3] = static_cast<uint8_t>(v);
        };
        put32(byte_at + 4, e.a);
        put32(byte_at + 8, e.b);
        put32(byte_at + 12, e.c);
        byte_at += 16;
    }

    std::memcpy(out.preamble.data() + names_offset, names.data(), names.size());

    MCLA_LOG_INFO("VFS: synthesized RPF3 '{}' entries={} toc={} data@{:#x} total={}",
                  dir_entry.virtual_path, entry_count, toc_size, data_start, out.total_size);
    return true;
}

std::shared_ptr<VirtualRpf> RpfVirtualFileSystem::GetOrBuildVirtualRpf(const std::string& dir_key) {
    auto cached = m_virtual_rpfs.find(dir_key);
    if (cached != m_virtual_rpfs.end()) {
        return cached->second;
    }
    auto it = m_file_index.find(dir_key);
    if (it == m_file_index.end() || !it->second.is_directory) {
        return nullptr;
    }
    auto built = std::make_shared<VirtualRpf>();
    if (!BuildVirtualRpf(it->second, *built)) {
        return nullptr;
    }
    m_virtual_rpfs[dir_key] = built;
    return built;
}

bool RpfVirtualFileSystem::Exists(const std::string& virtual_path) const {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    std::string norm = NormalizePath(virtual_path);
    if (m_mod_overrides.find(norm) != m_mod_overrides.end()) {
        return true;
    }
    return m_file_index.find(norm) != m_file_index.end();
}

bool RpfVirtualFileSystem::IsDirectory(const std::string& virtual_path) const {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    std::string norm = NormalizePath(virtual_path);
    if (auto mit = m_mod_overrides.find(norm); mit != m_mod_overrides.end()) {
        return mit->second.is_directory;
    }
    auto it = m_file_index.find(norm);
    return it != m_file_index.end() && it->second.is_directory;
}

uint64_t RpfVirtualFileSystem::GetFileSize(const std::string& virtual_path) const {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    std::string norm = NormalizePath(virtual_path);

    if (auto mit = m_mod_overrides.find(norm); mit != m_mod_overrides.end() && !mit->second.is_directory) {
        return mit->second.size;
    }

    if (auto nested = FindNestedRpf(norm)) {
        return nested->logical_length();
    }

    auto it = m_file_index.find(norm);
    if (it != m_file_index.end()) {
        return it->second.size;
    }

    if (norm.size() > 4 && norm.compare(norm.size() - 4, 4, ".rpf") == 0) {
        auto& self = const_cast<RpfVirtualFileSystem&>(*this);
        if (auto rpf = self.GetOrBuildVirtualRpf(norm.substr(0, norm.size() - 4))) {
            return rpf->total_size;
        }
    }
    return 0;
}

bool RpfVirtualFileSystem::OpenFile(const std::string& virtual_path, OpenFileHandle& out_file) {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    std::string norm = NormalizePath(virtual_path);

    if (auto nested = FindNestedRpf(norm)) {
        const uint64_t handle_id = m_next_handle++;
        out_file.virtual_path = norm;
        out_file.physical_path.clear();
        out_file.size = nested->logical_length();
        out_file.position = 0;
        out_file.handle = nullptr;
        out_file.virtual_rpf.reset();
        out_file.nested_rpf = std::move(nested);
        out_file.handle_id = handle_id;
        m_open_files[handle_id] = std::make_unique<OpenFileHandle>(out_file);
        MCLA_LOG_INFO("VFS: opened NESTED packfile '{}' logical={}", norm,
                      out_file.size);
        return true;
    }

    if (norm.size() > 4 && norm.compare(norm.size() - 4, 4, ".rpf") == 0) {
        if (auto mit = m_mod_overrides.find(norm); mit != m_mod_overrides.end() && !mit->second.is_directory) {
            if (OpenHostFile(norm, mit->second.physical_path, mit->second.size, out_file)) {
                MCLA_LOG_INFO("VFS: opened MODDED packfile '{}' -> '{}'", norm, mit->second.physical_path);
                return true;
            }
        }

        std::error_code size_ec;
        const auto real_path = std::filesystem::path(m_extracted_root).parent_path() / norm;
        const uint64_t real_size = std::filesystem::file_size(real_path, size_ec);
        if (!size_ec) {
            if (OpenHostFile(norm, real_path.generic_string(), real_size, out_file)) {
                static std::atomic<uint32_t> s_realOpen{0};
                const uint32_t vn = s_realOpen.fetch_add(1) + 1;
                if (vn <= 16 || (vn % 4096) == 0)
                  MCLA_LOG_INFO("VFS: opened REAL packfile '{}' ({} MB)", norm,
                                static_cast<int>(real_size >> 20));
                return true;
            }
            return false;
        }

        const std::string dir_key = norm.substr(0, norm.size() - 4);
        auto idx_it = m_file_index.find(dir_key);
        MCLA_LOG_DEBUG("VFS: rpf open '{}' dir_key='{}' indexed={} is_dir={}",
                       norm, dir_key, idx_it != m_file_index.end(),
                       idx_it != m_file_index.end() ? idx_it->second.is_directory : false);
        if (auto rpf = GetOrBuildVirtualRpf(dir_key)) {
            const uint64_t handle_id = m_next_handle++;
            out_file.virtual_path = norm;
            out_file.physical_path.clear();
            out_file.size = rpf->total_size;
            out_file.position = 0;
            out_file.handle = nullptr;
            out_file.virtual_rpf = rpf;
            out_file.handle_id = handle_id;
            m_open_files[handle_id] = std::make_unique<OpenFileHandle>(out_file);
            return true;
        }
    }

    if (auto mit = m_mod_overrides.find(norm); mit != m_mod_overrides.end() && !mit->second.is_directory) {
        return OpenHostFile(norm, mit->second.physical_path, mit->second.size, out_file);
    }

    auto it = m_file_index.find(norm);
    if (it == m_file_index.end() || it->second.is_directory) {
        return false;
    }

    return OpenHostFile(norm, it->second.physical_path, it->second.size, out_file);
}

namespace {

bool PreadHost(void* handle, uint64_t offset, void* buffer, size_t size) {
    if (size == 0) return true;
    if (!handle || !buffer) {

        return false;
    }
    uint8_t* dst = static_cast<uint8_t*>(buffer);
    size_t remaining = size;
    uint64_t cur = offset;
    constexpr size_t kMaxChunk = 0x40000000u;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min(remaining, kMaxChunk));
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(cur);
        ov.OffsetHigh = static_cast<DWORD>(cur >> 32);
        DWORD got = 0;
        if (!::ReadFile(static_cast<HANDLE>(handle), dst, chunk, &got, &ov) ||
            got == 0) {
            return false;
        }
        dst += got;
        cur += got;
        remaining -= got;
    }
    return true;
}

}

bool RpfVirtualFileSystem::ReadFile(OpenFileHandle& file, void* buffer, uint64_t size, uint64_t& bytes_read) {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    bytes_read = 0;

    if (file.virtual_rpf) {
        VirtualRpf& rpf = *file.virtual_rpf;
        if (file.position >= rpf.total_size) {
            return true;
        }
        const uint64_t want = std::min<uint64_t>(size, rpf.total_size - file.position);
        uint8_t* dst = static_cast<uint8_t*>(buffer);
        uint64_t done = 0;

        while (done < want) {
            const uint64_t cur = file.position + done;
            if (cur < rpf.preamble.size()) {
                const uint64_t n = std::min<uint64_t>(want - done, rpf.preamble.size() - cur);
                std::memcpy(dst + done, rpf.preamble.data() + cur, static_cast<size_t>(n));
                done += n;
                continue;
            }

            VirtualRpfSegment* seg = nullptr;
            for (auto& s : rpf.segments) {
                if (cur >= s.virtual_offset && cur < s.virtual_offset + s.size) {
                    seg = &s;
                    break;
                }
            }
            if (!seg) {

                const uint64_t next = rpf.total_size;
                uint64_t n = want - done;
                for (const auto& s : rpf.segments) {
                    if (s.virtual_offset > cur) {
                        n = std::min<uint64_t>(n, s.virtual_offset - cur);
                        break;
                    }
                }
                (void)next;
                std::memset(dst + done, 0, static_cast<size_t>(n));
                done += n;
                continue;
            }

            if (!seg->host_handle) {
                HANDLE h = CreateFileA(
                    seg->physical_path.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    return false;
                }
                seg->host_handle = h;
            }
            const uint64_t local = cur - seg->virtual_offset;
            const uint64_t n = std::min<uint64_t>(want - done, seg->size - local);
            if (!PreadHost(seg->host_handle, local, dst + done, static_cast<size_t>(n))) {
                return false;
            }
            done += n;
        }

        file.position += done;
        bytes_read = done;
        return true;
    }

    if (file.nested_rpf) {
        bytes_read = 0;
        if (size == 0) return true;
        if (buffer == nullptr) return false;
        if (file.position >= file.nested_rpf->logical_length()) {
            return true;
        }
        const uint64_t want = std::min<uint64_t>(
            size, file.nested_rpf->logical_length() - file.position);
        if (!file.nested_rpf->Materialize()) return false;
        if (!file.nested_rpf->Read(file.position, buffer,
                                   static_cast<size_t>(want))) {
            return false;
        }
        file.position += want;
        bytes_read = want;
        return true;
    }

    if (!file.handle && !file.virtual_rpf) {

        bytes_read = 0;
        if (size == 0) return true;
        if (buffer == nullptr) return false;
        std::memset(buffer, 0, static_cast<size_t>(size));
        file.position += size;
        bytes_read = size;
        return true;
    }

    if (size == 0) {
        bytes_read = 0;
        return true;
    }
    if (buffer == nullptr) {
        bytes_read = 0;
        return false;
    }

    uint8_t* dst = static_cast<uint8_t*>(buffer);
    uint64_t remaining = size;
    uint64_t cur = file.position;
    uint64_t total_read = 0;
    constexpr uint64_t kMaxChunk = 0x40000000ull;
    bool ok = true;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min(remaining, kMaxChunk));
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(cur);
        ov.OffsetHigh = static_cast<DWORD>(cur >> 32);
        DWORD read = 0;
        if (!::ReadFile(static_cast<HANDLE>(file.handle), dst, chunk, &read,
                        &ov)) {
            if (::GetLastError() == ERROR_HANDLE_EOF) {
                read = 0;
            } else {
                ok = false;
                break;
            }
        }
        total_read += read;
        cur += read;
        dst += read;
        remaining -= read;
        if (read < chunk) {
            break;
        }
    }
    bytes_read = total_read;

    file.position += total_read;
    return ok;
}

namespace {

std::mutex g_expMtx;
std::vector<ExpandedSpan> g_expSpans;
std::unordered_map<std::string, std::vector<uint64_t>> g_tocStarts;

std::vector<uint64_t> g_aliasNamed;

std::string PackKeyOf(const std::string& physical_path) {

    const size_t slash = physical_path.find_last_of("/\\");
    std::string name =
        (slash == std::string::npos) ? physical_path : physical_path.substr(slash + 1);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return name;
}

bool SpanMatchesPack(const ExpandedSpan& s, const std::string& packKey) {
    return s.packfile.empty() || packKey.empty() || s.packfile == packKey;
}

uint32_t CountNewlines(const std::vector<uint8_t>& v) {
    uint32_t n = 0;
    for (uint8_t b : v) {
        if (b == '\n') ++n;
    }
    return n;
}

uint32_t BeHead32(const std::vector<uint8_t>& v) {
    if (v.size() < 4) return 0;
    return (static_cast<uint32_t>(v[0]) << 24) | (static_cast<uint32_t>(v[1]) << 16) |
           (static_cast<uint32_t>(v[2]) << 8) | static_cast<uint32_t>(v[3]);
}

bool LoadStoredBytes(const std::string& physicalPath, uint64_t off,
                     uint32_t storedLen, std::vector<uint8_t>& out) {
    if (storedLen == 0) return false;

    if (physicalPath.empty()) return false;
    HANDLE h = CreateFileA(
        physicalPath.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    out.assign(storedLen, 0);
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off);
    ov.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD got = 0;
    const bool ok = ::ReadFile(h, out.data(), storedLen, &got, &ov) != FALSE &&
                    got == storedLen;
    CloseHandle(h);
    if (!ok) out.clear();
    return ok;
}

void ResolveSpan(ExpandedSpan& s, const std::string& physicalPath,
                 uint8_t* win, uint64_t winOff, uint64_t winLen) {
    if (s.resolved || s.failed) return;

    const uint32_t want = s.logicalLen != 0 ? s.logicalLen : s.storedLen;
    if (want == 0) {
        s.failed = true;
        return;
    }

    const size_t cap = static_cast<size_t>(want) + 0x10000u;

    if (!s.uncompressed) {
        std::vector<uint8_t> out;
        bool inflated = false;

        if (s.storedLen != 0 && !physicalPath.empty()) {

            std::vector<uint8_t> stored(s.storedLen);
            HANDLE h = CreateFileA(
                physicalPath.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                OVERLAPPED ov{};
                ov.Offset = static_cast<DWORD>(s.off);
                ov.OffsetHigh = static_cast<DWORD>(s.off >> 32);
                DWORD got = 0;
                if (::ReadFile(h, stored.data(), static_cast<DWORD>(stored.size()),
                               &got, &ov) != FALSE &&
                    got == stored.size()) {
                    inflated = mcla::RawInflate(stored.data(), stored.size(), out, cap);
                }
                CloseHandle(h);
            }
        }
        if (!inflated || out.empty()) {
            s.failed = true;
            MCLA_LOG_WARN("MEMBER-EXPAND-FAIL off={:08X} stored={} logical={} "
                          "(not raw DEFLATE; served as stored)",
                          s.off, s.storedLen, want);
            return;
        }
        s.bytes.swap(out);
    }

    if (s.uncompressed) {
        std::vector<uint8_t> verbatim;

        if (!LoadStoredBytes(physicalPath, s.off, s.storedLen, verbatim)) {
            s.failed = true;
            MCLA_LOG_WARN("MEMBER-EXPAND-VERBATIM-READ-FAIL off={:08X} stored={} "
                          "(no positional read of the packfile and no other correct "
                          "source; the span loses rather than serve the window's "
                          "bytes)",
                          s.off, s.storedLen);
            return;
        }
        MCLA_LOG_WARN("MEMBER-EXPAND-VERBATIM off={:08X} stored={} head={:08X} "
                      "(stored == logical: served byte-for-byte, not inflated)",
                      s.off, verbatim.size(), BeHead32(verbatim));
        s.bytes.swap(verbatim);
    }

    if (s.logicalLen != 0 && s.bytes.size() != s.logicalLen) {
        s.failed = true;
        MCLA_LOG_WARN("MEMBER-EXPAND-SIZE off={:08X} stored={} expanded={} "
                      "logical={} (guest w1 not reproduced; served as stored)",
                      s.off, s.storedLen, s.bytes.size(), s.logicalLen);
        return;
    }
    if (s.logicalLen == 0) {

        if (s.bytes.size() != s.storedLen) {
            s.failed = true;
            MCLA_LOG_WARN("MEMBER-EXPAND-SIZE off={:08X} stored={} expanded={} "
                          "(no guest w1; in-place refused)",
                          s.off, s.storedLen, s.bytes.size());
            return;
        }
        s.logicalLen = s.storedLen;
    }
    s.resolved = true;

    if (!s.overrunNamed && s.bytes.size() > s.storedLen) {
        s.overrunNamed = true;
        MCLA_LOG_WARN("MEMBER-EXPAND-OVERRUN off={:08X} stored={} expanded={} "
                      "overrun={} logical={} packfile='{}' (this member's "
                      "expansion exceeds its own stored extent by {} byte(s): the "
                      "surplus is the member's LOGICAL TAIL, it is not the "
                      "member's byte at any file offset, and it may be written "
                      "into a window only when the member is the window's owner "
                      "-- see MEMBER-SPAN-TAIL-VETO for the windows where that "
                      "was not so)",
                      s.off, s.storedLen, s.bytes.size(),
                      s.bytes.size() - s.storedLen, s.logicalLen, s.packfile,
                      s.bytes.size() - s.storedLen);
    }

    const uint64_t w0 = s.off & ~static_cast<uint64_t>(0x7FFF);
    const uint64_t w1 = (s.off + s.logicalLen - 1) & ~static_cast<uint64_t>(0x7FFF);
    MCLA_LOG_WARN("MEMBER-EXPAND off={:08X} stored={} expanded={} nl={} "
                  "logical={} straddle32K={}",
                  s.off, s.storedLen, s.bytes.size(), CountNewlines(s.bytes),
                  s.logicalLen, w0 != w1 ? 1 : 0);
}

bool SpanImageIsRpf3(const ExpandedSpan& s) {
    return s.bytes.size() >= 4 && s.bytes[0] == 'R' && s.bytes[1] == 'P' &&
           s.bytes[2] == 'F' && s.bytes[3] == '3';
}

bool ApplyExpandedSpans(const std::string& physical_path, uint8_t* win,
                        uint64_t winOff, uint64_t winLen,
                        uint64_t readMemberOff) {

    static const bool s_noExpand = [] { const char* e = std::getenv("MCLA_EXPAND"); return !(e && e[0] == '1'); }();
    if (s_noExpand || physical_path.empty() || win == nullptr || winLen == 0) {
        return false;
    }
    const std::string packKey = PackKeyOf(physical_path);
    const uint64_t winEnd = winOff + winLen;
    std::lock_guard<std::mutex> lk(g_expMtx);
    if (g_expSpans.empty()) return false;

    const ExpandedSpan* owner = nullptr;
    const ExpandedSpan* headStored = nullptr;

    const ExpandedSpan* tailVeto = nullptr;
    TailClaim vetoClaim = TailClaim::kInStoredRange;

    ExpandedSpan* barred = nullptr;
    for (auto& s : g_expSpans) {
        if (s.failed || !SpanMatchesPack(s, packKey)) continue;
        const uint64_t logicalEnd =
            s.off + (s.logicalLen != 0 ? s.logicalLen : s.storedLen);
        if (s.off <= winOff && winOff < logicalEnd) {

            ResolveSpan(s, physical_path, win, winOff, winLen);
            if (!s.resolved) {

                if (barred == nullptr || s.off > barred->off) barred = &s;
            } else if (owner == nullptr || s.off > owner->off) {
                owner = &s;
            }
        }
        if (s.off < winOff && winOff < s.off + s.storedLen) {
            if (headStored == nullptr || s.off > headStored->off) headStored = &s;
        }
    }

    const bool unAliasGate = (owner != nullptr && SpanImageIsRpf3(*owner));

    const ExpandedSpan* ownerlessGrant = nullptr;
    if (owner == nullptr) {
        const ExpandedSpan* firstStart = nullptr;
        for (auto& s : g_expSpans) {
            if (s.failed || !SpanMatchesPack(s, packKey)) continue;
            if (!(winOff < s.off && s.off < winEnd)) continue;
            ResolveSpan(s, physical_path, win, winOff, winLen);
            if (!s.resolved) continue;
            if (firstStart == nullptr || s.off < firstStart->off) firstStart = &s;
        }
        if (firstStart != nullptr) {

            const uint64_t tailLo = firstStart->off + firstStart->storedLen;
            const uint64_t tailHi =
                firstStart->off +
                (firstStart->logicalLen != 0 ? firstStart->logicalLen
                                             : firstStart->storedLen);
            bool tailClear = true;
            for (auto& s : g_expSpans) {
                if (&s == firstStart) continue;
                if (!SpanMatchesPack(s, packKey)) continue;

                if (s.off < tailHi && tailLo < s.off + s.storedLen) {
                    tailClear = false;
                    break;
                }
            }
            if (tailClear) ownerlessGrant = firstStart;
        }
    }
    if (unAliasGate) {
        const ExpandedSpan* unaliased = nullptr;
        const ExpandedSpan* firstStart = nullptr;
        for (auto& s : g_expSpans) {
            if (s.failed || !SpanMatchesPack(s, packKey)) continue;
            const uint64_t logicalEnd =
                s.off + (s.logicalLen != 0 ? s.logicalLen : s.storedLen);
            const bool coversHead = (s.off <= winOff && winOff < logicalEnd);
            const bool startsInside = (winOff < s.off && s.off < winEnd);
            if (!coversHead && !startsInside) continue;
            ResolveSpan(s, physical_path, win, winOff, winLen);
            if (!s.resolved) continue;
            if (startsInside &&
                (firstStart == nullptr || s.off < firstStart->off))
                firstStart = &s;
            if (unaliased == nullptr || s.off > unaliased->off) unaliased = &s;
        }
        owner = (firstStart != nullptr) ? firstStart : unaliased;
    } else if (ownerlessGrant != nullptr) {

        owner = ownerlessGrant;
        MCLA_LOG_WARN(
            "SPAN-OWNERLESS-GRANT off={:08X} stored={} logical={} "
            "window=[{:08X},{:08X}) tailFrom={:08X} (this window's head is "
            "covered by NO registered member, and this member BEGINS inside "
            "it, so the pass-1 election could not name it and it would "
            "otherwise be served as its own stored extent alone -- "
            "src/fs/vfs_rpf.cpp ApplyExpandedSpans; the tail is granted only "
            "because no other registered member's stored range lies inside "
            "[off+stored, off+logical))",
            owner->off, owner->storedLen, owner->logicalLen, winOff, winEnd,
            owner->off + owner->storedLen);
    }

    if (owner != nullptr) {
        vetoClaim = ClassifyTailClaim(g_expSpans, *owner, winOff, packKey,
                                      readMemberOff);
        if (vetoClaim == TailClaim::kBoundaryByte ||
            vetoClaim == TailClaim::kNeighbour ||
            vetoClaim == TailClaim::kReadMemberHead) {
            tailVeto = owner;
            owner = nullptr;
        }
    }
    if (tailVeto != nullptr) {
        const uint32_t overrun = tailVeto->bytes.size() > tailVeto->storedLen
                                     ? static_cast<uint32_t>(tailVeto->bytes.size() -
                                                             tailVeto->storedLen)
                                     : 0u;
        const bool boundary = (vetoClaim == TailClaim::kBoundaryByte);
        const bool readHead = (vetoClaim == TailClaim::kReadMemberHead);
        MCLA_LOG_WARN("MEMBER-SPAN-TAIL-VETO off={:08X} stored={} logical={} "
                      "expanded={} overrun={} window=[{:08X},{:08X}) headBeyond="
                      "StoredEnd={} claim={} readMemberOff={:08X} (this member's "
                      "LOGICAL TAIL reached past its own last file byte into a "
                      "window the guest was reading for a different member: {} "
                      "-- the window is served from the file unchanged and no span "
                      "writes into it)",
                      tailVeto->off, tailVeto->storedLen, tailVeto->logicalLen,
                      tailVeto->bytes.size(), overrun, winOff, winEnd,
                      winOff - (tailVeto->off + tailVeto->storedLen),
                      boundary ? "boundary-byte"
                               : (readHead ? "read-member-head"
                                           : "neighbour-stored-range"),
                      readMemberOff,
                      boundary
                          ? "the head IS this member's stored-end boundary byte, "
                            "so it belongs to whatever the packer placed next"
                          : (readHead
                                 ? "the head is the FIRST BYTE of the member the "
                                   "caller is reading (this one is not yet "
                                   "registered -- MarkMemberExpandedIn is step 6 "
                                   "and this read is step 2), so a tail that "
                                   "reaches it is writing into another member's "
                                   "window and not into its own stream"
                                 : "a resolved neighbour's stored range covers "
                                   "the head"));
    }

    if (owner != nullptr) {
        const uint64_t ownerEnd = owner->off +
                                 (owner->logicalLen != 0 ? owner->logicalLen
                                                         : owner->storedLen);
        for (auto& v : g_expSpans) {
            if (&v == owner || v.failed || v.off == owner->off) continue;
            if (!SpanMatchesPack(v, packKey)) continue;

            if (v.off < owner->off || v.off >= ownerEnd) continue;

            ResolveSpan(v, physical_path, win, winOff, winLen);
            if (!v.resolved) continue;
            if (v.off >= winEnd) continue;
            const uint64_t key =
                (owner->off << 32) | (v.off & 0xFFFFFFFFull);
            if (std::find(g_aliasNamed.begin(), g_aliasNamed.end(), key) !=
                g_aliasNamed.end())
                continue;
            g_aliasNamed.push_back(key);

            const bool archive = SpanImageIsRpf3(*owner);
            MCLA_LOG_WARN(
                "MEMBER-SPAN-ALIAS owner={:08X} stored={} logical={} "
                "publishedEnd={:08X} victim={:08X} victimStored={} "
                "victimLogical={} window=[{:08X},{:08X}) "
                "ownerImageIsArchive={} (a DIFFERENT member's data offset "
                "falls inside this member's PUBLISHED logical extent, so the "
                "decompressed image is being served at an address the file has "
                "already assigned to that other member; the victim "
                "corroborated, its own stored bytes produce its own declared "
                "logical length, and the two disagree byte for byte at that "
                "address -- NAMED, NOT RESOLVED: no byte is changed here)",
                owner->off, owner->storedLen, owner->logicalLen, ownerEnd,
                v.off, v.storedLen, v.logicalLen, winOff, winEnd,
                archive ? 1 : 0);
        }
    }

    uint32_t refused = 0;
    uint64_t firstRefused = 0;
    uint32_t written = 0;

    uint64_t ownerTailLimit = 0;
    for (auto& s : g_expSpans) {
        if (s.failed || !SpanMatchesPack(s, packKey)) continue;
        const bool isOwner = (&s == owner);

        const uint64_t storedEnd = s.off + s.storedLen;
        const uint64_t limit =
            isOwner ? s.off + (s.logicalLen != 0 ? s.logicalLen : s.storedLen)
                    : storedEnd;
        if (isOwner) ownerTailLimit = limit;

        if (limit <= winOff || s.off >= winEnd) continue;

        ResolveSpan(s, physical_path, win, winOff, winLen);
        if (!s.resolved) continue;

        if (owner != nullptr && !isOwner) {
            if (refused == 0) firstRefused = s.off;
            ++refused;
            continue;
        }

        const uint64_t i0 = std::max(s.off, winOff);
        const uint64_t i1 = std::min(limit, winEnd);
        if (i0 >= i1) continue;
        const uint64_t src0 = i0 - s.off;
        uint64_t n = i1 - i0;
        if (src0 >= s.bytes.size()) continue;
        if (n > s.bytes.size() - src0) n = s.bytes.size() - src0;
        std::memcpy(win + (i0 - winOff), s.bytes.data() + src0,
                    static_cast<size_t>(n));
        ++written;
    }

    if (owner != nullptr && written != 0) {
        MCLA_LOG_WARN("MEMBER-SPAN-OWNER off={:08X} stored={} logical={} "
                      "window=[{:08X},{:08X}) bytes={} refused={} firstRefused="
                      "{:08X} tail={:08X} (one window, one owner: the window is "
                      "this member's logical stream, so no other span may write "
                      "into it; `tail` is the owner's write limit and is its own "
                      "off+logical on every row -- the F-693 tail cap is reverted, "
                      "so `tail` differing from off+logical means a cap is back)",
                      owner->off, owner->storedLen, owner->logicalLen, winOff,
                      winEnd, written, refused, firstRefused, ownerTailLimit);
    } else if (owner != nullptr) {
        MCLA_LOG_WARN("MEMBER-SPAN-OWNER-UNRESOLVED off={:08X} stored={} "
                      "logical={} window=[{:08X},{:08X}) refused={} (the owner "
                      "is registered but did not resolve; window served as it "
                      "stands)", owner->off, owner->storedLen,
                      owner->logicalLen, winOff, winEnd, refused);
    }

    if (barred != nullptr && !barred->named) {
        barred->named = true;

        const ExpandedSpan* win2 = nullptr;
        for (const auto& s : g_expSpans) {
            if (s.failed || !s.resolved || !SpanMatchesPack(s, packKey)) continue;
            if (s.off <= winOff && winOff < s.off +
                    (s.logicalLen != 0 ? s.logicalLen : s.storedLen) &&
                (win2 == nullptr || s.off > win2->off)) {
                win2 = &s;
            }
        }
        MCLA_LOG_WARN("MEMBER-SPAN-IMPLAUSIBLE off={:08X} stored={} logical={} "
                      "ratio={} packfile='{}' window=[{:08X},{:08X}) winner={} "
                      "(stored length NOT corroborated: the stored bytes at this "
                      "offset do not produce this member's own logical length, "
                      "so the on-disk extent it implies is fiction. Barred from "
                      "owning; its file is served as it lies on disk, which is "
                      "all the host can do for a container it cannot decode)",
                      barred->off, barred->storedLen, barred->logicalLen,
                      (barred->logicalLen != 0)
                          ? (static_cast<double>(barred->storedLen) /
                             static_cast<double>(barred->logicalLen))
                          : 0.0,
                      barred->packfile, winOff, winEnd,
                      (win2 != nullptr) ? win2->off : 0ull);
        if (win2 == nullptr) {
            MCLA_LOG_WARN("MEMBER-SPAN-IMPLAUSIBLE-NOWINNER off={:08X} "
                          "window=[{:08X},{:08X}) (no member reproduced its own "
                          "logical length for this head byte: winner=NONE, the "
                          "window is served from the file unchanged)",
                          barred->off, winOff, winEnd);
        }
    }

    if (barred != nullptr) {
        MCLA_LOG_WARN("MEMBER-SPAN-OWNER-BARRED barredOff={:08X} barredStored={} "
                      "barredLogical={} window=[{:08X},{:08X}) winner={} "
                      "refused={} (the innermost member whose logical range "
                      "covers this window head could not produce its own body, "
                      "so it is not the owner: the window falls through to the "
                      "no-owner path and every span that DID reproduce writes "
                      "only its own stored bytes)",
                      barred->off, barred->storedLen, barred->logicalLen, winOff,
                      winEnd, (owner != nullptr) ? owner->off : 0ull, refused);
    }

    if (owner != nullptr && written == 0) {
        MCLA_LOG_WARN("MEMBER-SPAN-REFUSE off={:08X} stored={} logical={} "
                      "window=[{:08X},{:08X}) bytes=0 (the owner is registered "
                      "and corroborated but nothing in its image covers this "
                      "window; served from the file unchanged, NOT zero-filled)",
                      owner->off, owner->storedLen, owner->logicalLen, winOff,
                      winEnd);
    }

    if (headStored != nullptr && headStored != owner) {
        MCLA_LOG_WARN("MEMBER-SPAN-START-INSIDE head={:08X} headStoredOwner="
                      "{:08X} stored={} logical={} windowOwner={:08X} logical={} "
                      "window=[{:08X},{:08X}) written={} refused={} (the window "
                      "begins inside a different member's stored range than the "
                      "stream it is part of: refused, src/fs/vfs_rpf.cpp "
                      "ApplyExpandedSpans)",
                      winOff, headStored->off, headStored->storedLen,
                      headStored->logicalLen, (owner != nullptr) ? owner->off : 0ull,
                      (owner != nullptr) ? owner->logicalLen : 0u, winOff, winEnd,
                      written, refused);
    }
    return written != 0;
}
}

TailClaim ClassifyTailClaim(const std::vector<ExpandedSpan>& spans,
                            const ExpandedSpan& s, uint64_t head,
                            const std::string& packKey,
                            uint64_t readMemberOff) {
    const uint64_t storedEnd = s.off + s.storedLen;
    if (head < storedEnd) return TailClaim::kInStoredRange;
    if (head == storedEnd) return TailClaim::kBoundaryByte;
    for (const auto& t : spans) {
        if (&t == &s || t.failed || !t.resolved) continue;
        if (!SpanMatchesPack(t, packKey)) continue;
        if (t.off <= head && head < t.off + t.storedLen) return TailClaim::kNeighbour;
    }

    if (readMemberOff != 0 && head == readMemberOff && head > storedEnd) {
        return TailClaim::kReadMemberHead;
    }

    if (head > storedEnd) {
        const auto it = g_tocStarts.find(packKey);
        if (it != g_tocStarts.end() &&
            std::binary_search(it->second.begin(), it->second.end(), head))
            return TailClaim::kReadMemberHead;
    }
    return TailClaim::kContinuation;
}

void RegisterTocMemberStarts(const std::string& packfile,
                             std::vector<uint64_t> starts) {
    std::sort(starts.begin(), starts.end());
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    std::lock_guard<std::mutex> lk(g_expMtx);
    g_tocStarts[PackKeyOf(packfile)] = std::move(starts);
}
void MarkMemberExpandedIn(const std::string& packfile, uint64_t offset,
                          uint32_t storedLen, uint32_t logicalLen) {
    if (offset == 0 || storedLen > 0x1000000u || logicalLen > 0x1000000u) return;
    if (storedLen == 0 && logicalLen == 0) return;
    std::lock_guard<std::mutex> lk(g_expMtx);
    const std::string key = PackKeyOf(packfile);
    for (auto& s : g_expSpans) {
        if (s.off == offset && SpanMatchesPack(s, key) &&
            (s.packfile == key || s.packfile.empty() || key.empty())) {

            if (logicalLen != 0) {
                s.logicalLen = logicalLen;
                if (storedLen != 0) s.storedLen = storedLen;
                if (s.logicalLen == s.storedLen) s.uncompressed = true;
                s.resolved = false;
                s.bytes.clear();
            }
            return;
        }
    }
    ExpandedSpan e;
    e.packfile = key;
    e.off = offset;
    e.storedLen = storedLen != 0 ? storedLen : logicalLen;
    e.logicalLen = logicalLen;

    e.uncompressed = (storedLen != 0 && storedLen == logicalLen);
    g_expSpans.push_back(std::move(e));

    const ExpandedSpan& n = g_expSpans.back();
    const uint64_t nEnd = n.off + n.storedLen;
    for (const auto& s : g_expSpans) {
        if (&s == &n) continue;
        if (!SpanMatchesPack(s, key)) continue;
        const uint64_t sEnd = s.off + s.storedLen;
        if (n.off >= sEnd || s.off >= nEnd) continue;

        static std::atomic<uint32_t> s_spanOv{0};
        if (!VfsTraceEnabled()) continue;
        const uint32_t sn = s_spanOv.fetch_add(1) + 1;
        if (sn > 16 && (sn % 4096) != 0) continue;
        const uint64_t first = std::max(n.off, s.off);
        const ExpandedSpan* w = nullptr;
        for (const auto& t : g_expSpans) {
            const uint64_t e = t.off + (t.logicalLen != 0 ? t.logicalLen
                                                          : t.storedLen);
            if (t.off <= first && first < e && (w == nullptr || t.off > w->off)) {
                w = &t;
            }
        }
        MCLA_LOG_WARN("MEMBER-SPAN-OVERLAP newOff={:08X} newStored={} "
                      "newLogical={} newPack='{}' overOff={:08X} overStored={} "
                      "overLogical={} overPack='{}' contestedFrom={:08X} "
                      "winner={:08X} (two registered members' on-disk extents "
                      "intersect; the serve rule gives the contested bytes to "
                      "the innermost span covering them, and the winner's "
                      "ability to produce them is verified at the first read -- "
                      "src/fs/vfs_rpf.cpp MarkMemberExpandedIn)",
                      n.off, n.storedLen, n.logicalLen, n.packfile, s.off,
                      s.storedLen, s.logicalLen, s.packfile, first,
                      (w != nullptr) ? w->off : 0ull);
    }
}

namespace {

std::mutex g_orphanMtx;
std::map<std::string,
         std::vector<std::pair<std::string, std::pair<uint32_t, uint32_t>>>>
    g_orphanMembers;

}

std::shared_ptr<NestedRpfArchive> FindNestedRpf(const std::string& name) {
    const std::string key = NormalizeNestedKey(name);
    std::lock_guard<std::mutex> lk(g_nestedMtx);
    auto it = g_nested.find(key);
    return (it == g_nested.end()) ? nullptr : it->second;
}

bool SplitNestedPath(const std::string& path, std::string* archive,
                     std::string* inner) {
    if (archive == nullptr || inner == nullptr) return false;
    const std::string norm = NormalizeNestedKey(path);

    size_t pos = 0;
    size_t dot = std::string::npos;
    while ((pos = norm.find(".rpf", pos)) != std::string::npos) {
        const size_t end = pos + 4;
        if (pos > 0 && norm[pos - 1] != '/' &&
            (end == norm.size() || norm[end] == '/')) {
            dot = pos;
            break;
        }
        pos = end;
    }
    if (dot == std::string::npos) return false;
    const size_t slash = norm.find('/', dot);
    if (slash == std::string::npos) {
        *archive = norm;
        inner->clear();
        return !norm.empty();
    }
    *archive = norm.substr(0, slash);
    *inner = norm.substr(slash + 1);
    return !archive->empty();
}

void RegisterNestedRpf(const std::string& packfile, const std::string& name,
                       uint64_t storedOffset, uint32_t storedLen,
                       uint32_t logicalLen) {
    if (storedOffset == 0 || storedLen == 0 || logicalLen == 0) return;

    std::string outer = packfile;
    if (outer.empty() || outer.find(':') == std::string::npos) {
        const std::string bare = outer;
        const std::string gd = RpfVirtualFileSystem::Instance().GameDataRoot();
        static const char* kFallbacks[] = {"game_data", "..", "."};
        std::error_code ec;
        if (!gd.empty() && std::filesystem::exists(
                                std::filesystem::path(gd) / bare, ec)) {
            outer = (std::filesystem::path(gd) / bare).generic_string();
        } else {
            for (const char* dir : kFallbacks) {
                const auto candidate = std::filesystem::path(dir) / bare;
                if (std::filesystem::exists(candidate, ec)) {
                    outer = candidate.generic_string();
                    break;
                }
            }
        }
    }
    if (outer.empty() || !std::filesystem::exists(outer)) {
        MCLA_LOG_WARN("VFS: nested packfile skipped -- missing outer host file "
                      "name='{}' outer='{}' (the member cannot be inflated)",
                      name, outer);
        return;
    }

    const std::string key = NormalizeNestedKey(name);
    std::lock_guard<std::mutex> lk(g_nestedMtx);
    auto it = g_nested.find(key);
    if (it != g_nested.end()) {

        if (logicalLen != 0 && it->second->logical_length() == 0) {
            it->second->ResetContract(storedOffset, storedLen, logicalLen);
            (void)it->second->Materialize();
        }
        return;
    }
    auto archive = std::make_shared<NestedRpfArchive>(name, outer, storedOffset,
                                                     storedLen, logicalLen);

    g_nested[key] = std::move(archive);

    {
        std::lock_guard<std::mutex> olk(g_orphanMtx);
        auto it = g_orphanMembers.find(key);
        if (it != g_orphanMembers.end()) {
            MCLA_LOG_WARN("NESTED-MEMBER-REPLAY archive='{}' records={}", key,
                          it->second.size());
            for (const auto& rec : it->second) {
                g_nested[key]->RecordMember(rec.first, rec.second.first,
                                            rec.second.second);
            }
            g_orphanMembers.erase(it);
        }
    }
}

void RegisterNestedMember(const std::string& name, const std::string& path,
                          uint32_t logicalLen, uint32_t storedLen) {
    std::string archive;
    std::string inner;
    if (!SplitNestedPath(path, &archive, &inner) || inner.empty()) return;
    if (logicalLen == 0) return;

    std::lock_guard<std::mutex> lk(g_nestedMtx);
    auto it = g_nested.find(archive);
    if (it == g_nested.end()) {

        std::lock_guard<std::mutex> olk(g_orphanMtx);
        g_orphanMembers[archive].push_back({inner, {logicalLen, storedLen}});
        return;
    }
    it->second->RecordMember(inner, logicalLen, storedLen);
    static std::atomic<uint32_t> s_nestedMembers{0};
    const uint32_t n = s_nestedMembers.fetch_add(1) + 1;
    if (n <= 8 || (n % 500) == 0) {
        MCLA_LOG_WARN("NESTED-MEMBER #{} archive='{}' inner='{}' logical={} "
                      "stored={}",
                      n, archive, inner, logicalLen, storedLen);
    }
}

namespace {

constexpr uint64_t kReadAtFirstN = 16;
constexpr uint64_t kReadAtEveryN = 4096;

bool IsAlwaysLoggedNestedPath(const std::string& vpath) {
    return vpath.find("xarchive_bootscripts.rpf") != std::string::npos ||
           vpath.find("xarchive_cameratune.rpf") != std::string::npos ||
           vpath.find("xarchive_carconfigs.rpf") != std::string::npos;
}

std::string Head16Hex(const void* buffer, uint64_t bytes) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    if (buffer == nullptr || bytes == 0) return out;
    const uint8_t* p = static_cast<const uint8_t*>(buffer);
    const uint64_t n = std::min<uint64_t>(16, bytes);
    out.reserve(static_cast<size_t>(n) * 2);
    for (uint64_t i = 0; i < n; ++i) {
        out.push_back(kHex[p[i] >> 4]);
        out.push_back(kHex[p[i] & 0x0F]);
    }
    return out;
}

std::atomic<uint64_t> g_readAtTotal{0};
std::atomic<uint64_t> g_readAtHandle{0};
std::atomic<uint64_t> g_readAtNested{0};
std::atomic<uint64_t> g_readAtFallback{0};

std::atomic<uint64_t> g_readAtDropped{0};
std::mutex g_readAtTraceMtx;
std::map<std::string, uint64_t> g_readAtPerPath;

bool WindowInsideRegisteredSpan(const std::string& packKey, uint64_t head) {
    if (packKey.empty()) return false;
    std::lock_guard<std::mutex> lk(g_expMtx);
    for (const auto& s : g_expSpans) {
        if (s.failed || s.logicalLen == 0) continue;
        if (!SpanMatchesPack(s, packKey)) continue;
        if (s.off <= head && head < s.off + s.logicalLen) return true;
    }
    return false;
}

class ReadAtBranchTrace {
public:
    explicit ReadAtBranchTrace(
        const RpfVirtualFileSystem::OpenFileHandle& file, uint64_t offset,
        uint64_t size, void* buffer, uint64_t& bytes_read)
        : vpath_(file.virtual_path),
          packKey_(PackKeyOf(file.physical_path)),
          offset_(offset), size_(size),
          handle_(file.handle != nullptr),
          nested_(file.handle == nullptr && file.nested_rpf != nullptr),
          rawPositional_(file.raw_positional),
          readMemberOff_(file.read_member_off),
          spanRan_(false), buffer_(buffer), bytes_read_(bytes_read) {}

    void set_span_ran(bool v) { spanRan_ = v; }

    ~ReadAtBranchTrace() {

        const uint64_t call = g_readAtTotal.fetch_add(1) + 1;

        if (handle_) g_readAtHandle.fetch_add(1, std::memory_order_relaxed);
        else if (nested_) g_readAtNested.fetch_add(1, std::memory_order_relaxed);
        else g_readAtFallback.fetch_add(1, std::memory_order_relaxed);

        if (!VfsTraceEnabled()) return;

        const char* branch = handle_ ? "handle" : (nested_ ? "nested" : "fallback");
        const bool always = IsAlwaysLoggedNestedPath(vpath_);

        uint64_t seen = 0;
        {
            std::lock_guard<std::mutex> lk(g_readAtTraceMtx);
            seen = ++g_readAtPerPath[vpath_];
        }

        if ((call % kReadAtEveryN) == 0) {
            MCLA_LOG_WARN("READAT-TOTAL call={} handle={} nested={} fallback={} "

                          "(every {}th call, UNSAMPLED: the branch rows are "
                          "rate-limited per path and a sample must not be read as "
                          "the whole -- F-054)",
                          call, g_readAtHandle.load(std::memory_order_relaxed),
                          g_readAtNested.load(std::memory_order_relaxed),
                          g_readAtFallback.load(std::memory_order_relaxed),
                          kReadAtEveryN);
        }

        if (!always && seen > kReadAtFirstN && (seen % kReadAtEveryN) != 0 &&
            !WindowInsideRegisteredSpan(packKey_, offset_)) {

            const uint64_t dropN =
                g_readAtDropped.fetch_add(1, std::memory_order_relaxed) + 1;
            if (dropN <= 1024 || (dropN % 4096) == 0) {
                MCLA_LOG_WARN(
                    "READAT-DROP #{} call={} seen={} path='{}' off={:08X} req={} "
                    "got={} raw_positional={} "
                    "(row suppressed by the per-path limiter: seen>{} && seen%{}!=0"
                    " && out-of-span. The read itself COMPLETED -- this line, not "
                    "an absent branch row, is the evidence for its offset)",
                    dropN, call, seen, vpath_, offset_, size_, bytes_read_,
                    rawPositional_ ? 1 : 0, kReadAtFirstN, kReadAtEveryN);
            }
            return;
        }

        MCLA_LOG_WARN("READAT-BRANCH #{} call={} branch={} path='{}' off={:08X} "
                      "req={} got={} raw_positional={} read_member_off={:08X} "
                      "handle_nested={} span_ran={} head16={} "
                      "(branch is derived from the function's own `if`s, in the "
                      "order it tests them: handle = file.handle non-null, nested "
                      "= nested_rpf non-null, fallback = neither. span_ran=1 means "
                      "ApplyExpandedSpans wrote into THIS buffer, so on the handle "
                      "branch these bytes are spliced BY DESIGN and a "
                      "delivered-vs-re-read firstDiff would read -1 on exactly the "
                      "broken windows -- the branch name is the measurement, not "
                      "the bytes. read_member_off is reported as it is found. The "
                      "blanket claim that used to stand here -- that it is 0 on "
                      "every call -- is FALSE and was measured false: on w720.log "
                      "54 of 292 rows carry a non-zero value and every one of "
                      "those 54 is raw_positional=1 with span_ran=0. What is true "
                      "is the narrower statement the span machinery rests on: it "
                      "is 0 on every call that RUNS the span table, because the "
                      "handle branch returns before the span table on exactly "
                      "those 54 rows -- both call sites here are under `if (!file."
                      "raw_positional)` -- and the two gpu_device.cpp sites that "
                      "assign it, :2946 and :22763, each set raw_positional on "
                      "the immediately preceding line",
                      seen, call, branch, vpath_, offset_, size_, bytes_read_,
                      rawPositional_ ? 1 : 0, readMemberOff_,
                      nested_ ? 1 : 0, spanRan_ ? 1 : 0,
                      Head16Hex(buffer_, bytes_read_));
    }

private:
    const std::string vpath_;
    const std::string packKey_;
    const uint64_t offset_;
    const uint64_t size_;
    const bool handle_;
    const bool nested_;
    const bool rawPositional_;
    const uint64_t readMemberOff_;
    bool spanRan_;
    const void* buffer_;
    uint64_t& bytes_read_;
};

}

bool RpfVirtualFileSystem::ReadFileAt(OpenFileHandle& file, uint64_t offset,
                                      void* buffer, uint64_t size,
                                      uint64_t& bytes_read) {

    std::unique_lock<VfsInstrMutex> lock(m_mutex);
    bytes_read = 0;

    ReadAtBranchTrace trace(file, offset, size, buffer, bytes_read);
    if (file.handle) {

        if (size == 0) return true;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD got = 0;
        if (!::ReadFile(static_cast<HANDLE>(file.handle), buffer,
                        static_cast<DWORD>(size), &got, &ov))
            return false;
        bytes_read = got;

        if (!file.raw_positional && !file.physical_path.empty()) {
            const bool ran = ApplyExpandedSpans(
                file.physical_path, static_cast<uint8_t*>(buffer), offset,
                bytes_read, file.read_member_off);

            trace.set_span_ran(ran);
        }
        return got == size;
    }

    if (file.nested_rpf) {
        if (size == 0) return true;
        std::shared_ptr<NestedRpfArchive> nested = file.nested_rpf;
        lock.unlock();
        if (!nested->Materialize()) {
            MCLA_LOG_WARN("VFS: nested read of '{}' at {} failed: {}",
                          file.virtual_path, offset, nested->error());
            return false;
        }
        if (!nested->Read(offset, buffer, static_cast<size_t>(size))) {

            bytes_read = 0;
            const uint64_t remaining =
                (offset < nested->image().size())
                    ? nested->image().size() - offset
                    : 0;
            if (remaining != 0 && remaining < size) {
                nested->Read(offset, buffer, static_cast<size_t>(remaining));
                bytes_read = remaining;
            }
            return bytes_read != 0;
        }
        bytes_read = size;
        return true;
    }

    lock.unlock();
    file.position = offset;
    const bool ok = ReadFile(file, buffer, size, bytes_read);
    if (ok && !file.raw_positional && !file.physical_path.empty()) {
        const bool ran = ApplyExpandedSpans(
            file.physical_path, static_cast<uint8_t*>(buffer), offset,
            bytes_read, file.read_member_off);
        trace.set_span_ran(ran);
    }
    return ok;
}

bool RpfVirtualFileSystem::CloseFile(OpenFileHandle& file) {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    if (file.handle) {
        auto cache_it = m_real_handle_cache.find(file.physical_path);
        if (cache_it != m_real_handle_cache.end()) {
            if (--cache_it->second.refcount == 0) {
                CloseHandle(static_cast<HANDLE>(cache_it->second.handle));
                m_real_handle_cache.erase(cache_it);
            }
        } else {
            CloseHandle(static_cast<HANDLE>(file.handle));
        }
        file.handle = nullptr;
    }

    if (file.handle_id != 0) {
        m_open_files.erase(file.handle_id);
        file.handle_id = 0;
    }
    file.virtual_rpf.reset();

    file.nested_rpf.reset();
    return true;
}

bool RpfVirtualFileSystem::ListDirectory(const std::string& virtual_path, std::vector<std::string>& entries) const {
    std::lock_guard<VfsInstrMutex> lock(m_mutex);
    std::string norm = NormalizePath(virtual_path);
    auto mit = m_mod_overrides.find(norm);
    auto bit = m_file_index.find(norm);
    const bool mod_dir = mit != m_mod_overrides.end() && mit->second.is_directory;
    const bool base_dir = bit != m_file_index.end() && bit->second.is_directory;
    if (!mod_dir && !base_dir) {
        return false;
    }
    entries.clear();
    if (base_dir) {
        entries = bit->second.children;
    }
    if (mod_dir) {
        for (const auto& name : mit->second.children) {
            if (std::find(entries.begin(), entries.end(), name) == entries.end()) {
                entries.push_back(name);
            }
        }
    }
    return true;
}

}
