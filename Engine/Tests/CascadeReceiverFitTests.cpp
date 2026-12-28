// CascadeReceiverFitTests — the directional cascades fitted to the receivers
// SDSM measured instead of to the camera frustum slice. A pitched RTS camera
// over flat ground (and a tower) is "measured" on the CPU exactly as the
// receiver reduce bins its depth and its rays (ShadowReceiverMeasurement), and
// the tests check what the fit makes of it:
//   * cascade 0's slice starts at the nearest receiver, pulled in by the
//     camera's motion since the measurement, and at the near plane without a
//     usable measurement;
//   * each cascade's box shrinks to the receivers it serves, through a
//     perspective and through an orthographic window;
//   * every receiver the shader can select into a cascade (its depth range
//     plus the blend band ahead of it) still projects inside that cascade's
//     box, with the filter's reach around it, after the camera moved, turned
//     or rolled, or its window changed, since the measurement;
//   * the casters are culled to the receivers' reach, on a narrowed box and
//     on a slice box alike;
//   * the air in front of the receivers, where volumetric fog and transparent
//     surfaces look the cascades up, and the eye, where the sun glare does,
//     stay inside the cascades that select them, at the strategy camera and at
//     eye level, under high and low suns, and under an orthographic strategy
//     camera;
//   * a high camera that sees no surface inside the shadow distance gets one
//     cascade, which holds the air, the eye and their casters. Each view keeps
//     the one cascade until its nearest surface comes inside the shadow
//     distance by the return margin, so a wobble of the depth cannot switch it;
//   * each cascade keeps the casters of every lookup and of the eye's column
//     inside its reader outline, culls casters that no lookup reads, and fits
//     with its outlines without a heap allocation once warm.
// Pure CPU: ComputeCascades touches no device (the feature is never
// Initialize()d), as in CascadeFitStabilityTests.

#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/ShadowReceiverMeasurement.h"

#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SunGlareConstants.h"
#include "TestCameraEye.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Mathematics;
namespace Renderer = GameEngine::Engine::Renderer;

using Renderer::CascadeFrameData;
using Renderer::ShadowMapRenderFeature;
using Renderer::ShadowReceiverMeasurement;

namespace
{

constexpr float kPi = 3.14159265358979323846f;
constexpr float kNear = 0.5f;
constexpr float kFar = 1000.0f;
constexpr float kMaxShadowDistance = 150.0f;
constexpr float kFovYDeg = 45.0f;
constexpr float kAspect = 2062.0f / 1396.0f;
// Measurement raster: the reduce samples one pixel in four of a full view;
// this grid stands in for those samples.
constexpr uint32_t kGridW = 160;
constexpr uint32_t kGridH = 108;
const Vector3 kLightDir = Vector3{0.35f, -0.65f, 0.45f}.Normalize();
// A tower on flat ground, as in ShadowReceiverReduceComputeTests.
const AABB kTower{{-3.0f, 0.0f, 8.0f}, {3.0f, 12.0f, 14.0f}};

struct Pose
{
    Vector3 Position;
    Vector3 Forward;
};

// What the camera looks through: its vertical field of view, its aspect, its
// roll about the forward axis and, when positive, the half-height in metres of
// an orthographic window in place of the field of view.
struct Lens
{
    float FovYDeg = kFovYDeg;
    float Aspect = kAspect;
    float RollDeg = 0.0f;
    float OrthographicHalfHeight = 0.0f;
};

// The camera's up vector: world up made perpendicular to the forward, rolled.
Vector3 LensUp(const Pose& pose, const Lens& lens)
{
    const Vector3 right = Vector3::Cross(Vector3{0.0f, 1.0f, 0.0f}, pose.Forward).Normalize();
    const Vector3 up = Vector3::Cross(pose.Forward, right);
    const float roll = lens.RollDeg * kPi / 180.0f;
    return (up * std::cos(roll) - right * std::sin(roll)).Normalize();
}

// The lakeside's game camera: a 40 degree boom 62 m from a pivot on the ground.
Pose RtsPose(const Vector3& pivot, float boom = 62.4f, float pitchDeg = 40.0f)
{
    const float pitch = pitchDeg * kPi / 180.0f;
    const Vector3 forward{0.0f, -std::sin(pitch), std::cos(pitch)};
    return Pose{pivot - forward * boom, forward};
}

Rendering::CameraData MakeCamera(const Pose& pose, const Lens& lens = {})
{
    Rendering::CameraData cam{};
    const Matrix4x4 view = MakeLookAtLH(pose.Position, pose.Position + pose.Forward, LensUp(pose, lens));
    const float halfY = lens.OrthographicHalfHeight;
    const Matrix4x4 proj =
        halfY > 0.0f
            ? MakeOrthographicLH_ZO_ReverseZ(-halfY * lens.Aspect, halfY * lens.Aspect, -halfY, halfY, kNear, kFar)
            : MakePerspectiveLH_ZO_ReverseZ(lens.FovYDeg * kPi / 180.0f, lens.Aspect, kNear, kFar);
    const Matrix4x4 viewProj = proj * view;
    cam.view = view;
    cam.proj = proj;
    cam.viewProj = viewProj;
    cam.cameraPos.x = pose.Position.x;
    cam.cameraPos.y = pose.Position.y;
    cam.cameraPos.z = pose.Position.z;
    return ::GameEngine::Tests::TestCameraWithEye(cam);
}

// A camera with `pose`'s rotation at an exact eye: the view translation is -R * eye in double, as the engine builds it.
Rendering::CameraData MakeCameraAtEye(const Pose& pose, const WorldPosition& eye)
{
    Rendering::CameraData cam = MakeCamera(Pose{Vector3{}, pose.Forward});
    const Vector3F64 translation = Renderer::ComputeRebasedViewTranslation(cam.view, eye, Vector3Int{});
    cam.view[3][0] = static_cast<float>(translation.X);
    cam.view[3][1] = static_cast<float>(translation.Y);
    cam.view[3][2] = static_cast<float>(translation.Z);
    cam.viewProj = cam.proj * cam.view;
    Renderer::SetCameraEye(cam, eye);
    return cam;
}

// A visible receiver: the nearest ground or tower hit along a grid ray.
struct Receiver
{
    Vector3 Position;
    float ViewDepth = 0.0f;
    // Horizontal NDC of the grid ray that found it.
    float ScreenX = 0.0f;
};

// Direction of the grid ray through cell (x, y) of the measurement raster.
Vector3 GridRay(const Pose& pose, const Lens& lens, uint32_t x, uint32_t y)
{
    if (lens.OrthographicHalfHeight > 0.0f)
        return pose.Forward;
    const Vector3 up = LensUp(pose, lens);
    const Vector3 right = Vector3::Cross(up, pose.Forward).Normalize();
    const float tanHalfY = std::tan(lens.FovYDeg * 0.5f * kPi / 180.0f);
    const float ndcX = (static_cast<float>(x) + 0.5f) / kGridW * 2.0f - 1.0f;
    const float ndcY = 1.0f - (static_cast<float>(y) + 0.5f) / kGridH * 2.0f;
    return (pose.Forward + right * (ndcX * tanHalfY * lens.Aspect) + up * (ndcY * tanHalfY)).Normalize();
}

// Origin of the grid ray through cell (x, y): the eye under a perspective lens,
// the cell's point on the window's plane through the eye under an orthographic one.
Vector3 GridOrigin(const Pose& pose, const Lens& lens, uint32_t x, uint32_t y)
{
    const float halfY = lens.OrthographicHalfHeight;
    if (halfY <= 0.0f)
        return pose.Position;
    const Vector3 up = LensUp(pose, lens);
    const Vector3 right = Vector3::Cross(up, pose.Forward).Normalize();
    const float ndcX = (static_cast<float>(x) + 0.5f) / kGridW * 2.0f - 1.0f;
    const float ndcY = 1.0f - (static_cast<float>(y) + 0.5f) / kGridH * 2.0f;
    return pose.Position + right * (ndcX * halfY * lens.Aspect) + up * (ndcY * halfY);
}

// Distance along the unit ray from `origin` to the first ground or tower hit;
// the largest float through the sky.
float FirstSurfaceDistance(const Vector3& origin, const Vector3& dir)
{
    float best = std::numeric_limits<float>::max();
    if (dir.y < 0.0f)
        best = -origin.y / dir.y;
    Ray3D ray;
    ray.origin = origin;
    ray.direction = dir;
    float tMin = 0.0f;
    float tMax = 0.0f;
    if (IntersectRayAABB(ray, kTower, tMin, tMax))
        best = std::min(best, tMin);
    return best;
}

std::vector<Receiver> CastReceivers(const Pose& pose, const Lens& lens = {})
{
    std::vector<Receiver> out;
    for (uint32_t y = 0; y < kGridH; ++y)
    {
        for (uint32_t x = 0; x < kGridW; ++x)
        {
            const Vector3 origin = GridOrigin(pose, lens, x, y);
            const Vector3 dir = GridRay(pose, lens, x, y);
            const float best = FirstSurfaceDistance(origin, dir);
            if (best == std::numeric_limits<float>::max())
                continue;
            const Vector3 p = origin + dir * best;
            const float ndcX = (static_cast<float>(x) + 0.5f) / kGridW * 2.0f - 1.0f;
            out.push_back(Receiver{p, Vector3::Dot(p - pose.Position, pose.Forward), ndcX});
        }
    }
    return out;
}

// The camera half of a measurement context for `pose` through `lens`, as the
// reduce records it and the fit describes the current camera.
ShadowReceiverMeasurement::Context CameraContext(const Pose& pose, const Lens& lens = {})
{
    ShadowReceiverMeasurement::Context c{};
    Renderer::SetShadowReceiverCamera(MakeCamera(pose, lens), lens.OrthographicHalfHeight > 0.0f, c);
    return c;
}

// What the receiver reduce would read back for `receivers` seen from `pose`:
// the same context the ShadowMap node records, the nearest depth, and per
// log-spaced bin the light-space box of the receivers and of their rays'
// parameters (the grid rays that see the sky in the record past every bin):
// the light-space offset from the eye per unit view depth under a perspective
// lens, the offset from the eye's point at that depth under an orthographic one.
ShadowReceiverMeasurement Measure(const Pose& pose, const std::vector<Receiver>& receivers,
                                  const Lens& lens = {}, const Vector3& lightDir = kLightDir)
{
    ShadowReceiverMeasurement m{};
    m.Measured = CameraContext(pose, lens);
    ShadowReceiverMeasurement::Context& c = m.Measured;
    c.NearPlane = kNear;
    c.FarPlane = kFar;
    c.LightDirection = lightDir;
    c.BinNear = kNear;
    c.BinFar = kMaxShadowDistance;
    const Matrix4x4 lightRot = ShadowMapRenderFeature::CascadeLightRotation(lightDir);
    c.CameraLightSpace = lightRot.TransformPoint(pose.Position);
    const Vector4 forward = lightRot.Transform(Vector4{pose.Forward.x, pose.Forward.y, pose.Forward.z, 0.0f});
    c.ForwardLightSpace = Vector3{forward.x, forward.y, forward.z};
    const float binsPerLog = Renderer::ShadowReceiverBinsPerLogUnit(c.BinNear, c.BinFar);
    constexpr uint32_t kPast = ShadowReceiverMeasurement::kDepthBins;
    m.Bins.fill(AABB::Empty());
    m.Rays.fill(AABB::Empty());
    m.NearDepth = std::numeric_limits<float>::max();
    for (const Receiver& r : receivers)
    {
        m.NearDepth = std::min(m.NearDepth, r.ViewDepth);
        const Vector3 ls = lightRot.TransformPoint(r.Position);
        const Vector3 ray = c.Orthographic ? ls - c.CameraLightSpace - c.ForwardLightSpace * r.ViewDepth
                                           : (ls - c.CameraLightSpace) * (1.0f / r.ViewDepth);
        if (r.ViewDepth > c.BinFar)
        {
            m.Rays[kPast].Expand(ray);
            continue;
        }
        const float t = std::log(std::max(r.ViewDepth, c.BinNear) / c.BinNear) * binsPerLog;
        const uint32_t bin = std::min(static_cast<uint32_t>(t), kPast - 1);
        m.Bins[bin].Expand(ls);
        m.Rays[bin].Expand(ray);
    }
    for (uint32_t y = 0; y < kGridH; ++y)
    {
        for (uint32_t x = 0; x < kGridW; ++x)
        {
            const Vector3 origin = GridOrigin(pose, lens, x, y);
            const Vector3 dir = GridRay(pose, lens, x, y);
            if (FirstSurfaceDistance(origin, dir) != std::numeric_limits<float>::max())
                continue;
            // Under an orthographic lens the parameter is the origin's offset at
            // every depth; under a perspective one, the ray at unit depth.
            const Vector3 atParameter =
                c.Orthographic ? origin : pose.Position + dir * (1.0f / Vector3::Dot(dir, pose.Forward));
            m.Rays[kPast].Expand(lightRot.TransformPoint(atParameter) - c.CameraLightSpace);
        }
    }
    m.Valid = !receivers.empty();
    return m;
}

// The lakeside's shadow settings: 150 m, split lambda 0.82, and by default the fade band of the shadow settings.
void Configure(ShadowMapRenderFeature& feature,
               float distanceFadeFraction = Renderer::CascadedShadowConfig{}.DistanceFadeFraction)
{
    feature.ApplyRuntimeShadowSettings(kMaxShadowDistance, 0.82f, feature.GetConfig().DepthBias,
                                       feature.GetConfig().NormalBias, distanceFadeFraction);
}

// Largest |light NDC| coordinate of `p` in cascade c's box: inside when <= 1.
float MaxLightNdc(const CascadeFrameData& fd, uint32_t c, const Vector3& p)
{
    const Vector4 clip = fd.LightVPRel[c].Transform(Vector4{p.x, p.y, p.z, 1.0f});
    return std::max(std::abs(clip.x / clip.w), std::abs(clip.y / clip.w));
}

} // namespace

TEST(CascadeReceiverFit, Cascade0StartsAtTheNearestMeasuredReceiver)
{
    // At the game camera the nearest visible ground is tens of metres away;
    // a slice from the near plane spends cascade 0 on empty air in front of it.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const std::vector<Receiver> receivers = CastReceivers(pose);
    const ShadowReceiverMeasurement measured = Measure(pose, receivers);
    ASSERT_GT(measured.NearDepth, 25.0f) << "the pose must see nothing for the first tens of metres";

    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(false);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;
    const CascadeFrameData fd = feature.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
    EXPECT_FLOAT_EQ(feature.Cascade0SliceStart(&measured, kNear, fd.SplitDistances[0], CameraContext(pose)),
                    measured.NearDepth);

    ShadowMapRenderFeature unmeasured;
    Configure(unmeasured);
    unmeasured.SetFitFreezeEnabled(false);
    const CascadeFrameData fromNear = unmeasured.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1);
    EXPECT_LT(fd.OrthoHalfExtent[0], fromNear.OrthoHalfExtent[0])
        << "a slice that starts at the nearest receiver fits a smaller box";

    // Every receiver cascade 0 is selected for still projects inside its box.
    for (const Receiver& r : receivers)
    {
        if (r.ViewDepth < fd.SplitDistances[0])
        {
            EXPECT_LE(MaxLightNdc(fd, 0, r.Position), 1.0f) << "receiver at depth " << r.ViewDepth;
        }
    }
}

TEST(CascadeReceiverFit, Cascade0StartIsPulledInByTheCameraMotionSinceTheMeasurement)
{
    const Pose measuredPose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const ShadowReceiverMeasurement measured = Measure(measuredPose, CastReceivers(measuredPose));
    ShadowMapRenderFeature feature;
    Configure(feature);

    // Five metres closer along the view: receivers can now be five metres nearer.
    const Pose moved{measuredPose.Position + measuredPose.Forward * 5.0f, measuredPose.Forward};
    EXPECT_NEAR(feature.Cascade0SliceStart(&measured, kNear, 80.0f, CameraContext(moved)),
                measured.NearDepth - 5.0f, 1e-3f);

    // A turn sweeps the measured receivers by their distance times the turn.
    const float turn = 2.0f * kPi / 180.0f;
    const Vector3 turned{measuredPose.Forward.x + std::sin(turn), measuredPose.Forward.y,
                         measuredPose.Forward.z};
    const float start = feature.Cascade0SliceStart(
        &measured, kNear, 80.0f, CameraContext(Pose{measuredPose.Position, turned.Normalize()}));
    EXPECT_LT(start, measured.NearDepth);
    EXPECT_GE(start, kNear);

    // A cut far away leaves no usable near bound: the slice starts at the near plane.
    EXPECT_FLOAT_EQ(feature.Cascade0SliceStart(
                        &measured, kNear, 80.0f,
                        CameraContext(Pose{measuredPose.Position + Vector3{500.0f, 0.0f, 0.0f},
                                           measuredPose.Forward})),
                    kNear);
}

// The motion bound reads the travel of the exact eye. A 10 mm move widens the bound by 10 mm and a still camera by
// nothing, 300 km out, where one 32-bit step of a coordinate is 31.25 mm, as near the origin.
TEST(CascadeReceiverFit, TheMotionBoundFarFromTheOriginIsTheExactEyesTravel)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    constexpr double kMove = 0.01;
    constexpr float kDepth = 40.0f;
    for (const WorldPosition& eye : {WorldPosition{300012.37, 47.83, 299980.13}, WorldPosition{12.37, 47.83, -19.87}})
    {
        ShadowReceiverMeasurement measured{};
        Renderer::SetShadowReceiverCamera(MakeCameraAtEye(pose, eye), false, measured.Measured);
        ShadowReceiverMeasurement::Context still{};
        Renderer::SetShadowReceiverCamera(MakeCameraAtEye(pose, eye), false, still);
        ShadowReceiverMeasurement::Context moved{};
        Renderer::SetShadowReceiverCamera(MakeCameraAtEye(pose, WorldPosition{eye.X + kMove, eye.Y, eye.Z}), false,
                                          moved);
        EXPECT_EQ(Renderer::ShadowReceiverMotionBound(measured, kDepth, still), 0.0f) << "eye x " << eye.X;
        EXPECT_NEAR(Renderer::ShadowReceiverMotionBound(measured, kDepth, moved), kMove, 1e-6) << "eye x " << eye.X;
    }
}

TEST(CascadeReceiverFit, Cascade0StartsAtTheNearPlaneWithoutAMeasurementOrOutsideClose)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const ShadowReceiverMeasurement measured = Measure(pose, CastReceivers(pose));
    ShadowMapRenderFeature feature;
    Configure(feature);
    const ShadowReceiverMeasurement::Context current = CameraContext(pose);
    EXPECT_FLOAT_EQ(feature.Cascade0SliceStart(nullptr, kNear, 80.0f, current), kNear);
    ShadowReceiverMeasurement invalid = measured;
    invalid.Valid = false;
    EXPECT_FLOAT_EQ(feature.Cascade0SliceStart(&invalid, kNear, 80.0f, current), kNear);
    for (const Renderer::ShadowProjection projection :
         {Renderer::ShadowProjection::Stable, Renderer::ShadowProjection::WorldTexel})
    {
        feature.SetShadowProjection(projection);
        EXPECT_FLOAT_EQ(feature.Cascade0SliceStart(&measured, kNear, 80.0f, current), kNear);
    }

    // Without a measurement the fit is the one the near-plane slice gives.
    ShadowMapRenderFeature a;
    Configure(a);
    ShadowMapRenderFeature b;
    Configure(b);
    const Rendering::CameraData cam = MakeCamera(pose);
    const CascadeFrameData withNull = a.ComputeCascades(cam, kNear, kFar, kLightDir, nullptr, 1, nullptr, nullptr);
    const CascadeFrameData withInvalid = b.ComputeCascades(cam, kNear, kFar, kLightDir, nullptr, 1, nullptr, &invalid);
    for (uint32_t c = 0; c < withNull.NumCascades; ++c)
        EXPECT_EQ(std::memcmp(withNull.LightVPRel[c].Data(), withInvalid.LightVPRel[c].Data(),
                              16 * sizeof(float)),
                  0)
            << "cascade " << c;
}

namespace
{

// Depth window cascade c is sampled over, as the shader selects it: its own
// range plus the previous cascade's blend band (shadow_sampling.glsl).
void CascadeDepthWindow(const CascadeFrameData& fd, uint32_t c, float& lo, float& hi)
{
    lo = 0.0f;
    if (c > 0)
        lo = fd.SplitDistances[c - 1] - ShadowMapRenderFeature::CascadeBlendBand(fd, c - 1);
    hi = c + 1 == fd.NumCascades ? kMaxShadowDistance : fd.SplitDistances[c];
}

// Every receiver the shader selects into cascade c projects inside its box
// with `reachTexels` of the shadow map to spare on every side, and inside its
// depth window.
void ExpectReceiversInside(const CascadeFrameData& fd, const std::vector<Receiver>& receivers,
                           float reachTexels, uint32_t resolution)
{
    for (uint32_t c = 0; c < fd.NumCascades; ++c)
    {
        float lo = 0.0f;
        float hi = 0.0f;
        CascadeDepthWindow(fd, c, lo, hi);
        const float limit = 1.0f - 2.0f * reachTexels / static_cast<float>(resolution);
        uint32_t checked = 0;
        uint32_t outside = 0;
        for (const Receiver& r : receivers)
        {
            if (r.ViewDepth < lo || r.ViewDepth > hi)
                continue;
            ++checked;
            const Vector4 clip = fd.LightVPRel[c].Transform(
                Vector4{r.Position.x, r.Position.y, r.Position.z, 1.0f});
            const float z = clip.z / clip.w;
            if (MaxLightNdc(fd, c, r.Position) > limit || z < 0.0f || z > 1.0f)
                ++outside;
        }
        EXPECT_GT(checked, 0u) << "cascade " << c << " serves no receiver at this pose";
        EXPECT_EQ(outside, 0u) << "cascade " << c << ": " << outside << " of " << checked
                               << " receivers outside the box";
    }
}

} // namespace

TEST(CascadeReceiverFit, EachCascadeBoxShrinksToTheReceiversItServes)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const std::vector<Receiver> receivers = CastReceivers(pose);
    const ShadowReceiverMeasurement measured = Measure(pose, receivers);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;

    ShadowMapRenderFeature fitted;
    Configure(fitted);
    fitted.SetFitFreezeEnabled(false);
    const CascadeFrameData fd = fitted.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
    ShadowMapRenderFeature sliced;
    Configure(sliced);
    sliced.SetFitFreezeEnabled(false);
    const CascadeFrameData slice = sliced.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1);

    for (uint32_t c = 0; c < fd.NumCascades; ++c)
    {
        EXPECT_LE(fd.OrthoHalfExtent[c], slice.OrthoHalfExtent[c]) << "cascade " << c;
        EXPECT_LE(fd.DepthSpan[c], slice.DepthSpan[c]) << "cascade " << c;
    }
    // The far cascades' slices reach under the ground and into the sky: most
    // of their boxes held nothing to receive.
    EXPECT_LT(fd.OrthoHalfExtent[3], 0.8f * slice.OrthoHalfExtent[3]);
    // 32 texels: the PCSS blocker search at 64 taps.
    ExpectReceiversInside(fd, receivers, 32.0f, fitted.GetConfig().Resolution);
}

TEST(CascadeReceiverFit, AnOrthographicCascadeBoxShrinksToTheReceiversItServes)
{
    // Through an orthographic window the rays are parallel: a ray's points
    // are its offset from the eye plus the forward times their depth, not the
    // offset scaled by the depth, which would swell every box back to its slice.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Lens orthographic{kFovYDeg, kAspect, 0.0f, 30.0f};
    const Rendering::CameraData cam = MakeCamera(pose, orthographic);
    const ShadowReceiverMeasurement measured =
        Measure(pose, CastReceivers(pose, orthographic), orthographic);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;

    ShadowMapRenderFeature fitted;
    Configure(fitted);
    fitted.SetFitFreezeEnabled(false);
    const CascadeFrameData fd = fitted.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
    ShadowMapRenderFeature sliced;
    Configure(sliced);
    sliced.SetFitFreezeEnabled(false);
    const CascadeFrameData slice = sliced.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1);
    for (uint32_t c = 0; c < fd.NumCascades; ++c)
        EXPECT_LE(fd.OrthoHalfExtent[c], slice.OrthoHalfExtent[c]) << "cascade " << c;
    EXPECT_LT(fd.OrthoHalfExtent[3], 0.8f * slice.OrthoHalfExtent[3]);
}

TEST(CascadeReceiverFit, BoxesHoldTheReceiversRevealedByCameraMotionSinceTheMeasurement)
{
    // The readback lands frames after the depth it measured: the camera has
    // since panned and turned. What the current camera sees must still fit.
    const Pose measuredPose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const ShadowReceiverMeasurement measured = Measure(measuredPose, CastReceivers(measuredPose));
    for (const float panMetres : {1.0f, 4.0f, 12.0f})
    {
        SCOPED_TRACE(::testing::Message() << "pan " << panMetres << " m");
        const float yaw = 1.5f * kPi / 180.0f;
        Pose pose = RtsPose(Vector3{panMetres, 0.0f, 20.0f + 0.5f * panMetres});
        pose.Forward = Vector3{pose.Forward.x * std::cos(yaw) + pose.Forward.z * std::sin(yaw),
                               pose.Forward.y,
                               pose.Forward.z * std::cos(yaw) - pose.Forward.x * std::sin(yaw)};
        const std::vector<Receiver> receivers = CastReceivers(pose);
        ShadowMapRenderFeature feature;
        Configure(feature);
        feature.SetFitFreezeEnabled(false);
        ShadowMapRenderFeature::SDSMBounds sdsm{};
        sdsm.nearDepth = measured.NearDepth;
        sdsm.farDepth = kMaxShadowDistance;
        sdsm.valid = true;
        const CascadeFrameData fd =
            feature.ComputeCascades(MakeCamera(pose), kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
        ExpectReceiversInside(fd, receivers, 32.0f, feature.GetConfig().Resolution);
    }
}

TEST(CascadeReceiverFit, AMeasurementUnderAnotherLightDirectionIsCarriedIntoTheCurrentLightSpace)
{
    // A moving sun: the measurement's bins are in the light basis of a few
    // frames ago.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const std::vector<Receiver> receivers = CastReceivers(pose);
    const ShadowReceiverMeasurement measured = Measure(pose, receivers);
    const float turn = 3.0f * kPi / 180.0f;
    const Vector3 currentLight = Vector3{kLightDir.x * std::cos(turn) - kLightDir.z * std::sin(turn),
                                         kLightDir.y,
                                         kLightDir.x * std::sin(turn) + kLightDir.z * std::cos(turn)}
                                     .Normalize();
    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(false);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;
    const CascadeFrameData fd =
        feature.ComputeCascades(MakeCamera(pose), kNear, kFar, currentLight, &sdsm, 1, nullptr, &measured);
    ExpectReceiversInside(fd, receivers, 32.0f, feature.GetConfig().Resolution);

    ShadowMapRenderFeature sliced;
    Configure(sliced);
    sliced.SetFitFreezeEnabled(false);
    const CascadeFrameData slice =
        sliced.ComputeCascades(MakeCamera(pose), kNear, kFar, currentLight, &sdsm, 1);
    EXPECT_LT(fd.OrthoHalfExtent[3], slice.OrthoHalfExtent[3])
        << "the carried measurement still narrows the box";
}

TEST(CascadeReceiverFit, ACascadeNoMeasuredRayReachesKeepsItsSliceBox)
{
    // A wall across the whole view 30 m ahead: every measured ray ends on it,
    // so nothing the measurement saw, surface or air, reaches the last
    // cascade past it, which keeps its slice box; the cascade the wall stands
    // in narrows to the wall and the air in front of it.
    constexpr float kWallDepth = 30.0f;
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    std::vector<Receiver> wall;
    for (uint32_t y = 0; y < kGridH; ++y)
    {
        for (uint32_t x = 0; x < kGridW; ++x)
        {
            const Vector3 dir = GridRay(pose, Lens{}, x, y);
            const float ndcX = (static_cast<float>(x) + 0.5f) / kGridW * 2.0f - 1.0f;
            wall.push_back(Receiver{pose.Position + dir * (kWallDepth / Vector3::Dot(dir, pose.Forward)), kWallDepth, ndcX});
        }
    }
    const ShadowReceiverMeasurement measured = Measure(pose, wall);
    ShadowMapRenderFeature fitted;
    Configure(fitted);
    fitted.SetFitFreezeEnabled(false);
    const CascadeFrameData fd =
        fitted.ComputeCascades(MakeCamera(pose), kNear, kFar, kLightDir, nullptr, 1, nullptr, &measured);
    ShadowMapRenderFeature sliced;
    Configure(sliced);
    sliced.SetFitFreezeEnabled(false);
    const CascadeFrameData slice = sliced.ComputeCascades(MakeCamera(pose), kNear, kFar, kLightDir, nullptr, 1);

    float lo = 0.0f;
    float hi = 0.0f;
    CascadeDepthWindow(fd, 3, lo, hi);
    ASSERT_GT(lo, kWallDepth) << "the last cascade must start past the wall";
    EXPECT_EQ(std::memcmp(fd.LightVPRel[3].Data(), slice.LightVPRel[3].Data(), 16 * sizeof(float)), 0);
    CascadeDepthWindow(fd, 2, lo, hi);
    ASSERT_TRUE(lo < kWallDepth && kWallDepth < hi) << "cascade 2 must hold the wall";
    EXPECT_LT(fd.OrthoHalfExtent[2], slice.OrthoHalfExtent[2]);
}

TEST(CascadeReceiverFit, ACascadeBoxHoldsTheReceiversInTheBlendBandBeforeIt)
{
    // A fragment in the blend band before a split also samples the next
    // cascade. On open ground the receivers just past the split sit beside
    // the band's in light space and would cover them anyway, so the band is
    // measured on the left of the screen and the cascade's own receivers on
    // the right. Only the band receivers in a depth bin wholly before the
    // split's bin count: the split's own bin brings the rest in regardless.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const std::vector<Receiver> all = CastReceivers(pose);
    const ShadowReceiverMeasurement full = Measure(pose, all);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = full.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;

    ShadowMapRenderFeature probe;
    Configure(probe);
    probe.SetFitFreezeEnabled(false);
    const CascadeFrameData splits = probe.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &full);
    const float binsPerLog =
        Renderer::ShadowReceiverBinsPerLogUnit(full.Measured.BinNear, full.Measured.BinFar);
    auto binOf = [&](float depth)
    { return static_cast<int>(std::log(std::max(depth, full.Measured.BinNear) / full.Measured.BinNear) * binsPerLog); };

    // The cascade whose band holds the most receivers in earlier bins.
    uint32_t c = 0;
    std::vector<Receiver> band;
    std::vector<Receiver> own;
    for (uint32_t candidate = 1; candidate < splits.NumCascades; ++candidate)
    {
        float lo = 0.0f;
        float hi = 0.0f;
        CascadeDepthWindow(splits, candidate, lo, hi);
        const float split = splits.SplitDistances[candidate - 1];
        std::vector<Receiver> candidateBand;
        std::vector<Receiver> candidateOwn;
        for (const Receiver& r : all)
        {
            if (r.ViewDepth >= lo && binOf(r.ViewDepth) < binOf(split) && r.ScreenX < -0.5f)
                candidateBand.push_back(r);
            else if (r.ViewDepth >= split && r.ViewDepth <= hi && r.ScreenX > 0.5f)
                candidateOwn.push_back(r);
        }
        if (candidateBand.size() > band.size() && !candidateOwn.empty())
        {
            c = candidate;
            band = std::move(candidateBand);
            own = std::move(candidateOwn);
        }
    }
    ASSERT_GT(c, 0u) << "no cascade's band reaches a bin before its split at this pose";
    SCOPED_TRACE(::testing::Message() << "cascade " << c << ", " << band.size() << " band receivers");

    auto outsideCascade = [&](const std::vector<Receiver>& measuredSet)
    {
        ShadowMapRenderFeature feature;
        Configure(feature);
        feature.SetFitFreezeEnabled(false);
        const ShadowReceiverMeasurement measured = Measure(pose, measuredSet);
        const CascadeFrameData fd = feature.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
        EXPECT_EQ(fd.SplitDistances[c - 1], splits.SplitDistances[c - 1]);
        uint32_t outside = 0;
        for (const Receiver& r : band)
            outside += MaxLightNdc(fd, c, r.Position) > 1.0f ? 1u : 0u;
        return outside;
    };
    // The test has teeth: a box fitted to the cascade's own receivers alone
    // leaves the band receivers out.
    std::vector<Receiver> both = own;
    both.insert(both.end(), band.begin(), band.end());
    EXPECT_GT(outsideCascade(own), 0u);
    EXPECT_EQ(outsideCascade(both), 0u);
}

namespace
{

// Fits the cascades to `receivers` seen from `pose` under `lightDir`, the splits on the measured depths up to
// `farDepth`, and expects every receiver in the blend band before each split inside the next cascade's box, across
// and in light depth: a lookup outside the box reads lit.
void ExpectBandReceiversInsideTheNextCascade(const Pose& pose, const std::vector<Receiver>& receivers,
                                             const Vector3& lightDir, float farDepth)
{
    const ShadowReceiverMeasurement measured = Measure(pose, receivers, {}, lightDir);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = farDepth;
    sdsm.valid = true;
    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(false);
    const CascadeFrameData fd =
        feature.ComputeCascades(MakeCamera(pose), kNear, kFar, lightDir, &sdsm, 1, nullptr, &measured);
    uint32_t checked = 0;
    for (uint32_t c = 1; c < fd.NumCascades; ++c)
    {
        float lo = 0.0f;
        float hi = 0.0f;
        CascadeDepthWindow(fd, c, lo, hi);
        uint32_t outside = 0;
        uint32_t inBand = 0;
        for (const Receiver& r : receivers)
        {
            if (r.ViewDepth < lo || r.ViewDepth >= fd.SplitDistances[c - 1])
                continue;
            ++inBand;
            const Vector4 clip = fd.LightVPRel[c].Transform(Vector4{r.Position.x, r.Position.y, r.Position.z, 1.0f});
            const float depth = clip.z / clip.w;
            outside += MaxLightNdc(fd, c, r.Position) > 1.0f || depth < 0.0f || depth > 1.0f ? 1u : 0u;
        }
        checked += inBand;
        EXPECT_EQ(outside, 0u) << "cascade " << c << ": " << outside << " of " << inBand
                               << " receivers of the band before it outside its box";
    }
    EXPECT_GT(checked, 0u) << "no receiver in a blend band at this layout";
}

} // namespace

TEST(CascadeReceiverFit, EachCascadeBoxHoldsTheBlendBandBeforeItAlsoWhenThatBandIsLongerThanItsSlice)
{
    // Ground 5 to 15 m ahead, lit by a low sun that faces the eye. The splits crowd into that depth, so cascade 0,
    // whose band is a fraction of its depth from the eye, has a band longer than cascade 1's slice overlap.
    const Pose pose{Vector3{0.0f, 1.5f, 0.0f}, Vector3{0.0f, 0.0f, 1.0f}};
    std::vector<Receiver> ground;
    for (float z = 5.0f; z <= 15.0f; z += 0.1f)
        for (float x = -2.0f; x <= 2.0f; x += 0.5f)
            ground.push_back(Receiver{Vector3{x, 0.0f, z}, z, 0.0f});
    ExpectBandReceiversInsideTheNextCascade(pose, ground, Vector3{0.0f, -0.3f, -1.0f}.Normalize(), 15.0f);

    // The strategy camera over the tower: the ground starts some 40 m from the eye.
    const Pose strategy = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    ExpectBandReceiversInsideTheNextCascade(strategy, CastReceivers(strategy), kLightDir, kMaxShadowDistance);
}

TEST(CascadeReceiverFit, TheCasterFootprintHoldsTheFiltersTexelReachAroundItsReceivers)
{
    // The caster cull keeps only the casters inside each cascade's footprint,
    // so the footprint must hold everything a lookup reads around a receiver:
    // the normal offset and penumbra ceiling in world units, and a reach in
    // texels of the cascade. 20 texels: a Poisson kernel at softness 13, or
    // the PCSS search's 2-texel floor past its cap with room to spare. The
    // receivers are the middle half of the screen, so the footprint is wide
    // enough (tens of metres) for the texel reach to exceed the world margin,
    // and the reach around them stays inside each cascade's slice.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    std::vector<Receiver> middle;
    for (const Receiver& r : CastReceivers(pose))
    {
        if (std::abs(r.ScreenX) < 0.5f)
            middle.push_back(r);
    }
    const ShadowReceiverMeasurement measured = Measure(pose, middle);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;

    // At 2048 texels, the 20-texel reach of the far cascades is more than the half-metre allowance.
    constexpr uint32_t kMarginResolution = 2048u;
    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetResolution(kMarginResolution);
    feature.SetFitFreezeEnabled(false);
    const CascadeFrameData fd = feature.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
    ShadowMapRenderFeature sliced;
    Configure(sliced);
    sliced.SetResolution(kMarginResolution);
    sliced.SetFitFreezeEnabled(false);
    const CascadeFrameData slice = sliced.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1);

    const Matrix4x4 toWorld = Transpose(ShadowMapRenderFeature::CascadeLightRotation(kLightDir));
    const Vector4 ax = toWorld.Transform(Vector4{1.0f, 0.0f, 0.0f, 0.0f});
    const Vector4 ay = toWorld.Transform(Vector4{0.0f, 1.0f, 0.0f, 0.0f});
    const Vector3 lateral[4] = {Vector3{ax.x, ax.y, ax.z}, Vector3{-ax.x, -ax.y, -ax.z},
                                Vector3{ay.x, ay.y, ay.z}, Vector3{-ay.x, -ay.y, -ay.z}};
    const float resolution = static_cast<float>(feature.GetConfig().Resolution);
    const float worldReach = std::max(feature.GetConfig().NormalBias, 0.0f) + feature.GetPcssMaxPenumbra();
    uint32_t marginDominated = 0;
    // Cascade 0 keeps its slice (Cascade0KeepsItsSliceFromTheNearestMeasuredReceiver).
    for (uint32_t c = 1; c < fd.NumCascades; ++c)
    {
        SCOPED_TRACE(::testing::Message() << "cascade " << c);
        ASSERT_TRUE(fd.CasterFootprintApplies[c]);
        const float texel = 2.0f * fd.OrthoHalfExtent[c] / resolution;
        const float reach = worldReach + 20.0f * texel;
        marginDominated += 20.0f * texel > 0.6f ? 1u : 0u;
        const Vector4& rect = fd.CasterFootprint[c];
        const float tolerance = 2.0f / resolution;
        float lo = 0.0f;
        float hi = 0.0f;
        CascadeDepthWindow(fd, c, lo, hi);
        uint32_t checked = 0;
        uint32_t outside = 0;
        for (const Receiver& r : middle)
        {
            if (r.ViewDepth < lo || r.ViewDepth > hi)
                continue;
            for (const Vector3& dir : lateral)
            {
                const Vector3 p = r.Position + dir * reach;
                // Inside the slice with room for its own rounding: the fit
                // never reaches past the slice.
                if (MaxLightNdc(slice, c, p) > 0.65f)
                    continue;
                ++checked;
                const Vector4 clip = fd.LightVP[c].Transform(Vector4{p.x, p.y, p.z, 1.0f});
                const float x = clip.x / clip.w;
                const float y = clip.y / clip.w;
                if (x < rect[0] - tolerance || y < rect[1] - tolerance || x > rect[2] + tolerance ||
                    y > rect[3] + tolerance)
                    ++outside;
            }
        }
        EXPECT_GT(checked, 0u);
        EXPECT_EQ(outside, 0u) << "of " << checked << " points within the reach of a receiver";
    }
    // The cascades where the texel reach exceeds the half-metre motion
    // allowance are the ones that show it.
    EXPECT_GT(marginDominated, 0u);
}

namespace
{

// The caster cull planes OnScheduleCulling builds for cascade c of `fd` with the freeze off.
void CasterCullPlanes(const CascadeFrameData& fd, uint32_t c, Vector4 planes[6])
{
    ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, /*outlineCulls=*/true, /*footprintCulls=*/true,
                                                           0.0f, planes);
}

} // namespace

TEST(CascadeReceiverFit, CastersAreCulledToTheReceiversEachCascadeServes)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const std::vector<Receiver> receivers = CastReceivers(pose);
    const ShadowReceiverMeasurement measured = Measure(pose, receivers);
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;

    ShadowMapRenderFeature fitted;
    Configure(fitted);
    fitted.SetFitFreezeEnabled(false);
    const CascadeFrameData fd = fitted.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
    ShadowMapRenderFeature sliced;
    Configure(sliced);
    sliced.SetFitFreezeEnabled(false);
    const CascadeFrameData slice = sliced.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1);

    for (uint32_t c = 0; c < fd.NumCascades; ++c)
    {
        SCOPED_TRACE(::testing::Message() << "cascade " << c);
        // Cascade 0 keeps its slice and its full set of casters.
        EXPECT_EQ(fd.CasterFootprintApplies[c], c > 0) << "a cascade fitted to receivers culls to them";
        Vector4 planes[6]{};
        CasterCullPlanes(fd, c, planes);

        // Every caster that can shadow a receiver the cascade serves sits in
        // that receiver's light column, at any height toward the light.
        float lo = 0.0f;
        float hi = 0.0f;
        CascadeDepthWindow(fd, c, lo, hi);
        uint32_t culledShadowing = 0;
        for (const Receiver& r : receivers)
        {
            if (r.ViewDepth < lo || r.ViewDepth > hi)
                continue;
            for (const float lift : {0.0f, 6.0f, 25.0f})
            {
                if (!Rendering::TestSphereFrustum(r.Position - kLightDir * lift, 0.25f, planes))
                    ++culledShadowing;
            }
        }
        EXPECT_EQ(culledShadowing, 0u);
    }

    // The slice's box reaches far under the ground; casters there shadow
    // nothing on screen. The slice planes keep them, the receiver planes do not.
    Vector4 receiverPlanes[6]{};
    Vector4 slicePlanes[6]{};
    CasterCullPlanes(fd, 3, receiverPlanes);
    CasterCullPlanes(slice, 3, slicePlanes);
    uint32_t keptBySlice = 0;
    uint32_t culledByReceivers = 0;
    for (float x = -200.0f; x <= 200.0f; x += 10.0f)
    {
        for (float z = -100.0f; z <= 300.0f; z += 10.0f)
        {
            const Vector3 buried{x, -40.0f, z};
            if (!Rendering::TestSphereFrustum(buried, 0.25f, slicePlanes))
                continue;
            ++keptBySlice;
            culledByReceivers += Rendering::TestSphereFrustum(buried, 0.25f, receiverPlanes) ? 0u : 1u;
        }
    }
    ASSERT_GT(keptBySlice, 0u);
    EXPECT_GT(culledByReceivers, keptBySlice / 2) << "of " << keptBySlice << " buried casters";
}

TEST(CascadeReceiverFit, Cascade0KeepsItsSliceFromTheNearestMeasuredReceiver)
{
    // Cascade 0 starts at the nearest measured surface but keeps the box of
    // that slice, plus the measured air in front of it: narrowed to the
    // surfaces, the smallest box would change its texel size with the lagging
    // measurement as the camera moves. Its fit is the same with the surface
    // bins as without them, the nearest depth and the rays alone.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const ShadowReceiverMeasurement measured = Measure(pose, CastReceivers(pose));
    ShadowReceiverMeasurement nearOnly = measured;
    nearOnly.Bins.fill(AABB::Empty());
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;
    ShadowMapRenderFeature binned;
    Configure(binned);
    binned.SetFitFreezeEnabled(false);
    const CascadeFrameData fd = binned.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
    ShadowMapRenderFeature unbinned;
    Configure(unbinned);
    unbinned.SetFitFreezeEnabled(false);
    const CascadeFrameData slice = unbinned.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &nearOnly);
    EXPECT_EQ(std::memcmp(fd.LightVPRel[0].Data(), slice.LightVPRel[0].Data(), 16 * sizeof(float)), 0);
    EXPECT_FALSE(fd.CasterFootprintApplies[0]);
    // The other cascades do narrow, against a fit with no measurement.
    ShadowMapRenderFeature unmeasured;
    Configure(unmeasured);
    unmeasured.SetFitFreezeEnabled(false);
    EXPECT_LT(fd.OrthoHalfExtent[3],
              unmeasured.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1).OrthoHalfExtent[3]);
}

TEST(CascadeReceiverFit, Cascade0OnTheSliceKeepsItsFullBox)
{
    // Without a measurement cascade 0 cannot tell where its receivers are.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    ShadowMapRenderFeature feature;
    Configure(feature);
    const CascadeFrameData fd = feature.ComputeCascades(MakeCamera(pose), kNear, kFar, kLightDir, nullptr, 1);
    EXPECT_FALSE(fd.CasterFootprintApplies[0]);
    for (uint32_t c = 1; c < fd.NumCascades; ++c)
        EXPECT_TRUE(fd.CasterFootprintApplies[c]) << "cascade " << c;
}

namespace
{

// Receivers the shader selects into some cascade of `fd` that project outside
// that cascade's box.
uint32_t CountReceiversOutside(const CascadeFrameData& fd, const std::vector<Receiver>& receivers)
{
    uint32_t outside = 0;
    for (uint32_t c = 0; c < fd.NumCascades; ++c)
    {
        float lo = 0.0f;
        float hi = 0.0f;
        CascadeDepthWindow(fd, c, lo, hi);
        for (const Receiver& r : receivers)
        {
            if (r.ViewDepth >= lo && r.ViewDepth <= hi && MaxLightNdc(fd, c, r.Position) > 1.0f)
                ++outside;
        }
    }
    return outside;
}

} // namespace

TEST(CascadeReceiverFit, AMeasurementThroughAnotherWindowBoundsNoReceiver)
{
    // A wider field of view or a resized viewport, at the same pose, reveals
    // receivers past the measured frustum's edges: at the pitched camera the
    // top edge reaches tens of metres further over the ground, nowhere near a
    // measured receiver. Until a measurement through the new window lands,
    // the cascades fit their slices, as with no measurement.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const ShadowReceiverMeasurement measured = Measure(pose, CastReceivers(pose));
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;
    for (const Lens& lens : {Lens{53.0f, kAspect, 0.0f}, Lens{kFovYDeg, 16.0f / 9.0f, 0.0f}})
    {
        SCOPED_TRACE(::testing::Message() << "field of view " << lens.FovYDeg << ", aspect " << lens.Aspect);
        const Rendering::CameraData cam = MakeCamera(pose, lens);
        const std::vector<Receiver> receivers = CastReceivers(pose, lens);
        auto fit = [&](const ShadowReceiverMeasurement* m)
        {
            ShadowMapRenderFeature feature;
            Configure(feature);
            feature.SetFitFreezeEnabled(false);
            return feature.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, m);
        };
        const CascadeFrameData fd = fit(&measured);
        const CascadeFrameData slice = fit(nullptr);
        for (uint32_t c = 0; c < fd.NumCascades; ++c)
            EXPECT_EQ(std::memcmp(fd.LightVPRel[c].Data(), slice.LightVPRel[c].Data(), 16 * sizeof(float)), 0)
                << "cascade " << c;
        EXPECT_EQ(CountReceiversOutside(fd, receivers), 0u);

        // The test has teeth: the same surface bins, taken as if measured
        // through this window, leave the revealed receivers out. Without the
        // rays: the air they would add can hold the revealed receivers by
        // chance, which is no measurement of them either.
        ShadowReceiverMeasurement sameWindow = measured;
        sameWindow.Rays.fill(AABB::Empty());
        const ShadowReceiverMeasurement::Context now = CameraContext(pose, lens);
        sameWindow.Measured.WindowHalfX = now.WindowHalfX;
        sameWindow.Measured.WindowHalfY = now.WindowHalfY;
        EXPECT_GT(CountReceiversOutside(fit(&sameWindow), receivers), 0u);
    }
}

TEST(CascadeReceiverFit, TheWindowCheckSeesTheFieldOfViewAspectOrthographicSizeAndProjectionKind)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const ShadowReceiverMeasurement::Context base = CameraContext(pose);
    // Moving, turning and rolling keep the window; the motion bound covers them.
    EXPECT_TRUE(Renderer::ShadowReceiverSameWindow(
        base, CameraContext(Pose{pose.Position + Vector3{3.0f, 0.0f, 1.0f}, pose.Forward})));
    EXPECT_TRUE(Renderer::ShadowReceiverSameWindow(base, CameraContext(pose, Lens{kFovYDeg, kAspect, 8.0f})));
    EXPECT_FALSE(Renderer::ShadowReceiverSameWindow(base, CameraContext(pose, Lens{46.0f, kAspect, 0.0f})));
    EXPECT_FALSE(
        Renderer::ShadowReceiverSameWindow(base, CameraContext(pose, Lens{kFovYDeg, 16.0f / 9.0f, 0.0f})));

    auto orthographic = [&](float halfHeight)
    {
        Rendering::CameraData cam = MakeCamera(pose);
        const Matrix4x4 proj = MakeOrthographicLH_ZO_ReverseZ(-halfHeight * kAspect, halfHeight * kAspect,
                                                              -halfHeight, halfHeight, kNear, kFar);
        cam.proj = proj;
        ShadowReceiverMeasurement::Context c{};
        Renderer::SetShadowReceiverCamera(cam, true, c);
        return c;
    };
    EXPECT_TRUE(Renderer::ShadowReceiverSameWindow(orthographic(30.0f), orthographic(30.0f)));
    EXPECT_FALSE(Renderer::ShadowReceiverSameWindow(orthographic(30.0f), orthographic(32.0f)));
    ShadowReceiverMeasurement::Context orthographicBase = orthographic(30.0f);
    orthographicBase.WindowHalfX = base.WindowHalfX;
    orthographicBase.WindowHalfY = base.WindowHalfY;
    EXPECT_FALSE(Renderer::ShadowReceiverSameWindow(base, orthographicBase))
        << "the same half-extents mean different windows per unit depth and in world units";
}

TEST(CascadeReceiverFit, BoxesHoldTheReceiversRevealedByCameraRollSinceTheMeasurement)
{
    // A roll about the view axis leaves the forward where it was and swings
    // the window's corners through the ray length times the roll.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const ShadowReceiverMeasurement measured = Measure(pose, CastReceivers(pose));
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;
    for (const float rollDeg : {3.0f, 8.0f})
    {
        SCOPED_TRACE(::testing::Message() << "roll " << rollDeg << " degrees");
        const Lens rolled{kFovYDeg, kAspect, rollDeg};
        ShadowMapRenderFeature feature;
        Configure(feature);
        feature.SetFitFreezeEnabled(false);
        const CascadeFrameData fd =
            feature.ComputeCascades(MakeCamera(pose, rolled), kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
        ExpectReceiversInside(fd, CastReceivers(pose, rolled), 32.0f, feature.GetConfig().Resolution);
    }
}

TEST(CascadeReceiverFit, EveryCascadeCullsCastersWithinAReceiversReachOfItsSliceEdge)
{
    // Receivers can stand on a cascade's slice box edge, and their lookups
    // read past it. A cascade that keeps its slice box (nothing measured, or
    // the Stable projection) culls its casters to that box widened by the
    // reach; one narrowed to measured receivers culls them to those receivers
    // widened by the reach, not clipped to the slice. The sun stands in the
    // vertical plane of the screen's lower-left corner ray, so every point on
    // that ray (a wall or a unit can stand there) lies on the slice box's edge
    // in light space. The reader outline of each cascade keeps those casters too.
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const Vector3 up = LensUp(pose, Lens{});
    const Vector3 right = Vector3::Cross(up, pose.Forward).Normalize();
    const float tanHalfY = std::tan(kFovYDeg * 0.5f * kPi / 180.0f);
    const float tanHalfX = tanHalfY * kAspect;
    const Vector3 lowerLeft = pose.Forward - right * tanHalfX - up * tanHalfY;
    const Vector3 lightDir =
        (Vector3{lowerLeft.x, 0.0f, lowerLeft.z}.Normalize() * 0.6f + Vector3{0.0f, -0.8f, 0.0f}).Normalize();
    const Matrix4x4 toWorld = Transpose(ShadowMapRenderFeature::CascadeLightRotation(lightDir));
    const Vector4 ax = toWorld.Transform(Vector4{1.0f, 0.0f, 0.0f, 0.0f});
    const Vector4 ay = toWorld.Transform(Vector4{0.0f, 1.0f, 0.0f, 0.0f});
    const Vector3 lateral[4] = {Vector3{ax.x, ax.y, ax.z}, Vector3{-ax.x, -ax.y, -ax.z},
                                Vector3{ay.x, ay.y, ay.z}, Vector3{-ay.x, -ay.y, -ay.z}};

    // The measured arm sees the ground and points all along the corner ray.
    std::vector<Receiver> seen = CastReceivers(pose);
    for (int i = 1; i < 64; ++i)
    {
        const float depth = kMaxShadowDistance * static_cast<float>(i) / 64.0f;
        seen.push_back(Receiver{pose.Position + lowerLeft * depth, depth, -1.0f});
    }
    const ShadowReceiverMeasurement measured = Measure(pose, seen, Lens{}, lightDir);

    struct Arm
    {
        Renderer::ShadowProjection Projection;
        const ShadowReceiverMeasurement* Measured;
    };
    for (const Arm arm : {Arm{Renderer::ShadowProjection::Close, &measured},
                          Arm{Renderer::ShadowProjection::Close, nullptr},
                          Arm{Renderer::ShadowProjection::Stable, nullptr}})
    {
        SCOPED_TRACE(::testing::Message() << "projection " << static_cast<int>(arm.Projection)
                                          << (arm.Measured ? ", measured" : ", nothing measured"));
        ShadowMapRenderFeature feature;
        Configure(feature);
        feature.SetShadowProjection(arm.Projection);
        feature.SetFitFreezeEnabled(false);
        const CascadeFrameData fd =
            feature.ComputeCascades(cam, kNear, kFar, lightDir, nullptr, 1, nullptr, arm.Measured);
        const float resolution = static_cast<float>(feature.GetConfig().Resolution);
        const float worldReach = std::max(feature.GetConfig().NormalBias, 0.0f) + feature.GetPcssMaxPenumbra();
        for (uint32_t c = 1; c < fd.NumCascades; ++c)
        {
            SCOPED_TRACE(::testing::Message() << "cascade " << c);
            ASSERT_TRUE(fd.CasterFootprintApplies[c]);
            const float reach = worldReach + 20.0f * 2.0f * fd.OrthoHalfExtent[c] / resolution;
            const Vector4& rect = fd.CasterFootprint[c];
            const float tolerance = 2.0f / resolution;
            Vector4 outlinePlanes[6]{};
            ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, true, true, 0.0f, outlinePlanes);
            uint32_t outside = 0;
            uint32_t culledByOutline = 0;
            // The cascade's own depth range along the corner ray.
            const float lo = fd.SplitDistances[c - 1];
            const float hi = c + 1 == fd.NumCascades ? kMaxShadowDistance : fd.SplitDistances[c];
            for (int step = 0; step <= 8; ++step)
            {
                const float depth = lo + (hi - lo) * static_cast<float>(step) / 8.0f;
                const Vector3 receiver = pose.Position + lowerLeft * depth;
                for (const Vector3& dir : lateral)
                {
                    const Vector3 p = receiver + dir * reach;
                    const Vector4 clip = fd.LightVP[c].Transform(Vector4{p.x, p.y, p.z, 1.0f});
                    const float x = clip.x / clip.w;
                    const float y = clip.y / clip.w;
                    if (x < rect[0] - tolerance || y < rect[1] - tolerance || x > rect[2] + tolerance ||
                        y > rect[3] + tolerance)
                        ++outside;
                    if (!Rendering::TestSphereFrustum(p, tolerance * fd.OrthoHalfExtent[c], outlinePlanes))
                        ++culledByOutline;
                }
            }
            EXPECT_EQ(outside, 0u) << "of 36 points within the reach of a receiver on the corner ray";
            EXPECT_EQ(culledByOutline, 0u) << "of 36 points within the reach of a receiver on the corner ray";
        }
    }
}

namespace
{

// A point a cascade lookup samples off the depth buffer: the air in front of
// the visible surfaces, where volumetric fog's froxels and transparent
// surfaces look the shadow up.
struct AirPoint
{
    Vector3 Position;
    float ViewDepth = 0.0f;
};

// Points every `spacing` metres along every other grid ray, from the near
// plane to the ray's first surface or, through the sky, to the shadow distance.
std::vector<AirPoint> CastAir(const Pose& pose, const Lens& lens = {}, float spacing = 2.0f)
{
    std::vector<AirPoint> out;
    for (uint32_t y = 0; y < kGridH; y += 2)
    {
        for (uint32_t x = 0; x < kGridW; x += 2)
        {
            const Vector3 origin = GridOrigin(pose, lens, x, y);
            const Vector3 dir = GridRay(pose, lens, x, y);
            const float perDepth = 1.0f / Vector3::Dot(dir, pose.Forward);
            const float end = std::min(FirstSurfaceDistance(origin, dir), kMaxShadowDistance * perDepth);
            for (float t = kNear * perDepth; t < end; t += spacing)
                out.push_back(AirPoint{origin + dir * t, t / perDepth});
        }
    }
    return out;
}

// True when `p` lies inside cascade c's box and depth range: a lookup there
// reads the map; outside it reads lit.
bool CascadeHolds(const CascadeFrameData& fd, uint32_t c, const Vector3& p)
{
    const Vector4 clip = fd.LightVPRel[c].Transform(Vector4{p.x, p.y, p.z, 1.0f});
    const float z = clip.z / clip.w;
    return MaxLightNdc(fd, c, p) <= 1.0f && z >= 0.0f && z <= 1.0f;
}

// Air points the shader selects into a cascade (its depth window, the blend
// band before it included) that the cascade does not hold; `checked` counts
// the selections.
uint32_t CountAirOutside(const CascadeFrameData& fd, const std::vector<AirPoint>& air, uint32_t& checked)
{
    checked = 0;
    uint32_t outside = 0;
    for (uint32_t c = 0; c < fd.NumCascades; ++c)
    {
        float lo = 0.0f;
        float hi = 0.0f;
        CascadeDepthWindow(fd, c, lo, hi);
        for (const AirPoint& a : air)
        {
            if (a.ViewDepth < lo || a.ViewDepth > hi)
                continue;
            ++checked;
            outside += CascadeHolds(fd, c, a.Position) ? 0u : 1u;
        }
    }
    return outside;
}

} // namespace

TEST(CascadeReceiverFit, BoxesHoldTheAirInFrontOfTheReceivers)
{
    // Volumetric fog and transparent surfaces look the cascades up in the air
    // in front of the depth buffer, the sun glare at the eye, and a lookup
    // outside its cascade's box reads lit. At the strategy camera and at eye
    // level, the camera a first- or third-person game uses, under the test's
    // sun and a low sun ahead of and behind the camera; after the camera
    // walked and turned since the measurement; and through an orthographic
    // window, where the rays are parallel: at the strategy camera, and from a
    // shallow boom whose upper rows reach ground past the shadow distance, so
    // their air runs out to it with no surface to bound it.
    const Vector3 lowAhead = Vector3{0.15f, -0.25f, -0.95f}.Normalize();
    const Vector3 lowBehind = Vector3{0.15f, -0.25f, 0.95f}.Normalize();
    const Pose rts = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Pose eye{Vector3{0.0f, 1.7f, -10.0f}, Vector3{0.0f, 0.0f, 1.0f}};
    const float turn = 3.0f * kPi / 180.0f;
    const Pose walked{Vector3{0.3f, 1.7f, -9.0f}, Vector3{std::sin(turn), 0.0f, std::cos(turn)}};
    const Lens orthographic{kFovYDeg, kAspect, 0.0f, 30.0f};
    const Pose shallow = RtsPose(Vector3{0.0f, 0.0f, 20.0f}, 200.0f, 10.0f);
    const Lens shallowOrthographic{kFovYDeg, kAspect, 0.0f, 20.0f};
    struct Case
    {
        const char* Name;
        Pose Measured;
        Pose View;
        Vector3 Light;
        Lens ViewLens{};
    };
    for (const Case& test :
         {Case{"strategy, test sun", rts, rts, kLightDir}, Case{"strategy, low sun ahead", rts, rts, lowAhead},
          Case{"eye level, test sun", eye, eye, kLightDir}, Case{"eye level, low sun ahead", eye, eye, lowAhead},
          Case{"eye level, low sun behind", eye, eye, lowBehind},
          Case{"eye level, low sun ahead, walked and turned", eye, walked, lowAhead},
          Case{"strategy, orthographic, test sun", rts, rts, kLightDir, orthographic},
          Case{"strategy, orthographic, low sun ahead", rts, rts, lowAhead, orthographic},
          Case{"shallow, orthographic, test sun", shallow, shallow, kLightDir, shallowOrthographic}})
    {
        SCOPED_TRACE(test.Name);
        const ShadowReceiverMeasurement measured =
            Measure(test.Measured, CastReceivers(test.Measured, test.ViewLens), test.ViewLens, test.Light);
        ShadowMapRenderFeature::SDSMBounds sdsm{};
        sdsm.nearDepth = measured.NearDepth;
        sdsm.farDepth = kMaxShadowDistance;
        sdsm.valid = true;
        ShadowMapRenderFeature feature;
        Configure(feature);
        feature.SetFitFreezeEnabled(false);
        const CascadeFrameData fd = feature.ComputeCascades(MakeCamera(test.View, test.ViewLens), kNear, kFar,
                                                            test.Light, &sdsm, 1, nullptr, &measured);
        uint32_t checked = 0;
        const uint32_t outside = CountAirOutside(fd, CastAir(test.View, test.ViewLens), checked);
        ASSERT_GT(checked, 0u);
        EXPECT_EQ(outside, 0u) << outside << " of " << checked << " air lookups outside their cascade";
        bool eyeHeld = false;
        for (uint32_t c = 0; c < fd.NumCascades; ++c)
            eyeHeld = eyeHeld || CascadeHolds(fd, c, test.View.Position);
        EXPECT_TRUE(eyeHeld) << "no cascade holds the eye";
    }
}

namespace
{

// How far a frozen caster footprint side may lie from the fresh one, in light
// NDC (a fraction of the half extent): kFreezeFootprintDriftFraction.
constexpr float kFootprintDriftBand = 0.10f;

// For each offset, a copy of every receiver moved that many metres along the
// light-space y axis, at the same view depth.
std::vector<Receiver> AlongLightY(const std::vector<Receiver>& receivers, std::initializer_list<float> offsets)
{
    const Vector4 axis = Transpose(ShadowMapRenderFeature::CascadeLightRotation(kLightDir))
                             .Transform(Vector4{0.0f, 1.0f, 0.0f, 0.0f});
    std::vector<Receiver> moved;
    for (const float offset : offsets)
    {
        for (const Receiver& r : receivers)
            moved.push_back(Receiver{r.Position + Vector3{axis.x, axis.y, axis.z} * offset, r.ViewDepth, r.ScreenX});
    }
    return moved;
}

CascadeFrameData FitToMeasurement(ShadowMapRenderFeature& feature, const Rendering::CameraData& cam,
                                  const ShadowReceiverMeasurement& measured)
{
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = measured.NearDepth;
    sdsm.farDepth = kMaxShadowDistance;
    sdsm.valid = true;
    return feature.ComputeCascades(cam, kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);
}

// Metres the served caster footprint of cascade c spans along light-space
// axis 0 (x) or 1 (y).
float FootprintSpan(const CascadeFrameData& fd, uint32_t c, uint32_t axis)
{
    return (fd.CasterFootprint[c][axis + 2] - fd.CasterFootprint[c][axis]) * fd.OrthoHalfExtent[c];
}

// Receivers cascade c serves whose light column lies outside its served
// caster footprint: the cull would drop their casters.
uint32_t ReceiversOutsideFootprint(const CascadeFrameData& fd, uint32_t c, const std::vector<Receiver>& receivers,
                                   uint32_t resolution)
{
    float lo = 0.0f;
    float hi = 0.0f;
    CascadeDepthWindow(fd, c, lo, hi);
    const Vector4& rect = fd.CasterFootprint[c];
    const float tolerance = 2.0f / static_cast<float>(resolution);
    uint32_t outside = 0;
    for (const Receiver& r : receivers)
    {
        if (r.ViewDepth < lo || r.ViewDepth > hi)
            continue;
        const Vector4 clip = fd.LightVP[c].Transform(Vector4{r.Position.x, r.Position.y, r.Position.z, 1.0f});
        const float x = clip.x / clip.w;
        const float y = clip.y / clip.w;
        if (x < rect[0] - tolerance || y < rect[1] - tolerance || x > rect[2] + tolerance ||
            y > rect[3] + tolerance)
            ++outside;
    }
    return outside;
}

} // namespace

// The first measurement after a scene appears can hold receivers that the
// settled view does not show. The frozen fit must drop their casters when the
// receivers shrink and add casters when they grow, also along the shorter
// side of the footprint, where the extent does not change.
TEST(CascadeReceiverFit, AFrozenFitFollowsItsCasterFootprintWhenTheReceiversShrinkOrGrow)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    constexpr float kWidening = 16.0f;
    const std::vector<Receiver> settledReceivers = CastReceivers(pose);
    const std::vector<Receiver> wideReceivers = AlongLightY(settledReceivers, {-kWidening, 0.0f, kWidening});
    const ShadowReceiverMeasurement settled = Measure(pose, settledReceivers);
    const ShadowReceiverMeasurement wide = Measure(pose, wideReceivers);

    // Without the freeze each fit culls to this frame's footprint.
    ShadowMapRenderFeature live;
    Configure(live);
    live.SetFitFreezeEnabled(false);
    const CascadeFrameData settledLive = FitToMeasurement(live, cam, settled);
    const CascadeFrameData wideLive = FitToMeasurement(live, cam, wide);

    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(true);
    const uint32_t resolution = feature.GetConfig().Resolution;
    const CascadeFrameData wideFirst = FitToMeasurement(feature, cam, wide);
    CascadeFrameData shrunk{};
    for (uint32_t f = 0; f < 3; ++f)
        shrunk = FitToMeasurement(feature, cam, settled);
    const CascadeFrameData grown = FitToMeasurement(feature, cam, wide);

    for (uint32_t c = 1; c < shrunk.NumCascades; ++c)
    {
        SCOPED_TRACE(::testing::Message() << "cascade " << c);
        ASSERT_TRUE(shrunk.CasterFootprintApplies[c]);
        const float halfExtent = wideFirst.OrthoHalfExtent[c];
        ASSERT_GT(FootprintSpan(wideLive, c, 1) - FootprintSpan(settledLive, c, 1),
                  2.0f * kFootprintDriftBand * halfExtent)
            << "the wide receivers must lie past the drift band on both sides";
        // The extent holds, so only the footprint test can refit this cascade.
        EXPECT_EQ(shrunk.OrthoHalfExtent[c], halfExtent);
        const float tolerance = 1e-3f * halfExtent;
        for (uint32_t axis = 0; axis < 2; ++axis)
        {
            EXPECT_NEAR(FootprintSpan(shrunk, c, axis), FootprintSpan(settledLive, c, axis), tolerance)
                << "axis " << axis << " after the receivers shrank";
            EXPECT_NEAR(FootprintSpan(grown, c, axis), FootprintSpan(wideLive, c, axis), tolerance)
                << "axis " << axis << " after the receivers grew";
        }
        EXPECT_EQ(ReceiversOutsideFootprint(shrunk, c, settledReceivers, resolution), 0u);
        EXPECT_EQ(ReceiversOutsideFootprint(grown, c, wideReceivers, resolution), 0u);
    }
}

// A refit redraws the whole cascade. Receivers that widen or move by less than
// the drift band keep the frozen fit and its footprint on every frame.
TEST(CascadeReceiverFit, AFrozenFitHoldsWhileItsReceiversBreatheInsideTheDriftBand)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const std::vector<Receiver> settledReceivers = CastReceivers(pose);
    const ShadowReceiverMeasurement settled = Measure(pose, settledReceivers);

    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(true);
    const CascadeFrameData first = FitToMeasurement(feature, cam, settled);
    float smallestHalfExtent = std::numeric_limits<float>::max();
    for (uint32_t c = 1; c < first.NumCascades; ++c)
        smallestHalfExtent = std::min(smallestHalfExtent, first.OrthoHalfExtent[c]);
    const float step = 0.5f * kFootprintDriftBand * smallestHalfExtent;
    const ShadowReceiverMeasurement breaths[] = {
        Measure(pose, AlongLightY(settledReceivers, {-step, 0.0f, step})),
        Measure(pose, AlongLightY(settledReceivers, {step})),
        Measure(pose, AlongLightY(settledReceivers, {-step})),
        settled,
    };

    for (uint32_t f = 0; f < 40; ++f)
    {
        const CascadeFrameData fd = FitToMeasurement(feature, cam, breaths[f % 4]);
        for (uint32_t c = 1; c < fd.NumCascades; ++c)
        {
            EXPECT_EQ(0, std::memcmp(fd.LightVP[c].Data(), first.LightVP[c].Data(), 16 * sizeof(float)))
                << "cascade " << c << " refits at frame " << f;
            EXPECT_EQ(0, std::memcmp(&fd.CasterFootprint[c], &first.CasterFootprint[c], sizeof(Vector4)))
                << "cascade " << c << " changes its footprint at frame " << f;
        }
    }
}

// Receivers that leave along light-space x, the longer side of the footprint,
// also drop their casters from a frozen fit.
TEST(CascadeReceiverFit, AFrozenFitDropsTheCastersOfReceiversThatLeaveAlongLightX)
{
    const Pose pose = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Rendering::CameraData cam = MakeCamera(pose);
    const std::vector<Receiver> settledReceivers = CastReceivers(pose);
    const ShadowReceiverMeasurement settled = Measure(pose, settledReceivers);
    ShadowMapRenderFeature live;
    Configure(live);
    live.SetFitFreezeEnabled(false);
    const CascadeFrameData settledLive = FitToMeasurement(live, cam, settled);
    const Vector4 axis = Transpose(ShadowMapRenderFeature::CascadeLightRotation(kLightDir))
                             .Transform(Vector4{1.0f, 0.0f, 0.0f, 0.0f});
    for (uint32_t c = 1; c < settledLive.NumCascades; ++c)
    {
        SCOPED_TRACE(::testing::Message() << "cascade " << c);
        // Half a band past the drift band: the extent grows by one snap band at most.
        const float shift = 1.5f * kFootprintDriftBand * settledLive.OrthoHalfExtent[c];
        std::vector<Receiver> wideReceivers = settledReceivers;
        for (const Receiver& r : settledReceivers)
            wideReceivers.push_back(Receiver{r.Position + Vector3{axis.x, axis.y, axis.z} * shift, r.ViewDepth, r.ScreenX});
        ShadowMapRenderFeature feature;
        Configure(feature);
        feature.SetFitFreezeEnabled(true);
        const CascadeFrameData wideFirst = FitToMeasurement(feature, cam, Measure(pose, wideReceivers));
        ASSERT_GT(FootprintSpan(wideFirst, c, 0) - FootprintSpan(settledLive, c, 0),
                  kFootprintDriftBand * wideFirst.OrthoHalfExtent[c]);
        const CascadeFrameData shrunk = FitToMeasurement(feature, cam, settled);
        EXPECT_NEAR(FootprintSpan(shrunk, c, 0), FootprintSpan(settledLive, c, 0), 1e-3f * settledLive.OrthoHalfExtent[c]);
    }
}

namespace
{

// A flight camera 250 m above the ground, pitched 45 degrees down: the nearest
// visible ground lies about 250 m away, past the shadow distance.
Pose HighPose()
{
    const float pitch = 45.0f * kPi / 180.0f;
    return Pose{Vector3{0.0f, 250.0f, -100.0f}, Vector3{0.0f, -std::sin(pitch), std::cos(pitch)}};
}

// The SDSM bounds the reduce gives for `receivers`: their nearest and farthest view depth.
ShadowMapRenderFeature::SDSMBounds BoundsOf(const std::vector<Receiver>& receivers)
{
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = std::numeric_limits<float>::max();
    for (const Receiver& r : receivers)
    {
        sdsm.nearDepth = std::min(sdsm.nearDepth, r.ViewDepth);
        sdsm.farDepth = std::max(sdsm.farDepth, r.ViewDepth);
    }
    sdsm.valid = !receivers.empty();
    return sdsm;
}

} // namespace

TEST(CascadeReceiverFit, AViewWithNoSurfaceInsideTheShadowDistanceDrawsEachCasterInOneCascade)
{
    // Every surface of the high view lies past the shadow distance and takes the
    // faded term, so no surface reads a cascade. Only the air in front of the
    // camera and the eye do, up to the shadow distance. One cascade over that
    // range serves them, no larger than the range, and draws each caster once.
    const Pose high = HighPose();
    const std::vector<Receiver> receivers = CastReceivers(high);
    const ShadowReceiverMeasurement measured = Measure(high, receivers);
    ASSERT_GT(measured.NearDepth, kMaxShadowDistance) << "the pose must see no surface inside the shadow distance";
    const ShadowMapRenderFeature::SDSMBounds sdsm = BoundsOf(receivers);
    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(false);
    const CascadeFrameData fd =
        feature.ComputeCascades(MakeCamera(high), kNear, kFar, kLightDir, &sdsm, 1, nullptr, &measured);

    EXPECT_EQ(fd.NumCascades, 1u);
    EXPECT_FLOAT_EQ(fd.SplitDistances[0], kMaxShadowDistance);
    const float tanHalfY = std::tan(kFovYDeg * 0.5f * kPi / 180.0f);
    const float rangeRadius =
        ShadowMapRenderFeature::SliceBoundingSphereRadius(kNear, kMaxShadowDistance, tanHalfY, kAspect);
    for (uint32_t c = 0; c < fd.NumCascades; ++c)
    {
        EXPECT_LE(fd.OrthoHalfExtent[c], 1.25f * rangeRadius)
            << "cascade " << c << " ends at " << fd.SplitDistances[c] << " m";
    }

    // A forest on the ground under the view: how many cascades draw each tree.
    std::vector<std::array<Vector4, 6>> planes(fd.NumCascades);
    for (uint32_t c = 0; c < fd.NumCascades; ++c)
        CasterCullPlanes(fd, c, planes[c].data());
    uint32_t records = 0;
    uint32_t drawnMoreThanOnce = 0;
    for (float x = -400.0f; x <= 400.0f; x += 10.0f)
    {
        for (float z = -100.0f; z <= 600.0f; z += 10.0f)
        {
            uint32_t drawn = 0;
            for (const std::array<Vector4, 6>& cascadePlanes : planes)
                drawn += Rendering::TestSphereFrustum(Vector3{x, 8.0f, z}, 9.0f, cascadePlanes.data()) ? 1u : 0u;
            records += drawn;
            drawnMoreThanOnce += drawn > 1u ? 1u : 0u;
        }
    }
    EXPECT_EQ(drawnMoreThanOnce, 0u) << records << " caster records over " << fd.NumCascades << " cascades";
}

TEST(CascadeReceiverFit, WithNoSurfaceInsideTheShadowDistanceTheCascadeHoldsTheAirTheEyeAndTheirCasters)
{
    // Volumetric fog, transparent surfaces, particles and water spray look the
    // cascade up in the air in front of the camera, and the sun glare at the
    // eye. A caster outside the view can shade them. A surface that comes into
    // the range before the next measurement lands in that air too, so it has
    // its cascade in the first frame. Also after the camera descended and
    // turned since the measurement, and under a low sun.
    const Pose high = HighPose();
    const float turn = 3.0f * kPi / 180.0f;
    const Pose descended{high.Position + Vector3{4.0f, -20.0f, 6.0f},
                         Vector3{std::sin(turn), high.Forward.y, high.Forward.z}.Normalize()};
    const Vector3 lowAhead = Vector3{0.15f, -0.25f, -0.95f}.Normalize();
    struct Case
    {
        const char* Name;
        Pose View;
        Vector3 Light;
    };
    for (const Case& test : {Case{"still, test sun", high, kLightDir}, Case{"still, low sun ahead", high, lowAhead},
                             Case{"descended and turned, test sun", descended, kLightDir}})
    {
        SCOPED_TRACE(test.Name);
        const std::vector<Receiver> receivers = CastReceivers(high);
        const ShadowReceiverMeasurement measured = Measure(high, receivers, {}, test.Light);
        const ShadowMapRenderFeature::SDSMBounds sdsm = BoundsOf(receivers);
        ShadowMapRenderFeature feature;
        Configure(feature);
        feature.SetFitFreezeEnabled(false);
        const CascadeFrameData fd =
            feature.ComputeCascades(MakeCamera(test.View), kNear, kFar, test.Light, &sdsm, 1, nullptr, &measured);
        ASSERT_GE(fd.NumCascades, 1u);

        const std::vector<AirPoint> air = CastAir(test.View);
        uint32_t checked = 0;
        const uint32_t outside = CountAirOutside(fd, air, checked);
        ASSERT_GT(checked, 0u);
        EXPECT_EQ(outside, 0u) << outside << " of " << checked << " air lookups outside their cascade";
        EXPECT_TRUE(CascadeHolds(fd, 0, test.View.Position)) << "cascade 0 does not hold the eye";

        Vector4 planes[6]{};
        CasterCullPlanes(fd, 0, planes);
        uint32_t culledShadowing = 0;
        for (size_t i = 0; i < air.size(); i += 7)
        {
            if (air[i].ViewDepth >= fd.SplitDistances[0])
                continue;
            for (const float lift : {0.0f, 30.0f, 120.0f})
                culledShadowing += Rendering::TestSphereFrustum(air[i].Position - test.Light * lift, 0.25f, planes) ? 0u : 1u;
        }
        EXPECT_EQ(culledShadowing, 0u) << "casters that shade the air in front of the camera are culled";
    }
}

namespace
{

// The grid of a stabilized SDSM depth between 128 m and 256 m (ResolveSDSMBounds): the measured nearest depth near the
// 150 m shadow distance moves in steps of this size.
constexpr float kSdsmDepthStep = 0.125f;

// One frame of the view's fit, as RefitView runs it: the fit from the newest SDSM bounds, then the cached frame data
// that the view's next fit reads. Returns the cascade count of the frame.
uint32_t FitViewFrame(ShadowMapRenderFeature& feature, Rendering::ViewId view, float nearDepth)
{
    ShadowMapRenderFeature::SDSMBounds sdsm{};
    sdsm.nearDepth = nearDepth;
    sdsm.farDepth = kFar;
    sdsm.valid = true;
    const CascadeFrameData fd = feature.ComputeCascades(MakeCamera(HighPose()), kNear, kFar, kLightDir, &sdsm, view);
    feature.CacheFrameData(view, fd);
    return fd.NumCascades;
}

} // namespace

TEST(CascadeReceiverFit, ANearestDepthThatWobblesAtTheShadowDistanceChangesTheCascadeCountAtMostOnce)
{
    // At a still camera, jitter and swaying foliage move the measured nearest depth by one SDSM step. A surface at
    // the shadow distance then alternates between the distance and one step inside it. Each count change redraws
    // every cascade, so the count must not follow the wobble. Also with no fade band, where the margin is two steps.
    for (const float fadeFraction : {Renderer::CascadedShadowConfig{}.DistanceFadeFraction, 0.0f})
    {
        SCOPED_TRACE(fadeFraction);
        ShadowMapRenderFeature feature;
        Configure(feature, fadeFraction);
        feature.SetFitFreezeEnabled(false);
        uint32_t last = FitViewFrame(feature, 1, kMaxShadowDistance);
        uint32_t changes = 0;
        for (uint32_t frame = 1; frame < 20; ++frame)
        {
            const float nearDepth = frame % 2 == 0 ? kMaxShadowDistance : kMaxShadowDistance - kSdsmDepthStep;
            const uint32_t count = FitViewFrame(feature, 1, nearDepth);
            changes += count != last ? 1u : 0u;
            last = count;
        }
        EXPECT_LE(changes, 1u) << changes << " cascade count changes in 20 frames";
    }
}

TEST(CascadeReceiverFit, AViewWithOneCascadeFitsFourInTheFrameItsNearestSurfaceComesInsideTheReturnMargin)
{
    // The return margin is the fade band: 10 percent of 150 m. A surface inside it is partly faded, and the one
    // cascade holds it. A surface farther inside gets the four cascades in the frame that measures it.
    const float returnMargin = Renderer::CascadedShadowConfig{}.DistanceFadeFraction * kMaxShadowDistance;
    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(false);
    ASSERT_EQ(FitViewFrame(feature, 1, 250.0f), 1u);
    EXPECT_EQ(FitViewFrame(feature, 1, kMaxShadowDistance - returnMargin + kSdsmDepthStep), 1u)
        << "a surface inside the fade band switched the count";
    EXPECT_EQ(FitViewFrame(feature, 1, kMaxShadowDistance - returnMargin - kSdsmDepthStep), 4u)
        << "a surface inside the return margin did not get its cascades in the same frame";
}

TEST(CascadeReceiverFit, ANewViewOrAViewAfterACutStartsFromItsOwnMeasuredNearestDepth)
{
    // A view keeps no state of another view. A camera cut or a scene load gives the view a new measurement: a
    // surface clearly inside the distance gets four cascades at once, and then a depth near the distance does too.
    const float nearTheEnd = kMaxShadowDistance - kSdsmDepthStep;
    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(false);
    ASSERT_EQ(FitViewFrame(feature, 1, 250.0f), 1u);
    ASSERT_EQ(FitViewFrame(feature, 1, nearTheEnd), 1u);
    EXPECT_EQ(FitViewFrame(feature, 2, nearTheEnd), 4u) << "a new view took the one cascade of another view";

    EXPECT_EQ(FitViewFrame(feature, 1, 60.0f), 4u) << "the cut did not draw four cascades in its first frame";
    EXPECT_EQ(FitViewFrame(feature, 1, nearTheEnd), 4u) << "the view kept the one cascade from before the cut";
    EXPECT_EQ(FitViewFrame(feature, 1, 250.0f), 1u) << "a cut past the distance did not draw one cascade";
}

TEST(CascadeReceiverFit, TwoViewsOfOneFeatureKeepTheirOwnCascadeCount)
{
    // A quad layout, or a reflection probe beside the main view: each frame fits every view through one feature. The
    // high view holds one cascade through its wobble at the distance; the other, whose surface has always been near
    // the distance, keeps four.
    ShadowMapRenderFeature feature;
    Configure(feature);
    feature.SetFitFreezeEnabled(false);
    constexpr Rendering::ViewId kHighView = 1;
    constexpr Rendering::ViewId kNearView = 2;
    for (uint32_t frame = 0; frame < 6; ++frame)
    {
        SCOPED_TRACE(frame);
        const float highDepth = frame % 2 == 0 ? kMaxShadowDistance : kMaxShadowDistance - kSdsmDepthStep;
        EXPECT_EQ(FitViewFrame(feature, kHighView, highDepth), 1u);
        EXPECT_EQ(FitViewFrame(feature, kNearView, kMaxShadowDistance - kSdsmDepthStep), 4u);
    }
}

namespace
{

// How far to the side of the eye's column the sun glare reads each cascade (SunGlareConstants.h).
constexpr float kGlareColumnWorld = Rendering::SunGlareColumnReachWorld(Rendering::kSunAngularRadiusRad);

// The four lateral directions of the light space of `lightDir`, in world space.
std::array<Vector3, 4> LightLateral(const Vector3& lightDir)
{
    const Matrix4x4 toWorld = Transpose(ShadowMapRenderFeature::CascadeLightRotation(lightDir));
    const Vector4 ax = toWorld.Transform(Vector4{1.0f, 0.0f, 0.0f, 0.0f});
    const Vector4 ay = toWorld.Transform(Vector4{0.0f, 1.0f, 0.0f, 0.0f});
    return {Vector3{ax.x, ax.y, ax.z}, Vector3{-ax.x, -ax.y, -ax.z}, Vector3{ay.x, ay.y, ay.z},
            Vector3{-ay.x, -ay.y, -ay.z}};
}

// The casters that cascade c's footprint planes keep and its outline planes cull, among the casters of radius 0.25 m
// that a lookup at `point` can read: in its light column at `lifts` toward the light, and `reach` to each side.
// `checked` counts the casters inside the cascade's box that the footprint planes keep.
uint32_t CountReadCastersCulled(const CascadeFrameData& fd, uint32_t c, const Vector4 outlinePlanes[6],
                                const Vector4 footprintPlanes[6], const Vector3& point, float reach,
                                const Vector3& lightDir, std::initializer_list<float> lifts, uint32_t& checked)
{
    uint32_t culled = 0;
    const std::array<Vector3, 4> lateral = LightLateral(lightDir);
    for (const float lift : lifts)
    {
        for (int side = -1; side < 4; ++side)
        {
            const Vector3 caster = point - lightDir * lift + (side < 0 ? Vector3{} : lateral[side] * reach);
            if (MaxLightNdc(fd, c, caster) > 1.0f || !Rendering::TestSphereFrustum(caster, 0.25f, footprintPlanes))
                continue;
            ++checked;
            culled += Rendering::TestSphereFrustum(caster, 0.25f, outlinePlanes) ? 0u : 1u;
        }
    }
    return culled;
}

// The casters that a lookup of cascade c of `fd` reads and `outlinePlanes` cull, among those that `footprintPlanes`
// keep: at the receivers and the air that select the cascade with `reach` around them, and in the eye's column of
// `view` at the sun glare's reach. `lookupChecks` counts the casters checked at the receivers and the air, `checked`
// all of them.
uint32_t CountLookupCastersCulled(const CascadeFrameData& fd, uint32_t c, const Vector4 outlinePlanes[6],
                                  const Vector4 footprintPlanes[6], float reach, const Pose& view,
                                  const Vector3& lightDir, const std::vector<Receiver>& receivers,
                                  const std::vector<AirPoint>& air, uint32_t& lookupChecks, uint32_t& checked)
{
    float lo = 0.0f;
    float hi = 0.0f;
    CascadeDepthWindow(fd, c, lo, hi);
    const uint32_t before = checked;
    uint32_t culled = 0;
    for (const Receiver& r : receivers)
    {
        if (r.ViewDepth >= lo && r.ViewDepth <= hi)
            culled += CountReadCastersCulled(fd, c, outlinePlanes, footprintPlanes, r.Position, reach, lightDir,
                                             {0.0f, 6.0f, 25.0f}, checked);
    }
    for (const AirPoint& a : air)
    {
        if (a.ViewDepth >= lo && a.ViewDepth <= hi)
            culled += CountReadCastersCulled(fd, c, outlinePlanes, footprintPlanes, a.Position, reach, lightDir,
                                             {0.0f, 6.0f}, checked);
    }
    lookupChecks += checked - before;
    culled += CountReadCastersCulled(fd, c, outlinePlanes, footprintPlanes, view.Position, kGlareColumnWorld,
                                     lightDir, {0.0f, 30.0f, 300.0f}, checked);
    return culled;
}

} // namespace

TEST(CascadeReceiverFit, EachCascadeKeepsTheCastersOfEveryLookupAndCullsCastersThatNoLookupReads)
{
    // The cull keeps a cascade's casters inside the outline of its readers: the receivers and the air that select it,
    // with a filter's reach around them, and the eye's column, which the sun glare reads in every cascade that holds
    // it. At the strategy camera and at eye level, under the test's sun, a high sun, and low suns ahead of and behind
    // the camera, the lowest at 8 degrees. No caster of a lookup that the footprint planes keep is culled; casters
    // behind and beside the camera that the footprint planes keep are.
    const Vector3 high = Vector3{0.1f, -0.97f, 0.2f}.Normalize();
    const Vector3 lowAhead = Vector3{0.15f, -0.25f, -0.95f}.Normalize();
    const Vector3 lowestBehind = Vector3{0.1f, -0.14f, 0.98f}.Normalize();
    const Pose rts = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Pose eye{Vector3{0.0f, 1.7f, -10.0f}, Vector3{0.0f, 0.0f, 1.0f}};
    struct Case
    {
        const char* Name;
        Pose View;
        Vector3 Light;
    };
    uint32_t culledTotal = 0;
    uint32_t keptTotal = 0;
    for (const Case& test : {Case{"strategy, test sun", rts, kLightDir}, Case{"strategy, high sun", rts, high},
                             Case{"strategy, low sun ahead", rts, lowAhead}, Case{"eye level, test sun", eye, kLightDir},
                             Case{"eye level, high sun", eye, high}, Case{"eye level, low sun ahead", eye, lowAhead},
                             Case{"eye level, 8 degree sun behind", eye, lowestBehind}})
    {
        SCOPED_TRACE(test.Name);
        const std::vector<Receiver> receivers = CastReceivers(test.View);
        const std::vector<AirPoint> air = CastAir(test.View);
        const ShadowReceiverMeasurement measured = Measure(test.View, receivers, Lens{}, test.Light);
        ShadowMapRenderFeature::SDSMBounds sdsm{};
        sdsm.nearDepth = measured.NearDepth;
        sdsm.farDepth = kMaxShadowDistance;
        sdsm.valid = true;
        ShadowMapRenderFeature feature;
        Configure(feature);
        // A fit that the freeze may hold keeps every caster; the test reads the outline of a fit that it cannot hold.
        feature.SetFitFreezeEnabled(false);
        const CascadeFrameData fd =
            feature.ComputeCascades(MakeCamera(test.View), kNear, kFar, test.Light, &sdsm, 1, nullptr, &measured);
        const float resolution = static_cast<float>(feature.GetConfig().Resolution);
        const float worldReach = std::max(feature.GetConfig().NormalBias, 0.0f) + feature.GetPcssMaxPenumbra();
        uint32_t culledHere = 0;
        for (uint32_t c = 0; c < fd.NumCascades; ++c)
        {
            SCOPED_TRACE(::testing::Message() << "cascade " << c);
            ASSERT_GT(fd.CasterOutline[c].EdgeCount, 0u);
            // With the freeze off, the cull widens the footprint by no drift (OnScheduleCulling).
            Vector4 outlinePlanes[6]{};
            Vector4 footprintPlanes[6]{};
            ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, true, true, 0.0f, outlinePlanes);
            ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, false, true, 0.0f, footprintPlanes);
            const float reach = worldReach + 20.0f * 2.0f * fd.OrthoHalfExtent[c] / resolution;
            uint32_t lookupChecks = 0;
            uint32_t checked = 0;
            const uint32_t culled = CountLookupCastersCulled(fd, c, outlinePlanes, footprintPlanes, reach, test.View,
                                                             test.Light, receivers, air, lookupChecks, checked);
            EXPECT_GT(lookupChecks, 0u);
            EXPECT_EQ(culled, 0u) << "of " << checked << " casters that a lookup or the sun glare reads ("
                                  << checked - lookupChecks << " in the eye's column)";

            // Casters on and above the ground all around the camera.
            for (float x = -300.0f; x <= 300.0f; x += 10.0f)
            {
                for (float z = -300.0f; z <= 300.0f; z += 10.0f)
                {
                    for (const float y : {0.0f, 8.0f})
                    {
                        const Vector3 caster = test.View.Position + Vector3{x, y - test.View.Position.y, z};
                        if (!Rendering::TestSphereFrustum(caster, 1.0f, footprintPlanes))
                            continue;
                        ++keptTotal;
                        culledHere += Rendering::TestSphereFrustum(caster, 1.0f, outlinePlanes) ? 0u : 1u;
                    }
                }
            }
        }
        EXPECT_GT(culledHere, 0u) << "the outline culled no caster that the footprint planes keep";
        culledTotal += culledHere;
    }
    ::testing::Test::RecordProperty("castersKeptByTheFootprint", keptTotal);
    ::testing::Test::RecordProperty("ofThemCulledByTheOutline", culledTotal);
}

TEST(CascadeReceiverFit, AFrozenFitKeepsEveryCasterAndAFitUnderATurningSunKeepsTheCastersOfEveryLookup)
{
    // A fit under a still sun has no outline and keeps every caster, because the freeze may reuse it for any number of
    // frames. Under a sun that turns each frame, each frame after the first turn refits with an outline, and the first
    // frame after it stops refits with none. The camera turns and walks in each frame. The outline culls no caster that
    // a lookup reads.
    const Vector3 lowAhead = Vector3{0.15f, -0.25f, -0.95f}.Normalize();
    constexpr int kFrames = 32;
    constexpr int kStopFrame = 12;
    constexpr float kAirSpacing = 6.0f;
    constexpr float kSunTurnRadians = 0.05f * kPi / 180.0f;
    uint32_t reusedTotal = 0;
    uint32_t outlinesTotal = 0;
    enum class SunMotion
    {
        Still,
        Turning,
        TurningThenStill,
    };
    struct Sun
    {
        Vector3 Start;
        SunMotion Motion;
    };
    for (const Sun& sun : {Sun{kLightDir, SunMotion::Still}, Sun{kLightDir, SunMotion::Turning},
                           Sun{kLightDir, SunMotion::TurningThenStill}, Sun{lowAhead, SunMotion::Still},
                           Sun{lowAhead, SunMotion::Turning}, Sun{lowAhead, SunMotion::TurningThenStill}})
    {
        const Vector3& startLight = sun.Start;
        // The last frame in which the sun turns; the sun stays still from the frame after it.
        const int lastTurnFrame =
            sun.Motion == SunMotion::Still ? 0 : sun.Motion == SunMotion::Turning ? kFrames : kStopFrame;
        SCOPED_TRACE(::testing::Message() << "sun " << startLight.x << ", " << startLight.y << ", " << startLight.z
                                          << ", last turn in frame " << lastTurnFrame);
        ShadowMapRenderFeature feature;
        Configure(feature);
        const float resolution = static_cast<float>(feature.GetConfig().Resolution);
        const float worldReach = std::max(feature.GetConfig().NormalBias, 0.0f) + feature.GetPcssMaxPenumbra();
        CascadeFrameData previous{};
        uint32_t culled = 0;
        uint32_t checked = 0;
        uint32_t reused = 0;
        uint32_t outlines = 0;
        uint32_t reusedAfterStop = 0;
        uint32_t outlinesAfterStop = 0;
        for (int frame = 0; frame < kFrames; ++frame)
        {
            const float yaw = 0.5f * static_cast<float>(frame) * kPi / 180.0f;
            const Pose view{Vector3{0.05f * static_cast<float>(frame), 1.7f, -10.0f},
                            Vector3{std::sin(yaw), 0.0f, std::cos(yaw)}};
            const float sunYaw = kSunTurnRadians * static_cast<float>(std::min(frame, lastTurnFrame));
            const bool afterStop = sun.Motion == SunMotion::TurningThenStill && frame > lastTurnFrame;
            const Vector3 light{startLight.x * std::cos(sunYaw) + startLight.z * std::sin(sunYaw), startLight.y,
                                startLight.z * std::cos(sunYaw) - startLight.x * std::sin(sunYaw)};
            const std::vector<Receiver> receivers = CastReceivers(view);
            const std::vector<AirPoint> air = CastAir(view, Lens{}, kAirSpacing);
            const ShadowReceiverMeasurement measured = Measure(view, receivers, Lens{}, light);
            ShadowMapRenderFeature::SDSMBounds sdsm{};
            sdsm.nearDepth = measured.NearDepth;
            sdsm.farDepth = kMaxShadowDistance;
            sdsm.valid = true;
            const CascadeFrameData fd =
                feature.ComputeCascades(MakeCamera(view), kNear, kFar, light, &sdsm, 1, nullptr, &measured);
            for (uint32_t c = 0; c < fd.NumCascades; ++c)
            {
                const float drift = kFootprintDriftBand * fd.OrthoHalfExtent[c];
                Vector4 outlinePlanes[6]{};
                Vector4 footprintPlanes[6]{};
                ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, true, true, drift, outlinePlanes);
                ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, false, true, drift, footprintPlanes);
                const float reach = worldReach + 20.0f * 2.0f * fd.OrthoHalfExtent[c] / resolution;
                uint32_t lookupChecks = 0;
                const uint32_t culledHere = CountLookupCastersCulled(fd, c, outlinePlanes, footprintPlanes, reach,
                                                                     view, light, receivers, air, lookupChecks, checked);
                EXPECT_EQ(culledHere, 0u) << "frame " << frame << ", cascade " << c;
                culled += culledHere;
                const bool reusedHere =
                    frame > 0 && c < previous.NumCascades &&
                    std::memcmp(fd.LightVPRel[c].Data(), previous.LightVPRel[c].Data(), 16 * sizeof(float)) == 0;
                const bool outlineHere = fd.CasterOutline[c].EdgeCount != 0;
                reused += reusedHere ? 1u : 0u;
                outlines += outlineHere ? 1u : 0u;
                reusedAfterStop += afterStop && reusedHere ? 1u : 0u;
                outlinesAfterStop += afterStop && outlineHere ? 1u : 0u;
            }
            previous = fd;
        }
        EXPECT_GT(checked, 0u);
        EXPECT_EQ(culled, 0u) << "of " << checked << " casters that a lookup or the sun glare reads";
        switch (sun.Motion)
        {
        case SunMotion::Still:
            EXPECT_GT(reused, 0u) << "the freeze reused no fit";
            EXPECT_EQ(outlines, 0u) << "a fit that the freeze may hold culled casters";
            break;
        case SunMotion::Turning:
            EXPECT_EQ(reused, 0u) << "a fit under a turning sun was reused";
            EXPECT_GT(outlines, 0u) << "no fit under the turning sun had an outline";
            break;
        case SunMotion::TurningThenStill:
            EXPECT_GT(outlines, 0u) << "no fit under the turning sun had an outline";
            EXPECT_GT(reusedAfterStop, 0u) << "the freeze reused no fit after the sun stopped";
            EXPECT_EQ(outlinesAfterStop, 0u) << "a fit after the sun stopped culled casters";
            break;
        }
        reusedTotal += reused;
        outlinesTotal += outlines;
    }
    ::testing::Test::RecordProperty("cascadeFramesOnAReusedFit", reusedTotal);
    ::testing::Test::RecordProperty("cascadeFramesWithAnOutline", outlinesTotal);
}

TEST(CascadeReceiverFit, AfterOneStepOfTheSunTheNextFrameReusesTheFit)
{
    // A sun that steps every kPeriod frames and rests between: each cascade refits in the step frame alone. That fit has
    // no outline, so it keeps every caster and serves each frame up to the next step. The receiver measurement lags one
    // frame, as its readback does, so the frame after a step is the first with receivers measured under the new light.
    constexpr int kPeriod = 4;
    constexpr int kFrames = 4 * kPeriod;
    constexpr float kStepRadians = 0.05f * kPi / 180.0f;
    const Pose view{Vector3{0.0f, 1.7f, -10.0f}, Vector3{0.0f, 0.0f, 1.0f}};
    const std::vector<Receiver> receivers = CastReceivers(view);
    const auto lightOfFrame = [](int frame)
    {
        const float yaw = kStepRadians * static_cast<float>(std::max(frame, 0) / kPeriod);
        return Vector3{kLightDir.x * std::cos(yaw) + kLightDir.z * std::sin(yaw), kLightDir.y,
                       kLightDir.z * std::cos(yaw) - kLightDir.x * std::sin(yaw)};
    };
    ShadowMapRenderFeature feature;
    Configure(feature);
    CascadeFrameData previous{};
    for (int frame = 0; frame < kFrames; ++frame)
    {
        const ShadowReceiverMeasurement measured = Measure(view, receivers, Lens{}, lightOfFrame(frame - 1));
        ShadowMapRenderFeature::SDSMBounds sdsm{};
        sdsm.nearDepth = measured.NearDepth;
        sdsm.farDepth = kMaxShadowDistance;
        sdsm.valid = true;
        const CascadeFrameData fd = feature.ComputeCascades(MakeCamera(view), kNear, kFar, lightOfFrame(frame), &sdsm,
                                                            1, nullptr, &measured);
        ASSERT_GT(fd.NumCascades, 1u);
        for (uint32_t c = 0; c < fd.NumCascades; ++c)
        {
            SCOPED_TRACE(::testing::Message() << "frame " << frame << ", cascade " << c);
            EXPECT_EQ(fd.CasterOutline[c].EdgeCount, 0u) << "a fit that the next frame may reuse culled casters";
            if (frame == 0)
                continue;
            const bool sameFit =
                std::memcmp(fd.LightVPRel[c].Data(), previous.LightVPRel[c].Data(), 16 * sizeof(float)) == 0 &&
                std::memcmp(&fd.CasterFootprint[c], &previous.CasterFootprint[c], sizeof(Vector4)) == 0 &&
                std::memcmp(&fd.CasterOutline[c], &previous.CasterOutline[c], sizeof(fd.CasterOutline[c])) == 0;
            EXPECT_EQ(sameFit, frame % kPeriod != 0) << "a cascade refits in the step frame alone";
        }
        previous = fd;
    }
}

namespace
{

// Half the side of the square around the eye that the ocean's default water shadow field reads (OceanShadowSim): its
// coarsest layer of 512 m, a texel of that layer for its snap, and its 7.5 m jitter.
constexpr float kWaterShadowFieldHalfExtent = 256.0f + 2.0f + 7.5f;
// The spacing (m) of the field reads that the test checks.
constexpr float kWaterShadowFieldStep = 8.0f;

// The cascade that the ocean's sun visibility reads at `p`, of view depth `depth` (OceanSunVisibility): the one that
// the depth selects, else the next whose box holds `p`. NumCascades when no box holds it.
uint32_t OceanReadCascade(const CascadeFrameData& fd, const Vector3& p, float depth)
{
    uint32_t c = 0;
    while (c + 1 < fd.NumCascades && depth >= fd.SplitDistances[c])
        ++c;
    for (; c < fd.NumCascades; ++c)
    {
        if (CascadeHolds(fd, c, p))
            return c;
    }
    return fd.NumCascades;
}

// The casters that the water shadow field of `view` reads on the sea (y = 0) around the eye, that the footprint planes
// keep and that the outline planes cull. `checked` counts the casters that the footprint planes keep.
uint32_t CountWaterShadowFieldCastersCulled(const CascadeFrameData& fd, const Pose& view, const Vector3& lightDir,
                                            uint32_t& checked)
{
    Vector4 outlinePlanes[Renderer::kMaxShadowCascades][6]{};
    Vector4 footprintPlanes[Renderer::kMaxShadowCascades][6]{};
    // The test fits with the freeze off, so the cull widens the footprint by no drift (OnScheduleCulling).
    for (uint32_t c = 0; c < fd.NumCascades; ++c)
    {
        ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, true, true, 0.0f, outlinePlanes[c]);
        ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(fd, c, false, true, 0.0f, footprintPlanes[c]);
    }
    uint32_t culled = 0;
    for (float x = -kWaterShadowFieldHalfExtent; x <= kWaterShadowFieldHalfExtent; x += kWaterShadowFieldStep)
    {
        for (float z = -kWaterShadowFieldHalfExtent; z <= kWaterShadowFieldHalfExtent; z += kWaterShadowFieldStep)
        {
            const Vector3 p{view.Position.x + x, 0.0f, view.Position.z + z};
            const uint32_t c = OceanReadCascade(fd, p, Vector3::Dot(p - view.Position, view.Forward));
            if (c < fd.NumCascades)
                culled += CountReadCastersCulled(fd, c, outlinePlanes[c], footprintPlanes[c], p, 0.0f, lightDir,
                                                 {6.0f, 25.0f}, checked);
        }
    }
    return culled;
}

} // namespace

TEST(CascadeReceiverFit, AViewThatDeclaresTheWaterShadowSquareKeepsTheCastersOfEveryFieldRead)
{
    // The water shadow field reads the cascades on the sea around the eye and keeps the reads, so a turn shows reads from
    // outside the view. The view declares the field's square, and each cascade's outline holds it: at two cameras and five
    // suns the outline culls no field-read caster that the footprint planes keep; without the square it culls some.
    const Vector3 high = Vector3{0.1f, -0.97f, 0.2f}.Normalize();
    const Vector3 lowAhead = Vector3{0.15f, -0.25f, -0.95f}.Normalize();
    const Vector3 lowestBehind = Vector3{0.1f, -0.14f, 0.98f}.Normalize();
    const Vector3 lowSide = Vector3{0.95f, -0.2f, 0.1f}.Normalize();
    const Pose rts = RtsPose(Vector3{0.0f, 0.0f, 20.0f});
    const Pose eye{Vector3{0.0f, 1.7f, -10.0f}, Vector3{0.0f, 0.0f, 1.0f}};
    const std::array<Renderer::CascadeEyeReaderSquare, 1> square{
        Renderer::CascadeEyeReaderSquare{1, kWaterShadowFieldHalfExtent, 0.0f}};
    struct Case
    {
        const char* Name;
        Pose View;
        Vector3 Light;
    };
    uint32_t culledWithout = 0;
    uint32_t checkedTotal = 0;
    for (const Case& test : {Case{"strategy, test sun", rts, kLightDir}, Case{"strategy, high sun", rts, high},
                             Case{"strategy, low sun ahead", rts, lowAhead}, Case{"eye level, test sun", eye, kLightDir},
                             Case{"eye level, high sun", eye, high}, Case{"eye level, low sun ahead", eye, lowAhead},
                             Case{"eye level, 8 degree sun behind", eye, lowestBehind},
                             Case{"eye level, low side sun", eye, lowSide}})
    {
        SCOPED_TRACE(test.Name);
        const ShadowReceiverMeasurement measured = Measure(test.View, CastReceivers(test.View), Lens{}, test.Light);
        ShadowMapRenderFeature::SDSMBounds sdsm{};
        sdsm.nearDepth = measured.NearDepth;
        sdsm.farDepth = kMaxShadowDistance;
        sdsm.valid = true;
        for (const bool declared : {false, true})
        {
            ShadowMapRenderFeature feature;
            Configure(feature);
            feature.SetFitFreezeEnabled(false);
            if (declared)
                feature.SetEyeReaderSquares(square);
            const CascadeFrameData fd =
                feature.ComputeCascades(MakeCamera(test.View), kNear, kFar, test.Light, &sdsm, 1, nullptr, &measured);
            uint32_t checked = 0;
            const uint32_t culled = CountWaterShadowFieldCastersCulled(fd, test.View, test.Light, checked);
            EXPECT_GT(checked, 0u);
            if (declared)
            {
                EXPECT_EQ(culled, 0u) << "of " << checked << " casters that the field reads";
                checkedTotal += checked;
            }
            else
            {
                culledWithout += culled;
            }
        }
    }
    EXPECT_GT(culledWithout, 0u) << "without the square, the outline culled no caster that the field reads";
    ::testing::Test::RecordProperty("fieldCastersChecked", checkedTotal);
    ::testing::Test::RecordProperty("culledWithoutTheSquare", culledWithout);
}

TEST(CascadeReceiverFit, TheFitAndItsCasterOutlinesAllocateNothingOnceWarm)
{
    // Each view fits its cascades in every frame. A warm fit of a turning, walking camera under a turning sun builds
    // its outlines over the frames that a held depth serves, with the view's declared reader square, without a heap
    // allocation.
    constexpr int kFrames = 24;
    constexpr int kWarmFrames = 4;
    std::vector<Rendering::CameraData> cameras;
    std::vector<Vector3> lights;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        const float yaw = 2.0f * static_cast<float>(frame) * kPi / 180.0f;
        cameras.push_back(MakeCamera(Pose{Vector3{0.2f * static_cast<float>(frame), 1.7f, -10.0f},
                                          Vector3{std::sin(yaw), 0.0f, std::cos(yaw)}}));
        const float sunYaw = 0.05f * static_cast<float>(frame) * kPi / 180.0f;
        lights.push_back(Vector3{kLightDir.x * std::cos(sunYaw) + kLightDir.z * std::sin(sunYaw), kLightDir.y,
                                 kLightDir.z * std::cos(sunYaw) - kLightDir.x * std::sin(sunYaw)});
    }
    ShadowMapRenderFeature feature;
    Configure(feature);
    const std::array<Renderer::CascadeEyeReaderSquare, 1> square{
        Renderer::CascadeEyeReaderSquare{1, kWaterShadowFieldHalfExtent, 0.0f}};
    feature.SetEyeReaderSquares(square);
    for (int frame = 0; frame < kWarmFrames; ++frame)
        feature.ComputeCascades(cameras[frame], kNear, kFar, lights[frame], nullptr, 1);
    uint64_t allocations = 0;
    uint32_t outlines = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = kWarmFrames; frame < kFrames; ++frame)
        {
            const CascadeFrameData fd = feature.ComputeCascades(cameras[frame], kNear, kFar, lights[frame], nullptr, 1);
            outlines += fd.CasterOutline[0].EdgeCount != 0 ? 1u : 0u;
        }
        allocations = scope.Count();
    }
    EXPECT_EQ(outlines, static_cast<uint32_t>(kFrames - kWarmFrames));
    EXPECT_EQ(allocations, 0u);
}
