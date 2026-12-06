#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanTypes.h"
#include "Ocean/Systems/OceanBuoyancySystem.h"

#include "Components/Rendering/Ocean.h"
#include "Components/Transform.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Physics/PhysicsShapes.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsStepSystem.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "Types/FormatNumber.h"

#include <gtest/gtest.h>

#include <cmath>

namespace GameEngine::Ocean
{
namespace
{

// 300 km out, between two 32-bit values: there a float steps by 31.25 mm and this one rounds by 15.5 mm.
constexpr float64 kFarFromTheOrigin = 300000.0155;
constexpr float64 kNearTheOrigin = 0.0155;
constexpr float32 kBoxHalfSize = 0.5f;
constexpr int32 kSteps = 600;
// The row's bound: a level box under a flat sea stays level.
constexpr float64 kMaxTiltDegrees = 0.01;

struct ScopedPhysicsWorld
{
    ScopedPhysicsWorld()
    {
        Physics::PhysicsWorldSettings settings{};
        settings.numThreads = 1;
        settings.maxBodies = 64;
        settings.maxBodyPairs = 64;
        settings.maxContactConstraints = 64;
        if (PhysicsECS::PhysicsWorldService::IsInitialized())
            PhysicsECS::PhysicsWorldService::Shutdown();
        PhysicsECS::PhysicsWorldService::Initialize(settings, nullptr);
    }
    ~ScopedPhysicsWorld() { PhysicsECS::PhysicsWorldService::Shutdown(); }
};

struct FloatResult
{
    float64 TiltDegrees = 0.0;
    float64 HeightAboveSea = 0.0;
};

// The angle between a body's up axis and world up. It comes from the horizontal part of the up axis:
// a 32-bit up.y rounds to 1 under 0.014 degrees.
float64 TiltDegrees(const Mathematics::Quaternion& rotation)
{
    const Mathematics::Vector3 up = rotation.Rotate(Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    const float64 upHorizontal = std::hypot(static_cast<float64>(up.x), static_cast<float64>(up.z));
    return Mathematics::ToDegrees(static_cast<float32>(std::atan2(upHorizontal, static_cast<float64>(up.y))));
}

// A box floats on a flat sea at sea level 0, at (horizontal, 0, horizontal), for kSteps physics steps in
// the order of a frame: the step, the writeback, then the buoyancy forces for the next step. The body
// starts at startRotation; scale is the entity's Transform scale, which the physics box does not take.
FloatResult FloatABoxAt(float64 horizontal, const Mathematics::Quaternion& startRotation,
                        const Mathematics::Vector3& scale)
{
    ScopedPhysicsWorld physicsScope;
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();

    Engine::Renderer::RenderServices renderServices;
    OceanRenderFeature& ocean = renderServices.EnsureFeature<OceanRenderFeature>();
    ocean.SetHasOcean(true);
    OceanParamsGPU params{};
    params.SeaLevel = 0.0f;
    params.GerstnerWaveCount = 0u;
    ocean.SetParams(params);

    const Mathematics::WorldPosition start{horizontal, 0.0, horizontal};
    Physics::BoxShapeDef box{};
    box.halfExtents = Mathematics::Vector3(kBoxHalfSize, kBoxHalfSize, kBoxHalfSize);
    Physics::BodySettings settings{};
    settings.shape = physics.CreateShape(box);
    settings.motionType = Physics::MotionType::Dynamic;
    settings.mass = 1.0f;
    settings.position = start;
    settings.rotation = startRotation;
    Components::PhysicsBody body{};
    body.body = physics.CreateBody(settings);
    body.initialized = true;

    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate<Components::Transform>(
        entity, Components::Transform::FromTRS(start, startRotation, scale));
    Components::WorldTransform worldTransform{};
    worldTransform.Position = start;
    worldTransform.Basis = world.GetComponent<Components::Transform>(entity)->Basis;
    world.AddComponentImmediate<Components::WorldTransform>(entity, worldTransform);
    world.AddComponentImmediate<Components::PhysicsBody>(entity, body);
    world.AddComponentImmediate<Components::OceanBuoyancy>(entity, Components::OceanBuoyancy{});

    OceanBuoyancySystem buoyancy(&renderServices);
    PhysicsECS::PhysicsStepSystem step;
    PhysicsECS::PhysicsWritebackSystem writeback;
    const float32 stepSeconds = PhysicsECS::PhysicsWorldService::GetSettings().fixedTimeStep;
    for (int32 i = 0; i < kSteps; ++i)
    {
        buoyancy.Update(world, stepSeconds);
        step.Update(world, stepSeconds);
        writeback.Update(world, stepSeconds);
    }

    const Physics::Transform pose = physics.GetBodyTransform(body.body);
    FloatResult result{};
    result.TiltDegrees = TiltDegrees(pose.rotation);
    result.HeightAboveSea = pose.position.Y;
    return result;
}

FloatResult FloatALevelBoxAt(float64 horizontal)
{
    return FloatABoxAt(horizontal, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
}

// Buoyancy acts at points offset from the body's exact position. 300 km out a box stays level under a flat
// sea and floats at the same height as at the origin: no force acts at a point rounded off its body.
TEST(OceanBuoyancyTests, ABoxFloatingFarFromTheOriginStaysLevelUnderAFlatSeaAsAtTheOrigin)
{
    const FloatResult nearTheOrigin = FloatALevelBoxAt(kNearTheOrigin);
    const FloatResult farFromTheOrigin = FloatALevelBoxAt(kFarFromTheOrigin);

    EXPECT_LT(nearTheOrigin.TiltDegrees, kMaxTiltDegrees) << "the box tilts under a flat sea at the origin";
    EXPECT_LT(farFromTheOrigin.TiltDegrees, kMaxTiltDegrees) << "the box tilts under a flat sea 300 km out";
    constexpr float64 kHeightToleranceMeters = 0.001;
    EXPECT_NEAR(farFromTheOrigin.HeightAboveSea, nearTheOrigin.HeightAboveSea, kHeightToleranceMeters)
        << "the box floats at another height 300 km out";
}

// The probe footprint is in meters at any Transform scale, along the body's local X and Z. A box with a
// Transform scale of 0.01 and a 30-degree yaw, started 10 degrees off level, rights itself at the origin
// and 300 km out.
TEST(OceanBuoyancyTests, AScaledTurnedBoxStartedOffLevelRightsItselfAtTheOriginAnd300KilometersOut)
{
    constexpr float32 kYawDegrees = 30.0f;
    constexpr float32 kStartTiltDegrees = 10.0f;
    constexpr float32 kTransformScale = 0.01f;
    const Mathematics::Quaternion yaw =
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), Mathematics::ToRadians(kYawDegrees));
    const Mathematics::Quaternion tilt = Mathematics::Quaternion::FromAxisAngle(
        Mathematics::Vector3(1.0f, 0.0f, 0.0f), Mathematics::ToRadians(kStartTiltDegrees));
    const Mathematics::Quaternion start = yaw * tilt;
    const Mathematics::Vector3 scale(kTransformScale, kTransformScale, kTransformScale);
    ASSERT_NEAR(TiltDegrees(start), kStartTiltDegrees, 1e-3);

    const FloatResult nearTheOrigin = FloatABoxAt(kNearTheOrigin, start, scale);
    const FloatResult farFromTheOrigin = FloatABoxAt(kFarFromTheOrigin, start, scale);

    RecordProperty("TiltDegreesNearTheOrigin", FormatDouble(nearTheOrigin.TiltDegrees));
    RecordProperty("TiltDegreesFarFromTheOrigin", FormatDouble(farFromTheOrigin.TiltDegrees));
    EXPECT_LT(nearTheOrigin.TiltDegrees, kMaxTiltDegrees) << "the box does not right itself at the origin";
    EXPECT_LT(farFromTheOrigin.TiltDegrees, kMaxTiltDegrees) << "the box does not right itself 300 km out";
}

} // namespace
} // namespace GameEngine::Ocean
