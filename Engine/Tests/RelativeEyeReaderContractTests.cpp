// The shaders that measure from the eye or differentiate the fragment's position read the eye and the position
// relative to the render origin, never the 32-bit full-world values, which step by 31.25 mm at 300 km. The tests read
// the repository source (GE_RENDERER_REPO_ROOT): a shader-only edit does not restage a copy.

#include <gtest/gtest.h>

#include "Engine/Rendering/VolumetricCloudsParamsUBO.h"

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>

namespace
{

std::string ReadRepositoryFile(const char* repoRelative)
{
#ifndef GE_RENDERER_REPO_ROOT
    (void)repoRelative;
    return {};
#else
    std::ifstream stream(std::filesystem::path(GE_RENDERER_REPO_ROOT) / repoRelative, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
#endif
}

// The surface source holds none of the full-world reads `fullWorldReads` and each of `relativeReads`.
void ExpectReadsInTheRelativeFrame(const char* repoRelative, std::initializer_list<const char*> fullWorldReads,
                                   std::initializer_list<const char*> relativeReads)
{
    const std::string source = ReadRepositoryFile(repoRelative);
    ASSERT_FALSE(source.empty()) << "cannot read " << repoRelative;
    for (const char* fullWorldRead : fullWorldReads)
        EXPECT_EQ(source.find(fullWorldRead), std::string::npos) << repoRelative << " reads " << fullWorldRead;
    for (const char* relativeRead : relativeReads)
        EXPECT_NE(source.find(relativeRead), std::string::npos) << repoRelative << " does not read " << relativeRead;
}

// The source reads neither full-world eye (the view parameters' and the camera block's) and reads `relativeEye`.
void ExpectReadsOnlyTheRelativeEye(const char* repoRelative, const char* relativeEye)
{
    ExpectReadsInTheRelativeFrame(repoRelative, {"ge_cameraPosWS", "uCameraPos"}, {relativeEye});
}

} // namespace

TEST(RelativeEyeReaderContract, TheVolumetricCloudsMarchFromTheRelativeEye)
{
    ExpectReadsOnlyTheRelativeEye("Engine/Modules/VolumetricClouds/Shaders/volumetric_clouds_march.frag",
                                  "ViewParams.ge_cameraPosRel");
    ExpectReadsOnlyTheRelativeEye("Engine/Modules/VolumetricClouds/Shaders/volumetric_clouds_density.glsl",
                                  "ViewParams.ge_cameraPosRel");
}

// The CPU reduces the render origin's noise coordinate at the frequency the density samples at: the density's
// kBaseScale and kVolumetricCloudsNoiseFrequency are one value.
TEST(RelativeEyeReaderContract, TheNoiseOriginUsesTheFrequencyOfTheDensity)
{
    const std::string density =
        ReadRepositoryFile("Engine/Modules/VolumetricClouds/Shaders/volumetric_clouds_density.glsl");
    const std::string declaration = "const float kBaseScale = 1.0 / ";
    const size_t at = density.find(declaration);
    ASSERT_NE(at, std::string::npos) << "the density declares no kBaseScale of the form 1.0 / <meters>";
    const double metersPerTile = std::stod(density.substr(at + declaration.size()));
    EXPECT_DOUBLE_EQ(GameEngine::Engine::Renderer::kVolumetricCloudsNoiseFrequency, 1.0 / metersPerTile);
}

TEST(RelativeEyeReaderContract, TheCloudLayerMarchesFromTheRelativeEye)
{
    ExpectReadsOnlyTheRelativeEye("Engine/Modules/Rendering/Shaders/atmospheric_cloud_layer.frag",
                                  "ViewParams.ge_cameraPosRel");
}

// Outside its Forward+ lit arm, the forward adapter's view vector starts at the relative eye of the pass's camera.
TEST(RelativeEyeReaderContract, TheForwardAdapterOutsideItsLitArmReadsTheRelativeEye)
{
    const std::string adapter = ReadRepositoryFile("Engine/Modules/Rendering/Shaders/Adapters/adapter_forward.glsl");
    ASSERT_FALSE(adapter.empty()) << "cannot read adapter_forward.glsl";
    EXPECT_NE(adapter.find("vec3 eyeRel = GE_CameraEyeRel();"), std::string::npos);
    EXPECT_EQ(adapter.find("vec3 eyeRel = Cam.uCameraPos"), std::string::npos);
}

TEST(RelativeEyeReaderContract, AParticleTurnsTowardTheRelativeEye)
{
    ExpectReadsOnlyTheRelativeEye("Engine/Modules/Rendering/Shaders/Particles/particle_vertex.glsl",
                                  "GE_CameraEyeRel()");
}

// A grass blade takes the eye of its motion endpoint. This frame's endpoint eye is the relative eye; the previous
// endpoint's eye is the motion block's previous eye, in the same relative frame (DeformationMotionParamsGPU::
// PrevEyeRel). No draw test sees the previous eye: an approaching camera barely changes a blade's facing.
TEST(RelativeEyeReaderContract, AGrassBladeMeasuresFromTheRelativeEye)
{
    ExpectReadsOnlyTheRelativeEye(
        "Engine/Modules/TerrainGrass/Shaders/TerrainGrass/terrain_grass_vertex_modifier.glsl",
        "GE_EndpointCameraEyeRel()");
    ExpectReadsInTheRelativeFrame("Engine/Modules/Rendering/Shaders/Adapters/adapter_vertex.glsl",
                                  {"ge_cameraPosWS", "uCameraPos"},
                                  {"return GE_CameraEyeRel();", "return MotionParams.uMotionPrevEyeRel.xyz;"});
}

// The water's footprint, which fades its detail, takes the view distance from the surface's view vector: the
// forward adapter builds it from the relative eye and the relative position.
TEST(RelativeEyeReaderContract, TheWaterMeasuresItsFootprintFromTheRelativeEye)
{
    ExpectReadsOnlyTheRelativeEye("Engine/Modules/Rendering/Shaders/Water/water_shading.glsl",
                                  "float viewDist = max(length(sIn.viewVectorWS), 1.0);");
}

// GE_SampleShadow projects its receiver through the relative cascade matrices, so the water passes the relative
// position, with no origin added back: outside sector (0,0,0) a world position samples the wrong place.
TEST(RelativePositionReaderContract, TheWaterSamplesItsSunShadowAtTheRelativePosition)
{
    ExpectReadsInTheRelativeFrame("Engine/Modules/Rendering/Shaders/Water/water_shading.glsl",
                                  {"GE_SampleShadow(sIn.positionWS", "sIn.positionRelWS + GE_ViewOrigin()"},
                                  {"GE_SampleShadow(sIn.positionRelWS,"});
}

// The stylized water builds its ripple frame from screen derivatives of the position. The 32-bit world position
// steps by 31.25 mm at 300 km, so its derivatives are steps; the relative position is smooth at any distance.
TEST(RelativePositionReaderContract, TheStylizedWaterDifferentiatesTheRelativePosition)
{
    ExpectReadsInTheRelativeFrame("Apps/Editor/Assets/Examples/Materials/Water/water_stylized.glsl",
                                  {"sIn.positionWS"},
                                  {"GE_WaterPerturbNormal(normalize(sIn.normalWS), sIn.positionRelWS",
                                   "vec3 dpx = dFdx(posRel);", "vec3 dpy = dFdy(posRel);"});
}

// The planar terrain's pixel footprint and its distance and view ray from the CBT eye are in the relative frame,
// with the eye moved into it. The planet-local position stays in the world frame of the planet's center.
TEST(RelativePositionReaderContract, ThePlanarTerrainMeasuresInTheRelativeFrame)
{
    ExpectReadsInTheRelativeFrame("Engine/Modules/CBTTerrain/Shaders/CBT/cbt_surface.glsl",
                                  {"fwidth(sIn.positionWS)", "dFdx(sIn.positionWS)", "dFdy(sIn.positionWS)",
                                   "distance(sIn.positionWS", "sIn.positionWS - eye", "eye.xyz - sIn.positionWS",
                                   "sIn.positionRelWS - eye.xyz", "eye.xyz - sIn.positionRelWS",
                                   "distance(sIn.positionRelWS, eye.xyz)", "CBT_SurfViewRay(sIn.positionWS"},
                                  {"vec3 eyeRel = eye.xyz - GE_ViewOrigin();",
                                   "CBT_SurfViewRay(sIn.positionRelWS, eyeRel)",
                                   "CBT_SurfViewRay(sIn.positionRelWS, levelEye.xyz - GE_ViewOrigin())",
                                   "fwidth(sIn.positionRelWS)", "dFdx(sIn.positionRelWS)", "dFdy(sIn.positionRelWS)"});
}

// The triplanar surface projects the position relative to its pass's render origin and adds the pattern coordinate
// of that origin's sector, so the texture keeps its world pattern at any distance.
TEST(RelativePositionReaderContract, TheTriplanarSurfaceProjectsTheRelativePosition)
{
    ExpectReadsInTheRelativeFrame("Engine/Modules/Rendering/Shaders/Surfaces/triplanar_pbr.glsl", {"sIn.positionWS"},
                                  {"vec3 p = sIn.positionRelWS;", "GE_SectorOriginPatternCoordinate3("});
}

// The depth prepass and the shadow passes build the relative position from the camera block, so outside the Forward+
// lit arm the surface's origin sector comes from that block. The phase then matches the position that the pass draws.
TEST(RelativePositionReaderContract, ADepthOrShadowPassTakesTheSurfaceSectorFromItsCameraBlock)
{
    const std::string adapter = ReadRepositoryFile("Engine/Modules/Rendering/Shaders/Adapters/adapter_forward.glsl");
    ASSERT_FALSE(adapter.empty()) << "cannot read adapter_forward.glsl";
    const size_t cameraArm = adapter.find("ivec3 GE_SurfaceOriginSector()");
    ASSERT_NE(cameraArm, std::string::npos) << "the forward adapter defines no GE_SurfaceOriginSector";
    const std::string outsideForwardPlus = "#if !defined(FORWARD_PLUS)";
    const size_t guard = adapter.rfind("#if", cameraArm);
    ASSERT_NE(guard, std::string::npos);
    EXPECT_EQ(adapter.compare(guard, outsideForwardPlus.size(), outsideForwardPlus), 0)
        << "the first GE_SurfaceOriginSector is not the arm outside Forward+";
    const size_t cameraReturn = adapter.find("return ", cameraArm);
    ASSERT_NE(cameraReturn, std::string::npos);
    EXPECT_EQ(adapter.substr(cameraReturn, adapter.find(';', cameraReturn) - cameraReturn + 1),
              "return Cam.uRenderOriginSector.xyz;");
}

// A grass blade's footprint and its ground UV under the blade take the relative position, and the 32-bit terrain
// corner moves into the same frame on both axes. The material variation keeps its world key, shared with the ground.
TEST(RelativePositionReaderContract, AGrassBladeReadsItsGroundInTheRelativeFrame)
{
    ExpectReadsInTheRelativeFrame("Engine/Modules/TerrainGrass/Shaders/TerrainGrass/terrain_grass_surface.glsl",
                                  {"fwidth(posWS)", "posWS.x - tp.WorldOriginX", "posWS.z - tp.WorldOriginZ",
                                   "posWS.x - (tp.WorldOriginX", "posWS.z - (tp.WorldOriginZ",
                                   "posRelWS.x - tp.WorldOriginX", "posRelWS.z - tp.WorldOriginZ"},
                                  {"fwidth(posRelWS)", "posRelWS.x - (tp.WorldOriginX - originWS.x)",
                                   "posRelWS.z - (tp.WorldOriginZ - originWS.z)"});
}
