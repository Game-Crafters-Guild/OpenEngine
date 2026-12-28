#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "EditorChangeNotifications.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryValueFormatter.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/SavedReferences.h"

#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/RuntimeOnlyEntity.h"
#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/RuntimeState.h"
#include "Types/Types.h"

namespace GameEngine::Editor
{
// Delete one entity (and optionally its subtree) as a single undoable command.
//
// - Redo: destroys the entity handles (preserve-handle) so Undo can revive them.
// - Undo: revives the handles, re-applies all captured component bytes and gives back the scene data that the world
//   kept for the entities (UnresolvedComponentStore).
//
// This is designed so a single Undo brings back the full entity/entities with all
// components and values, and a single Redo deletes them again.
//
// The scene id of a prefab part is not taken from the bytes: it follows from the instance, which a save can have given
// another id since. Undo makes it again from the place of the part (Scene::RestorePartPlaces).
//
// Replaying component bytes only restores state the bytes fully describe. A
// component naming a resource some system allocated does not qualify, and which
// way it fails depends on whether destroying the entity frees that resource:
//
// - A hook frees it (SkeletonRef). The id can be reissued to another spawn
//   before Undo replays it, and the revived entity would share a stranger's
//   resource. So while the entities are deleted this command owns the references
//   its snapshots name (see SkeletonStore.h's ownership rule), handing them back
//   on Undo or dropping them when the command itself is discarded.
//
// - A hook frees it and it cannot be held across the window (MeshGPUData). A
//   GPUScene instance slot is strictly one entity's — there is no reference
//   count to retain the way SkeletonRef's store allows — and the freed index is
//   the next one AllocateInstanceSlot reissues (the lowest free slot). Extraction treats any
//   non-sentinel index as owned, so a replayed one writes whichever entity
//   holds the slot by then. The command scrubs its snapshots to the unassigned
//   default and extraction re-provisions on revive — see
//   ScrubWhatTheHooksFree.
//
// - A hook frees it and its owner makes it again (NavigationAgentState). The number of an agent in its crowd has no
//   generation of its own, so a replayed one names a free place or another agent, and the revived agent would never
//   join the crowd. The snapshot keeps the order of the agent only, as a copy does, and navigation gives it a path and
//   a place in the crowd again.
//
// - The physics world owns it (PhysicsBody, CharacterController). The remove hook
//   reaches the live component only, so the command frees the body or the
//   character and revives an entity that owns nothing — see ReleasePhysicsOf.
//
// - The owning system sweeps it (MorphTargetWeights). MorphTargetSystem keys its
//   bake on the entity and retires entries for entities it stops visiting
//   (MorphTargetSystem.cpp), so the destroy frees the resource a tick later with
//   no help from this command, and the revived entity re-bakes because the handle
//   its restored bytes name is no longer in the registry. Nothing to do here — but
//   only because that sweep exists, so a new field of this kind still has to be
//   checked rather than assumed.
//
// The snapshot cannot arbitrate this on its own: it is taken in the constructor
// (Redo takes it again only when IsCaptureOutOfDate),
// and the duplicate path (DuplicateEntitiesCommand) commits before the clone has
// been provisioned at all, so by the time Redo runs the entity can own resources
// the snapshot has never heard of.
class DeleteEntitiesCommand final : public IEditorCommand
{
  public:
    struct EntitySnapshot
    {
        ECS::EntityHandle entity{};
        std::vector<std::pair<ECS::ComponentTypeId, ComponentState>> components;
        std::vector<ECS::PreservedComponent> keptComponents; // the scene data of components whose type is unknown
    };

    // Build a delete command for a single root entity, including all descendants
    // that have Parent chains under that root.
    //
    // RuntimeOnlyEntity children are generator output (spline placement pieces,
    // fence posts and spans), not part of the user's entity. Their generator
    // retires them once the placer is gone and regenerates them if it comes
    // back, so capturing them here would revive a stale set alongside the fresh
    // one on Undo. `root` itself is never filtered: deleting a single piece by
    // hand is allowed, and the generator simply rebuilds it.
    static std::vector<ECS::EntityHandle> CollectSubtree(ECS::World& world, ECS::EntityHandle root)
    {
        std::vector<ECS::EntityHandle> out;
        if (!root.IsValid() || !world.IsValid(root))
            return out;

        // Build parent -> children adjacency using Parent components.
        FastHashMap<ECS::EntityIndex, std::vector<ECS::EntityHandle>> children;
        children.reserve(128);
        // Deleting a branch takes its disabled members with it, and undo has
        // to put them back, so the adjacency covers the whole scene.
        world.Query<ECS::Read<Components::Parent>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle e, const Components::Parent& p)
            {
                if (!e.IsValid() || !world.IsValid(e))
                    return;
                if (!p.Entity.IsValid() || !world.IsValid(p.Entity))
                    return;
                if (world.HasComponent<Components::RuntimeOnlyEntity>(e))
                    return;
                children[p.Entity.Index].push_back(e);
            });

        std::vector<ECS::EntityHandle> stack;
        stack.push_back(root);
        FastHashSet<ECS::EntityIndex> visited;
        visited.reserve(128);

        while (!stack.empty())
        {
            ECS::EntityHandle cur = stack.back();
            stack.pop_back();
            if (!cur.IsValid() || !world.IsValid(cur))
                continue;
            if (!visited.insert(cur.Index).second)
                continue;

            out.push_back(cur);

            auto it = children.find(cur.Index);
            if (it != children.end())
            {
                for (auto& ch : it->second)
                {
                    stack.push_back(ch);
                }
            }
        }

        // Stable ordering: sort by handle so undo/redo is deterministic.
        std::sort(out.begin(), out.end());
        return out;
    }

    DeleteEntitiesCommand(std::string name,
                         ECS::World* world,
                         EditorChangeNotifications* notifications,
                         std::vector<ECS::EntityHandle> entities)
        : m_Name(std::move(name))
        , m_World(world)
        , m_Notifications(notifications)
        , m_Entities(std::move(entities))
    {
        if (m_World)
            m_Objects = HistoryValueFormatter::ObjectList(EntityRootDisplayNames(*m_World, m_Entities));
        CaptureSnapshots();
    }

    ~DeleteEntitiesCommand() override
    {
        // Discarded while the entities are still deleted (undo stack trimmed,
        // redo branch dropped, or a caller that only ever runs Do()): nothing
        // will revive them, so the held references are ours to drop.
        ReleaseHeldRuntimeRefs();
    }

    // Owns store references while the entities are deleted; a copy would
    // release them twice.
    DeleteEntitiesCommand(const DeleteEntitiesCommand&) = delete;
    DeleteEntitiesCommand& operator=(const DeleteEntitiesCommand&) = delete;

    const char* GetName() const override { return m_Name.c_str(); }
    std::string GetTitle() const override { return m_Objects.empty() ? m_Name : "Deleted: " + m_Objects; }
    const char* GetTypeName() const override { return "DeleteEntitiesCommand"; }
    void Do() override { Redo(); }

    /// The entities it removes without their children, as a title names them: "Rock_03 and 2 more".
    const std::string& GetObjectNames() const { return m_Objects; }

    void Undo() override
    {
        if (!m_World)
            return;

        // Revive all handles first so Parent references can resolve.
        for (const auto& snap : m_Snapshots)
        {
            if (!snap.entity.IsValid())
                continue;
            (void)m_World->ReviveEntityImmediatePreserveHandle(snap.entity);
        }

        ECS::StoredRestoreLog log{.KeepsValuesInScene = true};
        std::vector<ECS::StoredComponent> restored;
        for (const auto& snap : m_Snapshots)
        {
            const bool revived = snap.entity.IsValid() && m_World->IsValid(snap.entity);
            if (revived)
            {
                for (const auto& [typeId, state] : snap.components)
                {
                    if (ECS::ApplyStoredComponentBytes(*m_World, snap.entity, typeId, m_SnapshotLayout, state.Bytes,
                                                       log))
                        restored.push_back({snap.entity, typeId, m_SnapshotLayout, state.Bytes});
                }
            }

            // A restored SkeletonRef names exactly the runtime we held alive
            // across the delete, so it inherits our reference rather than
            // taking a new one. An entity that failed to revive inherits
            // nothing, so its reference is ours to drop.
            if (m_HoldsRuntimeRefs && !revived)
                ReleaseRuntimeRefs(snap);
        }
        m_HoldsRuntimeRefs = false;
        Scene::RestorePartPlaces(*m_World, m_Parts);
        const bool hasKeptData = RestoreKeptSceneData();
        if (Scene::KeepStoredValues(*m_World, restored) || hasKeptData)
            (void)Scene::ResolveKeptComponents(*m_World); // a reload since can have brought the type or the field

        NotifyWorldStructureChanged(EditorChangeNotifications::ChangeKind::Commit);
    }

    void Redo() override
    {
        if (!m_World)
            return;

        if (!m_HoldsRuntimeRefs && IsCaptureOutOfDate())
            CaptureSnapshots();
        for (EntitySnapshot& snap : m_Snapshots)
        {
            for (auto& [typeId, state] : snap.components)
                TakeSavedReferences(*m_World, snap.entity, typeId, state.Bytes, {});
        }

        // Take the references before the destroys drop them, so no runtime the
        // snapshots name can be freed (and reissued) while we can still revive.
        RetainSnapshotRuntimeRefs();

        // And free the ones the destroys would NOT drop.
        ReleasePhysicsOf<Components::PhysicsBody>(&PhysicsECS::ReleasePhysicsBody);
        ReleasePhysicsOf<Components::CharacterController>(&PhysicsECS::ReleaseCharacterController);

        // And un-name those the destroys DO free but whose snapshot bytes
        // Undo would otherwise replay.
        ScrubWhatTheHooksFree();

        // Generated children were deliberately left out of the snapshot (Undo must
        // not revive a stale set beside the one their generator rebuilds), but they
        // must still go: left parented to a dead entity they are one hierarchy
        // warning apiece until the generator's next sweep retires them. Destroyed,
        // not captured — the generator is what brings them back.
        DestroyGeneratedChildrenOfSnapshots();

        // Destroy in reverse order (children before parents) to avoid transient
        // Parent references to destroyed entities during the loop.
        for (std::size_t i = m_Snapshots.size(); i-- > 0;)
        {
            const auto& snap = m_Snapshots[i];
            if (!snap.entity.IsValid())
                continue;
            m_World->DestroyEntityImmediatePreserveHandle(snap.entity);
            // The snapshot has the kept scene data, so the data goes when the step goes.
            if (m_World->TryGetUnresolvedComponents())
                m_World->GetUnresolvedComponents().EraseEntity(snap.entity);
        }

        NotifyWorldStructureChanged(EditorChangeNotifications::ChangeKind::Commit);
    }

  private:
    bool HasKeptSceneData() const
    {
        for (const EntitySnapshot& snap : m_Snapshots)
        {
            if (!snap.keptComponents.empty())
                return true;
            for (const auto& [typeId, state] : snap.components)
            {
                if (!state.Lines.empty())
                    return true;
            }
        }
        return false;
    }

    // Whether something that is no step of the history can have changed the entities since the capture: a reload, or
    // kept scene data. An Inspector row and an edit of the prefab change that data, and a resolve applies it.
    bool IsCaptureOutOfDate() const
    {
        if (m_SnapshotLayout != ECS::CurrentLayoutRevision() || HasKeptSceneData())
            return true;
        const ECS::UnresolvedComponentStore* store = m_World->TryGetUnresolvedComponents();
        return store && std::any_of(m_Snapshots.begin(), m_Snapshots.end(), [store](const EntitySnapshot& snap)
                                    { return store->FieldsFor(snap.entity) || store->Map().contains(snap.entity); });
    }

    // Call it after the components of all the entities are back. False when the snapshots have no kept data.
    bool RestoreKeptSceneData()
    {
        if (!HasKeptSceneData())
            return false;
        for (const EntitySnapshot& snap : m_Snapshots)
        {
            if (!snap.entity.IsValid() || !m_World->IsValid(snap.entity))
                continue;
            ECS::UnresolvedComponentStore& store = m_World->GetUnresolvedComponents();
            store.EraseEntity(snap.entity);
            for (const ECS::PreservedComponent& component : snap.keptComponents)
                store.Add(snap.entity, component);
            for (const auto& [typeId, state] : snap.components)
            {
                for (const ECS::PreservedField& line : state.Lines)
                    ECS::RestoreKeptLine(*m_World, snap.entity, m_SnapshotLayout, line);
            }
        }
        return true;
    }

    // Every RuntimeOnlyEntity child of an entity this command is about to destroy.
    // CollectSubtree skipped them on the way in, so they are absent from the
    // snapshots and Undo cannot revive them; this is the matching half.
    void DestroyGeneratedChildrenOfSnapshots()
    {
        FastHashSet<ECS::EntityIndex> doomed;
        doomed.reserve(m_Snapshots.size() * 2u);
        for (const auto& snap : m_Snapshots)
        {
            if (snap.entity.IsValid())
                doomed.insert(snap.entity.Index);
        }
        if (doomed.empty())
            return;

        std::vector<ECS::EntityHandle> generated;
        m_World->Query<ECS::Read<Components::Parent>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle e, const Components::Parent& p)
            {
                if (!e.IsValid() || !p.Entity.IsValid() || doomed.count(p.Entity.Index) == 0)
                    return;
                if (m_World->HasComponent<Components::RuntimeOnlyEntity>(e))
                    generated.push_back(e);
            });

        m_World->DestroyEntitiesImmediate(generated);
    }

    // Typed access to a snapshot's bytes for component T: the typeId match,
    // size guard and byte copies live here once. What each caller does with
    // the value is the per-component policy and stays at its call site — the
    // class comment's cases share this mechanism, not their logic, which is
    // why this is a pair of accessors and not a restore-policy interface.
    template <typename T, typename Fn>
    static void ForEachSnapshotComponent(const EntitySnapshot& snap, Fn&& fn)
    {
        static const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<T>();
        for (const auto& [id, state] : snap.components)
        {
            if (id != typeId || state.Bytes.size() != sizeof(T))
                continue;
            T value{};
            std::memcpy(&value, state.Bytes.data(), sizeof(T));
            fn(static_cast<const T&>(value));
        }
    }

    template <typename T, typename Fn>
    static void MutateSnapshotComponents(EntitySnapshot& snap, Fn&& fn)
    {
        static const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<T>();
        for (auto& [id, state] : snap.components)
        {
            if (id != typeId || state.Bytes.size() != sizeof(T))
                continue;
            T value{};
            std::memcpy(&value, state.Bytes.data(), sizeof(T));
            fn(value);
            std::memcpy(state.Bytes.data(), &value, sizeof(T));
        }
    }

    // One reference per snapshotted SkeletonRef, mirroring the one each live
    // component holds — so the retain/destroy pair nets to zero and Undo can
    // hand them straight back.
    static void ForEachRuntimeId(const EntitySnapshot& snap,
                                 const std::function<void(std::uint32_t)>& fn)
    {
        ForEachSnapshotComponent<Components::SkeletonRef>(
            snap,
            [&fn](const Components::SkeletonRef& ref)
            {
                if (ref.runtimeId != 0)
                    fn(ref.runtimeId);
            });
    }

    static void ReleaseRuntimeRefs(const EntitySnapshot& snap)
    {
        auto& store = Engine::Renderer::SkeletonStore::Instance();
        ForEachRuntimeId(snap, [&store](std::uint32_t runtimeId) { store.ReleaseRuntime(runtimeId); });
    }

    void RetainSnapshotRuntimeRefs()
    {
        if (m_HoldsRuntimeRefs)
            return;
        auto& store = Engine::Renderer::SkeletonStore::Instance();
        for (const auto& snap : m_Snapshots)
            ForEachRuntimeId(snap, [&store](std::uint32_t runtimeId) { (void)store.RetainRuntime(runtimeId); });
        m_HoldsRuntimeRefs = true;
    }

    void ReleaseHeldRuntimeRefs()
    {
        if (!m_HoldsRuntimeRefs)
            return;
        for (const auto& snap : m_Snapshots)
            ReleaseRuntimeRefs(snap);
        m_HoldsRuntimeRefs = false;
    }

    // Frees what the physics world holds for the component T of each deleted entity: its body and shapes, or its
    // character. `release` takes the live component, because the snapshot can be out of date (see the class comment),
    // and also takes one that waits for its rebuild. It clears what it frees, so the remove hook then finds nothing.
    // The snapshot gives Undo an entity that owns nothing, as a scene load does, and the physics systems build the rest.
    template <typename T>
    void ReleasePhysicsOf(void (*release)(T&))
    {
        for (auto& snap : m_Snapshots)
        {
            if (!snap.entity.IsValid() || !m_World->IsValid(snap.entity))
                continue;
            if (T* live = m_World->GetComponentForWrite<T>(snap.entity))
                release(*live);
            MutateSnapshotComponents<T>(snap, [](T& restored) { Scene::TakeRuntimeState(restored, T{}); });
        }
    }

    // The remove hooks free what the live component names. On Undo, the same number in a snapshot can name what another
    // entity owns. The snapshot restores a default MeshGPUData, as a copy does (hlodEvicted false too), and extraction
    // gives the entity a new slot through Op::Add. A NavigationAgentState keeps its order.
    void ScrubWhatTheHooksFree()
    {
        for (auto& snap : m_Snapshots)
        {
            MutateSnapshotComponents<Components::MeshGPUData>(
                snap, [](Components::MeshGPUData& restored)
                { restored = Components::MeshGPUData{}; });
            MutateSnapshotComponents<Components::NavigationAgentState>(
                snap, &Components::ClearNavigationAgentRuntimeState);
        }
    }

    void CaptureSnapshots()
    {
        m_Snapshots.clear();
        m_SnapshotLayout = ECS::CurrentLayoutRevision();
        if (!m_World)
            return;

        // Ensure entities are unique and valid.
        std::vector<ECS::EntityHandle> ents = m_Entities;
        std::sort(ents.begin(), ents.end());
        ents.erase(std::unique(ents.begin(), ents.end()), ents.end());

        const StepCapture step(*m_World);
        m_Parts = Scene::CapturePartPlaces(*m_World, ents);
        for (auto& e : ents)
        {
            if (!e.IsValid() || !m_World->IsValid(e))
                continue;

            EntitySnapshot snap{};
            snap.entity = e;

            // Empty for an entity without components: undo brings back its handle alone.
            EntityComponentBytes captured = step.Entity(e);
            snap.components = std::move(captured.Components);
            snap.keptComponents = std::move(captured.KeptComponents);
            m_Snapshots.push_back(std::move(snap));
        }
    }

    void NotifyWorldStructureChanged(EditorChangeNotifications::ChangeKind kind)
    {
        if (!m_Notifications || !m_World)
            return;
        EditorChangeNotifications::WorldStructureChangedEvent e{};
        e.world = m_World;
        e.kind = kind;
        m_Notifications->NotifyWorldStructureChanged(e);
    }

  private:
    std::string m_Name;
    std::string m_Objects;
    ECS::World* m_World = nullptr;                      // not owned
    EditorChangeNotifications* m_Notifications = nullptr; // not owned
    std::vector<ECS::EntityHandle> m_Entities;
    std::vector<EntitySnapshot> m_Snapshots;
    std::vector<Scene::PrefabPartPlace> m_Parts; // of the prefab parts among the entities
    ECS::ComponentLayoutRevision m_SnapshotLayout = 0; // of the bytes and the kept lines in m_Snapshots
    bool m_HoldsRuntimeRefs = false;
};

} // namespace GameEngine::Editor

