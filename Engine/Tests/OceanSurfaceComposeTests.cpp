// The ocean surface registers at run time from a synthetic document, so no .material asset names it
// and no other suite composes it. These tests run the shipped document and keywords through the
// shipped composer and compiler in both shader profiles, the two that the cook and the runtime request.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Ocean/OceanSurfaceMaterial.h"
#include "OceanSurfaceMaterialInternal.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "ScopedCompatShaderProfile.h"
#include "StagedTestPaths.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

using TestSupport::ScopedCompatShaderProfile;

class OceanSurfaceCompose : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_EngineShaderDir = TestPaths::StagedRenderingShadersDir();
        if (!fs::exists(m_EngineShaderDir))
            GTEST_SKIP() << "Staged engine shader tree not found: " << m_EngineShaderDir.string();
        if (!ShaderCompileService::IsCompilerAvailable())
            GTEST_SKIP() << "no shader compiler in this build";

        m_CacheRoot = fs::temp_directory_path() / ("ge_ocean_compose_" + GUID::Generate().ToString());
        fs::create_directories(m_CacheRoot);
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_CacheRoot, ec);
    }

    // The registration pipeline, exactly as OceanForwardContributor and
    // MaterialVariantCook ask for it; `passKeywords` adds the keywords of the pass the surface draws
    // in (the height fog, the reflection slices).
    MaterialBuildResult BuildOceanSurface(bool compatProfile,
                                          MaterialKeyword passKeywords = MaterialKeyword::None,
                                          Ocean::OceanSurfaceProgram program = Ocean::OceanSurfaceProgram::Open)
    {
        MaterialBuildContext context{};
        context.AdapterShaderDir = m_EngineShaderDir;
        context.CacheRoot = m_CacheRoot / "Shaders";
        return BuildMaterialToShaderPackage(
            Ocean::BuildOceanSurfaceMaterialDocument(program), m_CacheRoot / "ocean_surface.material",
            "ocean_surface", context, ShaderSourceKind::SpirV,
            Ocean::OceanSurfaceMaterialKeywords(compatProfile) | passKeywords, VertexAttributeFlags::None);
    }

    // An ocean shader source from the staged tree the composer resolves includes from; empty when
    // the file is missing.
    std::string ReadStagedOceanSource(const char* fileName) const { return ReadStagedSource("Ocean", fileName); }

    // The shared water shading the ocean surface calls, from the same staged tree.
    std::string ReadStagedWaterShading() const { return ReadStagedSource("Water", "water_shading.glsl"); }

    std::string ReadStagedSource(const char* directory, const char* fileName) const
    {
        std::ifstream file(m_EngineShaderDir / directory / fileName, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    fs::path m_EngineShaderDir;
    fs::path m_CacheRoot;
};

// Material programs compile with optimization off, so the fragment SPIR-V names every function it
// calls: the name means the call survived the variant's defines.
bool FragmentCallsFunction(const MaterialBuildResult& built, const std::string& name)
{
    if (!built.package)
        return false;
    const auto fragment = built.package->stageBytes.find("fs");
    if (fragment == built.package->stageBytes.end())
        return false;
    const std::string call = name + "(";
    return std::search(fragment->second.begin(), fragment->second.end(), call.begin(), call.end()) !=
           fragment->second.end();
}

// Whether the program reflects a binding named `name` in any descriptor set.
bool BindsByName(const MaterialBuildResult& built, const std::string& name)
{
    if (!built.package)
        return false;
    for (const auto& set : built.package->meta.Sets)
        for (const auto& binding : set.Bindings)
            if (binding.Name == name)
                return true;
    return false;
}
} // namespace

// The sea shades through the shared water shading (Water/water_shading.glsl) from its own parameters.
TEST_F(OceanSurfaceCompose, NativeProfileVariantCompiles)
{
    const MaterialBuildResult built = BuildOceanSurface(false);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    EXPECT_FALSE(built.composedVertexSource.empty());
    EXPECT_FALSE(built.composedFragmentSource.empty());
    EXPECT_TRUE(FragmentCallsFunction(built, "WaterShade")) << "the sea must shade through WaterShade";
    EXPECT_TRUE(BindsByName(built, "OceanParamsBuffer")) << "the sea's inputs come from its own parameters";
}

TEST_F(OceanSurfaceCompose, CompatProfileVariantCompiles)
{
    ScopedCompatShaderProfile compat;
    const MaterialBuildResult built = BuildOceanSurface(true);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    EXPECT_FALSE(built.composedVertexSource.empty());
    EXPECT_FALSE(built.composedFragmentSource.empty());
    EXPECT_TRUE(FragmentCallsFunction(built, "WaterShade")) << "the sea must shade through WaterShade";
}

// The sea fills each input of the water shading from its own source, once. A swapped or dropped pair
// composes and compiles, so this pin reads the gather. The sources are read from the staged tree.
TEST_F(OceanSurfaceCompose, TheSeaGathersEachWaterInputFromItsSource)
{
    const std::string ocean = ReadStagedOceanSource("ocean_surface.glsl");
    const std::string look = ReadStagedOceanSource("ocean_surface_material.glsl");
    ASSERT_FALSE(ocean.empty());
    ASSERT_FALSE(look.empty());
    const std::vector<std::string> gather = {
        "inputs.Look = oceanLook;",
        "inputs.WorldXZ = sIn.uv0;",
        "inputs.SurfaceFootprint = surfaceFootprint;",
        "inputs.MacroNormal = macroN;",
        "inputs.WaveHeight = sIn.positionWS.y - uSeaLevel;",
        "inputs.WaveFoam = foamSimulated ? clamp(foamData.r, 0.0, 1.0) : fftFoam;",
        "inputs.SimShoreFoam = foamSimulated ? clamp(foamData.g, 0.0, 1.0) : 0.0;",
        "inputs.FoamFreshness = foamSimulated ? clamp(foamData.b, 0.0, 1.0) : 1.0;",
        "inputs.FoamDeposit = foamSimulated ? clamp(foamData.a, 0.0, 1.0) : fftFoam;",
        "inputs.BedDepth = OceanSampleSeabedDepth(sIn.uv0);",
        "inputs.BedDepthAvailable = uSeabedDepthAvailable != 0u;",
        "inputs.Flow = OceanSampleFlow(sIn.uv0);",
        "inputs.FlowAvailable = uFlowAvailable != 0u;",
        "inputs.Paint = OceanSampleAlbedo(sIn.uv0);",
        "inputs.SunDirection = uSunDirection.xyz;",
        "inputs.SunColor = uSunColor.rgb;",
        "inputs.SkyBase = uSkyBase.rgb;",
        "inputs.SkyTowardsSun = uSkyTowardsSun.rgb;",
        "inputs.SkyAwayFromSun = uSkyAwayFromSun.rgb;",
        "inputs.SkyDirectionality = uSkyDirectionality;",
        "inputs.FallbackAmbient = OceanSkyAmbient();",
        "inputs.Underwater = uUnderwater != 0u;",
        "inputs.RipplePhase = uDetailRipplePhase;",
        "inputs.Time = uTime;",
        "inputs.DetailedSurface = OceanMaterialNormalAvailable() != 0u;",
        "inputs.FoamTextureAssigned = OceanFoamTextureAssigned();",
        "inputs.RefractionAvailable = uRefractionFlags.x != 0u;",
        "inputs.AccumulatedShadowAvailable = OceanAccumulatedShadowAvailable();",
        "inputs.UndersideMirror = uPlanarReflectionAvailable != 0u "
        "? clamp(uPlanarReflectionStrength, 0.0, 1.0) : 0.0;",
        "inputs.DepthFogFalloff = uDepthFogFalloff;",
        "inputs.ShallowClarity = vec2(uShallowClarityDistance, uShallowClarityFloor);",
        "inputs.ShorelineFoam = vec2(uShorelineFoamMaxDepth, uShorelineFoamStrength);",
        "inputs.SubsurfaceDepth = vec2(uSubSurfaceDepthMax, uSubSurfaceDepthPower);",
        "inputs.SubsurfaceLobe = vec3(uSubSurfaceBase, uSubSurfaceSun, uSubSurfaceSunFallOff);",
        "inputs.IntersectionFoam = vec2(uIntersectionFoamDepth, uIntersectionFoamStrength);",
        "inputs.FlowDetailScale = uFlowDetailScale;",
        "inputs.ShallowReflectionSuppression = uShallowRefractionReflectionSuppression;",
        "inputs.FoamDebugMode = uFoamDebugMode;",
    };
    for (const std::string& line : gather)
    {
        const std::size_t at = ocean.find(line);
        EXPECT_NE(at, std::string::npos) << line;
        if (at == std::string::npos)
            continue;
        const std::string field = line.substr(0, line.find('=') + 1);
        EXPECT_EQ(ocean.find(field, at + 1), std::string::npos) << field << " is written twice";
    }
    for (const char* line :
         {"oceanLook.Deep = uDeepColor;", "oceanLook.Diffuse = uDiffuse;", "oceanLook.Grazing = uDiffuseGrazing;",
          "oceanLook.Shadow = uDiffuseShadow;", "oceanLook.Shallow = uSubSurfaceShallowCol;",
          "oceanLook.Subsurface = uSubSurfaceColour;", "oceanLook.Foam = uFoamColor;",
          "oceanLook.Fog = uDepthFogRefraction;",
          "oceanLook.Surface = vec4(uNormalsStrength, uNormalsScale, uRoughness, uSpecular);",
          "oceanLook.FoamDetail = vec4(uFoamAmount, uFoamScale, uFoamFeather, uFoamNormalStrength);",
          "oceanLook.Bubbles = vec4(uFoamBubbleCoverage, uFoamBubbleParallax, uFoamRoughness, uFresnelPower);",
          "oceanLook.Optics = vec4(uReflectionStrength, uIorAir, uIorWater, uSubsurfaceStrength);"})
        EXPECT_NE(look.find(line), std::string::npos) << line;
}

// The simulations that run in the anchor frame add the anchor's term last, so at anchor (0,0) each keeps the
// operations of the world formula (no new product can fuse into it). A changed expression composes and compiles,
// so this pins the text of each.
TEST_F(OceanSurfaceCompose, TheAnchorFrameSimulationsAddTheAnchorsTermLast)
{
    const std::vector<std::pair<const char*, const char*>> pins = {
        {"ocean_combine.comp", "vec2 uv = anchorXZ / worldSize + fract(patternOffset / worldSize);"},
        {"ocean_height_query.comp", "vec2 uv = anchorXZ / worldSize + fract(patternOffset / worldSize);"},
        {"ocean_foam_sim.comp", "vec2 uv = worldXZ / worldSize + fract(patternOffset / worldSize);"},
        {"ocean_wavemask_sim.comp", "float phase = (k * dot(dir, anchorXZ) + uTimePad.x * k * c) + anchorPhase;"},
        {"ocean_wavemask_sim.comp", "OceanLocalWavePacketHeight(worldXZ, src.LocalWaves, uSourceWavePhases[s],"},
        {"ocean_wavemask_sim.comp", "OceanLocalWavePacketHeight(worldXZ, poly.LocalWaves, uPolygonWavePhases[p],"},
    };
    for (const auto& [file, line] : pins)
    {
        const std::string source = ReadStagedOceanSource(file);
        ASSERT_FALSE(source.empty()) << file;
        EXPECT_NE(source.find(line), std::string::npos) << file << ": " << line;
    }
}

// The surface draws relative to its view's sector and adds each term of that sector last (the ring snap
// phase, the pattern offset, the wave phase), so at sector X and Z 0 each keeps the operations of the world
// formula. The vertex takes the ring eye from its own parameters, not the 32-bit camera position.
TEST_F(OceanSurfaceCompose, TheSurfaceAddsItsViewsSectorTermsLast)
{
    const std::vector<std::pair<const char*, const char*>> pins = {
        {"ocean_common.glsl", "return point / worldSize + fract(uPatternOffset / worldSize);"},
        {"ocean_common.glsl", "float phase = (k * dot(dir, pointXZ) + uTime * wf) + w.SectorPhase;"},
        {"ocean_ring_layout.glsl", "vec2 eyeXZ = camPos.xz + snapPhase;"},
        {"ocean_ring_layout.glsl", "vec2 pointXZ = eyeXZ + gridData.xy * rootScale;"},
        {"ocean_ring_layout.glsl", "pointXZ -= fract(eyeXZ / snapWidth) * snapWidth;"},
        {"ocean_ring_layout.glsl", "float taxicab = max(abs(pointXZ.x - eyeXZ.x), abs(pointXZ.y - eyeXZ.y));"},
        {"ocean_ring_layout.glsl", "result.pointXZ = pointXZ - snapPhase;"},
        {"ocean_vertex_modifier.glsl", "vec3 camPos = vec3(uRingEyeX, uRingEyeY, uRingEyeZ);"},
        {"ocean_vertex_modifier.glsl", "OceanWriteVertexSectorPath(v, pos);"},
        {"ocean_vertex_sector.glsl", "ivec3 viewSector = ivec3(Cam.uRenderOriginSector.x, 0, Cam.uRenderOriginSector.z);"},
        {"ocean_vertex_sector.glsl", "v.worldPosition = vec3(pos.x + float(viewSector.x) * GE_SECTOR_SIZE, pos.y,"},
        {"ocean_material_profiles.glsl", "(inside ? edgeDistance : -edgeDistance) + OceanMaterialEdgeWarp(p, edgePhase);"},
        {"ocean_material_profiles.glsl",
         "float broad = sin((phase.x + 1.3 * sin(phase.y * 0.71 + edgePhase.y)) + edgePhase.x);"},
        {"ocean_material_profiles.glsl",
         "float fine = sin((phase.y * 0.83 + 1.1 * sin(phase.x + edgePhase.w)) + edgePhase.z);"},
        {"ocean_material_profiles.glsl", "const vec2 GE_OCEAN_MATERIAL_EDGE_WAVELENGTHS = vec2(26.0, 9.0);"},
        {"ocean_material_profiles.glsl", "const float kTau = 6.2831853;"},
        {"ocean_surface.glsl", "OceanResolveSurfaceMaterial(sIn.uv0, uMaterialEdgePhase);"},
        {"ocean_surface.glsl", "return texture(uOceanFoamBubble, p + offset.Texture).r;"},
        {"ocean_surface.glsl", "return texture(GE_BTEX(oceanFoamTexture, GE_TS_REPEAT), p + offset.Texture).r;"},
        {"ocean_common.glsl",
         "vec2 distUV = worldXZ / max(uCausticsDistortionScale, 1e-3) + uCausticsDistortionOffset;"},
        {"ocean_common.glsl", "vec2 uv1 = (basePos * invScale + vec2(0.044 * t + 17.16, -0.169 * t) + 1.30 * distort) "
                              "+ uCausticsOffset.xy;"},
        {"ocean_common.glsl", "vec2 uv2 = (1.37 * basePos * invScale + vec2(0.248 * t, 0.117 * t) + 1.77 * distort) "
                              "+ uCausticsOffset.zw;"},
        {"ocean_common.glsl", "float invScale = 1.0 / max(uCausticsScale, 1e-3);"},
    };
    for (const auto& [file, line] : pins)
    {
        const std::string source = ReadStagedOceanSource(file);
        ASSERT_FALSE(source.empty()) << file;
        EXPECT_NE(source.find(line), std::string::npos) << file << ": " << line;
    }
    const std::string common = ReadStagedOceanSource("ocean_common.glsl");
    const std::string sample = "vec2 uv = OceanFFTPatternUV(pointXZ, worldSize);";
    const std::size_t first = common.find(sample);
    EXPECT_NE(first, std::string::npos) << "the surface FFT reads the view's pattern offset";
    EXPECT_NE(common.find(sample, first + 1), std::string::npos) << "the local FFT reads the view's pattern offset";
    EXPECT_EQ(common.find("vec2 uv = worldXZ / worldSize;"), std::string::npos);
    EXPECT_EQ(ReadStagedOceanSource("ocean_vertex_modifier.glsl").find("uCameraPos"), std::string::npos)
        << "the ring eye is the view's exact eye, not the 32-bit camera position";

    const std::string water = ReadStagedWaterShading();
    ASSERT_FALSE(water.empty());
    // Each pattern of the water shading adds its own term last, and its constants are the ones that
    // WriteOceanPatternFrame (OceanPatternFrame.h) reduces by.
    for (const char* line :
         {"vec2 foamSampleXZ = inputs.WorldXZ;",
          "detail = WaterDetailNormal(detailUV * normalsScale, inputs.RipplePhase, inputs.Time);",
          "detailFootprint, inputs.Time);", "WaterCaustics(inputs.WorldXZ, waterDist, sunDir);",
          "float p1 = (dot(kRippleDirection1, pointXZ) * kRippleWavenumber1 + time * 1.7) + phase.x;",
          "float p2 = (dot(kRippleDirection2, pointXZ) * kRippleWavenumber2 + time * 2.3) + phase.y;",
          "float p3 = (dot(kRippleDirection3, pointXZ) * kRippleWavenumber3 + time * 3.1) + phase.z;",
          "const vec2 kRippleDirection1 = vec2(0.80, 0.60);", "const vec2 kRippleDirection2 = vec2(-0.50, 0.86);",
          "const vec2 kRippleDirection3 = vec2(0.20, -0.98);",
          "const float kRippleWavenumber1 = 1.30, kRippleWavenumber2 = 2.10, kRippleWavenumber3 = 3.70;",
          "vec2 uv = worldXZ / tileSize;", "vec2 offset = WaterDetailNormalOffset(level);",
          "vec2 a = WaterDetailNormalSample((uv + time * vec2(0.025, 0.018)) + offset, dx, dy) * 2.0 - 1.0;",
          "vec2 b = WaterDetailNormalSample((vec2(-uv.y, uv.x) + time * vec2(-0.017, 0.023)) "
          "+ vec2(-offset.y, offset.x),",
          "float tile = 8.0 * exp2(floor(level));",
          "vec2 ip = floor(p) + cells;",
          "WaterWorley(p * 0.6 + vec2(time * 0.03, time * 0.02) + offset.Macro.zw, offset.Macro.xy);",
          "WaterWorley(p * 2.3 - vec2(time * 0.05, time * 0.04) + offset.Micro.zw, offset.Micro.xy);",
          "vec2 contactUV = foamSampleXZ / max(foamScale, 0.01);",
          "WaterFoamPattern(contactUV * 0.85 + vec2(inputs.Time * 0.07, -inputs.Time * 0.035),",
          "WaterFoamPattern(contactUV * 2.6 - vec2(inputs.Time * 0.04, inputs.Time * 0.055),",
          "float foamTile = max(foamScale, 0.01) / 1.25;",
          "vec2 foamUV = 1.25 * foamSampleXZ / max(foamScale, 0.01) + vec2(inputs.Time * 0.1);",
          "float bubbleTile = max(foamScale, 0.01) / 0.74;",
          "vec2 bubbleUV = (foamSampleXZ + 0.5 * inputs.Time * kFoamWindDirection) * (0.74 / max(foamScale, 0.01)) +"})
        EXPECT_NE(water.find(line), std::string::npos) << line;
    EXPECT_EQ(water.find("worldXZ / tileSize + "), std::string::npos)
        << "the detail tile offset sits between the quotient and the drift, so the drift can fuse in another way";
    EXPECT_EQ(water.find("PatternOrigin"), std::string::npos) << "no pattern reads the FFT's offset";
}

// The sea draws past the far plane of a perspective view: its vertex sets a floor on the clip depth, and the adapter
// raises the projected depth to that floor in a perspective view only, so an orthographic view clips the sea at its far
// plane. A dropped floor composes and compiles, so this pins the staged text.
TEST_F(OceanSurfaceCompose, TheSeaFloorsItsClipDepthInAPerspectiveViewOnly)
{
    const std::string modifier = ReadStagedOceanSource("ocean_vertex_modifier.glsl");
    const std::string adapter = ReadStagedSource("Adapters", "adapter_vertex.glsl");
    ASSERT_FALSE(modifier.empty());
    ASSERT_FALSE(adapter.empty());
    EXPECT_NE(modifier.find("v.minClipDepth = GE_OCEAN_HORIZON_CLIP_DEPTH;"), std::string::npos);
    EXPECT_NE(adapter.find("    if (vo.minClipDepth >= 0.0 && Cam.uP[3][3] == 0.0)\n"
                           "        geClipPos.z = max(geClipPos.z, vo.minClipDepth);\n"),
              std::string::npos);
}

// The underwater composite and the light shafts read positions in the view's frame and add each term of the view's
// sector last (the FFT pattern offset, the wave phase, the caustics offset and phases, the god-ray cells and band
// phase), so at sector X and Z 0 each keeps the operations of the world formula. The god rays take the shadow
// cascades' frame from a point of the view's frame: only the render origin's Y is still in the point.
TEST_F(OceanSurfaceCompose, TheUnderwaterPassesAddTheirViewsSectorTermsLast)
{
    const std::vector<std::pair<const char*, const char*>> pins = {
        {"ocean_lightshafts.frag", "return worldXZ / worldSize + fract(uPatternOffset.xy / worldSize);"},
        {"ocean_lightshafts.frag", "float phase = (k * dot(dir, worldXZ) + uTime.x * (k * c)) + uWavePhases[i / 4][i % 4];"},
        {"ocean_lightshafts.frag", "float invScale = 1.0 / max(uCaustics.x, 1.0e-3);"},
        {"ocean_lightshafts.frag", "(basePos * invScale + vec2(0.044 * t + 17.16, -0.169 * t)) + uCausticsOffset.xy"},
        {"ocean_lightshafts.frag", "(1.37 * basePos * invScale + vec2(0.248 * t, 0.117 * t)) + uCausticsOffset.zw"},
        {"ocean_underwater.frag", "return worldXZ / worldSize + fract(uPatternOffset.xy / worldSize);"},
        {"ocean_underwater.frag", "float phase = (k * dot(dir, worldXZ) + uMisc.w * (k * c)) + uWavePhases[i / 4][i % 4];"},
        {"ocean_underwater.frag", "float invScale = 1.0 / max(uCaustics.x, 0.01);"},
        {"ocean_underwater.frag", "vec2 distortion = vec2(sin((basePos.y / uCausticsFocus.z + t * 0.23) + "
                                  "uCausticsDistortionPhase.x),"},
        {"ocean_underwater.frag", "cos((basePos.x / uCausticsFocus.z - t * 0.19) + uCausticsDistortionPhase.y)) * "
                                  "uCausticsFocus.y;"},
        {"ocean_underwater.frag", "(causticUV + vec2(0.044 * t + 17.16, -0.169 * t)) + uCausticsOffset.xy"},
        {"ocean_underwater.frag", "(1.37 * causticUV + vec2(0.248 * t, 0.117 * t)) + uCausticsOffset.zw"},
        {"ocean_underwater.frag", "vec2 i = floor(p) + cells;"},
        {"ocean_underwater.frag", "float broad = OceanValueNoise(uv + uGodRayCells[0].zw, uGodRayCells[0].xy);"},
        {"ocean_underwater.frag", "OceanValueNoise((uv * 2.13 + vec2(9.7, -3.1) - wind.yx * t * 0.035) + "
                                  "uGodRayCells[1].zw, uGodRayCells[1].xy);"},
        {"ocean_underwater.frag", "OceanValueNoise((uv * 4.31 + vec2(-2.4, 6.8) + wind * t * 0.025) + "
                                  "uGodRayCells[2].zw, uGodRayCells[2].xy);"},
        {"ocean_underwater.frag", "float bands = sin((dot(entryXZ, normalize(vec2(0.62, -0.78))) * scale * 9.0 + "
                                  "t * 0.8) + uGodRayBandPhase.x);"},
        {"ocean_underwater.frag", "float scale = max(density, 1.0) * 0.0125;"},
        {"ocean_god_ray_shadow.glsl",
         "ge_shadowVP[cascadeIdx] * vec4(posWS - vec3(0.0, GE_ViewOrigin().y, 0.0), 1.0);"},
    };
    for (const auto& [file, line] : pins)
    {
        const std::string source = ReadStagedOceanSource(file);
        ASSERT_FALSE(source.empty()) << file;
        EXPECT_NE(source.find(line), std::string::npos) << file << ": " << line;
    }
    const std::pair<const char*, const char*> mixes[] = {
        {"ocean_lightshafts.frag", "worldXZ / worldSize, float(c)"},
        {"ocean_lightshafts.frag", "float phase = k * dot(dir, worldXZ)"},
        {"ocean_lightshafts.frag", "basePos * invScale + vec2(0.044 * t + 17.16, -0.169 * t), 0.0)"},
        {"ocean_underwater.frag", "vec2 uv = worldXZ / worldSize;"},
        {"ocean_underwater.frag", "float phase = k * dot(dir, worldXZ)"},
        {"ocean_underwater.frag", "sin(basePos.y / uCausticsFocus.z + t * 0.23)"},
        {"ocean_underwater.frag", "1.37 * (causticUV"},
        {"ocean_underwater.frag", "(causticUV + uCausticsOffset"},
        {"ocean_underwater.frag", "OceanValueNoise(uv)"},
        {"ocean_underwater.frag", "OceanValueNoise(uv * 2.13"},
        {"ocean_god_ray_shadow.glsl", "posWS - GE_ViewOrigin()"},
    };
    for (const auto& [file, mix] : mixes)
        EXPECT_EQ(ReadStagedOceanSource(file).find(mix), std::string::npos) << file << " mixes frames: " << mix;
    for (const char* file : {"ocean_lightshafts.frag", "ocean_underwater.frag"})
    {
        const std::string source = ReadStagedOceanSource(file);
        const std::string sample = "FFTPatternUV(worldXZ, worldSize)";
        const std::size_t first = source.find(sample);
        EXPECT_NE(first, std::string::npos) << file << ": the FFT reads the view's pattern offset";
        EXPECT_NE(source.find(sample, first + 1), std::string::npos)
            << file << ": the local FFT reads the view's pattern offset";
    }
}

// A water material whose normals or foam scale is its own reads the detail normal and foam patterns in its own
// frame: the source keeps the fragment's frames in two slots, the hooks return a record's offsets, and the shading
// reads both slots in a blend band and blends the results. A material with the ocean's scales reads the view's.
// The slot lines pinned here are the ones the CPU port OceanPatternSlots (OceanViewFrameTests.cpp) mirrors.
TEST_F(OceanSurfaceCompose, AMaterialWithScalesOfItsOwnReadsItsOwnPatternFrame)
{
    const std::vector<std::pair<const char*, const char*>> pins = {
        {"ocean_surface_material.glsl", "OceanBlendPatternFrame(i, m, weight);"},
        {"ocean_surface_material.glsl", "oceanPatternScales = vec4(uNormalsScale, uFoamScale, uNormalsScale, uFoamScale);"},
        {"ocean_surface_material.glsl", "if (scales == oceanPatternScales.xy)"},
        {"ocean_surface_material.glsl", "oceanPatternShare *= 1.0 - weight;"},
        {"ocean_surface_material.glsl", "uint frame = scales == vec2(uNormalsScale, uFoamScale) ? kWaterViewPatternFrame : index;"},
        {"ocean_surface_material.glsl", "if (oceanPatternShare <= 0.0 || scales == oceanPatternScales.zw)"},
        {"ocean_surface_material.glsl", "        oceanPatternFrames.y = frame;\n"
                                        "        oceanPatternScales.zw = scales;\n"
                                        "        oceanPatternShare = mix(oceanPatternShare, 1.0, weight);\n"},
        {"ocean_surface_material.glsl", "float first = (1.0 - oceanPatternShare) * (1.0 - weight);"},
        {"ocean_surface_material.glsl", "float second = oceanPatternShare * (1.0 - weight);"},
        {"ocean_surface_material.glsl", "    if (first <= second)\n"
                                        "    {\n"
                                        "        oceanPatternFrames.x = oceanPatternFrames.y;\n"
                                        "        oceanPatternScales.xy = oceanPatternScales.zw;\n"
                                        "        first = second;\n"
                                        "    }\n"
                                        "    oceanPatternFrames.y = frame;\n"
                                        "    oceanPatternScales.zw = scales;\n"
                                        "    oceanPatternShare = weight / (first + weight);\n"},
        {"ocean_surface.glsl", "return oceanMaterials[waterPatternFrame].patternFrame.detailNormalOffset[tileLevel];"},
        {"ocean_surface.glsl", "offset.Texture = oceanMaterials[waterPatternFrame].patternFrame.foamTextureOffset[read];"},
        {"ocean_surface.glsl", "return oceanMaterials[waterPatternFrame].patternFrame.ripplePhase.xyz;"},
        {"ocean_surface.glsl", "inputs.PatternFrames = oceanPatternFrames;"},
        {"ocean_surface.glsl", "inputs.PatternShare = oceanPatternShare;"},
        {"ocean_surface.glsl", "inputs.PatternScales = oceanPatternScales;"},
    };
    for (const auto& [file, line] : pins)
    {
        const std::string source = ReadStagedOceanSource(file);
        ASSERT_FALSE(source.empty()) << file;
        EXPECT_NE(source.find(line), std::string::npos) << file << ": " << line;
    }
    const std::string water = ReadStagedWaterShading();
    ASSERT_FALSE(water.empty());
    for (const char* line :
         {"WaterPatternReads patterns = WaterReadFragmentPatterns(inputs, normalsScale, foamScale, Nmacro, V, texturedFoam);",
          "waterPatternFrame = frame;", "inputs.RipplePhase = WaterRipplePatternPhase(inputs.RipplePhase);",
          "first.Detail = normalize(mix(first.Detail, second.Detail, share));",
          "first.Coverage = mix(first.Coverage, second.Coverage, share);",
          "first.Bubbles = mix(first.Bubbles, second.Bubbles, share);"})
        EXPECT_NE(water.find(line), std::string::npos) << line;
}

// The reads of each pattern slot take implicit derivatives (the foam textures, the detail normal gradients), so each
// slot's branch condition is the same in the four fragments of a quad: it comes from GE_QuadAny, which runs before
// both branches. With share 0 a fragment still returns the first slot's reads unchanged.
TEST_F(OceanSurfaceCompose, EachPatternSlotBranchesOnAConditionOfTheWholeQuad)
{
    const std::string water = ReadStagedWaterShading();
    ASSERT_FALSE(water.empty());
    const std::size_t quad = water.find("bvec2 quadReads = bvec2(GE_QuadAny(share < 1.0), GE_QuadAny(share > 0.0));");
    const std::size_t firstRead = water.find("if (quadReads.x)");
    const std::size_t secondRead = water.find("if (quadReads.y)");
    ASSERT_NE(quad, std::string::npos);
    ASSERT_NE(firstRead, std::string::npos);
    ASSERT_NE(secondRead, std::string::npos);
    EXPECT_LT(quad, firstRead);
    EXPECT_LT(firstRead, secondRead);
    EXPECT_EQ(water.find("if (share < 1.0)"), std::string::npos) << "a slot read branches on a per-fragment share";
    for (const char* line : {"bool viewOnly = share <= 0.0 && inputs.PatternFrames.x == kWaterViewPatternFrame;",
                             "if (share <= 0.0)\n        return first;"})
        EXPECT_NE(water.find(line), std::string::npos) << line;
}

// A water material's frame enters the pattern slots of all four fragments of a quad where one fragment has weight,
// so at a band's outer edge each slot holds one frame in the quad and its reads take derivatives in that frame. The
// look blends only where the weight is above 0. OceanPatternSlots.AtTheOuterEdgeOfABandEachSlotHoldsOneFrameInTheQuad
// (OceanViewFrameTests.cpp) holds the slots that follow.
TEST_F(OceanSurfaceCompose, AMaterialsFrameEntersTheSlotsOfTheWholeQuad)
{
    const std::string look = ReadStagedOceanSource("ocean_surface_material.glsl");
    ASSERT_FALSE(look.empty());
    EXPECT_NE(look.find("#include \"Includes/quad_any.glsl\""), std::string::npos);
    const std::size_t loop = look.find("for (uint i = 0u; i < oceanMaterialMeta.x; ++i)");
    ASSERT_NE(loop, std::string::npos);
    EXPECT_NE(look.find("float weight = OceanMaterialWeight(oceanMaterials[i].material, pointXZ, edgePhase);", loop),
              std::string::npos);
    const std::size_t quad = look.find("        if (!GE_QuadAny(weight > 0.0))\n"
                                       "            continue;\n"
                                       "        OceanWaterMaterial m = oceanMaterials[i].material;\n"
                                       "        OceanBlendPatternFrame(i, m, weight);\n"
                                       "        if (weight <= 0.0)\n"
                                       "            continue;\n"
                                       "        oceanLook.Deep = mix(oceanLook.Deep, m.deep, weight);\n");
    ASSERT_NE(quad, std::string::npos);
    EXPECT_EQ(look.find("continue;", loop), look.find("continue;", quad))
        << "a fragment leaves the loop before the quad decision";
}

// The sea's surface and the underwater pass make their quad decisions through one function, GE_QuadAny
// (Includes/quad_any.glsl): the OR of a flag over the 2x2 quad from two fine derivatives.
TEST_F(OceanSurfaceCompose, TheWaterPassesShareOneQuadDecision)
{
    const std::string quadAny = ReadStagedSource("Includes", "quad_any.glsl");
    ASSERT_FALSE(quadAny.empty());
    for (const char* line : {"float pixel = value ? 1.0 : 0.0;", "float row = min(pixel + abs(dFdxFine(pixel)), 1.0);",
                             "return row + abs(dFdyFine(row)) > 0.5;"})
        EXPECT_NE(quadAny.find(line), std::string::npos) << line;
    const std::string water = ReadStagedWaterShading();
    const std::string surface = ReadStagedOceanSource("ocean_surface.glsl");
    const std::string underwater = ReadStagedOceanSource("ocean_underwater.frag");
    ASSERT_FALSE(water.empty());
    ASSERT_FALSE(surface.empty());
    ASSERT_FALSE(underwater.empty());
    for (const std::string* source : {&water, &surface, &underwater})
    {
        EXPECT_NE(source->find("#include \"Includes/quad_any.glsl\""), std::string::npos);
        EXPECT_EQ(source->find("dFdyFine(row"), std::string::npos) << "a second copy of the quad decision";
    }
    EXPECT_NE(surface.find("if (!GE_QuadAny(!oceanFragmentClipped))"), std::string::npos);
    EXPECT_NE(underwater.find("bool shadeQuad = GE_QuadAny(pixelSeesWater);"), std::string::npos);
}

// The water reflects the sky once: the program runs the standard environment term, so the shading
// limits that term's lobe to the foam and paint coverage, written once. This pins the staged source;
// it does not execute it.
TEST_F(OceanSurfaceCompose, NativeProfileWaterTakesNoStandardEnvironmentSpecular)
{
    const MaterialBuildResult built = BuildOceanSurface(false);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    ASSERT_NE(built.composedFragmentSource.find("GE_EvaluateIBL(so,"), std::string::npos)
        << "the native ocean program is expected to run the standard environment term";

    const std::string surface = ReadStagedWaterShading();
    ASSERT_FALSE(surface.empty());
    EXPECT_EQ(ReadStagedOceanSource("ocean_surface.glsl").find("o.environmentSpecularCoverage"), std::string::npos)
        << "the ocean surface writes no output field of its own: the water shading writes them";
    const std::size_t coverage = surface.find("o.environmentSpecularCoverage = albedoCoverage;");
    ASSERT_NE(coverage, std::string::npos)
        << "the ocean must limit the standard environment lobe to its foam and paint coverage";
    std::size_t writes = 0;
    for (std::size_t at = surface.find("o.environmentSpecularCoverage"); at != std::string::npos;
         at = surface.find("o.environmentSpecularCoverage", at + 1))
        ++writes;
    EXPECT_EQ(writes, 1u) << "a second write would override the foam and paint coverage";
    EXPECT_LT(surface.rfind("albedoCoverage = "), coverage)
        << "the coverage must be written after the last write to albedoCoverage";
    EXPECT_GT(surface.find("return o;", coverage), coverage);
}

// The water publishes its reflection weight and its emitted reflection once each, so the environment
// term and screen-space reflections replace all of it; neither file samples the environment cube.
// This pins the staged sources; it does not execute them.
TEST_F(OceanSurfaceCompose, NativeProfileWaterPublishesItsReflection)
{
    const MaterialBuildResult built = BuildOceanSurface(false);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    ASSERT_NE(built.composedFragmentSource.find("GE_EvaluateIBL(so,"), std::string::npos)
        << "the native ocean program is expected to run the standard environment term";

    const std::string surface = ReadStagedWaterShading();
    const std::string ocean = ReadStagedOceanSource("ocean_surface.glsl");
    ASSERT_FALSE(surface.empty());
    ASSERT_FALSE(ocean.empty());
    for (const char* field : {"o.environmentReflectionWeight =", "o.emittedReflection ="})
    {
        std::size_t writes = 0;
        for (std::size_t at = surface.find(field); at != std::string::npos; at = surface.find(field, at + 1))
            ++writes;
        EXPECT_EQ(writes, 1u) << field << " must be written once";
    }
    for (const std::string* source : {&surface, &ocean})
        EXPECT_EQ(source->find("ge_prefilterCube"), std::string::npos)
            << "the water's environment reflection must come from the environment term, not a sample of its own";
}

namespace
{
// The highest colour location the fragment stage of `built` writes, or -1 with no colour output.
int HighestFragmentColorLocation(const MaterialBuildResult& built)
{
    if (!built.package)
        return -1;
    const auto fs = built.package->meta.Stages.find("fs");
    if (fs == built.package->meta.Stages.end())
        return -1;
    int highest = -1;
    for (const auto& output : fs->second.Outputs)
        if (!output.Builtin)
            highest = std::max(highest, static_cast<int>(output.Location));
    return highest;
}
} // namespace

// The cook's rows for the surface with the screen-space reflection slices: the variant compiles
// and its fragment stage writes the slices at locations 1 to 3 (the normal and roughness, the
// replaced weight and the incident radiance), and the variant without the keyword writes the
// colour only. This checks the composed programs, not the draw: that the water draws with the
// slices program is RenderPipelineDeclareTests.WaterSurfaceDrawsTheProgramThatWritesTheSlices.
TEST_F(OceanSurfaceCompose, NativeProfileReflectionSlicesVariantWritesTheSlices)
{
    const MaterialBuildResult withSlices = BuildOceanSurface(false, MaterialKeyword::SSSRNormalRoughness);
    ASSERT_TRUE(withSlices.success) << (withSlices.errors.empty() ? std::string{} : withSlices.errors.front());
    EXPECT_EQ(HighestFragmentColorLocation(withSlices), 3);

    const MaterialBuildResult colorOnly = BuildOceanSurface(false);
    ASSERT_TRUE(colorOnly.success) << (colorOnly.errors.empty() ? std::string{} : colorOnly.errors.front());
    EXPECT_EQ(HighestFragmentColorLocation(colorOnly), 0);
}

// The water reflects the sun once, through the adapter's standard lobe at the water's F0 (the larger
// index over the smaller). The emission takes the sun's color as a hue only, read once from the input
// the ocean surface gives. This pins the staged sources; it does not execute them.
TEST_F(OceanSurfaceCompose, NativeProfileWaterReflectsTheSunOnce)
{
    const MaterialBuildResult built = BuildOceanSurface(false);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    ASSERT_NE(built.composedFragmentSource.find("GE_AccumulateClusteredLighting("), std::string::npos)
        << "the native ocean program is expected to run the standard light loop, sun included";

    const std::string surface = ReadStagedWaterShading();
    const std::string ocean = ReadStagedOceanSource("ocean_surface.glsl");
    const std::string parameters = ReadStagedOceanSource("ocean_common.glsl");
    ASSERT_FALSE(surface.empty());
    ASSERT_FALSE(ocean.empty());
    ASSERT_FALSE(parameters.empty());

    const std::size_t ior =
        surface.find("o.specularIor = max(iorWater, iorAir) / max(min(iorWater, iorAir), 1.0);");
    EXPECT_NE(ior, std::string::npos) << "the standard sun lobe must take the water's F0";
    if (ior != std::string::npos)
    {
        EXPECT_EQ(surface.find("o.specularIor", ior + 1), std::string::npos)
            << "a second write would override the water's F0";
        EXPECT_GT(surface.find("return o;", ior), ior);
    }

    std::size_t emissiveWrites = 0;
    for (std::size_t at = surface.find("o.emissive ="); at != std::string::npos;
         at = surface.find("o.emissive =", at + 1))
        ++emissiveWrites;
    EXPECT_NE(surface.find("o.emissive = body * (1.0 - albedoCoverage);"), std::string::npos)
        << "the open water emits its body and its environment reflection, no sun term";
    EXPECT_EQ(parameters.find("uDirectionalLight"), std::string::npos)
        << "the ocean's own sun glitter dials are gone: the sun reflects through the standard lobe";
    EXPECT_EQ(surface.find("uDirectionalLight"), std::string::npos);
    EXPECT_EQ(ocean.find("uDirectionalLight"), std::string::npos);
    EXPECT_EQ(ocean.find("o.emissive"), std::string::npos) << "the ocean surface emits through the shading only";
    EXPECT_EQ(emissiveWrites, 2u) << "the body above water and the debug view; no other emission";

    const std::string oceanSunColor = "inputs.SunColor = uSunColor.rgb;";
    const std::size_t oceanSunColorAt = ocean.find(oceanSunColor);
    ASSERT_NE(oceanSunColorAt, std::string::npos) << "the ocean gives the shading the sun's color as its input";
    EXPECT_EQ(ocean.find("uSunColor"), ocean.find("uSunColor", oceanSunColorAt));
    EXPECT_EQ(ocean.find("uSunColor", oceanSunColorAt + oceanSunColor.size()), std::string::npos)
        << "a second read of the sun's color adds sunlight to the emission";
    EXPECT_EQ(surface.find("uSunColor"), std::string::npos) << "the shading reads the sun's color from its input";

    const std::string sunColor = "vec3 sunCol = inputs.SunColor;";
    const std::string sunHue = "vec3 sunTint = sunCol / max(max(sunCol.r, sunCol.g), max(sunCol.b, 1e-3));";
    const std::size_t sunColorAt = surface.find(sunColor);
    const std::size_t sunHueAt = surface.find(sunHue);
    ASSERT_NE(sunColorAt, std::string::npos) << "the surface reads the sun's color once, as sunCol";
    ASSERT_NE(sunHueAt, std::string::npos) << "the surface takes the sun's hue as sunTint";
    EXPECT_EQ(surface.find("inputs.SunColor"), surface.find("inputs.SunColor", sunColorAt));
    EXPECT_EQ(surface.find("inputs.SunColor", sunColorAt + sunColor.size()), std::string::npos)
        << "a second read of the sun's color adds sunlight to the emission";
    // The light through the crests is the sun's light that the water lets through, not a reflection of it: the one
    // reader of the sun's own light beside its hue.
    const std::string crests = "inputs.SubsurfaceLobe.y, sunLobe, skyAmbient, sunCol, shadow)";
    const std::size_t crestsAt = surface.find(crests);
    ASSERT_NE(crestsAt, std::string::npos) << "the light through the crests takes the sun's light under the shadow";
    for (std::size_t at = surface.find("sunCol"); at != std::string::npos; at = surface.find("sunCol", at + 1))
    {
        const bool declared = at >= sunColorAt && at < sunColorAt + sunColor.size();
        const bool hue = at >= sunHueAt && at < sunHueAt + sunHue.size();
        const bool throughCrests = at >= crestsAt && at < crestsAt + crests.size();
        EXPECT_TRUE(declared || hue || throughCrests)
            << "sunCol is read outside its hue and the light through the crests at offset " << at
            << ": the sun's own light reflects through the standard lobe only";
    }
}

// The adapter filters the light of what stands under the sea's rest level (water_light.glsl). A wave trough lies under
// that level too, with no water over it, so the program of the water's own face must not ask how much water lies
// above it. Its lights still pass through the shares, which are one with no water.
TEST_F(OceanSurfaceCompose, TheSeasOwnFaceStandsUnderNoWater)
{
    const MaterialBuildResult built = BuildOceanSurface(false);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    ASSERT_TRUE(FragmentCallsFunction(built, "GE_WaterSunShare")) << "the program's names tell no calls";
    EXPECT_FALSE(FragmentCallsFunction(built, "GE_WaterDepthAbove"));
}

// The water's sun highlight is anti-aliased like every other surface's: the adapter floors the
// roughness by the screen-space variance of the normal, so ripples smaller than a pixel widen the
// highlight instead of sparkling. The fragment stage must call the floor's function.
TEST_F(OceanSurfaceCompose, NativeProfileWaterKeepsTheSpecularAntiAliasingFloor)
{
    const MaterialBuildResult built = BuildOceanSurface(false);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
    ASSERT_NE(built.package, nullptr);
    EXPECT_TRUE(FragmentCallsFunction(built, "GE_ApplySpecularAA"))
        << "the native ocean fragment must run the specular anti-aliasing floor";
}

namespace
{
// SPIR-V opcodes inspected when checking that no discard precedes a screen-space derivative read.
constexpr uint32_t kSpvMagicNumber = 0x07230203u;
constexpr uint32_t kSpvOpEntryPoint = 15u;
constexpr uint32_t kSpvOpFunction = 54u;
constexpr uint32_t kSpvOpFunctionEnd = 56u;
constexpr uint32_t kSpvOpFunctionCall = 57u;
constexpr uint32_t kSpvOpImageSampleImplicitLod = 87u;
constexpr uint32_t kSpvOpImageSampleDrefImplicitLod = 89u;
constexpr uint32_t kSpvOpImageSampleProjImplicitLod = 91u;
constexpr uint32_t kSpvOpImageSampleProjDrefImplicitLod = 93u;
constexpr uint32_t kSpvOpImageQueryLod = 105u;
constexpr uint32_t kSpvOpDPdx = 207u;
constexpr uint32_t kSpvOpDPdy = 208u;
constexpr uint32_t kSpvOpFwidth = 209u;
constexpr uint32_t kSpvOpDPdxFine = 210u;
constexpr uint32_t kSpvOpDPdyFine = 211u;
constexpr uint32_t kSpvOpFwidthFine = 212u;
constexpr uint32_t kSpvOpDPdxCoarse = 213u;
constexpr uint32_t kSpvOpDPdyCoarse = 214u;
constexpr uint32_t kSpvOpFwidthCoarse = 215u;
constexpr uint32_t kSpvOpLoopMerge = 246u;
constexpr uint32_t kSpvOpSelectionMerge = 247u;
constexpr uint32_t kSpvOpLabel = 248u;
constexpr uint32_t kSpvOpBranch = 249u;
constexpr uint32_t kSpvOpBranchConditional = 250u;
constexpr uint32_t kSpvOpSwitch = 251u;
constexpr uint32_t kSpvOpKill = 252u;
constexpr uint32_t kSpvOpImageSparseSampleImplicitLod = 305u;
constexpr uint32_t kSpvOpImageSparseSampleDrefImplicitLod = 307u;
constexpr uint32_t kSpvOpImageSparseSampleProjImplicitLod = 309u;
constexpr uint32_t kSpvOpImageSparseSampleProjDrefImplicitLod = 311u;
constexpr uint32_t kSpvOpTerminateInvocation = 4416u;
constexpr uint32_t kSpvOpDemoteToHelperInvocation = 5380u;
constexpr uint32_t kSpvExecutionModelFragment = 4u;
constexpr size_t kSpvHeaderWords = 5u;
constexpr int kMaxCallDepth = 64;

bool IsSpvDiscardOpcode(uint32_t opcode)
{
    return opcode == kSpvOpKill || opcode == kSpvOpTerminateInvocation || opcode == kSpvOpDemoteToHelperInvocation;
}

bool IsSpvFineDerivativeOpcode(uint32_t opcode)
{
    return opcode == kSpvOpDPdxFine || opcode == kSpvOpDPdyFine || opcode == kSpvOpFwidthFine;
}

bool IsSpvDerivativeReadOpcode(uint32_t opcode)
{
    constexpr uint32_t kDerivativeOpcodes[] = {
        kSpvOpImageSampleImplicitLod,
        kSpvOpImageSampleDrefImplicitLod,
        kSpvOpImageSampleProjImplicitLod,
        kSpvOpImageSampleProjDrefImplicitLod,
        kSpvOpImageQueryLod,
        kSpvOpDPdx,
        kSpvOpDPdy,
        kSpvOpFwidth,
        kSpvOpDPdxFine,
        kSpvOpDPdyFine,
        kSpvOpFwidthFine,
        kSpvOpDPdxCoarse,
        kSpvOpDPdyCoarse,
        kSpvOpFwidthCoarse,
        kSpvOpImageSparseSampleImplicitLod,
        kSpvOpImageSparseSampleDrefImplicitLod,
        kSpvOpImageSparseSampleProjImplicitLod,
        kSpvOpImageSparseSampleProjDrefImplicitLod,
    };
    return std::find(std::begin(kDerivativeOpcodes), std::end(kDerivativeOpcodes), opcode) !=
           std::end(kDerivativeOpcodes);
}

enum class SpvBlockEventKind : uint8_t
{
    Call,
    Discard,
    DerivativeRead,
    FineDerivativeRead,
};

struct SpvBlockEvent
{
    SpvBlockEventKind Kind = SpvBlockEventKind::Call;
    uint32_t CalleeId = 0u;
};

struct SpvBasicBlock
{
    uint32_t LabelId = 0u;
    uint32_t MergeBlockId = 0u;
    std::vector<SpvBlockEvent> Events;
    std::vector<uint32_t> Successors;
};

struct SpvFunctionGraph
{
    std::vector<SpvBasicBlock> Blocks;
    FlatMap<uint32_t, size_t> LabelToBlock;
};

struct SpvDiscardDerivativeAudit
{
    bool ValidSpirv = false;
    bool HasDiscard = false;
    bool HasFineDerivative = false;
    int DerivativeReadsAfterDiscard = 0;
};

struct SpvFunctionSummary
{
    bool CanDiscard = false;
    bool ReadsDerivative = false;
    bool ReadsFineDerivative = false;
};

SpvFunctionSummary SummarizeFunction(const FlatMap<uint32_t, SpvFunctionGraph>& functions, uint32_t functionId,
                                     FlatMap<uint32_t, SpvFunctionSummary>& cache, int depth)
{
    if (const SpvFunctionSummary* cached = cache.Find(functionId))
        return *cached;
    if (depth > kMaxCallDepth)
        return {};
    const SpvFunctionGraph* graph = functions.Find(functionId);
    if (!graph)
        return {};

    // Seed an empty summary before recursing to guard against any cyclic call graph.
    cache.InsertOrAssign(functionId, SpvFunctionSummary{});
    SpvFunctionSummary summary{};
    for (const SpvBasicBlock& block : graph->Blocks)
    {
        for (const SpvBlockEvent& event : block.Events)
        {
            if (event.Kind == SpvBlockEventKind::Discard)
            {
                summary.CanDiscard = true;
            }
            else if (event.Kind == SpvBlockEventKind::FineDerivativeRead)
            {
                summary.ReadsDerivative = true;
                summary.ReadsFineDerivative = true;
            }
            else if (event.Kind == SpvBlockEventKind::DerivativeRead)
            {
                summary.ReadsDerivative = true;
            }
            else if (event.Kind == SpvBlockEventKind::Call)
            {
                const SpvFunctionSummary callee = SummarizeFunction(functions, event.CalleeId, cache, depth + 1);
                summary.CanDiscard |= callee.CanDiscard;
                summary.ReadsDerivative |= callee.ReadsDerivative;
                summary.ReadsFineDerivative |= callee.ReadsFineDerivative;
            }
        }
    }
    cache.InsertOrAssign(functionId, summary);
    return summary;
}

// Structured CFG walk for one function: tracks whether any lane in the 2x2 quad may have discarded
// before each block, propagating discards across OpSelectionMerge / OpLoopMerge reconvergence points
// so surviving quad lanes reaching a merge block see the discard from any taken branch.
void AuditFunctionCfg(const FlatMap<uint32_t, SpvFunctionGraph>& functions, uint32_t functionId,
                      bool quadDiscardedOnEntry, FlatMap<uint32_t, SpvFunctionSummary>& summaries,
                      FlatMap<uint64_t, bool>& auditedStates, SpvDiscardDerivativeAudit& audit, int depth)
{
    if (depth > kMaxCallDepth)
        return;
    const uint64_t stateKey = (static_cast<uint64_t>(functionId) << 1u) | (quadDiscardedOnEntry ? 1ull : 0ull);
    if (auditedStates.Contains(stateKey))
        return;
    auditedStates.InsertOrAssign(stateKey, true);
    const SpvFunctionGraph* graph = functions.Find(functionId);
    if (!graph || graph->Blocks.empty())
        return;

    const size_t blockCount = graph->Blocks.size();
    std::vector<bool> discardedIn(blockCount, false);
    std::vector<bool> discardedOut(blockCount, false);
    discardedIn[0] = quadDiscardedOnEntry;

    // Precompute which blocks lie inside each structured selection/loop construct (reachable from
    // the construct header without passing through its merge block).
    std::vector<std::vector<size_t>> constructMembers(blockCount);
    for (size_t headerIndex = 0u; headerIndex < blockCount; ++headerIndex)
    {
        const uint32_t mergeLabel = graph->Blocks[headerIndex].MergeBlockId;
        if (mergeLabel == 0u)
            continue;
        const size_t* mergeIndex = graph->LabelToBlock.Find(mergeLabel);
        if (!mergeIndex)
            continue;
        std::vector<bool> visited(blockCount, false);
        std::vector<size_t> worklist{headerIndex};
        visited[headerIndex] = true;
        while (!worklist.empty())
        {
            const size_t current = worklist.back();
            worklist.pop_back();
            constructMembers[headerIndex].push_back(current);
            for (uint32_t successorLabel : graph->Blocks[current].Successors)
            {
                const size_t* successorIndex = graph->LabelToBlock.Find(successorLabel);
                if (!successorIndex || *successorIndex == *mergeIndex || visited[*successorIndex])
                    continue;
                visited[*successorIndex] = true;
                worklist.push_back(*successorIndex);
            }
        }
    }

    // Fixed-point propagation of quad-level discard state across branches and structured merges.
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (size_t blockIndex = 0u; blockIndex < blockCount; ++blockIndex)
        {
            const SpvBasicBlock& block = graph->Blocks[blockIndex];
            bool discarded = discardedIn[blockIndex];
            for (const SpvBlockEvent& event : block.Events)
            {
                if (event.Kind == SpvBlockEventKind::Discard)
                {
                    discarded = true;
                }
                else if (event.Kind == SpvBlockEventKind::Call)
                {
                    if (SummarizeFunction(functions, event.CalleeId, summaries, 0).CanDiscard)
                        discarded = true;
                }
            }
            if (discarded && !discardedOut[blockIndex])
            {
                discardedOut[blockIndex] = true;
                changed = true;
            }
            if (!discardedOut[blockIndex])
                continue;
            for (uint32_t successorLabel : block.Successors)
            {
                const size_t* successorIndex = graph->LabelToBlock.Find(successorLabel);
                if (successorIndex && !discardedIn[*successorIndex])
                {
                    discardedIn[*successorIndex] = true;
                    changed = true;
                }
            }
        }
        for (size_t headerIndex = 0u; headerIndex < blockCount; ++headerIndex)
        {
            const uint32_t mergeLabel = graph->Blocks[headerIndex].MergeBlockId;
            if (mergeLabel == 0u)
                continue;
            const size_t* mergeIndex = graph->LabelToBlock.Find(mergeLabel);
            if (!mergeIndex || discardedIn[*mergeIndex])
                continue;
            for (size_t memberIndex : constructMembers[headerIndex])
            {
                if (discardedOut[memberIndex])
                {
                    discardedIn[*mergeIndex] = true;
                    changed = true;
                    break;
                }
            }
        }
    }

    // Count derivative reads that execute when any quad lane may already be discarded, and recurse
    // into callees with the discard state active at each call site.
    for (size_t blockIndex = 0u; blockIndex < blockCount; ++blockIndex)
    {
        bool discarded = discardedIn[blockIndex];
        for (const SpvBlockEvent& event : graph->Blocks[blockIndex].Events)
        {
            if (event.Kind == SpvBlockEventKind::Discard)
            {
                audit.HasDiscard = true;
                discarded = true;
            }
            else if (event.Kind == SpvBlockEventKind::FineDerivativeRead)
            {
                audit.HasFineDerivative = true;
                if (discarded)
                    ++audit.DerivativeReadsAfterDiscard;
            }
            else if (event.Kind == SpvBlockEventKind::DerivativeRead)
            {
                if (discarded)
                    ++audit.DerivativeReadsAfterDiscard;
            }
            else if (event.Kind == SpvBlockEventKind::Call)
            {
                AuditFunctionCfg(functions, event.CalleeId, discarded, summaries, auditedStates, audit, depth + 1);
                if (SummarizeFunction(functions, event.CalleeId, summaries, 0).CanDiscard)
                    discarded = true;
            }
        }
    }
}

SpvDiscardDerivativeAudit AuditFragmentSpirvDiscardOrder(const std::vector<uint8_t>& bytes)
{
    SpvDiscardDerivativeAudit audit{};
    if (bytes.size() < kSpvHeaderWords * sizeof(uint32_t) || bytes.size() % sizeof(uint32_t) != 0u)
        return audit;
    std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    if (words[0] != kSpvMagicNumber)
        return audit;

    const std::span<const uint32_t> wordSpan(words);
    uint32_t entryFunctionId = 0u;
    FlatMap<uint32_t, SpvFunctionGraph> functions;
    uint32_t currentFunctionId = 0u;
    SpvFunctionGraph* currentGraph = nullptr;
    size_t currentBlockIndex = 0u;
    bool hasCurrentBlock = false;

    for (size_t at = kSpvHeaderWords; at < wordSpan.size();)
    {
        const uint32_t wordCount = wordSpan[at] >> 16u;
        const uint32_t opcode = wordSpan[at] & 0xFFFFu;
        if (wordCount == 0u || wordCount > wordSpan.size() - at)
            return audit;
        const uint32_t operandCount = wordCount - 1u;
        const std::span<const uint32_t> operands = wordSpan.subspan(at + 1u, operandCount);

        if (opcode == kSpvOpEntryPoint && operandCount >= 2u && operands[0] == kSpvExecutionModelFragment)
        {
            entryFunctionId = operands[1];
        }
        else if (opcode == kSpvOpFunction && operandCount >= 2u)
        {
            currentFunctionId = operands[1];
            currentGraph = &functions.GetOrInsert(currentFunctionId);
            hasCurrentBlock = false;
        }
        else if (opcode == kSpvOpFunctionEnd)
        {
            currentFunctionId = 0u;
            currentGraph = nullptr;
            hasCurrentBlock = false;
        }
        else if (currentGraph != nullptr)
        {
            if (opcode == kSpvOpLabel && operandCount >= 1u)
            {
                currentBlockIndex = currentGraph->Blocks.size();
                SpvBasicBlock block{};
                block.LabelId = operands[0];
                currentGraph->Blocks.push_back(std::move(block));
                currentGraph->LabelToBlock.InsertOrAssign(operands[0], currentBlockIndex);
                hasCurrentBlock = true;
            }
            else if (hasCurrentBlock)
            {
                SpvBasicBlock& block = currentGraph->Blocks[currentBlockIndex];
                if ((opcode == kSpvOpSelectionMerge || opcode == kSpvOpLoopMerge) && operandCount >= 1u)
                {
                    block.MergeBlockId = operands[0];
                }
                else if (opcode == kSpvOpBranch && operandCount >= 1u)
                {
                    block.Successors.push_back(operands[0]);
                }
                else if (opcode == kSpvOpBranchConditional && operandCount >= 3u)
                {
                    block.Successors.push_back(operands[1]);
                    block.Successors.push_back(operands[2]);
                }
                else if (opcode == kSpvOpSwitch && operandCount >= 2u)
                {
                    block.Successors.push_back(operands[1]);
                    for (uint32_t caseIndex = 2u; caseIndex + 1u < operandCount; caseIndex += 2u)
                        block.Successors.push_back(operands[caseIndex + 1u]);
                }
                else if (opcode == kSpvOpFunctionCall && operandCount >= 3u)
                {
                    block.Events.push_back({SpvBlockEventKind::Call, operands[2]});
                }
                else if (IsSpvDiscardOpcode(opcode))
                {
                    block.Events.push_back({SpvBlockEventKind::Discard, 0u});
                }
                else if (IsSpvFineDerivativeOpcode(opcode))
                {
                    block.Events.push_back({SpvBlockEventKind::FineDerivativeRead, 0u});
                }
                else if (IsSpvDerivativeReadOpcode(opcode))
                {
                    block.Events.push_back({SpvBlockEventKind::DerivativeRead, 0u});
                }
            }
        }
        at += wordCount;
    }

    if (entryFunctionId == 0u || !functions.Contains(entryFunctionId))
        return audit;

    audit.ValidSpirv = true;
    FlatMap<uint32_t, SpvFunctionSummary> summaries;
    FlatMap<uint64_t, bool> auditedStates;
    AuditFunctionCfg(functions, entryFunctionId, false, summaries, auditedStates, audit, 0);
    return audit;
}

class ScopedSpirvTarget
{
  public:
    explicit ScopedSpirvTarget(ShaderCompileService::SpirvTarget target)
        : m_Previous(ShaderCompileService::MaxSupportedSpirv())
    {
        ShaderCompileService::SetMaxSupportedSpirv(target);
    }

    ~ScopedSpirvTarget() { ShaderCompileService::SetMaxSupportedSpirv(m_Previous); }

  private:
    ShaderCompileService::SpirvTarget m_Previous;
};

// Audits the fragment stage of each shipped variant that `build` makes: every set of pass keywords in the native
// profile and the compatibility profile's one, for both SPIR-V targets.
void AuditShippedVariants(const std::function<MaterialBuildResult(bool, MaterialKeyword)>& build,
                          const std::function<void(const SpvDiscardDerivativeAudit&)>& check)
{
    const auto audit = [&](bool compatProfile, MaterialKeyword passKeywords)
    {
        const MaterialBuildResult built = build(compatProfile, passKeywords);
        ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());
        ASSERT_NE(built.package, nullptr);
        const auto fragmentIt = built.package->stageBytes.find("fs");
        ASSERT_NE(fragmentIt, built.package->stageBytes.end());
        const SpvDiscardDerivativeAudit result = AuditFragmentSpirvDiscardOrder(fragmentIt->second);
        ASSERT_TRUE(result.ValidSpirv);
        EXPECT_TRUE(result.HasFineDerivative)
            << "positive control: intersection foam fine derivatives must stay compiled in";
        check(result);
    };
    for (const ShaderCompileService::SpirvTarget target :
         {ShaderCompileService::SpirvTarget::Spirv_1_5, ShaderCompileService::SpirvTarget::Spirv_1_6})
    {
        ScopedSpirvTarget scopedTarget(target);
        const char* targetLabel = target == ShaderCompileService::SpirvTarget::Spirv_1_6 ? "spv1.6" : "spv1.5";
        for (std::size_t subset = 0u; subset < Ocean::kOceanSurfacePassKeywordSetCount; ++subset)
        {
            const MaterialKeyword passKeywords = Ocean::OceanSurfacePassKeywordSet(subset);
            if (HasKeyword(passKeywords, MaterialKeyword::SkyLightSphere) &&
                HasKeyword(passKeywords, MaterialKeyword::SkyLightFlatHeight))
                continue;
            SCOPED_TRACE(std::string("native ") + targetLabel + " passSubset=" + std::to_string(subset));
            audit(false, passKeywords);
        }
        ScopedCompatShaderProfile compat;
        SCOPED_TRACE(std::string("compat ") + targetLabel);
        audit(true, MaterialKeyword::None);
    }
}
} // namespace

// A clipped fragment must not execute discard before any screen-space derivative or implicit-LOD
// sample in WaterShade (including WaterIntersectionGapDerivatives' fine derivatives) or the forward
// adapter's post-surface specular AA, shadows and IBL. Verified across every shipped variant of the
// clipped program in both SPIR-V targets and both shader profiles.
TEST_F(OceanSurfaceCompose, NoDerivativeReadFollowsADiscardInAnyOceanVariant)
{
    AuditShippedVariants([this](bool compatProfile, MaterialKeyword passKeywords)
                         { return BuildOceanSurface(compatProfile, passKeywords, Ocean::OceanSurfaceProgram::Clipped); },
                         [](const SpvDiscardDerivativeAudit& audit)
                         {
                             EXPECT_TRUE(audit.HasDiscard) << "a sea with holes must discard their fragments";
                             EXPECT_EQ(audit.DerivativeReadsAfterDiscard, 0)
                                 << "a derivative or implicit-LOD sample executes after a discard in the fragment CFG";
                         });
}

// A fragment kill in the module makes the hardware shade the sea under the land before it tests the depth, also
// where no hole exists. A sea without holes draws the open program, which must hold no kill in any variant.
TEST_F(OceanSurfaceCompose, TheOpenSeaCompilesNoFragmentKill)
{
    AuditShippedVariants([this](bool compatProfile, MaterialKeyword passKeywords)
                         { return BuildOceanSurface(compatProfile, passKeywords, Ocean::OceanSurfaceProgram::Open); },
                         [](const SpvDiscardDerivativeAudit& audit)
                         { EXPECT_FALSE(audit.HasDiscard) << "the open sea's fragment stage holds a kill"; });
}

// The program a view needs follows the clip state that ocean_surface.glsl tests: holes come from a bound clip cascade
// or from a default state above the threshold.
TEST_F(OceanSurfaceCompose, OnlyASeaWithHolesNeedsTheClippedProgram)
{
    using Ocean::NeededOceanSurfaceProgram;
    using Ocean::OceanSurfaceProgram;
    EXPECT_EQ(NeededOceanSurfaceProgram(false, 0.0f), OceanSurfaceProgram::Open);
    EXPECT_EQ(NeededOceanSurfaceProgram(false, 0.5f), OceanSurfaceProgram::Open) << "the surface clips above 0.5 only";
    EXPECT_EQ(NeededOceanSurfaceProgram(false, 1.0f), OceanSurfaceProgram::Clipped);
    EXPECT_EQ(NeededOceanSurfaceProgram(true, 0.0f), OceanSurfaceProgram::Clipped);
}
