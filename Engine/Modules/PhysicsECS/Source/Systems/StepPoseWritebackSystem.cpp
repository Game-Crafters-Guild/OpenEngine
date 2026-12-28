#include "PhysicsECS/Systems/StepPoseWritebackSystem.h"

#include "PhysicsPoseWriteback.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "Physics/PhysicsWorld.h"

#include <utility>

namespace GameEngine::PhysicsECS
{
namespace
{
/// True when both bases turn the same way, at any scale.
bool IsSameTurn(const Mathematics::Matrix3x3& a, const Mathematics::Matrix3x3& b)
{
    constexpr float32 kRounding = 1.0e-5f;
    for (int column = 0; column < 3; ++column)
    {
        const Mathematics::Vector3 axisOfA(a[column]);
        const Mathematics::Vector3 axisOfB(b[column]);
        const float32 scale = axisOfA.Length() * axisOfB.Length();
        if ((axisOfA * axisOfB.Length() - axisOfB * axisOfA.Length()).Length() > kRounding * scale)
            return false;
    }
    return true;
}
} // namespace

void StepPoseWritebackSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    Physics::PhysicsWorld* const physics = PhysicsWorldService::TryGet();
    if (!physics)
        return;
    ResetForNewWorld(world, PhysicsWorldService::GetWorldGeneration());
    m_ParentPoses.clear();
    m_IsFirstStepOfFrame = world.GetSimulationClock().GetStepInFrame() <= 1u;
    if (m_IsFirstStepOfFrame)
        m_WrittenByFrame.clear();
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    WriteBodies(world, *physics);
    WriteCharacters(world, *physics);
    m_Gate.LastRunVersion = entryVersion;
}

void StepPoseWritebackSystem::ResetForNewWorld(const ECS::World& world, uint64 physicsGeneration)
{
    const bool isSameWorld = std::exchange(m_WorldId, world.GetWorldId()) == world.GetWorldId();
    const bool isSameScene =
        std::exchange(m_WorldReset, world.GetLifecycleResetGeneration()) == world.GetLifecycleResetGeneration();
    const bool isSamePhysics = std::exchange(m_PhysicsWorldGeneration, physicsGeneration) == physicsGeneration;
    if (isSameWorld && isSameScene && isSamePhysics)
        return;
    m_Gate = {};
    // A step can clear the world, and a new entity can get the handle of an old one.
    m_WrittenByFrame.clear();
}

void StepPoseWritebackSystem::WriteBodies(ECS::World& world, Physics::PhysicsWorld& physics)
{
    using namespace Components;
    auto query = world.Query<ECS::Read<Transform>, ECS::Read<WorldTransform>, ECS::Read<PhysicsBody>, ECS::Optional<Parent>>();
    query.Without<KinematicBody>();
    if (query.Count() == 0u)
        return;
    // It marks the bodies that are awake. The writeback of the frame marked the others that it drew. The step and that writeback
    // read the record of moves too.
    m_AwakeAndMoved.Refresh(world, physics, Physics::MovedBodyRecord::Keep);
    query.Changed<Transform, PhysicsBody>(m_Gate);
    query.Each([&](ECS::EntityHandle entity, const Transform& transform, const WorldTransform& worldTransform,
                   const PhysicsBody& body, const Parent* parent)
               { WriteBody(world, physics, entity, transform, worldTransform, body, parent); });
    StampWrittenRows(world, ECS::GetComponentTypeId<PhysicsBody>());
}

void StepPoseWritebackSystem::WriteBody(ECS::World& world, const Physics::PhysicsWorld& physics, ECS::EntityHandle entity,
                                        const Components::Transform& transform,
                                        const Components::WorldTransform& worldTransform,
                                        const Components::PhysicsBody& body, const Components::Parent* parent)
{
    // A new kinematic body gets its tag after its first step, and the game can move it in that step.
    if (!body.initialized || body.motionType == Physics::MotionType::Kinematic || !physics.IsBodyValid(body.body))
        return;
    const Components::PhysicsWritebackRecord& record = body.WritebackRecord;
    const WrittenByFrame* byFrame = FindWrittenByFrame(entity, transform, record);
    const Components::WorldTransform* parentPose = FindParentPose(world, physics, entity, parent);
    const Physics::Transform* moving = m_AwakeAndMoved.Find(entity);
    const bool isAtRest = !moving && body.MovingStepVersion <= m_Gate.LastRunVersion;
    const bool isParentAtRest = parentPose ? HoldsRecordedParentPose(*parentPose, record) : !record.HasParent;
    if (!byFrame && isAtRest && isParentAtRest && HoldsRecordedPose(nullptr, transform, worldTransform, record))
        return;
    WritePose(world, entity, moving ? *moving : physics.GetBodyTransform(body.body), transform, worldTransform, record,
              parentPose, byFrame);
}

void StepPoseWritebackSystem::WriteCharacters(ECS::World& world, const Physics::PhysicsWorld& physics)
{
    auto query = world.Query<ECS::Read<Components::Transform>, ECS::Read<Components::WorldTransform>,
                             ECS::Read<Components::CharacterController>, ECS::Optional<Components::Parent>>();
    // The writeback of the frame marked the characters that it drew. After a step of the same frame nothing marks those that
    // moved in it.
    if (m_IsFirstStepOfFrame)
        query.Changed<Components::Transform, Components::CharacterController>(m_Gate);
    query.Each(
        [&](ECS::EntityHandle entity, const Components::Transform& transform, const Components::WorldTransform& worldTransform,
            const Components::CharacterController& controller, const Components::Parent* parent)
        {
            const Components::PhysicsWritebackRecord& record = controller.WritebackRecord;
            if (!controller.initialized || !physics.IsCharacterValid(controller.character))
                return;
            // On a server without a picture the writeback of the frame left it at the pose of its step.
            if (m_IsFirstStepOfFrame && !parent && HoldsRecordedPose(nullptr, transform, worldTransform, record))
                return;
            WritePose(world, entity, physics.GetCharacterTransform(controller.character), transform, worldTransform, record,
                      FindParentPose(world, physics, entity, parent), FindWrittenByFrame(entity, transform, record));
        });
    StampWrittenRows(world, ECS::GetComponentTypeId<Components::CharacterController>());
}

const StepPoseWritebackSystem::WrittenByFrame* StepPoseWritebackSystem::FindWrittenByFrame(
    ECS::EntityHandle entity, const Components::Transform& transform, const Components::PhysicsWritebackRecord& record)
{
    if (!m_IsFirstStepOfFrame)
    {
        const auto it = m_WrittenByFrame.find(entity.Bits());
        if (it == m_WrittenByFrame.end())
            return nullptr;
        // The first step has moved the entity on from a place that the frame wrote. A look stays.
        it->second.HasX = it->second.HasY = it->second.HasZ = false;
        return &it->second;
    }
    // A new body has no record yet: it was made at its Transform.
    if (!record.HasCachedWorldScale || HoldsWrittenTransform(transform, record))
        return nullptr;
    const WrittenByFrame written{.Value = transform,
                                 .HasX = transform.Position.X != record.WrittenPosition.X,
                                 .HasY = transform.Position.Y != record.WrittenPosition.Y,
                                 .HasZ = transform.Position.Z != record.WrittenPosition.Z,
                                 .HasTurn = !IsSameTurn(transform.Basis, record.WrittenBasis)};
    if (!written.HasX && !written.HasY && !written.HasZ && !written.HasTurn)
        return nullptr;
    return &(m_WrittenByFrame[entity.Bits()] = written);
}

bool StepPoseWritebackSystem::PutBack(const WrittenByFrame& written, Components::Transform& transform)
{
    const Components::Transform before = transform;
    if (written.HasX)
        transform.Position.X = written.Value.Position.X;
    if (written.HasY)
        transform.Position.Y = written.Value.Position.Y;
    if (written.HasZ)
        transform.Position.Z = written.Value.Position.Z;
    // At the scale of now, which a step can have changed.
    for (int column = 0; written.HasTurn && column < 3; ++column)
    {
        const Mathematics::Vector3 axis(written.Value.Basis[column]);
        const float32 length = axis.Length();
        if (length > 0.0f)
            transform.Basis[column] = glm::vec3(axis * (Mathematics::Vector3(transform.Basis[column]).Length() / length));
    }
    return transform.Position != before.Position || transform.Basis.GetGLM() != before.Basis.GetGLM();
}

const Components::WorldTransform* StepPoseWritebackSystem::FindParentPose(ECS::World& world,
                                                                          const Physics::PhysicsWorld& physics,
                                                                          ECS::EntityHandle entity,
                                                                          const Components::Parent* parent)
{
    if (!HasLiveParentWorldTransform(world, entity, parent))
        return nullptr;
    const auto [pose, added] = m_ParentPoses.try_emplace(parent->Entity.Bits());
    if (added)
        pose->second = ComputeStepWorldPose(world, physics, parent->Entity);
    return &pose->second;
}

void StepPoseWritebackSystem::WritePose(ECS::World& world, ECS::EntityHandle entity, const Physics::Transform& pose,
                                        const Components::Transform& transform,
                                        const Components::WorldTransform& worldTransform,
                                        const Components::PhysicsWritebackRecord& record,
                                        const Components::WorldTransform* parentPose, const WrittenByFrame* byFrame)
{
    // The rows are written under read bindings; StampWrittenRows grants the writes.
    auto& writtenTransform = const_cast<Components::Transform&>(transform);
    const Components::Parent* parent = parentPose ? world.GetComponent<Components::Parent>(entity) : nullptr;
    ParentResolutionContext resolution{};
    resolution.KnownParentPose = parentPose;
    const PhysicsPoseWrite write = WritePhysicsPose(
        world, entity, pose, /*interpolateFrom=*/nullptr, /*alpha=*/1.0f, writtenTransform,
        const_cast<Components::WorldTransform&>(worldTransform),
        const_cast<Components::PhysicsWritebackRecord&>(record), parent, parent ? &resolution : nullptr);
    // A step can write just what the physics holds. Then only this changes the Transform.
    const bool isPutBack = byFrame && PutBack(*byFrame, writtenTransform);
    if (write.Composed)
        m_ComposedRows.push_back(entity);
    if (write.TransformWritten || isPutBack)
        m_ChangedTransforms.push_back(entity);
    if (write.WorldTransformWritten)
        m_ChangedWorldTransforms.push_back(entity);
}

void StepPoseWritebackSystem::StampWrittenRows(ECS::World& world, ECS::ComponentTypeId recordType)
{
    const auto stamp = [&world](std::vector<ECS::EntityHandle>& rows, ECS::ComponentTypeId type)
    {
        world.StampComponentWriteBatch(rows.data(), rows.size(), type);
        rows.clear();
    };
    stamp(m_ComposedRows, recordType);
    stamp(m_ChangedTransforms, ECS::GetComponentTypeId<Components::Transform>());
    stamp(m_ChangedWorldTransforms, ECS::GetComponentTypeId<Components::WorldTransform>());
}
} // namespace GameEngine::PhysicsECS
