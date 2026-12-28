#pragma once

#include "Components/Transform.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <array>
#include <cstddef>
#include <limits>
#include <span>
#include <tuple>
#include <vector>

namespace GameEngine::Components
{
struct CharacterController;
struct Parent;
struct PhysicsBody;
} // namespace GameEngine::Components

namespace GameEngine::PhysicsECS
{
/// The world pose of an ordinary ancestor, one with no physics component, under `parentPose` (null at the top of the
/// chain). Its Transform places it: its WorldTransform can hold a pose drawn between two steps. An ancestor with no
/// Transform is an anchor at its WorldTransform.
Components::WorldTransform ComposeOrdinaryPose(const Components::WorldTransform* parentPose,
                                               const Components::Transform* transform,
                                               const Components::WorldTransform* worldTransform);

/// The components of one ancestor that place it. A null pointer stands for a component that it does not have.
struct AncestorComponents
{
    const Components::Transform* Transform = nullptr;
    const Components::WorldTransform* WorldTransform = nullptr;
    const Components::PhysicsBody* PhysicsBody = nullptr;
    const Components::CharacterController* CharacterController = nullptr;

    /// Both have the same components; their addresses can differ.
    bool HasSameComponents(const AncestorComponents& other) const;
};

/// The world poses of the ancestors of the parented bodies. A refresh composes only the ancestors that moved
/// and the ancestors under them, so a parent that moves does not add work for the chains at rest.
class OrdinaryAncestorPoses
{
public:
    static constexpr uint32 kNone = std::numeric_limits<uint32>::max();

    void Clear();

    /// Adds `entity` under the entry `parent`, the entity that its Parent names (kNone for none), and returns its
    /// entry. An entity that is known keeps its entry. A dead entity is added with null components, to see it come
    /// alive.
    /// With `placedPose` the caller gives the pose of the ancestor, here and with each Place.
    uint32 Add(ECS::EntityHandle entity,
               const AncestorComponents& components,
               uint32 parent,
               const Components::WorldTransform* placedPose = nullptr);

    /// The entry of `entity`, or kNone.
    uint32 FindEntry(ECS::EntityHandle entity) const;

    /// Gives the current pose of an entry that was added with a placed pose. The next refresh moves its children.
    void Place(uint32 entry, const Components::WorldTransform& pose);

    /// Finds the components of the ancestors again. Call it after a structural change and after a write of a Parent,
    /// before the refresh. Drops each ancestor that got or lost one of the components or has another parent, and the
    /// ancestors under it. Returns false when it dropped one; the caller must then add the chains of its bodies again.
    bool DropChangedChains(const ECS::World& world);

    /// Drops each ancestor that the last refresh moved. Call it when no body is under one of them, so that an ancestor
    /// whose last body left it adds no work for each of its moves.
    void DropMoved();

    /// Once more than half of the rows are dropped, moves the rows together that `keptEntries`, the entries that the
    /// caller keeps, or their children need, and drops the others. Each of `keptEntries` gets its new number, or kNone
    /// when it was dropped.
    void CloseGaps(std::span<uint32> keptEntries);

    /// Composes the poses that changed since the last call and returns their count.
    uint32 Refresh();

    /// `entry` still belongs to `entity`. An entry that was dropped belongs to none.
    bool Holds(uint32 entry, ECS::EntityHandle entity) const
    {
        return entry < m_Entities.size() && entity.IsValid() && m_Entities[entry] == entity;
    }
    const Components::WorldTransform& PoseOf(uint32 entry) const { return m_Poses[entry]; }
    bool HasTransform(uint32 entry) const { return m_Sources[entry].Pointers.Transform != nullptr; }
    bool HasWorldTransform(uint32 entry) const { return m_Sources[entry].Pointers.WorldTransform != nullptr; }
    /// The last refresh changed the pose.
    bool HasMoved(uint32 entry) const { return m_Sources[entry].Moved; }

private:
    struct Source
    {
        AncestorComponents Pointers{};
        /// The bytes of the component that placed the ancestor when its pose was composed.
        std::array<std::byte, Components::kTransformPoseBytes> PlacedBy{};
        /// The entry of the entity that its Parent names.
        uint32 Parent = kNone;
        /// The entry whose pose carries it: `Parent`, or kNone when that entity has no Transform.
        uint32 Carrier = kNone;
        bool Moved = false;
        /// The caller gives the pose.
        bool IsPlaced = false;
        /// Place changed the pose after the last refresh.
        bool HasNewPlace = false;
    };

    void Compose(uint32 entry);
    bool HasSameParent(const Source& source, const Components::Parent* parent) const;
    void Drop(uint32 entry);

    // One row of each array is one ancestor. A parent has a lower entry than its children. A dropped row has an empty
    // entity and an empty source.
    std::vector<ECS::EntityHandle> m_Entities;
    std::vector<Source> m_Sources;
    std::vector<Components::WorldTransform> m_Poses;
    FastHashMap<uint64, uint32> m_EntryOfEntity;
    std::size_t m_DroppedCount = 0u;
    // CloseGaps: at each entry a mark that the row is needed, then its new entry.
    std::vector<uint32> m_NewEntries;
    std::vector<std::tuple<const Components::Transform*,
                           const Components::WorldTransform*,
                           const Components::PhysicsBody*,
                           const Components::CharacterController*,
                           const Components::Parent*>>
        m_BatchScratch;
};
} // namespace GameEngine::PhysicsECS
