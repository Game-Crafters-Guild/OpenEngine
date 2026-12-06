#include <gtest/gtest.h>

#include "Editor/Entities/EditorECSHelpers.h"
#include "SceneView/TransformTool.h"
#include "ScopedTestPhysics.h"

#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"

#include <cmath>

using GameEngine::Components::PhysicsBody;
using GameEngine::Components::WorldTransform;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Editor::SceneTools::TransformTool;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::PhysicsECS::PhysicsWorldService;

namespace
{

// 300 km out, two adjacent 32-bit values are 31.25 mm apart. Each test puts a body 10 mm or 4 mm off that grid, so
// a position that passes through 32 bits on its way to the body fails.
class PhysicsBodyTeleportTests : public ::testing::Test
{
protected:
    static constexpr double kToleranceMeters = 1.0e-4;

    void ExpectBodyAt(EntityHandle e, const WorldPosition& expected)
    {
        const WorldPosition position = ScopedTestPhysics::BodyPose(m_World, e).position;
        EXPECT_NEAR(position.X, expected.X, kToleranceMeters);
        EXPECT_NEAR(position.Y, expected.Y, kToleranceMeters);
        EXPECT_NEAR(position.Z, expected.Z, kToleranceMeters);
    }

    World m_World;
    ScopedTestPhysics m_Physics;
};

// A body 300 km out lands at an edited pose 300 km out and stops.
TEST_F(PhysicsBodyTeleportTests, TeleportPutsAFarBodyAtTheEditedPoseAndStopsIt)
{
    const EntityHandle e = m_Physics.CreateDynamicSphere(m_World, WorldPosition{300000.0, 5.0, 0.0});
    GameEngine::Physics::PhysicsWorld* physics = PhysicsWorldService::TryGet();
    const PhysicsBody* body = m_World.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(body && body->initialized && physics->IsBodyValid(body->body)) << "the fixture built no body";
    physics->SetLinearVelocity(body->body, GameEngine::Physics::Vector3(3.0f, 0.0f, 0.0f));

    const WorldPosition target{300000.01, 7.5, -300000.004};
    ASSERT_TRUE(GameEngine::Editor::TeleportPhysicsBody(&m_World, e, target, Quaternion(1.0f, 0.0f, 0.0f, 0.0f)));

    ExpectBodyAt(e, target);
    EXPECT_TRUE(body->prevPhysicsTransform.position == target) << "the stored previous pose is not the edited one";
    EXPECT_EQ(physics->GetLinearVelocity(body->body).x, 0.0f);
}

// The Scene View's move drag puts a far body where its entity lands. The entity starts on the 32-bit grid and
// moves 10 mm off it.
TEST_F(PhysicsBodyTeleportTests, AMoveDragPutsAFarBodyWhereItsEntityLands)
{
    const EntityHandle e = m_Physics.CreateDynamicSphere(m_World, WorldPosition{300000.0, 5.0, 0.0});
    TransformTool tool(m_World);
    tool.SetTargetEntity(e);
    tool.ApplyTranslationDelta(Vector3(0.01f, 0.0f, 0.0f));

    const WorldPosition entityPosition = m_World.GetComponent<WorldTransform>(e)->Position;
    ASSERT_NEAR(entityPosition.X, 300000.01, kToleranceMeters) << "the drag did not move the entity";
    ExpectBodyAt(e, entityPosition);
}

// The Scene View's rotate drag turns a far body in place. The entity is 10 mm and 4 mm off the 32-bit grid.
TEST_F(PhysicsBodyTeleportTests, ARotateDragTurnsAFarBodyInPlace)
{
    constexpr float kTurnRadians = 0.5f;
    const EntityHandle e = m_Physics.CreateDynamicSphere(m_World, WorldPosition{300000.01, 5.0, -300000.004});
    TransformTool tool(m_World);
    tool.SetTargetEntity(e);
    tool.ApplyRotationDeltaWorldAxis(Vector3(0.0f, 1.0f, 0.0f), kTurnRadians);

    EXPECT_NEAR(ScopedTestPhysics::BodyPose(m_World, e).rotation.GetGLM().y, std::sin(0.5f * kTurnRadians), 1.0e-5f)
        << "the drag did not turn the body";
    ExpectBodyAt(e, m_World.GetComponent<WorldTransform>(e)->Position);
}

} // namespace
