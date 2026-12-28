#include "DebugServer/GIReference/GIReferenceDebugHandlers.h"

#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace
{

using GameEngine::ColorLinear;
using GameEngine::Editor::BuildGIReferenceAlphaChannelJson;
using GameEngine::Editor::BuildGIReferenceCaptureLimitsJson;
using GameEngine::Editor::BuildGIReferenceCaptureReplyJson;
using GameEngine::Editor::BuildGIReferenceTerrainDiagnosticsJson;
using GameEngine::Editor::ResolveGIReferenceCapturePath;
using GameEngine::Engine::Renderer::GIReferenceAirPoint;
using GameEngine::Engine::Renderer::GIReferenceMode;
using GameEngine::Engine::Renderer::GIReferenceReadbackResult;
using GameEngine::PathFromUtf8;
using GameEngine::PathToUtf8;

TEST(GIReferenceCaptureContractTests, RefusesAbsoluteAndTraversalPaths)
{
    const std::filesystem::path captureRoot = PathFromUtf8("/tmp/gameengine_mcp/pid-42");

    const char* kRefusedPaths[] = {
        "",
        "/",
        "/tmp/escape.pfm",
        "/etc/passwd",
        "C:/Windows/Temp/escape.pfm",
        "C:\\Windows\\Temp\\escape.pfm",
        "\\\\server\\share\\escape.pfm",
        "\\root_relative.pfm",
        "../escape.pfm",
        "nested/../../escape.pfm",
        "nested/../stay.pfm",
        ".",
        "..",
        "subdir/",
        "subdir\\",
        ".pfm",
        ".json",
        "CON.pfm",
        "NUL",
        "bad:colon.pfm",
    };

    for (const char* badPath : kRefusedPaths)
    {
        std::filesystem::path resolved;
        std::string error;
        EXPECT_FALSE(ResolveGIReferenceCapturePath(badPath, captureRoot, resolved, error))
            << "path must be refused: '" << badPath << "'";
        EXPECT_FALSE(error.empty()) << "refusal must explain why '" << badPath << "' was rejected";
    }
}

TEST(GIReferenceCaptureContractTests, AcceptsSafeRelativeFilenameAndSubpathUnderCaptureRoot)
{
    const std::filesystem::path captureRoot = PathFromUtf8("/tmp/gameengine_mcp/pid-42");

    {
        std::filesystem::path resolved;
        std::string error;
        ASSERT_TRUE(ResolveGIReferenceCapturePath("room_g1.pfm", captureRoot, resolved, error))
            << error;
        EXPECT_EQ(PathToUtf8(resolved), "/tmp/gameengine_mcp/pid-42/room_g1.pfm");
    }

    {
        std::filesystem::path resolved;
        std::string error;
        ASSERT_TRUE(ResolveGIReferenceCapturePath("g1/caf\xC3\xA9_shot", captureRoot, resolved, error))
            << error;
        EXPECT_EQ(PathToUtf8(resolved), "/tmp/gameengine_mcp/pid-42/g1/caf\xC3\xA9_shot");
    }
}

TEST(GIReferenceCaptureContractTests, LimitsMetadataCoversUnmodeledFeaturesAndMaxBounces)
{
    const nlohmann::json limits = BuildGIReferenceCaptureLimitsJson(64u);
    ASSERT_TRUE(limits.is_object());
    EXPECT_EQ(limits.at("maxBounces").get<uint32_t>(), 64u);
    EXPECT_NEAR(limits.at("truncationAtAlbedo095").get<double>(), 0.03752328, 1.0e-5);
    ASSERT_TRUE(limits.contains("estimator"));
    EXPECT_NE(limits.at("estimator").get<std::string>().find("up to maxBounces"), std::string::npos);

    ASSERT_TRUE(limits.contains("notModeledOrApproximated"));
    const nlohmann::json& items = limits.at("notModeledOrApproximated");
    ASSERT_TRUE(items.is_array());
    std::string combined;
    for (const nlohmann::json& item : items)
    {
        ASSERT_TRUE(item.is_string());
        combined += item.get<std::string>();
        combined += '\n';
    }
    for (const char* keyword : {
             "transmission", "metals", "specular", "normal_maps", "64x64", "768-layer",
             "GE_DDGI_ALBEDO_MAPS", "terrain", "32 km", "32.8 km",
             "edited or sculpted spherical planet", "water still traces",
             "max(dist, 1.0)", "maxBounces",
             "terrain_clipmap_extent: terrain exists only inside the outermost clipmap level around the camera; rays beyond it see sky",
             "water_mirror_sun: the water mirror branch sees the sun only through the sky radiance cube and NEE does not sample mirrors, so specular sun glints and reflected sun caustics depend on sky-cube sun content",
             "water_diffuse_fresnel: the water diffuse lobe applies view-side Fresnel only ((1 - F_in) * albedo, non-reciprocal)",
             "large_world_origin_limit: outdoor terrain and water captures are limited to within 128 km of the world origin (anchor-relative reference tracing is a follow-up)",
             "terrain_form1_vs_form2: the reference marches the Form 1 terrain height clipmap while hardware probes trace Form 2 terrain triangles, so terrain comparisons between the two also measure that geometric difference",
         })
    {
        EXPECT_NE(combined.find(keyword), std::string::npos)
            << "limits metadata missing disclosure for '" << keyword << "'";
    }
}

TEST(GIReferenceCaptureContractTests, TerrainDiagnosticsJsonReportsUnresolvedTerrainEvents)
{
    const nlohmann::json clean = BuildGIReferenceTerrainDiagnosticsJson(0u, 0u);
    ASSERT_TRUE(clean.is_object());
    EXPECT_EQ(clean.at("stepCapTerminations").get<uint32_t>(), 0u);
    EXPECT_EQ(clean.at("backFacingTerminations").get<uint32_t>(), 0u);
    EXPECT_TRUE(clean.at("resolved").get<bool>());

    const nlohmann::json unresolved = BuildGIReferenceTerrainDiagnosticsJson(7u, 3u);
    ASSERT_TRUE(unresolved.is_object());
    EXPECT_EQ(unresolved.at("stepCapTerminations").get<uint32_t>(), 7u);
    EXPECT_EQ(unresolved.at("backFacingTerminations").get<uint32_t>(), 3u);
    EXPECT_FALSE(unresolved.at("resolved").get<bool>());
}

TEST(GIReferenceCaptureContractTests, CaptureReplyDocumentsBinAlphaChannelAndOmitsItForPfmAndAirPoints)
{
    GameEngine::Rendering::CameraData camera{};
    camera.viewProj = GameEngine::Mathematics::Matrix4x4::Identity();
    camera.cameraPos = GameEngine::Mathematics::Vector4(1.0f, 2.0f, 3.0f, 0.0f);

    GIReferenceReadbackResult binResult{};
    binResult.Mode = GIReferenceMode::Full;
    binResult.Width = 64u;
    binResult.Height = 32u;
    binResult.SampleCount = 128u;
    binResult.MeanLuminance = 0.42;
    binResult.TerrainStepCapTerminations = 2u;
    binResult.TerrainBackFacingTerminations = 1u;

    const nlohmann::json binReply = BuildGIReferenceCaptureReplyJson(
        binResult, {}, camera, 64u,
        PathFromUtf8("/tmp/captures/shot.bin"),
        PathFromUtf8("/tmp/captures/shot.png"),
        PathFromUtf8("/tmp/captures/shot.json"));

    ASSERT_TRUE(binReply.is_object());
    EXPECT_EQ(binReply.at("mode").get<std::string>(), "full");
    EXPECT_EQ(binReply.at("units").get<std::string>(), "radiance");
    EXPECT_EQ(binReply.at("width").get<uint32_t>(), 64u);
    EXPECT_EQ(binReply.at("height").get<uint32_t>(), 32u);
    EXPECT_EQ(binReply.at("sampleCount").get<uint32_t>(), 128u);
    EXPECT_DOUBLE_EQ(binReply.at("meanLuminance").get<double>(), 0.42);
    EXPECT_EQ(binReply.at("linearPath").get<std::string>(), "/tmp/captures/shot.bin");
    EXPECT_EQ(binReply.at("pngPath").get<std::string>(), "/tmp/captures/shot.png");
    EXPECT_EQ(binReply.at("metadataPath").get<std::string>(), "/tmp/captures/shot.json");
    EXPECT_EQ(binReply.at("invViewProj").size(), 16u);
    EXPECT_FALSE(binReply.at("terrainDiagnostics").at("resolved").get<bool>());
    EXPECT_EQ(binReply.at("limits").at("maxBounces").get<uint32_t>(), 64u);

    ASSERT_TRUE(binReply.contains("alphaChannel"));
    const nlohmann::json& alpha = binReply.at("alphaChannel");
    EXPECT_EQ(alpha, BuildGIReferenceAlphaChannelJson());
    ASSERT_TRUE(alpha.is_object());
    EXPECT_EQ(alpha.at("content").get<std::string>(), "signed_primary_hit_distance");
    EXPECT_EQ(alpha.at("units").get<std::string>(), "meters");
    EXPECT_EQ(alpha.at("storage").get<std::string>(), "bin_rgba32f");
    EXPECT_EQ(alpha.at("sample").get<std::string>(), "un-jittered pixel center");
    EXPECT_EQ(alpha.at("positive").get<std::string>(), "primary surface hit distance in meters");
    EXPECT_EQ(alpha.at("zero").get<std::string>(), "sky miss or non-finite distance");
    EXPECT_EQ(alpha.at("negative").get<std::string>(),
              "Form 1 terrain march terminated at step limit (absolute value is distance marched in meters)");

    const nlohmann::json upperBinReply = BuildGIReferenceCaptureReplyJson(
        binResult, {}, camera, 64u,
        PathFromUtf8("/tmp/captures/SHOT.BIN"),
        std::filesystem::path{},
        PathFromUtf8("/tmp/captures/SHOT.json"));
    ASSERT_TRUE(upperBinReply.contains("alphaChannel"));
    EXPECT_EQ(upperBinReply.at("alphaChannel"), BuildGIReferenceAlphaChannelJson());
    EXPECT_FALSE(upperBinReply.contains("pngPath"));

    GIReferenceReadbackResult pfmResult = binResult;
    pfmResult.Mode = GIReferenceMode::IndirectDiffuse;
    const nlohmann::json pfmReply = BuildGIReferenceCaptureReplyJson(
        pfmResult, {}, camera, 64u,
        PathFromUtf8("/tmp/captures/shot.pfm"),
        PathFromUtf8("/tmp/captures/shot.png"),
        PathFromUtf8("/tmp/captures/shot.json"));
    EXPECT_EQ(pfmReply.at("mode").get<std::string>(), "indirect_diffuse");
    EXPECT_EQ(pfmReply.at("units").get<std::string>(), "irradiance");
    EXPECT_EQ(pfmReply.at("linearPath").get<std::string>(), "/tmp/captures/shot.pfm");
    EXPECT_FALSE(pfmReply.contains("alphaChannel"));

    GIReferenceReadbackResult airResult{};
    airResult.Mode = GIReferenceMode::AirPoints;
    airResult.SampleCount = 512u;
    airResult.AirPointIrradiance.push_back(ColorLinear(0.25f, 0.5f, 0.75f, 1.0f));
    std::vector<GIReferenceAirPoint> airPoints;
    GIReferenceAirPoint point{};
    point.Position = GameEngine::Mathematics::Vector3(4.0f, 5.0f, 6.0f);
    point.Normal = GameEngine::Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    point.FullSphere = true;
    airPoints.push_back(point);

    const nlohmann::json airReply = BuildGIReferenceCaptureReplyJson(
        airResult, airPoints, camera, 32u,
        std::filesystem::path{}, std::filesystem::path{},
        PathFromUtf8("/tmp/captures/air.json"));
    EXPECT_EQ(airReply.at("mode").get<std::string>(), "air_points");
    EXPECT_EQ(airReply.at("units").get<std::string>(), "irradiance");
    EXPECT_FALSE(airReply.contains("linearPath"));
    EXPECT_FALSE(airReply.contains("pngPath"));
    EXPECT_FALSE(airReply.contains("alphaChannel"));
    ASSERT_EQ(airReply.at("airPoints").size(), 1u);
    EXPECT_TRUE(airReply.at("airPoints").at(0).at("fullSphere").get<bool>());
}

}  // namespace
