#ifndef MCLA_ASSET_CACHE_H_
#define MCLA_ASSET_CACHE_H_

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace mcla_asset_cache {

inline const char* DirOverride() {
  const char* e = std::getenv("MCLA_ASSET_CACHE");
  return (e && *e) ? e : nullptr;
}

inline const std::string& Directory() {
  static std::string dir = []() -> std::string {
    std::string d;
    if (const char* o = DirOverride())
      d = o;
    if (d.empty()) {
#if defined(_WIN32)
      char exe[4096] = {0};
      const DWORD n = GetModuleFileNameA(nullptr, exe, (DWORD)sizeof(exe) - 1);
      if (n > 0 && n < sizeof(exe)) {
        std::string p(exe, n);
        const size_t cut = p.find_last_of("\\/");
        if (cut != std::string::npos) {
          const std::string beside = p.substr(0, cut) + "\\asset_cache";
          const DWORD attr = GetFileAttributesA(beside.c_str());
          if (attr != INVALID_FILE_ATTRIBUTES &&
              (attr & FILE_ATTRIBUTE_DIRECTORY))
            d = beside;
          else
            d = p.substr(0, cut) + "\\build\\asset_cache";
        }
      }
#endif
    }
    if (d.empty())
      d = "build/asset_cache";
    return d;
  }();
  return dir;
}

inline std::string Sanitise(const char* path) {
  std::string out;
  const char* p = path ? path : "";
  size_t run = 0;
  for (; *p; ++p) {
    const unsigned char c = (unsigned char)*p;
    const bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                      c == '-';
    if (keep) {
      if (run) {
        out += "__";
        run = 0;
      }
      out.push_back((char)c);
    } else {
      ++run;
    }
  }
  if (run)
    out += "__";
  return out;
}

inline std::string BlobPath(const char* path) {
  return Directory() + "\\blobs\\" + Sanitise(path) + ".bin";
}

inline bool MakeDir(const std::string& d) {
#if defined(_WIN32)
  if (CreateDirectoryA(d.c_str(), nullptr))
    return true;
  return GetLastError() == ERROR_ALREADY_EXISTS;
#else
  return mkdir(d.c_str(), 0777) == 0;
#endif
}

inline void EnsureDirs() {
  MakeDir(Directory());
  MakeDir(Directory() + "\\blobs");
}

inline bool Load(const char* path, uint32_t expected, std::vector<uint8_t>& out,
                 bool* sizeMismatch = nullptr) {
  if (sizeMismatch)
    *sizeMismatch = false;
  if (!path || expected == 0)
    return false;
  const std::string f = BlobPath(path);
  std::FILE* fp = std::fopen(f.c_str(), "rb");
  if (!fp)
    return false;
#if defined(_WIN32)
  if (_fseeki64(fp, 0, SEEK_END) != 0) {
    std::fclose(fp);
    return false;
  }
  const int64_t sz = _ftelli64(fp);
#else
  if (std::fseek(fp, 0, SEEK_END) != 0) {
    std::fclose(fp);
    return false;
  }
  const int64_t sz = static_cast<int64_t>(std::ftell(fp));
#endif
  if (sz < 0 || static_cast<uint64_t>(sz) != static_cast<uint64_t>(expected)) {
    std::fclose(fp);
    if (sizeMismatch)
      *sizeMismatch = true;
    return false;
  }
  out.resize((size_t)sz);
  std::fseek(fp, 0, SEEK_SET);
  const size_t got = std::fread(out.data(), 1, out.size(), fp);
  std::fclose(fp);
  if (got != out.size()) {
    out.clear();
    return false;
  }
  return true;
}

inline bool Store(const char* path, const std::vector<uint8_t>& body) {
  if (!path || body.empty())
    return false;
  EnsureDirs();
  const std::string f = BlobPath(path);
  static std::atomic<uint64_t> s_tmpSeq{0};
  const uint64_t seq = s_tmpSeq.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
  const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
  const unsigned long pid = 0;
#endif
  const std::string tmp =
      f + ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
  std::FILE* fp = std::fopen(tmp.c_str(), "wb");
  if (!fp)
    return false;
  const size_t put = std::fwrite(body.data(), 1, body.size(), fp);
  const bool flushed = (put == body.size()) && (std::fflush(fp) == 0);
  const bool closed = (std::fclose(fp) == 0);
  if (!flushed || !closed) {
    std::remove(tmp.c_str());
    return false;
  }
#if defined(_WIN32)
  if (!MoveFileExA(tmp.c_str(), f.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    std::remove(tmp.c_str());
    return false;
  }
#else
  if (std::rename(tmp.c_str(), f.c_str()) != 0) {
    std::remove(tmp.c_str());
    return false;
  }
#endif
  return true;
}

inline bool Ready() {
#if defined(_WIN32)
  const DWORD attr = GetFileAttributesA((Directory() + "\\blobs").c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
#else
  return true;
#endif
}

}

#endif
