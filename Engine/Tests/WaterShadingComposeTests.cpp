// A water mesh shades through Water/water_shading.glsl with its own inputs and hooks. These tests compose a
// mesh surface through the shipped composer in both profiles; OceanSurfaceCompose holds the sea's side.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "ScopedCompatShaderProfile.h"
#include "StagedTestPaths.h"

#include <filesystem>
#include <fstream>
#include <string>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

using TestSupport::ScopedCompatShaderProfile;

// A mesh's source of the water inputs: the surface's own normal and world XZ, no waves, no bed
// depth, no flow, no paint, the adapter's light and clock, and the default of every hook (no
// grab, no mirror, no caustics, procedural foam, no detail normal texture, the engine shadow).
constexpr const char* kMeshWaterSurface = R"(#include "Water/water_shading.glsl"

vec3 WaterSampleRefraction(vec2 screenUV, float referenceDepth) { return vec3(0.0); }
float WaterFoamPattern(vec2 p, WaterFoamOffset offset, float time) { return WaterProceduralFoam(p, offset, time); }
WaterFoamOffset WaterFoamPatternOffset(uint read) { return WaterFoamOffset(vec2(0.0), vec4(0.0), vec4(0.0)); }
vec2 WaterDetailNormalOffset(int level) { return vec2(0.0); }
vec3 WaterRipplePatternPhase(vec3 viewPhase) { return viewPhase; }
vec2 WaterDetailNormalSample(vec2 uv, vec2 dx, vec2 dy) { return vec2(0.5); }
vec3 WaterPlanarReflection(vec2 screenUV, vec3 macroNormal, float waterHeightOverEye, out float weight)
{
    weight = 0.0;
    return vec3(0.0);
}
vec3 WaterCaustics(vec2 worldXZ, float pathLength, vec3 sunDirection) { return vec3(1.0); }
float WaterAccumulatedShadow(vec2 worldXZ, float engineShadow) { return engineShadow; }

SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    WaterInputs inputs;
    inputs.Look.Deep = vec4(0.05, 0.07, 0.20, 1.0);
    inputs.Look.Diffuse = vec4(0.0);
    inputs.Look.Grazing = vec4(0.0);
    inputs.Look.Shadow = vec4(0.0);
    inputs.Look.Shallow = vec4(0.42, 0.75, 0.69, 1.0);
    inputs.Look.Subsurface = vec4(0.0);
    inputs.Look.Foam = vec4(1.0);
    inputs.Look.Fog = vec4(0.9, 0.3, 0.35, 0.5);
    inputs.Look.Surface = vec4(1.0, 1.0, 0.12, 1.0);
    inputs.Look.FoamDetail = vec4(1.0, 1.0, 0.1, 0.0);
    inputs.Look.Bubbles = vec4(0.0, 0.0, 0.5, 5.0);
    inputs.Look.Optics = vec4(1.0, 1.0, 1.333, 1.0);
    inputs.WorldXZ = sIn.positionWS.xz;
    inputs.SurfaceFootprint = WaterSurfaceFootprint(sIn);
    inputs.MacroNormal = normalize(sIn.normalWS);
    inputs.WaveHeight = 0.0;
    inputs.WaveFoam = 0.0;
    inputs.SimShoreFoam = 0.0;
    inputs.FoamFreshness = 1.0;
    inputs.FoamDeposit = 0.0;
    inputs.BedDepth = 1.0e6;
    inputs.BedDepthAvailable = false;
    inputs.Flow = vec2(0.0);
    inputs.FlowAvailable = false;
    inputs.Paint = vec4(0.0);
    inputs.SunDirection = normalize(-Light.uLightDirWorld.xyz);
    inputs.SunColor = Light.uLightColorWorld.rgb * Light.uLightDirWorld.w;
    inputs.SkyBase = vec3(0.0);
    inputs.SkyTowardsSun = vec3(0.0);
    inputs.SkyAwayFromSun = vec3(0.0);
    inputs.SkyDirectionality = 1.0;
    inputs.FallbackAmbient = vec3(0.0);
    inputs.Underwater = false;
    inputs.RipplePhase = vec3(0.0);
    inputs.PatternFrames = uvec2(kWaterViewPatternFrame);
    inputs.PatternShare = 0.0;
    inputs.PatternScales = vec4(1.0, 1.0, 1.0, 1.0);
    inputs.Time = Light.uTimeParams.x;
    inputs.DetailedSurface = false;
    inputs.FoamTextureAssigned = false;
    inputs.RefractionAvailable = false;
    inputs.AccumulatedShadowAvailable = false;
    inputs.UndersideMirror = 0.0;
    inputs.DepthFogFalloff = vec4(0.0, 0.0, 1.0, 0.0);
    inputs.ShallowClarity = vec2(8.0, 0.25);
    inputs.ShorelineFoam = vec2(0.65, 2.0);
    inputs.SubsurfaceDepth = vec2(10.0, 1.0);
    inputs.SubsurfaceLobe = vec3(0.0, 0.0, 5.0);
    inputs.IntersectionFoam = vec2(0.5, 0.0);
    inputs.FlowDetailScale = 0.0;
    inputs.ShallowReflectionSuppression = 0.0;
    inputs.FoamDebugMode = 0u;
    return WaterShade(sIn, inputs);
}
)";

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
        std::ofstream(m_CacheRoot / "mesh_water_surface.glsl", std::ios::binary) << kMeshWaterSurface;
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_CacheRoot, ec);
    }

    MaterialBuildContext Context() const
    {
        MaterialBuildContext context{};
        context.AdapterShaderDir = m_EngineShaderDir;
        context.CacheRoot = m_CacheRoot / "Shaders";
        return context;
    }

    // A StandardPBR mesh material whose surface is the mesh source above, beside the material file.
    MaterialBuildResult BuildMesh(bool compatProfile) const
    {
        MaterialDocument doc{};
        doc.materialName = "WaterMeshProbe";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "mesh_water_surface.glsl";
        doc.alphaMode = MaterialAlphaMode::Opaque;
        MaterialKeyword keywords = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
        if (!compatProfile)
            keywords = keywords | MaterialKeyword::IBL;
        return BuildMaterialToShaderPackage(doc, m_CacheRoot / "mesh_water.material", "mesh_water", Context(),
                                            ShaderSourceKind::SpirV, keywords,
                                            VertexAttributeFlags::HasPosition | VertexAttributeFlags::HasNormal |
                                                VertexAttributeFlags::HasUV0);
    }

    fs::path m_EngineShaderDir;
    fs::path m_CacheRoot;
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

void ExpectMeshShadesWithoutTheSea(const MaterialBuildResult& built)
{
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    ASSERT_NE(built.package, nullptr);
    EXPECT_FALSE(BindsAnyOceanResource(built)) << "the water shading must declare no resource of the Ocean feature";
}
} // namespace

// A mesh shades as water with no binding of the sea, so a mesh source needs none of the sea's passes.
TEST_F(WaterShadingCompose, AMeshShadesThroughTheSharedShadingWithoutTheSeasBindings)
{
    ExpectMeshShadesWithoutTheSea(BuildMesh(false));
}

TEST_F(WaterShadingCompose, AMeshShadesThroughTheSharedShadingInTheCompatProfile)
{
    ScopedCompatShaderProfile compat;
    ExpectMeshShadesWithoutTheSea(BuildMesh(true));
}
