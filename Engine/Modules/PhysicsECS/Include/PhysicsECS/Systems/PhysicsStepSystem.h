#pragma once

#include "PhysicsECS/Systems/PhysicsAwakeAndMovedBodies.h"

#include "Components/Transform.h"
#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Physics/PhysicsTypes.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Components
{
struct Parent;
struct PhysicsBody;
}

namespace GameEngine::Physics
{
class PhysicsWorld;
}

namespace GameEngine::PhysicsECS
{
class GroundHold;
class KinematicParentPoses;
struct KinematicParentPose;
class PhysicsInitSystem;

// Steps the physics world once per SimulationClock tick with the fixed delta.
// Syncs Frame-cadence WorldTransforms over the frame's steps and Simulation-cadence local
// Transforms (a body's own and those of its ancestors) over one fixed step, stores pre-step poses only
// for bodies and characters whose poses can change, and refreshes the characters' ground state after the step.
class PhysicsStepSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    PhysicsStepSystem();
    ~PhysicsStepSystem() override;

    const char* GetName() const override { return "PhysicsStepSystem"; }
    // Contact and trigger handlers run inside the step and call the engine's main-thread script API
    // (entity.Physics, an unsubscribe), so the step runs on the updating thread, outside any job,
    // whatever else its wave holds.
    bool RequiresExclusiveUpdate() const override { return true; }
    void Update(ECS::World& world, float32 deltaTime) override;
    std::size_t GetObservedLocalPoseCountForTests() const { return m_LastObservedLocal.size(); }
    // The ancestors compared and the bodies visited under them in the last step. 0 while no ancestor can have moved.
    uint32 GetKinematicParentChecksForTests() const { return m_KinematicParentChecks; }

private:
    // A kinematic body the pass gave a velocity, and the pose it moves to.
    struct MovingBody
    {
        Physics::BodyHandle body{};
        Physics::Transform target{};
        bool moved = false;
        // Stops on the next step of the same frame if not moved again.
        bool stepScoped = false;
    };

    struct ObservedLocalPose
    {
        Physics::BodyHandle Body{};
        Components::WorldTransform ComposedFromTransform{};
        Components::WorldTransform WorldPose{};
        // The body is at ComposedFromTransform, not at WorldPose: a step built it there, only an ancestor moved it, or
        // the physics places an ancestor.
        bool IsAheadOfWorldTransform = false;
    };

    // The arguments of one SyncKinematicBodies call.
    struct KinematicSync
    {
        ECS::World& World;
        Physics::PhysicsWorld& Physics;
        float32 WorldMoveDuration = 0.0f;
        float32 StepDuration = 0.0f;
        bool IsFirstStepOfFrame = false;
    };

    enum class KinematicBodies : uint8
    {
        WithoutParent,
        WithParent,
    };

    void ResetTrackingIfWorldChanged(const ECS::World& world);
    void ObserveBuiltBodies(ECS::World& world, const Physics::PhysicsWorld& physics,
                            std::span<const ECS::EntityHandle> builtBodies);
    void RecordKinematicMove(Physics::PhysicsWorld& physics, Physics::BodyHandle handle,
                             MovingBody* existing, const Physics::Transform& pose,
                             float32 duration, bool stepScoped, bool updateExistingInPlace);
    void SyncChangedWorldTransform(const KinematicSync& sync, ECS::EntityHandle entity,
                                   const Components::WorldTransform& worldTransform,
                                   const Components::PhysicsBody& body, const Components::Transform* localTransform,
                                   const Components::Parent* parent);
    void SyncChangedLocalTransform(const KinematicSync& sync, ECS::EntityHandle entity,
                                   const Components::Transform& localTransform,
                                   const Components::WorldTransform& worldTransform,
                                   const Components::PhysicsBody& body, const KinematicParentPose& parentPose,
                                   bool writeWorldTransform);
    void SyncWorldTransforms(const KinematicSync& sync, KinematicBodies bodies);
    void SyncLocalTransforms(const KinematicSync& sync, KinematicBodies bodies);
    void SyncBodiesUnderMovedAncestors(const KinematicSync& sync);
    void SyncKinematicBodies(const KinematicSync& sync);
    MovingBody* FindMovingBody(Physics::BodyHandle body);
    void StopArrivedBodies(Physics::PhysicsWorld& physics);
    void KeepPosesBeforeStep(ECS::World& world, Physics::PhysicsWorld& physics);
    void KeepCharacterPosesBeforeStep(ECS::World& world, Physics::PhysicsWorld& physics);
    void RefreshCharacterGround(ECS::World& world, Physics::PhysicsWorld& physics);

    // The bodies moved on the last frame that ran a step, sorted by handle. On the next such frame, a body
    // whose Transform did not move has arrived: it is placed on its exact pose, its velocity is set to zero
    // and it leaves the list. Handles belong to one physics world, so the list is cleared when the world
    // changes.
    std::vector<MovingBody> m_Moving;
    std::vector<MovingBody> m_NextMoving;
    std::vector<ECS::EntityHandle> m_SyncedWorldTransforms;
    FastHashSet<uint64> m_HandledThisPass;
    // Last observed composed world pose from Transform, keyed by BodyHandle::Value().
    // Invalid handles are erased on each SyncKinematicBodies call.
    FastHashMap<uint64, ObservedLocalPose> m_LastObservedLocal;
    UniquePtr<KinematicParentPoses> m_ParentPoses;
    uint32 m_KinematicParentChecks = 0u;
    ECS::ChangeGate m_TransformGate;
    ECS::ChangeGate m_LocalTransformGate;
    uint64 m_WorldId = 0u;
    std::uint64_t m_PhysicsWorldGeneration = 0u;

    // KeepPosesBeforeStep state: the bodies awake or moved before the step, the gate of its Changed<PhysicsBody> visit
    // and the rows it wrote. The gate and the world keys are reset when either world changes.
    PhysicsAwakeAndMovedBodies m_AwakeAndMoved;
    ECS::ChangeGate m_PoseGate;
    std::vector<ECS::EntityHandle> m_PoseWrites;
    uint64 m_PoseWorldId = 0u;
    std::uint64_t m_PosePhysicsWorldGeneration = 0u;

    // One controller of each chunk whose stored pose KeepCharacterPosesBeforeStep changed in this step.
    std::vector<ECS::EntityHandle> m_CharacterPoseChunks;
    // One controller of each chunk whose ground state RefreshCharacterGround changed in this step.
    std::vector<ECS::EntityHandle> m_CharacterGroundChunks;
    // One character of each chunk in which a character came to another ground in this step.
    std::vector<ECS::EntityHandle> m_StandsOnChunks;

    UniquePtr<GroundHold> m_GroundHold;

    // Builds the bodies that a step spawns; it keeps its own change gates, one run per step.
    UniquePtr<PhysicsInitSystem> m_StepInitializer;
};
} // namespace GameEngine::PhysicsECS
