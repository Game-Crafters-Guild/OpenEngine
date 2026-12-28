// A water mesh shades through Water/water_shading.glsl with the sheet's inputs and hooks: the shipped surface
// Water/water_sheet.glsl. These tests compose it through the shipped composer in each program the material system
// builds for a transmissive material; OceanSurfaceCompose holds the sea's side.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/MaterialAsset.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "ScopedCompatShaderProfile.h"
#include "StagedTestPaths.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

using TestSupport::ScopedCompatShaderProfile;

// The keywords of the transmissive pass of the shipped ForwardPlus graph, with the Transmission keyword that the
// material's enableTransmission adds (ProjectSurfaceSceneGrabTests holds the same set).
constexpr MaterialKeyword kTransmissiveBase = MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus |
                                              MaterialKeyword::Shadows | MaterialKeyword::IBL |
                                              MaterialKeyword::Transmission;

class WaterShadingCompose : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_EngineShaderDir = TestPaths::StagedRenderingShadersDir();
        if (!fs::exists(m_EngineShaderDir))
            GTEST_SKIP() << "Staged engine shader tree not found: " << m_EngineShaderDir.string();
        if (!ShaderCompileService::IsCompilerAvailable())
            GTEST_SKIP() << "no shader compiler in this build";

        m_CacheRoot = fs::temp_directory_path() / ("ge_water_compose_" + GUID::Generate().ToString());
        fs::create_directories(m_CacheRoot);
        ASSERT_TRUE(m_Lake.Load()) << "the shipped Lake material does not load: " << m_Lake.GetPath().OnDisk().string();
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_CacheRoot, ec);
    }

    // The shipped Lake material, from its staged file, at the vertex layout of a Fit To Banks fill.
    MaterialBuildResult BuildSheet(MaterialKeyword keywords) const
    {
        MaterialBuildContext context{};
        context.AdapterShaderDir = m_EngineShaderDir;
        context.CacheRoot = m_CacheRoot / "Shaders";
        return BuildMaterialToShaderPackage(m_Lake.GetDocument(), m_Lake.GetPath(), "water_lake", context,
                                            ShaderSourceKind::SpirV, keywords,
                                            VertexAttributeFlags::HasPosition | VertexAttributeFlags::HasNormal |
                                                VertexAttributeFlags::HasTangent | VertexAttributeFlags::HasUV0);
    }

    fs::path m_EngineShaderDir;
    fs::path m_CacheRoot;
    MaterialAsset m_Lake{GUID{}, TestPaths::StagedEngineAssetsDir() / "Materials" / "Water" / "Lake.material"};
};

// Whether the program reflects a binding of the Ocean feature: a name that starts with Ocean, ocean or uOcean.
bool BindsAnyOceanResource(const MaterialBuildResult& built)
{
    for (const auto& set : built.package->meta.Sets)
        for (const auto& binding : set.Bindings)
            for (const char* prefix : {"Ocean", "ocean", "uOcean"})
                if (binding.Name.starts_with(prefix))
                    return true;
    return false;
}

bool BindsByName(const MaterialBuildResult& built, const std::string& name)
{
    for (const auto& set : built.package->meta.Sets)
        for (const auto& binding : set.Bindings)
            if (binding.Name == name)
                return true;
    return false;
}

void ExpectSheetShadesWithoutTheSea(const MaterialBuildResult& built)
{
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    ASSERT_NE(built.package, nullptr);
    EXPECT_FALSE(BindsAnyOceanResource(built)) << "the water shading must declare no resource of the Ocean feature";
}

std::string ReadSource(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// The field names of `struct WaterInputs` in the shading source, in their order.
std::vector<std::string> WaterInputFields(const std::string& shading)
{
    std::vector<std::string> fields;
    const std::size_t open = shading.find('{', shading.find("struct WaterInputs"));
    const std::size_t close = shading.find("};", open);
    if (open == std::string::npos || close == std::string::npos)
        return fields;
    std::istringstream body(shading.substr(open + 1, close - open - 1));
    for (std::string line; std::getline(body, line);)
    {
        const std::size_t end = line.find(';');
        if (end == std::string::npos || line.find("//") < end)
            continue;
        const std::size_t start = line.find_last_of(" \t", end) + 1;
        fields.push_back(line.substr(start, end - start));
    }
    return fields;
}
} // namespace

// Each source of the water inputs sets every field of WaterInputs. GLSL leaves a field that a source does not set
// undefined, and nothing reads that as an error, so this pin reads the struct and each source's assignments.
TEST_F(WaterShadingCompose, EverySourceSetsEveryWaterInput)
{
    const std::vector<std::string> fields =
        WaterInputFields(ReadSource(m_EngineShaderDir / "Water" / "water_shading.glsl"));
    ASSERT_GE(fields.size(), 40u);
    EXPECT_EQ(fields.front(), "Look");
    EXPECT_EQ(fields.back(), "FoamDebugMode");
    for (const fs::path& source :
         {fs::path("Ocean") / "ocean_surface.glsl", fs::path("Water") / "water_sheet_source.glsl"})
    {
        const std::string text = ReadSource(m_EngineShaderDir / source);
        ASSERT_FALSE(text.empty()) << source.string();
        for (const std::string& field : fields)
            EXPECT_NE(text.find("inputs." + field + " ="), std::string::npos) << source.string() << " sets no " << field;
    }
}

// The background depth reads as the far plane's eye depth, which is not behind water past the far plane. Seen from
// above, the background is fully deep water, and it puts no intersection foam on the surface.
TEST_F(WaterShadingCompose, TheBackgroundBehindTheWaterIsDeepWaterWithNoFoam)
{
    const std::string shading = ReadSource(m_EngineShaderDir / "Water" / "water_shading.glsl");
    ASSERT_FALSE(shading.empty());
    EXPECT_NE(shading.find("        fogAlpha *= WaterShallowFogScale(waterDist, underBelow, inputs.ShallowClarity.x, "
                           "inputs.ShallowClarity.y);\n"
                           "        // Seen from above, the background has no bed: fully deep water. Its eye depth is the far plane's,\n"
                           "        // which past the far plane is not behind the surface.\n"
                           "        if (underBelow == 0.0 && IsBackgroundDepth(sceneRaw))\n"
                           "            fogAlpha = vec3(1.0);\n"),
              std::string::npos);
    EXPECT_NE(shading.find("* inputs.IntersectionFoam.y, 0.0, 1.0) *\n"
                           "                       float(!IsBackgroundDepth(ifSceneRaw));\n"),
              std::string::npos);
}

// The base share of the light through the crests is lit by the same sky ambient as the water body, read once before
// both; the share toward the sun takes the sun's direct light under the water's shadow.
TEST_F(WaterShadingCompose, TheCrestSubsurfaceIsLitByTheSkyAmbientOfTheBodyAndTheShadowedSun)
{
    const std::string shading = ReadSource(m_EngineShaderDir / "Water" / "water_shading.glsl");
    ASSERT_FALSE(shading.empty());
    const std::string read =
        "vec3 skyAmbient = WaterApplyIblAmbient(inputs.FallbackAmbient, sIn.positionWS, NmacroTop);\n";
    const size_t shadow =
        shading.find("    shadow = WaterAccumulatedShadow(inputs.WorldXZ, sceneShadow) * cloudShadow;\n");
    const size_t ambient = shading.find(read);
    const size_t crests = shading.find("    vec3 sss = WaterCrestSubsurface(inputs.Look.Subsurface.rgb, sunTint, "
                                       "inputs.SubsurfaceLobe.x,\n"
                                       "                                    inputs.SubsurfaceLobe.y, sunLobe, "
                                       "skyAmbient, sunCol, shadow)\n");
    const size_t body = shading.find("    vec3 col = (inputs.Look.Deep.rgb + scatter) * skyAmbient;\n");
    ASSERT_NE(shadow, std::string::npos);
    ASSERT_NE(ambient, std::string::npos);
    ASSERT_NE(crests, std::string::npos);
    ASSERT_NE(body, std::string::npos);
    EXPECT_LT(shadow, crests);
    EXPECT_LT(ambient, crests);
    EXPECT_LT(crests, body);
    EXPECT_EQ(shading.find("vec3 skyAmbient =", ambient + read.size()), std::string::npos);
    EXPECT_EQ(shading.find("    shadow = ", shadow + 1), std::string::npos);
}

// Seen from below, the underside's glow is lit by the same sky ambient as the water body, so it follows the light on
// the water as the body does.
TEST_F(WaterShadingCompose, TheUndersideGlowIsLitByTheSkyAmbientOfTheBody)
{
    const std::string shading = ReadSource(m_EngineShaderDir / "Water" / "water_shading.glsl");
    ASSERT_FALSE(shading.empty());
    EXPECT_NE(shading.find("    vec3 col = (inputs.Look.Deep.rgb + scatter) * skyAmbient;\n"), std::string::npos);
    EXPECT_NE(shading.find("        vec3 underGlow = WaterUndersideGlow(inputs.Look.Shallow.rgb, sunTint, window, "
                           "skyAmbient);\n"
                           "        o.emissive += underGlow * subsurfaceStrength * (1.0 - albedoCoverage);\n"),
              std::string::npos);
}

// The shipped Lake material shades through the sheet surface and is transmissive, so a mesh that takes it draws
// after the opaque scene, where the scene grab and the scene depth exist.
TEST_F(WaterShadingCompose, TheShippedLakeMaterialIsATransmissiveSheet)
{
    const MaterialDocument& doc = m_Lake.GetDocument();
    EXPECT_EQ(doc.surfaceShader, "Water/water_sheet.glsl");
    EXPECT_EQ(doc.lightingModel, "StandardPBR");
    EXPECT_TRUE(HasKeyword(Engine::Renderer::DeriveBaseVariantKey(doc).materialKeywords, MaterialKeyword::Transmission));
    EXPECT_EQ(Engine::Renderer::DeriveRenderedAlphaMode(doc), MaterialAlphaMode::Opaque);
}

// The shipped Lake material shades with the surface's declared default for every setting. A StandardPBR material
// file that omits a key of the factory PBR set takes the factory value on load, so the material authors each such
// key that the surface declares with another default (roughness, the subsurface color).
TEST_F(WaterShadingCompose, TheShippedLakeMaterialShadesWithTheSurfaceDefaults)
{
    const ShaderPropertySource surface{ReadSource(m_EngineShaderDir / "Water" / "water_sheet.glsl"),
                                       "water_sheet.glsl", ShaderPropertyOrigin::Surface};
    const ShaderPropertyTable table = ParseDeclaredProperties(surface);
    ASSERT_TRUE(table.Errors.empty());
    ASSERT_GE(table.Properties.size(), 30u);
    for (const ShaderProperty& property : table.Properties)
    {
        Mathematics::Vector4 value;
        ReadDeclaredValue(m_Lake.GetDocument().properties, property, value);
        for (uint32_t component = 0; component < property.ComponentCount(); ++component)
            EXPECT_FLOAT_EQ(value.v[component], property.Default[component])
                << property.Name << '[' << component << ']';
    }
}

// The Water group shows the deep colors in the Inspector: Color, and directly after it the color of deep water seen
// from above. The shipped Lake material takes the defaults of both: dark, weakly blue deep water.
TEST_F(WaterShadingCompose, TheLakeMaterialShowsItsDeepColorsInTheWaterGroup)
{
    const ShaderPropertySource surface{ReadSource(m_EngineShaderDir / "Water" / "water_sheet.glsl"),
                                       "water_sheet.glsl", ShaderPropertyOrigin::Surface};
    const ShaderPropertyTable table = ParseDeclaredProperties(surface);
    ASSERT_TRUE(table.Errors.empty());
    const auto named = [&table](std::string_view name) {
        return std::ranges::find(table.Properties, name, &ShaderProperty::Name);
    };
    const auto color = named("waterColor");
    const auto fromAbove = named("scatterColor");
    ASSERT_NE(color, table.Properties.end());
    ASSERT_NE(fromAbove, table.Properties.end());
    EXPECT_EQ(fromAbove - color, 1) << "the color from above sits directly after Color";
    EXPECT_FALSE(fromAbove->Hidden);
    EXPECT_TRUE(fromAbove->VisibleIf.empty());
    EXPECT_EQ(fromAbove->Group, "Water");
    EXPECT_EQ(fromAbove->DisplayName, "Color From Above");
    EXPECT_FALSE(fromAbove->Tooltip.empty());

    const Mathematics::Vector4 kColor{0.03f, 0.045f, 0.08f, 0.0f};
    const Mathematics::Vector4 kFromAbove{0.006f, 0.011f, 0.045f, 0.0f};
    for (const auto& [property, expected] : {std::pair{color, kColor}, std::pair{fromAbove, kFromAbove}})
    {
        Mathematics::Vector4 value;
        ReadDeclaredValue(m_Lake.GetDocument().properties, *property, value);
        for (uint32_t component = 0; component < 3; ++component)
        {
            EXPECT_FLOAT_EQ(property->Default[component], expected.v[component])
                << property->Name << '[' << component << ']';
            EXPECT_FLOAT_EQ(value.v[component], expected.v[component]) << property->Name << '[' << component << ']';
        }
    }
}

// In the transmissive pass with the scene grab, the sheet refracts the grab: the program binds the scene colour and
// the scene depth, and no binding of the sea.
TEST_F(WaterShadingCompose, TheSheetRefractsTheSceneGrabInTheTransmissivePass)
{
    const MaterialBuildResult built = BuildSheet(kTransmissiveBase | MaterialKeyword::SceneColorGrab);
    ExpectSheetShadesWithoutTheSea(built);
    EXPECT_TRUE(BindsByName(built, "ge_sceneColor"));
    EXPECT_TRUE(BindsByName(built, "ge_sceneDepth"));
}

// Where the grab declines, the same material compiles without the scene colour and shades its water body.
TEST_F(WaterShadingCompose, TheSheetCompilesWithoutTheGrab)
{
    const MaterialBuildResult built = BuildSheet(kTransmissiveBase);
    ExpectSheetShadesWithoutTheSea(built);
    EXPECT_FALSE(BindsByName(built, "ge_sceneColor"));
}

// The light-space glass pass (a cascade, Instanced and the tint shape only) writes the material's transmittance;
// the sheet's program for it compiles.
TEST_F(WaterShadingCompose, TheSheetCompilesInTheGlassShadowPass)
{
    ExpectSheetShadesWithoutTheSea(BuildSheet(MaterialKeyword::Instanced | MaterialKeyword::Transmission |
                                              MaterialKeyword::DepthOnlyTransmissionColor));
}

// WGSL needs every lane to reach the fine derivatives. Disabled foam skips all three depth reads.
TEST_F(WaterShadingCompose, TheFoamSwitchGatesDepthReadsButTheWholeQuadTakesTheDerivatives)
{
    const std::string shading = ReadSource(m_EngineShaderDir / "Water" / "water_shading.glsl");
    const std::string gap = ReadSource(m_EngineShaderDir / "Water" / "water_intersection_gap.glsl");
    const auto foam = shading.find("float WaterIntersectionFoam(");
    const auto center = shading.find("texelFetch(ge_sceneDepth", foam);
    const auto derivatives = shading.find("WaterIntersectionGapDerivatives(", center);
    ASSERT_NE(derivatives, std::string::npos);
    const auto read = shading.find("if (intersectionEnabled)", foam);
    ASSERT_LT(read, center);
    EXPECT_EQ(shading.find("if (", foam), read);
    EXPECT_LT(shading.find('}', center), derivatives);
    // Only the center read may branch before the derivative call. Neither function may guard the derivatives.
    const auto apply = shading.find("if (intersectionEnabled)", derivatives);
    ASSERT_NE(apply, std::string::npos);
    EXPECT_EQ(shading.find("if (", read + 1), apply);
    const auto profile = shading.find("WaterIntersectionFoamProfile(", derivatives);
    ASSERT_NE(profile, std::string::npos);
    EXPECT_LT(apply, profile);

    EXPECT_NE(shading.find("#if defined(GE_COMPAT_PROFILE)\n"
                           "    float intersection = WaterIntersectionFoam(sIn, inputs, patterns, "
                           "inputs.IntersectionFoam.y > 0.0);"),
              std::string::npos);
    EXPECT_NE(shading.find("if (inputs.IntersectionFoam.y > 0.0)\n"
                           "        intersection = WaterIntersectionFoam(sIn, inputs, patterns, true);"),
              std::string::npos);
    const auto lastStep = gap.rfind("dFdyFine(");
    const auto helper = gap.find("vec2 WaterIntersectionGapDerivatives(");
    ASSERT_LT(helper, lastStep);
    EXPECT_GT(gap.find("if (", helper), lastStep);
    const auto compat = gap.find("#if defined(GE_COMPAT_PROFILE)", lastStep);
    const auto skip = gap.find("if (!enabled)", compat);
    ASSERT_NE(skip, std::string::npos);
    const auto neighbor = gap.find("texelFetch(ge_sceneDepth");
    ASSERT_NE(neighbor, std::string::npos);
    EXPECT_LT(gap.find("return vec2(0.0);", skip), neighbor);
}

TEST_F(WaterShadingCompose, TheSheetCompilesInTheCompatProfile)
{
    ScopedCompatShaderProfile compat;
    ExpectSheetShadesWithoutTheSea(BuildSheet(MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus |
                                              MaterialKeyword::Shadows | MaterialKeyword::Transmission));
}
