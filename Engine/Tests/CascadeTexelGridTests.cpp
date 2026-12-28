// The cascades' texel grid turns about the eye under a turning light, so a small turn slides ground at distance d by
// d * angle anywhere in the world; a light that does not turn keeps the grid fixed to the world. EngineShadowTests.
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using Mathematics::Matrix4x4;
using Mathematics::Vector3;
using Mathematics::WorldPosition;

namespace
{

constexpr float kNear = 0.1f;
constexpr float kFar = 200.0f;
constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kResolution = 2048;
// One step of a 60 Hz simulation of a 20-minute day: 0.3 degrees a second.
constexpr double kStepRadians = 0.005 * kPi / 180.0;
// A low sun, as at 07:00.
const Vector3 kLight = Vector3{-0.966f, -0.183f, 0.183f}.Normalize();

// A camera at `eye` with a fixed basis (looking along +Z, 20 degrees down), its eye set through SetCameraEye so
// that its render origin sector is the one the engine picks for that eye.
Rendering::CameraData CameraAt(const WorldPosition& eye)
{
    const float pitch = -20.0f * static_cast<float>(kPi) / 180.0f;
    const Vector3 forward{0.0f, std::sin(pitch), std::cos(pitch)};
    Matrix4x4 view = Mathematics::MakeLookAtLH(Vector3{0.0f, 0.0f, 0.0f}, forward, Vector3{0.0f, 1.0f, 0.0f});
    float* v = view.Data();
    v[12] = static_cast<float>(-(static_cast<double>(v[0]) * eye.X + static_cast<double>(v[4]) * eye.Y +
                                 static_cast<double>(v[8]) * eye.Z));
    v[13] = static_cast<float>(-(static_cast<double>(v[1]) * eye.X + static_cast<double>(v[5]) * eye.Y +
                                 static_cast<double>(v[9]) * eye.Z));
    v[14] = static_cast<float>(-(static_cast<double>(v[2]) * eye.X + static_cast<double>(v[6]) * eye.Y +
                                 static_cast<double>(v[10]) * eye.Z));
    Rendering::CameraData camera{};
    camera.view = view;
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, kNear, kFar);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, eye);
    return camera;
}

// Where a world point falls in a cascade's map, in texels: x and y of TexelCoordinates.
struct TexelPoint
{
    double X = 0.0;
    double Y = 0.0;
};

TexelPoint TexelCoordinates(const CascadeFrameData& frame, uint32_t cascade, const WorldPosition& point)
{
    const WorldPosition origin = WorldPosition::FromSector(frame.RenderOriginSector, Vector3{});
    const Mathematics::Vector3F64 p = point.ExactOffsetFrom(origin);
    const Matrix4x4& m = frame.LightVPRel[cascade];
    const double clipX = m[0][0] * p.X + m[1][0] * p.Y + m[2][0] * p.Z + m[3][0];
    const double clipY = m[0][1] * p.X + m[1][1] * p.Y + m[2][1] * p.Z + m[3][1];
    return TexelPoint{(clipX + 1.0) * 0.5 * kResolution, (clipY + 1.0) * 0.5 * kResolution};
}

// The signed distance, in texels, from `a` to `b` after whole texels are taken out.
double SubTexel(double a, double b)
{
    const double d = b - a;
    return d - std::round(d);
}

// The same direction turned by `radians` about the vertical axis.
Vector3 TurnedAboutY(const Vector3& direction, double radians)
{
    const double c = std::cos(radians);
    const double s = std::sin(radians);
    return Vector3{static_cast<float>(c * direction.x + s * direction.z), direction.y,
                   static_cast<float>(-s * direction.x + c * direction.z)};
}

void Configure(ShadowMapRenderFeature& feature, ShadowProjection projection)
{
    feature.SetResolution(kResolution);
    feature.SetShadowProjection(projection);
    feature.SetFitFreezeEnabled(false);
    if (projection == ShadowProjection::WorldTexel)
        feature.SetWorldTexelLadder(0.02f, 3.0f);
}

} // namespace

// The sun stands and the camera walks across the edge of its render origin sector (x = 512 m): the render origin
// moves by 1024 m. A world point keeps its place in the texel grid but for whole texels: no edge of a shadow
// re-draws its stair pattern at the crossing.
TEST(CascadeTexelGrid, CrossingARenderOriginSectorMovesTheGridByWholeTexelsOnly)
{
    for (ShadowProjection projection : {ShadowProjection::Stable, ShadowProjection::WorldTexel})
    {
        ShadowMapRenderFeature feature;
        Configure(feature, projection);
        const WorldPosition before{511.0, 1.7, 300.0};
        const WorldPosition after{513.0, 1.7, 300.0};
        const WorldPosition ground{512.0, 0.0, 306.0};
        const CascadeFrameData a = feature.ComputeCascades(CameraAt(before), kNear, kFar, kLight);
        const CascadeFrameData b = feature.ComputeCascades(CameraAt(after), kNear, kFar, kLight);
        ASSERT_NE(a.RenderOriginSector.x, b.RenderOriginSector.x) << "the walk does not cross a sector";
        ASSERT_EQ(a.OrthoHalfExtent[0], b.OrthoHalfExtent[0]) << "the texel size changed; the test reads no shift";
        const TexelPoint pa = TexelCoordinates(a, 0, ground);
        const TexelPoint pb = TexelCoordinates(b, 0, ground);
        EXPECT_NEAR(SubTexel(pa.X, pb.X), 0.0, 0.01) << "projection " << static_cast<int>(projection);
        EXPECT_NEAR(SubTexel(pa.Y, pb.Y), 0.0, 0.01) << "projection " << static_cast<int>(projection);
    }
}

// The sun stands and the camera walks 40 m in half-meter steps: a world point keeps its place in the texel grid
// but for whole texels at every step.
TEST(CascadeTexelGrid, AWalkWithAStandingSunMovesTheGridByWholeTexelsOnly)
{
    ShadowMapRenderFeature feature;
    Configure(feature, ShadowProjection::WorldTexel);
    const WorldPosition ground{20.0, 0.0, 26.0};
    const CascadeFrameData first = feature.ComputeCascades(CameraAt(WorldPosition{0.0, 1.7, 0.0}), kNear, kFar, kLight);
    const TexelPoint start = TexelCoordinates(first, 0, ground);
    for (int step = 1; step <= 80; ++step)
    {
        const WorldPosition eye{0.5 * step, 1.7, 0.25 * step};
        const CascadeFrameData frame = feature.ComputeCascades(CameraAt(eye), kNear, kFar, kLight);
        const TexelPoint now = TexelCoordinates(frame, 0, ground);
        ASSERT_NEAR(SubTexel(start.X, now.X), 0.0, 0.01) << "step " << step;
        ASSERT_NEAR(SubTexel(start.Y, now.Y), 0.0, 0.01) << "step " << step;
    }
}

// One step of the sun slides ground 20 m from the eye across the grid by the same amount whether the scene is at
// the world origin or 700 m from it: the grid turns about the eye, not about the render origin.
TEST(CascadeTexelGrid, ALightStepSlidesTheGridByTheSameAmountNearAndFarFromTheOrigin)
{
    double slideX[2] = {0.0, 0.0};
    double slideY[2] = {0.0, 0.0};
    const WorldPosition eyes[2] = {WorldPosition{0.0, 1.7, 0.0}, WorldPosition{-480.0, 1.7, -500.0}};
    for (int i = 0; i < 2; ++i)
    {
        ShadowMapRenderFeature feature;
        Configure(feature, ShadowProjection::WorldTexel);
        const Rendering::CameraData camera = CameraAt(eyes[i]);
        const WorldPosition ground{eyes[i].X + 4.0, 0.0, eyes[i].Z + 20.0};
        const CascadeFrameData before = feature.ComputeCascades(camera, kNear, kFar, kLight);
        const CascadeFrameData after =
            feature.ComputeCascades(camera, kNear, kFar, TurnedAboutY(kLight, kStepRadians));
        const TexelPoint a = TexelCoordinates(before, 0, ground);
        const TexelPoint b = TexelCoordinates(after, 0, ground);
        slideX[i] = SubTexel(a.X, b.X);
        slideY[i] = SubTexel(a.Y, b.Y);
    }
    EXPECT_NEAR(slideX[1], slideX[0], 0.01);
    EXPECT_NEAR(slideY[1], slideY[0], 0.01);
    // 20 m from the eye one step moves ground by about 20 * 8.7e-5 m = 0.17 cm, under a tenth of a 2 cm texel.
    EXPECT_LT(std::abs(slideX[0]), 0.1);
    EXPECT_LT(std::abs(slideY[0]), 0.1);
}

// A turning light keeps the point of the grid at the eye where it is: the eye's own place in the grid does not
// move under 60 steps of the sun, so shadows at the camera do not crawl.
TEST(CascadeTexelGrid, TheGridTurnsAboutTheEye)
{
    ShadowMapRenderFeature feature;
    Configure(feature, ShadowProjection::WorldTexel);
    const WorldPosition eye{-480.0, 1.7, -500.0};
    const Rendering::CameraData camera = CameraAt(eye);
    const WorldPosition eyeGround{eye.X, 0.0, eye.Z};
    const CascadeFrameData first = feature.ComputeCascades(camera, kNear, kFar, kLight);
    const TexelPoint start = TexelCoordinates(first, 0, eyeGround);
    for (int step = 1; step <= 60; ++step)
    {
        const CascadeFrameData frame =
            feature.ComputeCascades(camera, kNear, kFar, TurnedAboutY(kLight, kStepRadians * step));
        const TexelPoint now = TexelCoordinates(frame, 0, eyeGround);
        ASSERT_NEAR(SubTexel(start.X, now.X), 0.0, 0.02) << "step " << step;
        ASSERT_NEAR(SubTexel(start.Y, now.Y), 0.0, 0.02) << "step " << step;
    }
}

// The camera walks while the sun turns one step a frame: only the turn moves ground across the grid, by its distance
// from the eye times the turn; the eye's own walk does not enter the grid. Run on an authored texel and on the
// defaults (Close projection, fit freeze on), where a step whose cascade-0 extent changed is not compared.
TEST(CascadeTexelGrid, AWalkUnderATurningSunSlidesGroundOnlyByItsDistanceTimesTheTurn)
{
    for (const bool defaults : {false, true})
    {
        ShadowMapRenderFeature feature;
        if (defaults)
            feature.SetResolution(kResolution);
        else
            Configure(feature, ShadowProjection::WorldTexel);
        const WorldPosition ground{-470.0, 0.0, -495.0};
        TexelPoint previous{};
        float previousExtent = 0.0f;
        double worst = 0.0;
        double bound = 0.0;
        int compared = 0;
        // Step sizes that do not divide the texel, so that a walk that entered the grid could not land on it.
        for (int step = 0; step <= 40; ++step)
        {
            const WorldPosition eye{-480.0 + 0.4637 * step, 1.7, -500.0 + 0.2291 * step};
            const CascadeFrameData frame =
                feature.ComputeCascades(CameraAt(eye), kNear, kFar, TurnedAboutY(kLight, kStepRadians * step));
            const TexelPoint now = TexelCoordinates(frame, 0, ground);
            if (step > 0 && frame.OrthoHalfExtent[0] == previousExtent)
            {
                // Ground at most 12 m from the eye slides by 12 m x the turn; half again for the fp32 matrices.
                const double texel = 2.0 * frame.OrthoHalfExtent[0] / kResolution;
                bound = std::max(bound, 1.5 * 12.0 * kStepRadians / texel);
                worst = std::max(worst, std::max(std::abs(SubTexel(previous.X, now.X)),
                                                  std::abs(SubTexel(previous.Y, now.Y))));
                ++compared;
            }
            previous = now;
            previousExtent = frame.OrthoHalfExtent[0];
        }
        EXPECT_GT(compared, 10) << (defaults ? "defaults" : "authored texel");
        EXPECT_LT(worst, bound) << (defaults ? "defaults" : "authored texel");
    }
}
