#pragma once

#include "PhysicsECS/Systems/PhysicsAwakeAndMovedBodies.h"

#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Physics/PhysicsTypes.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <tuple>
#include <vector>

namespace GameEngine::Components
{
struct Parent;
struct PhysicsBody;
struct Transform;
struct WorldTransform;
} // namespace GameEngine::Components

namespace GameEngine::Physics
{
class PhysicsWorld;
} // namespace GameEngine::Physics

namespace GameEngine::PhysicsECS
{
class OrdinaryAncestorPoses;
struct ParentWorldCache;
struct PhysicsPoseWrite;

// Copies simulated body transforms back into ECS Transform + WorldTransform, inverting the current world
// pose of the parent for parented bodies. Kinematic bodies are skipped: they follow their Transform.
// Reads backend poses only for bodies that are awake, moved in a step, moved by SetBodyTransform,
// or whose Transform/WorldTransform differs from the recorded writeback pose, and stamps
// ECS column versions only for rows whose bytes changed. It visits the rows of changed chunks, the bodies whose
// chain of parents it walks, and the bodies under an ordinary ancestor that moved or whose own chain changed.
class PhysicsWritebackSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    PhysicsWritebackSystem();
    ~PhysicsWritebackSystem() override;
    PhysicsWritebackSystem(const PhysicsWritebackSystem&) = delete;
    PhysicsWritebackSystem& operator=(const PhysicsWritebackSystem&) = delete;

    const char* GetName() const override { return "PhysicsWritebackSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;
    // The poses of parents and their ancestors that the last update composed; 0 when no parent moved.
    uint32 GetParentPosesComposedForTests() const { return m_ParentPosesComposed; }

private:
    struct Pass1State
    {
        const Physics::PhysicsWorld* Physics = nullptr;
        float32 Alpha = 1.0f;
        uint64 LastWritebackGate = 0u;
        uint32 Composed = 0u;
        uint32 BodiesRead = 0u;
        uint32 BodiesChecked = 0u;
        bool SawAnyParentedBody = false;
        bool SawBodyUnderMovedParent = false;
    };

    enum class ParentedBodies : uint8
    {
        InChangedChunks,  ///< A pose or the body was written since the last update, or the row is new.
        OfChangedParents, ///< See HasChangedParent.
    };

    // The entry of `parent` that m_ParentEntries has for `entity`, a body under it, or OrdinaryAncestorPoses::kNone
    // when that entry holds another entity or a dead one.
    uint32 FindParentEntry(ECS::EntityHandle entity, const GameEngine::Components::Parent& parent) const;
    // The pose of that entry, or null.
    const GameEngine::Components::WorldTransform* FindOrdinaryParentPose(
        ECS::EntityHandle entity, const GameEngine::Components::Parent& parent) const;
    void InvalidateRecord(ECS::EntityHandle entity, const GameEngine::Components::PhysicsBody& physicsBody);
    // Counts a composed row and lists it for the batch stamps of the columns that it changed.
    void AddWrittenRow(ECS::EntityHandle entity, const PhysicsPoseWrite& written, Pass1State& state);
    void ProcessUnparentedBodyPass1(ECS::World& world,
                                    ECS::EntityHandle entity,
                                    const GameEngine::Components::Transform& transform,
                                    const GameEngine::Components::WorldTransform& worldTransform,
                                    const GameEngine::Components::PhysicsBody& physicsBody,
                                    Pass1State& state);
    void ProcessParentedBodyPass1(ECS::World& world,
                                  ECS::EntityHandle entity,
                                  const GameEngine::Components::Transform& transform,
                                  const GameEngine::Components::WorldTransform& worldTransform,
                                  const GameEngine::Components::PhysicsBody& physicsBody,
                                  const GameEngine::Components::Parent& parent,
                                  Pass1State& state);
    // The parent of `entity` moved in this update, or it has no entry. `state` notes a body under a moved parent.
    bool HasChangedParent(ECS::EntityHandle entity,
                          const GameEngine::Components::Parent& parent,
                          Pass1State& state) const;
    bool IsVisited(ECS::EntityHandle entity) const
    {
        return entity.Index < m_LastVisits.size() && m_LastVisits[entity.Index] == m_UpdateNumber;
    }
    // Pass 1 for the parented bodies of one kind. The second kind leaves out the bodies that this update visited.
    void VisitParentedBodies(ECS::World& world, ParentedBodies which, Pass1State& state);
    // Pass 1 for the bodies that the last update walked, except those that this update visited.
    void VisitWalkedBodies(ECS::World& world, Pass1State& state);
    void InvertParentedBodies(ECS::World& world, Pass1State& state);

    struct ParentedWritebackEntry
    {
        ECS::EntityHandle Entity{};
        GameEngine::Components::Transform* Transform = nullptr;
        GameEngine::Components::WorldTransform* WorldTransform = nullptr;
        GameEngine::Components::PhysicsBody* PhysicsBody = nullptr;
        const GameEngine::Components::Parent* Parent = nullptr;
        Physics::Transform CurrentPose{};
        Physics::Transform PrevPose{};
        bool HasPrevPose = false;
        bool WorldComposed = false;
        bool WorldTransformWritten = false;
        bool HadWorldPoseBeforePass1 = false;
    };

    PhysicsAwakeAndMovedBodies m_AwakeAndMoved;
    ECS::ChangeGate m_Gate{};
    std::vector<ECS::EntityHandle> m_ComposedRows;
    std::vector<ECS::EntityHandle> m_ChangedTransforms;
    std::vector<ECS::EntityHandle> m_ChangedWorldTransforms;
    std::vector<ParentedWritebackEntry> m_ParentedScratch;
    // At the entity index of each parented body: the entry of its parent in m_OrdinaryAncestors, from the walk of its
    // chain or from FindEntry. It counts only while that entry holds the parent of the body; else each visit looks for
    // it again.
    std::vector<uint32> m_ParentEntries;
    // At the entity index of each parented body: the last update that visited it, a number from 1.
    std::vector<uint64> m_LastVisits;
    uint64 m_UpdateNumber = 0u;
    // The bodies with no parent entry that the last update visited, and those of the update before it. A body or a
    // character can move such a parent, and a missing parent can come: neither marks the row of the child.
    std::vector<ECS::EntityHandle> m_WalkedBodies;
    std::vector<ECS::EntityHandle> m_WalkedBefore;
    std::vector<std::tuple<const GameEngine::Components::Transform*,
                           const GameEngine::Components::WorldTransform*,
                           const GameEngine::Components::PhysicsBody*,
                           const GameEngine::Components::Parent*>>
        m_WalkedRows;
    UniquePtr<OrdinaryAncestorPoses> m_OrdinaryAncestors;
    UniquePtr<ParentWorldCache> m_ResolvedParents;

    uint64 m_LastWorldId = 0u;
    std::uint64_t m_PhysicsWorldGeneration = 0u;
    uint64 m_LastResetGeneration = 0u;
    std::size_t m_LastStructuralVersion = 0u;
    bool m_HadParentedBody = false;
    uint32 m_ParentPosesComposed = 0u;
};

} // namespace GameEngine::PhysicsECS
