#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace mcla::renderer {

struct ModTextureData {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba;
};

class ModTextureManager {
public:
    static ModTextureManager& Instance();

    void Configure(const std::filesystem::path& gameDataRoot, const std::filesystem::path& cacheRoot);

    std::shared_ptr<const ModTextureData> FindOverride(uint64_t contentHash, uint32_t guestAddr);

    void MaybeDumpTexture(uint64_t contentHash, uint32_t guestAddr,
                          uint32_t width, uint32_t height,
                          const uint8_t* pixels, size_t bytes, uint32_t dxgiFormat);
};

}
