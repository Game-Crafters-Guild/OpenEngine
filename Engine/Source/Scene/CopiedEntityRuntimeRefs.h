#pragma once

#include "Components/Animation/Animator.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/HeightFieldColliderShape.h"
#include "PhysicsECS/Components/MeshColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Scene/RuntimeState.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/Components/TerrainPageCollider.h"
#include "TerrainECS/Components/TerrainPlanetPageCollider.h"
#include "Types/Types.h"

#include <algorithm>
#include <cstdint>
#include <unordered_map>

namespace GameEngine::Scene
{
// Copying an entity copies its component bytes verbatim (World::CloneEntityBytes
// CopyRows every column), so a field naming a resource some system ALLOCATED —
// a store runtime, a GPU scene slot, a physics body — comes out aliased: the
// copy names something it does not own. What that costs varies by resource —
// the source's teardown frees it underneath the copy, the copy's own
// provisioning tears it out from under the source, or the two are simply driven
// as one — so each field below carries its own argument for what it resets to.
//
// This is the one place that repairs those fields for a copy that becomes a NEW
// instance, so a new runtime-owned field is handled once rather than once per
// caller. Reviving a DELETED entity is the deliberate exception and does not
// route through here: it restores the SAME identity, so the editor's DeleteEntitiesCommand
// carries each field across the delete window itself. How it carries one depends
// on whether the destroy frees it — a reference-counted runtime is retained and
// handed straight back, while a physics body is freed by the command before the
// destroy and rebuilt from the authoring data on revive. Adding
// a field here means deciding which of those it is; leaving that undecided is
// how a resource ends up owned by nobody once the entity is gone.
//
// Scope is the whole copied payload, not one entity. A skinned model instance
// is several entities sharing ONE skeleton runtime, so the repair memoizes on
// the SOURCE handle: entities that shared a runtime still share the new one.
// Repairing each entity in isolation would hand every copied submesh its own
// runtime and take the instance apart.
//
// Repair reads only the copy's OWN components, never the source entity. It does
// still consult the store by the copied runtime id, so it requires a source that
// is alive and holding its reference: once a slot is recycled that id names a
// stranger's runtime and nothing about it is a validity test (SkeletonStore.h,
// RetainRuntime).
class CopiedEntityRuntimeRefs
{
  public:
    CopiedEntityRuntimeRefs() = default;

    // Holds the construction reference on every runtime it creates, so a
    // payload abandoned partway through still releases them.
    ~CopiedEntityRuntimeRefs()
    {
        auto& store = Engine::Renderer::SkeletonStore::Instance();
        for (const auto& [sourceRuntimeId, createdRuntimeId] : m_SkeletonRuntimeBySource)
            store.ReleaseRuntime(createdRuntimeId);
    }

    // Owns store references for the payload's lifetime; a copy would release
    // them twice.
    CopiedEntityRuntimeRefs(const CopiedEntityRuntimeRefs&) = delete;
    CopiedEntityRuntimeRefs& operator=(const CopiedEntityRuntimeRefs&) = delete;

    // Which copy stands in for a source entity. A SkeletonRef names its
    // instance owner by handle, and a copy must name the copied owner, not
    // the source's; record every clone of the payload before the first repair.
    void RecordClone(ECS::EntityHandle source, ECS::EntityHandle copy)
    {
        m_CloneBySource.emplace(source, copy);
    }

    // Repair one freshly materialized copy. Use ONE instance across a whole
    // payload so entities that shared a runtime still share one.
    void Repair(ECS::World& world, ECS::EntityHandle copy)
    {
        if (!copy.IsValid() || !world.IsValid(copy))
            return;

        // Each step re-fetches its component: an absent one turns the write
        // into a structural add, which moves the entity and invalidates any
        // pointer held across steps.
        RepairMeshGpuData(world, copy);
        RepairMorphTargetRuntime(world, copy);
        RepairWorldTransform(world, copy);
        RepairSkeletonRuntime(world, copy);
        SplineECS::GiveCopyItsOwnSpline(world, copy);
        ForgetRuntimeState<Components::Terrain>(world, copy);
        RepairHeightFieldCollider(world, copy);
        RepairMeshCollider(world, copy);
        ForgetRuntimeState<Components::PhysicsBody>(world, copy);
        ForgetRuntimeState<Components::CharacterController>(world, copy);
        ForgetRuntimeState<Components::Animator>(world, copy);
        RepairTerrainColliders(world, copy);
        ForgetRuntimeState<Components::NavigationSurface>(world, copy);
        RepairNavigationAgent(world, copy);
    }

  private:
    // The GPUScene index belongs to the entity render extraction assigned it
    // to; a copy starts unassigned and is given its own.
    static void RepairMeshGpuData(ECS::World& world, ECS::EntityHandle copy)
    {
        if (!world.GetComponent<Components::MeshRenderer>(copy))
            return;
        world.AddComponentImmediate(copy, Components::MeshGPUData{});
    }

    // Leaves the copy without the state that the engine keeps for the source (TakeRuntimeState). The systems
    // make it for the copy: a body one physics step later, a player and a map in the next update.
    template <typename T>
    static void ForgetRuntimeState(ECS::World& world, ECS::EntityHandle copy)
    {
        const T* component = world.GetComponent<T>(copy);
        if (!component)
            return;
        T updated = *component;
        TakeRuntimeState(updated, T{});
        world.AddComponentImmediate(copy, updated);
    }

    // The path, the stamped cells and the place in the crowd belong to the agent they were made for. With them, the
    // copy would walk as one agent with the original, and the end of the copy would take them from it.
    static void RepairNavigationAgent(ECS::World& world, ECS::EntityHandle copy)
    {
        const auto* agent = world.GetComponent<Components::NavigationAgentState>(copy);
        if (!agent)
            return;

        Components::NavigationAgentState updated = *agent;
        Components::ClearNavigationAgentRuntimeState(updated);
        world.AddComponentImmediate(copy, updated);
    }

    // The runtime mesh is baked from the weights of ONE entity, so the copy bakes its own. The sourceMesh* fields stay:
    // they name the shared model submesh, and the MeshRenderer of the copy names the runtime mesh of the source.
    static void RepairMorphTargetRuntime(ECS::World& world, ECS::EntityHandle copy)
    {
        const auto* morph = world.GetComponent<Components::MorphTargetWeights>(copy);
        if (!morph)
            return;

        Components::MorphTargetWeights updated = *morph;
        TakeRuntimeState(updated, Components::MorphTargetWeights{});
        updated.sourceMeshId = morph->sourceMeshId;
        updated.sourceMeshGpuHandleId = morph->sourceMeshGpuHandleId;
        std::ranges::copy(morph->sourceModelGuid, updated.sourceModelGuid);
        world.AddComponentImmediate(copy, updated);
    }

    // The copied world matrix is the right starting value — the copy sits
    // where the source did until its own hierarchy update runs. The version
    // bump is what makes consumers re-read it.
    static void RepairWorldTransform(ECS::World& world, ECS::EntityHandle copy)
    {
        if (!world.GetComponent<Components::Transform>(copy))
            return;

        Components::WorldTransform wt{};
        if (const auto* copied = world.GetComponent<Components::WorldTransform>(copy))
            wt = *copied;
        else if (const auto* local = world.GetComponent<Components::Transform>(copy))
        {
            wt.Position = local->Position;
            wt.Basis = local->Basis;
        }
        ++wt.Version;
        world.AddComponentImmediate(copy, wt);
    }

    // A model instance's entities share one reference-counted runtime
    // (SkeletonStore.h ownership rule). A copy is a NEW instance: it gets its
    // own runtime so the two animate independently, and every copied
    // SkeletonRef naming the same source runtime lands on that same new one.
    // The copy also takes that runtime's generation and names the copied
    // owner, and the runtime records the copy's source identity, so the
    // shared resolver keeps this runtime instead of regrouping the copy under
    // the source or leaving the repair unreleasable.
    void RepairSkeletonRuntime(ECS::World& world, ECS::EntityHandle copy)
    {
        const auto* ref = world.GetComponent<Components::SkeletonRef>(copy);
        if (!ref || ref->runtimeId == 0)
            return;

        auto& store = Engine::Renderer::SkeletonStore::Instance();
        Components::SkeletonRef updated = *ref;
        updated.runtimeId = RuntimeForSource(updated.runtimeId, updated.skeletonId);
        updated.runtimeGeneration = store.GetRuntimeGeneration(updated.runtimeId);
        // A part copied without its owner becomes its own instance rather
        // than a stranger's.
        if (updated.ownerMode == Components::SkeletonInstanceOwner::Entity)
            updated.instanceOwner = CloneOf(updated.instanceOwner, copy);
        if (auto* runtime = store.GetRuntime(updated.runtimeId))
        {
            runtime->Source.ModelGuid = updated.sourceModelGuid.ToGuid();
            runtime->Source.InstanceOwner =
                updated.ownerMode == Components::SkeletonInstanceOwner::Entity ? updated.instanceOwner : copy;
            runtime->Source.WorldId = world.GetWorldId();
            runtime->Source.WorldGeneration = world.GetLifecycleResetGeneration();
        }

        // Overwriting the component does NOT run the remove hook — World's set
        // path is a data-only write — which is what this needs: the copy never
        // held a reference on the source runtime to drop.
        world.AddComponentImmediate(copy, updated);

        // 0 means the runtime could not be recreated. Storing 0 rather than the
        // aliased id is what keeps that failure safe: 0 is the invalid sentinel
        // (SkeletonRef.h) and every consumer skips it, so the copy renders
        // unskinned instead of aliasing a runtime it does not own.
        if (updated.runtimeId != 0)
            store.RetainRuntime(updated.runtimeId);
    }

    ECS::EntityHandle CloneOf(ECS::EntityHandle source, ECS::EntityHandle fallback) const
    {
        const auto it = m_CloneBySource.find(source);
        return it != m_CloneBySource.end() ? it->second : fallback;
    }

    std::uint32_t RuntimeForSource(std::uint32_t sourceRuntimeId, std::uint32_t skeletonId)
    {
        const auto it = m_SkeletonRuntimeBySource.find(sourceRuntimeId);
        if (it != m_SkeletonRuntimeBySource.end())
            return it->second;

        auto& store = Engine::Renderer::SkeletonStore::Instance();

        // The store fills in a skeleton the component does not name, and
        // corroborates one it does. It is only believed when the two agree,
        // because a recycled slot answers for a stranger just as confidently:
        // on disagreement the component's own id is the trustworthy one.
        const std::uint32_t storeSkeletonId = store.GetRuntimeSkeletonId(sourceRuntimeId);
        const bool storeAgrees =
            storeSkeletonId != 0 && (skeletonId == 0 || storeSkeletonId == skeletonId);
        // The kind is believed on the same terms; a copy that cannot corroborate its source draws as a skin.
        const auto kind = storeAgrees ? store.GetRuntimeKind(sourceRuntimeId)
                                      : Engine::Renderer::SkeletonRuntimeKind::Skin;
        const std::uint32_t createdRuntimeId =
            store.CreateRuntime(storeAgrees ? storeSkeletonId : skeletonId, kind);

        // Memoized even when 0, so a failed create is not retried per entity.
        m_SkeletonRuntimeBySource.emplace(sourceRuntimeId, createdRuntimeId);

        // Same reason the pose only travels when the slot is corroborated: an
        // uncorroborated one would pose the copy from a stranger's matrices.
        if (createdRuntimeId != 0 && storeAgrees)
            CopySourcePose(store, sourceRuntimeId, createdRuntimeId);
        return createdRuntimeId;
    }

    // Only the palette travels, so the copy starts posed. The watch stays with the source: the resolve pass owns each
    // watch and releases only its own. The atlas offsets name the source's slots this frame, so the copy reports none.
    static void CopySourcePose(Engine::Renderer::SkeletonStore& store,
                               std::uint32_t sourceRuntimeId,
                               std::uint32_t createdRuntimeId)
    {
        const auto* source = store.GetRuntime(sourceRuntimeId);
        auto* created = store.GetRuntime(createdRuntimeId);
        if (!source || !created)
            return;
        created->CompactSkinMatrices = source->CompactSkinMatrices;
    }

    // A non-tiled terrain's heightfield collider sits on the terrain entity
    // itself and keeps its OWN copy of the terrain handle (dataHandle /
    // dataGeneration), plus the build state cooked from that terrain. ForgetRuntimeState
    // sends the copy off to build its own terrain, so a carried-over shape would
    // leave the copy colliding against the SOURCE's heightfield forever: visuals
    // and collision permanently disagreeing.
    //
    // Removed rather than zeroed. TerrainPhysicsSystem provisions this component
    // by PRESENCE and has no re-point path, so a zeroed one would sit there
    // unprovisionable and the copy would get no collision at all. Removing it
    // lets the owning system rebuild the shape from the copy's own terrain, which
    // extraction has re-provisioned by the time TerrainPhysics runs.
    //
    // The removal frees nothing: the component has no removal hook, and the Jolt
    // shape built from it hangs off PhysicsBody, which ForgetRuntimeState clears.
    static void RepairHeightFieldCollider(ECS::World& world, ECS::EntityHandle copy)
    {
        if (!world.GetComponent<Components::HeightFieldColliderShape>(copy))
            return;
        world.RemoveComponentImmediate<Components::HeightFieldColliderShape>(copy);
    }

    // The owner of the mesh keeps it until the original loses this component, and it knows no copy: a copy with the
    // handle would lose its collider with the original. It has none, as after a load, until an owner adds one.
    static void RepairMeshCollider(ECS::World& world, ECS::EntityHandle copy)
    {
        if (!world.GetComponent<Components::MeshColliderShape>(copy))
            return;
        world.RemoveComponentImmediate<Components::MeshColliderShape>(copy);
    }

    // The collider tags name a heightfield physics handle the terrain service
    // allocated for the source page, so the copy is stripped of its claim:
    // zero has the service's handle bit clear, and every release path returns on
    // that bit before touching a slot (TerrainService::ReleasePagePhysicsHandle).
    //
    // Nothing re-links the zeroed tag — a handle is only ever assigned when
    // TerrainPhysicsSystem creates a collider entity. The copy is redundant: it
    // names no slot, so the system's next sweep tears it down.
    static void RepairTerrainColliders(ECS::World& world, ECS::EntityHandle copy)
    {
        if (const auto* page = world.GetComponent<Components::TerrainPageCollider>(copy))
        {
            Components::TerrainPageCollider updated = *page;
            updated.PhysicsHandleIndex = 0;
            updated.PhysicsHandleGeneration = 0;
            world.AddComponentImmediate(copy, updated);
        }

        if (const auto* planetPage = world.GetComponent<Components::TerrainPlanetPageCollider>(copy))
        {
            Components::TerrainPlanetPageCollider updated = *planetPage;
            updated.PhysicsHandleIndex = 0;
            updated.PhysicsHandleGeneration = 0;
            world.AddComponentImmediate(copy, updated);
        }
    }

    // Source runtime id -> the one runtime the copies of that instance share.
    std::unordered_map<std::uint32_t, std::uint32_t> m_SkeletonRuntimeBySource;
    FastHashMap<ECS::EntityHandle, ECS::EntityHandle, ECS::EntityHandleHash> m_CloneBySource;
};
} // namespace GameEngine::Scene
