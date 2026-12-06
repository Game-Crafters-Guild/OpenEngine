#pragma once

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/Query.h"
#include "ECS/RelationIndex.h"
#include "ECS/World.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Types/Types.h"

#include <array>
#include <cassert>
#include <vector>

namespace GameEngine {
namespace Components {

// ----------------------------------------------------------------------------
// Hierarchy query helpers — entity-level scan of Parent components.
//
// These walk every entity that carries a Parent component and filter by the
// requested relation. No archetype-per-parent trick, so they compose with the
// existing archetype graph unchanged.
//
// Two flavors:
// - Stateless overloads: each call builds a fresh scan. O(parented-entities)
//   per call. Fine for ad-hoc lookups.
// - Indexed overloads (take a `ParentRelationIndex&`): amortized O(subtree)
//   per call; the index rebuilds when a `Parent` row is added or removed or a `Parent` column is granted
//   for write. Fine for hot paths with many queries per frame. Crossover at ~20 queries per rebuild — see
//   HierarchyBenchmark.RelationIndex_vs_Scan.
//
// For deep traversal-heavy workloads, TransformHierarchySystem already builds
// a CSR adjacency graph — prefer that path over repeated DescendantsOf calls.
// ----------------------------------------------------------------------------

// Named RelationIndex instantiation for the Parent-of relation. Callers
// hold one of these as a long-lived member and pass it to the indexed
// helpers below.
struct ParentOfTag {};
using ParentRelationIndex = ECS::RelationIndex<ParentOfTag, Parent, &Parent::Entity>;

inline void ChildrenOf(ECS::World& world, ECS::EntityHandle parent,
                       std::vector<ECS::EntityHandle>& out) {
    out.clear();
    if (!parent.IsValid()) return;
    // Hierarchy answers cover the whole scene, disabled branches included —
    // the editor lists them and scene IO writes them.
    world.Query<ECS::Read<Parent>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle e, const Parent& p) {
            if (p.Entity == parent) out.push_back(e);
        });
}

inline std::vector<ECS::EntityHandle> ChildrenOf(ECS::World& world,
                                                 ECS::EntityHandle parent) {
    std::vector<ECS::EntityHandle> out;
    ChildrenOf(world, parent, out);
    return out;
}

// Indexed variant — O(children-of-parent) hot, O(parented-entities) on rebuild.
inline void ChildrenOf(ECS::World& world, ECS::EntityHandle parent,
                       ParentRelationIndex& index,
                       std::vector<ECS::EntityHandle>& out) {
    out.clear();
    if (!parent.IsValid()) return;
    const auto* sources = index.GetSources(world, parent);
    if (sources) out = *sources;
}

// Breadth-first descendant walk in O(parented entities + subtree): it groups every Parent edge by parent once.
// The output excludes the seed. A visited set stops the walk when Parent chains form a cycle.
inline void DescendantsOf(ECS::World& world, ECS::EntityHandle ancestor,
                          std::vector<ECS::EntityHandle>& out) {
    out.clear();
    if (!ancestor.IsValid()) return;

    FastHashMap<ECS::EntityHandle, std::vector<ECS::EntityHandle>, ECS::EntityHandleHash> childrenByParent;
    world.Query<ECS::Read<Parent>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle e, const Parent& p) {
            if (p.Entity.IsValid()) childrenByParent[p.Entity].push_back(e);
        });

    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> visited;
    visited.insert(ancestor);

    std::vector<ECS::EntityHandle> frontier;
    frontier.push_back(ancestor);
    while (!frontier.empty()) {
        std::vector<ECS::EntityHandle> next;
        for (ECS::EntityHandle current : frontier) {
            const auto it = childrenByParent.find(current);
            if (it == childrenByParent.end()) continue;
            for (ECS::EntityHandle child : it->second) {
                if (visited.insert(child).second) {
                    out.push_back(child);
                    next.push_back(child);
                }
            }
        }
        frontier.swap(next);
    }
}

inline std::vector<ECS::EntityHandle> DescendantsOf(ECS::World& world,
                                                    ECS::EntityHandle ancestor) {
    std::vector<ECS::EntityHandle> out;
    DescendantsOf(world, ancestor, out);
    return out;
}

// Indexed breadth-first walk in O(subtree): the same entities in the same order as the stateless overload.
// `out` is the walk's queue, so a call asks no memory when `out` holds the subtree's size and `index` does not rebuild.
inline void DescendantsOf(ECS::World& world, ECS::EntityHandle ancestor,
                          ParentRelationIndex& index,
                          std::vector<ECS::EntityHandle>& out) {
    out.clear();
    if (!ancestor.IsValid()) return;

    // The index lists each entity once, under its one Parent, and the walk reads a list only when it takes
    // that Parent from the queue. So a Parent cycle can lead back only to `ancestor`, and the walk skips it.
    ECS::EntityHandle current = ancestor;
    for (std::size_t next = 0;; ++next) {
        if (const auto* kids = index.GetSources(world, current)) {
            for (ECS::EntityHandle child : *kids) {
                if (child != ancestor) out.push_back(child);
            }
        }
        // A broken index invariant stops here and not in an endless walk.
        assert(out.size() <= index.RowCount());
        if (next == out.size()) return;
        current = out[next];
    }
}

// Destroys `root` and every entity under it in the Parent hierarchy, each one queued as World::DestroyEntity
// queues it. It checks no marker: any live entity can be the root. A root that is not alive destroys nothing.
inline void DestroySubtree(ECS::World& world, ECS::EntityHandle root) {
    if (!world.IsValid(root)) return;
    std::vector<ECS::EntityHandle> tree;
    DescendantsOf(world, root, tree);
    for (const ECS::EntityHandle entity : tree) world.DestroyEntity(entity);
    world.DestroyEntity(root);
}

// Destroys `root` and every entity under it at once, in one World::DestroyEntitiesImmediate batch.
// The batch prepares every entity before any OnRemove hook runs, so a failure leaves the whole tree alive.
inline void DestroySubtreeImmediate(ECS::World& world, ECS::EntityHandle root) {
    if (!world.IsValid(root)) return;
    std::vector<ECS::EntityHandle> tree;
    DescendantsOf(world, root, tree);
    tree.push_back(root);
    world.DestroyEntitiesImmediate(tree);
}

/// The local Transform that places the world pose `placed` under a parent at the world pose `parentWorld` (`placed`
/// itself for a null parent). The offset subtracts in double, then rounds to float: the float precision of the offset.
/// A caller that needs only the position in double takes LocalPositionUnder (Components/Transform.h).
inline Transform LocalTransformUnder(const WorldTransform& placed, const WorldTransform* parentWorld) {
    if (!parentWorld) {
        Transform local{};
        local.Position = placed.Position;
        local.Basis = placed.Basis;
        return local;
    }
    const Vector3 offset = placed.GetPosition() - parentWorld->GetPosition();
    return Transform::FromMatrix4x4(Mathematics::Inverse(parentWorld->ToMatrix4x4(Vector3{})) *
                                    placed.ToMatrix4x4(offset));
}

// Moves `entity` under `newParent` ({} = the scene root) and keeps its world pose: the local Transform
// becomes LocalTransformUnder of the entity's WorldTransform and the new parent's. When either
// WorldTransform is missing, the local Transform stays as it was. The caller rules out cycles.
inline void ReparentKeepingWorldPose(ECS::World& world, ECS::EntityHandle entity, ECS::EntityHandle newParent) {
    if (!newParent.IsValid()) {
        if (const auto* entityWorld = world.GetComponent<WorldTransform>(entity))
            world.AddComponentImmediate(entity, LocalTransformUnder(*entityWorld, nullptr));
        world.RemoveComponentImmediate<Parent>(entity);
        return;
    }
    world.AddComponentImmediate(entity, Parent{newParent});
    // Read after the add: adding Parent can move the entity to another archetype.
    const auto* parentWorld = world.GetComponent<WorldTransform>(newParent);
    const auto* entityWorld = world.GetComponent<WorldTransform>(entity);
    if (!parentWorld || !entityWorld) return;
    world.AddComponentImmediate(entity, LocalTransformUnder(*entityWorld, parentWorld));
}

// Practical cap on hierarchy depth. Any real scene deeper than this is a
// design smell — UI panels nest ~10 deep, scene-graph rigs top out around 30.
// The cap bounds IsDescendantOf so a broken chain on a million-entity world
// doesn't take a million `worldMutex` shared_lock acquisitions.
inline constexpr std::size_t kMaxHierarchyDepth = 256;

// Walks from `entity` up its Parent chain looking for `ancestor`. Cycle-safe:
// bounded by `kMaxHierarchyDepth` so pathological chains cannot loop and a
// broken chain on a huge world terminates quickly. Returns false if
// `ancestor` no longer exists in the world (even if stale Parent handles
// still reference it by bits).
inline bool IsDescendantOf(ECS::World& world, ECS::EntityHandle entity,
                           ECS::EntityHandle ancestor) {
    if (!entity.IsValid() || !ancestor.IsValid() || entity == ancestor) return false;
    if (!world.IsValid(ancestor)) return false; // Destroyed ancestor — treat chain as broken.
    ECS::EntityHandle current = entity;
    for (std::size_t step = 0; step < kMaxHierarchyDepth; ++step) {
        const Parent* p = world.GetComponent<Parent>(current);
        if (!p || !p->Entity.IsValid()) return false;
        if (p->Entity == ancestor) return true;
        current = p->Entity;
    }
    return false;
}

// The world pose of `entity` from its Transform and the Transforms up its Parent chain, composed with
// ComposeWorldPose: the position is exact in double. It does not read WorldTransform, so it is current
// before TransformHierarchySystem runs. The chain stops at an ancestor with no Transform or at kMaxHierarchyDepth.
inline WorldTransform ComputeWorldPose(ECS::World& world, ECS::EntityHandle entity) {
    // The pointers stay valid: nothing changes the world's structure during this function.
    std::array<const Transform*, kMaxHierarchyDepth> chain{};
    std::size_t depth = 0;
    ECS::EntityHandle current = entity;
    for (; depth < kMaxHierarchyDepth && current.IsValid() && world.IsValid(current); ++depth) {
        const Transform* local = world.GetComponent<Transform>(current);
        if (!local) break;
        chain[depth] = local;
        const Parent* parent = world.GetComponent<Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
    WorldTransform pose{};
    while (depth > 0) {
        WorldTransform child{};
        ComposeWorldPose(pose, *chain[--depth], child);
        pose = child;
    }
    return pose;
}

// The world pose of the parent of `entity`, from ComputeWorldPose. The identity when the entity has no Parent.
inline WorldTransform ComputeParentWorldPose(ECS::World& world, ECS::EntityHandle entity) {
    const Parent* parent = world.GetComponent<Parent>(entity);
    return parent ? ComputeWorldPose(world, parent->Entity) : WorldTransform{};
}

// The product of the local rotations up the Parent chain of `entity`, root first. Under a parent with non-uniform
// scale it is not the rotation of the ComputeWorldPose basis, because that basis has shear.
// The chain stops at an ancestor with no Transform or at kMaxHierarchyDepth.
inline Quaternion ComputeChainRotation(ECS::World& world, ECS::EntityHandle entity) {
    Quaternion rotation{};
    ECS::EntityHandle current = entity;
    for (std::size_t depth = 0; depth < kMaxHierarchyDepth && current.IsValid() && world.IsValid(current); ++depth) {
        const Transform* local = world.GetComponent<Transform>(current);
        if (!local) break;
        rotation = local->GetRotation() * rotation;
        const Parent* parent = world.GetComponent<Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return rotation;
}

} // namespace Components
} // namespace GameEngine
