#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/Common/Utils.h"
#include "Source/Materials/Shader/SpirvInstructions.h"

#include "TestUtils.h"

#include <cstring>
#include <fstream>
#include <optional>
#include <span>
#include <vector>

using namespace GameEngine::Rendering;

TEST(ComputeReflection, MinimalCompute_DescriptorSetsAndPC) {
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#endif
    // Load via TestUtils for stability across working dirs
    std::vector<uint8_t> csBytes = GameEngine::Rendering::Tests::ReadSpirvBytes("minimal_test.comp.spv");
    ASSERT_FALSE(csBytes.empty()) << "Missing minimal_test.comp.spv in Rendering/Shaders";
    ASSERT_EQ(csBytes.size() % 4, 0u);
    std::vector<uint32_t> cs(csBytes.size()/4);
    std::memcpy(cs.data(), csBytes.data(), csBytes.size());

    ReflectionOptions opts{}; StageReflectionResult rcs{}; std::string err;
    ASSERT_TRUE(ReflectSpirv(ShaderStageKind::Compute, cs.data(), cs.size(), opts, rcs, &err)) << err;

    ShaderMeta meta = MergeStages({rcs});

    // Validate sets/bindings if present; ensure push constants are within policy
    for (const auto& setInfo : meta.Sets) {
        for (const auto& binding : setInfo.Bindings) {
            EXPECT_GE(binding.Binding, 0u);
            EXPECT_GE(binding.StagesMask, 0u);
        }
    }
    for (const auto& pc : meta.PushConstants) {
        EXPECT_LE(pc.Size, 128u);
    }
}


namespace {
// The engine format reflection gives the storage image at (set, binding) of the compute shader
// `words`; 0 when the shader has no such storage image.
uint32_t ReflectedStorageFormat(const std::vector<uint32_t>& words, const char* name, uint32_t set, uint32_t binding) {
    ReflectionOptions opts{}; StageReflectionResult result{}; std::string err;
    EXPECT_TRUE(ReflectSpirv(ShaderStageKind::Compute, words.data(), words.size(), opts, result, &err)) << name << ": " << err;
    for (const auto& setMeta : MergeStages({result}).Sets)
        for (const auto& b : setMeta.Bindings)
            if (setMeta.Set == set && b.Binding == binding && b.Image)
                return b.Image->Format;
    return 0;
}

// The same for the compiled compute shader `name`.
uint32_t ReflectedStorageFormat(const char* name, uint32_t set, uint32_t binding) {
    const std::vector<uint8_t> bytes = GameEngine::Rendering::Tests::ReadSpirvBytes(name);
    EXPECT_FALSE(bytes.empty()) << "Missing " << name;
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    return ReflectedStorageFormat(words, name, set, binding);
}

struct GuideImageFormatPatcher
{
    static constexpr size_t kFormatOperandIndex = 7;
    static constexpr uint32_t kSpvRg32f = 6;

    std::vector<uint32_t>* Words = nullptr;
    uint32_t Format = 0;
    bool Patched = false;

    bool Visit(uint32_t opcode, std::span<const uint32_t> operands)
    {
        if (opcode == Spirv::kOpTypeImage && operands.size() > kFormatOperandIndex &&
            operands[kFormatOperandIndex] == kSpvRg32f)
        {
            const size_t offset = static_cast<size_t>(operands.data() - Words->data()) + kFormatOperandIndex;
            (*Words)[offset] = Format;
            Patched = true;
        }
        return true;
    }
};

// The words of gtao_prepare.comp.spv with its rg32f storage image (uGuide) declared as `format`,
// the SPIR-V image format operand.
std::vector<uint32_t> GtaoPrepareWithGuideFormat(uint32_t format) {
    const std::vector<uint8_t> bytes = GameEngine::Rendering::Tests::ReadSpirvBytes("gtao_prepare.comp.spv");
    EXPECT_FALSE(bytes.empty()) << "Missing gtao_prepare.comp.spv";
    std::optional<std::vector<uint32_t>> words = ReadSpirvWords(bytes);
    EXPECT_TRUE(words.has_value()) << "gtao_prepare.comp.spv is not valid SPIR-V";
    if (!words)
        return {};
    GuideImageFormatPatcher patcher{&*words, format};
    const bool wellFormed =
        ForEachSpirvInstruction(*words, [&patcher](uint32_t opcode, std::span<const uint32_t> operands) {
            return patcher.Visit(opcode, operands);
        });
    EXPECT_TRUE(wellFormed);
    EXPECT_TRUE(patcher.Patched) << "gtao_prepare.comp.spv declares no rg32f image";
    return std::move(*words);
}
} // namespace

// A layout built from reflection binds a storage texture of the declared format: the WebGPU
// backend rejects a pipeline whose layout names another one, and the frame's encoder with it.
TEST(ComputeReflection, StorageImagesReflectTheirDeclaredFormat) {
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#endif
    EXPECT_EQ(ReflectedStorageFormat("gtao_prepare.comp.spv", 0, 1), static_cast<uint32_t>(TextureFormat::R32G32_FLOAT));
    EXPECT_EQ(ReflectedStorageFormat("gtao_temporal.comp.spv", 0, 5), static_cast<uint32_t>(TextureFormat::R32G32_FLOAT));
    EXPECT_EQ(ReflectedStorageFormat("msm_cascade.comp.spv", 0, 1), static_cast<uint32_t>(TextureFormat::R16G16B16A16_UNORM));
}

// A layout MaterialBuilder builds from reflection gives a `readonly image2D` read-only storage access
// and its declared texel format: WebGPU rejects a write-only entry against a read-only image.
TEST(ComputeReflection, BuiltLayoutsKeepAReadOnlyStorageImageReadOnly) {
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#endif
    const std::vector<uint8_t> bytes = GameEngine::Rendering::Tests::ReadSpirvBytes("gtao_depth_mip.comp.spv");
    ASSERT_FALSE(bytes.empty()) << "Missing gtao_depth_mip.comp.spv";
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    ReflectionOptions opts{}; StageReflectionResult result{}; std::string err;
    ASSERT_TRUE(ReflectSpirv(ShaderStageKind::Compute, words.data(), words.size(), opts, result, &err)) << err;

    const std::vector<DescriptorSetLayoutDesc> layouts = MaterialBuilder::BuildSetLayouts(MergeStages({result}));
    ASSERT_FALSE(layouts.empty());
    const DescriptorBinding* depthIn = nullptr;
    const DescriptorBinding* depthOut = nullptr;
    for (const DescriptorBinding& binding : layouts.front().bindings) {
        if (binding.binding == 0) depthIn = &binding;
        if (binding.binding == 1) depthOut = &binding;
    }
    ASSERT_NE(depthIn, nullptr);
    ASSERT_NE(depthOut, nullptr);
    EXPECT_TRUE(depthIn->storageReadOnly) << "uDepthIn is declared readonly";
    EXPECT_FALSE(depthOut->storageReadOnly) << "uDepthOut is declared writeonly";
    EXPECT_EQ(depthIn->storageTexelFormat, static_cast<uint32_t>(TextureFormat::R32_FLOAT));
}

// Reflection refuses a storage image whose declared format has no engine format: a layout
// built from format 0 binds a texture of the wrong format.
TEST(ComputeReflection, UnmappedStorageImageFormatFailsReflection) {
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#endif
    constexpr uint32_t kSpvRgba16Snorm = 16;
    const std::vector<uint32_t> words = GtaoPrepareWithGuideFormat(kSpvRgba16Snorm);
    ASSERT_FALSE(HasFailure());
    ReflectionOptions opts{}; StageReflectionResult result{}; std::string err;
    EXPECT_FALSE(ReflectSpirv(ShaderStageKind::Compute, words.data(), words.size(), opts, result, &err));
    EXPECT_NE(err.find("'uGuide'"), std::string::npos) << err;
}

// A compute shader that writes an R16_UNORM image declares `layout(r16)`; reflection gives the
// layout that format, so the bound texture matches the declaration.
TEST(ComputeReflection, R16StorageImageReflectsAsR16Unorm) {
#if !RENDERING_ENABLE_SPIRV_REFLECTION
    GTEST_SKIP() << "Reflection disabled";
#endif
    constexpr uint32_t kSpvR16 = 14;
    const std::vector<uint32_t> words = GtaoPrepareWithGuideFormat(kSpvR16);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(ReflectedStorageFormat(words, "gtao_prepare.comp.spv as r16", 0, 1),
              static_cast<uint32_t>(TextureFormat::R16_UNORM));
}
