#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mcla::renderer {

class DxcRuntime {
public:

    static constexpr const char* kVertexProfile = "vs_6_0";
    static constexpr const char* kPixelProfile = "ps_6_0";

    static constexpr uint32_t kSitCbuffer = 0;
    static constexpr uint32_t kSitTexture = 2;
    static constexpr uint32_t kSitSampler = 3;
    static constexpr uint32_t kSitStructuredBuffer = 5;
    static constexpr uint32_t kSitByteAddressBuffer = 7;

    DxcRuntime();
    ~DxcRuntime();
    DxcRuntime(const DxcRuntime&) = delete;
    DxcRuntime& operator=(const DxcRuntime&) = delete;
    DxcRuntime(DxcRuntime&&) = delete;
    DxcRuntime& operator=(DxcRuntime&&) = delete;

    bool Load(std::string_view dllDir, std::string& usedDir, std::string& error);

    bool Compile(std::string_view hlsl, std::string_view entry,
                 std::string_view profile, std::vector<uint8_t>& dxil,
                 std::string& error, bool keepReflection = false,
                 bool checkPrecompiled = true) const;

    bool TryLookupPrecompiledDxil(std::string_view hlsl, std::string_view entry,
                                  std::string_view profile, bool keepReflection,
                                  std::vector<uint8_t>& outDxil) const;

    struct ResourceBinding {
        uint32_t type = 0;
        uint32_t register_ = 0;
        uint32_t space_ = 0;
        uint32_t byteSize = 0;
        uint32_t firstVariableRegister = 0;
    };

    struct SignatureParameter {
        std::string semanticName;
        uint32_t semanticIndex = 0;
        uint32_t systemValueType = 0;
        uint32_t componentType = 0;
        uint32_t register_ = 0;
        uint32_t mask = 0;
        uint32_t readWriteMask = 0;
        uint32_t stream = 0;
    };

    bool ReflectBindings(const std::vector<uint8_t>& dxil,
                         std::vector<ResourceBinding>& out,
                         std::string& error) const;

    bool ReflectSignature(const std::vector<uint8_t>& dxil,
                          std::vector<SignatureParameter>& inputs,
                          std::vector<SignatureParameter>& outputs,
                          std::string& error) const;

    struct CbvBinding {
        uint32_t register_ = 0;
        uint32_t space_ = 0;
        uint32_t byteSize = 0;
        uint32_t firstVariableRegister = 0;
    };

    explicit operator bool() const { return impl_ != nullptr && loaded_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    bool loaded_ = false;
    std::string usedDir_;
};

}
