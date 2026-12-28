// Verifies the baked diffuse + emissive material map atlas contract shared by both GI trace lanes.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "SceneBvh/UberMaterial.h"

namespace
{
std::string ReadShaderSource(const char* relativePath)
{
#ifdef GE_RENDERER_REPO_ROOT
    std::ifstream file(std::filesystem::path(GE_RENDERER_REPO_ROOT) / relativePath);
    if (!file)
        return {};
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
#else
    (void)relativePath;
    return {};
#endif
}
}  // namespace

TEST(DDGIMaterialMapContractTests, DefaultRecordBindsNoMapOnAnyLayer)
{
    const GameEngine::Engine::Renderer::DDGIMaterialMapAtlas::MaterialRecord record{};
    EXPECT_EQ(record.AlbedoLayer, GameEngine::Engine::Renderer::DDGIMaterialMapAtlas::kNoLayer);
    EXPECT_EQ(record.EmissiveLayer, GameEngine::Engine::Renderer::DDGIMaterialMapAtlas::kNoLayer);
    EXPECT_FLOAT_EQ(record.AlphaCutoff, 0.0f);
}

TEST(DDGIMaterialMapContractTests, AtlasGeometryAndTierCapsMatchDesignBudgets)
{
    using Atlas = GameEngine::Engine::Renderer::DDGIMaterialMapAtlas;
    EXPECT_EQ(Atlas::kLayerSize, 64u);
    EXPECT_EQ(Atlas::kMipCount, 7u);
    EXPECT_EQ(Atlas::kBytesPerLayer, 21844u);
    EXPECT_LE(static_cast<uint64_t>(Atlas::kTier3MaxLayers) * Atlas::kBytesPerLayer, 16ull * 1024ull * 1024ull);
    EXPECT_LE(static_cast<uint64_t>(Atlas::kTier2MaxLayers) * Atlas::kBytesPerLayer, 8ull * 1024ull * 1024ull);
    EXPECT_LE(static_cast<uint64_t>(Atlas::kTier1MaxLayers) * Atlas::kBytesPerLayer, 4ull * 1024ull * 1024ull);
    EXPECT_LE(static_cast<uint64_t>(Atlas::kTier0MaxLayers) * Atlas::kBytesPerLayer, 2ull * 1024ull * 1024ull);
}

TEST(DDGIMaterialMapContractTests, SoftwareRecordReservesDiffuseAndEmissiveSlots)
{
    EXPECT_EQ(offsetof(GameEngine::SceneBvh::UberMaterial, EncodedDiffuseMean), 15u * sizeof(float));
    EXPECT_EQ(offsetof(GameEngine::SceneBvh::UberMaterial, AlbedoMapLayer), 12u * sizeof(float));
    EXPECT_EQ(offsetof(GameEngine::SceneBvh::UberMaterial, EmissiveMapLayer), 16u * sizeof(float));
}

TEST(DDGIMaterialMapContractTests, BothTraceLanesResolveBakedDiffuseAndMipLod)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT not defined (dev-only shader-source anchor)";
#else
    const std::string hitShade =
        ReadShaderSource("Engine/Modules/Rendering/Shaders/Includes/ddgi_hit_shade.glsl");
    const std::string hw = ReadShaderSource("Engine/Modules/Rendering/Shaders/ddgi_trace_hw.comp");
    const std::string sw = ReadShaderSource("Engine/Modules/Rendering/Shaders/ddgi_trace_sw.comp");
    const std::string cacheShade = ReadShaderSource("Engine/Modules/Rendering/Shaders/gi_cache_shade.comp");
    ASSERT_FALSE(hitShade.empty());
    ASSERT_FALSE(hw.empty());
    ASSERT_FALSE(sw.empty());
    ASSERT_FALSE(cacheShade.empty());

    EXPECT_NE(hitShade.find("vec3 GE_DDGIUnpackMeanDiffuse(float encoded)"), std::string::npos);
    EXPECT_NE(hitShade.find("vec3 GE_DDGIResolveDiffuseAlbedo("), std::string::npos);
    EXPECT_NE(hitShade.find("vec3 GE_DDGIApplyEmissiveMapLod("), std::string::npos);

    EXPECT_NE(hw.find("GE_DDGIResolveDiffuseAlbedo("), std::string::npos)
        << "the hardware lane must resolve baked diffuse and overflow fallback via GE_DDGIResolveDiffuseAlbedo";
    EXPECT_NE(sw.find("GE_DDGIResolveDiffuseAlbedo("), std::string::npos)
        << "the software lane must resolve baked diffuse and overflow fallback via GE_DDGIResolveDiffuseAlbedo";

    EXPECT_NE(hw.find("GE_GICacheEvaluateRadiance("), std::string::npos)
        << "the hardware lane must evaluate cached radiance via GIWorldRadianceCache";
    EXPECT_NE(cacheShade.find("GE_GILightGridLocateCell("), std::string::npos)
        << "ShadeSurfacePoint (gi_cache_shade.comp) must evaluate local lights via GIWorldLightGrid";
#endif
}
