#include "CBTPlanetPageParams.h"

#include "Engine/Rendering/RenderOrigin.h" // CameraEye, CameraEyeRelativeToOrigin
#include "Mathematics/CubeFaces.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Rendering/Camera/CameraTypes.h" // CameraData
#include "TerrainECS/PagedHeightSampler.h"

#include <cmath>

namespace GameEngine::CBTTerrainECS
{

namespace
{

// A face is anchored while the eye's gnomonic projection on it lies within this of the face's center
// (1 is the face's side): the fragments near the eye then lie on an anchored face.
constexpr double kPlanetPageAnchorGnomonic = 1.25;

} // namespace

CBTTerrain::CBTPlanetPageAnchor PlanetPageAnchor(uint32_t face, const Mathematics::Vector3F64& eye, uint32_t samples)
{
    const Mathematics::CubeFaceAxes& axes = Mathematics::kCubeFaceAxes[face];
    const double normal = static_cast<double>(axes.NormalSign) * eye[axes.NormalAxis];
    const double alongX = static_cast<double>(axes.XSign) * eye[axes.XAxis];
    const double alongZ = static_cast<double>(axes.ZSign) * eye[axes.ZAxis];
    CBTTerrain::CBTPlanetPageAnchor anchor;
    anchor.TexelX = CBTTerrain::kCBTPlanetPageNoAnchor;
    const double limit = kPlanetPageAnchorGnomonic * normal;
    if (!(normal > 0.0) || std::abs(alongX) > limit || std::abs(alongZ) > limit)
        return anchor;
    const double halfSpan = 0.5 * static_cast<double>(samples - 1u);
    const double x = (PageStreaming::EqualAngleFaceCoordinate(alongX / normal) + 1.0) * halfSpan;
    const double z = (PageStreaming::EqualAngleFaceCoordinate(alongZ / normal) + 1.0) * halfSpan;
    // The texels stay within int32_t: their magnitude is below 1.15 times the face's samples.
    const TerrainECS::LatticeSplit splitX = TerrainECS::SplitLatticeCoordinate(x);
    const TerrainECS::LatticeSplit splitZ = TerrainECS::SplitLatticeCoordinate(z);
    anchor.TexelX = static_cast<int32_t>(splitX.Texel);
    anchor.TexelZ = static_cast<int32_t>(splitZ.Texel);
    anchor.FractionX = splitX.Fraction;
    anchor.FractionZ = splitZ.Fraction;
    return anchor;
}

void FillPlanetPageParams(const Rendering::CameraData& cam, const Mathematics::WorldPosition& planetCenter,
                          uint32_t samples, CBTTerrain::CBTSurfaceParams& out)
{
    // The exact eye less the exact center, in double. The anchors read it in double; the page eye rounds it once.
    const Mathematics::Vector3F64 eye = Engine::Renderer::CameraEye(cam).ExactOffsetFrom(planetCenter);
    const Mathematics::Vector3 pageEye = static_cast<Mathematics::Vector3>(eye);
    const Mathematics::Vector3 eyeRelative = Engine::Renderer::CameraEyeRelativeToOrigin(cam);
    out.PlanetPaged = 1u;
    out.PageEye = Mathematics::Vector4(pageEye.x, pageEye.y, pageEye.z, 0.0f);
    out.PageEyeRelative = Mathematics::Vector4(eyeRelative.x, eyeRelative.y, eyeRelative.z, 0.0f);
    for (uint32_t face = 0; face < CBTTerrain::kCubeFaceCount6; ++face)
        out.PageAnchors[face] = PlanetPageAnchor(face, eye, samples);
}

float PlanetCameraAltitude(const Rendering::CameraData& camera, const Mathematics::WorldPosition& planetCenter,
                           float radius)
{
    // The exact eye less the exact center, its length less the radius in double, rounded once. CBTTestHarness.h
    // mirrors it.
    const double distance = Engine::Renderer::CameraEye(camera).ExactOffsetFrom(planetCenter).Length();
    return static_cast<float>(distance - static_cast<double>(radius));
}

} // namespace GameEngine::CBTTerrainECS
