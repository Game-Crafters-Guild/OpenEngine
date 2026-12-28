#pragma once

// ModelRenderSetup: shared utility functions for preparing model assets
// for rendering. Used by ModelEntityFactory (drag-drop entity creation),
// MeshRendererInspector (inspector model assignment) and the runtime resolve
// (SceneResolveService).

#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/LocalBounds.h"
#include "ECS/ECS.h" // ECS::EntityHandle (by value in UnresolvedModelEntity)
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Types/Types.h"

#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace JobSystem
{
class TaskHandle;
}

// Explicit imports from the Rendering module (CodingStyle: no namespace-scope using-directives in headers).
namespace GameEngine::Engine::Renderer
{
using ::GameEngine::Rendering::MeshGPUHandle;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine
{
class Asset;
class ModelAsset;
class AssetManager;
namespace ECS { class World; struct ChangeGate; }

namespace Engine::Renderer
{
struct SkeletonResolveState;
class RenderServices;
class SceneResolveService;

// Result of registering a model's render resources (meshes + materials).
struct ModelRenderResources
{
    GUID modelGuid;
    const ModelAsset* modelAsset = nullptr;
    std::vector<Rendering::MeshGPUHandle> meshHandles;
    // Read-only and shared with the mesh registry, which keeps it for the model. Every load sets it.
    std::shared_ptr<const Rendering::ModelMaterialState> materialState;
};

// The material each slot of the model draws, one GUID per file material in file order: the
// material asset its slot table assigns, else the material made from the file.
std::vector<GUID> ResolveModelSlotMaterials(const GUID& modelGuid, const ModelAsset& model);

// The material `mr` draws: its own, else the follow material of its submesh's entry; null when
// neither exists. Lock-free like MeshGPURegistry::Find: call it outside an ECS wave, or inside
// one under a TableScope.
GUID DrawnMaterialGuid(const Rendering::MeshGPURegistry& registry, const Components::MeshRenderer& mr);

// Load a model asset by GUID, register its GPU meshes and converted materials.
// Returns nullopt (with warning log) if the asset fails to load or isn't a ModelAsset.
// Spline recipes and editor tools wait here for a model that is not resident.
std::optional<ModelRenderResources> RegisterModelRenderResources(
    RenderServices& rs, const GUID& modelGuid);

// Device-free form for headless hosts: loads the ModelAsset via EngineCore::TryGetAssetManager()
// and registers its CPU submesh metadata/bounds into `meshRegistry` without GPU uploads or materials.
std::optional<ModelRenderResources> RegisterModelMeshesWithoutDevice(
    Rendering::MeshGPURegistry& meshRegistry, const GUID& modelGuid);

// Register an already loaded model's GPU meshes and converted materials. Never
// loads and never waits; nullopt (with a warning) when the asset is not a loaded
// ModelAsset. The runtime resolve's form.
std::optional<ModelRenderResources> RegisterLoadedModelRenderResources(
    RenderServices& rs, const GUID& modelGuid, Asset& loadedAsset);

// Starts a job that parses the surfaces the loaded model's materials compose with, so
// RegisterLoadedModelRenderResources reads no shader file on this thread. Returns the job's handle:
// invalid when nothing needs it (MaterialSystem::ParseSurfacesOffThread).
JobSystem::TaskHandle ParseModelSurfacesOffThread(RenderServices& rs, const Asset& loadedAsset);

// The same job for a loaded standalone material asset, so RegisterLoadedStandaloneMaterial reads no shader
// file on this thread. Invalid for an asset that is not a MaterialAsset (a model-derived material).
JobSystem::TaskHandle ParseMaterialSurfacesOffThread(RenderServices& rs, const Asset& loadedAsset);

// Same as `RegisterModelRenderResources` but registers only the slot material that
// `submeshIndex` draws, for a placement of that one submesh (the inspector's model drop).
// The material state still covers every slot.
std::optional<ModelRenderResources> RegisterModelRenderResourcesForSubmesh(
    RenderServices& rs, const GUID& modelGuid, uint32 submeshIndex);

// Resolve which submesh of `model` a MeshRenderer targets. Explicit positional
// `meshId` wins; otherwise a non-zero `MeshNameId` selects the submesh whose
// (case-folded) name matches — how a scene importer that cannot know the
// positional index (its source format addresses a mesh by file id, not by index) addresses one submesh of
// a multi-submesh model. A match interns the matched submesh name so a later
// save can write it. A name miss falls back to submesh 0 (still binds) and logs
// one diagnostic per (model, name), naming the mesh it wanted. The default
// scene-load case (meshId == 0, MeshNameId == 0) resolves to submesh 0 — never a skip.
uint32 ResolveSubmeshIndex(const GUID& modelGuid, const ModelAsset& model,
                           const Components::MeshRenderer& mr);

// The registry entry `mr` draws: by its mesh handle, else by the key of its model and `mr.meshId`.
// Like MeshGPURegistry::Find, the entry is valid only until the next registration: inside an ECS
// wave, hold a TableScope across the lookup and the use.
const Rendering::MeshGPUEntry* FindRendererMeshEntry(const Rendering::MeshGPURegistry& registry,
                                                     const Components::MeshRenderer& mr);

// Populate a MeshRenderer's GPU fields from registered resources for a given submesh: sets
// meshGpuHandleId and modelAssetGuid. The material is the part's own and is never written: a
// part with no material draws its submesh's FollowMaterial.
void PopulateMeshRenderer(Components::MeshRenderer& mr,
                          const ModelRenderResources& resources,
                          uint32 submeshIndex);

// Compute the enclosing bounding sphere from the model asset's aggregate bounding box.
// Returns a default LocalBounds if the asset has no meshes.
Components::LocalBounds ComputeModelBounds(const ModelAsset& modelAsset);

// After a scene load, iterate all MeshRenderer components that have a modelAssetGuid
// but no meshGpuHandleId and resolve them by loading the model asset and registering
// GPU meshes/materials. Waits for every load: the editor's synchronous additive
// open only. Every runtime path resolves through SceneResolveService.
void ResolveModelMeshRenderers(ECS::World& world, RenderServices& rs);

// Runtime bind: hands changed MeshRenderers to `resolves` without waiting for loads.
// Null `renderServices` runs the headless CPU resolve path (skinning, morphs, LocalBounds).
void BindChangedMeshRenderers(ECS::World& world, RenderServices* renderServices, ECS::ChangeGate& gate,
                              SceneResolveService& resolves);

// True while the editor's scene-open build (SceneBuildPump) is mid-resolve. It is
// the only setter; the engine's SceneResolveService never sets it.
// BindChangedMeshRenderers, the skeleton binder and FarPlacementResults hold their changes while it is set.
bool IsSceneBuildPumpActive();

// One entity to resolve: a MeshRenderer carrying a model GUID but no GPU handle.
struct UnresolvedModelEntity
{
    ECS::EntityHandle Entity;
    GUID ModelGuid;
};

// Per-model resolve cache: a model's registered resources are reused across every
// entity that references it, so a scene of N entities over K models loads K models.
using ModelResolveCache = std::unordered_map<GUID, std::optional<ModelRenderResources>>;

// Collect the entities ResolveModelMeshRenderers would resolve.
std::vector<UnresolvedModelEntity> CollectUnresolvedModelEntities(ECS::World& world);

// Resolve a single collected entity: register (once, cached; waiting for a model
// that is not resident) the model's GPU resources and populate the entity. The
// per-item body of ResolveModelMeshRenderers.
void ResolveOneModelEntity(ECS::World& world, RenderServices& rs, ECS::EntityHandle entity,
                           const GUID& modelGuid, ModelResolveCache& cache);

// Populate `entity`'s MeshRenderer and the components the model implies
// (SkinnedMeshRenderer for a skinned submesh, MorphTargetWeights, LocalBounds,
// WorldTransform) from registered resources. Never loads. Marks the MeshRenderer
// changed only when its model or mesh handle changes. Null `renderServices` skips
// GPU lookups and derives LocalBounds from ModelAsset.
void ApplyModelRenderResources(ECS::World& world, RenderServices* renderServices, ECS::EntityHandle entity,
                               const ModelRenderResources& resources);

// The .material GUIDs that MeshRenderers draw (their own, else their model's slot material)
// and that the MaterialRegistry does not hold yet. Run it after the model pass, which
// registers the models' own materials.
std::vector<GUID> CollectStandaloneMaterialGuids(ECS::World& world, RenderServices& rs);

// Load and register one standalone .material asset. Spline recipes and editor tools
// wait here if it is not resident. The model pass handles model-derived materials.
void RegisterOneStandaloneMaterial(RenderServices& rs, const GUID& materialGuid);

// Register a standalone .material asset that has already loaded. Returns whether it
// was registered: false for a null asset (with a warning) and for a model-derived
// material, which its model registers.
bool RegisterLoadedStandaloneMaterial(RenderServices& rs, const GUID& materialGuid, Asset* asset);

// After a scene load, ensure every MaterialAsset GUID referenced by a MeshRenderer
// is registered in the runtime MaterialRegistry, waiting for each load (the editor's
// synchronous additive open only). Without this, standalone .material
// files (those not embedded in a model) would never reach the renderer until the
// user opened them in the inspector — RenderExtractionSystem skips meshes whose
// material isn't in the registry, leaving them invisible until something forced
// a registration (e.g. toggling a property).
void ResolveStandaloneMaterials(ECS::World& world, RenderServices& rs);

// Reconstruct model-backed skeleton caches, sharing a runtime across each model
// instance's meshes and animated helper nodes. Never waits: a model source that is
// not resident is requested and stays unresolved until it lands, as do missing
// instance owners; explicit procedural assignments without a model source remain
// supported in memory. Collects before mutation. Resolves the whole world once,
// looking models up in `assetManager`.
void ResolveSkinnedMeshAnimation(ECS::World& world, AssetManager& assetManager);

// Main-thread hydration before animation/extraction waves, every frame. Direct
// SceneIO loads and play-spawned components use the same path as editor document
// loads. Never waits for a model. An entity `resolves` still holds is skipped
// until the service completes it, and binds once on the first tick after; the
// editor's scene-open build holds every change until it finishes.
void BindChangedSkinnedMeshAnimation(ECS::World& world, SkeletonResolveState& state,
                                     const SceneResolveService& resolves);
void BindChangedSkinnedMeshAnimation(ECS::World& world, SkeletonResolveState& state,
                                     const SceneResolveService& resolves, AssetManager& assets);

} // namespace Engine::Renderer
} // namespace GameEngine
