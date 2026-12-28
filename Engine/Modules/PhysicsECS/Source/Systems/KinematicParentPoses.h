#pragma once

#include "OrdinaryAncestorPoses.h"

#include "Components/Transform.h"
#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <cstddef>
#include <vector>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Physics
{
class PhysicsWorld;
} // namespace GameEngine::Physics

namespace GameEngine::PhysicsECS
{
/// The pose that places a parented kinematic body.
struct KinematicParentPose
{
    /// Null for a body that the hierarchy takes as a root: its parent is dead or has no Transform.
    const Components::WorldTransform* World = nullptr;
    /// The physics world places an ancestor: the body's WorldTransform holds a pose blended between two steps.
    bool IsSimulated = false;
    /// The pose can differ from the one at the last refresh.
    bool Changed = false;
};

/// The world pose of the parent of each parented kinematic body, current in each step: the hierarchy resolves the
/// WorldTransforms only once per frame. A refresh costs only the change gates while no `Transform` outside the bodies
/// changes and no ancestor has a body or a character. Placement tells what gives an ancestor its pose.
class KinematicParentPoses
{
public:
    void Reset();

    /// Brings the poses up to date with the ancestors.
    void Refresh(ECS::World& world, const Physics::PhysicsWorld& physics);

    /// The pose of `parent`, the parent of a kinematic body, at the last refresh.
    KinematicParentPose Find(ECS::EntityHandle parent) const;

    bool HasBodies() const { return m_HasBodies; }
    /// The last refresh changed a pose.
    bool AnyChanged() const { return m_Rebuilt || m_AnyMoved; }
    /// The number of ancestors that the last refresh compared.
    uint32 GetComparedCount() const { return m_ComparedCount; }

private:
    enum class Placement : uint8
    {
        ByTransform,      ///< Its Transform, under the parent's pose.
        ByWorldTransform, ///< A kinematic body that is on, with no Parent component: the step syncs it first.
        ByPhysics,        ///< A dynamic or static body, or a character: its pose in the physics world before the step.
    };

    // One row for each entry of m_Poses.
    struct Ancestor
    {
        ECS::EntityHandle Entity{};
        Placement PlacedBy = Placement::ByTransform;
        /// The physics world places this ancestor or one above it.
        bool IsSimulated = false;
    };

    // One ancestor on the way up a chain, with the pose of one that its Transform does not place.
    struct ChainLink
    {
        Ancestor Row{};
        Components::WorldTransform Pose{};
    };

    bool AreChainsCurrent(ECS::World& world, bool structureChanged);
    void Rebuild(ECS::World& world, const Physics::PhysicsWorld& physics);
    void AddChain(ECS::World& world, const Physics::PhysicsWorld& physics, ECS::EntityHandle parent);
    uint32 AddAncestor(const ECS::World& world, const ChainLink& link, uint32 above);
    bool PlacePhysicsAncestors(ECS::World& world, const Physics::PhysicsWorld& physics);
    static Placement FindPlacement(ECS::World& world, const Physics::PhysicsWorld& physics, const Ancestor& ancestor,
                                   Components::WorldTransform& outPose);

    OrdinaryAncestorPoses m_Poses;
    std::vector<Ancestor> m_Ancestors;
    /// The entries of the ancestors with a PhysicsBody or a CharacterController.
    std::vector<uint32> m_PhysicsEntries;
    std::vector<ChainLink> m_ChainScratch;
    ECS::ChangeGate m_ParentGate;
    ECS::ChangeGate m_TransformGate;
    std::size_t m_StructuralVersion = 0u;
    uint32 m_ComparedCount = 0u;
    bool m_HasBodies = false;
    bool m_Rebuilt = false;
    bool m_AnyMoved = false;
};
} // namespace GameEngine::PhysicsECS
