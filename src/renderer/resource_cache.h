#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <vector>

namespace mcla::native {

enum class ResourceKind : uint8_t {
    Unknown = 0,
    Buffer,
    Texture,
    RenderTarget,
    Upload,
};

const char* ResourceKindName(ResourceKind kind);

struct ResourceKey {
    ResourceKind kind = ResourceKind::Unknown;
    uint32_t guestAddress = 0;
    uint32_t byteSize = 0;
    uint32_t formatLayout = 0;
    uint64_t dataVersion = 0;

    bool operator==(const ResourceKey&) const = default;
};

struct ResourceKeyHash {
    std::size_t operator()(const ResourceKey& k) const noexcept;
};

struct ResourceEntry {
    uint64_t handle = 0;
    uint64_t uploadedVersion = 0;
    bool isRenderTarget = false;
};

class ResourceCache {
public:
    explicit ResourceCache(std::size_t maxEntries = 8192);

    ResourceEntry& Insert(const ResourceKey& key, const ResourceEntry& entry);

    bool Find(const ResourceKey& key, ResourceEntry& entry) const;

    bool NeedsUpload(const ResourceKey& key) const;

    std::size_t Size() const { return map_.size(); }
    void Clear();

private:
    std::size_t maxEntries_;
    std::vector<ResourceKey> order_;
    std::unordered_map<ResourceKey, ResourceEntry, ResourceKeyHash> map_;
};

uint64_t HashResourceKey(const ResourceKey& key);

struct TextureLayout {
    uint32_t dxgiFormat = 0;
    uint32_t blocksX = 0;
    uint32_t blocksY = 0;
    uint32_t bytesPerBlock = 0;
    uint32_t bpbLog2 = 0;
    uint32_t byteSize = 0;
    bool valid = false;
};

TextureLayout ComputeTextureLayout(uint32_t xenosFormat, uint32_t width,
                                   uint32_t height);

uint64_t HashTextureContent(const uint8_t* data, size_t size);

struct TextureCacheKey {
    uint64_t contentHash = 0;
    uint32_t guestAddress = 0;
    uint32_t payloadBytes = 0;
    uint32_t xenosFormat = 0;
    uint32_t importDxgiFormat = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depthOrArraySize = 1;
    uint32_t mipCount = 1;
    uint32_t hostFlags = 0;
    uint64_t dataVersion = 0;

    bool operator==(const TextureCacheKey&) const = default;
};

struct TextureCacheKeyHash {
    std::size_t operator()(const TextureCacheKey& k) const noexcept;
};

uint64_t HashTextureCacheKey(const TextureCacheKey& key);

enum class TextureResidency : uint8_t {
    Absent = 0,
    Resident,
    Pinned,
};

struct TextureCacheEntry {
    uint64_t handle = 0;
    uint64_t uploadedVersion = 0;
    uint32_t descriptorIndex = 0;
    uint32_t residentBytes = 0;
    uint32_t payloadBytes = 0;
    TextureResidency residency = TextureResidency::Resident;
    bool inFlight = false;
};

struct TextureCacheStats {
    uint64_t lookups = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t uploads = 0;
    uint64_t evictions = 0;
    uint64_t pinnedSkips = 0;
    uint64_t budgetRejects = 0;
    std::size_t entries = 0;
    uint64_t residentBytes = 0;
};

constexpr uint64_t kDefaultTextureCacheSoftBytes = 1024ull << 20;
constexpr uint64_t kDefaultTextureCacheHardBytes = 1280ull << 20;
constexpr std::size_t kDefaultTextureCacheMaxEntries = 16384;

class TextureCache {
public:
    explicit TextureCache(std::size_t maxEntries = kDefaultTextureCacheMaxEntries,
                          uint64_t softBytes = kDefaultTextureCacheSoftBytes,
                          uint64_t hardBytes = kDefaultTextureCacheHardBytes);

    void SetBudgets(uint64_t softBytes, uint64_t hardBytes) {
        softBytes_ = softBytes;
        hardBytes_ = hardBytes < softBytes ? softBytes : hardBytes;
    }

    bool Find(const TextureCacheKey& key, TextureCacheEntry& out,
              std::vector<TextureCacheKey>* evict = nullptr);

    struct EvictedTexture {
        TextureCacheKey key;
        TextureCacheEntry entry;
    };
    std::vector<EvictedTexture> Insert(const TextureCacheKey& key,
                                       const TextureCacheEntry& entry);

    void Clear();
    TextureCacheStats Stats() const { return stats_; }
    uint64_t ResidentBytes() const { return residentBytes_; }
    std::size_t Size() const { return map_.size(); }

private:
    struct Node {
        TextureCacheKey key;
        TextureCacheEntry entry;
    };
    void Touch(typename std::list<Node>::iterator it);

    using List = std::list<Node>;
    List lru_;
    std::unordered_map<TextureCacheKey, List::iterator, TextureCacheKeyHash> map_;

    std::size_t maxEntries_;
    uint64_t softBytes_;
    uint64_t hardBytes_;
    uint64_t residentBytes_ = 0;
    TextureCacheStats stats_{};
};

}
