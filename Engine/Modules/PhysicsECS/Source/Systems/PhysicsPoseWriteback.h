#pragma once

#include "OrdinaryAncestorPoses.h"

#include "Components/Transform.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Physics
{
class PhysicsWorld;
struct Transform;
} // namespace GameEngine::Physics

namespace GameEngine::Components
{
struct CharacterController;
struct Parent;
struct PhysicsBody;
struct PhysicsWritebackRecord;
} // namespace GameEngine::Components

namespace GameEngine::PhysicsECS
{

/// What WritePhysicsPose did to one entity, so callers using read-only queries can stamp
/// ECS column versions exclusively for entities whose bytes changed.
struct PhysicsPoseWrite
{
    /// The pose was composed and the record was written; false when the entity was skipped as unchanged.
    bool Composed = false;
    /// The Transform bytes changed.
    bool TransformWritten = false;
    /// The WorldTransform bytes changed (with its Version bump and dirty-feed entry).
    bool WorldTransformWritten = false;
};

struct ResolvedParentPoseEntry
{
    Components::WorldTransform World{};
    uint64 PhysicsAnchorBits = 0u;
    /// The parent's entry in the ordinary ancestors; kNone when an ancestor holds a physics component.
    uint32 OrdinaryParent = OrdinaryAncestorPoses::kNone;
    bool HasPose = false;
};

struct ParentWorldCache
{
    FastHashMap<uint64, ResolvedParentPoseEntry> Entries;

    void Clear() { Entries.clear(); }
};

/// The inputs and outputs of one resolve of a parent's world pose.
struct ParentResolutionContext
{
    const Physics::PhysicsWorld* Physics = nullptr;
    /// The parent's pose when the caller knows it: nothing is walked.
    const Components::WorldTransform* KnownParentPose = nullptr;
    /// The chains walked in this pass, shared by the dynamic bodies and characters under one parent.
    ParentWorldCache* Cache = nullptr;
    /// Receives each ordinary chain that is walked.
    OrdinaryAncestorPoses* OrdinaryAncestors = nullptr;
    bool IsDynamicPhysicsEntity = false;

    /// Out: the parent's entry in OrdinaryAncestors, or kNone.
    uint32 OrdinaryParent = OrdinaryAncestorPoses::kNone;
    /// Out: the chain was walked.
    bool Walked = false;
};

/// True when `transform` holds the bytes that the writeback wrote last: nothing else has moved its entity since.
bool HoldsWrittenTransform(const Components::Transform& transform,
                           const Components::PhysicsWritebackRecord& record) noexcept;

/// True when `record` is valid and the interpolation endpoint, Transform, and WorldTransform bytes
/// match the last committed writeback (reads no backend state and excludes the parent pose check).
bool HoldsRecordedPose(const Physics::Transform* interpolateFrom,
                       const Components::Transform& transform,
                       const Components::WorldTransform& worldTransform,
                       const Components::PhysicsWritebackRecord& record) noexcept;

/// True when `record` was committed under a parent at the world pose `parentPose`.
bool HoldsRecordedParentPose(const Components::WorldTransform& parentPose,
                             const Components::PhysicsWritebackRecord& record) noexcept;

/// True when `record` is valid and the backend pose, interpolation endpoint, Transform, and
/// WorldTransform bytes all match the last committed writeback (excluding parent pose check).
bool IsPoseAndTransformUnchanged(const Physics::Transform& current,
                                 const Physics::Transform* interpolateFrom,
                                 const Components::Transform& transform,
                                 const Components::WorldTransform& worldTransform,
                                 const Components::PhysicsWritebackRecord& record) noexcept;

/// True when `parent` names a distinct live entity holding a WorldTransform.
bool HasLiveParentWorldTransform(const ECS::World& world,
                                 ECS::EntityHandle entity,
                                 const Components::Parent* parent);

/// True for an entity with the KinematicBody tag and a built kinematic body.
bool IsInitializedKinematicBody(const ECS::World& world, ECS::EntityHandle entity);

/// The WorldTransform of a kinematic body that is on and has no Parent component, or null for each other entity and
/// before the hierarchy resolves it. The step syncs such a root to its WorldTransform before the bodies under it.
const Components::WorldTransform* FindSyncedKinematicRootPose(ECS::World& world, ECS::EntityHandle entity);

/// True when the WorldTransform of `entity` was written after its Transform. The versions are for the whole chunk.
bool HasNewerWorldTransform(const ECS::World& world, ECS::EntityHandle entity);

/// The world pose that `physics` holds now for a live dynamic or static body or a live character, with its world scale.
/// Returns false for each other entity.
bool ReadSimulatedPose(ECS::World& world,
                       const Physics::PhysicsWorld& physics,
                       ECS::EntityHandle entity,
                       Components::WorldTransform& outPose);

/// The world pose of `entity` in this step: its pose in the physics world (ReadSimulatedPose), or else its Transform
/// under the pose of its parent, found in the same way. The Transform of a simulated body has the pose before the solve, or
/// what a script wrote. A kinematic root above `entity` is at its WorldTransform when that is newer than its Transform.
Components::WorldTransform ComputeStepWorldPose(ECS::World& world,
                                                const Physics::PhysicsWorld& physics,
                                                ECS::EntityHandle entity);

/// Writes a backend pose to Transform and WorldTransform, preserving un-sheared world scale and
/// inverting `parent`'s current world pose (null for an unparented entity). A parent needs `resolutionContext`.
PhysicsPoseWrite WritePhysicsPose(ECS::World& world,
                                  ECS::EntityHandle entity,
                                  const Physics::Transform& current,
                                  const Physics::Transform* interpolateFrom,
                                  float32 alpha,
                                  Components::Transform& transform,
                                  Components::WorldTransform& worldTransform,
                                  Components::PhysicsWritebackRecord& record,
                                  const Components::Parent* parent = nullptr,
                                  ParentResolutionContext* resolutionContext = nullptr);

/// Pass 1 for a parented entity: updates WorldTransform from the backend pose without touching
/// local Transform yet, so every dynamic parent's WorldTransform is fresh before pass 2 runs.
/// It resolves the parent only for a body whose world scale is not recorded.
PhysicsPoseWrite WritePhysicsWorldPoseOnly(ECS::World& world,
                                           ECS::EntityHandle entity,
                                           const Physics::Transform& current,
                                           const Physics::Transform* interpolateFrom,
                                           float32 alpha,
                                           const Components::Transform& transform,
                                           Components::WorldTransform& worldTransform,
                                           const Components::PhysicsWritebackRecord& record,
                                           const Components::Parent& parent,
                                           ParentResolutionContext& resolutionContext);

/// Pass 2 for a parented entity: recomputes world scale against the parent's fresh WorldTransform
/// (updating WorldTransform if Pass 1 saw a stale parent or external Transform.Basis edit), writes
/// local Transform relative to the parent, and commits `record`.
PhysicsPoseWrite WritePhysicsParentedLocalPose(ECS::World& world,
                                               ECS::EntityHandle entity,
                                               const Physics::Transform& current,
                                               const Physics::Transform* interpolateFrom,
                                               float32 alpha,
                                               Components::Transform& transform,
                                               Components::WorldTransform& worldTransform,
                                               Components::PhysicsWritebackRecord& record,
                                               const Components::Parent& parent,
                                               bool hadWorldPoseBeforePass1,
                                               ParentResolutionContext& resolutionContext);

/// Copies the grounded state and the ground normal of the controller's live character into the controller.
/// Returns true when a value changed (a bit compare); false when the controller already held them.
bool WriteCharacterGround(const Physics::PhysicsWorld& physics, Components::CharacterController& controller);

/// The entity under the controller's live character, or no entity in the air.
ECS::EntityHandle FindCharacterGround(const Physics::PhysicsWorld& physics,
                                      const Components::CharacterController& controller);

} // namespace GameEngine::PhysicsECS
