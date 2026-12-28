#pragma once

#include "PhysicsECS/Systems/PhysicsAwakeAndMovedBodies.h"

#include "Components/Transform.h"
#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::Components
{
struct Parent;
struct PhysicsBody;
struct PhysicsWritebackRecord;
} // namespace GameEngine::Components

namespace GameEngine::Physics
{
class PhysicsWorld;
struct Transform;
} // namespace GameEngine::Physics

namespace GameEngine::PhysicsECS
{
struct PhysicsPoseWrite;

/// Begins each step for the characters and the loose bodies: their Transforms hold the pose after the last step. The writebacks
/// of a frame leave them between the last two steps, for the picture. So what a system of the step reads does not change with
/// the frame rate. What a frame system wrote after the last picture stays: a turn for each step of its frame, so a character walks
/// where the player looks, and a place for the first one. What a step wrote is gone before the next step. A scale stays.
class StepPoseWritebackSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    const char* GetName() const override { return "StepPoseWritebackSystem"; }
    // It writes Transforms under read bindings, and each other system of the step can read them.
    bool RequiresExclusiveUpdate() const override { return true; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    /// What a frame system wrote into the Transform of an entity after the last picture.
    struct WrittenByFrame
    {
        Components::Transform Value{};
        bool HasX = false;
        bool HasY = false;
        bool HasZ = false;
        bool HasTurn = false;
    };

    void ResetForNewWorld(const ECS::World& world, uint64 physicsGeneration);
    void WriteBodies(ECS::World& world, Physics::PhysicsWorld& physics);
    void WriteCharacters(ECS::World& world, const Physics::PhysicsWorld& physics);
    // Writes the pose of a body that moved since the last run, or that the picture drew under a moving parent.
    void WriteBody(ECS::World& world, const Physics::PhysicsWorld& physics, ECS::EntityHandle entity,
                   const Components::Transform& transform, const Components::WorldTransform& worldTransform,
                   const Components::PhysicsBody& body, const Components::Parent* parent);
    // Null when a frame system wrote no place and no turn. In the first step of a frame it finds out, and keeps it for the
    // later steps: what they find in the Transform can come from a step.
    const WrittenByFrame* FindWrittenByFrame(ECS::EntityHandle entity, const Components::Transform& transform,
                                             const Components::PhysicsWritebackRecord& record);
    // True when it changed the Transform.
    static bool PutBack(const WrittenByFrame& written, Components::Transform& transform);
    // Writes `pose` under `parentPose`, null for an entity with no live parent. What `byFrame` holds stays in the Transform.
    void WritePose(ECS::World& world, ECS::EntityHandle entity, const Physics::Transform& pose,
                   const Components::Transform& transform, const Components::WorldTransform& worldTransform,
                   const Components::PhysicsWritebackRecord& record, const Components::WorldTransform* parentPose,
                   const WrittenByFrame* byFrame);
    // The pose of the live parent in this step, or null. The WorldTransform of a parent is from the last frame.
    const Components::WorldTransform* FindParentPose(ECS::World& world, const Physics::PhysicsWorld& physics,
                                                     ECS::EntityHandle entity, const Components::Parent* parent);
    // Marks the columns of the rows that the writes changed, with `recordType` for the component that holds the record.
    void StampWrittenRows(ECS::World& world, ECS::ComponentTypeId recordType);

    PhysicsAwakeAndMovedBodies m_AwakeAndMoved;
    std::vector<ECS::EntityHandle> m_ComposedRows;
    std::vector<ECS::EntityHandle> m_ChangedTransforms;
    std::vector<ECS::EntityHandle> m_ChangedWorldTransforms;
    // The poses of the parents in this step, one for each parent.
    FastHashMap<uint64, Components::WorldTransform> m_ParentPoses;
    FastHashMap<uint64, WrittenByFrame> m_WrittenByFrame;
    bool m_IsFirstStepOfFrame = true;
    ECS::ChangeGate m_Gate{};
    uint64 m_WorldId = 0;
    uint64 m_WorldReset = 0;
    uint64 m_PhysicsWorldGeneration = 0;
};
} // namespace GameEngine::PhysicsECS
