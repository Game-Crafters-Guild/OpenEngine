#include "Engine/Rendering/SceneResolveService.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "Types/PathUtils.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "MeshBoundsRecords.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "Scene/SceneTlas.h"
#include "SceneDrawWarm.h"
#include "SceneResolveOrder.h"
#include "JobSystem/TaskHandle.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Engine::Renderer
{

// One model and the entities held for it. Erased once its entities are
// consumed; the registration outlives it in m_Kept.
struct SceneResolveService::ModelWork
{
    // The load in flight; null once it has landed, and for a model that was
    // resident when the first entity named it.
    std::unique_ptr<AssetFuture> Load;
    // The landed asset, held while entities wait for it: the asset stays
    // resident until the entities that waited for it are bound.
    SharedPtr<Asset> LandedAsset;
    // The job that parses the surfaces of the landed model's materials; invalid
    // when no job runs. The model waits until the job is done, whether it completed or failed.
    JobSystem::TaskHandle SurfaceParse;
    bool Missed = false;
    bool IsInLine = false; // in m_ModelsInLine
    // Held entities from Next on, the most urgent first. A record is live while m_Held still names
    // this model for its entity; a record left behind by a move to another
    // model, a drop or a sweep is skipped when reached.
    std::vector<WaitingEntity> Entities;
    std::size_t Next = 0;
    // The recorded boxes of the model's meshes, none when it has no record. Every entity before NextBounds was offered
    // its box. BoundsRead turns true when the record was looked up.
    std::vector<RecordedMeshBounds> MeshBounds;
    std::size_t NextBounds = 0;
    bool BoundsRead = false;
    bool IsInBoundsQueue = false; // in m_ModelsWithBoundsToGive

    // A model with no entity left comes first, so that the next bind lets go of its asset.
    float32 NextUrgency() const { return Next < Entities.size() ? Entities[Next].Urgency : kSpawnedUrgency; }
    void AddEntity(ECS::EntityHandle entity, float32 urgency);
};

// The entity goes after those that are as urgent. The records from Next on are in order at any time.
void SceneResolveService::ModelWork::AddEntity(ECS::EntityHandle entity, float32 urgency)
{
    const auto place = std::ranges::upper_bound(Entities.begin() + static_cast<std::ptrdiff_t>(Next), Entities.end(),
                                                urgency, std::ranges::greater{}, &WaitingEntity::Urgency);
    NextBounds = std::min(NextBounds, static_cast<std::size_t>(place - Entities.begin()));
    Entities.insert(place, WaitingEntity{.Entity = entity, .Urgency = urgency});
}

// One standalone material requested and not registered yet.
struct SceneResolveService::MaterialWork
{
    std::unique_ptr<AssetFuture> Load;
    SharedPtr<Asset> LandedAsset;
    // The job that parses the surfaces of the landed material; invalid when no job
    // runs. The material waits until the job is done, whether it completed or failed.
    JobSystem::TaskHandle SurfaceParse;
    std::vector<SceneResolveBatch> Batches;
};

// A model registration kept for later spawns. The asset is referenced weakly:
// the asset manager decides residency, and a kept registration whose asset has
// left memory is stale.
struct SceneResolveService::KeptModel
{
    std::weak_ptr<Asset> Source;
    ModelRenderResources Resources;
    // The check window (SceneResolveService::m_Steps) in which the
    // registration was last found current.
    uint64 CheckedAtStep = 0;
    bool Headless = false;
};

namespace
{

// Held-entity buckets the sweep for destroyed entities visits per step: a
// bounded cost on every frame that changes the world structurally while
// entities are held, whatever the size of a held scene.
constexpr std::size_t kSweepBucketsPerStep = 1024;

// Entities bound with nothing to draw that the record holds before its first compaction.
constexpr std::size_t kNothingToDrawReserve = 64;

// Models that are awaited at once although nobody sees them well, or before anybody knows which ones are visible. An
// awaited file that the game needs meanwhile waits behind at most as many of them, and a new order still changes the
// place of the rest.
constexpr std::size_t kAwaitedModels = 64;

AssetManager* RuntimeAssets()
{
    return EngineCore::GetInstance().TryGetAssetManager();
}

// The asset's path for a log line, or a note that the registry has no record of it.
std::string AssetPathForLog(const GUID& assetGuid)
{
    AssetMetadata metadata{};
    if (AssetManager* assets = RuntimeAssets(); assets && assets->GetRegistry().TryGetAssetMetadata(assetGuid, metadata))
        return PathToUtf8(metadata.Path);
    return "no registry record";
}

bool IsMaterialRegistered(RenderServices& renderServices, const GUID& materialGuid)
{
    return renderServices.Materials().Registry().Find(materialGuid) != nullptr;
}

bool CarriesSkeletonBinding(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<Components::SkeletonRef>(entity) != nullptr
        || world.GetComponent<Components::SkinnedMeshRenderer>(entity) != nullptr;
}

bool NamesUnboundModel(const Components::MeshRenderer& meshRenderer)
{
    return meshRenderer.meshGpuHandleId == 0 && !meshRenderer.modelAssetGuid.IsNull();
}

// A built-in shape is no model file. Without render services it binds no mesh, so it has nothing to wait for.
bool NeedsModel(const RenderServices* renderServices, const Components::MeshRenderer& meshRenderer)
{
    return NamesUnboundModel(meshRenderer)
        && (renderServices != nullptr || !PrimitiveGenerator::IsPrimitive(meshRenderer.modelAssetGuid.ToGuid()));
}

// True while `entity` exists and its MeshRenderer still names `modelGuid` with no mesh bound.
bool StillDrawsNothing(const ECS::World& world, ECS::EntityHandle entity, const GUID& modelGuid)
{
    const auto* meshRenderer = world.IsValid(entity) ? world.GetComponent<Components::MeshRenderer>(entity) : nullptr;
    return meshRenderer && NamesUnboundModel(*meshRenderer) && meshRenderer->modelAssetGuid.ToGuid() == modelGuid;
}

bool MeshHandlesResolve(RenderServices& renderServices, const ModelRenderResources& resources)
{
    if (resources.meshHandles.empty() && resources.modelAsset && resources.modelAsset->GetMeshCount() > 0)
        return false;
    const MeshGPURegistry& meshes = renderServices.GetMeshGPURegistry();
    return std::all_of(resources.meshHandles.begin(), resources.meshHandles.end(),
                       [&](Rendering::MeshGPUHandle handle) { return meshes.Find(handle) != nullptr; });
}

// A kept registration is current while the asset manager still holds the asset
// it was made from and (when GPU-backed) its mesh handles resolve. An unload is
// seen here before its invalidation reaches EvictModels (the manager drops the asset first).
bool IsKeptCurrent(RenderServices* renderServices, const GUID& modelGuid, const SharedPtr<Asset>& source,
                   const ModelRenderResources& resources)
{
    AssetManager* assets = RuntimeAssets();
    if (!assets || assets->GetAsset(modelGuid) != source)
        return false;
    return renderServices == nullptr || MeshHandlesResolve(*renderServices, resources);
}

// A landed future never blocks: wait_for(0) has said it is ready.
bool HasLanded(AssetFuture& load)
{
    return !load.Valid() || load.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
}

SharedPtr<Asset> TakeLanded(AssetFuture& load, const GUID& assetGuid)
{
    if (load.Valid())
        return load.get();
    AssetManager* assets = RuntimeAssets();
    return assets ? assets->GetAsset(assetGuid) : nullptr;
}

// Takes each GUID whose surface job is done, or whose work is gone, out of `preparing`; `onReady` gets the first kind.
template <typename Works, typename OnReady>
void TakeParsed(std::vector<GUID>& preparing, Works& works, const OnReady& onReady)
{
    for (std::size_t index = 0; index < preparing.size();)
    {
        const GUID guid = preparing[index];
        auto found = works.find(guid);
        if (found != works.end() && !found->second->SurfaceParse.IsDone())
        {
            ++index;
            continue;
        }
        preparing[index] = preparing.back();
        preparing.pop_back();
        if (found == works.end())
            continue;
        found->second->SurfaceParse = JobSystem::TaskHandle{};
        onReady(guid);
    }
}

// Waits for the surface job of the first work of `preparing` that runs one. False when none runs.
template <typename Works>
bool WaitForOneSurfaceJob(const std::vector<GUID>& preparing, const Works& works)
{
    for (const GUID& guid : preparing)
    {
        auto found = works.find(guid);
        if (found != works.end() && found->second->SurfaceParse.IsValid())
        {
            found->second->SurfaceParse.Wait();
            return true;
        }
    }
    return false;
}

// Restores the re-entrancy guard however the step ends: registration runs ECS
// hooks, and a hook that throws must not leave the service refusing every step.
class StepScope
{
  public:
    explicit StepScope(bool& inStep) : m_InStep(inStep) { m_InStep = true; }
    ~StepScope() { m_InStep = false; }
    StepScope(const StepScope&) = delete;
    StepScope& operator=(const StepScope&) = delete;

  private:
    bool& m_InStep;
};

// Notes each submesh of a registered model with the slot material the model draws it with, the
// pairs its entities draw unless they hold their own material.
void NoteModelDraws(SceneDrawWarm& warm, const ModelRenderResources& resources)
{
    if (!resources.materialState)
        return;
    const std::vector<GUID>& follow = resources.materialState->FollowMaterials;
    for (uint32 submesh = 0; submesh < resources.meshHandles.size() && submesh < follow.size(); ++submesh)
    {
        if (!follow[submesh].IsNull())
            warm.Note(resources.meshHandles[submesh], follow[submesh]);
    }
}

// The boxes that the bind gives the entities of a registered model.
ModelMeshBounds RegisteredMeshBounds(RenderServices& renderServices, const ModelRenderResources& resources)
{
    ModelMeshBounds bounds{resources.modelGuid, {}};
    bounds.Meshes.reserve(resources.meshHandles.size());
    for (uint32 submesh = 0; submesh < resources.meshHandles.size(); ++submesh)
    {
        RecordedMeshBounds& mesh = bounds.Meshes.emplace_back();
        mesh.NameHash = Components::HashMeshName(resources.modelAsset->GetMesh(submesh).Name);
        if (const auto* entry = renderServices.GetMeshGPURegistry().Find(resources.meshHandles[submesh]))
            mesh.Box = entry->bounds;
    }
    return bounds;
}

} // namespace

SceneResolveService::SceneResolveService()
    : m_ViewPoints(std::make_unique<ResolveViewPoints>()), m_BoundsRecords(std::make_unique<MeshBoundsRecords>()),
      m_NothingToDrawCompactAt(kNothingToDrawReserve)
{
    m_NothingToDraw.Reserve(kNothingToDrawReserve);
}

// Out of line: the work records are complete types only here.
SceneResolveService::~SceneResolveService() = default;

void SceneResolveService::Reset()
{
    DropHeldWork();
    m_Materials.clear();
    m_LoadingMaterials.clear();
    m_PreparingMaterials.clear();
    m_ReadyMaterials.clear();
    m_Batches.clear();
    m_Kept.clear();
    m_HasWorld = false;
    m_ReportedMisses.clear();
    m_ReturnedAssets.clear();
    m_Counts = {};
}

void SceneResolveService::DropHeldWork()
{
    // What is dropped was not done: the estimate of the next scene starts with a new gate.
    if (m_LoadReport && !m_Held.empty())
        RegisterLoadGate();
    m_Models.clear();
    m_LoadingModels.clear();
    m_PreparingModels.clear();
    m_ReadyModels.clear();
    m_ModelsInLine.clear();
    m_AwaitedModels = 0;
    m_IsOrderDue = false;
    m_ModelsWithBoundsToGive.clear();
    m_Held.clear();
    m_NothingToDraw.Clear();
    m_HeadlessResolved.clear();
    m_Sweeping = false;
    // The dropped entities are gone with their world: their batches are done.
    for (auto& [id, batch] : m_Batches)
        batch.Done = batch.Total;
    for (auto& [guid, material] : m_Materials)
        material->Batches.clear();
}

void SceneResolveService::ObserveWorld(const ECS::World& world)
{
    const uint64 worldId = world.GetWorldId();
    const uint64 generation = world.GetLifecycleResetGeneration();
    if (m_HasWorld && worldId == m_WorldId && generation == m_WorldGeneration)
        return;
    DropHeldWork();
    m_WorldId = worldId;
    m_WorldGeneration = generation;
    m_SweptStructuralVersion = world.GetStructuralChangeVersion();
    m_HeadlessSweptStructuralVersion = m_SweptStructuralVersion;
    m_HasWorld = true;
}

void SceneResolveService::ClearHeadlessResolved(const ECS::World& world, ECS::EntityHandle entity)
{
    if (!m_HasWorld || world.GetWorldId() != m_WorldId || world.GetLifecycleResetGeneration() != m_WorldGeneration)
        return;
    m_HeadlessResolved.erase(entity);
}

void SceneResolveService::PruneHeadlessResolved(const ECS::World& world)
{
    if (!m_HasWorld || world.GetWorldId() != m_WorldId || world.GetLifecycleResetGeneration() != m_WorldGeneration)
        return;
    const std::size_t version = world.GetStructuralChangeVersion();
    if (m_HeadlessResolved.empty())
    {
        m_HeadlessSweptStructuralVersion = version;
        return;
    }
    if (version == m_HeadlessSweptStructuralVersion)
        return;
    for (auto it = m_HeadlessResolved.begin(); it != m_HeadlessResolved.end();)
    {
        if (!world.IsValid(it->first) || !world.GetComponent<Components::MeshRenderer>(it->first))
            it = m_HeadlessResolved.erase(it);
        else
            ++it;
    }
    m_HeadlessSweptStructuralVersion = version;
}

void SceneResolveService::SweepGoneEntities(ECS::World& world)
{
    PruneHeadlessResolved(world);
    const std::size_t version = world.GetStructuralChangeVersion();
    if (m_Held.empty())
    {
        m_Sweeping = false;
        m_SweptStructuralVersion = version;
        return;
    }
    if (!m_Sweeping)
    {
        if (version == m_SweptStructuralVersion)
            return;
        m_Sweeping = true;
        m_SweepStartVersion = version;
        m_SweepBucket = 0;
    }

    std::vector<std::pair<ECS::EntityHandle, HeldEntity>> gone;
    const std::size_t lastBucket = std::min(m_Held.bucket_count(), m_SweepBucket + kSweepBucketsPerStep);
    for (; m_SweepBucket < lastBucket; ++m_SweepBucket)
        for (auto it = m_Held.cbegin(m_SweepBucket); it != m_Held.cend(m_SweepBucket); ++it)
            if (!world.IsValid(it->first) || !world.GetComponent<Components::MeshRenderer>(it->first))
                gone.emplace_back(it->first, it->second);
    for (auto& [entity, held] : gone)
    {
        // Erasing never rehashes, so the bucket cursor stays meaningful.
        m_Held.erase(entity);
        DropRecordedBounds(world, entity, held);
        ReleaseEntity(world, entity, held.Batch, false);
    }
    if (m_SweepBucket >= m_Held.bucket_count())
    {
        // A pass is complete. A change made while it ran (an insert can rehash
        // under the cursor) moved the version on, so the next step starts another.
        m_Sweeping = false;
        m_SweptStructuralVersion = m_SweepStartVersion;
    }
}

bool SceneResolveService::IsHeadlessResolved(const ECS::World& world, ECS::EntityHandle entity,
                                             const Components::MeshRenderer& meshRenderer) const
{
    if (!m_HasWorld || world.GetWorldId() != m_WorldId || world.GetLifecycleResetGeneration() != m_WorldGeneration)
        return false;
    const auto found = m_HeadlessResolved.find(entity);
    if (found == m_HeadlessResolved.end())
        return false;
    // If LocalBounds was stripped (e.g., component teardown + re-add within one frame), re-resolve.
    if (world.GetComponent<Components::LocalBounds>(entity) == nullptr)
        return false;
    const HeadlessResolvedKey current{meshRenderer.modelAssetGuid.ToGuid(), meshRenderer.meshId,
                                      meshRenderer.MeshNameId};
    if (found->second != current)
        return false;
    // Detect headless model unload/reload even when RenderServices is absent to call EvictModels.
    if (const auto kept = m_Kept.find(current.Model); kept != m_Kept.end())
    {
        AssetManager* assets = RuntimeAssets();
        const SharedPtr<Asset> source = kept->second->Source.lock();
        if (!source || !assets || assets->GetAsset(current.Model) != source)
            return false;
    }
    return true;
}

bool SceneResolveService::NeedsModelForMode(const RenderServices* renderServices, const ECS::World& world,
                                            ECS::EntityHandle entity,
                                            const Components::MeshRenderer& meshRenderer) const
{
    if (!NeedsModel(renderServices, meshRenderer))
        return false;
    if (renderServices != nullptr)
        return true;
    return !IsHeadlessResolved(world, entity, meshRenderer);
}

void SceneResolveService::Enqueue(ECS::World& world, RenderServices* renderServices, ECS::EntityHandle entity)
{
    ObserveWorld(world);
    // Handed over again: its bind records it again when it still has nothing to draw.
    if (!m_NothingToDraw.Empty())
        m_NothingToDraw.Erase(entity);
    const auto* meshRenderer = world.GetComponent<Components::MeshRenderer>(entity);
    if (!meshRenderer)
    {
        m_HeadlessResolved.erase(entity);
        return;
    }
    if (!NeedsModel(renderServices, *meshRenderer))
    {
        m_HeadlessResolved.erase(entity);
        // An entity that names no model any more is held until the old one lands, but shows nothing of it.
        if (const auto held = m_Held.find(entity); held != m_Held.end())
            DropRecordedBounds(world, entity, held->second);
        if (renderServices != nullptr)
            RequestDrawnMaterial(renderServices, *meshRenderer, SceneResolveBatch::None);
        return;
    }
    if (!NeedsModelForMode(renderServices, world, entity, *meshRenderer))
        return;
    m_HeadlessResolved.erase(entity);
    const GUID modelGuid = meshRenderer->modelAssetGuid.ToGuid();
    if (!m_Held.contains(entity) && BindAtEnqueue(world, renderServices, entity, modelGuid))
        return;
    Hold(renderServices, entity, modelGuid, SceneResolveBatch::None);
}

SceneResolveBatch SceneResolveService::EnqueueWorld(ECS::World& world, RenderServices* renderServices)
{
    ObserveWorld(world);
    PathfindingECS::RequestSavedTiles(world);
    const auto batch = static_cast<SceneResolveBatch>(m_NextBatch++);
    m_Batches.emplace(static_cast<uint32>(batch), BatchState{});
    // Asset resolution binds handles for the scene as authored: an entity that
    // is switched off still needs its mesh and material when it comes back.
    world.Query<ECS::Read<Components::MeshRenderer>>()
        .IncludeDisabled()
        .Each([&](ECS::EntityHandle entity, const Components::MeshRenderer& meshRenderer)
        {
            if (NeedsModelForMode(renderServices, world, entity, meshRenderer))
                Hold(renderServices, entity, meshRenderer.modelAssetGuid.ToGuid(), batch);
            else if (renderServices != nullptr)
                RequestDrawnMaterial(renderServices, meshRenderer, batch);
        });
    // The next step can be seconds away, so every file is asked for here, in the order of the distance.
    m_BoundsRecords->Start();
    OrderWaitingWork(world);
    AwaitNextModels();
    for (const GUID& modelGuid : m_ModelsInLine | std::views::reverse)
        if (ModelWork& work = *m_Models.at(modelGuid); !work.Load)
            LoadModel(modelGuid, work, AssetLoadPriority::Low);
    return batch;
}

void SceneResolveService::Hold(RenderServices* renderServices, ECS::EntityHandle entity, const GUID& modelGuid,
                               SceneResolveBatch batch)
{
    auto [held, inserted] = m_Held.try_emplace(entity, HeldEntity{modelGuid, batch});
    if (inserted)
    {
        AddBatchItem(batch);
        AddModelRecord(renderServices, entity, modelGuid, batch != SceneResolveBatch::None);
        return;
    }
    // Held already: the entity is read again when it resolves, so a later change
    // needs no new record, except a batch naming an entity handed over without
    // one, and a new model (the old one may be slower to land, or never).
    if (held->second.Batch == SceneResolveBatch::None && batch != SceneResolveBatch::None)
    {
        held->second.Batch = batch;
        AddBatchItem(batch);
    }
    if (held->second.Model != modelGuid)
    {
        held->second.Model = modelGuid;
        AddModelRecord(renderServices, entity, modelGuid, batch != SceneResolveBatch::None);
    }
}

void SceneResolveService::SetViewPoint(const Mathematics::WorldPosition& point)
{
    m_ViewPoints->SetOnly(point);
}

void SceneResolveService::LoadModel(const GUID& modelGuid, ModelWork& work, AssetLoadPriority priority)
{
    if (!work.Load)
        m_LoadingModels.push_back(modelGuid);
    work.Load = std::make_unique<AssetFuture>(RuntimeAssets()->LoadAssetAsync(modelGuid, priority));
}

void SceneResolveService::AwaitModel(const GUID& modelGuid, ModelWork& work)
{
    work.IsInLine = false;
    ++m_AwaitedModels;
    LoadModel(modelGuid, work, AssetLoadPriority::Awaited);
}

void SceneResolveService::AwaitEveryModel()
{
    const std::vector<GUID> inLine = std::exchange(m_ModelsInLine, {});
    for (const GUID& modelGuid : inLine | std::views::reverse)
        AwaitModel(modelGuid, *m_Models.at(modelGuid));
}

void SceneResolveService::AwaitNextModels()
{
    // Before the sizes are read, or with no view point, nobody knows what is visible.
    const bool knowsWhatIsVisible = !m_BoundsRecords->IsReading() && m_ViewPoints->HasAny();
    const float32 awaited = knowsWhatIsVisible ? kVisibleUrgency : kAnimatedUrgency;
    while (!m_ModelsInLine.empty())
    {
        const GUID modelGuid = m_ModelsInLine.back();
        ModelWork& work = *m_Models.at(modelGuid);
        if (work.NextUrgency() < awaited && m_AwaitedModels >= kAwaitedModels)
            return;
        m_ModelsInLine.pop_back();
        AwaitModel(modelGuid, work);
    }
}

void SceneResolveService::OrderWaitingWork(ECS::World& world)
{
    if (m_Models.empty())
        return;
    const auto now = std::chrono::steady_clock::now();
    if (std::exchange(m_IsOrderDue, false))
        m_ViewPoints->Read(world, now);
    else if (!m_ViewPoints->HaveMoved(world, now))
        return;

    AnimatedHierarchy animated(world);
    for (auto& [modelGuid, work] : m_Models)
    {
        const std::span<WaitingEntity> waits = std::span(work->Entities).subspan(work->Next);
        for (WaitingEntity& waiting : waits)
        {
            if (waiting.Urgency >= kAnimatedUrgency || !world.IsValid(waiting.Entity))
                continue;
            const bool isNew = waiting.Size == 0.0f;
            if (isNew)
                PlaceWaitingEntity(world, work->MeshBounds, waiting);
            waiting.Urgency = isNew && animated.Holds(waiting.Entity) ? kAnimatedUrgency
                                                                      : m_ViewPoints->UrgencyOf(waiting);
        }
        std::ranges::stable_sort(waits, std::ranges::greater{}, &WaitingEntity::Urgency);
        work->NextBounds = work->Next;
    }
    std::ranges::sort(m_ModelsInLine, {},
                      [this](const GUID& modelGuid) { return m_Models.at(modelGuid)->NextUrgency(); });
    m_ReadyOrderChanged = true;
}

void SceneResolveService::PushReadyModel(const GUID& modelGuid)
{
    m_ReadyModels.push_back({modelGuid, m_Models.at(modelGuid)->NextUrgency(), m_LandedModels++});
    std::push_heap(m_ReadyModels.begin(), m_ReadyModels.end());
}

void SceneResolveService::AddModelRecord(RenderServices* renderServices, ECS::EntityHandle entity,
                                         const GUID& modelGuid, bool isOfScene)
{
    // Without render services nothing is drawn, so no ray and no view needs a size, and nothing has an order.
    const bool hasOrder = isOfScene && renderServices != nullptr;
    auto [found, created] = m_Models.try_emplace(modelGuid);
    if (created)
    {
        found->second = std::make_unique<ModelWork>();
        AssetManager* assets = RuntimeAssets();
        if (assets)
            found->second->LandedAsset = assets->GetAsset(modelGuid);
        if (found->second->LandedAsset || !assets)
        {
            // Resident (or no asset manager to load with: a miss, reported
            // nowhere, as a headless resolve has always treated it).
            found->second->Missed = !found->second->LandedAsset;
            PrepareLandedModel(renderServices, modelGuid, *found->second);
        }
        else if (hasOrder)
        {
            found->second->IsInLine = true; // EnqueueWorld starts its load
            m_ModelsInLine.push_back(modelGuid);
        }
        else
        {
            AwaitModel(modelGuid, *found->second);
        }
        // An order needs the size of every model, a ray only that of a model that is not there yet.
        if (assets && renderServices != nullptr && (hasOrder || !found->second->LandedAsset))
            m_BoundsRecords->Read(modelGuid);
    }
    // A model's work is loading (in m_LoadingModels), landed with a job parsing its surfaces (in m_PreparingModels)
    // or ready (queued in m_ReadyModels until its entities are consumed and it is erased), so a record added here is
    // always reached.
    ModelWork& work = *found->second;
    if (work.BoundsRead)
        QueueRecordedBounds(modelGuid, work);
    work.AddEntity(entity, hasOrder ? 0.0f : kSpawnedUrgency);
    m_ReadyOrderChanged = true;
    m_IsOrderDue = m_IsOrderDue || hasOrder;
    if (!hasOrder && work.IsInLine)
    {
        std::erase(m_ModelsInLine, modelGuid);
        AwaitModel(modelGuid, work);
    }
}

SceneResolveService::KeptBinding SceneResolveService::FindKept(RenderServices* renderServices,
                                                               const GUID& modelGuid)
{
    if (auto found = m_Kept.find(modelGuid); found != m_Kept.end())
    {
        KeptModel& model = *found->second;
        KeptBinding kept{model.Source.lock(), &model.Resources};
        if (kept.Pin && (model.CheckedAtStep == m_Steps
                         || IsKeptCurrent(renderServices, modelGuid, kept.Pin, model.Resources)))
        {
            // Re-verify GPU mesh handles only when a record kept headlessly meets a device host.
            if (renderServices == nullptr || !model.Headless || MeshHandlesResolve(*renderServices, model.Resources))
            {
                model.CheckedAtStep = m_Steps;
                return kept;
            }
        }
        m_Kept.erase(found);
    }
    if (renderServices == nullptr)
        return {};
    // Registered by another owner (an authoring tool, the editor's build, this
    // service before an eviction that left the meshes in place): a resident
    // model whose meshes are registered is kept now. Its registration only
    // re-registers the materials, as a spawn of it always has.
    AssetManager* assets = RuntimeAssets();
    if (!assets)
        return {};
    SharedPtr<Asset> resident = assets->GetAsset(modelGuid);
    if (!resident || renderServices->GetMeshGPURegistry().GetModelHandles(modelGuid).empty())
        return {};
    return Keep(renderServices, modelGuid, resident);
}

SceneResolveService::KeptBinding SceneResolveService::Keep(RenderServices* renderServices, const GUID& modelGuid,
                                                           const SharedPtr<Asset>& asset)
{
    std::optional<ModelRenderResources> resources;
    if (renderServices != nullptr)
    {
        // Mesh upload, material conversion, registration and the compile prewarm.
        resources = RegisterLoadedModelRenderResources(*renderServices, modelGuid, *asset);
    }
    else
    {
        const auto* modelAsset = dynamic_cast<const ModelAsset*>(asset.get());
        if (modelAsset && modelAsset->IsLoaded())
        {
            ModelRenderResources cpuResources{};
            cpuResources.modelGuid = modelGuid;
            cpuResources.modelAsset = modelAsset;
            resources = std::move(cpuResources);
        }
    }
    if (!resources)
        return {};
    ++m_Counts.RegisteredModels;
    auto kept = std::make_unique<KeptModel>();
    kept->Source = asset;
    kept->Resources = std::move(*resources);
    kept->CheckedAtStep = m_Steps;
    kept->Headless = (renderServices == nullptr);
    const ModelRenderResources* stored = &kept->Resources;
    // The pipelines of the model's draws are requested as it lands (SceneDrawWarm), not at each
    // draw's first record.
    if (renderServices != nullptr)
    {
        NoteModelDraws(renderServices->Materials().SceneWarm(), *stored);
        m_BoundsRecords->Record(RegisteredMeshBounds(*renderServices, *stored));
    }
    m_Kept.insert_or_assign(modelGuid, std::move(kept));
    return {asset, stored};
}

bool SceneResolveService::BindAtEnqueue(ECS::World& world, RenderServices* renderServices, ECS::EntityHandle entity,
                                        const GUID& modelGuid)
{
    const KeptBinding kept = FindKept(renderServices, modelGuid);
    if (!kept)
        return false;
    ++m_Counts.BoundAtEnqueue;
    BindEntity(world, renderServices, entity, *kept.Resources, SceneResolveBatch::None);
    return true;
}

void SceneResolveService::BindEntity(ECS::World& world, RenderServices* renderServices, ECS::EntityHandle entity,
                                     const ModelRenderResources& resources, SceneResolveBatch batch)
{
    ApplyModelRenderResources(world, renderServices, entity, resources);
    ++m_Counts.ResolvedEntities;
    // After the model registered its own materials, so an embedded one is not
    // requested as a standalone .material.
    if (const auto* resolved = world.GetComponent<Components::MeshRenderer>(entity))
    {
        if (renderServices != nullptr)
        {
            m_HeadlessResolved.erase(entity);
            // An entity's own material (an authored override) draws its mesh too.
            renderServices->Materials().SceneWarm().Note(Rendering::MeshGPUHandle(resolved->meshGpuHandleId),
                                                         resolved->materialAssetGuid.ToGuid());
            RequestDrawnMaterial(renderServices, *resolved, batch);
            if (resolved->meshGpuHandleId == 0)
            {
                RecordNothingToDraw(world, entity, resources.modelGuid);
                ReportNothingToDraw(world, entity, resources.modelGuid);
            }
            else if (!m_NothingToDraw.Empty())
            {
                m_NothingToDraw.Erase(entity);
            }
        }
        else
        {
            m_HeadlessResolved.insert_or_assign(
                entity,
                HeadlessResolvedKey{resolved->modelAssetGuid.ToGuid(), resolved->meshId, resolved->MeshNameId});
        }
    }
}

void SceneResolveService::RecordNothingToDraw(const ECS::World& world, ECS::EntityHandle entity,
                                              const GUID& modelGuid)
{
    if (m_NothingToDraw.Size() >= m_NothingToDrawCompactAt && !m_NothingToDraw.Contains(entity))
    {
        // Before the record grows: drop the entities that are gone or that name another model now.
        m_NothingToDraw.EraseIf([&world](ECS::EntityHandle recorded, const GUID& model)
                                { return !StillDrawsNothing(world, recorded, model); });
        m_NothingToDrawCompactAt = std::max(kNothingToDrawReserve, 2 * m_NothingToDraw.Size());
    }
    m_NothingToDraw.InsertOrAssign(entity, modelGuid);
}

void SceneResolveService::HoldNothingToDraw(RenderServices* renderServices, const GUID& modelGuid)
{
    if (m_NothingToDraw.Empty())
        return;
    for (const auto& [entity, model] : m_NothingToDraw)
        if (model == modelGuid)
            Hold(renderServices, entity, modelGuid, SceneResolveBatch::None);
    m_NothingToDraw.EraseIf([&modelGuid](ECS::EntityHandle, const GUID& model) { return model == modelGuid; });
}

void SceneResolveService::RequestDrawnMaterial(RenderServices* renderServices,
                                               const Components::MeshRenderer& meshRenderer, SceneResolveBatch batch)
{
    if (renderServices == nullptr)
        return;
    RequestMaterial(renderServices, DrawnMaterialGuid(renderServices->GetMeshGPURegistry(), meshRenderer), batch);
}

void SceneResolveService::RequestSlotMaterials(RenderServices* renderServices, const GUID& modelGuid)
{
    if (renderServices == nullptr)
        return;
    const auto state = renderServices->GetMeshGPURegistry().FindModelMaterials(modelGuid);
    if (!state)
        return;
    for (const GUID& slotMaterial : state->SlotMaterials)
        RequestMaterial(renderServices, slotMaterial, SceneResolveBatch::None);
}

void SceneResolveService::EvictModels(RenderServices* renderServices, const std::vector<GUID>& invalidatedModels)
{
    for (const GUID& modelGuid : invalidatedModels)
    {
        m_Kept.erase(modelGuid);
        m_ReportedMisses.erase(modelGuid);
        for (auto it = m_HeadlessResolved.begin(); it != m_HeadlessResolved.end();)
        {
            if (it->second.Model == modelGuid)
                it = m_HeadlessResolved.erase(it);
            else
                ++it;
        }
        RequestSlotMaterials(renderServices, modelGuid);
        // A reload can give the model a mesh: its entities bound with nothing to draw wait for it with the held ones.
        HoldNothingToDraw(renderServices, modelGuid);
        auto found = m_Models.find(modelGuid);
        if (found == m_Models.end())
            continue;
        ModelWork& work = *found->second;
        // The record is of the file from before, so each entity that waits gives its box back (GiveNextRecordedBounds).
        work.MeshBounds.clear();
        work.BoundsRead = true;
        work.NextBounds = work.Next;
        for (WaitingEntity& waiting : work.Entities)
            waiting.WasOfferedItsBox = false;
        QueueRecordedBounds(modelGuid, work);
        if (work.Load)
            continue;
        // Entities still held for a landed model bind against the asset now
        // resident; one that left memory loads again.
        AssetManager* assets = RuntimeAssets();
        work.LandedAsset = assets ? assets->GetAsset(modelGuid) : nullptr;
        work.Missed = !assets;
        if (assets && !work.LandedAsset)
            AwaitModel(modelGuid, work);
    }
}

void SceneResolveService::EvictMaterials(ECS::World& world, RenderServices* renderServices,
                                         const std::vector<GUID>& unregisteredMaterials)
{
    if (renderServices == nullptr || unregisteredMaterials.empty())
        return;
    // A switched-off entity draws its material again when it comes back.
    world.Query<ECS::Read<Components::MeshRenderer>>()
        .IncludeDisabled()
        .Each([&](const Components::MeshRenderer& meshRenderer)
        {
            const GUID drawn = DrawnMaterialGuid(renderServices->GetMeshGPURegistry(), meshRenderer);
            if (std::find(unregisteredMaterials.begin(), unregisteredMaterials.end(), drawn) != unregisteredMaterials.end())
                RequestMaterial(renderServices, drawn, SceneResolveBatch::None);
        });
}

void SceneResolveService::NoteChangedFiles(std::span<const GUID> changed)
{
    if (m_ReportedMisses.empty() && m_Models.empty() && m_Materials.empty())
        return;
    AssetManager* assets = RuntimeAssets();
    if (!assets)
        return;
    const FastHashSet<GUID> files(changed.begin(), changed.end());
    const auto noteReturned = [this, &files, &registry = assets->GetRegistry()](const auto& named)
    {
        for (const auto& [assetGuid, asset] : named)
            if (files.contains(registry.ResolveRecordGuid(assetGuid)))
                m_ReturnedAssets.push_back(assetGuid);
    };
    noteReturned(m_ReportedMisses);
    noteReturned(m_Models);
    noteReturned(m_Materials);
}

void SceneResolveService::RetryReturnedAssets(RenderServices* renderServices)
{
    std::erase_if(m_ReturnedAssets, [this, renderServices](const GUID& assetGuid) {
        // Its load can have failed before the file came, and its entities can still wait for their miss.
        if (m_Models.contains(assetGuid) || m_Materials.contains(assetGuid))
            return false;
        const auto missed = m_ReportedMisses.find(assetGuid);
        // A model with no mesh is loaded: its reload hands its entities over again (EvictModels).
        if (missed == m_ReportedMisses.end() || missed->second == Miss::NothingToDraw)
            return true;
        const Miss miss = missed->second;
        m_ReportedMisses.erase(missed);
        if (miss == Miss::Material)
            RequestMaterial(renderServices, assetGuid, SceneResolveBatch::None);
        else
            HoldNothingToDraw(renderServices, assetGuid);
        return true;
    });
}

void SceneResolveService::RequestMaterial(RenderServices* renderServices, const GUID& materialGuid,
                                          SceneResolveBatch batch)
{
    if (renderServices == nullptr || materialGuid.IsNull() || IsMaterialRegistered(*renderServices, materialGuid))
        return;
    auto [found, created] = m_Materials.try_emplace(materialGuid);
    if (created)
    {
        AssetManager* assets = RuntimeAssets();
        if (!assets)
        {
            m_Materials.erase(found);
            return;
        }
        found->second = std::make_unique<MaterialWork>();
        found->second->LandedAsset = assets->GetAsset(materialGuid);
        if (found->second->LandedAsset)
        {
            PrepareLandedMaterial(renderServices, materialGuid, *found->second);
        }
        else
        {
            found->second->Load = std::make_unique<AssetFuture>(assets->LoadAssetAsync(materialGuid, AssetLoadPriority::Awaited));
            m_LoadingMaterials.push_back(materialGuid);
        }
    }
    std::vector<SceneResolveBatch>& batches = found->second->Batches;
    if (batch != SceneResolveBatch::None && std::find(batches.begin(), batches.end(), batch) == batches.end())
    {
        batches.push_back(batch);
        AddBatchItem(batch);
    }
}

void SceneResolveService::PollModelLoads(RenderServices* renderServices)
{
    m_AwaitedModels = 0;
    bool hasLineGaps = false;
    for (std::size_t index = 0; index < m_LoadingModels.size();)
    {
        const GUID modelGuid = m_LoadingModels[index];
        auto found = m_Models.find(modelGuid);
        if (found != m_Models.end() && found->second->Load && !HasLanded(*found->second->Load))
        {
            m_AwaitedModels += found->second->IsInLine ? 0u : 1u;
            ++index;
            continue;
        }
        m_LoadingModels[index] = m_LoadingModels.back();
        m_LoadingModels.pop_back();
        if (found == m_Models.end() || !found->second->Load)
            continue;
        ModelWork& work = *found->second;
        hasLineGaps = std::exchange(work.IsInLine, false) || hasLineGaps;
        work.LandedAsset = TakeLanded(*work.Load, modelGuid);
        work.Load.reset();
        work.Missed = !work.LandedAsset;
        if (work.Missed)
            ReportMiss(Miss::Model, modelGuid);
        PrepareLandedModel(renderServices, modelGuid, work);
    }
    if (hasLineGaps)
        std::erase_if(m_ModelsInLine, [this](const GUID& modelGuid) { return !m_Models.at(modelGuid)->IsInLine; });
}

void SceneResolveService::PrepareLandedModel(RenderServices* renderServices, const GUID& modelGuid, ModelWork& work)
{
    if (!work.Missed && renderServices != nullptr)
        work.SurfaceParse = ParseModelSurfacesOffThread(*renderServices, *work.LandedAsset);
    if (work.SurfaceParse.IsValid())
        m_PreparingModels.push_back(modelGuid);
    else
        PushReadyModel(modelGuid);
}

void SceneResolveService::PrepareLandedMaterial(RenderServices* renderServices, const GUID& materialGuid,
                                                MaterialWork& work)
{
    if (renderServices != nullptr && work.LandedAsset && !IsMaterialRegistered(*renderServices, materialGuid))
        work.SurfaceParse = ParseMaterialSurfacesOffThread(*renderServices, *work.LandedAsset);
    if (work.SurfaceParse.IsValid())
        m_PreparingMaterials.push_back(materialGuid);
    else
        m_ReadyMaterials.push_back(materialGuid);
}

void SceneResolveService::PollPreparedWork()
{
    TakeParsed(m_PreparingModels, m_Models, [this](const GUID& modelGuid) { PushReadyModel(modelGuid); });
    TakeParsed(m_PreparingMaterials, m_Materials,
               [this](const GUID& materialGuid) { m_ReadyMaterials.push_back(materialGuid); });
}

void SceneResolveService::PollRecordedBounds()
{
    for (ModelMeshBounds& read : m_BoundsRecords->Poll())
    {
        auto found = m_Models.find(read.Model);
        if (found == m_Models.end() || found->second->BoundsRead)
            continue; // also true for a model that was invalidated while the job read its record
        ModelWork& work = *found->second;
        work.MeshBounds = std::move(read.Meshes);
        work.BoundsRead = true;
        QueueRecordedBounds(read.Model, work);
        if (work.MeshBounds.empty() || work.Next >= work.Entities.size())
            continue;
        for (WaitingEntity& waiting : std::span(work.Entities).subspan(work.Next))
            waiting.Size = 0.0f;
        m_IsOrderDue = m_IsOrderDue || work.Entities.back().Urgency < kAnimatedUrgency;
    }
}

void SceneResolveService::QueueRecordedBounds(const GUID& modelGuid, ModelWork& work)
{
    if (!std::exchange(work.IsInBoundsQueue, true))
        m_ModelsWithBoundsToGive.push_back(modelGuid);
}

void SceneResolveService::PollMaterialLoads(RenderServices* renderServices)
{
    if (renderServices == nullptr)
        return;
    for (std::size_t i = 0; i < m_LoadingMaterials.size();)
    {
        const GUID materialGuid = m_LoadingMaterials[i];
        auto found = m_Materials.find(materialGuid);
        if (found != m_Materials.end() && !HasLanded(*found->second->Load))
        {
            ++i;
            continue;
        }
        m_LoadingMaterials[i] = m_LoadingMaterials.back();
        m_LoadingMaterials.pop_back();
        if (found == m_Materials.end())
            continue;
        MaterialWork& work = *found->second;
        work.LandedAsset = TakeLanded(*work.Load, materialGuid);
        work.Load.reset();
        PrepareLandedMaterial(renderServices, materialGuid, work);
    }
}

std::size_t SceneResolveService::Step(ECS::World& world, RenderServices* renderServices,
                                      std::chrono::microseconds budget)
{
    return Run(world, renderServices, std::chrono::steady_clock::now() + budget);
}

std::size_t SceneResolveService::Run(ECS::World& world, RenderServices* renderServices,
                                     std::chrono::steady_clock::time_point deadline)
{
    if (m_InStep)
        return 0;
    StepScope scope(m_InStep);
    ++m_Steps;
    ObserveWorld(world);
    SweepGoneEntities(world);
    RetryReturnedAssets(renderServices);
    PollModelLoads(renderServices);
    PollMaterialLoads(renderServices);
    PollPreparedWork();
    PollRecordedBounds();
    OrderWaitingWork(world);
    AwaitNextModels();

    std::size_t taken = 0;
    do
    {
        // A recorded box is for an entity that cannot bind yet, so it takes only the time that no bind needs.
        if (ResolveNextEntity(world, renderServices) || RegisterNextMaterial(renderServices))
            ++taken;
        else if (!GiveNextRecordedBounds(world))
            break;
    } while (std::chrono::steady_clock::now() < deadline);
    ++m_Steps;
    return taken;
}

bool SceneResolveService::ResolveNextEntity(ECS::World& world, RenderServices* renderServices)
{
    if (std::exchange(m_ReadyOrderChanged, false))
    {
        for (ReadyModel& ready : m_ReadyModels)
            if (const auto found = m_Models.find(ready.Model); found != m_Models.end())
                ready.Urgency = found->second->NextUrgency();
        std::make_heap(m_ReadyModels.begin(), m_ReadyModels.end());
    }
    while (!m_ReadyModels.empty())
    {
        std::pop_heap(m_ReadyModels.begin(), m_ReadyModels.end());
        ReadyModel ready = m_ReadyModels.back();
        m_ReadyModels.pop_back();
        const GUID modelGuid = ready.Model;
        auto found = m_Models.find(modelGuid);
        if (found == m_Models.end() || found->second->Load)
            continue; // erased, or loading again after an eviction (queued again when it lands)
        ModelWork& work = *found->second;
        if (work.Next >= work.Entities.size())
        {
            m_Models.erase(found);
            continue;
        }
        const ECS::EntityHandle entity = work.Entities[work.Next++].Entity;
        ready.Urgency = work.NextUrgency();
        m_ReadyModels.push_back(ready);
        std::push_heap(m_ReadyModels.begin(), m_ReadyModels.end());
        auto held = m_Held.find(entity);
        if (held == m_Held.end() || held->second.Model != modelGuid)
            continue; // a record left behind: the entity moved, resolved or was dropped
        HeldEntity taken = held->second;
        m_Held.erase(held);
        ResolveHeldEntity(world, renderServices, modelGuid, work, entity, taken.Batch);
        DropRecordedBounds(world, entity, taken);
        return true;
    }
    return false;
}

bool SceneResolveService::GiveNextRecordedBounds(ECS::World& world)
{
    while (!m_ModelsWithBoundsToGive.empty())
    {
        const GUID modelGuid = m_ModelsWithBoundsToGive.back();
        auto found = m_Models.find(modelGuid);
        if (found == m_Models.end() || found->second->NextBounds >= found->second->Entities.size())
        {
            if (found != m_Models.end())
                found->second->IsInBoundsQueue = false;
            m_ModelsWithBoundsToGive.pop_back();
            continue;
        }
        ModelWork& work = *found->second;
        WaitingEntity& waiting = work.Entities[work.NextBounds++];
        if (std::exchange(waiting.WasOfferedItsBox, true))
            return true;
        const ECS::EntityHandle entity = waiting.Entity;
        const auto held = m_Held.find(entity);
        if (held == m_Held.end() || held->second.Model != modelGuid || !world.IsValid(entity))
            return true;
        const auto* meshRenderer = world.GetComponent<Components::MeshRenderer>(entity);
        const bool showsModel = meshRenderer && meshRenderer->modelAssetGuid.ToGuid() == modelGuid;
        const Mathematics::BoundingBox* box = showsModel ? FindMeshBounds(work.MeshBounds, *meshRenderer) : nullptr;
        if (!box)
        {
            DropRecordedBounds(world, entity, held->second); // the box of the model that it had before
            return true;
        }
        Scene::GetSceneTlas(world).SetRecordedBounds(world, entity, *box);
        held->second.HasRecordedBounds = true;
        return true;
    }
    return false;
}

void SceneResolveService::DropRecordedBounds(ECS::World& world, ECS::EntityHandle entity, HeldEntity& held)
{
    if (held.HasRecordedBounds)
        Scene::GetSceneTlas(world).DropRecordedBounds(entity);
    held.HasRecordedBounds = false;
}

void SceneResolveService::ResolveHeldEntity(ECS::World& world, RenderServices* renderServices,
                                            const GUID& modelGuid, ModelWork& work, ECS::EntityHandle entity,
                                            SceneResolveBatch batch)
{
    const auto* meshRenderer = world.IsValid(entity) ? world.GetComponent<Components::MeshRenderer>(entity) : nullptr;
    if (!meshRenderer)
    {
        m_HeadlessResolved.erase(entity);
        ReleaseEntity(world, entity, batch, false);
        return;
    }
    if (!NeedsModel(renderServices, *meshRenderer))
    {
        m_HeadlessResolved.erase(entity);
        // Resolved by another owner meanwhile, or it no longer names a model.
        RequestDrawnMaterial(renderServices, *meshRenderer, batch);
        ReleaseEntity(world, entity, batch, false);
        return;
    }
    if (!NeedsModelForMode(renderServices, world, entity, *meshRenderer))
    {
        ReleaseEntity(world, entity, batch, false);
        return;
    }
    const GUID currentModel = meshRenderer->modelAssetGuid.ToGuid();
    if (currentModel != modelGuid)
    {
        m_HeadlessResolved.erase(entity);
        // Its model changed while it was held: it waits for the new one, in its batch.
        m_Held.emplace(entity, HeldEntity{currentModel, batch});
        AddModelRecord(renderServices, entity, currentModel, false);
        return;
    }

    KeptBinding kept;
    if (!work.Missed)
    {
        kept = FindKept(renderServices, modelGuid);
        // The first entity of a model that had to land pays for its registration.
        if (!kept && work.LandedAsset)
            kept = Keep(renderServices, modelGuid, work.LandedAsset);
        work.Missed = !kept;
    }
    if (!kept)
    {
        m_HeadlessResolved.erase(entity);
        ++m_Counts.MissedEntities;
        RecordNothingToDraw(world, entity, modelGuid);
        RequestDrawnMaterial(renderServices, *meshRenderer, batch);
        ReleaseEntity(world, entity, batch, false);
        return;
    }
    BindEntity(world, renderServices, entity, *kept.Resources, batch);
    ReleaseEntity(world, entity, batch, true);
}

bool SceneResolveService::RegisterNextMaterial(RenderServices* renderServices)
{
    if (renderServices == nullptr)
        return false;
    while (!m_ReadyMaterials.empty())
    {
        const GUID materialGuid = m_ReadyMaterials.front();
        m_ReadyMaterials.pop_front();
        auto found = m_Materials.find(materialGuid);
        if (found == m_Materials.end())
            continue;
        MaterialWork& work = *found->second;
        if (!work.LandedAsset)
        {
            ++m_Counts.MissedMaterials;
            ReportMiss(Miss::Material, materialGuid);
        }
        else if (!IsMaterialRegistered(*renderServices, materialGuid)
                 && RegisterLoadedStandaloneMaterial(*renderServices, materialGuid, work.LandedAsset.get()))
        {
            ++m_Counts.RegisteredMaterials;
        }
        for (SceneResolveBatch batch : work.Batches)
            FinishBatchItem(batch);
        m_Materials.erase(found);
        return true;
    }
    return false;
}

void SceneResolveService::ReleaseEntity(const ECS::World& world, ECS::EntityHandle entity, SceneResolveBatch batch,
                                        bool wroteMeshRenderer)
{
    if (!wroteMeshRenderer && world.IsValid(entity) && CarriesSkeletonBinding(world, entity))
        ++m_HandBackGeneration;
    FinishBatchItem(batch);
}

void SceneResolveService::ReportMiss(Miss miss, const GUID& assetGuid)
{
    if (!m_ReportedMisses.try_emplace(assetGuid, miss).second)
        return;
    Logger::Log::Warning("SceneResolveService: failed to load asset {} ({} '{}'): what references it stays unresolved",
                         assetGuid.ToString(), miss == Miss::Material ? "material" : "model",
                         AssetPathForLog(assetGuid));
}

void SceneResolveService::ReportNothingToDraw(const ECS::World& world, ECS::EntityHandle entity, const GUID& modelGuid)
{
    if (!m_ReportedMisses.try_emplace(modelGuid, Miss::NothingToDraw).second)
        return;
    const auto* name = world.GetComponent<Components::Name>(entity);
    Logger::Log::Warning("SceneResolveService: the MeshRenderer of '{}' (entity {}) names model {} ('{}'), which gives it "
                         "no mesh to draw, so it draws nothing. Set the MeshRenderer's Model to a model with a mesh, or "
                         "remove the MeshRenderer: an animation-only file plays through an Animator.",
                         name ? name->View() : std::string_view(), entity.ToString(), modelGuid.ToString(),
                         AssetPathForLog(modelGuid));
}

void SceneResolveService::AddBatchItem(SceneResolveBatch batch)
{
    if (batch == SceneResolveBatch::None)
        return;
    if (auto found = m_Batches.find(static_cast<uint32>(batch)); found != m_Batches.end())
        ++found->second.Total;
}

void SceneResolveService::FinishBatchItem(SceneResolveBatch batch)
{
    if (batch == SceneResolveBatch::None)
        return;
    if (auto found = m_Batches.find(static_cast<uint32>(batch)); found != m_Batches.end()
        && found->second.Done < found->second.Total)
        ++found->second.Done;
}

std::size_t SceneResolveService::DrainNow(ECS::World& world, RenderServices* renderServices)
{
    std::size_t taken = 0;
    do
    {
        // Everything is waited for, so nothing keeps its place in the order.
        if (!m_InStep)
            AwaitEveryModel();
        taken += Run(world, renderServices, std::chrono::steady_clock::time_point::max());
    } while (!m_InStep && WaitForOneLoad());
    return taken;
}

bool SceneResolveService::WaitForOneLoad()
{
    // The one blocking wait in the service, reached only from DrainNow.
    for (const GUID& modelGuid : m_LoadingModels)
    {
        auto found = m_Models.find(modelGuid);
        if (found != m_Models.end() && found->second->Load && found->second->Load->Valid())
        {
            (void)found->second->Load->get();
            return true;
        }
    }
    if (WaitForOneSurfaceJob(m_PreparingModels, m_Models))
        return true;
    for (const GUID& materialGuid : m_LoadingMaterials)
    {
        auto found = m_Materials.find(materialGuid);
        if (found != m_Materials.end() && found->second->Load && found->second->Load->Valid())
        {
            (void)found->second->Load->get();
            return true;
        }
    }
    if (WaitForOneSurfaceJob(m_PreparingMaterials, m_Materials))
        return true;
    return !m_LoadingModels.empty() || !m_PreparingModels.empty() || !m_LoadingMaterials.empty()
           || !m_PreparingMaterials.empty();
}

bool SceneResolveService::IsResolving(const ECS::World& world, ECS::EntityHandle entity) const
{
    return m_HasWorld && world.GetWorldId() == m_WorldId && world.GetLifecycleResetGeneration() == m_WorldGeneration
        && m_Held.contains(entity);
}

bool SceneResolveService::IsBatchComplete(SceneResolveBatch batch) const
{
    return BatchProgress(batch).Complete;
}

SceneResolveBatchProgress SceneResolveService::BatchProgress(SceneResolveBatch batch) const
{
    auto found = m_Batches.find(static_cast<uint32>(batch));
    if (found == m_Batches.end())
        return {};
    return {found->second.Total, found->second.Done, found->second.Done >= found->second.Total};
}

SceneResolveCounts SceneResolveService::Counts() const
{
    SceneResolveCounts counts = m_Counts;
    counts.HeldEntities = m_Held.size();
    counts.PendingMaterials = m_Materials.size();
    counts.KeptModels = m_Kept.size();
    counts.LoadingModels = m_LoadingModels.size();
    counts.ModelsInLine = m_ModelsInLine.size();
    counts.IsReadingSizes = m_BoundsRecords->IsReading();
    counts.PreparingModels = m_PreparingModels.size();
    counts.ModelsWithNoEntityBound = static_cast<std::size_t>(std::ranges::count_if(
        m_ReadyModels,
        [this](const ReadyModel& ready)
        {
            const auto found = m_Models.find(ready.Model);
            return found != m_Models.end() && !found->second->Load && found->second->Next == 0;
        }));
    counts.LoadingMaterials = m_LoadingMaterials.size();
    counts.PreparingMaterials = m_PreparingMaterials.size();
    return counts;
}

struct SceneResolveService::LoadReport
{
    // The gate's unit is the registration of one model. To bind an entity to a registered model costs a small part
    // of it. Read from a load of 1,765 models and 131,900 entities that the gate held for 25 s on an Apple M5 Pro.
    static constexpr double kSecondsPerModel = 0.011;
    static constexpr double kModelsPerEntity = 1.0 / 256.0;

    static SceneLoadTracker::GateReport Evaluate(const SceneResolveService& service);

    SceneLoadTracker::Category Category;
    SceneLoadTracker::Gate Gate;
};

void SceneResolveService::ReportLoadingWork(SceneLoadTracker& tracker)
{
    auto report = std::make_shared<LoadReport>();
    report->Category = tracker.RegisterCategory(
        {.Id = "scene.resolve",
         .Label = "Preparing the scene",
         .Unit = SceneLoadTracker::CostUnit::Entities,
         .DefaultSecondsPerUnit = LoadReport::kSecondsPerModel});
    m_LoadReport = std::move(report);
    RegisterLoadGate();
}

void SceneResolveService::RegisterLoadGate()
{
    m_LoadReport->Gate = m_LoadReport->Category.RegisterGate([this] { return LoadReport::Evaluate(*this); });
}

SceneLoadTracker::GateReport SceneResolveService::LoadReport::Evaluate(const SceneResolveService& service)
{
    if (service.m_Held.empty() && service.m_Materials.empty())
        return {};
    // A registered model can still have entities that wait for their place in the order: they cost only their binds.
    const auto modelsToRegister =
        std::ranges::count_if(service.m_Models, [](const auto& model) { return model.second->Next == 0; });
    return {.State = SceneLoadTracker::GateState::Waiting,
            .Reason = "entities wait for their model or materials for registration",
            .Pending = service.m_Held.size() + service.m_Materials.size(),
            .Units = static_cast<double>(modelsToRegister) + static_cast<double>(service.m_Materials.size()) +
                     kModelsPerEntity * static_cast<double>(service.m_Held.size())};
}

bool IsHeldBySceneResolve(const ECS::World& world, ECS::EntityHandle entity)
{
    if (IsHeldBySceneBuild(world, entity))
        return true;
    auto* loop = EngineCore::GetInstance().GetRenderingLoop();
    return loop && loop->GetSceneResolveService().IsResolving(world, entity);
}

} // namespace GameEngine::Engine::Renderer
