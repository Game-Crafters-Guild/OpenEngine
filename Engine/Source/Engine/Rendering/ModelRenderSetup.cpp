#include "Engine/Rendering/ModelRenderSetup.h"

#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/ModelMaterialSlotTable.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Name.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MeshNameRegistry.h"
#include "Engine/Rendering/ModelMaterialState/ModelMaterialStateSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Engine/Rendering/SkeletonResolveState.h"
#include "JobSystem/TaskHandle.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{

namespace
{

ModelAsset* ValidateLoadedModelAsset(const GUID& modelGuid, Asset* asset)
{
    if (!asset)
    {
        Logger::Log::Warning("ModelRenderSetup: failed to load asset {}", modelGuid.ToString());
        return nullptr;
    }

    auto* modelAsset = dynamic_cast<ModelAsset*>(asset);
    if (!modelAsset)
    {
        Logger::Log::Warning("ModelRenderSetup: asset {} is not a ModelAsset", modelGuid.ToString());
        return nullptr;
    }
    if (!modelAsset->IsLoaded())
    {
        Logger::Log::Warning("ModelRenderSetup: model asset {} is not loaded", modelGuid.ToString());
        return nullptr;
    }
    return modelAsset;
}

// Sanity-checks a loaded model and fills `out` with modelGuid, modelAsset,
// meshHandles and the material state (no GPU registration of materials yet).
// Returns the ModelAsset* (or nullptr after a warning).
ModelAsset* ConvertLoadedModel(RenderServices& rs, const GUID& modelGuid, Asset* asset,
                               ModelRenderResources& out)
{
    ModelAsset* modelAsset = ValidateLoadedModelAsset(modelGuid, asset);
    if (!modelAsset)
        return nullptr;

    out.modelGuid = modelGuid;
    out.modelAsset = modelAsset;
    out.meshHandles = rs.GetMeshGPURegistry().RegisterModelMeshes(modelGuid, *modelAsset);
    // Built once per load: a reload of the model drops the kept state, and the next registration builds it again.
    out.materialState = rs.GetMeshGPURegistry().FindModelMaterials(modelGuid);
    if (!out.materialState)
        out.materialState = KeepModelMaterialState(rs, modelGuid, *modelAsset);
    return modelAsset;
}

// The waiting load: spline recipes and editor tools wait for a missing model here.
// SceneResolveService registers the model after its load completes.
SharedPtr<Asset> LoadModelAssetWaiting(const GUID& modelGuid)
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return {}; // pre-init / headless: nothing to load
    auto asset = assetManager->GetAsset(modelGuid);
    if (!asset)
        asset = assetManager->LoadAssetAsync(modelGuid, AssetLoadPriority::Awaited).get();
    return asset;
}

ModelAsset* LoadAndConvertResources(RenderServices& rs, const GUID& modelGuid,
                                    ModelRenderResources& out)
{
    auto asset = LoadModelAssetWaiting(modelGuid);
    return ConvertLoadedModel(rs, modelGuid, asset.get(), out);
}

// Registers every material made from the file, and the assigned slot materials that are resident.
void RegisterModelMaterials(RenderServices& rs, const ModelAsset& modelAsset, const ModelRenderResources& resources)
{
    const auto& embeddedImages = modelAsset.GetEmbeddedImages();
    MaterialSystem::ModelPrewarmBatch batch;
    for (const auto& cm : *resources.materialState->Converted)
    {
        Material* mat = rs.RegisterAndPrewarmMaterial(cm.derivedGuid, cm.document,
                                                      Rendering::MaterialKeyword::None, &batch);
        rs.Textures().ResolveEmbeddedTextures(mat, cm.document, resources.modelGuid, embeddedImages);
    }
    RegisterResidentSlotMaterials(rs, *resources.materialState);
}

// The skeleton binder's model lookup never waits. A model that is not resident
// is requested (the request joins a load already in flight) and reads as an
// unavailable source this time; the binder's residency probe runs it again once
// it lands.
ModelAsset* ResidentModelAsset(AssetManager& assetManager, const GUID& modelGuid)
{
    if (modelGuid.IsNull())
        return nullptr;

    SharedPtr<Asset> asset = assetManager.GetAssetOrRequestLoad(modelGuid).Instance;
    if (!asset)
        return nullptr;
    auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
    if (!modelAsset || !modelAsset->IsLoaded())
        return nullptr;
    return modelAsset;
}

// A MeshRenderer the resolve service has work for: a model with no GPU mesh
// yet, or a drawn material (its own, else its model's slot) not registered yet.
bool NeedsResolve(RenderServices& rs, const Components::MeshRenderer& mr)
{
    if (mr.meshGpuHandleId == 0 && !mr.modelAssetGuid.IsNull())
        return true;
    const GUID materialGuid = DrawnMaterialGuid(rs.GetMeshGPURegistry(), mr);
    return !materialGuid.IsNull() && !rs.Materials().Registry().Find(materialGuid);
}

} // anonymous namespace

// Resolve which submesh a MeshRenderer targets within its model. Explicit
// positional `meshId` wins; otherwise a non-zero `MeshNameId` selects the
// submesh whose (case-folded) name matches — this is how a scene importer that
// cannot know the positional index (its source format addresses a mesh by file id, not by index) still
// addresses one submesh of a multi-submesh model. First name match wins if a
// model has duplicate submesh names. A match interns the matched name, so the
// scene serializer can write the name even for an id that was loaded as a bare
// hash. A miss falls back to submesh 0 and logs a single diagnostic per
// (model, name), naming the wanted mesh and listing what the model offers.
uint32 ResolveSubmeshIndex(const GUID& modelGuid, const ModelAsset& model,
                           const Components::MeshRenderer& mr)
{
    const uint32 meshCount = model.GetMeshCount();

    // Explicit positional selector wins — but bounds-check it. A stale scene can
    // reference a submesh index that a re-import shrank away; returning it
    // unguarded feeds an out-of-range index straight to GetMesh. Fall back to
    // submesh 0 (still binds and renders) rather than reading past the array.
    if (mr.meshId != 0)
        return mr.meshId < meshCount ? mr.meshId : 0u;

    if (mr.MeshNameId == 0 || meshCount <= 1)
        return 0;

    // Pass 1 — exact (raw, unfolded) name-hash match. Byte-identical to pre-C1,
    // so persisted raw hashes still resolve, and two distinct submeshes that
    // differ only by a trailing _LOD<N> (e.g. "Torso" and "Torso_LOD1") resolve
    // to the RIGHT index instead of colliding on a folded hash.
    for (uint32 i = 0; i < meshCount; ++i)
    {
        if (Components::HashMeshName(model.GetMesh(i).Name) == mr.MeshNameId)
        {
            // Interning the matched name teaches the registry the string behind
            // an id that arrived as a bare `meshNameHash`, so saving the scene
            // migrates it to the `meshName` form. A no-op for the common case
            // where the id already came from a name.
            InternMeshName(model.GetMesh(i).Name);
            return i;
        }
    }

    // Pass 2 — fallback: fold a trailing _LOD<N> off each submesh name and retry,
    // so a bare base-name query ("Torso") still binds a suffixed submesh
    // ("Torso_LOD0") when no exact match caught it. A distinct base sibling would
    // have won pass 1, so a suffixed submesh can never shadow it here. (The
    // reverse — a suffixed query against a stripped base — is a C2 importer/
    // converter concern: it re-hashes names from source, so it never reaches a
    // stale hash here.)
    for (uint32 i = 0; i < meshCount; ++i)
    {
        const std::string_view folded = Components::FoldMeshLodSuffix(model.GetMesh(i).Name);
        if (Components::HashMeshName(folded) == mr.MeshNameId)
        {
            // The FOLDED spelling is the one that hashes to this id, so it is the
            // one the registry must hold for a save to round-trip.
            InternMeshName(folded);
            return i;
        }
    }

    static FlatSet<uint64_t> warned;
    constexpr uint64_t kMixPrime = 1099511628211ull;
    const uint64_t key = std::hash<GUID>{}(modelGuid) ^ (mr.MeshNameId * kMixPrime);
    if (warned.Insert(key))
    {
        std::string names;
        for (uint32 i = 0; i < meshCount; ++i)
        {
            if (i != 0)
                names += ", ";
            names += model.GetMesh(i).Name;
        }
        const std::string wanted = FindMeshName(mr.MeshNameId);
        Logger::Log::Warning(
            "ModelRenderSetup: submesh '{}' (id {}) not found in model {} (submeshes: {}); using submesh 0",
            wanted.empty() ? "<name unknown: scene stored only the hash>" : wanted,
            mr.MeshNameId, modelGuid.ToString(), names);
    }
    return 0;
}

const Rendering::MeshGPUEntry* FindRendererMeshEntry(const Rendering::MeshGPURegistry& registry,
                                                     const Components::MeshRenderer& mr)
{
    const Rendering::MeshGPUEntry* entry = nullptr;
    if (mr.meshGpuHandleId != 0u)
        entry = registry.Find(Rendering::MeshGPUHandle(mr.meshGpuHandleId));
    if (!entry && !mr.modelAssetGuid.IsNull())
        entry = registry.FindByKey(Rendering::MeshGPUKey{mr.modelAssetGuid.ToGuid(), mr.meshId});
    return entry;
}

GUID DrawnMaterialGuid(const Rendering::MeshGPURegistry& registry, const Components::MeshRenderer& mr)
{
    const Rendering::MeshGPUEntry* entry =
        mr.materialAssetGuid.IsNull() ? FindRendererMeshEntry(registry, mr) : nullptr;
    return DrawnMaterialGuid(registry, mr, entry);
}

std::vector<GUID> ResolveModelSlotMaterials(const GUID& modelGuid, const ModelAsset& model)
{
    const auto& fileMaterials = model.GetMaterials();
    std::vector<std::string> slotNames;
    slotNames.reserve(fileMaterials.size());
    for (uint32 index = 0; index < fileMaterials.size(); ++index)
        slotNames.push_back(ModelMaterialBridge::SlotName(fileMaterials[index], index));

    std::vector<ModelMaterialSlotAssignment> assignments;
    if (const AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager())
        assignments = LoadModelMaterialSlots(assetManager->GetRegistry(), model.GetPath());
    std::vector<GUID> slotMaterials =
        ResolveModelMaterialSlots(PathToNativeUtf8(model.GetPath().OnDisk().filename()), slotNames, assignments);
    for (uint32 index = 0; index < slotMaterials.size(); ++index)
    {
        if (slotMaterials[index].IsNull())
            slotMaterials[index] = ModelMaterialBridge::DeriveMaterialGuid(modelGuid, index);
    }
    return slotMaterials;
}

std::optional<ModelRenderResources> RegisterModelRenderResources(
    RenderServices& rs, const GUID& modelGuid)
{
    ModelRenderResources result{};
    ModelAsset* modelAsset = LoadAndConvertResources(rs, modelGuid, result);
    if (!modelAsset)
        return std::nullopt;
    RegisterModelMaterials(rs, *modelAsset, result);
    return result;
}

std::optional<ModelRenderResources> RegisterModelMeshesWithoutDevice(
    Rendering::MeshGPURegistry& meshRegistry, const GUID& modelGuid)
{
    auto asset = LoadModelAssetWaiting(modelGuid);
    ModelAsset* modelAsset = ValidateLoadedModelAsset(modelGuid, asset.get());
    if (!modelAsset)
        return std::nullopt;

    ModelRenderResources result{};
    result.modelGuid = modelGuid;
    result.modelAsset = modelAsset;
    result.meshHandles = meshRegistry.RegisterModelMeshes(modelGuid, *modelAsset);
    return result;
}

std::optional<ModelRenderResources> RegisterLoadedModelRenderResources(
    RenderServices& rs, const GUID& modelGuid, Asset& loadedAsset)
{
    ModelRenderResources result{};
    ModelAsset* modelAsset = ConvertLoadedModel(rs, modelGuid, &loadedAsset, result);
    if (!modelAsset)
        return std::nullopt;
    RegisterModelMaterials(rs, *modelAsset, result);
    return result;
}

JobSystem::TaskHandle ParseModelSurfacesOffThread(RenderServices& rs, const Asset& loadedAsset)
{
    const auto* modelAsset = dynamic_cast<const ModelAsset*>(&loadedAsset);
    if (!modelAsset || !modelAsset->IsLoaded())
        return {};
    // A model names at most two surfaces, so list each name once: the material system resolves the path of each.
    // The bridge sets no vertex modifier and no asset path, so the surface is all a document carries here.
    std::vector<MaterialDocument> surfaces;
    for (const ImportedMaterialData& material : modelAsset->GetMaterials())
    {
        const std::string_view surfaceShader = ModelMaterialBridge::SurfaceShaderOf(material);
        const auto named = [surfaceShader](const MaterialDocument& surface) { return surface.surfaceShader == surfaceShader; };
        if (std::none_of(surfaces.begin(), surfaces.end(), named))
            surfaces.emplace_back().surfaceShader = surfaceShader;
    }
    return rs.Materials().ParseSurfacesOffThread(surfaces, {});
}

JobSystem::TaskHandle ParseMaterialSurfacesOffThread(RenderServices& rs, const Asset& loadedAsset)
{
    const auto* materialAsset = dynamic_cast<const MaterialAsset*>(&loadedAsset);
    if (!materialAsset)
        return {};
    return rs.Materials().ParseSurfacesOffThread(std::span(&materialAsset->GetDocument(), 1), materialAsset->GetPath());
}

std::optional<ModelRenderResources> RegisterModelRenderResourcesForSubmesh(
    RenderServices& rs, const GUID& modelGuid, uint32 submeshIndex)
{
    ModelRenderResources result{};
    ModelAsset* modelAsset = LoadAndConvertResources(rs, modelGuid, result);
    if (!modelAsset)
        return std::nullopt;

    if (submeshIndex >= modelAsset->GetMeshCount())
        return result;

    const Rendering::ModelMaterialState& state = *result.materialState;
    const uint32 matIdx = modelAsset->GetMesh(submeshIndex).MaterialIndex;
    if (matIdx >= state.Converted->size())
        return result;

    const auto& cm = (*state.Converted)[matIdx];
    const GUID& slotMaterial = state.SlotMaterials[matIdx];
    if (slotMaterial != cm.derivedGuid)
    {
        if (!rs.Materials().Registry().Find(slotMaterial))
            RegisterOneStandaloneMaterial(rs, slotMaterial);
        return result;
    }
    const auto& embeddedImages = modelAsset->GetEmbeddedImages();
    Material* mat = rs.RegisterAndPrewarmMaterial(cm.derivedGuid, cm.document);
    rs.Textures().ResolveEmbeddedTextures(mat, cm.document, modelGuid, embeddedImages);

    return result;
}

void PopulateMeshRenderer(Components::MeshRenderer& mr,
                          const ModelRenderResources& resources,
                          uint32 submeshIndex)
{
    // Model asset reference (authoring-only).
    mr.modelAssetGuid.Set(resources.modelGuid);

    // Mesh GPU handle.
    if (submeshIndex < resources.meshHandles.size() && resources.meshHandles[submeshIndex].IsValid())
        mr.meshGpuHandleId = static_cast<uint64>(resources.meshHandles[submeshIndex]);
    else
        mr.meshGpuHandleId = 0;
}

Components::LocalBounds ComputeModelBounds(const ModelAsset& modelAsset)
{
    Components::LocalBounds lb{};

    if (modelAsset.GetMeshCount() == 0)
        return lb;

    float bbMin[3], bbMax[3];
    modelAsset.GetBoundingBox(bbMin, bbMax);

    lb.Box = Mathematics::BoundingBox::FromMinMax(
        {bbMin[0], bbMin[1], bbMin[2]},
        {bbMax[0], bbMax[1], bbMax[2]});

    return lb;
}

std::vector<GUID> CollectStandaloneMaterialGuids(ECS::World& world, RenderServices& rs)
{
    auto& matReg = rs.Materials().Registry();

    // Dedupe: many entities can share the same material; only register each once.
    FlatSet<GUID> seen;
    std::vector<GUID> needed;
    // Asset resolution binds handles for the scene as authored: an entity that
    // is switched off still needs its material and mesh when it comes back.
    world.Query<ECS::Read<Components::MeshRenderer>>()
        .IncludeDisabled()
        .Each([&](const Components::MeshRenderer& mr)
        {
            const GUID matGuid = DrawnMaterialGuid(rs.GetMeshGPURegistry(), mr);
            if (matGuid.IsNull())
                return;
            // Already in the runtime registry — model resolution or a prior
            // editor interaction handled it. Skip.
            if (matReg.Find(matGuid))
                return;
            if (seen.Insert(matGuid))
                needed.push_back(matGuid);
        });

    return needed;
}

bool RegisterLoadedStandaloneMaterial(RenderServices& rs, const GUID& materialGuid, Asset* asset)
{
    if (!asset)
    {
        Logger::Log::Warning("ModelRenderSetup: failed to load material asset {}", materialGuid.ToString());
        return false;
    }
    auto* matAsset = dynamic_cast<MaterialAsset*>(asset);
    if (!matAsset)
    {
        // Not a MaterialAsset — likely a model-derived material whose GUID is
        // registered in the asset registry but produced by ModelMaterialBridge,
        // not loaded as a .material file. The model resolve registers those.
        return false;
    }
    rs.RegisterAndPrewarmMaterial(materialGuid, matAsset->GetDocument());
    return true;
}

void RegisterOneStandaloneMaterial(RenderServices& rs, const GUID& materialGuid)
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return; // pre-init / headless: nothing to load
    SharedPtr<Asset> asset = assetManager->GetAsset(materialGuid);
    if (!asset)
        asset = assetManager->LoadAssetAsync(materialGuid, AssetLoadPriority::Awaited).get();
    RegisterLoadedStandaloneMaterial(rs, materialGuid, asset.get());
}

void ResolveStandaloneMaterials(ECS::World& world, RenderServices& rs)
{
    std::vector<GUID> needed = CollectStandaloneMaterialGuids(world, rs);
    if (needed.empty())
        return;

    Logger::Log::Info("ModelRenderSetup: registering {} standalone material asset(s)",
                      needed.size());

    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return;

    // Issue all loads in parallel. The JobSystem fans them out across workers so
    // the load phase is max(load_time) not sum — RegisterAndPrewarmMaterial itself
    // touches Vulkan/MaterialRegistry and must stay serial on this thread, so we
    // drain the futures in order and register each as it lands. (The runtime
    // resolve, SceneResolveService, issues them the same way but registers each
    // only once it has landed, never waiting.)
    struct PendingLoad
    {
        GUID guid;
        SharedPtr<Asset> cached;
        std::optional<AssetFuture> future;
    };
    std::vector<PendingLoad> pending;
    pending.reserve(needed.size());
    for (const GUID& matGuid : needed)
    {
        PendingLoad p{matGuid, assetManager->GetAsset(matGuid), std::nullopt};
        if (!p.cached)
            p.future.emplace(assetManager->LoadAssetAsync(matGuid, AssetLoadPriority::Awaited));
        pending.push_back(std::move(p));
    }

    for (auto& p : pending)
    {
        SharedPtr<Asset> asset = p.cached ? p.cached : (p.future ? p.future->get() : nullptr);
        RegisterLoadedStandaloneMaterial(rs, p.guid, asset.get());
    }
}

std::vector<UnresolvedModelEntity> CollectUnresolvedModelEntities(ECS::World& world)
{
    std::vector<UnresolvedModelEntity> pending;
    world.Query<ECS::Read<Components::MeshRenderer>>()
        .IncludeDisabled()
        .Each([&](ECS::EntityHandle e, const Components::MeshRenderer& mr)
        {
            if (mr.meshGpuHandleId != 0)
                return;
            if (mr.modelAssetGuid.IsNull())
                return;
            pending.push_back({e, mr.modelAssetGuid.ToGuid()});
        });
    return pending;
}

void ResolveOneModelEntity(ECS::World& world, RenderServices& rs, ECS::EntityHandle entity,
                           const GUID& modelGuid, ModelResolveCache& cache)
{
    auto it = cache.find(modelGuid);
    if (it == cache.end())
        it = cache.emplace(modelGuid, RegisterModelRenderResources(rs, modelGuid)).first;

    if (it->second)
        ApplyModelRenderResources(world, &rs, entity, *it->second);
}

void ApplyModelRenderResources(ECS::World& world, RenderServices* rs, ECS::EntityHandle entity,
                               const ModelRenderResources& resources)
{
    const GUID& modelGuid = resources.modelGuid;

    auto* mr = world.GetComponent<Components::MeshRenderer>(entity);
    if (!mr)
        return;

    Components::MeshRenderer updated = *mr;
    uint32 submeshIndex = ResolveSubmeshIndex(modelGuid, *resources.modelAsset, updated);
    PopulateMeshRenderer(updated, resources, submeshIndex);
    // Mark only a changed binding: a model with no mesh stays unbound, and a mark each frame would send it back to
    // the changed-renderer bind walk each frame. PopulateMeshRenderer writes these two fields only.
    world.WriteAndMarkIfDifferent(entity, &Components::MeshRenderer::modelAssetGuid, updated.modelAssetGuid);
    world.WriteAndMarkIfDifferent(entity, &Components::MeshRenderer::meshGpuHandleId, updated.meshGpuHandleId);

    // A scene-authored SKINNED model must also gain its SkinnedMeshRenderer
    // — the editor's ModelEntityFactory adds it at instantiation, but scene
    // files author only the MeshRenderer. Without it the model renders
    // statically in bind pose: the skeleton binder finds nothing to create
    // SkeletonRef/AnimatorRef on, and BootstrapSceneAnimators silently
    // no-ops.
    if (submeshIndex < resources.modelAsset->GetMeshCount()
        && resources.modelAsset->GetMesh(submeshIndex).IsSkinned()
        && !world.GetComponent<Components::SkinnedMeshRenderer>(entity))
    {
        Components::SkinnedMeshRenderer smr{};
        smr.meshId = 0;
        smr.skeletonId = resources.modelAsset->GetSkeletonId();
        smr.castShadows = updated.shadowCasting != Components::ShadowCasting::Off;
        smr.receiveShadows = updated.receiveShadows;
        world.AddComponentImmediate(entity, smr);
    }

    if (submeshIndex < resources.modelAsset->GetMeshCount()
        && resources.modelAsset->GetMesh(submeshIndex).HasMorphTargets()
        && !world.GetComponent<Components::MorphTargetWeights>(entity))
    {
        const Mesh& mesh = resources.modelAsset->GetMesh(submeshIndex);
        Components::MorphTargetWeights morph{};
        morph.weightCount = std::min<uint32>(
            static_cast<uint32>(mesh.MorphTargets.size()),
            Components::MorphTargetWeights::kMaxWeights);
        for (uint32 wi = 0; wi < morph.weightCount && wi < mesh.MorphTargetDefaultWeights.size(); ++wi)
            morph.weights[wi] = mesh.MorphTargetDefaultWeights[wi];
        morph.sourceMeshId = submeshIndex;
        morph.sourceMeshGpuHandleId = updated.meshGpuHandleId;
        resources.modelGuid.WriteBytes(morph.sourceModelGuid);
        world.AddComponentImmediate(entity, morph);
    }

    // Ensure LocalBounds is present for culling.
    if (!world.GetComponent<Components::LocalBounds>(entity))
    {
        // Use per-submesh bounds from the GPU registry when available.
        const auto* gpuEntry = (rs != nullptr && submeshIndex < resources.meshHandles.size())
            ? rs->GetMeshGPURegistry().Find(resources.meshHandles[submeshIndex])
            : nullptr;
        if (gpuEntry)
        {
            Components::LocalBounds lb{};
            lb.Box = gpuEntry->bounds;
            world.AddComponentImmediate(entity, lb);
        }
        else
        {
            world.AddComponentImmediate(entity, ComputeModelBounds(*resources.modelAsset));
        }
    }

    // Ensure WorldTransform exists (required by RenderExtractionSystem).
    if (!world.GetComponent<Components::WorldTransform>(entity))
    {
        Components::WorldTransform wt{};
        world.AddComponentImmediate(entity, wt);
    }
}

void ResolveModelMeshRenderers(ECS::World& world, RenderServices& rs)
{
    std::vector<UnresolvedModelEntity> pending = CollectUnresolvedModelEntities(world);
    if (pending.empty())
        return;

    Logger::Log::Info("ModelRenderSetup: resolving {} model mesh renderer(s)", pending.size());

    ModelResolveCache cache;
    for (const auto& u : pending)
        ResolveOneModelEntity(world, rs, u.Entity, u.ModelGuid, cache);
}

void BindChangedMeshRenderers(ECS::World& world, RenderServices* rs, ECS::ChangeGate& gate,
                              SceneResolveService& resolves)
{
    // The service's loads run on workers; what it binds now (a registered
    // model) and its later steps register on this thread.
    if (rs != nullptr)
    {
        assert(rs->Materials().IsOwnerThread()
               && "BindChangedMeshRenderers is owner-thread only");
    }

    // The editor's scene-open build owns first bind while it runs. Leave the
    // gate where it is: the first call after the build walks the changes made
    // meanwhile and hands over whatever the build did not resolve, so a spawn
    // made during the build is never dropped.
    if (IsSceneBuildPumpActive())
        return;

    if (rs == nullptr)
        resolves.PruneHeadlessResolved(world);

    const uint64 entryVersion = world.GetGlobalSystemVersion();
    // First call after process start: the gate is at version 0, so this walks
    // every MeshRenderer and a spawn made before the first tick is found too.
    // Collect first: the service binds a registered model's entity in Enqueue,
    // and that write would invalidate the walk.
    std::vector<ECS::EntityHandle> unresolved;
    auto q = world.Query<ECS::Read<Components::MeshRenderer>>();
    q.IncludeDisabled();
    q.Changed<Components::MeshRenderer>(gate);
    q.Each([rs, &world, &resolves, &unresolved](ECS::EntityHandle entity, const Components::MeshRenderer& mr)
    {
        if (rs == nullptr && mr.modelAssetGuid.IsNull())
        {
            resolves.ClearHeadlessResolved(world, entity);
            return;
        }
        const bool needs = rs != nullptr
            ? NeedsResolve(*rs, mr)
            : (mr.meshGpuHandleId == 0 && !mr.modelAssetGuid.IsNull() && !resolves.IsHeadlessResolved(world, entity, mr));
        // A held entity is handed over for each change: the ray index can hold a box of the model that it named.
        if (needs || resolves.IsResolving(world, entity))
            unresolved.push_back(entity);
    });
    for (ECS::EntityHandle entity : unresolved)
        resolves.Enqueue(world, rs, entity);
    gate.LastRunVersion = entryVersion;
}

namespace
{
// A temporary construction reference. Each published SkeletonRef acquires its
// own reference before installation; failed ECS/map allocations release here.
struct RuntimeReference
{
    uint32 Id = 0;
    explicit RuntimeReference(uint32 id) : Id(id) {}
    ~RuntimeReference() { if (Id) SkeletonStore::Instance().ReleaseRuntime(Id); }
    RuntimeReference(const RuntimeReference&) = delete;
    RuntimeReference& operator=(const RuntimeReference&) = delete;
    RuntimeReference(RuntimeReference&& other) noexcept : Id(std::exchange(other.Id, 0)) {}
};

struct ModelInstanceKey
{
    ECS::EntityHandle Owner;
    GUID Model;
    bool operator==(const ModelInstanceKey&) const = default;
};
struct ModelInstanceHash
{
    size_t operator()(const ModelInstanceKey& key) const
    {
        return static_cast<size_t>(
            Hashing::HashCombine(std::hash<GUID>{}(key.Model), ECS::EntityHandleHash{}(key.Owner)));
    }
};

uint32 LoadedSkeletonId(const Asset* asset)
{
    const auto* model = dynamic_cast<const ModelAsset*>(asset);
    return model && model->IsLoaded() && SkeletonStore::Instance().Get(model->GetSkeletonId())
        ? model->GetSkeletonId() : 0;
}

// A SkeletonRef that names neither a model source nor a skeleton has nothing
// to rebuild a rig from; say so once per entity rather than animating nothing.
void ReportSourcelessSkeletonRef(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = world.GetComponent<Components::Name>(entity);
    Logger::Log::Error(
        "SkeletonRef on '{}' (entity {}) names no model source and no skeleton, so no rig can be "
        "rebuilt for it: re-spawn the model from its asset, or set SkeletonRef.sourceModelGuid and "
        "instanceOwner on the node (procedural rigs assign skeletonId in memory).",
        name ? name->View() : std::string_view(), entity.ToString());
}

// The root of a model instance owns its SkeletonRef, names its model and draws nothing. It is no producer of the
// pose, so it takes no AnimatorRef: a second producer entity on one runtime plays a clip a second time.
bool IsModelInstanceRoot(const ECS::World& world, ECS::EntityHandle entity, const Components::SkeletonRef& ref)
{
    return ref.ownerMode == Components::SkeletonInstanceOwner::Self && !ref.sourceModelGuid.IsNull() &&
           !world.GetComponent<Components::MeshRenderer>(entity) &&
           !world.GetComponent<Components::SkinnedMeshRenderer>(entity);
}

// What one model instance needs: the kind of its runtime, and whether it needs one now. A Skin instance always needs
// its runtime. A Pose instance needs one only while an Animator drives it or one of its entities holds a clip.
struct InstancePlan
{
    SkeletonRuntimeKind Kind = SkeletonRuntimeKind::Pose;
    bool ClipHeld = false;
    bool NeedsRuntime = false;
};

// An Animator on the instance root, or on an ancestor whose pose subtree reaches the root first: the walk stops at a
// BoneSocket entity (CollectPoseSubtree leaves its subtree out) and at another model's SkeletonRef.
bool AnAnimatorDrivesTheInstance(const ECS::World& world, ECS::EntityHandle root)
{
    ECS::EntityHandle current = root;
    for (size_t depth = 0; depth < Components::kMaxHierarchyDepth && current.IsValid() && world.IsValid(current);
         ++depth)
    {
        if (world.GetComponent<Components::Animator>(current))
            return true;
        const bool stops = world.GetComponent<Components::BoneSocket>(current) ||
                           (current != root && world.GetComponent<Components::SkeletonRef>(current));
        if (stops)
            return false;
        const auto* parent = world.GetComponent<Components::Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return false;
}

// Whether `resolves` still holds `entity`, or the instance owner `ref` names
// for a helper; `ref` is null for a SkinnedMeshRenderer with no SkeletonRef.
// No service holds nothing.
bool IsHeldByResolveService(const SceneResolveService* resolves, const ECS::World& world,
                            ECS::EntityHandle entity, const Components::SkeletonRef* ref)
{
    if (!resolves)
        return false;
    if (resolves->IsResolving(world, entity))
        return true;
    return ref && ref->ownerMode == Components::SkeletonInstanceOwner::Entity
        && resolves->IsResolving(world, ref->instanceOwner);
}

// `reported` is the owner's once-per-entity record for sourceless refs; null
// reports every call (one-shot hosts). `resolves`, when given, is the resolve
// service whose held entities are not bound yet: an entity the service still
// holds, and a helper whose instance owner it holds, is skipped (not bound to a
// placeholder); the service's MeshRenderer write when it completes the entity
// is the change that brings it back. Model lookups never wait.
void ResolveSkeletons(ECS::World& world, AssetManager* assetManager,
                      std::vector<SkeletonResolveState::ModelState>* observations = nullptr,
                      std::vector<ECS::EntityHandle>* reported = nullptr,
                      const SceneResolveService* resolves = nullptr)
{
    using Components::AnimatorRef;
    using Components::MeshRenderer;
    using Components::SkeletonRef;
    using Components::SkinnedMeshRenderer;
    using Components::SkeletonInstanceOwner;

    auto& skStore = SkeletonStore::Instance();
    struct Pending
    {
        ECS::EntityHandle Entity;
        SkeletonRef Previous, Updated;
        bool HadRef = false;
        uint32 SkeletonId = 0;
        SkeletonRuntimeSource Source;
    };
    std::vector<ECS::EntityHandle> entities;
    world.Query<ECS::Read<SkeletonRef>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const SkeletonRef& ref)
        {
            if (!IsHeldByResolveService(resolves, world, entity, &ref)) entities.push_back(entity);
        });
    world.Query<ECS::Read<SkinnedMeshRenderer>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const SkinnedMeshRenderer&)
        {
            if (!world.GetComponent<SkeletonRef>(entity) && !IsHeldByResolveService(resolves, world, entity, nullptr))
                entities.push_back(entity);
        });

    std::vector<Pending> pending;
    pending.reserve(entities.size());
    FlatMap<GUID, uint32> models;
    FastHashMap<ModelInstanceKey, RuntimeReference, ModelInstanceHash> instances;

    for (auto entity : entities)
    {
        Pending item{};
        item.Entity = entity;
        if (const auto* ref = world.GetComponent<SkeletonRef>(entity))
        {
            item.HadRef = true;
            item.Previous = item.Updated = *ref;
        }
        auto& ref = item.Updated;
        // A model assignment selects that mesh's rig as well. Helpers have no
        // MeshRenderer and therefore require their own durable model source.
        if (const auto* mesh = world.GetComponent<MeshRenderer>(entity))
            if (!mesh->modelAssetGuid.IsNull())
                ref.sourceModelGuid = mesh->modelAssetGuid;

        if (!ref.sourceModelGuid.IsNull())
        {
            const auto owner = ref.ownerMode == SkeletonInstanceOwner::Self ? entity : ref.instanceOwner;
            item.Source = {ref.sourceModelGuid.ToGuid(), owner, world.GetWorldId(), world.GetLifecycleResetGeneration()};
            if ((ref.ownerMode == SkeletonInstanceOwner::Self || ref.ownerMode == SkeletonInstanceOwner::Entity)
                && world.IsValid(owner))
            {
                uint32* skeleton = models.Find(item.Source.ModelGuid);
                if (!skeleton)
                {
                    const uint32 loaded = assetManager
                        ? LoadedSkeletonId(ResidentModelAsset(*assetManager, item.Source.ModelGuid)) : 0u;
                    skeleton = &models.InsertOrAssign(item.Source.ModelGuid, loaded);
                }
                item.SkeletonId = *skeleton;
            }
        }
        else
        {
            // Explicit procedural rigs have no durable model source. Preserve
            // their existing in-memory assignment rather than inventing one.
            const auto* mesh = world.GetComponent<SkinnedMeshRenderer>(entity);
            const uint32 id = mesh ? mesh->skeletonId : ref.skeletonId;
            if (skStore.Get(id)) item.SkeletonId = id;
        }
        if (!item.HadRef && ref.sourceModelGuid.IsNull() && !item.SkeletonId)
            continue;
        pending.push_back(item);
    }

    // The kind and the need of each instance, from all of its entities, before its first runtime is created: an entity
    // listed before the instance's skinned mesh gets the same runtime.
    FastHashMap<ModelInstanceKey, InstancePlan, ModelInstanceHash> plans;
    for (const auto& item : pending)
    {
        if (!item.SkeletonId || item.Updated.sourceModelGuid.IsNull())
            continue;
        InstancePlan& plan = plans[ModelInstanceKey{item.Source.InstanceOwner, item.Source.ModelGuid}];
        if (world.GetComponent<SkinnedMeshRenderer>(item.Entity))
            plan.Kind = SkeletonRuntimeKind::Skin;
        if (const auto* animator = world.GetComponent<AnimatorRef>(item.Entity); animator && animator->ClipIndex != 0)
            plan.ClipHeld = true;
    }
    for (auto& [key, plan] : plans)
        plan.NeedsRuntime = plan.Kind == SkeletonRuntimeKind::Skin || plan.ClipHeld ||
                            AnAnimatorDrivesTheInstance(world, key.Owner);

    // Prefer an already owned runtime of the right kind in the same exact instance. A stale cache cannot join another
    // world's or reset's allocation.
    for (const auto& item : pending)
    {
        const auto& ref = item.Updated;
        if (!item.SkeletonId || ref.sourceModelGuid.IsNull())
            continue;
        const ModelInstanceKey key{item.Source.InstanceOwner, item.Source.ModelGuid};
        const InstancePlan& plan = plans[key];
        const auto* runtime = skStore.GetRuntime(ref.runtimeId);
        if (plan.NeedsRuntime && ref.runtimeGeneration
            && ref.runtimeGeneration == skStore.GetRuntimeGeneration(ref.runtimeId)
            && runtime && runtime->Source == item.Source
            && skStore.GetRuntimeSkeletonId(ref.runtimeId) == item.SkeletonId
            && skStore.GetRuntimeKind(ref.runtimeId) == plan.Kind)
        {
            if (!instances.contains(key) && skStore.RetainRuntime(ref.runtimeId))
                instances.emplace(key, RuntimeReference(ref.runtimeId));
        }
    }

    // Allocate observation storage before component publication. Commit it only
    // after the resolver succeeds, so exceptions leave the owner's gates armed.
    std::vector<SkeletonResolveState::ModelState> observedModels;
    if (observations)
    {
        observedModels.reserve(models.Size());
        for (const auto& [guid, skeleton] : models) observedModels.push_back({guid, skeleton});
    }

    std::vector<ECS::EntityHandle> sourceless;
    for (auto& item : pending)
    {
        auto& ref = item.Updated;
        RuntimeReference procedural(0);
        uint32 runtimeId = 0;
        if (item.SkeletonId)
        {
            if (!ref.sourceModelGuid.IsNull())
            {
                const ModelInstanceKey key{item.Source.InstanceOwner, item.Source.ModelGuid};
                const InstancePlan& plan = plans[key];
                auto found = instances.find(key);
                if (found == instances.end() && plan.NeedsRuntime)
                {
                    RuntimeReference created(skStore.CreateRuntime(item.SkeletonId, plan.Kind));
                    if (auto* runtime = skStore.GetRuntime(created.Id)) runtime->Source = item.Source;
                    found = instances.emplace(key, std::move(created)).first;
                }
                runtimeId = found != instances.end() ? found->second.Id : 0u;
            }
            else
            {
                // A procedural rig has no instance: it keeps a runtime, a Skin one when it draws a skinned mesh.
                const SkeletonRuntimeKind kind = world.GetComponent<SkinnedMeshRenderer>(item.Entity)
                                                     ? SkeletonRuntimeKind::Skin
                                                     : SkeletonRuntimeKind::Pose;
                const bool generationMatches = ref.runtimeGeneration == 0
                    || ref.runtimeGeneration == skStore.GetRuntimeGeneration(ref.runtimeId);
                const auto* current = skStore.GetRuntime(ref.runtimeId);
                if (generationMatches && current && current->Source.ModelGuid.IsNull()
                    && skStore.GetRuntimeSkeletonId(ref.runtimeId) == item.SkeletonId
                    && skStore.GetRuntimeKind(ref.runtimeId) == kind)
                    runtimeId = ref.runtimeId;
                else
                    runtimeId = procedural.Id = skStore.CreateRuntime(item.SkeletonId, kind);
            }
        }
        ref.skeletonId = item.SkeletonId;
        ref.runtimeId = runtimeId;
        ref.runtimeGeneration = skStore.GetRuntimeGeneration(runtimeId);

        if (ref.sourceModelGuid.IsNull() && !item.SkeletonId)
        {
            sourceless.push_back(item.Entity);
            if (!reported || std::find(reported->begin(), reported->end(), item.Entity) == reported->end())
                ReportSourcelessSkeletonRef(world, item.Entity);
        }

        const auto& old = item.Previous;
        const bool sameReference = runtimeId != 0 && runtimeId == old.runtimeId
            && (old.runtimeGeneration == ref.runtimeGeneration
                || (old.runtimeGeneration == 0 && old.sourceModelGuid.IsNull()));
        const bool changed = !item.HadRef || old.skeletonId != ref.skeletonId
            || old.runtimeId != ref.runtimeId || old.runtimeGeneration != ref.runtimeGeneration
            || old.sourceModelGuid != ref.sourceModelGuid;
        if (changed)
        {
            if (!item.HadRef)
            {
                // Structural hooks run before this component owns a runtime.
                // If an OnAdd hook throws, the remaining source-only component
                // is safe to remove or resolve again; construction refs unwind.
                auto unresolved = ref;
                unresolved.skeletonId = 0;
                unresolved.runtimeId = 0;
                unresolved.runtimeGeneration = 0;
                world.AddComponentImmediate(item.Entity, unresolved);
            }
            auto* writable = world.GetComponentForWrite<SkeletonRef>(item.Entity);
            if (!writable) continue;
            // Derived caches use the existing direct-write grant (column/dirty
            // stamps), not value hooks. No fallible work follows acquisition.
            RuntimeReference acquired(0);
            if (runtimeId && !sameReference)
            {
                if (!skStore.RetainRuntime(runtimeId)) continue;
                acquired.Id = runtimeId;
            }
            *writable = ref;
            acquired.Id = 0; // published component owns this reference
            if (!sameReference)
            {
                auto replaced = old;
                ReleaseSkeletonRuntime(replaced);
            }
        }

        if (const auto* mesh = world.GetComponent<SkinnedMeshRenderer>(item.Entity))
        {
            if (mesh->skeletonId != item.SkeletonId)
            {
                auto updated = *mesh;
                updated.skeletonId = item.SkeletonId;
                world.AddComponentImmediate(item.Entity, updated);
            }
        }
        if (runtimeId && !world.GetComponent<AnimatorRef>(item.Entity) && !IsModelInstanceRoot(world, item.Entity, ref))
        {
            AnimatorRef animator{};
            animator.Flags = AnimatorRef::kFlag_Loop;
            world.AddComponentImmediate(item.Entity, animator);
        }
    }
    if (observations) observations->swap(observedModels);
    if (reported) reported->swap(sourceless);
}

// True when an Animator joined or left an entity since the last pass. The animation systems write the Animator column
// each frame, so the add and remove windows name the change. A missed window counts as a change. A world that records
// no Animator windows shows the change in the count of Animator rows at a structural change only.
bool AnAnimatorJoinedOrLeft(ECS::World& world, SkeletonResolveState& state, bool structuralChange)
{
    const ECS::ComponentTypeId animatorType = ECS::GetComponentTypeId<Components::Animator>();
    const bool missedWindow =
        state.AnimatorWindows.ConsumeAndCheckMissed(world.GetWorldId(), world.GetLifecycleSwapGeneration());
    if (world.IsLifecycleEventsEnabledFor(animatorType))
        return missedWindow || !world.GetAdded(animatorType).empty() || !world.GetRemoved(animatorType).empty();
    if (!structuralChange)
        return false;
    const size_t animators = world.Query<ECS::Read<Components::Animator>>().IncludeDisabled().Count();
    const bool countChanged = animators != state.AnimatorCount;
    state.AnimatorCount = animators;
    return countChanged;
}

void BindChangedSkeletons(ECS::World& world, SkeletonResolveState& state, const SceneResolveService& resolves,
                          AssetManager* assets)
{
    // Do not consume these changes while the editor's scene-open build is
    // still adding model prerequisites: the first tick after it must see the
    // complete instance. (The engine's resolve service never sets this flag;
    // its held entities are skipped one by one in ResolveSkeletons.)
    if (IsSceneBuildPumpActive()) return;
    if (state.WorldId != world.GetWorldId() || state.WorldGeneration != world.GetLifecycleResetGeneration())
    {
        state = {};
        state.WorldId = world.GetWorldId();
        state.WorldGeneration = world.GetLifecycleResetGeneration();
    }
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const auto structuralVersion = world.GetStructuralChangeVersion();
    bool changed = false;
    // The service let go of a skinned entity without writing its MeshRenderer
    // (its model missed, or another owner resolved it): an entity skipped
    // while held gets no other change to bring it back.
    if (state.ResolveHandBacks != resolves.HandBackGeneration())
        changed = true;
    // An animation system asked for a runtime that a clip needs, or reported a Pose runtime that plays no clip.
    const uint64 demandRequests = SkeletonStore::Instance().GetRuntimeDemandRequests();
    if (state.RuntimeDemandRequests != demandRequests)
        changed = true;
    if (assets)
        for (const auto& model : state.Models)
            if (LoadedSkeletonId(assets->GetAsset(model.ModelGuid).get()) != model.SkeletonId)
            {
                changed = true;
                break;
            }
    if (state.StructuralVersion != structuralVersion)
    {
        // Removing a container need not write any surviving child's columns.
        // Probe liveness on structural changes without loading any model assets.
        world.Query<ECS::Read<Components::SkeletonRef>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle, const Components::SkeletonRef& ref)
            {
                if (ref.runtimeId && ref.ownerMode == Components::SkeletonInstanceOwner::Entity
                    && !world.IsValid(ref.instanceOwner)) changed = true;
            });
    }
    if (AnAnimatorJoinedOrLeft(world, state, state.StructuralVersion != structuralVersion))
        changed = true;
    auto skeletons = world.Query<ECS::Read<Components::SkeletonRef>>();
    skeletons.IncludeDisabled();
    if (skeletons.ColumnChangedSince<Components::SkeletonRef>(state.Skeletons)) changed = true;
    auto skinned = world.Query<ECS::Read<Components::SkinnedMeshRenderer>>();
    skinned.IncludeDisabled();
    if (skinned.ColumnChangedSince<Components::SkinnedMeshRenderer>(state.SkinnedMeshes)) changed = true;
    auto meshes = world.Query<ECS::Read<Components::MeshRenderer>>();
    meshes.IncludeDisabled();
    meshes.Changed<Components::MeshRenderer>(state.ModelMeshes);
    meshes.Each([&](ECS::EntityHandle entity, const Components::MeshRenderer&)
    {
        if (world.GetComponent<Components::SkeletonRef>(entity) || world.GetComponent<Components::SkinnedMeshRenderer>(entity))
            changed = true;
    });
    if (changed) ResolveSkeletons(world, assets, &state.Models, &state.ReportedSourceless, &resolves);
    state.ResolveHandBacks = resolves.HandBackGeneration();
    state.RuntimeDemandRequests = demandRequests;
    state.Skeletons.LastRunVersion = entryVersion;
    state.SkinnedMeshes.LastRunVersion = entryVersion;
    state.ModelMeshes.LastRunVersion = entryVersion;
    state.StructuralVersion = structuralVersion;
}
} // namespace

void ResolveSkinnedMeshAnimation(ECS::World& world, AssetManager& assetManager)
{
    ResolveSkeletons(world, &assetManager);
}

void BindChangedSkinnedMeshAnimation(ECS::World& world, SkeletonResolveState& state,
                                     const SceneResolveService& resolves)
{
    BindChangedSkeletons(world, state, resolves, EngineCore::GetInstance().TryGetAssetManager());
}

void BindChangedSkinnedMeshAnimation(ECS::World& world, SkeletonResolveState& state,
                                     const SceneResolveService& resolves, AssetManager& assets)
{
    BindChangedSkeletons(world, state, resolves, &assets);
}

} // namespace Engine::Renderer
} // namespace GameEngine
