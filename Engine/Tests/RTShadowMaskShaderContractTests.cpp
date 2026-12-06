// Soft-shadow contract on rt_shadow_mask.comp. The RT directional mask jitters
// its one ray inside the sun's angular cone (uRayParams.w = tan half-angle) and
// lets TAA resolve the per-frame binary result into a fractional penumbra. Two
// invariants are load-bearing and invisible to a pixel comparison:
//
//   * At angular radius 0 the traced direction must be BYTE-IDENTICAL to the
//     hard ray. The guarantee is structural: the jitter block is gated on
//     `tanHalfAngle > 0.0`, so at 0 the direction stays exactly uLightDirWS.xyz
//     (no normalize, no basis, no float drift). A pixel test cannot prove
//     byte-identity; the shape of the source can.
//   * The ray-query is initialized with the JITTERED `rayDir`, not
//     uLightDirWS.xyz — otherwise the cone would be computed and discarded and
//     every shadow would stay hard.
//
// Reads the repo shader source via GE_RENDERER_REPO_ROOT (dev-only anchor): a
// staged copy only refreshes when its staging target rebuilds, which a
// shader-only edit does not trigger, so the repo file is the artifact and is
// never stale. Follows ShadowSamplingShaderContractTests.
//
// The C++ side of the contract: the matrix the mask uploads as uInvView
// (RTShadowMaskService::WorldFromView, reached through RTShadowMaskServiceTestAccess)
// rebuilds positions in the TLAS's frame.

#include <gtest/gtest.h>

#include <bit>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "Engine/Rendering/RTShadowMaskService.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"

namespace GameEngine::Engine::Renderer
{
// Test seam onto the mask's private world-from-view matrix. Friended by RTShadowMaskService.
struct RTShadowMaskServiceTestAccess
{
    static Mathematics::Matrix4x4 WorldFromView(const Rendering::CameraData& camera)
    {
        return RTShadowMaskService::WorldFromView(camera);
    }
};
} // namespace GameEngine::Engine::Renderer

namespace
{

// A turned camera at an exact eye: the rotation of a look-at at the origin, the view translation -R * eye in double.
GameEngine::Rendering::CameraData TurnedCameraAt(const GameEngine::Mathematics::WorldPosition& eye)
{
    using namespace GameEngine::Mathematics;
    GameEngine::Rendering::CameraData camera{};
    camera.view = MakeLookAtLH(Vector3{}, Vector3{0.45f, -0.18f, 0.87f}, Vector3{0.0f, 1.0f, 0.0f});
    const Vector3F64 translation =
        GameEngine::Engine::Renderer::ComputeRebasedViewTranslation(camera.view, eye, Vector3Int{});
    camera.view[3][0] = static_cast<float>(translation.X);
    camera.view[3][1] = static_cast<float>(translation.Y);
    camera.view[3][2] = static_cast<float>(translation.Z);
    camera.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    GameEngine::Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open())
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Strip //-comments so prose describing the contract never satisfies it.
std::string StripLineComments(const std::string& source)
{
    std::string out;
    out.reserve(source.size());
    std::size_t pos = 0;
    while (pos < source.size())
    {
        const std::size_t comment = source.find("//", pos);
        const std::size_t lineEnd = source.find('\n', pos);
        if (comment == std::string::npos || (lineEnd != std::string::npos && comment > lineEnd))
        {
            if (lineEnd == std::string::npos)
            {
                out.append(source, pos, std::string::npos);
                break;
            }
            out.append(source, pos, lineEnd + 1 - pos);
            pos = lineEnd + 1;
            continue;
        }
        out.append(source, pos, comment - pos);
        if (lineEnd == std::string::npos)
            break;
        out.push_back('\n');
        pos = lineEnd + 1;
    }
    return out;
}

// The number of times `token` appears in `source`.
std::size_t CountOccurrences(const std::string& source, const std::string& token)
{
    std::size_t count = 0;
    for (std::size_t pos = source.find(token); pos != std::string::npos; pos = source.find(token, pos + token.size()))
        ++count;
    return count;
}

std::string RepoShaderSource(const char* relativePath)
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    return StripLineComments(ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) / relativePath));
#endif
}

std::string RTShadowMaskSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/rt_shadow_mask.comp";
    return StripLineComments(ReadTextFile(path));
#endif
}

} // namespace

// The mask rebuilds positions and ray origins in the TLAS's 32-bit world frame with the matrix it uploads as uInvView.
// Its eye is the stored eye rounded once, 300 km out as near the origin, and its rotation is the inverse view's.
TEST(RTShadowMaskShaderContract, TheMaskRebuildsPositionsFromTheStoredEye)
{
    using GameEngine::Mathematics::Matrix4x4;
    using GameEngine::Mathematics::Vector3;
    using GameEngine::Mathematics::WorldPosition;
    for (const WorldPosition& eye : {WorldPosition{300012.37, 47.83, 299980.13}, WorldPosition{12.37, 47.83, -19.87}})
    {
        const GameEngine::Rendering::CameraData camera = TurnedCameraAt(eye);
        const Matrix4x4 worldFromView = GameEngine::Engine::Renderer::RTShadowMaskServiceTestAccess::WorldFromView(camera);
        const Matrix4x4 inverse = GameEngine::Mathematics::Inverse(camera.view);
        const Vector3 expectedEye = eye - WorldPosition{};
        for (int column = 0; column < 4; ++column)
        {
            for (int row = 0; row < 4; ++row)
            {
                const bool translation = column == 3 && row < 3;
                const float expected = translation ? expectedEye[static_cast<size_t>(row)] : inverse[column][row];
                EXPECT_EQ(std::bit_cast<uint32_t>(worldFromView[column][row]), std::bit_cast<uint32_t>(expected))
                    << "column " << column << ", row " << row << ", eye x " << eye.X;
            }
        }
    }
}

// The soft path must be gated on a positive tangent, so tangent 0 leaves the
// ray direction exactly uLightDirWS.xyz — byte-identical to the hard ray.
TEST(RTShadowMaskShaderContract, SoftJitterGatedOnPositiveTangent)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty()) << "rt_shadow_mask.comp not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(src.find("tanHalfAngle = uRayParams.w"), std::string::npos)
        << "the light's tan(half-angle) must be read from uRayParams.w";
    EXPECT_NE(src.find("rayDir = uLightDirWS.xyz"), std::string::npos)
        << "the direction must default to the exact hard ray before any jitter";
    EXPECT_NE(src.find("if (tanHalfAngle > 0.0)"), std::string::npos)
        << "the cone jitter must be gated so tangent 0 is byte-identical to the hard ray";
    EXPECT_EQ(src.find("tan("), std::string::npos)
        << "the tangent arrives precomputed (ResolveShadowTanHalfAngle); no per-pixel tan()";
}

// The ray-query must trace the JITTERED direction, or the cone is computed and
// thrown away and every shadow stays hard.
TEST(RTShadowMaskShaderContract, RayQueryTracesJitteredDirection)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty());

    EXPECT_NE(src.find("origin, uRayParams.x, rayDir, uRayParams.y"), std::string::npos)
        << "rayQueryInitializeEXT must trace the jittered rayDir, not uLightDirWS.xyz";
    EXPECT_EQ(src.find("origin, uRayParams.x, uLightDirWS.xyz, uRayParams.y"), std::string::npos)
        << "the trace must no longer hard-code the un-jittered light direction";
}

// The cone sample is a uniform concentric disk, and its per-pixel field advances
// with the jitter phase (uTemporal.x) so TAA integrates it into a smooth
// penumbra.
TEST(RTShadowMaskShaderContract, ConcentricDiskSampleAdvancesWithTemporalPhase)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty());

    EXPECT_NE(src.find("ConcentricDisk"), std::string::npos)
        << "the cone sample must use the uniform concentric disk map";
    EXPECT_NE(src.find("uTemporal.x"), std::string::npos)
        << "the per-pixel jitter must advance with the temporal phase for TAA to resolve it";
    EXPECT_NE(src.find("fract(h + float(i) * kR2)"), std::string::npos)
        << "rays of one pixel must step an R2 sequence from the pixel's hash (Quality = 4 rays)";
    EXPECT_NE(src.find("litSum / float(rayCount)"), std::string::npos)
        << "the mask must store the lit fraction over the traced rays";
}

// Beyond MaxShadowDistance the mask writes lit and traces nothing; inside it the
// traced visibility fades over the band the cascades use, so switching the
// directional mode does not move where or how shadows end.
TEST(RTShadowMaskShaderContract, MaskFadesOverTheCascadeBand)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty()) << "rt_shadow_mask.comp not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(src.find("#include \"Includes/shadow_distance_fade.glsl\""), std::string::npos);
    const auto fade = src.find("GE_JoinTerrainAfterFade(visibility, TerrainLit(uv, posVS), posVS.z, uLightDirWS.w, uTemporal.z)");
    EXPECT_NE(fade, std::string::npos) << "the traced visibility must fade before MaxShadowDistance";
    // Applied to the stored result, after every ray has been counted.
    const auto lastRay = src.rfind("litSum +=");
    ASSERT_NE(lastRay, std::string::npos);
    EXPECT_LT(lastRay, fade);
}

// The terrain is not in the TLAS, so both directional-shadow modes take its shadow from one map and
// one lit field through one function (terrain_shadow.glsl GE_TerrainShadowFootprintLit): the raster
// term (GE_SampleShadow, inside and beyond the cascades' range) and the ray-traced mask (every pixel,
// and beyond the range where no ray is traced). The function reads the field over a pixel's footprint,
// counted toward what the view sees, and the map's own lookup (GE_TerrainShadowLit) where the field
// does not answer alone. A caller that marched or sampled on its own would let the modes disagree.
TEST(RTShadowMaskShaderContract, BothShadowModesReadTheTerrainsClearanceMap)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    const std::string shared = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/terrain_shadow.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    ASSERT_FALSE(shared.empty()) << "terrain_shadow.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(mask.find("#define GE_TERRAIN_SHADOW_READS_FIELD 1\n"), std::string::npos);
    EXPECT_NE(mask.find("#include \"Includes/terrain_shadow.glsl\""), std::string::npos);
    EXPECT_NE(mask.find("textureLod(uTerrainField, (gridCoord + 0.5) / float(uTerrainSource.y), level).rg;"),
              std::string::npos)
        << "the mask reads the lit field the raster path reads";
    EXPECT_NE(mask.find("return GE_TerrainShadowFootprintLit(g, p.x, y, p.z, 0.0,"), std::string::npos)
        << "the mask reads the shared function, every receiver at its own height";
    EXPECT_NE(mask.find("float drawLevel = log2(max(eyeDistance * uTerrainView.x, 1.0e-30));"), std::string::npos)
        << "the mask takes the draw level from the terrain's level rule, as the raster path does";
    EXPECT_NE(mask.find("float headOn = uTerrainView.x > 0.0 ? eyeDistance * pixelAngle : 0.0;"), std::string::npos)
        << "the mask measures the head-on footprint, as the terrain surface does";
    EXPECT_NE(mask.find("float footprint = GE_TerrainShadowFootprint(headOn, cosView, drawLevel);"), std::string::npos)
        << "the mask's test for a receiver near the ground widens by the shared rule";
    EXPECT_NE(mask.find("nearGround * headOn, toEye, cosView, drawLevel);"), std::string::npos)
        << "the mask hands the shared function the head-on footprint, which it widens by the shared rule";
    EXPECT_EQ(mask.find("kGE_TerrainShadowMinView"), std::string::npos) << "the mask widens no footprint of its own";
    EXPECT_EQ(CountOccurrences(mask, "headOn"), 3u)
        << "the mask sets the head-on footprint once and hands it on unchanged";
    EXPECT_EQ(CountOccurrences(mask, "cosView"), 3u) << "the mask's view cosine reaches only the shared rule";
    EXPECT_NE(mask.find("GE_JoinTerrainAfterFade(visibility, TerrainLit(uv, posVS),"), std::string::npos)
        << "a traced pixel is lit only where the meshes and the terrain both let the sun through";
    EXPECT_NE(mask.find("vec4(TerrainLit(uv, posVS))"), std::string::npos)
        << "beyond the max shadow distance the terrain alone decides, as in the raster path";
    EXPECT_EQ(mask.find("GE_TerrainShadowLit("), std::string::npos) << "the mask reads the map only through the function";

    EXPECT_NE(raster.find("#define GE_TERRAIN_SHADOW_READS_FIELD 1\n"), std::string::npos);
    EXPECT_NE(raster.find("#include \"terrain_shadow.glsl\""), std::string::npos);
    EXPECT_NE(raster.find("return GE_TerrainShadowFootprintLit(g, posRel.x, posRel.y - ge_terrainShadowGrid3.z, posRel.z,"),
              std::string::npos);
    EXPECT_NE(raster.find("ge_ShadowReceiverOnTerrain * ge_ShadowReceiverFootprint, ge_ShadowReceiverToEye,"),
              std::string::npos)
        << "the terrain's own surface reads the field over its footprint";
    EXPECT_NE(raster.find("ge_ShadowReceiverViewCos, ge_ShadowReceiverDrawLevel);"), std::string::npos);
    EXPECT_EQ(raster.find("GE_TerrainShadowLit("), std::string::npos)
        << "the raster term reads the map only through the function";

    EXPECT_NE(shared.find("fieldWeight = smoothstep(1.0, 2.0, samplesPerPixel);"), std::string::npos)
        << "a pixel that covers more than one map sample reads the lit field";
    EXPECT_NE(shared.find("float samplesPerPixel = GE_TerrainShadowFootprint(headOn, viewCos, drawLevel) / g.Texel;"),
              std::string::npos)
        << "both modes' footprints widen by one rule";
    EXPECT_NE(shared.find("field = GE_TerrainShadowFieldShown(g, GE_TerrainShadowReadField(c, level), samplesPerPixel, "
                          "toEye.xz,\n"),
              std::string::npos)
        << "the lit field is shown through the arithmetic the shim tests";
    EXPECT_NE(shared.find("    float seen = GE_TerrainShadowSeenShare(read.x, local, tanView, g.TanElevation, sunSide);\n"
                          "    return seen >= read.x ? seen : mix(read.x, seen, GE_TerrainShadowUndrawnRelief(drawLevel));"),
              std::string::npos)
        << "the lit field shows what the view sees of the ground it covers; lit ground is taken away only for the relief "
           "the draw no longer shows";
    EXPECT_NE(shared.find("if (fieldWeight >= 1.0)\n        return field;"), std::string::npos)
        << "only a pixel the field answers alone skips the map's read";
    EXPECT_NE(shared.find("float lit = GE_TerrainShadowLit(g, x, y, z, onGround, tanHalfAngle, maxPenumbraRadius);"),
              std::string::npos);
    EXPECT_NE(shared.find("return fieldWeight > 0.0 ? mix(lit, field, fieldWeight) : lit;"), std::string::npos)
        << "the lit field fades in over the map's own read";
    EXPECT_NE(raster.find("float farTerrain = GE_TerrainShadow(posWS, maxPenumbraWorld);"), std::string::npos)
        << "beyond the cascades the terrain's term still reaches";
    EXPECT_NE(raster.find("GE_JoinTerrainAfterFade(shadow, GE_TerrainShadow(posWS, maxPenumbraWorld),"), std::string::npos)
        << "inside the cascades the terrain's term joins the meshes' by a minimum";
    EXPECT_NE(raster.find("if (ge_terrainShadowSource.z == 0u)\n        return 1.0;"), std::string::npos)
        << "with no map published (Terrain.CastShadows off, no sun) every receiver stays lit";
}

// Every receiver of both modes measures its height from the ground map the bake stores, the ground the terrain
// draws (a paged terrain's height texture holds 0 on a tile that never uploaded); only the bake reads the terrain.
TEST(RTShadowMaskShaderContract, BothShadowModesMeasureFromTheGroundTheBakeStored)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    const std::string shared = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/terrain_shadow.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    ASSERT_FALSE(shared.empty()) << "terrain_shadow.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(mask.find("return textureLod(uTerrainGround, (gridCoord + 0.5) / float(uTerrainSource.y), 0.0).r;"),
              std::string::npos)
        << "the mask reads the stored ground at the clearance's own grid position";
    EXPECT_NE(mask.find("float above = abs(y - GE_TerrainShadowReadMapGround(GE_TerrainShadowGridCoord(g, p.x, p.z)));"),
              std::string::npos)
        << "the mask's test for a receiver near the ground measures from the stored ground";
    EXPECT_NE(raster.find("return textureLod(GE_BTEX(ge_terrainShadowSource.y, GE_TS_CLAMP), (gridCoord + 0.5) / side, "
                          "0.0).r;"),
              std::string::npos)
        << "the raster term reads the stored ground at the clearance's own grid position";
    EXPECT_EQ(mask.find("GE_TerrainShadowReadGround("), std::string::npos) << "the mask reads no terrain height";
    EXPECT_EQ(raster.find("GE_TerrainShadowReadGround("), std::string::npos) << "the raster term reads no terrain height";
    EXPECT_NE(shared.find("float above = max(y - GE_TerrainShadowReadMapGround(c), 0.0f);"), std::string::npos)
        << "a receiver on the terrain measures from the stored ground";
    EXPECT_NE(shared.find("return vec2(read.x + GE_TerrainShadowReadMapGround(gridCoord), read.y);"), std::string::npos)
        << "the shadow's top off the terrain adds the stored ground to the clearance";
}

// The distance fade ends the terms that have a range (the cascades, the traced rays) and leaves
// the terrain's, which has none: both modes join the terrain term after the fade through one
// function (GE_JoinTerrainAfterFade, whose result ShadowFilterComputeTest.
// DistanceFadeEndsTheCascadeTermAndLeavesTheTerrainTerm pins on the GPU), and past the distance
// both return the terrain term alone. A terrain term passed through the fade, or faded on its own,
// would let a hill's shadow vanish at MaxShadowDistance.
TEST(RTShadowMaskShaderContract, BothModesFadeTheRangedTermAndNotTheTerrainTerm)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    // The ray-traced mask: the rays' visibility is the ranged term, TerrainLit the terrain term.
    const auto maskJoin =
        mask.find("GE_JoinTerrainAfterFade(visibility, TerrainLit(uv, posVS), posVS.z, uLightDirWS.w, uTemporal.z)");
    EXPECT_NE(maskJoin, std::string::npos) << "the mask joins the terrain term after the fade";
    EXPECT_NE(mask.find("vec4(TerrainLit(uv, posVS))"), std::string::npos)
        << "past the distance the mask stores the terrain term alone, unfaded";
    EXPECT_EQ(mask.find("GE_ShadowDistanceFade("), std::string::npos)
        << "the mask fades only through the join, so no term is faded on its own";

    // The raster path: the blended cascade factor is the ranged term, GE_TerrainShadow the terrain's.
    const auto sampler = raster.find("float GE_SampleShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const auto rasterJoin = raster.find(
        "GE_JoinTerrainAfterFade(shadow, GE_TerrainShadow(posWS, maxPenumbraWorld), linearDepth, ge_shadowParams.w, ge_shadowFilterParams.y)", sampler);
    EXPECT_NE(rasterJoin, std::string::npos) << "the raster path joins the terrain term after the fade";
    const auto far = raster.find("float farTerrain = GE_TerrainShadow(posWS, maxPenumbraWorld);", sampler);
    ASSERT_NE(far, std::string::npos);
    EXPECT_NE(raster.find("return farTerrain;", far), std::string::npos)
        << "past the distance the raster path returns the terrain term alone, unfaded";
    // The join's skip may drop the terrain read only where the result is already 0: a fully
    // shadowed cascade term before the band.
    EXPECT_NE(raster.find("if (shadow > 0.0 || distanceFade > 0.0)", sampler), std::string::npos)
        << "inside the band a fully shadowed cascade term still fades, so the terrain must be read";
    EXPECT_EQ(raster.find("mix(GE_TerrainShadow"), std::string::npos);
    EXPECT_EQ(raster.find("GE_TerrainShadow(posWS, maxPenumbraWorld) * (1.0 - "), std::string::npos);
}

// The terrain's penumbra follows each mode's mesh shadows: both read the occluder distance with the
// clearance (one tap of the RG map); the ray-traced mask softens it with the cone's tangent and, like
// the cone, no bound; the raster term with the light's tangent under the filters that read it (PCSS,
// DPCF) and the radius bound the PCSS kernel shares.
TEST(RTShadowMaskShaderContract, BothShadowModesSoftenTheTerrainsEdgeAsTheirMeshShadowsDo)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(mask.find("(gridCoord + 0.5) / float(uTerrainSource.y), 0.0).rg;"), std::string::npos)
        << "the mask reads the clearance and the occluder distance in one tap";
    EXPECT_NE(mask.find("p.z, 0.0, uRayParams.w, kGE_TerrainShadowUncappedPenumbra,"), std::string::npos)
        << "the mask softens the terrain's edge with the cone's tangent, unbounded like the cone";

    EXPECT_NE(raster.find("(gridCoord + 0.5) / side, 0.0).rg;"), std::string::npos)
        << "the raster term reads the clearance and the occluder distance in one tap";
    EXPECT_NE(raster.find("(quality == 3 || quality == 5) ? ge_shadowPcssCascades[0].w : 0.0;"), std::string::npos)
        << "the raster term takes the light's tangent under PCSS and DPCF";
    EXPECT_NE(raster.find("ge_ShadowReceiverOnTerrain, tanHalfAngle, maxPenumbraRadius,"), std::string::npos);
    EXPECT_NE(raster.find("float maxPenumbraWorld = ge_shadowPcss.z > 0.0 ? ge_shadowPcss.z : kPcssMaxPenumbraWorldAuto;"),
              std::string::npos)
        << "the terrain's radius bound is the PCSS kernel's (Max Penumbra, 0 = auto)";
}

// A terrain scene without mesh shadow casters publishes zero active cascades; the raster shadow
// sampler still evaluates the terrain's clearance map and contact shadows on that path instead of
// returning fully lit.
TEST(RTShadowMaskShaderContract, RasterTerrainShadowAppliesWithoutActiveCascades)
{
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    const auto sampler = raster.find("float GE_SampleShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const auto zeroCascades = raster.find("if (numCascades <= 0)", sampler);
    ASSERT_NE(zeroCascades, std::string::npos);
    const auto farBranch = raster.find("if (linearDepth > ge_shadowParams.w)", zeroCascades);
    ASSERT_NE(farBranch, std::string::npos);
    const std::string zeroBranch = raster.substr(zeroCascades, farBranch - zeroCascades);
    EXPECT_NE(zeroBranch.find("GE_TerrainShadow(posWS, maxPenumbraWorld)"), std::string::npos)
        << "zero active cascades must still evaluate the terrain clearance map";
    EXPECT_NE(zeroBranch.find("GE_ScreenSpaceShadow("), std::string::npos)
        << "zero active cascades must still apply screen-space contact shadows";
}
