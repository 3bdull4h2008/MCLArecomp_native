#include "renderer/mod_textures.h"
#include "logging.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace mcla::renderer {

namespace {

namespace fs = std::filesystem;

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool ParseHexU64(const std::string& s, size_t expectedLen, uint64_t& out) {
    if (s.size() != expectedLen) return false;
    uint64_t v = 0;
    for (char c : s) {
        uint64_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<uint64_t>(c - 'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    out = v;
    return true;
}

fs::path GetExeDir() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return fs::current_path();
    return fs::path(buf).parent_path();
}

fs::path s_gameDataRoot;
fs::path s_cacheRoot;

fs::path ResolveModsRoot() {
    const fs::path exeDir = GetExeDir();
    const fs::path gdMods = s_gameDataRoot.empty() ? exeDir / "game_data" / "mods" : s_gameDataRoot / "mods";
    std::error_code ec;
    if (fs::is_directory(gdMods, ec)) return gdMods;
    const fs::path directMods = exeDir / "mods";
    if (fs::is_directory(directMods, ec)) return directMods;
    return gdMods;
}

bool DecodeBmp(const fs::path& path, ModTextureData& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const std::streamsize sz = f.tellg();
    if (sz < 54) return false;
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) return false;
    if (buf[0] != 'B' || buf[1] != 'M') return false;

    uint32_t dataOff = 0, dibSize = 0;
    int32_t w = 0, h = 0;
    uint16_t bpp = 0;
    uint32_t comp = 0;
    std::memcpy(&dataOff, buf.data() + 10, 4);
    std::memcpy(&dibSize, buf.data() + 14, 4);
    if (dibSize < 40 || buf.size() < 14 + dibSize) return false;
    std::memcpy(&w, buf.data() + 18, 4);
    std::memcpy(&h, buf.data() + 22, 4);
    std::memcpy(&bpp, buf.data() + 28, 2);
    std::memcpy(&comp, buf.data() + 30, 4);
    if (w <= 0 || h == 0 || w > 8192 || std::abs(h) > 8192) return false;
    if (bpp != 24 && bpp != 32) return false;
    if (comp != 0 && comp != 3) return false;

    const bool topDown = (h < 0);
    const uint32_t width = static_cast<uint32_t>(w);
    const uint32_t height = static_cast<uint32_t>(topDown ? -h : h);
    const size_t srcStride = ((static_cast<size_t>(width) * (bpp / 8) + 3) / 4) * 4;
    if (dataOff >= buf.size() || buf.size() - dataOff < srcStride * height) return false;

    out.width = width;
    out.height = height;
    out.rgba.resize(static_cast<size_t>(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t srcY = topDown ? y : (height - 1 - y);
        const uint8_t* srcRow = buf.data() + dataOff + static_cast<size_t>(srcY) * srcStride;
        uint8_t* dstRow = out.rgba.data() + static_cast<size_t>(y) * width * 4;
        if (bpp == 32) {
            for (uint32_t x = 0; x < width; ++x) {
                dstRow[x * 4 + 0] = srcRow[x * 4 + 2];
                dstRow[x * 4 + 1] = srcRow[x * 4 + 1];
                dstRow[x * 4 + 2] = srcRow[x * 4 + 0];
                dstRow[x * 4 + 3] = srcRow[x * 4 + 3];
            }
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                dstRow[x * 4 + 0] = srcRow[x * 3 + 2];
                dstRow[x * 4 + 1] = srcRow[x * 3 + 1];
                dstRow[x * 4 + 2] = srcRow[x * 3 + 0];
                dstRow[x * 4 + 3] = 255;
            }
        }
    }
    return true;
}

bool DecodeWicPng(const fs::path& path, ModTextureData& out) {
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = (coHr == S_OK || coHr == S_FALSE);
    bool ok = false;
    {
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&factory))) && factory) {
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
            if (SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                             WICDecodeMetadataCacheOnDemand, &decoder)) && decoder) {
                Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
                if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
                    UINT w = 0, h = 0;
                    if (SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                        Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
                        if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv &&
                            SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                                       WICBitmapDitherTypeNone, nullptr, 0.0,
                                                       WICBitmapPaletteTypeCustom))) {
                            out.width = w;
                            out.height = h;
                            out.rgba.resize(static_cast<size_t>(w) * h * 4);
                            if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4,
                                                           static_cast<UINT>(out.rgba.size()), out.rgba.data()))) {
                                ok = true;
                            }
                        }
                    }
                }
            }
        }
    }
    if (needUninit) CoUninitialize();
    return ok;
}

bool LoadTextureFile(const fs::path& path, ModTextureData& out) {
    const std::string ext = ToLowerAscii(path.extension().string());
    if (ext == ".bmp") return DecodeBmp(path, out);
    if (ext == ".png") return DecodeWicPng(path, out);
    return false;
}

struct ModTexState {
    std::mutex mtx;
    bool initialized = false;
    std::unordered_map<uint64_t, fs::path> hashPaths;
    std::unordered_map<uint32_t, fs::path> addrPaths;
    std::unordered_map<uint64_t, std::shared_ptr<const ModTextureData>> hashCache;
    std::unordered_map<uint32_t, std::shared_ptr<const ModTextureData>> addrCache;
    std::unordered_set<uint64_t> dumpedKeys;

    void EnsureInit() {
        if (initialized) return;
        initialized = true;
        const char* noMods = std::getenv("MCLA_NO_MODS");
        if (noMods && noMods[0] == '1') return;

        const fs::path modsRoot = ResolveModsRoot();
        MCLA_LOG_INFO("MOD-TEX: mods root={}", modsRoot.string());
        std::error_code ec;
        if (!fs::is_directory(modsRoot, ec)) return;

        std::vector<std::string> modOrder;
        const fs::path modlistPath = modsRoot / "modlist.txt";
        if (fs::is_regular_file(modlistPath, ec)) {
            std::ifstream ml(modlistPath);
            std::string line;
            while (std::getline(ml, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                    line.pop_back();
                size_t start = 0;
                while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) ++start;
                if (start >= line.size()) continue;
                line = line.substr(start);
                if (line[0] == '#' || line[0] == ';') continue;
                if (line.find("..") != std::string::npos || line.find('/') != std::string::npos ||
                    line.find('\\') != std::string::npos || line.find(':') != std::string::npos) continue;
                modOrder.push_back(line);
            }
        } else {
            for (const auto& entry : fs::directory_iterator(modsRoot, ec)) {
                if (entry.is_directory(ec)) {
                    modOrder.push_back(entry.path().filename().string());
                }
            }
            std::sort(modOrder.begin(), modOrder.end());
        }

        size_t activeMods = 0;
        size_t indexedFiles = 0;
        for (const std::string& modName : modOrder) {
            const fs::path texDir = modsRoot / modName / "textures";
            if (!fs::is_directory(texDir, ec)) continue;
            bool modHadAny = false;
            for (const auto& entry : fs::directory_iterator(texDir, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                const std::string ext = ToLowerAscii(entry.path().extension().string());
                if (ext != ".bmp" && ext != ".png") continue;
                const std::string stem = ToLowerAscii(entry.path().stem().string());
                uint64_t val = 0;
                if (stem.size() >= 16 && ParseHexU64(stem.substr(0, 16), 16, val) &&
                    (stem.size() == 16 || stem[16] == '_')) {
                    if (hashPaths.find(val) == hashPaths.end()) {
                        hashPaths[val] = entry.path();
                        ++indexedFiles;
                        modHadAny = true;
                    }
                } else if (stem.rfind("base_", 0) == 0 && stem.size() >= 13 &&
                           ParseHexU64(stem.substr(5, 8), 8, val) &&
                           (stem.size() == 13 || stem[13] == '_')) {
                    const uint32_t addr = static_cast<uint32_t>(val);
                    if (addrPaths.find(addr) == addrPaths.end()) {
                        addrPaths[addr] = entry.path();
                        ++indexedFiles;
                        modHadAny = true;
                    }
                }
            }
            if (modHadAny) ++activeMods;
        }
        if (indexedFiles > 0) {
            MCLA_LOG_INFO("MOD-TEX: indexed {} texture override(s) from {} mod(s)", indexedFiles, activeMods);
        }
    }
};

ModTexState& GetState() {
    static ModTexState s_state;
    return s_state;
}

}

ModTextureManager& ModTextureManager::Instance() {
    static ModTextureManager s_inst;
    return s_inst;
}

void ModTextureManager::Configure(const std::filesystem::path& gameDataRoot, const std::filesystem::path& cacheRoot) {
    const char* e = std::getenv("MCLA_NO_MOD_ROOTS");
    if (e && e[0] == '1') return;
    s_gameDataRoot = gameDataRoot;
    s_cacheRoot = cacheRoot;
}

std::shared_ptr<const ModTextureData> ModTextureManager::FindOverride(uint64_t contentHash, uint32_t guestAddr) {
    ModTexState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mtx);
    st.EnsureInit();
    if (st.hashPaths.empty() && st.addrPaths.empty()) return nullptr;

    if (auto it = st.hashCache.find(contentHash); it != st.hashCache.end()) {
        return it->second;
    }
    if (auto pit = st.hashPaths.find(contentHash); pit != st.hashPaths.end()) {
        auto data = std::make_shared<ModTextureData>();
        if (LoadTextureFile(pit->second, *data)) {
            st.hashCache[contentHash] = data;
            return data;
        }
        st.hashCache[contentHash] = nullptr;
    }

    if (guestAddr != 0u) {
        if (auto it = st.addrCache.find(guestAddr); it != st.addrCache.end()) {
            return it->second;
        }
        if (auto pit = st.addrPaths.find(guestAddr); pit != st.addrPaths.end()) {
            auto data = std::make_shared<ModTextureData>();
            if (LoadTextureFile(pit->second, *data)) {
                st.addrCache[guestAddr] = data;
                return data;
            }
            st.addrCache[guestAddr] = nullptr;
        }
    }
    return nullptr;
}

static void DecodeBc1Block(const uint8_t* block, uint8_t outBgra[16][4]) {
    uint16_t c0 = static_cast<uint16_t>(block[0] | (block[1] << 8));
    uint16_t c1 = static_cast<uint16_t>(block[2] | (block[3] << 8));
    uint8_t r0 = static_cast<uint8_t>(((c0 >> 11) & 0x1F) * 255 / 31);
    uint8_t g0 = static_cast<uint8_t>(((c0 >> 5) & 0x3F) * 255 / 63);
    uint8_t b0 = static_cast<uint8_t>((c0 & 0x1F) * 255 / 31);
    uint8_t r1 = static_cast<uint8_t>(((c1 >> 11) & 0x1F) * 255 / 31);
    uint8_t g1 = static_cast<uint8_t>(((c1 >> 5) & 0x3F) * 255 / 63);
    uint8_t b1 = static_cast<uint8_t>((c1 & 0x1F) * 255 / 31);

    uint8_t table[4][4];
    table[0][0] = b0; table[0][1] = g0; table[0][2] = r0; table[0][3] = 255;
    table[1][0] = b1; table[1][1] = g1; table[1][2] = r1; table[1][3] = 255;
    if (c0 > c1) {
        table[2][0] = static_cast<uint8_t>((2 * b0 + b1 + 1) / 3);
        table[2][1] = static_cast<uint8_t>((2 * g0 + g1 + 1) / 3);
        table[2][2] = static_cast<uint8_t>((2 * r0 + r1 + 1) / 3);
        table[2][3] = 255;
        table[3][0] = static_cast<uint8_t>((b0 + 2 * b1 + 1) / 3);
        table[3][1] = static_cast<uint8_t>((g0 + 2 * g1 + 1) / 3);
        table[3][2] = static_cast<uint8_t>((r0 + 2 * r1 + 1) / 3);
        table[3][3] = 255;
    } else {
        table[2][0] = static_cast<uint8_t>((b0 + b1) / 2);
        table[2][1] = static_cast<uint8_t>((g0 + g1) / 2);
        table[2][2] = static_cast<uint8_t>((r0 + r1) / 2);
        table[2][3] = 255;
        table[3][0] = 0; table[3][1] = 0; table[3][2] = 0; table[3][3] = 0;
    }

    uint32_t bits = static_cast<uint32_t>(block[4] | (block[5] << 8) | (block[6] << 16) | (block[7] << 24));
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t idx = (bits >> (i * 2)) & 3u;
        outBgra[i][0] = table[idx][0];
        outBgra[i][1] = table[idx][1];
        outBgra[i][2] = table[idx][2];
        outBgra[i][3] = table[idx][3];
    }
}

static void DecodeBc2Block(const uint8_t* block, uint8_t outBgra[16][4]) {
    uint64_t alphaBits = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        alphaBits |= static_cast<uint64_t>(block[i]) << (i * 8);
    }
    const uint8_t* colBlock = block + 8;
    uint16_t c0 = static_cast<uint16_t>(colBlock[0] | (colBlock[1] << 8));
    uint16_t c1 = static_cast<uint16_t>(colBlock[2] | (colBlock[3] << 8));
    uint8_t r0 = static_cast<uint8_t>(((c0 >> 11) & 0x1F) * 255 / 31);
    uint8_t g0 = static_cast<uint8_t>(((c0 >> 5) & 0x3F) * 255 / 63);
    uint8_t b0 = static_cast<uint8_t>((c0 & 0x1F) * 255 / 31);
    uint8_t r1 = static_cast<uint8_t>(((c1 >> 11) & 0x1F) * 255 / 31);
    uint8_t g1 = static_cast<uint8_t>(((c1 >> 5) & 0x3F) * 255 / 63);
    uint8_t b1 = static_cast<uint8_t>((c1 & 0x1F) * 255 / 31);

    uint8_t table[4][3];
    table[0][0] = b0; table[0][1] = g0; table[0][2] = r0;
    table[1][0] = b1; table[1][1] = g1; table[1][2] = r1;
    table[2][0] = static_cast<uint8_t>((2 * b0 + b1 + 1) / 3);
    table[2][1] = static_cast<uint8_t>((2 * g0 + g1 + 1) / 3);
    table[2][2] = static_cast<uint8_t>((2 * r0 + r1 + 1) / 3);
    table[3][0] = static_cast<uint8_t>((b0 + 2 * b1 + 1) / 3);
    table[3][1] = static_cast<uint8_t>((g0 + 2 * g1 + 1) / 3);
    table[3][2] = static_cast<uint8_t>((r0 + 2 * r1 + 1) / 3);

    uint32_t bits = static_cast<uint32_t>(colBlock[4] | (colBlock[5] << 8) | (colBlock[6] << 16) | (colBlock[7] << 24));
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t idx = (bits >> (i * 2)) & 3u;
        uint8_t a4 = static_cast<uint8_t>((alphaBits >> (i * 4)) & 0xFu);
        outBgra[i][0] = table[idx][0];
        outBgra[i][1] = table[idx][1];
        outBgra[i][2] = table[idx][2];
        outBgra[i][3] = static_cast<uint8_t>((a4 << 4) | a4);
    }
}

static void DecodeBc3Block(const uint8_t* block, uint8_t outBgra[16][4]) {
    uint8_t a0 = block[0];
    uint8_t a1 = block[1];
    uint8_t aTable[8];
    aTable[0] = a0;
    aTable[1] = a1;
    if (a0 > a1) {
        aTable[2] = static_cast<uint8_t>((6 * a0 + 1 * a1 + 3) / 7);
        aTable[3] = static_cast<uint8_t>((5 * a0 + 2 * a1 + 3) / 7);
        aTable[4] = static_cast<uint8_t>((4 * a0 + 3 * a1 + 3) / 7);
        aTable[5] = static_cast<uint8_t>((3 * a0 + 4 * a1 + 3) / 7);
        aTable[6] = static_cast<uint8_t>((2 * a0 + 5 * a1 + 3) / 7);
        aTable[7] = static_cast<uint8_t>((1 * a0 + 6 * a1 + 3) / 7);
    } else {
        aTable[2] = static_cast<uint8_t>((4 * a0 + 1 * a1 + 2) / 5);
        aTable[3] = static_cast<uint8_t>((3 * a0 + 2 * a1 + 2) / 5);
        aTable[4] = static_cast<uint8_t>((2 * a0 + 3 * a1 + 2) / 5);
        aTable[5] = static_cast<uint8_t>((1 * a0 + 4 * a1 + 2) / 5);
        aTable[6] = 0;
        aTable[7] = 255;
    }

    uint64_t alphaBits = 0;
    for (uint32_t i = 0; i < 6; ++i) {
        alphaBits |= static_cast<uint64_t>(block[2 + i]) << (i * 8);
    }

    const uint8_t* colBlock = block + 8;
    uint16_t c0 = static_cast<uint16_t>(colBlock[0] | (colBlock[1] << 8));
    uint16_t c1 = static_cast<uint16_t>(colBlock[2] | (colBlock[3] << 8));
    uint8_t r0 = static_cast<uint8_t>(((c0 >> 11) & 0x1F) * 255 / 31);
    uint8_t g0 = static_cast<uint8_t>(((c0 >> 5) & 0x3F) * 255 / 63);
    uint8_t b0 = static_cast<uint8_t>((c0 & 0x1F) * 255 / 31);
    uint8_t r1 = static_cast<uint8_t>(((c1 >> 11) & 0x1F) * 255 / 31);
    uint8_t g1 = static_cast<uint8_t>(((c1 >> 5) & 0x3F) * 255 / 63);
    uint8_t b1 = static_cast<uint8_t>((c1 & 0x1F) * 255 / 31);

    uint8_t table[4][3];
    table[0][0] = b0; table[0][1] = g0; table[0][2] = r0;
    table[1][0] = b1; table[1][1] = g1; table[1][2] = r1;
    table[2][0] = static_cast<uint8_t>((2 * b0 + b1 + 1) / 3);
    table[2][1] = static_cast<uint8_t>((2 * g0 + g1 + 1) / 3);
    table[2][2] = static_cast<uint8_t>((2 * r0 + r1 + 1) / 3);
    table[3][0] = static_cast<uint8_t>((b0 + 2 * b1 + 1) / 3);
    table[3][1] = static_cast<uint8_t>((g0 + 2 * g1 + 1) / 3);
    table[3][2] = static_cast<uint8_t>((r0 + 2 * r1 + 1) / 3);

    uint32_t bits = static_cast<uint32_t>(colBlock[4] | (colBlock[5] << 8) | (colBlock[6] << 16) | (colBlock[7] << 24));
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t idx = (bits >> (i * 2)) & 3u;
        uint32_t aIdx = (alphaBits >> (i * 3)) & 7u;
        outBgra[i][0] = table[idx][0];
        outBgra[i][1] = table[idx][1];
        outBgra[i][2] = table[idx][2];
        outBgra[i][3] = aTable[aIdx];
    }
}

static bool DecodeBcTextureToBgra(const uint8_t* src, size_t srcBytes,
                                  uint32_t width, uint32_t height,
                                  uint32_t dxgiFormat, std::vector<uint8_t>& outBgra) {
    const uint32_t blocksX = (width + 3u) / 4u;
    const uint32_t blocksY = (height + 3u) / 4u;
    const bool isBc1 = (dxgiFormat == 71u || dxgiFormat == 72u);
    const bool isBc2 = (dxgiFormat == 74u || dxgiFormat == 75u);
    const bool isBc3 = (dxgiFormat == 77u || dxgiFormat == 78u);
    const size_t blockSize = isBc1 ? 8u : 16u;
    if (srcBytes < static_cast<size_t>(blocksX) * blocksY * blockSize) return false;

    outBgra.resize(static_cast<size_t>(width) * height * 4u);
    uint8_t blockBgra[16][4];

    for (uint32_t by = 0; by < blocksY; ++by) {
        for (uint32_t bx = 0; bx < blocksX; ++bx) {
            const size_t blockOffset = (static_cast<size_t>(by) * blocksX + bx) * blockSize;
            const uint8_t* block = src + blockOffset;
            if (isBc1) {
                DecodeBc1Block(block, blockBgra);
            } else if (isBc2) {
                DecodeBc2Block(block, blockBgra);
            } else if (isBc3) {
                DecodeBc3Block(block, blockBgra);
            } else {
                return false;
            }

            for (uint32_t py = 0; py < 4u; ++py) {
                for (uint32_t px = 0; px < 4u; ++px) {
                    const uint32_t x = bx * 4u + px;
                    const uint32_t y = by * 4u + py;
                    if (x < width && y < height) {
                        const size_t dstIdx = (static_cast<size_t>(y) * width + x) * 4u;
                        const uint32_t pIdx = py * 4u + px;
                        outBgra[dstIdx + 0] = blockBgra[pIdx][0];
                        outBgra[dstIdx + 1] = blockBgra[pIdx][1];
                        outBgra[dstIdx + 2] = blockBgra[pIdx][2];
                        outBgra[dstIdx + 3] = blockBgra[pIdx][3];
                    }
                }
            }
        }
    }
    return true;
}

void ModTextureManager::MaybeDumpTexture(uint64_t contentHash, uint32_t guestAddr,
                                         uint32_t width, uint32_t height,
                                         const uint8_t* pixels, size_t bytes, uint32_t dxgiFormat) {
    static const bool s_dumpOn = [] {
        const char* e = std::getenv("MCLA_DUMP_TEXTURES");
        return e && e[0] == '1';
    }();
    if (!s_dumpOn || !pixels || width == 0 || height == 0) return;

    const bool isBc = (dxgiFormat == 71u || dxgiFormat == 72u ||
                       dxgiFormat == 74u || dxgiFormat == 75u ||
                       dxgiFormat == 77u || dxgiFormat == 78u);
    const bool isRgba = (dxgiFormat == 28u || dxgiFormat == 29u);
    const bool isBgra = (dxgiFormat == 87u || dxgiFormat == 91u);
    if (!isBc && !isRgba && !isBgra) return;

    std::vector<uint8_t> decodedBgra;
    const uint8_t* writePixels = nullptr;
    const size_t imgSize = static_cast<size_t>(width) * height * 4u;

    if (isBc) {
        if (!DecodeBcTextureToBgra(pixels, bytes, width, height, dxgiFormat, decodedBgra)) return;
        writePixels = decodedBgra.data();
    } else {
        if (bytes < imgSize) return;
        if (isBgra) {
            writePixels = pixels;
        } else {
            decodedBgra.resize(imgSize);
            for (size_t i = 0; i < imgSize; i += 4) {
                decodedBgra[i + 0] = pixels[i + 2];
                decodedBgra[i + 1] = pixels[i + 1];
                decodedBgra[i + 2] = pixels[i + 0];
                decodedBgra[i + 3] = pixels[i + 3];
            }
            writePixels = decodedBgra.data();
        }
    }

    ModTexState& st = GetState();
    const uint64_t key = contentHash ^ (static_cast<uint64_t>(guestAddr) << 16);
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (!st.dumpedKeys.insert(key).second) return;
    }

    const fs::path dumpDir = (s_cacheRoot.empty() ? GetExeDir() / "cache" : s_cacheRoot) / "texture_dump";
    std::error_code ec;
    fs::create_directories(dumpDir, ec);

    char name[96];
    std::snprintf(name, sizeof(name), "%016llx_%08x_%ux%u.bmp",
                  static_cast<unsigned long long>(contentHash), guestAddr, width, height);
    const fs::path outPath = dumpDir / name;
    if (fs::exists(outPath, ec)) return;

    const uint32_t fileSize = 54u + static_cast<uint32_t>(imgSize);
    uint8_t hdr[54] = {};
    hdr[0] = 'B'; hdr[1] = 'M';
    std::memcpy(hdr + 2, &fileSize, 4);
    const uint32_t off = 54u;
    std::memcpy(hdr + 10, &off, 4);
    const uint32_t biSize = 40u;
    std::memcpy(hdr + 14, &biSize, 4);
    const int32_t bw = static_cast<int32_t>(width);
    const int32_t bh = -static_cast<int32_t>(height);
    std::memcpy(hdr + 18, &bw, 4);
    std::memcpy(hdr + 22, &bh, 4);
    const uint16_t planes = 1, bpp = 32;
    std::memcpy(hdr + 26, &planes, 2);
    std::memcpy(hdr + 28, &bpp, 2);
    const uint32_t uImgSize = static_cast<uint32_t>(imgSize);
    std::memcpy(hdr + 34, &uImgSize, 4);

    std::ofstream f(outPath, std::ios::binary);
    if (!f) return;
    f.write(reinterpret_cast<const char*>(hdr), 54);
    f.write(reinterpret_cast<const char*>(writePixels), static_cast<std::streamsize>(imgSize));
}

}
