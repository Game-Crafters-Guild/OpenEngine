#include <gtest/gtest.h>

#include "Animation/QuaternionMath.h"
#include "Animation/Swing/SwingSettings.h"
#include "Animation/Swing/SwingChainSolver.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"

#include "Memory/AllocationCountScope.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace GameEngine::Animation;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr float kStep = SwingChainSolver::kStepSeconds;
const Vector3 kNoGravity(0.0f, 0.0f, 0.0f);
const Vector3 kTip(0.0f, -0.3f, 0.0f);

Matrix4x4 FrameAt(const Vector3& position, const Quaternion& rotation = Quaternion::Identity())
{
    return Matrix4x4::Translation(position) * Matrix4x4(glm::mat4_cast(rotation.GetGLM()));
}

Quaternion TurnAboutZ(float degrees)
{
    return Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), GameEngine::Mathematics::ToRadians(degrees));
}

SwingSettings LooseSettings()
{
    SwingSettings settings;
    settings.SwingPeriodSeconds = 0.6f;
    settings.SettlingHalfLifeSeconds = 0.12f;
    settings.LargestSwingDegrees = 89.0f;
    return settings;
}

SwingJointRun ChainOf(std::vector<uint32_t> joints, const Vector3& tipOffset, const SwingSettings& settings)
{
    SwingJointRun chain;
    chain.Joints = std::move(joints);
    chain.TipOffset = tipOffset;
    chain.Settings = settings;
    return chain;
}

// One joint at (0, 1, 0) under a root at the origin; its tip particle hangs 0.3 m below it.
struct Pendulum
{
    std::vector<Matrix4x4> Bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f))};
    std::vector<SwingJointRun> Chains;
    SwingChainSolver Solver;

    explicit Pendulum(const SwingSettings& settings, std::vector<BodyShape> shapes = {})
    {
        Chains.push_back(ChainOf({1}, kTip, settings));
        Solver.Bind(Bind, Chains, {}, shapes, 10.0f, 1.0f);
    }

    // Steps once with `animated` as the animated frames and returns the swung frames.
    std::vector<Matrix4x4> Step(const std::vector<Matrix4x4>& animated, float seconds = kStep,
                                const Vector3& gravity = kNoGravity, const Vector3& wind = Vector3())
    {
        std::vector<Matrix4x4> frames = animated;
        SwingStepInput input;
        input.Gravity = gravity;
        input.Wind = wind;
        input.Seconds = seconds;
        Solver.Step(input, frames);
        return frames;
    }
};

Vector3 TipOf(const std::vector<Matrix4x4>& frames, uint32_t joint, const Vector3& offset = kTip)
{
    return frames[joint].TransformPoint(offset);
}

Vector3 PositionOf(const Matrix4x4& frame)
{
    return frame.TransformPoint(Vector3());
}

float DegreesBetween(const Vector3& a, const Vector3& b)
{
    const float cosine = std::clamp(Vector3::Dot(a.Normalize(), b.Normalize()), -1.0f, 1.0f);
    return GameEngine::Mathematics::ToDegrees(std::acos(cosine));
}

// The x offset of the swung tip from the animated tip over `calls` steps, after the joint turns `degrees` about z.
std::vector<float> SwingAfterATurn(const SwingSettings& settings, float degrees, int calls)
{
    Pendulum pendulum(settings);
    const std::vector<Matrix4x4> turned{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f), TurnAboutZ(degrees))};
    const float animatedX = TipOf(turned, 1).x;
    std::vector<float> offsets;
    for (int call = 0; call < calls; ++call)
        offsets.push_back(TipOf(pendulum.Step(turned), 1).x - animatedX);
    return offsets;
}

// Times at which the offsets change sign, in seconds, by linear interpolation between steps.
std::vector<float> ZeroCrossings(const std::vector<float>& offsets)
{
    std::vector<float> times;
    for (size_t index = 1; index < offsets.size(); ++index)
    {
        if ((offsets[index - 1] < 0.0f) != (offsets[index] < 0.0f))
        {
            const float share = offsets[index - 1] / (offsets[index - 1] - offsets[index]);
            times.push_back((static_cast<float>(index - 1) + share) * kStep);
        }
    }
    return times;
}

// The largest |offset| between each pair of neighboring crossings.
std::vector<float> PeaksBetweenCrossings(const std::vector<float>& offsets, const std::vector<float>& crossings)
{
    std::vector<float> peaks;
    for (size_t index = 1; index < crossings.size(); ++index)
    {
        float peak = 0.0f;
        for (size_t step = 0; step < offsets.size(); ++step)
        {
            const float time = static_cast<float>(step) * kStep;
            if (time > crossings[index - 1] && time < crossings[index])
                peak = std::max(peak, std::fabs(offsets[step]));
        }
        peaks.push_back(peak);
    }
    return peaks;
}

TEST(SwingChainSolver, ASwingTakesItsPeriod)
{
    SwingSettings settings = LooseSettings();
    settings.SettlingHalfLifeSeconds = 100.0f;
    const std::vector<float> crossings = ZeroCrossings(SwingAfterATurn(settings, 10.0f, 180));
    ASSERT_GE(crossings.size(), 5u);
    const float period = 2.0f * (crossings[4] - crossings[0]) / 4.0f;
    EXPECT_NEAR(period, settings.SwingPeriodSeconds, 0.05f * settings.SwingPeriodSeconds);
}

TEST(SwingChainSolver, HalfOfTheSwingEnergyGoesInOneHalfLife)
{
    const SwingSettings settings = LooseSettings();
    const std::vector<float> offsets = SwingAfterATurn(settings, 10.0f, 90);
    const std::vector<float> crossings = ZeroCrossings(offsets);
    ASSERT_GE(crossings.size(), 4u);
    const std::vector<float> peaks = PeaksBetweenCrossings(offsets, crossings);
    // Peaks 0 and 2 are one swing apart; the energy goes as the square of the peak.
    const float seconds = crossings[3] - crossings[1];
    const float energyKept = (peaks[2] * peaks[2]) / (peaks[0] * peaks[0]);
    const float halfLife = seconds * std::log(0.5f) / std::log(energyKept);
    EXPECT_NEAR(halfLife, settings.SettlingHalfLifeSeconds, 0.05f * settings.SettlingHalfLifeSeconds);
}

TEST(SwingChainSolver, EveryLinkKeepsItsLengthWhileTheBodyJerks)
{
    const std::vector<Matrix4x4> bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f)),
                                      FrameAt(Vector3(0.0f, 0.8f, 0.0f)), FrameAt(Vector3(0.0f, 0.6f, 0.0f))};
    const Vector3 tip(0.0f, -0.2f, 0.0f);
    const std::vector<SwingJointRun> chains{ChainOf({1, 2, 3}, tip, LooseSettings())};
    SwingChainSolver solver;
    solver.Bind(bind, chains, {}, {}, 10.0f, 1.0f);
    const Vector3 jerk(0.3f, 0.0f, 0.0f);
    const std::vector<Matrix4x4> moved{bind[0], FrameAt(Vector3(0.0f, 1.0f, 0.0f) + jerk),
                                       FrameAt(Vector3(0.0f, 0.8f, 0.0f) + jerk), FrameAt(Vector3(0.0f, 0.6f, 0.0f) + jerk)};
    float largestLag = 0.0f;
    for (int call = 0; call < 40; ++call)
    {
        std::vector<Matrix4x4> frames = moved;
        SwingStepInput input;
        input.Gravity = kNoGravity;
        input.Seconds = kStep;
        solver.Step(input, frames);
        const Vector3 points[4] = {PositionOf(frames[1]), PositionOf(frames[2]), PositionOf(frames[3]),
                                   frames[3].TransformPoint(tip)};
        for (int link = 0; link < 3; ++link)
            EXPECT_NEAR((points[link + 1] - points[link]).Length(), 0.2f, 0.005f * 0.2f) << "call " << call;
        largestLag = std::max(largestLag, (points[3] - moved[3].TransformPoint(tip)).Length());
    }
    EXPECT_GT(largestLag, 0.01f);
}

TEST(SwingChainSolver, ALastJointAimsAtItsTipParticle)
{
    Pendulum pendulum(LooseSettings());
    const std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    const Vector3 head = PositionOf(moved[1]);
    float largestTurn = 0.0f;
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 120; ++call)
    {
        frames = pendulum.Step(moved);
        largestTurn = std::max(largestTurn, DegreesBetween(TipOf(frames, 1) - head, kTip));
        EXPECT_NEAR((TipOf(frames, 1) - head).Length(), 0.3f, 1.0e-4f);
    }
    EXPECT_GT(largestTurn, 5.0f);
    EXPECT_LT(DegreesBetween(TipOf(frames, 1) - head, kTip), 0.5f);
}

// The animation turns the joint 60 degrees toward +x. The swing carries the tip past its animated place to about
// 82 degrees; a shape at 75 degrees on that path is clear of the animated place.
std::vector<Matrix4x4> TurnedSixtyDegrees()
{
    const Vector3 toward = Vector3(0.26f, -0.15f, 0.0f).Normalize();
    const Quaternion turn = RotationBetweenDirections(Vector3(0.0f, -1.0f, 0.0f), toward);
    return {FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f), turn)};
}

const Vector3 kOnTheSwingPath(0.2898f, 0.9224f, 0.0f);

BodyShape CapsuleAlongZ(const Vector3& center, float radiusMeters)
{
    BodyShape bar;
    bar.Kind = BodyShapeKind::Capsule;
    bar.Start = center + Vector3(0.0f, 0.0f, -1.0f);
    bar.End = center + Vector3(0.0f, 0.0f, 1.0f);
    bar.RadiusMeters = radiusMeters;
    return bar;
}

BodyShape SphereAt(const Vector3& center, float radiusMeters)
{
    BodyShape ball;
    ball.Kind = BodyShapeKind::Sphere;
    ball.Start = center;
    ball.RadiusMeters = radiusMeters;
    return ball;
}

BodyShape PlaneThrough(const Vector3& point, const Vector3& normal)
{
    BodyShape wall;
    wall.Kind = BodyShapeKind::Plane;
    wall.Start = point;
    wall.Normal = normal;
    return wall;
}

// Distance of the swung tip from the core of a capsule along z or a sphere.
float TipDistanceFromCore(const std::vector<Matrix4x4>& frames, const BodyShape& shape)
{
    const Vector3 tip = TipOf(frames, 1);
    const Vector3 nearest = shape.Kind == BodyShapeKind::Capsule
                                ? GameEngine::Mathematics::ClosestPointOnSegment(tip, shape.Start, shape.End)
                                : shape.Start;
    return (tip - nearest).Length();
}

TEST(SwingChainSolver, ACapsuleOrASpherePushesAParticleOut)
{
    SwingSettings settings = LooseSettings();
    settings.ThicknessMillimeters = 10.0f;
    const std::vector<Matrix4x4> turned = TurnedSixtyDegrees();
    for (const BodyShape& shape : {CapsuleAlongZ(kOnTheSwingPath, 0.04f), SphereAt(kOnTheSwingPath, 0.04f)})
    {
        Pendulum pushed(settings, {shape});
        Pendulum unshaped(settings);
        float nearestPushed = 1.0f;
        float nearestFree = 1.0f;
        for (int call = 0; call < 120; ++call)
        {
            nearestPushed = std::min(nearestPushed, TipDistanceFromCore(pushed.Step(turned), shape));
            nearestFree = std::min(nearestFree, TipDistanceFromCore(unshaped.Step(turned), shape));
        }
        EXPECT_LT(nearestFree, 0.03f) << static_cast<int>(shape.Kind);
        EXPECT_GE(nearestPushed, 0.05f - 0.001f) << static_cast<int>(shape.Kind);
    }
}

TEST(SwingChainSolver, AThicknessEditMovesTheReachOfTheShapes)
{
    SwingSettings thicker = LooseSettings();
    thicker.ThicknessMillimeters = 40.0f;
    const BodyShape bar = CapsuleAlongZ(kOnTheSwingPath, 0.04f);
    Pendulum pushed(LooseSettings(), {bar});
    pushed.Solver.SetChainSettings(0, thicker);
    float nearest = 1.0f;
    for (int call = 0; call < 120; ++call)
        nearest = std::min(nearest, TipDistanceFromCore(pushed.Step(TurnedSixtyDegrees()), bar));
    EXPECT_GE(nearest, 0.08f - 0.001f);
}

TEST(SwingChainSolver, APlaneKeepsAParticleOnItsSide)
{
    // A wall at x = 0.29 that keeps particles 1 cm on its -x side.
    SwingSettings settings = LooseSettings();
    settings.ThicknessMillimeters = 10.0f;
    const std::vector<Matrix4x4> turned = TurnedSixtyDegrees();
    Pendulum pushed(settings, {PlaneThrough(Vector3(0.29f, 0.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f))});
    Pendulum unshaped(settings);
    float largestPushed = 0.0f;
    float largestFree = 0.0f;
    for (int call = 0; call < 120; ++call)
    {
        largestPushed = std::max(largestPushed, TipOf(pushed.Step(turned), 1).x);
        largestFree = std::max(largestFree, TipOf(unshaped.Step(turned), 1).x);
    }
    // The length to the head, kept after the push, carries the particle up to a few millimeters past the thickness.
    EXPECT_GT(largestFree, 0.29f);
    EXPECT_LT(largestPushed, 0.28f + 0.005f);
}

// Shapes that overlap the hanging tip at (0, 0.7, 0) by 5 to 19 mm, to its side, on the rig's root joint.
std::vector<BodyShape> ShapesOverlappingTheHangingTip()
{
    std::vector<BodyShape> shapes{CapsuleAlongZ(Vector3(0.03f, 0.72f, 0.0f), 0.04f),
                                  SphereAt(Vector3(0.03f, 0.72f, 0.0f), 0.04f),
                                  PlaneThrough(Vector3(0.01f, 0.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f))};
    for (BodyShape& shape : shapes)
        shape.Joint = 0;
    return shapes;
}

TEST(SwingChainSolver, AShapeThatOverlapsTheAnimatedPlaceLeavesAChainAtRest)
{
    const Vector3 gravity(0.0f, -9.81f, 0.0f);
    for (const BodyShape& shape : ShapesOverlappingTheHangingTip())
    {
        Pendulum pendulum(LooseSettings(), {shape});
        for (int call = 0; call < 40; ++call)
        {
            const std::vector<Matrix4x4> frames = pendulum.Step(pendulum.Bind, kStep, gravity);
            ASSERT_EQ(std::memcmp(frames.data(), pendulum.Bind.data(), frames.size() * sizeof(Matrix4x4)), 0)
                << static_cast<int>(shape.Kind) << " call " << call;
        }
    }
}

TEST(SwingChainSolver, AnAnimatedPlaceInsideAShapeIsPushedOut)
{
    // The sphere is clear of the bind pose; the animation then moves the tip 30 mm into it.
    const BodyShape shape = SphereAt(Vector3(0.06f, 0.72f, 0.0f), 0.04f);
    const float reach = shape.RadiusMeters + LooseSettings().ThicknessMillimeters * 0.001f;
    const Vector3 animatedTip(0.03f, 0.7f, 0.0f);
    const std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.03f, 1.0f, 0.0f))};
    Pendulum pendulum(LooseSettings(), {shape});
    ASSERT_GT(TipDistanceFromCore(pendulum.Bind, shape), reach);
    ASSERT_LT((animatedTip - shape.Start).Length(), reach);
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 180; ++call)
        frames = pendulum.Step(moved);
    EXPECT_GT(TipDistanceFromCore(frames, shape), reach - 0.001f);
}

TEST(SwingChainSolver, ACapsuleThatSwingsThroughTheAnimatedPlacePushesTheChainOutAndLetsItBack)
{
    // A leg (joint 2) carries a capsule along z; it kicks from x = 0.2 through the hanging tip at (0, 0.7, 0) and back.
    const BodyShape leg = [] {
        BodyShape shape = CapsuleAlongZ(Vector3(), 0.04f);
        shape.Joint = 2;
        return shape;
    }();
    const float reach = leg.RadiusMeters + LooseSettings().ThicknessMillimeters * 0.001f;
    const std::vector<Matrix4x4> bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f)),
                                      FrameAt(Vector3(0.2f, 0.7f, 0.0f))};
    SwingChainSolver solver;
    const std::vector<SwingJointRun> chains{ChainOf({1}, kTip, LooseSettings())};
    solver.Bind(bind, chains, {}, {&leg, 1}, 10.0f, 1.0f);
    const auto stepWithLegAt = [&](float x) {
        std::vector<Matrix4x4> frames = bind;
        frames[2] = FrameAt(Vector3(x, 0.7f, 0.0f));
        SwingStepInput input;
        input.Gravity = kNoGravity;
        input.Seconds = kStep;
        solver.Step(input, frames);
        return TipOf(frames, 1);
    };
    for (int call = 0; call <= 20; ++call)
        stepWithLegAt(0.2f - 0.01f * static_cast<float>(call));
    float nearest = 1.0f;
    for (int hold = 0; hold < 30; ++hold)
        nearest = std::min(nearest, (stepWithLegAt(0.0f) - Vector3(0.0f, 0.7f, 0.0f)).Length());
    EXPECT_GT(nearest, reach - 0.001f) << "the capsule passes through the chain";
    Vector3 tip;
    for (int call = 0; call < 240; ++call)
        tip = stepWithLegAt(std::min(0.2f, 0.01f * static_cast<float>(call)));
    EXPECT_LT((tip - Vector3(0.0f, 0.7f, 0.0f)).Length(), 0.001f) << "the chain does not come back";
}

TEST(SwingChainSolver, AShapeStillPushesAParticleDeeperThanItsAnimatedPlace)
{
    // Wind pushes the tip toward +x into a shape that already overlaps its animated place.
    const Vector3 wind(10.0f, 0.0f, 0.0f);
    const Vector3 animatedTip(0.0f, 0.7f, 0.0f);
    const float thicknessMeters = LooseSettings().ThicknessMillimeters * 0.001f;
    for (const BodyShape& shape : ShapesOverlappingTheHangingTip())
    {
        Pendulum pendulum(LooseSettings(), {shape});
        Pendulum unshaped(LooseSettings());
        std::vector<Matrix4x4> unshapedFrames;
        float nearest = 1.0f;
        float lowestHeight = 1.0f;
        for (int call = 0; call < 60; ++call)
        {
            const std::vector<Matrix4x4> frames = pendulum.Step(pendulum.Bind, kStep, kNoGravity, wind);
            unshapedFrames = unshaped.Step(unshaped.Bind, kStep, kNoGravity, wind);
            nearest = std::min(nearest, TipDistanceFromCore(frames, shape));
            lowestHeight =
                std::min(lowestHeight, Vector3::Dot(TipOf(frames, 1) - shape.Start, shape.Normal) - thicknessMeters);
        }
        EXPECT_GT(TipOf(unshapedFrames, 1).x, 0.1f);
        if (shape.Kind == BodyShapeKind::Plane)
        {
            const float animatedHeight = Vector3::Dot(animatedTip - shape.Start, shape.Normal) - thicknessMeters;
            ASSERT_LT(animatedHeight, 0.0f);
            EXPECT_GE(lowestHeight, animatedHeight - 0.001f);
            continue;
        }
        const float animatedDistance = TipDistanceFromCore(pendulum.Bind, shape);
        ASSERT_LT(animatedDistance, shape.RadiusMeters + thicknessMeters);
        EXPECT_GE(nearest, animatedDistance - 0.001f) << static_cast<int>(shape.Kind);
    }
}

TEST(SwingChainSolver, ZeroSecondsHoldsTheDrawnPose)
{
    Pendulum pendulum(LooseSettings());
    const std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    for (int call = 0; call < 5; ++call)
        pendulum.Step(moved);
    const std::vector<Matrix4x4> held = pendulum.Step(moved, 0.5f * kStep);
    for (int call = 0; call < 3; ++call)
    {
        std::vector<Matrix4x4> frames = moved;
        SwingStepInput input;
        input.Gravity = kNoGravity;
        EXPECT_FALSE(pendulum.Solver.Step(input, frames));
        EXPECT_TRUE(frames == held);
    }
}

TEST(SwingChainSolver, AResetPutsEveryJointAtItsAnimatedPose)
{
    Pendulum pendulum(LooseSettings());
    const std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.2f, 1.0f, 0.0f), TurnAboutZ(20.0f))};
    for (int call = 0; call < 7; ++call)
        pendulum.Step(moved, 0.5f * kStep);
    pendulum.Solver.Reset(moved);
    const std::vector<Matrix4x4> frames = pendulum.Step(moved, 0.0f);
    EXPECT_LT((TipOf(frames, 1) - TipOf(moved, 1)).Length(), 1.0e-5f);
    EXPECT_LT((PositionOf(frames[1]) - PositionOf(moved[1])).Length(), 1.0e-5f);
}

std::vector<Matrix4x4> SwingForTwoSeconds(SwingChainSolver& solver, const std::vector<Matrix4x4>& bind)
{
    // 181 calls of 1/90 s leave part of a step on the clock.
    std::vector<Matrix4x4> drawn;
    for (int call = 0; call < 181; ++call)
    {
        const float sway = call < 60 ? 0.1f * std::sin(0.2f * static_cast<float>(call)) : 0.0f;
        std::vector<Matrix4x4> frames{bind[0], FrameAt(Vector3(sway, 1.0f, 0.0f))};
        SwingStepInput input;
        input.Seconds = 1.0f / 90.0f;
        solver.Step(input, frames);
        drawn.push_back(frames[1]);
    }
    return drawn;
}

TEST(SwingChainSolver, ASecondBindGivesTheSameBits)
{
    Pendulum pendulum(LooseSettings());
    const std::vector<Matrix4x4> first = SwingForTwoSeconds(pendulum.Solver, pendulum.Bind);
    pendulum.Solver.Bind(pendulum.Bind, pendulum.Chains, {}, {}, 10.0f, 1.0f);
    const std::vector<Matrix4x4> second = SwingForTwoSeconds(pendulum.Solver, pendulum.Bind);
    ASSERT_EQ(first.size(), second.size());
    EXPECT_EQ(std::memcmp(first.data(), second.data(), first.size() * sizeof(Matrix4x4)), 0);
}

TEST(SwingChainSolver, OnlyTheFramesOfChainJointsChange)
{
    // Joint 2 is a child of the chain joint that is not in the chain; joint 3 is elsewhere.
    const std::vector<Matrix4x4> bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f)),
                                      FrameAt(Vector3(0.0f, 0.9f, 0.1f)), FrameAt(Vector3(1.0f, 1.0f, 0.0f))};
    const std::vector<SwingJointRun> chains{ChainOf({1}, kTip, LooseSettings())};
    SwingChainSolver solver;
    solver.Bind(bind, chains, {}, {}, 10.0f, 1.0f);
    std::vector<Matrix4x4> moved = bind;
    moved[1] = FrameAt(Vector3(0.2f, 1.0f, 0.0f));
    bool swung = false;
    for (int call = 0; call < 30; ++call)
    {
        std::vector<Matrix4x4> frames = moved;
        SwingStepInput input;
        input.Seconds = kStep;
        solver.Step(input, frames);
        swung = swung || !(frames[1] == moved[1]);
        EXPECT_TRUE(frames[0] == moved[0] && frames[2] == moved[2] && frames[3] == moved[3]) << "call " << call;
    }
    EXPECT_TRUE(swung);
}

std::vector<Vector3> TipsAtFrameTime(float seconds, int calls)
{
    Pendulum pendulum(LooseSettings());
    const std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    std::vector<Vector3> tips;
    for (int call = 0; call < calls; ++call)
        tips.push_back(TipOf(pendulum.Step(moved, seconds), 1));
    return tips;
}

TEST(SwingChainSolver, AFrameRateDoesNotChangeTheSwing)
{
    const std::vector<Vector3> atStep = TipsAtFrameTime(kStep, 60);
    const std::vector<Vector3> atHalfStep = TipsAtFrameTime(0.5f * kStep, 80);
    const std::vector<Vector3> atTwoSteps = TipsAtFrameTime(2.0f * kStep, 20);
    // At 16 calls a second a call takes 3 or 4 steps and keeps its remainder: every fourth call ends on step 15 k.
    const std::vector<Vector3> atSixteenth = TipsAtFrameTime(1.0f / 16.0f, 16);
    for (int call = 4; call <= 16; call += 4)
        EXPECT_LT((atSixteenth[call - 1] - atStep[call * 15 / 4 - 1]).Length(), 1.0e-5f) << call;
    const Vector3 head(0.2f, 1.0f, 0.0f);
    for (int call = 1; call < 39; ++call)
    {
        // Call n at one step a call draws the state after n - 1 steps.
        EXPECT_LT((atHalfStep[2 * call + 1] - atStep[call]).Length(), 1.0e-5f) << call;
        const Vector3 halfway = head + ((atStep[call] + atStep[call + 1]) * 0.5f - head).Normalize() * 0.3f;
        EXPECT_LT((atHalfStep[2 * call + 2] - halfway).Length(), 1.0e-4f) << call;
    }
    for (int call = 1; call < 19; ++call)
        EXPECT_LT((atTwoSteps[call] - atStep[2 * call + 1]).Length(), 1.0e-5f) << call;
}

TEST(SwingChainSolver, AChainAtRestSleepsAndWakesWhenItsJointMoves)
{
    Pendulum pendulum(SwingSettingsForKind(SwingKind::Strip));
    std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    std::vector<Matrix4x4> frames;
    SwingStepInput input;
    input.Seconds = kStep;
    for (int call = 0; call < 180; ++call)
    {
        frames = moved;
        pendulum.Solver.Step(input, frames);
    }
    frames = moved;
    EXPECT_FALSE(pendulum.Solver.Step(input, frames));
    moved[1] = FrameAt(Vector3(0.0f, 1.0f, 0.0f));
    frames = moved;
    EXPECT_TRUE(pendulum.Solver.Step(input, frames));
    frames = moved;
    pendulum.Solver.Step(input, frames);
    EXPECT_GT(DegreesBetween(TipOf(frames, 1) - PositionOf(moved[1]), kTip), 1.0f);
}

TEST(SwingChainSolver, TheConeHoldsTheLargestSwing)
{
    SwingSettings settings = LooseSettings();
    settings.LargestSwingDegrees = 30.0f;
    Pendulum pendulum(settings);
    const std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.5f, 1.0f, 0.0f))};
    float largest = 0.0f;
    for (int call = 0; call < 30; ++call)
        largest = std::max(largest, DegreesBetween(TipOf(pendulum.Step(moved), 1) - PositionOf(moved[1]), kTip));
    EXPECT_GT(largest, 29.0f);
    EXPECT_LT(largest, 30.0f + 0.5f);
}

// The tip of chain b after chain a's joint moves 0.3 m away from it, with and without a side link.
Vector3 NeighborTipAfterAPull(float sideStiffness)
{
    const std::vector<Matrix4x4> bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f)),
                                      FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    SwingSettings settings = LooseSettings();
    settings.SideStiffness = sideStiffness;
    settings.SideSlack = 0.1f;
    const std::vector<SwingJointRun> chains{ChainOf({1}, kTip, settings), ChainOf({2}, kTip, settings)};
    const std::vector<SwingSideLink> links{SwingSideLink{0, 1}};
    SwingChainSolver solver;
    solver.Bind(bind, chains, links, {}, 10.0f, 1.0f);
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 10; ++call)
    {
        frames = {bind[0], FrameAt(Vector3(-0.3f, 1.0f, 0.0f)), bind[2]};
        SwingStepInput input;
        input.Gravity = kNoGravity;
        input.Seconds = kStep;
        solver.Step(input, frames);
    }
    return TipOf(frames, 2);
}

TEST(SwingChainSolver, ASideLinkPullsItsNeighbor)
{
    EXPECT_LT(NeighborTipAfterAPull(0.5f).x, 0.2f - 0.005f);
    EXPECT_NEAR(NeighborTipAfterAPull(0.0f).x, 0.2f, 1.0e-5f);
}

TEST(SwingChainSolver, ASideLinkWakesItsSleepingNeighbor)
{
    // Both chains sleep; then only the joint of chain b moves 0.3 m away, and the link pulls chain a after it.
    const std::vector<Matrix4x4> bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f)),
                                      FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    SwingSettings settings = LooseSettings();
    settings.SideStiffness = 0.5f;
    settings.SideSlack = 0.1f;
    const std::vector<SwingJointRun> chains{ChainOf({1}, kTip, settings), ChainOf({2}, kTip, settings)};
    const std::vector<SwingSideLink> links{SwingSideLink{0, 1}};
    SwingChainSolver solver;
    solver.Bind(bind, chains, links, {}, 10.0f, 1.0f);
    SwingStepInput input;
    input.Gravity = kNoGravity;
    input.Seconds = kStep;
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 60; ++call)
    {
        frames = bind;
        solver.Step(input, frames);
    }
    frames = bind;
    ASSERT_FALSE(solver.Step(input, frames));
    for (int call = 0; call < 10; ++call)
    {
        frames = {bind[0], bind[1], FrameAt(Vector3(0.5f, 1.0f, 0.0f))};
        solver.Step(input, frames);
    }
    EXPECT_GT(TipOf(frames, 1).x, 0.005f);
}

TEST(SwingChainSolver, AChangeOfWindWakesASleepingChain)
{
    Pendulum pendulum(LooseSettings());
    SwingStepInput input;
    input.Gravity = kNoGravity;
    input.Seconds = kStep;
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 60; ++call)
    {
        frames = pendulum.Bind;
        pendulum.Solver.Step(input, frames);
    }
    frames = pendulum.Bind;
    ASSERT_FALSE(pendulum.Solver.Step(input, frames));
    input.Wind = Vector3(5.0f, 0.0f, 0.0f);
    frames = pendulum.Bind;
    EXPECT_TRUE(pendulum.Solver.Step(input, frames));
    for (int call = 0; call < 10; ++call)
    {
        frames = pendulum.Bind;
        pendulum.Solver.Step(input, frames);
    }
    EXPECT_GT(TipOf(frames, 1).x, 0.005f);
}

TEST(SwingChainSolver, ALongCallTakesFourStepsAndDropsTheRest)
{
    EXPECT_EQ(SwingChainSolver::kMostStepsPerCall, 4u);
    const std::vector<Matrix4x4> moved{FrameAt(Vector3()), FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    Pendulum longCall(LooseSettings());
    Pendulum shortCalls(LooseSettings());
    const std::vector<Matrix4x4> afterLongCall = longCall.Step(moved, 0.25f);
    std::vector<Matrix4x4> afterShortCalls;
    for (int call = 0; call < 4; ++call)
        afterShortCalls = shortCalls.Step(moved, kStep);
    EXPECT_EQ(std::memcmp(afterLongCall.data(), afterShortCalls.data(), moved.size() * sizeof(Matrix4x4)), 0);
    // The dropped time does not come back in the next call.
    const std::vector<Matrix4x4> nextLong = longCall.Step(moved, kStep);
    const std::vector<Matrix4x4> nextShort = shortCalls.Step(moved, kStep);
    EXPECT_EQ(std::memcmp(nextLong.data(), nextShort.data(), moved.size() * sizeof(Matrix4x4)), 0);
}

TEST(SwingChainSolver, GravityActsOnlyAgainstTheAuthoredPose)
{
    const Vector3 gravity(0.0f, -9.81f, 0.0f);
    // The authored pose holds the joint level; the gravity that this pose holds does not pull it down.
    const std::vector<Matrix4x4> level{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f))};
    const Vector3 sidewaysTip(0.3f, 0.0f, 0.0f);
    const std::vector<SwingJointRun> chains{ChainOf({1}, sidewaysTip, LooseSettings())};
    SwingChainSolver authored;
    authored.Bind(level, chains, {}, {}, 10.0f, 1.0f);
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 60; ++call)
    {
        frames = level;
        SwingStepInput input;
        input.Gravity = gravity;
        input.Seconds = kStep;
        authored.Step(input, frames);
    }
    EXPECT_LT((TipOf(frames, 1, sidewaysTip) - TipOf(level, 1, sidewaysTip)).Length(), 1.0e-4f);

    Pendulum raised(LooseSettings());
    const std::vector<Matrix4x4> sideways{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f), TurnAboutZ(90.0f))};
    for (int call = 0; call < 60; ++call)
        frames = raised.Step(sideways, kStep, gravity);
    EXPECT_LT(TipOf(frames, 1).y, TipOf(sideways, 1).y - 0.01f);
}

// The authored pose holds the gravity of the character upright. When the character lies on its side, the gravity in
// its space points along X and pulls the hanging tip that way.
TEST(SwingChainSolver, GravityOfATurnedCharacterPullsTheHangingTip)
{
    Pendulum hanging(LooseSettings());
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 60; ++call)
        frames = hanging.Step(hanging.Bind, kStep, Vector3(9.81f, 0.0f, 0.0f));
    EXPECT_GT(TipOf(frames, 1).x, TipOf(hanging.Bind, 1).x + 0.01f);
}

TEST(SwingChainSolver, WindPushesTheChainDownwind)
{
    Pendulum pendulum(LooseSettings());
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 60; ++call)
        frames = pendulum.Step(pendulum.Bind, kStep, kNoGravity, Vector3(10.0f, 0.0f, 0.0f));
    EXPECT_GT(TipOf(frames, 1).x, TipOf(pendulum.Bind, 1).x + 0.01f);
}

// The three cases of the reference model of these rules: two joints 0.2 m apart, linked, tips 0.3 m below them.
// Rows: the model's two particles after a frame of 1/60 s.
struct ReferenceRow
{
    int Frame;
    Vector3 First;
    Vector3 Second;
};

struct ReferencePair
{
    std::vector<Matrix4x4> Bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f)),
                                FrameAt(Vector3(0.2f, 1.0f, 0.0f))};
    std::vector<SwingJointRun> Chains;
    SwingChainSolver Solver;

    explicit ReferencePair(const BodyShape& shape)
    {
        SwingSettings settings;
        settings.SwingPeriodSeconds = 0.5f;
        settings.SettlingHalfLifeSeconds = 0.2f;
        settings.SideStiffness = 0.5f;
        settings.SideSlack = 0.1f;
        settings.ThicknessMillimeters = 10.0f;
        settings.LargestSwingDegrees = 89.0f;
        Chains = {ChainOf({1}, kTip, settings), ChainOf({2}, kTip, settings)};
        const std::vector<SwingSideLink> links{SwingSideLink{0, 1}};
        const std::vector<BodyShape> shapes{shape};
        Solver.Bind(Bind, Chains, links, shapes, 1.0f, 1.0f);
    }

    std::vector<Matrix4x4> Step(const std::vector<Matrix4x4>& animated,
                                const Matrix4x4& lastCharacterFrame = Matrix4x4::Identity())
    {
        std::vector<Matrix4x4> frames = animated;
        SwingStepInput input;
        input.Gravity = kNoGravity;
        input.Seconds = kStep;
        input.LastCharacterFrame = lastCharacterFrame;
        Solver.Step(input, frames);
        return frames;
    }
};

BodyShape FarCapsule()
{
    BodyShape far;
    far.Start = Vector3(5.0f, 5.0f, 5.0f);
    far.End = Vector3(5.0f, 6.0f, 5.0f);
    far.RadiusMeters = 0.05f;
    return far;
}

// Largest distance between drawn tips and the model's particles, meters, for `drawn` at the rows' frames.
float LargestDifference(const std::vector<std::vector<Matrix4x4>>& drawnByFrame, const std::vector<ReferenceRow>& rows)
{
    float largest = 0.0f;
    for (const ReferenceRow& row : rows)
    {
        const std::vector<Matrix4x4>& frames = drawnByFrame[static_cast<size_t>(row.Frame)];
        largest = std::max(largest, (TipOf(frames, 1) - row.First).Length());
        largest = std::max(largest, (TipOf(frames, 2) - row.Second).Length());
    }
    return largest;
}

TEST(SwingChainSolver, AJerkedPairMovesAsTheReferenceModel)
{
    const std::vector<ReferenceRow> rows{
        {1, Vector3(0.093537310f, 0.782346244f, 0.0f), Vector3(0.293537310f, 0.782346244f, 0.0f)},
        {5, Vector3(0.183273556f, 0.723639842f, 0.0f), Vector3(0.383273556f, 0.723639842f, 0.0f)},
        {19, Vector3(0.402552765f, 0.718072828f, 0.0f), Vector3(0.602552765f, 0.718072828f, 0.0f)}};
    const Vector3 jerk(0.3f, 0.0f, 0.0f);
    for (const bool asCharacterMotion : {false, true})
    {
        ReferencePair pair(FarCapsule());
        // Call n + 1 draws the state after n frames, so index n holds the frames of call n + 1.
        std::vector<std::vector<Matrix4x4>> drawn(1);
        for (int call = 1; call <= 20; ++call)
        {
            if (asCharacterMotion)
            {
                // The character moves by the jerk; in its space the joints stay and the drawn tips are shifted back.
                const Matrix4x4 last = call == 1 ? Matrix4x4::Translation(Vector3() - jerk) : Matrix4x4::Identity();
                std::vector<Matrix4x4> frames = pair.Step(pair.Bind, last);
                for (Matrix4x4& frame : frames)
                    frame = Matrix4x4::Translation(jerk) * frame;
                drawn.push_back(frames);
            }
            else
            {
                drawn.push_back(pair.Step({pair.Bind[0], FrameAt(Vector3(0.3f, 1.0f, 0.0f)),
                                           FrameAt(Vector3(0.5f, 1.0f, 0.0f))}));
            }
        }
        drawn.erase(drawn.begin(), drawn.begin() + 2);
        drawn.insert(drawn.begin(), std::vector<Matrix4x4>());
        const float largest = LargestDifference(drawn, rows);
        RecordProperty(asCharacterMotion ? "motion_largest_difference_um" : "largest_difference_um",
                       static_cast<int>(largest * 1.0e6f));
        EXPECT_LT(largest, 5.0e-5f) << (asCharacterMotion ? "as character motion" : "as animation");
    }
}

TEST(SwingChainSolver, APairPushedOnABarMovesAsTheReferenceModel)
{
    // The bar is clear of the animated place; the swing past it meets the bar at the rows of frames 11 and 39.
    ReferencePair pair(CapsuleAlongZ(kOnTheSwingPath, 0.04f));
    const Vector3 down(0.0f, -1.0f, 0.0f);
    const Quaternion turn = RotationBetweenDirections(down, Vector3(0.26f, -0.15f, 0.0f).Normalize());
    const std::vector<Matrix4x4> turned{pair.Bind[0], FrameAt(Vector3(0.0f, 1.0f, 0.0f), turn),
                                       FrameAt(Vector3(0.2f, 1.0f, 0.0f), turn)};
    std::vector<std::vector<Matrix4x4>> drawn(1);
    for (int call = 1; call <= 40; ++call)
        drawn.push_back(pair.Step(turned));
    drawn.erase(drawn.begin(), drawn.begin() + 2);
    drawn.insert(drawn.begin(), std::vector<Matrix4x4>());
    const std::vector<ReferenceRow> rows{
        {1, Vector3(0.007026053f, 0.700082287f, 0.0f), Vector3(0.207026053f, 0.700082287f, 0.0f)},
        {11, Vector3(0.272967709f, 0.875546677f, 0.0f), Vector3(0.493501968f, 0.937898511f, 0.0f)},
        {39, Vector3(0.272783224f, 0.875142831f, 0.0f), Vector3(0.479460977f, 0.890905719f, 0.0f)}};
    const float largest = LargestDifference(drawn, rows);
    RecordProperty("largest_difference_um", static_cast<int>(largest * 1.0e6f));
    EXPECT_LT(largest, 5.0e-5f);
}

TEST(SwingChainSolver, ATeleportResetsLikeTheReferenceModel)
{
    ReferencePair pair(FarCapsule());
    const std::vector<Matrix4x4> moved{pair.Bind[0], FrameAt(Vector3(0.3f, 1.0f, 0.0f)),
                                       FrameAt(Vector3(0.5f, 1.0f, 0.0f))};
    std::vector<std::vector<Matrix4x4>> drawn(1);
    for (int call = 1; call <= 3; ++call)
        drawn.push_back(pair.Step(moved));
    // The character moves 1.5 m in one call, more than the reset distance of 1 m.
    drawn.push_back(pair.Step(moved, Matrix4x4::Translation(Vector3(0.0f, 0.0f, -1.5f))));
    const std::vector<std::vector<Matrix4x4>> beforeJump{{}, {}, drawn[3]};
    const std::vector<ReferenceRow> lagging{
        {2, Vector3(0.106401136f, 0.770828711f, 0.0f), Vector3(0.306401136f, 0.770828711f, 0.0f)}};
    const std::vector<std::vector<Matrix4x4>> afterJump{{}, {}, {}, {}, drawn[4]};
    const std::vector<ReferenceRow> reset{{4, Vector3(0.3f, 0.7f, 0.0f), Vector3(0.5f, 0.7f, 0.0f)}};
    const float largest = std::max(LargestDifference(beforeJump, lagging), LargestDifference(afterJump, reset));
    RecordProperty("largest_difference_um", static_cast<int>(largest * 1.0e6f));
    EXPECT_LT(largest, 5.0e-5f);
}

TEST(SwingChainSolver, TheAllocationCounterSeesAnAllocation)
{
    GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
    void* const memory = ::operator new[](64);
    const uint64_t observed = allocations.Count();
    ::operator delete[](memory);
    EXPECT_GE(observed, 1u) << "the counter saw no allocation, so a count of 0 below proves nothing";
}

TEST(SwingChainSolver, AStepAllocatesNothingAfterTheBind)
{
    // Thirteen chains of five joints under one root, and twelve capsules on the root.
    std::vector<Matrix4x4> bind{FrameAt(Vector3())};
    std::vector<SwingJointRun> chains;
    for (uint32_t chain = 0; chain < 13; ++chain)
    {
        std::vector<uint32_t> joints;
        for (uint32_t depth = 0; depth < 5; ++depth)
        {
            joints.push_back(static_cast<uint32_t>(bind.size()));
            bind.push_back(FrameAt(Vector3(0.05f * static_cast<float>(chain), 1.6f - 0.1f * static_cast<float>(depth), -0.1f)));
        }
        chains.push_back(ChainOf(joints, Vector3(0.0f, -0.1f, 0.0f), SwingSettingsForKind(SwingKind::Braid)));
    }
    std::vector<SwingSideLink> links;
    for (uint32_t chain = 0; chain + 1 < 13; ++chain)
        links.push_back(SwingSideLink{chain, chain + 1});
    std::vector<BodyShape> shapes(12);
    for (size_t index = 0; index < shapes.size(); ++index)
    {
        shapes[index].Joint = 0;
        shapes[index].Start = Vector3(0.0f, 0.1f * static_cast<float>(index), 0.0f);
        shapes[index].End = Vector3(0.6f, 0.1f * static_cast<float>(index), 0.0f);
        shapes[index].RadiusMeters = 0.05f;
    }
    SwingChainSolver solver;
    solver.Bind(bind, chains, links, shapes, 2.0f, 1.0f);
    std::vector<Matrix4x4> frames = bind;
    SwingStepInput input;
    input.Seconds = kStep;
    input.LastCharacterFrame = Matrix4x4::Translation(Vector3(0.01f, 0.0f, 0.0f));
    for (int call = 0; call < 4; ++call)
    {
        frames = bind;
        solver.Step(input, frames);
    }
    GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
    for (int call = 0; call < 300; ++call)
    {
        std::copy(bind.begin(), bind.end(), frames.begin());
        solver.Step(input, frames);
    }
    EXPECT_EQ(allocations.Count(), 0u);
}

// The places and wake of a pendulum with a sphere, a thickness and wind, run in a space of `unitsPerMeter` units.
struct UnitTrace
{
    std::vector<Vector3> TipsInMeters;
    std::vector<bool> Moved;
};

UnitTrace PendulumIn(float unitsPerMeter, const BodyShape& sphere)
{
    SwingSettings settings = LooseSettings();
    settings.ThicknessMillimeters = 40.0f;
    const std::vector<Matrix4x4> bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f) * unitsPerMeter)};
    const std::vector<SwingJointRun> chains{ChainOf({1}, kTip * unitsPerMeter, settings)};
    SwingChainSolver solver;
    solver.Bind(bind, chains, {}, std::vector<BodyShape>{sphere}, 10.0f * unitsPerMeter, unitsPerMeter);
    UnitTrace trace;
    for (int call = 0; call < 400; ++call)
    {
        // The joint shakes for half a second and then holds still; a light wind starts at call 390.
        const float side = call < 30 ? 0.2f * std::sin(static_cast<float>(call) * 0.3f) : 0.0f;
        std::vector<Matrix4x4> frames{FrameAt(Vector3()), FrameAt(Vector3(side, 1.0f, 0.0f) * unitsPerMeter)};
        SwingStepInput input;
        input.Gravity = Vector3(0.0f, -9.81f, 0.0f) * unitsPerMeter;
        input.Wind = Vector3(call >= 390 ? 0.005f : 0.0f, 0.0f, 0.0f) * unitsPerMeter;
        input.Seconds = kStep;
        trace.Moved.push_back(solver.Step(input, frames));
        trace.TipsInMeters.push_back(TipOf(frames, 1, kTip * unitsPerMeter) * (1.0f / unitsPerMeter));
    }
    return trace;
}

// A pendulum in centimeters swings, sleeps and stays asleep in a light wind as the same pendulum in meters: the
// thickness and the sphere are in meters, and so are the move at rest and the change of wind that wakes a chain.
TEST(SwingChainSolver, APendulumInCentimetersMovesAsOneInMeters)
{
    BodyShape sphere;
    sphere.Kind = BodyShapeKind::Sphere;
    sphere.Joint = 0;
    sphere.Start = Vector3(0.12f, 0.7f, 0.0f);
    sphere.RadiusMeters = 0.06f;
    BodyShape farSphere = sphere;
    farSphere.Start = Vector3(5.0f, 0.0f, 0.0f);
    const UnitTrace meters = PendulumIn(1.0f, sphere);
    const UnitTrace centimeters = PendulumIn(100.0f, sphere);
    const UnitTrace free = PendulumIn(1.0f, farSphere);
    float bite = 0.0f;
    for (size_t call = 0; call < meters.Moved.size(); ++call)
        bite = std::max(bite, (meters.TipsInMeters[call] - free.TipsInMeters[call]).Length());
    EXPECT_GT(bite, 0.01f);
    EXPECT_FALSE(meters.Moved[389]);
    EXPECT_FALSE(meters.Moved.back());
    for (size_t call = 0; call < meters.Moved.size(); ++call)
    {
        EXPECT_EQ(centimeters.Moved[call], meters.Moved[call]) << "call " << call;
        EXPECT_LT((centimeters.TipsInMeters[call] - meters.TipsInMeters[call]).Length(), 1.0e-3f) << "call " << call;
    }
}

} // namespace

// A swing period shorter than one fixed step swings as one fixed step: a period of 0 comes to rest on the animated pose.
TEST(SwingChainSolver, ASwingPeriodOfZeroRestsOnTheAnimatedPose)
{
    SwingSettings settings = LooseSettings();
    settings.SwingPeriodSeconds = 0.0f;
    Pendulum pendulum(settings);
    const std::vector<Matrix4x4> turned{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f), TurnAboutZ(60.0f))};
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 120; ++call)
        frames = pendulum.Step(turned);
    EXPECT_LT((TipOf(frames, 1) - TipOf(turned, 1)).Length(), 1.0e-3f);
}

TEST(SwingChainSolver, AWeightDrawsThatShareOfEachTurnAndKeepsTheSwing)
{
    // Two joints, so that the drawn head of the second joint shows the length of the first link.
    const std::vector<Matrix4x4> bind{FrameAt(Vector3()), FrameAt(Vector3(0.0f, 1.0f, 0.0f)),
                                      FrameAt(Vector3(0.0f, 0.7f, 0.0f))};
    SwingSettings half = LooseSettings();
    half.Weight = 0.5f;
    SwingChainSolver full;
    SwingChainSolver halved;
    full.Bind(bind, std::vector<SwingJointRun>{ChainOf({1, 2}, kTip, LooseSettings())}, {}, {}, 10.0f, 1.0f);
    halved.Bind(bind, std::vector<SwingJointRun>{ChainOf({1, 2}, kTip, half)}, {}, {}, 10.0f, 1.0f);
    const Quaternion turn = TurnAboutZ(60.0f);
    const std::vector<Matrix4x4> turned{bind[0], FrameAt(Vector3(0.0f, 1.0f, 0.0f), turn),
                                        FrameAt(Vector3(0.0f, 1.0f, 0.0f) + turn.Rotate(Vector3(0.0f, -0.3f, 0.0f)), turn)};
    SwingStepInput input;
    input.Gravity = kNoGravity;
    input.Seconds = kStep;
    std::vector<Matrix4x4> fullFrames;
    std::vector<Matrix4x4> halfFrames;
    for (int call = 0; call < 20; ++call)
    {
        fullFrames = turned;
        halfFrames = turned;
        full.Step(input, fullFrames);
        halved.Step(input, halfFrames);
        const Vector3 animated = PositionOf(turned[2]) - PositionOf(turned[1]);
        const Vector3 halfLink = PositionOf(halfFrames[2]) - PositionOf(halfFrames[1]);
        const Vector3 fullLink = PositionOf(fullFrames[2]) - PositionOf(fullFrames[1]);
        EXPECT_NEAR(DegreesBetween(animated, halfLink), 0.5f * DegreesBetween(animated, fullLink), 0.01f) << call;
        EXPECT_NEAR(halfLink.Length(), 0.3f, 1.0e-5f) << call;
    }
    ASSERT_GT((TipOf(turned, 2) - TipOf(fullFrames, 2)).Length(), 0.01f) << "the chain does not swing";
    // The particles do not depend on the weight: at weight 1 the halved chain draws the full chain's frames.
    halved.SetChainSettings(0, LooseSettings());
    fullFrames = turned;
    halfFrames = turned;
    input.Seconds = 0.0f;
    full.Step(input, fullFrames);
    halved.Step(input, halfFrames);
    EXPECT_EQ(std::memcmp(fullFrames.data(), halfFrames.data(), fullFrames.size() * sizeof(Matrix4x4)), 0);
}

TEST(SwingChainSolver, ASleepingChainWakesWhenAShapeMovesOntoIt)
{
    // The chain sleeps where gravity holds it, turned 60 degrees; a sphere on the root joint is 5 m away. The root
    // joint then comes back, so the sphere lies on the resting tip and not on the animated tip.
    const Vector3 gravity(0.0f, -9.81f, 0.0f);
    const std::vector<Matrix4x4> turned = TurnedSixtyDegrees();
    Pendulum finder(LooseSettings());
    std::vector<Matrix4x4> frames;
    for (int call = 0; call < 600; ++call)
        frames = finder.Step(turned, kStep, gravity);
    const Vector3 restTip = TipOf(frames, 1);
    BodyShape sphere = SphereAt(restTip, 0.03f);
    sphere.Joint = 0;
    const float reach = sphere.RadiusMeters + LooseSettings().ThicknessMillimeters * 0.001f;
    Pendulum pendulum(LooseSettings(), {sphere});
    ASSERT_GT(TipDistanceFromCore(pendulum.Bind, sphere), reach);
    std::vector<Matrix4x4> away = turned;
    away[0] = FrameAt(Vector3(5.0f, 0.0f, 0.0f));
    for (int call = 0; call < 600; ++call)
        pendulum.Step(away, kStep, gravity);
    SwingStepInput input;
    input.Gravity = gravity;
    input.Seconds = kStep;
    std::vector<Matrix4x4> still = away;
    ASSERT_FALSE(pendulum.Solver.Step(input, still)) << "the chain does not sleep";
    for (int call = 0; call < 120; ++call)
        frames = pendulum.Step(turned, kStep, gravity);
    const Vector3 center = turned[0].TransformPoint(sphere.Start);
    EXPECT_GT((TipOf(frames, 1) - center).Length(), reach - 0.001f);
}

// The frames of 60 calls of a pendulum turned 60 degrees with `settings`.
std::vector<Matrix4x4> SwingOfTurnedPendulum(const SwingSettings& settings, std::vector<BodyShape> shapes = {},
                                             const Vector3& gravity = Vector3(0.0f, -9.81f, 0.0f))
{
    Pendulum pendulum(settings, std::move(shapes));
    std::vector<Matrix4x4> all;
    for (int call = 0; call < 60; ++call)
    {
        const std::vector<Matrix4x4> frames = pendulum.Step(TurnedSixtyDegrees(), kStep, gravity);
        all.insert(all.end(), frames.begin(), frames.end());
    }
    return all;
}

bool SameBits(const std::vector<Matrix4x4>& a, const std::vector<Matrix4x4>& b)
{
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(Matrix4x4)) == 0;
}

SwingSettings WithDegrees(float degrees)
{
    SwingSettings settings = LooseSettings();
    settings.LargestSwingDegrees = degrees;
    return settings;
}

SwingSettings WithGravityShare(float share)
{
    SwingSettings settings = LooseSettings();
    settings.GravityShare = share;
    return settings;
}

TEST(SwingChainSolver, ALargestSwingOutside0To180TakesTheNearestEnd)
{
    EXPECT_TRUE(SameBits(SwingOfTurnedPendulum(WithDegrees(370.0f)), SwingOfTurnedPendulum(WithDegrees(180.0f))));
    EXPECT_TRUE(SameBits(SwingOfTurnedPendulum(WithDegrees(-10.0f)), SwingOfTurnedPendulum(WithDegrees(0.0f))));
}

TEST(SwingChainSolver, AGravityShareOutside0To1TakesTheNearestEnd)
{
    EXPECT_TRUE(SameBits(SwingOfTurnedPendulum(WithGravityShare(3.0f)), SwingOfTurnedPendulum(WithGravityShare(1.0f))));
    EXPECT_TRUE(SameBits(SwingOfTurnedPendulum(WithGravityShare(-1.0f)), SwingOfTurnedPendulum(WithGravityShare(0.0f))));
}

TEST(SwingChainSolver, APlaneNormalCountsAsAUnitDirection)
{
    // A wall at x = 0.29 in the space of the character, as in APlaneKeepsAParticleOnItsSide.
    const BodyShape unit = PlaneThrough(Vector3(0.29f, 0.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f));
    const BodyShape longer = PlaneThrough(Vector3(0.29f, 0.0f, 0.0f), Vector3(-3.0f, 0.0f, 0.0f));
    const std::vector<Matrix4x4> unitSwing = SwingOfTurnedPendulum(LooseSettings(), {unit}, kNoGravity);
    ASSERT_FALSE(SameBits(unitSwing, SwingOfTurnedPendulum(LooseSettings(), {}, kNoGravity))) << "the wall is not met";
    EXPECT_TRUE(SameBits(SwingOfTurnedPendulum(LooseSettings(), {longer}, kNoGravity), unitSwing));
}

TEST(SwingChainSolver, ASettingThatIsNotFiniteTakesTheDefault)
{
    const SwingSettings defaults;
    using Field = float SwingSettings::*;
    for (const Field field : {&SwingSettings::SwingPeriodSeconds, &SwingSettings::SettlingHalfLifeSeconds,
                              &SwingSettings::LargestSwingDegrees, &SwingSettings::GravityShare,
                              &SwingSettings::ThicknessMillimeters, &SwingSettings::Weight})
    {
        SwingSettings expected = LooseSettings();
        expected.*field = defaults.*field;
        const std::vector<Matrix4x4> expectedSwing = SwingOfTurnedPendulum(expected, {FarCapsule()});
        for (const float value : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()})
        {
            SwingSettings authored = LooseSettings();
            authored.*field = value;
            EXPECT_TRUE(SameBits(SwingOfTurnedPendulum(authored, {FarCapsule()}), expectedSwing))
                << "value " << value << " of a field set to " << expected.*field;
        }
    }
}

TEST(SwingChainSolver, ATakenChainKeepsTheTimeTowardItsNextStep)
{
    // Calls of 1.5 steps leave half a step toward the next one; a new bind that takes the chain takes that time.
    Pendulum first(LooseSettings());
    const std::vector<Matrix4x4> turned = TurnedSixtyDegrees();
    for (int call = 0; call < 3; ++call)
        first.Step(turned, 1.5f * kStep);
    Pendulum second(LooseSettings());
    ASSERT_TRUE(second.Solver.TakeChain(0, first.Solver, 0));
    for (int call = 0; call < 4; ++call)
    {
        const std::vector<Matrix4x4> kept = first.Step(turned, 0.75f * kStep);
        const std::vector<Matrix4x4> taken = second.Step(turned, 0.75f * kStep);
        EXPECT_EQ(std::memcmp(kept.data(), taken.data(), kept.size() * sizeof(Matrix4x4)), 0) << "call " << call;
    }
}

TEST(SwingChainSolver, ASettingsEditWakesASleepingChain)
{
    // Without gravity share the turned chain sleeps on its animated pose; with all of it, gravity pulls it down.
    SwingSettings weightless = LooseSettings();
    weightless.GravityShare = 0.0f;
    Pendulum pendulum(weightless);
    const std::vector<Matrix4x4> turned = TurnedSixtyDegrees();
    const Vector3 gravity(0.0f, -9.81f, 0.0f);
    for (int call = 0; call < 300; ++call)
        pendulum.Step(turned, kStep, gravity);
    SwingStepInput input;
    input.Gravity = gravity;
    input.Seconds = kStep;
    std::vector<Matrix4x4> frames = turned;
    ASSERT_FALSE(pendulum.Solver.Step(input, frames)) << "the chain does not sleep";
    const Vector3 restTip = TipOf(frames, 1);
    pendulum.Solver.SetChainSettings(0, LooseSettings());
    frames = turned;
    EXPECT_TRUE(pendulum.Solver.Step(input, frames));
    for (int call = 0; call < 30; ++call)
        frames = pendulum.Step(turned, kStep, gravity);
    EXPECT_LT(TipOf(frames, 1).y, restTip.y - 0.01f);
}
