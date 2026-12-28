// The processors that pull, turn and end particles around a place: Attract, Orbit and the Collision sphere, anchored
// to the emitter, the world or a target slot, over the runtime without an engine.

#include "Mathematics/Matrix4x4.h"
#include "Memory/AllocationCountScope.h"
#include "ParticleRuntimeTestSupport.h"
#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include "Particles/Processors/ParticleAccelerationProcessor.h"
#include "Particles/Processors/ParticleAttractProcessor.h"
#include "Particles/Processors/ParticleCollisionProcessor.h"
#include "Particles/Processors/ParticleEmitBurstProcessor.h"
#include "Particles/Processors/ParticleEmitRateProcessor.h"
#include "Particles/Processors/ParticleEventProcessor.h"
#include "Particles/Processors/ParticleOrbitProcessor.h"
#include "Particles/Processors/ParticleShapeProcessor.h"

#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Particles;
using namespace GameEngine::Testing;
using Mathematics::Matrix4x4;
using Mathematics::Vector3;

namespace
{
constexpr float kTick = 1.0f / 60.0f;

void ExpectNear(const Vector3& actual, const Vector3& expected, float tolerance)
{
    EXPECT_NEAR(actual.x, expected.x, tolerance);
    EXPECT_NEAR(actual.y, expected.y, tolerance);
    EXPECT_NEAR(actual.z, expected.z, tolerance);
}

StackDocument WithAttract(StackDocument document, const ParticleAttractParameters& attract)
{
    Append(document, Processor(ParticleAttractProcessor(), attract));
    return document;
}

// What one tick of `attract` adds each second to the velocity of a particle at rest at `place`.
Vector3 PullAt(const Vector3& place, const ParticleAttractParameters& attract, const ParticleSimulationInput& input)
{
    ParticleRuntime runtime;
    runtime.Bind(Compile(WithAttract(Resting(place), attract)), 4);
    AdvanceFrames(runtime, input, 2);
    EXPECT_EQ(runtime.Count(), 1u);
    return runtime.Count() == 1 ? runtime.Channels().Velocities()[0] / kTick : Vector3{};
}

Vector3 PullAt(const Vector3& place, const ParticleAttractParameters& attract)
{
    return PullAt(place, attract, Input());
}

// Particles born in a sphere all the time, for effects that run for a while.
StackDocument Cloud(float rate)
{
    auto document = EmptyStack(3.0f);
    Append(document, Processor(ParticleEmitRateProcessor(), ParticleEmitRateParameters{.Rate = rate}));
    Append(document, Processor(ParticleShapeProcessor(), ParticleShapeParameters{.Radius = 1.0f}));
    return document;
}

// A target and an emitter that both move and turn at a constant speed, `seconds` into their way.
struct Moving
{
    Matrix4x4 Emitter;
    Matrix4x4 Target;
};

Moving MovingAt(double seconds)
{
    const auto t = static_cast<float>(seconds);
    return {At({0.5f * t, 0.0f, 0.0f}), At({3.0f - 2.0f * t, 1.0f + t, 0.0f})};
}

// Runs `stack` for one second at `rate` frames per second behind the emitter and the target of MovingAt.
std::vector<ParticleState> RunBehindMoving(const std::shared_ptr<const CompiledParticleStack>& stack, int rate)
{
    ParticleRuntime runtime;
    runtime.Bind(stack, 512);
    for (int frame = 0; frame <= rate; ++frame)
    {
        const Moving moving = MovingAt(static_cast<double>(frame) / rate);
        const std::array targets{TargetAt(moving.Target)};
        auto input = Input();
        input.Transform = &moving.Emitter;
        input.Targets = targets;
        // The first frame places both without letting time pass.
        runtime.Advance(input, frame == 0 ? 0.0 : 1.0 / rate);
    }
    return Snapshot(runtime);
}

void ExpectNearParticles(const std::vector<ParticleState>& actual, const std::vector<ParticleState>& expected,
                         float tolerance)
{
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t index = 0; index < actual.size(); ++index)
        ExpectNear(actual[index].Position, expected[index].Position, tolerance);
}

// A particle that a sphere of radius 0.5 at the origin meets, launched from `place` with `velocity`.
StackDocument Launched(const Vector3& place, const Vector3& velocity, ParticleCollisionParameters sphere)
{
    auto document = Resting(place);
    Append(document, Processor(ParticlePropertyProcessor(), SetVector(ParticleAttribute::Velocity, velocity),
                               ParticleStage::Birth));
    sphere.Source = ParticleCollisionSource::Sphere;
    sphere.SphereRadius = 0.5f;
    sphere.Radius = 0.0f;
    Append(document, Processor(ParticleCollisionProcessor(), sphere));
    return document;
}
} // namespace

TEST(ParticleAttract, EachFalloffGivesTheStrengthAtTheCoreAndItsShareBeyond)
{
    constexpr float kStrength = 8.0f;
    struct Case
    {
        ParticleFalloff Falloff;
        float Share; // At 4 units from the center, with a core of 1 and a radius of 10.
    };
    for (const Case& test : {Case{ParticleFalloff::Constant, 1.0f}, Case{ParticleFalloff::Linear, 6.0f / 9.0f},
                             Case{ParticleFalloff::Inverse, 0.25f}, Case{ParticleFalloff::InverseSquare, 0.0625f}})
    {
        SCOPED_TRACE(static_cast<int>(test.Falloff));
        const ParticleAttractParameters attract{
            .Strength = kStrength, .Falloff = test.Falloff, .Radius = 10.0f, .CoreRadius = 1.0f};
        ExpectNear(PullAt({4, 0, 0}, attract), {-kStrength * test.Share, 0, 0}, 1e-3f);
        ExpectNear(PullAt({0, 1, 0}, attract), {0, -kStrength, 0}, 1e-3f);
        ExpectNear(PullAt({0, 0, 0.5f}, attract), {0, 0, -kStrength * 0.5f}, 1e-3f);
        ExpectNear(PullAt({0, 0, 0}, attract), {}, 0.0f);
        ExpectNear(PullAt({10.5f, 0, 0}, attract), {}, 0.0f);
    }
}

TEST(ParticleAttract, ANegativeStrengthPushesAwayWithTheSameShares)
{
    const ParticleAttractParameters push{
        .Center = {1, 0, 0}, .Strength = -8.0f, .Falloff = ParticleFalloff::Inverse, .Radius = 10.0f, .CoreRadius = 1.0f};
    ExpectNear(PullAt({5, 0, 0}, push), {2, 0, 0}, 1e-3f);
    ExpectNear(PullAt({0.5f, 0, 0}, push), {-4, 0, 0}, 1e-3f);
}

TEST(ParticleAttract, ALinePullsAcrossItAndNotAlongIt)
{
    const ParticleAttractParameters line{.Shape = ParticleAttractShape::Line,
                                         .Center = {1, 100, 0},
                                         .Axis = {0, 3, 0},
                                         .Strength = 6.0f,
                                         .Radius = 5.0f};
    ExpectNear(PullAt({4, -7, 0}, line), {-6, 0, 0}, 1e-3f);
    ExpectNear(PullAt({1, -7, 0}, line), {}, 0.0f);
}

TEST(ParticleAttract, EachValueModeSetsTheStrength)
{
    const auto pull = [](const ParticleValue& strength)
    { return -PullAt({2, 0, 0}, ParticleAttractParameters{.Strength = strength}).x; };
    EXPECT_NEAR(pull(4.0f), 4.0f, 1e-3f);
    const float random = pull({2.0f, 6.0f});
    EXPECT_GT(random, 2.0f);
    EXPECT_LT(random, 6.0f);
    // The particle has no age in its first tick, so each curve gives its first key.
    EXPECT_NEAR(pull(ParticleValue::MakeCurve({{0.0f, 5.0f}, {1.0f, 9.0f}})), 5.0f, 1e-3f);
    ParticleValue between = ParticleValue::MakeCurve({{0.0f, 5.0f}, {1.0f, 5.0f}});
    between.Mode = ParticleValueMode::CurveRange;
    between.MaximumCurve = ParticleValue::MakeCurve({{0.0f, 7.0f}, {1.0f, 7.0f}}).MinimumCurve;
    const float blended = pull(between);
    EXPECT_GT(blended, 5.0f);
    EXPECT_LT(blended, 7.0f);
}

TEST(ParticleAttract, APulledParticleDoesNotSwingWider)
{
    // A pull that a tick cannot follow: a fast particle jumps over the center, and what it gains on the way in must
    // not be more than what it loses on the way out. Without drag, 20 seconds add every small gain up.
    struct Case
    {
        ParticleFalloff Falloff;
        float Strength, Start, CoreRadius;
        uint32 TicksPerSecond;
    };
    constexpr float kSeconds = 20.0f;
    constexpr float kWider = 1.5f;
    for (const auto& [falloff, strength, start, core, ticks] :
         {Case{ParticleFalloff::Constant, 100.0f, 0.5f, 0.001f, 60}, Case{ParticleFalloff::Constant, 500.0f, 0.5f, 0.001f, 60},
          Case{ParticleFalloff::Constant, 6300.0f, 4.6f, 0.25f, 60}, Case{ParticleFalloff::Constant, 1e7f, 0.5f, 0.001f, 60},
          Case{ParticleFalloff::Linear, 500.0f, 0.5f, 0.05f, 30}, Case{ParticleFalloff::Inverse, 1778.0f, 1.0f, 0.25f, 60},
          // 5 units per second squared at 3 units: a gravity well at the default tick rate.
          Case{ParticleFalloff::InverseSquare, 720.0f, 3.0f, 0.25f, 30},
          Case{ParticleFalloff::InverseSquare, 562.0f, 0.375f, 0.25f, 60}})
    {
        SCOPED_TRACE(testing::Message() << "falloff " << static_cast<int>(falloff) << ", strength " << strength
                                        << ", start " << start << ", core " << core << ", ticks " << ticks);
        ParticleRuntime runtime;
        auto document = WithAttract(Resting({start, 0, 0}), ParticleAttractParameters{.Strength = strength,
                                                                                      .Falloff = falloff,
                                                                                      .Radius = 1000.0f,
                                                                                      .CoreRadius = core});
        document.Lifetime = 2.0f * kSeconds;
        runtime.Bind(Compile(document), 4);
        auto input = Input();
        input.FixedFps = ticks;
        float widest = 0.0f;
        for (int frame = 0; frame < static_cast<int>(kSeconds / kFrame); ++frame)
        {
            runtime.Advance(input, kFrame);
            if (runtime.Count() == 1)
                widest = std::max(widest, runtime.Channels().Positions()[0].Length());
        }
        ASSERT_EQ(runtime.Count(), 1u);
        EXPECT_LE(widest, kWider * start);
    }
}

TEST(ParticleAttract, AForceGrowsWithItsStrengthUpToTheLimitOfTheTickRate)
{
    // At the edge of the core every falloff gives the whole strength. The limit is for one unit of distance and a tick
    // of one second, and goes with the square of the tick rate.
    constexpr float kMostSteady = 0.1f;
    constexpr float kMostWeakening = 0.02f;
    for (const auto falloff : {ParticleFalloff::Constant, ParticleFalloff::Linear, ParticleFalloff::Inverse,
                               ParticleFalloff::InverseSquare})
        for (const uint32 ticks : {30u, 60u})
            for (const float sign : {1.0f, -1.0f})
                for (const float share : {0.95f, 1.05f})
                {
                    SCOPED_TRACE(testing::Message() << "falloff " << static_cast<int>(falloff) << ", " << ticks
                                                    << " ticks, " << sign * share << " of the limit");
                    const bool weakens = sign > 0.0f && falloff != ParticleFalloff::Constant;
                    const float limit = (weakens ? kMostWeakening : kMostSteady) * static_cast<float>(ticks * ticks);
                    auto input = Input();
                    input.FixedFps = ticks;
                    ParticleRuntime runtime;
                    runtime.Bind(Compile(WithAttract(Resting({1, 0, 0}),
                                                     ParticleAttractParameters{.Strength = sign * share * limit,
                                                                               .Falloff = falloff,
                                                                               .Radius = 10.0f,
                                                                               .CoreRadius = 1.0f})),
                                 4);
                    runtime.Advance(input, 1.0 / ticks);
                    runtime.Advance(input, 1.0 / ticks);
                    ASSERT_EQ(runtime.Count(), 1u);
                    const float given = -runtime.Channels().Velocities()[0].x * static_cast<float>(ticks);
                    EXPECT_NEAR(given, sign * std::min(share, 1.0f) * limit, 1e-3f * limit);
                }
}

TEST(ParticleAttract, NoneOfManyFallingParticlesSwingsFarOut)
{
    // What a pull that weakens outward adds at the center shows on a few of the ways through it, so many particles
    // fall from places between 2 and 4 units. At one and a half times the limit some of them already swing too far.
    constexpr uint32 kParticles = 100;
    constexpr float kWider = 1.35f;
    for (const float strength : {100.0f, 200.0f, 400.0f})
    {
        SCOPED_TRACE(strength);
        auto document = EmptyStack(40.0f);
        Append(document, Processor(ParticleEmitBurstProcessor(), ParticleEmitBurstParameters{.Count = kParticles}));
        auto position = SetVector(ParticleAttribute::Position, {});
        position.Value[0] = {2.0f, 4.0f};
        Append(document, Processor(ParticlePropertyProcessor(), position, ParticleStage::Birth));
        ParticleRuntime runtime;
        runtime.Bind(Compile(WithAttract(document, ParticleAttractParameters{.Strength = strength,
                                                                             .Falloff = ParticleFalloff::InverseSquare,
                                                                             .Radius = 1000.0f})),
                     kParticles);
        AdvanceFrames(runtime, Input(), 1);
        ASSERT_EQ(runtime.Count(), kParticles);
        // No particle dies, so each keeps its index.
        const auto positions = runtime.Channels().Positions();
        const std::vector<Vector3> starts(positions.begin(), positions.begin() + kParticles);
        for (int frame = 0; frame < 1200; ++frame)
        {
            AdvanceFrames(runtime, Input(), 1);
            for (uint32 index = 0; index < kParticles; ++index)
                ASSERT_LE(positions[index].Length(), kWider * starts[index].Length()) << "frame " << frame;
        }
    }
}

TEST(ParticleAttract, OneLongFrameDoesNotFlingAParticle)
{
    // Without a fixed tick rate a tick is as long as its frame. The particle reaches the core after 0.9 seconds, and
    // each run has its long frame at another moment around that.
    constexpr int kRate = 144;
    constexpr float kStart = 3.0f;
    const auto stack = Compile(WithAttract(Resting({kStart, 0, 0}),
                                           ParticleAttractParameters{.Strength = 720.0f, .Falloff = ParticleFalloff::InverseSquare}));
    auto input = Input();
    input.FixedFps = 0;
    for (const double longFrame : {0.02, 0.03, 0.1})
        for (int late = kRate * 3 / 4; late < kRate * 5 / 4; ++late)
        {
            SCOPED_TRACE(testing::Message() << "frame " << late << " takes " << longFrame << " s");
            ParticleRuntime runtime;
            runtime.Bind(stack, 4);
            float widest = 0.0f;
            for (int frame = 0; frame < 4 * kRate; ++frame)
            {
                runtime.Advance(input, frame == late ? longFrame : 1.0 / kRate);
                ASSERT_EQ(runtime.Count(), 1u);
                widest = std::max(widest, runtime.Channels().Positions()[0].Length());
            }
            ASSERT_LE(widest, 1.5f * kStart);
        }
}

TEST(ParticleAttract, APushGivesNoMoreSpeedThanItsFieldHolds)
{
    constexpr float kStrength = 10000.0f;
    constexpr float kCore = 0.25f;
    // The work of an inverse square push from the core's edge outward.
    const float most = std::sqrt(2.0f * kStrength * kCore);
    const auto stack = Compile(WithAttract(Resting({kCore, 0, 0}), ParticleAttractParameters{.Strength = -kStrength,
                                                                                             .Falloff = ParticleFalloff::InverseSquare,
                                                                                             .Radius = 1000.0f,
                                                                                             .CoreRadius = kCore}));
    for (const uint32 ticks : {30u, 60u, 240u})
    {
        SCOPED_TRACE(ticks);
        ParticleRuntime runtime;
        runtime.Bind(stack, 4);
        auto input = Input();
        input.FixedFps = ticks;
        AdvanceFrames(runtime, input, 300);
        ASSERT_EQ(runtime.Count(), 1u);
        const float speed = runtime.Channels().Velocities()[0].Length();
        EXPECT_LE(speed, most);
        EXPECT_GT(speed, 0.25f * most);
    }
}

TEST(ParticleAttract, ABornParticleIsPulledFromItsFirstWholeTickOn)
{
    ParticleRuntime runtime;
    runtime.Bind(Compile(WithAttract(Resting({3, 0, 0}), ParticleAttractParameters{.Strength = 60.0f})), 4);
    AdvanceFrames(runtime, Input(), 1);
    ASSERT_EQ(runtime.Count(), 1u);
    ExpectNear(runtime.Channels().Velocities()[0], {}, 0.0f);
    AdvanceFrames(runtime, Input(), 1);
    ExpectNear(runtime.Channels().Velocities()[0], {-1, 0, 0}, 1e-4f);
}

TEST(ParticleAttract, AWorldAnchorKeepsItsPlaceFarFromTheWorldOrigin)
{
    // The emitter's sector corner is 300 km out; the center is 3 m from the particle.
    auto input = Input();
    input.SimulationOrigin = {307200.0, 0.0, 0.0};
    const Matrix4x4 emitter = At({10, 0, 0});
    input.Transform = &emitter;
    const ParticleAttractParameters attract{
        .Anchor = ParticleAnchor::World, .Center = {307213.0f, 0, 0}, .Strength = 5.0f, .Radius = 4.0f};
    ExpectNear(PullAt({}, attract, input), {5, 0, 0}, 1e-3f);
}

TEST(ParticleAttract, LocalSpaceMeasuresInWorldUnits)
{
    // Turned a quarter about Y and three times as large: the local X axis is the world's -Z.
    const Matrix4x4 emitter(glm::scale(glm::rotate(glm::translate(glm::mat4(1.0f), glm::vec3(5, 0, 0)),
                                                   glm::radians(90.0f), glm::vec3(0, 1, 0)),
                                       glm::vec3(3.0f)));
    auto input = Input();
    input.Transform = &emitter;
    input.LocalSpace = true;
    const std::array targets{TargetAt(At({5, 0, 0}))};
    input.Targets = targets;
    // 2 local units are 6 world units: beyond a radius of 5, and at a third of the strength with a core of 2.
    ParticleAttractParameters attract{.Anchor = ParticleAnchor::Target1,
                                      .Strength = 9.0f,
                                      .Falloff = ParticleFalloff::Inverse,
                                      .Radius = 7.0f,
                                      .CoreRadius = 2.0f};
    // 3 world units per second squared are 1 local unit per second squared.
    ExpectNear(PullAt({2, 0, 0}, attract, input), {-1, 0, 0}, 1e-3f);
    attract.Radius = 5.0f;
    ExpectNear(PullAt({2, 0, 0}, attract, input), {}, 0.0f);
}

TEST(ParticleAttract, A2DEmitterMeasuresOnItsPlane)
{
    auto input = Input();
    input.Planar = true;
    const Matrix4x4 emitter = At({0, 0, 2});
    input.Transform = &emitter;
    const std::array targets{TargetAt(At({3, 0, -40}))};
    input.Targets = targets;
    const ParticleAttractParameters attract{.Anchor = ParticleAnchor::Target1, .Strength = 4.0f, .Radius = 5.0f};
    ExpectNear(PullAt({}, attract, input), {4, 0, 0}, 1e-3f);
}

TEST(ParticleAttract, ASeedGivesTheSameParticlesAndAnotherSeedOthers)
{
    const auto stack = Compile(WithAttract(Cloud(120.0f), ParticleAttractParameters{.Strength = {2.0f, 20.0f}}));
    const auto run = [&stack](uint32 seed)
    {
        ParticleRuntime runtime;
        runtime.Bind(stack, 512);
        auto input = Input();
        input.Seed = seed;
        AdvanceFrames(runtime, input, 120);
        return Snapshot(runtime);
    };
    const auto first = run(7);
    ASSERT_GT(first.size(), 100u);
    ExpectSameParticles(run(7), first);
    EXPECT_NE(run(8).front().Velocity.x, first.front().Velocity.x);
}

TEST(ParticleTargets, AStackNamesTheSlotsThatItsActiveProcessorsFollow)
{
    auto document = Cloud(10.0f);
    EXPECT_EQ(Compile(document)->TargetSlots, 0u);
    Append(document, Processor(ParticleAttractProcessor(), ParticleAttractParameters{.Anchor = ParticleAnchor::Target2}));
    Append(document, Processor(ParticleOrbitProcessor(), ParticleOrbitParameters{.Anchor = ParticleAnchor::Target4}));
    auto off = Processor(ParticleAttractProcessor(), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1});
    off.Enabled = false;
    Append(document, std::move(off));
    // A plane has no anchor, whatever the hidden field holds.
    ParticleCollisionParameters collision{.Anchor = ParticleAnchor::Target3};
    const uint32 id = Append(document, Processor(ParticleCollisionProcessor(), collision));
    EXPECT_EQ(Compile(document)->TargetSlots, 0b1010u);
    FindProcessor(document, id)->Params<ParticleCollisionParameters>().Source = ParticleCollisionSource::Sphere;
    EXPECT_EQ(Compile(document)->TargetSlots, 0b1110u);
}

TEST(ParticleTargets, ASlotWithNoEntityLeavesTheParticlesAlone)
{
    auto document = WithAttract(Resting({3, 0, 0}), ParticleAttractParameters{.Anchor = ParticleAnchor::Target2});
    Append(document, Processor(ParticleOrbitProcessor(),
                               ParticleOrbitParameters{.Axial = 5.0f, .Anchor = ParticleAnchor::Target2}));
    Append(document, Processor(ParticleCollisionProcessor(),
                               ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                           .KillOnContact = true,
                                                           .Anchor = ParticleAnchor::Target2,
                                                           .SphereRadius = 100.0f}));
    const std::array<ParticleTargetInput, 1> onlyTheFirst{TargetAt(At({}))};
    const std::array<ParticleTargetInput, 2> secondEmpty{TargetAt(At({})), ParticleTargetInput{}};
    for (const std::span<const ParticleTargetInput> targets :
         {std::span<const ParticleTargetInput>{}, std::span<const ParticleTargetInput>{onlyTheFirst},
          std::span<const ParticleTargetInput>{secondEmpty}})
    {
        ParticleRuntime runtime;
        runtime.Bind(Compile(document), 4);
        auto input = Input();
        input.Targets = targets;
        AdvanceFrames(runtime, input, 10);
        ASSERT_EQ(runtime.Count(), 1u);
        ExpectNear(runtime.Channels().Positions()[0], {3, 0, 0}, 0.0f);
    }
}

TEST(ParticleTargets, TheCenterAndTheAxisTurnAndScaleWithTheTarget)
{
    // A quarter turn about Z and twice the size: the target's X axis is the world's Y.
    const Matrix4x4 hand(glm::scale(glm::rotate(glm::translate(glm::mat4(1.0f), glm::vec3(10, 0, 0)), glm::radians(90.0f),
                                                glm::vec3(0, 0, 1)),
                                    glm::vec3(2.0f)));
    const std::array targets{ParticleTargetInput{}, TargetAt(hand)};
    auto input = Input();
    input.Targets = targets;
    const ParticleAttractParameters palm{
        .Anchor = ParticleAnchor::Target2, .Center = {1, 0, 0}, .Strength = 6.0f, .Radius = 20.0f};
    ExpectNear(PullAt({10, 8, 0}, palm, input), {0, -6, 0}, 1e-3f);
    const ParticleAttractParameters staff{.Anchor = ParticleAnchor::Target2,
                                          .Shape = ParticleAttractShape::Line,
                                          .Axis = {1, 0, 0},
                                          .Strength = 6.0f,
                                          .Radius = 20.0f};
    ExpectNear(PullAt({3, 50, 0}, staff, input), {6, 0, 0}, 1e-3f);
}

TEST(ParticleTargets, ATargetScaledToNothingHasAPlaceAndNoAxis)
{
    const std::array targets{TargetAt(Matrix4x4(glm::scale(At({5, 0, 0}).GetGLM(), glm::vec3(0.0f))))};
    auto input = Input();
    input.Targets = targets;
    ParticleAttractParameters attract{.Anchor = ParticleAnchor::Target1, .Strength = 4.0f};
    ExpectNear(PullAt({3, 2, 0}, attract, input), Vector3{2, -2, 0}.Normalize() * 4.0f, 1e-3f);
    attract.Shape = ParticleAttractShape::Line;
    ExpectNear(PullAt({3, 2, 0}, attract, input), {}, 0.0f);

    auto document = Resting({3, 2, 0});
    Append(document, Processor(ParticleOrbitProcessor(), ParticleOrbitParameters{.Radial = 5.0f,
                                                                                 .Tangential = 5.0f,
                                                                                 .Axial = 5.0f,
                                                                                 .Anchor = ParticleAnchor::Target1}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    AdvanceFrames(runtime, input, 2);
    ASSERT_EQ(runtime.Count(), 1u);
    ExpectNear(runtime.Channels().Velocities()[0], {}, 0.0f);
}

TEST(ParticleOrbit, AnEmitterScaledFlatStillTurnsItsParticles)
{
    // The scale leaves the X axis no direction in the world: a pull to that line does nothing. An orbit turns around the
    // world's Y axis, and in Local Space around the axis itself.
    const Matrix4x4 flat(glm::scale(At({}).GetGLM(), glm::vec3(0.0f, 1.0f, 1.0f)));
    auto input = Input();
    input.Transform = &flat;
    for (const bool local : {false, true})
    {
        SCOPED_TRACE(local ? "Local Space" : "world space");
        input.LocalSpace = local;
        const Vector3 place = local ? Vector3{0, 1, 0} : Vector3{0, 0, 1};
        ExpectNear(PullAt(place, {.Shape = ParticleAttractShape::Line, .Axis = {1, 0, 0}, .Strength = 4.0f}, input), {}, 0.0f);
        auto document = Resting(place);
        Append(document, Processor(ParticleOrbitProcessor(),
                                   ParticleOrbitParameters{.Axis = {1, 0, 0}, .Radial = 0.0f, .Tangential = 6.0f}));
        ParticleRuntime runtime;
        runtime.Bind(Compile(document), 4);
        AdvanceFrames(runtime, input, 2);
        ASSERT_EQ(runtime.Count(), 1u);
        ExpectNear(runtime.Channels().Velocities()[0], (local ? Vector3{0, 0, 6} : Vector3{6, 0, 0}) * kTick, 1e-4f);
    }
}

TEST(ParticleTargets, AMovingTargetGivesTheSameParticlesAtEveryDisplayRate)
{
    auto document = WithAttract(Cloud(120.0f), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1,
                                                                         .Strength = 30.0f,
                                                                         .Falloff = ParticleFalloff::Inverse,
                                                                         .CoreRadius = 0.5f});
    Append(document, Processor(ParticleOrbitProcessor(),
                               ParticleOrbitParameters{.Tangential = 4.0f, .Anchor = ParticleAnchor::Target1}));
    const auto stack = Compile(document);
    const auto reference = RunBehindMoving(stack, 60);
    ASSERT_GT(reference.size(), 100u);
    for (const int rate : {20, 24, 144})
    {
        SCOPED_TRACE(rate);
        ExpectNearParticles(RunBehindMoving(stack, rate), reference, 1e-3f);
    }
}

TEST(ParticleTargets, ATickSeesTheTargetWhereItIsWhenTheTickEnds)
{
    ParticleRuntime runtime;
    runtime.Bind(Compile(WithAttract(Resting({}), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1,
                                                                            .Strength = 60.0f,
                                                                            .Radius = 0.3f})),
                 4);
    std::array targets{TargetAt(At({0, 1, 0}))};
    auto input = Input();
    input.Targets = targets;
    runtime.Advance(input, kFrame);
    // The three ticks of the frame end with the target at 0.25, -0.5 and -1.25. Only the first is within reach, and
    // the particle moves on in all three.
    targets[0].Transform = At({0, -1.25f, 0});
    runtime.Advance(input, 3.0 * kFrame);
    ASSERT_EQ(runtime.Count(), 1u);
    ExpectNear(runtime.Channels().Velocities()[0], {0, 1, 0}, 1e-4f);
    ExpectNear(runtime.Channels().Positions()[0], {0, 0.05f, 0}, 1e-4f);
}

TEST(ParticleTargets, AJumpOfTheTargetHasNoWayBetweenItsPlaces)
{
    auto document = Resting({});
    Append(document, Processor(ParticleCollisionProcessor(),
                               ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                           .Radius = 0.0f,
                                                           .KillOnContact = true,
                                                           .Anchor = ParticleAnchor::Target1,
                                                           .SphereRadius = 1.0f}));
    const auto stack = Compile(document);
    struct Case
    {
        float Distance;
        bool Cut;
        uint32 Left;
    };
    // The sphere passes over the particle in the middle of three ticks, unless it jumps.
    for (const Case& test : {Case{4.0f, false, 0u}, Case{4.0f, true, 1u}, Case{40.0f, false, 1u}})
    {
        SCOPED_TRACE(test.Distance);
        ParticleRuntime runtime;
        runtime.Bind(stack, 4);
        std::array targets{TargetAt(At({-2.0f * test.Distance / 3.0f, 0, 0}))};
        auto input = Input();
        input.Targets = targets;
        AdvanceFrames(runtime, input, 1);
        ASSERT_EQ(runtime.Count(), 1u);
        targets[0].Transform = At({test.Distance / 3.0f + (test.Distance > 10.0f ? 40.0f : 0.0f), 0, 0});
        targets[0].MotionCut = test.Cut;
        runtime.Advance(input, 3.0 * kFrame);
        EXPECT_EQ(runtime.Count(), test.Left);
    }
}

// A sphere that was away, or whose stack was bound again, starts at rest: it does not meet a particle between its last
// place and its new one.
TEST(ParticleTargets, ATargetThatComesBackHasNoWayFromItsLastPlace)
{
    auto document = Resting({});
    Append(document, Processor(ParticleCollisionProcessor(),
                               ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                           .Radius = 0.0f,
                                                           .KillOnContact = true,
                                                           .Anchor = ParticleAnchor::Target1,
                                                           .SphereRadius = 1.0f}));
    const auto stack = Compile(document);
    enum class Between
    {
        Nothing,
        AFrameWithoutTheTargetAndWithoutATick,
        ABind
    };
    for (const Between between : {Between::Nothing, Between::AFrameWithoutTheTargetAndWithoutATick, Between::ABind})
    {
        SCOPED_TRACE(static_cast<int>(between));
        ParticleRuntime runtime;
        runtime.Bind(stack, 4);
        std::array targets{TargetAt(At({-4, 0, 0}))};
        auto input = Input();
        input.Targets = targets;
        AdvanceFrames(runtime, input, 2);
        ASSERT_EQ(runtime.Count(), 1u);
        if (between == Between::AFrameWithoutTheTargetAndWithoutATick)
        {
            targets[0].IsSet = false;
            runtime.Advance(input, 0.1 * kFrame);
            targets[0].IsSet = true;
        }
        if (between == Between::ABind)
            ASSERT_TRUE(runtime.Rebind(stack));
        // The frame's one tick ends about half way through it, where a target with a way would be on the particle.
        targets[0].Transform = At({4, 0, 0});
        runtime.Advance(input, 1.8 * kFrame);
        EXPECT_EQ(runtime.Count(), between == Between::Nothing ? 0u : 1u);
    }
}

TEST(ParticleTargets, ATargetThatComesOrGoesIsFollowedFromWhereItIs)
{
    ParticleRuntime runtime;
    runtime.Bind(Compile(WithAttract(Resting({}), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1,
                                                                            .Strength = 60.0f})),
                 4);
    std::array targets{ParticleTargetInput{}};
    auto input = Input();
    input.Targets = targets;
    AdvanceFrames(runtime, input, 5);
    ASSERT_EQ(runtime.Count(), 1u);
    ExpectNear(runtime.Channels().Velocities()[0], {}, 0.0f);
    targets[0] = TargetAt(At({5, 0, 0}));
    AdvanceFrames(runtime, input, 1);
    ExpectNear(runtime.Channels().Velocities()[0], {1, 0, 0}, 1e-4f);
    targets[0].IsSet = false;
    AdvanceFrames(runtime, input, 5);
    ExpectNear(runtime.Channels().Velocities()[0], {1, 0, 0}, 1e-4f);
}

TEST(ParticleTargets, AMoveOfTheSimulationOriginChangesNothing)
{
    const auto stack = Compile(WithAttract(Cloud(120.0f), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1,
                                                                                    .Strength = 30.0f}));
    const auto run = [&stack](bool moves)
    {
        ParticleRuntime runtime;
        runtime.Bind(stack, 512);
        for (int frame = 0; frame < 60; ++frame)
        {
            // The same places in the world, told from another corner in the second half.
            const Vector3 corner = moves && frame >= 30 ? Vector3{1024, 0, 0} : Vector3{};
            const Moving moving = MovingAt(frame / 30.0);
            const Matrix4x4 emitter(glm::translate(glm::mat4(1.0f), glm::vec3(-corner.x, 0, 0)) * moving.Emitter.GetGLM());
            const std::array targets{
                TargetAt(Matrix4x4(glm::translate(glm::mat4(1.0f), glm::vec3(-corner.x, 0, 0)) * moving.Target.GetGLM()))};
            auto input = Input();
            input.SimulationOrigin = Mathematics::WorldPosition::FromVector3(corner);
            input.Transform = &emitter;
            input.Targets = targets;
            runtime.Advance(input, 1.0 / 30.0);
        }
        auto particles = Snapshot(runtime);
        for (auto& particle : particles)
            particle.Position.x += moves ? 1024.0f : 0.0f;
        return particles;
    };
    const auto still = run(false);
    ASSERT_GT(still.size(), 60u);
    ExpectNearParticles(run(true), still, 2e-3f);
}

TEST(ParticleTargets, APrewarmGathersTheParticlesAtTheTarget)
{
    auto document = WithAttract(Cloud(60.0f), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1,
                                                                        .Strength = 60.0f,
                                                                        .Radius = 20.0f});
    Append(document, Processor(ParticleCollisionProcessor(),
                               ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                           .Radius = 0.0f,
                                                           .Damping = 1.0f,
                                                           .Anchor = ParticleAnchor::Target1,
                                                           .SphereRadius = 0.5f}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 512);
    const std::array targets{TargetAt(At({8, 0, 0}))};
    auto input = Input();
    input.Targets = targets;
    input.PrewarmSeconds = 2.0;
    for (int frame = 0; frame < 200 && (frame == 0 || runtime.IsPrewarming()); ++frame)
        runtime.Advance(input, kFrame);
    ASSERT_FALSE(runtime.IsPrewarming());
    uint32 arrived = 0;
    for (const auto& particle : Snapshot(runtime))
        if (std::fabs((particle.Position - Vector3{8, 0, 0}).Length() - 0.5f) < 1e-3f)
            ++arrived;
    EXPECT_GT(arrived, 20u);
}

// The names in saved stacks do not change: this text is as an author's file has it.
TEST(ParticleStack, TheSavedNamesOfTheForcesAndTheSphereAreRead)
{
    const std::string saved =
        R"({"version":1,"entryPhase":1,"lifetime":5,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"attract","id":2,"stage":"update","parameters":{"anchor":"world","shape":"line","center":[1,2,3],)"
        R"("axis":[0,0,2],"strength":{"mode":"constant","value":7},"falloff":"inverseSquare","radius":9,"coreRadius":0.75}},)"
        R"({"type":"attract","id":3,"stage":"update","parameters":{"anchor":"emitter","shape":"point","falloff":"inverse"}},)"
        R"({"type":"attract","id":4,"stage":"update","parameters":{"anchor":"target1","falloff":"linear"}},)"
        R"({"type":"attract","id":5,"stage":"update","parameters":{"anchor":"target3","falloff":"constant"}},)"
        R"({"type":"orbit","id":6,"stage":"update","parameters":{"anchor":"target2","center":[4,5,6],)"
        R"("axial":{"mode":"constant","value":8}}},)"
        R"({"type":"collision","id":7,"stage":"update","parameters":{"source":"sphere","anchor":"target4",)"
        R"("center":[7,8,9],"sphereRadius":1.5}}]}]})";
    StackDocument document;
    std::vector<StackDiagnostic> diagnostics;
    ASSERT_TRUE(ParseParticleStack(saved, document, diagnostics)) << Describe(diagnostics);

    const auto& line = FindProcessor(document, 2)->Params<ParticleAttractParameters>();
    EXPECT_EQ(line.Anchor, ParticleAnchor::World);
    EXPECT_EQ(line.Shape, ParticleAttractShape::Line);
    ExpectNear(line.Center, {1, 2, 3}, 0.0f);
    ExpectNear(line.Axis, {0, 0, 2}, 0.0f);
    EXPECT_EQ(line.Strength.Minimum, 7.0f);
    EXPECT_EQ(line.Falloff, ParticleFalloff::InverseSquare);
    EXPECT_EQ(line.Radius, 9.0f);
    EXPECT_EQ(line.CoreRadius, 0.75f);
    const auto& inverse = FindProcessor(document, 3)->Params<ParticleAttractParameters>();
    EXPECT_EQ(inverse.Anchor, ParticleAnchor::Emitter);
    EXPECT_EQ(inverse.Shape, ParticleAttractShape::Point);
    EXPECT_EQ(inverse.Falloff, ParticleFalloff::Inverse);
    const auto& linear = FindProcessor(document, 4)->Params<ParticleAttractParameters>();
    EXPECT_EQ(linear.Anchor, ParticleAnchor::Target1);
    EXPECT_EQ(linear.Falloff, ParticleFalloff::Linear);
    const auto& constant = FindProcessor(document, 5)->Params<ParticleAttractParameters>();
    EXPECT_EQ(constant.Anchor, ParticleAnchor::Target3);
    EXPECT_EQ(constant.Falloff, ParticleFalloff::Constant);
    const auto& orbit = FindProcessor(document, 6)->Params<ParticleOrbitParameters>();
    EXPECT_EQ(orbit.Anchor, ParticleAnchor::Target2);
    ExpectNear(orbit.Center, {4, 5, 6}, 0.0f);
    EXPECT_EQ(orbit.Axial.Minimum, 8.0f);
    const auto& sphere = FindProcessor(document, 7)->Params<ParticleCollisionParameters>();
    EXPECT_EQ(sphere.Source, ParticleCollisionSource::Sphere);
    EXPECT_EQ(sphere.Anchor, ParticleAnchor::Target4);
    ExpectNear(sphere.Center, {7, 8, 9}, 0.0f);
    EXPECT_EQ(sphere.SphereRadius, 1.5f);
}

TEST(ParticleOrbit, AStackSavedWithoutAnAnchorTurnsAroundTheEmitter)
{
    const std::string saved =
        R"({"version":1,"entryPhase":1,"lifetime":5,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitBurst","id":2,"stage":"emission","parameters":{"count":1}},)"
        R"({"type":"property","id":3,"stage":"birth","parameters":{"target":"position","operation":"set",)"
        R"("space":"local","value":[{"mode":"constant","value":2},{"mode":"constant","value":5},{"mode":"constant","value":0}]}},)"
        R"({"type":"orbit","id":4,"stage":"update","parameters":{"axis":[0,2,0],)"
        R"("input":{"driver":"normalizedAge","minimum":0,"maximum":1,"wrap":"clamp"},)"
        R"("radial":{"mode":"constant","value":1},"tangential":{"mode":"constant","value":3}}}]}]})";
    StackDocument document;
    std::vector<StackDiagnostic> diagnostics;
    ASSERT_TRUE(ParseParticleStack(saved, document, diagnostics)) << Describe(diagnostics);
    const auto& orbit = FindProcessor(document, 4)->Params<ParticleOrbitParameters>();
    EXPECT_EQ(orbit.Anchor, ParticleAnchor::Emitter);
    EXPECT_EQ(orbit.Axial.Mode, ParticleValueMode::Constant);
    EXPECT_EQ(orbit.Axial.Minimum, 0.0f);
    ExpectNear(orbit.Center, {}, 0.0f);
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    const Matrix4x4 emitter = At({20, 0, 7});
    auto input = Input();
    input.Transform = &emitter;
    AdvanceFrames(runtime, input, 2);
    ASSERT_EQ(runtime.Count(), 1u);
    // One tick 2 units along X from the emitter's axis: outward is +X, and Y cross X is -Z.
    ExpectNear(runtime.Channels().Velocities()[0], {1.0f / 60.0f, 0, -3.0f / 60.0f}, 1e-5f);
}

TEST(ParticleOrbit, AnAxisThroughATargetTurnsPullsAndLifts)
{
    // The target lies on its side: its Y axis is the world's X.
    const Matrix4x4 target(glm::rotate(glm::translate(glm::mat4(1.0f), glm::vec3(0, 4, 0)), glm::radians(-90.0f),
                                       glm::vec3(0, 0, 1)));
    const std::array targets{TargetAt(target)};
    auto input = Input();
    input.Targets = targets;
    auto document = Resting({9, 6, 0});
    Append(document, Processor(ParticleOrbitProcessor(), ParticleOrbitParameters{.Radial = -6.0f,
                                                                                 .Tangential = 12.0f,
                                                                                 .Axial = 3.0f,
                                                                                 .Anchor = ParticleAnchor::Target1}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    AdvanceFrames(runtime, input, 2);
    ASSERT_EQ(runtime.Count(), 1u);
    // Outward is +Y, the axis +X, and X cross Y is +Z.
    ExpectNear(runtime.Channels().Velocities()[0] / kTick, {3, -6, 12}, 1e-3f);
}

TEST(ParticleOrbit, AParticleOnTheAxisIsLiftedAndNotTurned)
{
    auto document = Resting({0, 2, 0});
    Append(document, Processor(ParticleOrbitProcessor(),
                               ParticleOrbitParameters{.Radial = 5.0f, .Tangential = 5.0f, .Axial = 6.0f}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    AdvanceFrames(runtime, Input(), 2);
    ASSERT_EQ(runtime.Count(), 1u);
    ExpectNear(runtime.Channels().Velocities()[0] / kTick, {0, 6, 0}, 1e-3f);
}

TEST(ParticleSphere, WhatArrivesDiesAtTheSurfaceAndRunsItsDeathRule)
{
    // 60 units a second crosses the whole sphere in one tick.
    auto document = Launched({-2.75f, 0, 0}, {60, 0, 0}, {.KillOnContact = true});
    Append(document, Processor(ParticleEventProcessor(), ParticleEventParameters{.Trigger = ParticleEventTrigger::Death,
                                                                                 .Action = ParticleEventAction::Emit,
                                                                                 .Count = 3}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    std::vector<ParticleSpawnEvent> spawns;
    std::vector<ParticleCollisionRecord> contacts;
    for (int frame = 0; frame < 6; ++frame)
    {
        runtime.Advance(Input(), kFrame);
        spawns.insert(spawns.end(), runtime.SpawnEvents().begin(), runtime.SpawnEvents().end());
        contacts.insert(contacts.end(), runtime.Collisions().begin(), runtime.Collisions().end());
    }
    EXPECT_EQ(runtime.Count(), 0u);
    ASSERT_EQ(spawns.size(), 1u);
    ExpectNear(spawns.front().Position, {-0.5f, 0, 0}, 1e-4f);
    ExpectNear(spawns.front().Normal, {-1, 0, 0}, 1e-4f);
    ASSERT_EQ(contacts.size(), 1u);
    EXPECT_TRUE(contacts.front().Killed);
}

TEST(ParticleSphere, AFirstContactRaisesOneCollisionEventAndTheParticleBouncesAway)
{
    auto document = Launched({0, 2, 0}, {0, -6, 0}, {.Bounce = 1.0f});
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    size_t contacts = 0;
    for (int frame = 0; frame < 60; ++frame)
    {
        runtime.Advance(Input(), kFrame);
        contacts += runtime.Collisions().size();
        ASSERT_EQ(runtime.Count(), 1u);
        ASSERT_GE(runtime.Channels().Positions()[0].y, 0.5f - 1e-4f);
    }
    EXPECT_EQ(contacts, 1u);
    ExpectNear(runtime.Channels().Velocities()[0], {0, 6, 0}, 1e-3f);
}

TEST(ParticleSphere, ASphereThatComesBackToAParticleIsANewContact)
{
    auto document = Launched({0, 2, 0}, {0, -6, 0}, {.Anchor = ParticleAnchor::Target1});
    // The particle slides down along a wall, which it touches all the time.
    Append(document, Processor(ParticleCollisionProcessor(), ParticleCollisionParameters{.PlaneNormal = {1, 0, 0}, .Radius = 0.0f}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    const std::array there{TargetAt(At({0, 0, 0}))};
    const auto contactsIn = [&](int frames, bool sphere)
    {
        auto input = Input();
        if (sphere)
            input.Targets = there;
        size_t contacts = 0;
        for (int frame = 0; frame < frames; ++frame)
        {
            runtime.Advance(input, kFrame);
            contacts += runtime.Collisions().size();
        }
        return contacts;
    };
    // The particle lands on the sphere and stays on it: one contact with the wall and one with the sphere.
    EXPECT_EQ(contactsIn(60, true), 2u);
    EXPECT_EQ(contactsIn(1, false), 0u);
    EXPECT_EQ(contactsIn(10, true), 1u) << "the contact with the wall goes on";
    EXPECT_EQ(runtime.Count(), 1u);
}

TEST(ParticleSphere, AParticleThatPassesBesideOrLeavesTheSphereIsNotStopped)
{
    const auto end = [](const Vector3& place, const Vector3& velocity)
    {
        ParticleRuntime runtime;
        runtime.Bind(Compile(Launched(place, velocity, {.KillOnContact = true})), 4);
        AdvanceFrames(runtime, Input(), 12);
        return runtime.Count();
    };
    EXPECT_EQ(end({-3, 0.51f, 0}, {60, 0, 0}), 1u);
    EXPECT_EQ(end({-3, 0.49f, 0}, {60, 0, 0}), 0u);
    // Born inside and gone in its first tick.
    EXPECT_EQ(end({0.4f, 0, 0}, {60, 0, 0}), 1u);
    // Born inside and still there.
    EXPECT_EQ(end({0.1f, 0, 0}, {1, 0, 0}), 0u);
}

TEST(ParticleSphere, ASphereThatMovesMeetsWhatLiesOnItsWay)
{
    // A small sphere at 20 units a second and 30 ticks: it is never nearer than 0.33 to the particle when a tick ends.
    constexpr float kSpeed = 20.0f;
    constexpr float kRadius = 0.15f;
    constexpr float kStart = -5.0f;
    struct Case
    {
        const char* Name;
        ParticleAnchor Anchor;
        bool LocalSpace;
        bool Jumps;
        bool Kills;
    };
    for (const Case& test : {Case{"the target's", ParticleAnchor::Target1, false, false, true},
                             Case{"the emitter's", ParticleAnchor::Emitter, false, false, true},
                             Case{"at rest, met by a particle that moves with its emitter", ParticleAnchor::World, true, false, true},
                             Case{"the emitter's, which jumps", ParticleAnchor::Emitter, false, true, true},
                             Case{"the target's, which pushes", ParticleAnchor::Target1, false, false, false}})
        for (const int rate : {24, 30, 144})
        {
            SCOPED_TRACE(testing::Message() << "the sphere is " << test.Name << ", " << rate << " frames a second");
            // The particle is at rest at the world's origin, or in the middle of the emitter that moves through it.
            auto document = Resting(test.LocalSpace ? Vector3{} : Vector3{-kStart, 0, 0});
            Append(document, Processor(ParticleCollisionProcessor(),
                                       ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                                   .Radius = 0.0f,
                                                                   .Bounce = 0.0f,
                                                                   .KillOnContact = test.Kills,
                                                                   .Anchor = test.Anchor,
                                                                   .SphereRadius = kRadius}));
            ParticleRuntime runtime;
            runtime.Bind(Compile(document), 4);
            Matrix4x4 place = At({kStart, 0, 0});
            // Only the emitter moves where the sphere is its own or stands still.
            const bool emitterMoves = test.Anchor != ParticleAnchor::Target1;
            const Matrix4x4 still = place;
            std::array targets{TargetAt(place)};
            auto input = Input();
            input.FixedFps = 30;
            input.LocalSpace = test.LocalSpace;
            input.Transform = emitterMoves ? &place : &still;
            input.Targets = targets;
            AdvanceFrames(runtime, input, 2);
            ASSERT_EQ(runtime.Count(), 1u);
            size_t contacts = 0;
            for (int frame = 1; frame <= rate / 2; ++frame)
            {
                const float gone = test.Jumps ? 0.5f : static_cast<float>(frame) / static_cast<float>(rate);
                place = At({kStart + kSpeed * gone, 0, 0});
                targets[0].Transform = place;
                input.MotionCut = test.Jumps && frame == 1;
                runtime.Advance(input, 1.0 / rate);
                contacts += runtime.Collisions().size();
            }
            EXPECT_EQ(runtime.Count(), test.Kills && !test.Jumps ? 0u : 1u);
            EXPECT_EQ(contacts, test.Jumps ? 0u : 1u);
            if (test.Kills)
                continue;
            // In front of the sphere, which gave it no speed.
            ExpectNear(runtime.Channels().Positions()[0], {kStart + kSpeed * 0.5f + kRadius, 0, 0}, 2e-3f);
            ExpectNear(runtime.Channels().Velocities()[0], {}, 0.0f);
        }
}

TEST(ParticleSphere, AFastSphereKeepsPushingAParticleThatGrows)
{
    // At 20 units a second and 30 ticks the sphere goes 0.67 units in a tick, more than it is wide. The contact radius
    // of the particle grows by 13 mm in each.
    constexpr float kSpeed = 20.0f;
    constexpr float kRadius = 0.15f;
    auto document = Resting({});
    ParticlePropertyParameters grows{.Target = ParticleAttribute::Size, .Operation = ParticleOperation::Set};
    grows.Value[0] = ParticleValue::MakeCurve({{0.0f, 0.0f}, {1.0f, 8.0f}});
    Append(document, Processor(ParticlePropertyProcessor(), grows, ParticleStage::Update));
    Append(document, Processor(ParticleCollisionProcessor(),
                               ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                           .Radius = 1.0f,
                                                           .Anchor = ParticleAnchor::Target1,
                                                           .SphereRadius = kRadius}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 4);
    std::array targets{TargetAt(At({-5, 0, 0}))};
    auto input = Input();
    input.FixedFps = 30;
    input.Targets = targets;
    AdvanceFrames(runtime, input, 2);
    for (int tick = 1; tick <= 15; ++tick)
    {
        targets[0].Transform = At({-5.0f + kSpeed * static_cast<float>(tick) / 30.0f, 0, 0});
        runtime.Advance(input, 1.0 / 30.0);
    }
    ASSERT_EQ(runtime.Count(), 1u);
    const float reach = kRadius + runtime.Channels().Sizes()[0];
    EXPECT_GT(reach, 2.0f * kRadius);
    ExpectNear(runtime.Channels().Positions()[0], {5.0f + reach, 0, 0}, 2e-3f);
}

TEST(ParticleSphere, AFallingParticleSlidesOffTheSphere)
{
    constexpr float kGravity = 9.81f;
    constexpr float kHeight = 1.5f;
    auto document = Launched({0.1f, kHeight, 0}, {}, {});
    Append(document, Processor(ParticleAccelerationProcessor(), ParticleAccelerationParameters{}));
    for (const uint32 ticks : {30u, 60u, 120u})
    {
        SCOPED_TRACE(ticks);
        ParticleRuntime runtime;
        runtime.Bind(Compile(document), 4);
        auto input = Input();
        input.FixedFps = ticks;
        size_t contacts = 0;
        for (int frame = 0; frame < 240; ++frame)
        {
            AdvanceFrames(runtime, input, 1);
            contacts += runtime.Collisions().size();
            if (runtime.Count() == 0)
                continue;
            const Vector3 position = runtime.Channels().Positions()[0];
            ASSERT_GE(position.Length(), 0.5f - 1e-4f);
            // The fall gives all of its speed: the sphere adds none.
            ASSERT_LE(runtime.Channels().Velocities()[0].LengthSquared(), 2.02f * kGravity * (kHeight - position.y) + 1e-3f);
        }
        ASSERT_EQ(runtime.Count(), 1u);
        EXPECT_GE(contacts, 1u);
        EXPECT_LT(runtime.Channels().Positions()[0].y, -5.0f);
    }
}

TEST(ParticleSphere, AParticleThatGrazesTheSphereGoesOnAlongIt)
{
    // At 3 units a second a pull of 18 would hold it on the surface.
    ParticleRuntime runtime;
    runtime.Bind(Compile(WithAttract(Launched({0, 0.51f, 0}, {3, -1, 0}, {}), ParticleAttractParameters{.Strength = 5.0f})), 4);
    float farthest = 0.0f;
    size_t contacts = 0;
    for (int frame = 0; frame < 60; ++frame)
    {
        AdvanceFrames(runtime, Input(), 1);
        ASSERT_EQ(runtime.Count(), 1u);
        contacts += runtime.Collisions().size();
        farthest = std::max(farthest, runtime.Channels().Positions()[0].Length());
    }
    EXPECT_GE(contacts, 1u);
    EXPECT_GT(farthest, 1.0f);
}

TEST(ParticleSphere, AParticleThatSettlesStaysWhereItMetTheSphere)
{
    ParticleRuntime runtime;
    runtime.Bind(Compile(Launched({-1, 0.3f, 0}, {30, 0, 0}, {.Damping = 1.0f})), 4);
    AdvanceFrames(runtime, Input(), 10);
    ASSERT_EQ(runtime.Count(), 1u);
    ExpectNear(runtime.Channels().Positions()[0], {-0.4f, 0.3f, 0}, 1e-4f);
    ExpectNear(runtime.Channels().Velocities()[0], {}, 0.0f);
}

TEST(ParticleSphere, DustBesideTheMiddleOfAPushingSphereIsLeftBehind)
{
    // A hand of radius 0.5 at 2 units a second meets dust at rest 0.3 units beside its way.
    ParticleRuntime runtime;
    runtime.Bind(Compile(Launched({0, 0.3f, 0}, {}, {.Anchor = ParticleAnchor::Target1})), 4);
    std::array targets{TargetAt(At({-2, 0, 0}))};
    auto input = Input();
    input.Targets = targets;
    AdvanceFrames(runtime, input, 1);
    Vector3 hand{};
    for (int frame = 1; frame <= 180; ++frame)
    {
        hand = {-2.0f + 2.0f * static_cast<float>(frame) * kTick, 0, 0};
        targets[0].Transform = At(hand);
        AdvanceFrames(runtime, input, 1);
        ASSERT_EQ(runtime.Count(), 1u);
        ASSERT_GE((runtime.Channels().Positions()[0] - hand).Length(), 0.5f - 1e-3f);
    }
    const Vector3 dust = runtime.Channels().Positions()[0];
    EXPECT_GT(dust.x, 0.0f) << "the hand pushed it a little";
    EXPECT_LT(dust.x, hand.x - 1.0f);
}

TEST(ParticleSphere, AMoveOfTheSimulationOriginIsNoMoveOfTheSphere)
{
    for (const ParticleAnchor anchor : {ParticleAnchor::Target1, ParticleAnchor::Emitter})
        for (const double corner : {-1024.0, 1024.0})
        {
            SCOPED_TRACE(testing::Message() << "anchor " << static_cast<int>(anchor) << ", corner " << corner);
            ParticleRuntime runtime;
            runtime.Bind(Compile(Launched({-3, 0, 0}, {}, {.KillOnContact = true, .Anchor = anchor})), 4);
            Matrix4x4 place = At({});
            std::array targets{TargetAt(place)};
            auto input = Input();
            input.Transform = &place;
            input.Targets = targets;
            AdvanceFrames(runtime, input, 5);
            ASSERT_EQ(runtime.Count(), 1u);
            // The same place in the world, told from another corner.
            input.SimulationOrigin = {corner, 0.0, 0.0};
            place = At({static_cast<float>(-corner), 0, 0});
            targets[0].Transform = place;
            AdvanceFrames(runtime, input, 5);
            EXPECT_EQ(runtime.Count(), 1u);
        }
}

TEST(ParticleSphere, AStreamEndsInAHandThatMoves)
{
    auto document = WithAttract(Cloud(120.0f), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1,
                                                                         .Strength = 40.0f,
                                                                         .Radius = 20.0f});
    Append(document, Processor(ParticleCollisionProcessor(),
                               ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                           .Radius = 0.0f,
                                                           .KillOnContact = true,
                                                           .Anchor = ParticleAnchor::Target1,
                                                           .SphereRadius = 0.4f}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 512);
    size_t arrived = 0;
    for (int frame = 0; frame < 180; ++frame)
    {
        const Vector3 hand{4.0f, std::sin(frame * 0.05f), 0.0f};
        const std::array targets{TargetAt(At(hand))};
        auto input = Input();
        input.Targets = targets;
        runtime.Advance(input, kFrame);
        for (const auto& contact : runtime.Collisions())
        {
            EXPECT_NEAR((contact.Hit.Position - hand).Length(), 0.4f, 1e-3f);
            ++arrived;
        }
        for (const auto& particle : Snapshot(runtime))
            EXPECT_TRUE(particle.Age == 0.0f || (particle.Position - hand).Length() > 0.4f);
    }
    EXPECT_GT(arrived, 150u);
}

TEST(ParticleForces, SteadyFramesWithMovingTargetsAllocateNothing)
{
    auto document = WithAttract(Cloud(120.0f), ParticleAttractParameters{.Anchor = ParticleAnchor::Target1,
                                                                         .Strength = {5.0f, 30.0f}});
    Append(document, Processor(ParticleOrbitProcessor(),
                               ParticleOrbitParameters{.Axial = 1.0f, .Anchor = ParticleAnchor::Target1}));
    Append(document, Processor(ParticleCollisionProcessor(),
                               ParticleCollisionParameters{.Source = ParticleCollisionSource::Sphere,
                                                           .KillOnContact = true,
                                                           .Anchor = ParticleAnchor::Target1}));
    ParticleRuntime runtime;
    runtime.Bind(Compile(document), 512);
    std::array targets{TargetAt(At({3, 0, 0}))};
    auto input = Input();
    input.Targets = targets;
    AdvanceFrames(runtime, input, 240);
    ASSERT_GT(runtime.Count(), 50u);
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    for (int frame = 0; frame < 120; ++frame)
    {
        targets[0].Transform = At({3, 0.01f * static_cast<float>(frame), 0});
        runtime.Advance(input, kFrame);
    }
    EXPECT_EQ(allocations.Count(), 0u);
}
