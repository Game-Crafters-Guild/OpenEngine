#pragma once

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Components/TransformHistoryCut.h"
#include "ECS/Query.h"
#include "ECS/RelationIndex.h"
#include "ECS/World.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine {
namespace Components {

// ----------------------------------------------------------------------------
// Hierarchy query helpers — entity-level scan of Parent components.
//
// Two flavors:
// - Stateless overloads read every Parent. DescendantsOf reads them once for each level that has a
//   child, and in a World with a parent relation not at all for an entity that has none
//   (World::MayHaveChildren).
// - Indexed overloads (take a `ParentRelationIndex&`): amortized O(subtree)
//   per call; the index rebuilds when a `Parent` row is added or removed or a `Parent` column is granted
//   for write. For many walks of large trees while no link changes: HierarchyBenchmark.RelationIndex_vs_Scan.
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

// The passes over all Parent rows that a stateless walk makes before it builds an index. An index costs about as much
// as 20 passes that look for several parents, or 100 that look for one, so a deeper tree costs less than three indexes.
inline constexpr std::size_t kMaxWalkPasses = 32;

// A row that a pass found: the place of its parent in the level, and the child. No struct: the component scanner takes
// each struct of this folder as a component.
using ChildLink = std::pair<std::size_t, ECS::EntityHandle>;

// Puts each row under a key of `places` into `out`, in row order.
inline void CollectChildLinks(ECS::World& world,
                              const FastHashMap<ECS::EntityHandle, std::size_t, ECS::EntityHandleHash>& places,
                              std::vector<ChildLink>& out) {
    out.clear();
    auto rows = world.Query<ECS::Read<Parent>>();
    rows.IncludeDisabled();
    // The common walk starts at one entity, and a compare for each row costs much less than a lookup.
    if (places.size() == 1) {
        const ECS::EntityHandle parent = places.begin()->first;
        const std::size_t place = places.begin()->second;
        rows.Each([&](ECS::EntityHandle e, const Parent& p) {
            if (p.Entity == parent) out.push_back({place, e});
        });
        return;
    }
    rows.Each([&](ECS::EntityHandle e, const Parent& p) {
        if (const auto it = places.find(p.Entity); it != places.end()) out.push_back({it->second, e});
    });
}

// Breadth-first walk below `ancestors`, disabled entities included. It takes each child for which `takes(child)` is
// true, and goes no further below one that it leaves out. The output excludes the ancestors, also when Parent chains
// form a cycle. It reads the Parent rows once for each level that has a child.
template <class Takes>
void DescendantsOf(ECS::World& world, std::span<const ECS::EntityHandle> ancestors, Takes&& takes,
                   std::vector<ECS::EntityHandle>& out) {
    out.clear();
    // The places of the entities of one level that can have a child.
    FastHashMap<ECS::EntityHandle, std::size_t, ECS::EntityHandleHash> places;
    for (std::size_t place = 0; place < ancestors.size(); ++place) {
        if (ancestors[place].IsValid() && world.MayHaveChildren(ancestors[place]))
            places.emplace(ancestors[place], place);
    }
    if (places.empty()) return;

    // Each row names one parent, so only an ancestor can be found again.
    const FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> seeds(ancestors.begin(), ancestors.end());
    const auto take = [&](ECS::EntityHandle child) {
        if (!seeds.contains(child) && takes(child)) out.push_back(child);
    };

    std::vector<ChildLink> links;
    std::size_t levelBegin = 0;
    for (std::size_t pass = 0; pass < kMaxWalkPasses && !places.empty(); ++pass) {
        CollectChildLinks(world, places, links);
        std::ranges::stable_sort(links, {}, &ChildLink::first);
        levelBegin = out.size();
        for (const ChildLink& link : links) take(link.second);
        places.clear();
        for (std::size_t place = levelBegin; place < out.size(); ++place) {
            if (world.MayHaveChildren(out[place])) places.emplace(out[place], place);
        }
    }
    if (places.empty()) return;

    ParentRelationIndex index;
    for (std::size_t next = levelBegin; next < out.size(); ++next) {
        if (const auto* children = index.GetSources(world, out[next]))
            std::ranges::for_each(*children, take);
    }
}

// The walk below one entity that takes every child.
inline void DescendantsOf(ECS::World& world, ECS::EntityHandle ancestor,
                          std::vector<ECS::EntityHandle>& out) {
    DescendantsOf(world, std::span<const ECS::EntityHandle>(&ancestor, 1), [](ECS::EntityHandle) { return true; }, out);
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

/// Draws `entity` at its Transform from the next frame, with no blend between two steps. Call it in a step, on any
/// system's thread; it applies at the end of the step. A frame system needs no call, and there it does nothing.
/// CutTransformHistory calls it, so only a system that cannot change the world's structure needs it. Does nothing when
/// the world does not draw between steps, and for a body or a character that is not a navigation agent: physics draws
/// those. Defined in Engine (StepPoseTable.cpp).
void SnapDrawnPose(ECS::World& world, ECS::EntityHandle entity);

/// Shows a jump of `root` and its subtree as a jump: call it after a teleport, re-parent or hold, in the same step or
/// frame, before extraction runs. The next frame draws them at their new place, also when a simulation step moved them
/// (SnapDrawnPose), and with no motion: each gets TransformHistoryCut, which extraction removes after it drew them.
/// Main thread, outside a parallel system wave: it changes the world's structure, as ReparentKeepingWorldPose does.
inline void CutTransformHistory(ECS::World& world, ECS::EntityHandle root) {
    if (!world.IsValid(root)) return;
    std::vector<ECS::EntityHandle> tree;
    DescendantsOf(world, root, tree);
    // Parents first: a snap composes a child under the drawn pose of its parent.
    tree.insert(tree.begin(), root);
    for (const ECS::EntityHandle entity : tree) {
        world.AddComponentImmediate(entity, TransformHistoryCut{});
        SnapDrawnPose(world, entity);
    }
}

/// The local Transform that places `placed` under `parentWorld` in double. Returns `placed` itself when
/// `parentWorld` is null; when `parentWorld` has a singular basis (`!IsInvertibleParentBasis`) or inversion
/// yields non-finite entries, returns the unscaled offset from `parentWorld` with `placed.Basis` (matching
/// LocalPositionUnder).
inline Transform LocalTransformUnder(const WorldTransform& placed, const WorldTransform* parentWorld) {
    Transform fallback{};
    fallback.Position = placed.Position;
    fallback.Basis = placed.Basis;
    if (!parentWorld)
        return fallback;
    const glm::dvec3 offset(placed.Position.X - parentWorld->Position.X,
                            placed.Position.Y - parentWorld->Position.Y,
                            placed.Position.Z - parentWorld->Position.Z);
    fallback.Position = Mathematics::WorldPosition{offset.x, offset.y, offset.z};
    const glm::dmat3 parentBasis(parentWorld->Basis.GetGLM());
    if (!IsInvertibleParentBasis(parentBasis))
        return fallback;
    const glm::dmat3 inverseParent = glm::inverse(parentBasis);
    const glm::dvec3 localPosition = inverseParent * offset;
    if (!std::isfinite(localPosition.x) || !std::isfinite(localPosition.y) || !std::isfinite(localPosition.z))
        return fallback;
    const glm::mat3 localBasis(inverseParent * glm::dmat3(placed.Basis.GetGLM()));
    for (int column = 0; column < 3; ++column) {
        for (int row = 0; row < 3; ++row) {
            if (!std::isfinite(localBasis[column][row]))
                return fallback;
        }
    }
    Transform local{};
    local.Position = Mathematics::WorldPosition{localPosition.x, localPosition.y, localPosition.z};
    local.Basis = Mathematics::Matrix3x3(localBasis);
    return local;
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

// The parent of `entity`, or an invalid handle for a root. A Parent that names a dead entity counts as a root.
inline ECS::EntityHandle LiveParentOf(const ECS::World& world, ECS::EntityHandle entity) {
    if (!world.IsValid(entity)) return {};
    const Parent* parent = world.GetComponent<Parent>(entity);
    return parent && world.IsValid(parent->Entity) ? parent->Entity : ECS::EntityHandle{};
}

// The entities above `entity` up to its root, at most kMaxHierarchyDepth.
inline std::size_t HierarchyDepthOf(const ECS::World& world, ECS::EntityHandle entity) {
    std::size_t depth = 0;
    for (ECS::EntityHandle above = LiveParentOf(world, entity); above.IsValid() && depth < kMaxHierarchyDepth;
         above = LiveParentOf(world, above))
        ++depth;
    return depth;
}

/// The step between the places of two neighbors that a load, a save and the editor give. It leaves room for a copy,
/// which takes the place after its source, and for an entity that an author puts between two others in a file.
inline constexpr std::int32_t kHierarchyOrderStep = 10;

/// The place of the first object of a file that stands behind all rows of another file: the objects of a subscene, or
/// the parts of a prefab instance. So it stays behind them when the other file gets more. A load keeps such a place.
inline constexpr std::int32_t kFirstPlaceBehindAnotherFile = 1'000'000;

/// The place among its siblings that `order` gives an entity. A load and the menus and drops of the editor give one.
/// An entity with none (null) was made by a script, a spawn or a tool: it goes after every sibling that has a place.
inline std::int64_t PlaceAmongSiblings(const HierarchyOrder* order) {
    return order ? order->order : std::numeric_limits<std::int64_t>::max();
}

/// The highest place in the world, at least 0. Allocates nothing.
inline std::int32_t HighestHierarchyOrder(ECS::World& world) {
    std::int32_t highest = 0;
    world.Query<ECS::Read<HierarchyOrder>>().IncludeDisabled().Each(
        [&highest](ECS::EntityHandle, const HierarchyOrder& place) { highest = std::max(highest, place.order); });
    return highest;
}

/// The entities that have no place and can get one, the lower handle first. Without the ones that the engine makes for
/// itself (RuntimeOnlyEntity) and without the objects directly under a SceneLostPrefab: their places count parts that
/// are not there. Allocates only when it finds one. Defined in Engine (HierarchyPlaces.cpp).
std::vector<ECS::EntityHandle> EntitiesWithNoPlace(ECS::World& world);

/// True when the Hierarchy lists `a` above its sibling `b`, and a scene file writes it first: the lower
/// PlaceAmongSiblings, then the lower handle.
inline bool PrecedesAmongSiblings(const ECS::World& world, ECS::EntityHandle a, ECS::EntityHandle b) {
    const std::int64_t placeOfA = PlaceAmongSiblings(world.GetComponent<HierarchyOrder>(a));
    const std::int64_t placeOfB = PlaceAmongSiblings(world.GetComponent<HierarchyOrder>(b));
    return placeOfA != placeOfB ? placeOfA < placeOfB : a < b;
}

/// True when the Hierarchy lists `a` above `b` with every row open: it goes first where their ancestors part, or it
/// is an ancestor of `b`. Allocates nothing.
inline bool PrecedesInHierarchy(const ECS::World& world, ECS::EntityHandle a, ECS::EntityHandle b) {
    const std::size_t depthOfA = HierarchyDepthOf(world, a);
    const std::size_t depthOfB = HierarchyDepthOf(world, b);
    for (std::size_t depth = depthOfA; depth > depthOfB; --depth) a = LiveParentOf(world, a);
    for (std::size_t depth = depthOfB; depth > depthOfA; --depth) b = LiveParentOf(world, b);
    if (a == b) return depthOfA < depthOfB;
    for (std::size_t depth = std::min(depthOfA, depthOfB); depth > 0; --depth) {
        const ECS::EntityHandle aboveA = LiveParentOf(world, a);
        const ECS::EntityHandle aboveB = LiveParentOf(world, b);
        if (aboveA == aboveB) break;
        a = aboveA;
        b = aboveB;
    }
    return PrecedesAmongSiblings(world, a, b);
}

/// What SetParent did. Every result but Set leaves the world as it was.
enum class SetParentResult : uint8 {
    Set,
    EntityNotAlive, ///< The entity is not alive.
    ParentNotAlive, ///< The parent is not alive and is not the scene root ({}).
    Cycle,          ///< The parent is the entity or under it, so the hierarchy would form a loop.
    TooDeep,        ///< The chain above the parent does not reach a root within kMaxHierarchyDepth entities.
};

/// Moves `entity` under `parent` ({} = the scene root). `keepWorldPose` keeps the world pose of the last hierarchy pass
/// (ReparentKeepingWorldPose); else the local Transform stays. Main thread, outside a parallel system wave.
inline SetParentResult SetParent(ECS::World& world, ECS::EntityHandle entity, ECS::EntityHandle parent,
                                 bool keepWorldPose) {
    if (!world.IsValid(entity)) return SetParentResult::EntityNotAlive;
    if (parent.IsValid() && !world.IsValid(parent)) return SetParentResult::ParentNotAlive;
    // The walk up from `parent` ends at a root, at `entity` (a loop) or at the depth limit, so no loop is missed.
    ECS::EntityHandle above = parent;
    for (std::size_t depth = 0; above.IsValid(); ++depth) {
        if (above == entity) return SetParentResult::Cycle;
        if (depth == kMaxHierarchyDepth) return SetParentResult::TooDeep;
        const Parent* link = world.GetComponent<Parent>(above);
        above = link ? link->Entity : ECS::EntityHandle{};
    }
    if (keepWorldPose)
        ReparentKeepingWorldPose(world, entity, parent);
    else if (parent.IsValid())
        world.AddComponentImmediate(entity, Parent{parent});
    else
        world.RemoveComponentImmediate<Parent>(entity);
    return SetParentResult::Set;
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
