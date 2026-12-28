// The size of a body or a character that is a child of a stretched thing. The physics has no size of its own for it, so the
// writeback finds in the Transform if a game gave it another one.
#include "PhysicsTestWorld.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Mathematics/Angle.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"

#include <gtest/gtest.h>

#include <cmath>
#include <functional>
#include <ostream>

namespace GameEngine
{
namespace
{

using Components::PhysicsBody;
using Components::Transform;
using Components::WorldTransform;
using Mathematics::Quaternion;
using Mathematics::Vector3;
using Mathematics::WorldPosition;
using Physics::MotionType;

constexpr float32 kStep = 1.0f / 60.0f;
constexpr float32 kTurnInAFrame = 3.0f;
constexpr float32 kSameSize = 1e-3f;
const Vector3 kNoStretch(1.0f, 1.0f, 1.0f);
const Vector3 kStretch(8.0f, 1.0f, 4.0f);

Quaternion TurnAboutUp(float32 degrees)
{
    return Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), Mathematics::ToRadians(degrees));
}

Vector3 SizeOf(const Mathematics::Matrix3x3& basis)
{
    Transform pose{};
    pose.Basis = basis;
    return pose.GetScale();
}

enum class Thing
{
    Character,
    DynamicBody,
    StaticBody,
    Trigger,
};

class ChildSizeTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        PhysicsECS::RegisterPhysicsWorldHooks(m_World);
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<TestUtils::StepScript>("StepScript", ECS::SystemPhase::Early, 0, {}, [this] { m_OnStep(); });
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(m_Manager);
    }

    ECS::EntityHandle AddEntity(const WorldPosition& at, const Vector3& scale, ECS::EntityHandle parent = {})
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, Transform::FromTRS(at, Quaternion::Identity(), scale));
        m_World.AddComponentImmediate(entity, WorldTransform{});
        if (parent.IsValid())
            m_World.AddComponentImmediate(entity, Components::Parent{parent});
        return entity;
    }

    void AddBody(ECS::EntityHandle entity, MotionType motionType, bool isTrigger = false)
    {
        PhysicsBody body{};
        body.motionType = motionType;
        body.gravityScale = 0.0f;
        m_World.AddComponentImmediate(entity, body);
        m_World.AddComponentImmediate(entity, Components::PhysicsCollider{.isTrigger = isTrigger});
        m_World.AddComponentImmediate(entity, Components::BoxColliderShape{0.5f, 0.5f, 0.5f});
    }

    /// Its size in the world is 1, and it is 3 m over `parent`, which has `stretch`.
    ECS::EntityHandle AddChild(Thing thing, ECS::EntityHandle parent, const Vector3& stretch)
    {
        const Vector3 scale(1.0f / std::abs(stretch.x), 1.0f / std::abs(stretch.y), 1.0f / std::abs(stretch.z));
        const ECS::EntityHandle child = AddEntity({0.0, 3.0 / static_cast<float64>(stretch.y), 0.0}, scale, parent);
        if (thing == Thing::Character)
            m_World.AddComponentImmediate(child, Components::CharacterController{});
        else
            AddBody(child, thing == Thing::DynamicBody ? MotionType::Dynamic : MotionType::Static, thing == Thing::Trigger);
        RunFrame();
        return child;
    }

    void RunFrame() { TestUtils::RunScheduledFrame(m_World, m_Manager, kStep); }

    void Write(ECS::EntityHandle entity, const Quaternion& turn, const Vector3& scale)
    {
        Transform& transform = *m_World.GetComponentForWrite<Transform>(entity);
        transform = Transform::FromTRS(transform.Position, turn, scale);
    }

    /// In radians for each second.
    void Spin(ECS::EntityHandle entity, const Vector3& speed)
    {
        PhysicsECS::PhysicsWorldService::Get().SetAngularVelocity(m_World.GetComponent<PhysicsBody>(entity)->body, speed);
    }

    void TurnAndStop(ECS::EntityHandle body)
    {
        Spin(body, Vector3(1.0f, 2.0f, 3.0f));
        for (int frame = 0; frame < 20; ++frame)
            RunFrame();
        Spin(body, Vector3(0.0f, 0.0f, 0.0f));
        // The picture shows the turn of the last step only then.
        RunFrame();
        RunFrame();
    }

    Vector3 LocalSizeOf(ECS::EntityHandle entity) const { return m_World.GetComponent<Transform>(entity)->GetScale(); }

    Vector3 RecordedScaleOf(ECS::EntityHandle entity) const
    {
        const auto* character = m_World.GetComponent<Components::CharacterController>(entity);
        return character ? character->WritebackRecord.CachedWorldScale
                         : m_World.GetComponent<PhysicsBody>(entity)->WritebackRecord.CachedWorldScale;
    }

    void ExpectSize(ECS::EntityHandle entity, const Vector3& size) const
    {
        const Vector3 now = SizeOf(m_World.GetComponent<WorldTransform>(entity)->Basis);
        EXPECT_NEAR(now.x, size.x, kSameSize * size.x);
        EXPECT_NEAR(now.y, size.y, kSameSize * size.y);
        EXPECT_NEAR(now.z, size.z, kSameSize * size.z);
    }

    TestUtils::ScopedPhysicsWorldService m_Service{TestUtils::SmallDeterministicSettings()};
    ECS::World m_World;
    std::function<void()> m_OnStep = [] {};

private:
    ECS::SystemManager m_Manager;
};

struct TurnCase
{
    Thing Turned = Thing::Character;
    Vector3 Stretch = kStretch;
    /// Of the parent of the parent.
    Vector3 StretchAbove = kNoStretch;
    /// The game writes in each step and not in each frame.
    bool InAStep = false;
    /// The game turns the parent too, and stretches it by a tenth and back in 2 s.
    bool ParentMoves = false;
};

std::ostream& operator<<(std::ostream& out, const TurnCase& turn)
{
    constexpr const char* kThings[] = {"a character", "a dynamic body", "a static body", "a trigger"};
    return out << kThings[static_cast<int>(turn.Turned)] << " under " << turn.Stretch.x << " x " << turn.Stretch.y << " x "
               << turn.Stretch.z << " under " << turn.StretchAbove.x << " x " << turn.StretchAbove.y << " x "
               << turn.StretchAbove.z
               << (turn.InAStep ? ", in a step" : ", in a frame") << (turn.ParentMoves ? ", and the parent moves" : "");
}

class ChildTurnTest : public ChildSizeTest, public ::testing::WithParamInterface<TurnCase>
{
};

INSTANTIATE_TEST_SUITE_P(Things, ChildTurnTest,
                         ::testing::Values(TurnCase{Thing::Character}, TurnCase{Thing::DynamicBody},
                                           TurnCase{Thing::StaticBody}, TurnCase{Thing::Trigger},
                                           TurnCase{Thing::Character, Vector3(2.0f, 2.0f, 2.0f)},
                                           TurnCase{Thing::Character, Vector3(-8.0f, 1.0f, 4.0f)},
                                           TurnCase{Thing::Character, Vector3(2.0f, 1.0f, 1.0f), Vector3(1.0f, 1.0f, 3.0f)},
                                           TurnCase{Thing::Character, kStretch, kNoStretch, true},
                                           TurnCase{Thing::DynamicBody, kStretch, kNoStretch, true},
                                           TurnCase{Thing::Character, Vector3(2.0f, 1.0f, 1.0f), Vector3(2.0f, 1.0f, 1.0f),
                                                    false, true},
                                           TurnCase{Thing::DynamicBody, kStretch, kNoStretch, false, true}));

// A game turns it as each engine call does: it keeps the scale that the Transform has.
TEST_P(ChildTurnTest, ATurnKeepsTheSize)
{
    const ECS::EntityHandle above = AddEntity({0.0, 0.0, 0.0}, GetParam().StretchAbove);
    const ECS::EntityHandle parent = AddEntity({0.0, 0.0, 0.0}, GetParam().Stretch, above);
    const Vector3 stretch(GetParam().Stretch.x * GetParam().StretchAbove.x, GetParam().Stretch.y * GetParam().StretchAbove.y,
                          GetParam().Stretch.z * GetParam().StretchAbove.z);
    const ECS::EntityHandle child = AddChild(GetParam().Turned, parent, stretch);
    ExpectSize(child, kNoStretch);
    const Vector3 recorded = RecordedScaleOf(child);
    if (GetParam().ParentMoves && GetParam().Turned == Thing::DynamicBody)
        Spin(child, Vector3(0.0f, 1.5f, 0.0f));
    float32 degrees = 0.0f;
    const auto turn = [&]
    {
        degrees += kTurnInAFrame;
        Write(child, TurnAboutUp(degrees), LocalSizeOf(child));
    };
    if (GetParam().InAStep)
        m_OnStep = turn;
    for (int frame = 0; frame < 120; ++frame)
    {
        if (GetParam().ParentMoves)
        {
            const float32 breath = 1.0f + 0.1f * std::sin(Mathematics::ToRadians(3.0f * static_cast<float32>(frame)));
            const Vector3& scale = GetParam().Stretch;
            Write(parent, TurnAboutUp(2.0f * static_cast<float32>(frame)), Vector3(scale.x * breath, scale.y, scale.z));
        }
        if (!GetParam().InAStep)
            turn();
        RunFrame();
    }
    ExpectSize(child, kNoStretch);
    // A rounding in each frame would add up in a long game.
    EXPECT_TRUE(Mathematics::SameVector(RecordedScaleOf(child), recorded));
}

// The physics turns the body too, and the platform turns under another stretched thing, so the axes have other lengths in the
// Transform after each frame.
TEST_F(ChildSizeTest, AGameThatTurnsAndGrowsAThingInOneFrameGetsJustItsGrowth)
{
    constexpr float32 kGrowth = 1.02f;
    constexpr int kFrames = 50;
    const ECS::EntityHandle above = AddEntity({0.0, 0.0, 0.0}, Vector3(2.0f, 1.0f, 1.0f));
    const ECS::EntityHandle parent = AddEntity({0.0, 0.0, 0.0}, kStretch, above);
    const Vector3 stretch(2.0f * kStretch.x, kStretch.y, kStretch.z);
    const ECS::EntityHandle spinning = AddChild(Thing::DynamicBody, parent, stretch);
    Spin(spinning, Vector3(0.5f, 3.0f, 1.0f));
    const ECS::EntityHandle standing = AddChild(Thing::Character, parent, stretch);
    const Vector3 recorded = RecordedScaleOf(spinning);
    for (int frame = 1; frame <= kFrames; ++frame)
    {
        const Quaternion turn = TurnAboutUp(kTurnInAFrame * static_cast<float32>(frame));
        Write(parent, TurnAboutUp(-2.0f * static_cast<float32>(frame)), kStretch);
        const Vector3 scale = LocalSizeOf(spinning);
        Write(spinning, turn, Vector3(scale.x, scale.y * kGrowth, scale.z));
        Write(standing, turn, LocalSizeOf(standing) * kGrowth);
        RunFrame();
    }
    const float32 size = std::pow(kGrowth, static_cast<float32>(kFrames));
    ExpectSize(spinning, Vector3(1.0f, size, 1.0f));
    ExpectSize(standing, Vector3(size, size, size));
    EXPECT_EQ(RecordedScaleOf(spinning).x, recorded.x) << "a rounding adds up on an axis that does not grow";
    EXPECT_EQ(RecordedScaleOf(spinning).z, recorded.z) << "a rounding adds up on an axis that does not grow";
}

// The physics turned the body, so its axes do not point along those of the parent.
TEST_F(ChildSizeTest, TheTransformKeepsTheScaleThatAGameWrites)
{
    const ECS::EntityHandle child = AddChild(Thing::DynamicBody, AddEntity({0.0, 0.0, 0.0}, kStretch), kStretch);
    TurnAndStop(child);
    const Vector3 scale(0.5f, 2.0f, 1.5f);
    for (int frame = 0; frame < 60; ++frame)
    {
        Write(child, TurnAboutUp(kTurnInAFrame * static_cast<float32>(frame)), scale);
        RunFrame();
        const Vector3 now = LocalSizeOf(child);
        ASSERT_NEAR(now.x, scale.x, kSameSize) << "frame " << frame;
        ASSERT_NEAR(now.y, scale.y, kSameSize) << "frame " << frame;
        ASSERT_NEAR(now.z, scale.z, kSameSize) << "frame " << frame;
    }
}

TEST_F(ChildSizeTest, ANewParentKeepsTheSizeInTheWorld)
{
    const ECS::EntityHandle first = AddEntity({0.0, 0.0, 0.0}, kStretch);
    const ECS::EntityHandle second = AddEntity({5.0, 0.0, 0.0}, Vector3(1.0f, 2.0f, 6.0f));
    const ECS::EntityHandle child = AddChild(Thing::DynamicBody, first, kStretch);
    Spin(child, Vector3(1.0f, 2.0f, 3.0f));
    const ECS::EntityHandle parents[] = {second, ECS::EntityHandle{}, first};
    for (int change = 0; change < 12; ++change)
    {
        for (int frame = 0; frame < 5; ++frame)
            RunFrame();
        Components::ReparentKeepingWorldPose(m_World, child, parents[change % 3]);
    }
    RunFrame();
    ExpectSize(child, kNoStretch);
}

// A game takes a thing into a hand, whose bones have the scale 0.01, and gives it its place, its turn and its scale there.
TEST_F(ChildSizeTest, ANewParentAndANewScaleInOneFrameGiveThatScale)
{
    const Vector3 ofBones(0.01f, 0.01f, 0.01f);
    const ECS::EntityHandle hand = AddEntity({5.0, 0.0, 0.0}, ofBones);
    const ECS::EntityHandle fromATable = AddChild(Thing::DynamicBody, AddEntity({0.0, 0.0, 0.0}, kStretch), kStretch);
    const ECS::EntityHandle fromTheGround = AddChild(Thing::DynamicBody, {}, kNoStretch);
    for (const ECS::EntityHandle item : {fromATable, fromTheGround})
    {
        m_World.AddComponentImmediate(item, Components::Parent{hand});
        Write(item, TurnAboutUp(40.0f), Vector3(200.0f, 50.0f, 100.0f));
        RunFrame();
        ExpectSize(item, Vector3(2.0f, 0.5f, 1.0f));
    }
}

// A game can also write the numbers that the thing had under the parent of before. They mean another size now.
TEST_F(ChildSizeTest, TheSameScaleUnderANewParentIsAnotherSize)
{
    constexpr float32 kOfBones = 0.01f;
    const ECS::EntityHandle hand = AddEntity({5.0, 0.0, 0.0}, Vector3(kOfBones, kOfBones, kOfBones));
    const ECS::EntityHandle fromATable = AddChild(Thing::DynamicBody, AddEntity({0.0, 0.0, 0.0}, kStretch), kStretch);
    const ECS::EntityHandle fromTheGround = AddChild(Thing::DynamicBody, {}, kNoStretch);
    for (const ECS::EntityHandle item : {fromATable, fromTheGround})
    {
        const Vector3 scale = LocalSizeOf(item);
        m_World.AddComponentImmediate(item, Components::Parent{hand});
        Write(item, TurnAboutUp(40.0f), scale);
        RunFrame();
        ExpectSize(item, scale * kOfBones);
    }
}

// The scale that a game writes counts under the parent as the game left it.
TEST_F(ChildSizeTest, AGameScalesAPlatformAndAThingOnItInOneFrame)
{
    const ECS::EntityHandle parent = AddEntity({0.0, 0.0, 0.0}, kStretch);
    const ECS::EntityHandle child = AddChild(Thing::Character, parent, kStretch);
    Write(parent, Quaternion::Identity(), Vector3(16.0f, 2.0f, 8.0f));
    Write(child, TurnAboutUp(40.0f), Vector3(0.125f, 1.5f, 0.75f)); // The first one is the scale that it had.
    RunFrame();
    ExpectSize(child, Vector3(2.0f, 3.0f, 6.0f));
}

// A game hides a thing with the scale 0 and shows it again with the scale that it had.
TEST_F(ChildSizeTest, AThingThatHadNoSizeComesBack)
{
    const ECS::EntityHandle child = AddChild(Thing::DynamicBody, AddEntity({0.0, 0.0, 0.0}, kStretch), kStretch);
    TurnAndStop(child);
    for (int time = 0; time < 5; ++time)
    {
        const Vector3 scale = LocalSizeOf(child);
        Write(child, Quaternion::Identity(), Vector3(0.0f, 0.0f, 0.0f));
        RunFrame();
        Write(child, Quaternion::Identity(), scale);
        RunFrame();
    }
    ExpectSize(child, kNoStretch);
}

// A game can look for the turn in the world and put it under the parent.
TEST_F(ChildSizeTest, ATurnInTheWorldKeepsTheSize)
{
    // Turned under another stretched thing, so its axes are not at right angles.
    const ECS::EntityHandle above = AddEntity({0.0, 0.0, 0.0}, Vector3(20.0f, 1.0f, 1.0f));
    const Vector3 stretch(1.0f, 1.0f, 5.0f);
    const ECS::EntityHandle parent = AddEntity({0.0, 0.0, 0.0}, stretch, above);
    Write(parent, TurnAboutUp(45.0f), stretch);
    const ECS::EntityHandle child = AddChild(Thing::Character, parent, kNoStretch);
    const Vector3 size = SizeOf(m_World.GetComponent<WorldTransform>(child)->Basis);
    for (int frame = 1; frame <= 120; ++frame)
    {
        const Transform placed = Transform::FromTRS(m_World.GetComponent<WorldTransform>(child)->Position,
                                                    TurnAboutUp(kTurnInAFrame * static_cast<float32>(frame)),
                                                    SizeOf(m_World.GetComponent<WorldTransform>(child)->Basis));
        *m_World.GetComponentForWrite<Transform>(child) = Components::LocalTransformUnder(
            WorldTransform{placed.Position, placed.Basis}, m_World.GetComponent<WorldTransform>(parent));
        RunFrame();
    }
    ExpectSize(child, size);
}

// What is under a turned thing is placed with its size: a sword on a character, 1 m beside it. The step puts it there.
TEST_F(ChildSizeTest, ASwordOnATurnedCharacterKeepsItsPlaceInEachStep)
{
    const ECS::EntityHandle character = AddChild(Thing::Character, AddEntity({0.0, 0.0, 0.0}, kStretch), kStretch);
    const ECS::EntityHandle sword = AddEntity({1.0, 0.0, 0.0}, kNoStretch, character);
    AddBody(sword, MotionType::Kinematic);
    RunFrame();
    float32 degrees = 0.0f;
    m_OnStep = [&]
    {
        degrees += kTurnInAFrame;
        Write(character, TurnAboutUp(degrees), LocalSizeOf(character));
    };
    const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    for (int frame = 0; frame < 120; ++frame)
    {
        RunFrame();
        const Vector3 away = physics.GetBodyTransform(m_World.GetComponent<PhysicsBody>(sword)->body).position -
                             m_World.GetComponent<WorldTransform>(character)->Position;
        ASSERT_NEAR(away.Length(), 1.0f, 0.01f) << "frame " << frame;
    }
    ExpectSize(sword, kNoStretch);
}

// The writeback of a frame comes to the loose body first, when the turned one under which it is has its new Transform still.
TEST_F(ChildSizeTest, ALooseBodyUnderATurnedBodyKeepsItsPlace)
{
    const ECS::EntityHandle platform = AddEntity({0.0, 0.0, 0.0}, kStretch);
    const Vector3 scale(1.0f / kStretch.x, 1.0f / kStretch.y, 1.0f / kStretch.z);
    const ECS::EntityHandle turned = AddEntity({0.0, 3.0, 0.0}, scale);
    const ECS::EntityHandle loose = AddEntity({2.0, 0.0, 3.0}, kNoStretch, turned);
    AddBody(loose, MotionType::Dynamic);
    m_World.AddComponentImmediate(turned, Components::Parent{platform});
    AddBody(turned, MotionType::Dynamic);
    RunFrame();
    const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    for (int frame = 1; frame <= 60; ++frame)
    {
        Write(turned, TurnAboutUp(kTurnInAFrame * static_cast<float32>(frame)), LocalSizeOf(turned));
        RunFrame();
        WorldTransform placed{};
        Components::ComposeWorldPose(*m_World.GetComponent<WorldTransform>(turned), *m_World.GetComponent<Transform>(loose),
                                     placed);
        const Vector3 offset =
            placed.Position - physics.GetBodyTransform(m_World.GetComponent<PhysicsBody>(loose)->body).position;
        ASSERT_LT(offset.Length(), 0.001f) << "frame " << frame;
    }
    ExpectSize(loose, kNoStretch);
}

} // namespace
} // namespace GameEngine
