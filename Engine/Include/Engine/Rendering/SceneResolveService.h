#pragma once

// SceneResolveService: the engine's persistent, non-waiting model and material
// resolve. A MeshRenderer that names a model but has no GPU mesh yet (a scene
// just loaded, an entity spawned during play) is handed to the service, which
// binds it to its model's registered meshes and materials. The standalone
// .material assets those entities reference are requested together and each is
// registered once it lands.
//
// One engine instance lives for the session in the RenderingLoop: every frame
// BindChangedMeshRenderers enqueues what changed and the loop steps the service
// for its frame slice (RenderingLoop::kResolveFrameSlice). The editor's
// scene-open build (SceneBuildPump) drives an instance of its own.
//
// The contract of an object that outlives scenes, models and entities:
//
// - Spawns of registered models bind at once. Enqueue binds an entity in the
//   call when its model is already registered (resident, its GPU meshes
//   registered): that first pass runs at enqueue, outside the frame slice, so
//   a burst of ordinary spawns (projectiles, debris, a wave of units) binds in
//   its spawn frame. Every other entity is held: its model's load starts at
//   once, and the entity binds on a later Step once the model has landed and a
//   job has parsed the surfaces its materials compose with. The
//   slice bounds only models that had to land, and scene batches (EnqueueWorld).
// - A scene's models come in the order in which somebody sees them: animated
//   entities, then the largest on screen from the world's cameras. An entity
//   that is spawned meanwhile comes before all of them. EnqueueWorld asks for every
//   file at once, because a frame of a load can take seconds. The first ones and
//   what somebody sees well are awaited (AssetLoadPriority::Awaited). The others stand
//   in line behind them at AssetLoadPriority::Low, so a spawn, a new order and the
//   textures of a model that is bound overtake them.
// - Held work never outlives its world or its entity. A held entity that is
//   destroyed or loses its MeshRenderer is dropped by a bounded sweep that runs
//   while the world changes structurally, and its batch counts it done. All held
//   work and its batches are dropped when the world changes or its lifecycle
//   reset generation moves (World::Clear): a held handle could alias a new
//   entity. Loads already started are not cancelled; they land in the asset
//   manager's cache.
// - Kept registrations follow their asset. The registration of a model (its
//   mesh handles and converted materials) is kept across batches so later
//   spawns bind at enqueue. It is dropped when the model is invalidated
//   (EvictModels: reloaded in place or unloaded) and when it is found stale on
//   its first use before and in each step: the asset manager no longer holds
//   the asset it was made from, or its mesh handles stop resolving. A spawn made
//   between an unload and its invalidation therefore loads the model again
//   instead of binding to meshes about to be released. The next entity naming
//   the model registers it again from the asset then resident. A kept
//   registration never holds its model resident.
// - A material that leaves memory is asked for again. RenderServices' drain
//   unregisters a material asset that left memory; EvictMaterials loads it
//   again for each MeshRenderer that draws it, and the scene.resolve gate
//   waits for it.
// - Misses are reported. A model or material that fails to load is named by
//   GUID and path in the log once and counted; what references it stays
//   unresolved and nothing waits for it. A model that gives a MeshRenderer no
//   mesh to draw (an animation-only file) is named once the same way. The
//   entity of either model stays unbound and unmarked, so the changed-renderer
//   walk does not hand it over again. The service records such an entity, and
//   holds it again when its model is reloaded (EvictModels) or when the file of
//   its model changes or comes back (NoteChangedFiles), which also loads a
//   missed material again.
// - No call waits for a load except DrainNow.
// - No global state: an instance's work never affects another instance or
//   IsSceneBuildPumpActive().
//
// Main thread only: registration runs on the material system's owner thread.

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Types/FlatMap.h"
#include "Types/StringId.h"
#include "Types/Types.h"

#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace GameEngine
{
class Asset;
class SceneLoadTracker;
enum class AssetLoadPriority;
namespace ECS { class World; }
namespace Components { struct MeshRenderer; }
namespace Mathematics { struct WorldPosition; }

namespace Engine::Renderer
{
class RenderServices;
struct ModelRenderResources;
class MeshBoundsRecords;
class ResolveViewPoints;

// The work one EnqueueWorld call handed over, so its caller can ask when that
// work is done. None names no batch.
enum class SceneResolveBatch : uint32
{
    None = 0
};

// A batch's items: its entities, then the standalone materials they reference.
// Total grows while the batch's entities name materials not yet registered.
struct SceneResolveBatchProgress
{
    std::size_t Total = 0;
    std::size_t Done = 0;
    bool Complete = true;
};

struct SceneResolveCounts
{
    // Now: entities waiting for their model, materials not yet registered, and
    // model registrations kept for later spawns.
    std::size_t HeldEntities = 0;
    std::size_t PendingMaterials = 0;
    std::size_t KeptModels = 0;
    // Now: models whose load runs, landed models whose surfaces a job parses, and ready models whose
    // first entity is not bound yet (that bind registers the model); the first two stages also for the
    // standalone materials.
    std::size_t LoadingModels = 0;
    std::size_t ModelsInLine = 0; // of LoadingModels: those that load behind the awaited ones
    // The recorded sizes of waiting models are not read yet: distance alone gives the order of those models.
    bool IsReadingSizes = false;
    std::size_t PreparingModels = 0;
    std::size_t ModelsWithNoEntityBound = 0;
    std::size_t LoadingMaterials = 0;
    std::size_t PreparingMaterials = 0;
    // Session totals.
    uint64 ResolvedEntities = 0;
    uint64 BoundAtEnqueue = 0;   // of ResolvedEntities: bound in their Enqueue call
    uint64 MissedEntities = 0;   // their model failed to load, or is not a model
    uint64 RegisteredModels = 0; // registrations made, a re-registration after an eviction included
    uint64 RegisteredMaterials = 0;
    uint64 MissedMaterials = 0;  // failed to load
};

class SceneResolveService
{
  public:
    SceneResolveService();
    ~SceneResolveService();
    SceneResolveService(const SceneResolveService&) = delete;
    SceneResolveService& operator=(const SceneResolveService&) = delete;

    /// Hand over one changed MeshRenderer; binds immediately when resident or holds without waiting.
    /// Null `renderServices` resolves CPU metadata (skinning, morphs, LocalBounds) without GPU upload.
    void Enqueue(ECS::World& world, RenderServices* renderServices, ECS::EntityHandle entity);

    /// Every unresolved MeshRenderer of `world`, disabled ones included, as one batch.
    /// Every entity is held so the batch resolves in Step's slices, the largest on screen first.
    SceneResolveBatch EnqueueWorld(ECS::World& world, RenderServices* renderServices);

    /// The one place that the world is seen from, in place of its enabled cameras (the editor's Scene View).
    void SetViewPoint(const Mathematics::WorldPosition& point);

    /// Bind landed models and materials within `budget` without waiting on async loads.
    /// Returns the number of items processed.
    std::size_t Step(ECS::World& world, RenderServices* renderServices, std::chrono::microseconds budget);

    /// Resolve everything held now, waiting for in-flight loads (editor undo snapshots only).
    std::size_t DrainNow(ECS::World& world, RenderServices* renderServices);

    /// Drop the kept registrations of models whose asset was invalidated (reloaded in place or unloaded;
    /// RenderServices::TakeModelsInvalidated). Entities still held for one of them, and entities bound to one
    /// of them with no mesh to draw, bind against the asset then resident, or wait for it to load again. A model
    /// still registered gets its slot materials requested: the reload may have assigned a material not loaded yet.
    void EvictModels(RenderServices* renderServices, const std::vector<GUID>& invalidatedModels);

    /// Ask again for each material that left memory (RenderServices::TakeMaterialsUnregistered) and that a
    /// MeshRenderer of `world` draws. The scene.resolve gate waits until it is registered again. A material that
    /// nobody draws stays unloaded, so this is not a returned asset (NoteChangedFiles loads each of those again).
    void EvictMaterials(ECS::World& world, RenderServices* renderServices, const std::vector<GUID>& unregisteredMaterials);

    /// Tells the service which files changed or came (AssetManager::FilesChanged). The next step loads a model or
    /// material that missed and whose file is one of them again, and binds what references it.
    void NoteChangedFiles(std::span<const GUID> changed);

    /// True from an entity's enqueue until the service writes its resolved
    /// MeshRenderer or records its miss. The skeleton binder skips these.
    bool IsResolving(const ECS::World& world, ECS::EntityHandle entity) const;

    /// True when `entity` is already headless-resolved for its current `(modelAssetGuid, meshId, MeshNameId)`,
    /// its model asset is still current, and its derived LocalBounds is intact.
    bool IsHeadlessResolved(const ECS::World& world, ECS::EntityHandle entity,
                            const Components::MeshRenderer& meshRenderer) const;

    /// Clears the headless-resolved entry for `entity` (called when its model GUID is cleared).
    void ClearHeadlessResolved(const ECS::World& world, ECS::EntityHandle entity);

    /// Drops headless-resolved tracking entries for destroyed entities or entities
    /// that lost their MeshRenderer when the world changed structurally.
    void PruneHeadlessResolved(const ECS::World& world);

    bool IsBatchComplete(SceneResolveBatch batch) const;
    SceneResolveBatchProgress BatchProgress(SceneResolveBatch batch) const;
    /// Walks the ready models: a load report reads it, not a per-frame path.
    SceneResolveCounts Counts() const;

    /// Report the held entities and the pending materials as the scene.resolve gate.
    /// Every instance reports, the editor's scene-open build included.
    void ReportLoadingWork(SceneLoadTracker& tracker);

    /// Bumped each time the service lets go of a held entity that carries a
    /// SkeletonRef or SkinnedMeshRenderer without writing its MeshRenderer (its
    /// model missed, or another owner resolved it first), so a binder that
    /// skipped the entity while it was held looks again.
    uint64 HandBackGeneration() const { return m_HandBackGeneration; }

    /// Drop all work, batches and kept registrations (a replace-open cancels a
    /// build before clearing the world the held entity handles point into).
    void Reset();

  private:
    struct HeldEntity
    {
        GUID Model;
        SceneResolveBatch Batch = SceneResolveBatch::None;
        // The ray index holds the recorded box of its mesh (SceneTlas::SetRecordedBounds) until it is held no more.
        bool HasRecordedBounds = false;
    };
    // Why the log names an asset: its load failed, or the model gives an entity no mesh.
    enum class Miss : uint8
    {
        Model,
        Material,
        NothingToDraw
    };
    struct ModelWork;
    struct MaterialWork;
    struct KeptModel;
    // A kept registration found valid, and the asset its resources point into,
    // held for as long as the caller uses them.
    struct KeptBinding
    {
        SharedPtr<Asset> Pin;
        const ModelRenderResources* Resources = nullptr;
        explicit operator bool() const { return Resources != nullptr; }
    };
    struct BatchState
    {
        std::size_t Total = 0;
        std::size_t Done = 0;
    };

    struct HeadlessResolvedKey
    {
        GUID Model;
        uint32 MeshId = 0;
        StringId MeshNameId{};
        bool operator==(const HeadlessResolvedKey&) const = default;
    };

    void ObserveWorld(const ECS::World& world);
    void DropHeldWork();
    // Registers the scene.resolve gate, in place of the one before.
    void RegisterLoadGate();
    void SweepGoneEntities(ECS::World& world);
    bool NeedsModelForMode(const RenderServices* renderServices, const ECS::World& world,
                           ECS::EntityHandle entity, const Components::MeshRenderer& meshRenderer) const;
    void Hold(RenderServices* renderServices, ECS::EntityHandle entity, const GUID& modelGuid,
              SceneResolveBatch batch);
    // Adds `entity` to those that wait for the model: in the order of its scene when `isOfScene`, else before them.
    void AddModelRecord(RenderServices* renderServices, ECS::EntityHandle entity, const GUID& modelGuid,
                        bool isOfScene);
    // Starts the model's load, or raises the one that runs.
    void LoadModel(const GUID& modelGuid, ModelWork& work, AssetLoadPriority priority);
    void AwaitModel(const GUID& modelGuid, ModelWork& work);
    // Orders what waits when a scene was handed over, when recorded sizes were read or when a view point moved.
    void OrderWaitingWork(ECS::World& world);
    // Takes out of the line every model that somebody sees well, and the next ones while few are awaited.
    void AwaitNextModels();
    void AwaitEveryModel();
    void PushReadyModel(const GUID& modelGuid);
    // Starts the surface job of a landed model (or material) and queues it as preparing, or as ready when
    // no job runs.
    void PrepareLandedModel(RenderServices* renderServices, const GUID& modelGuid, ModelWork& work);
    void PrepareLandedMaterial(RenderServices* renderServices, const GUID& materialGuid, MaterialWork& work);
    bool BindAtEnqueue(ECS::World& world, RenderServices* renderServices, ECS::EntityHandle entity,
                       const GUID& modelGuid);
    KeptBinding FindKept(RenderServices* renderServices, const GUID& modelGuid);
    KeptBinding Keep(RenderServices* renderServices, const GUID& modelGuid, const SharedPtr<Asset>& asset);
    void BindEntity(ECS::World& world, RenderServices* renderServices, ECS::EntityHandle entity,
                    const ModelRenderResources& resources, SceneResolveBatch batch);
    void RequestMaterial(RenderServices* renderServices, const GUID& materialGuid, SceneResolveBatch batch);
    // The material the part draws: its own, else its model's slot material for its submesh.
    void RequestDrawnMaterial(RenderServices* renderServices, const Components::MeshRenderer& meshRenderer,
                              SceneResolveBatch batch);
    // The slot materials of a registered model, so an assigned material that is not resident loads.
    void RequestSlotMaterials(RenderServices* renderServices, const GUID& modelGuid);
    void PollModelLoads(RenderServices* renderServices);
    void PollMaterialLoads(RenderServices* renderServices);
    void PollPreparedWork();
    // Takes the recorded boxes that a job has read for the models that load.
    void PollRecordedBounds();
    std::size_t Run(ECS::World& world, RenderServices* renderServices,
                    std::chrono::steady_clock::time_point deadline);
    bool ResolveNextEntity(ECS::World& world, RenderServices* renderServices);
    void ResolveHeldEntity(ECS::World& world, RenderServices* renderServices, const GUID& modelGuid,
                           ModelWork& work, ECS::EntityHandle entity, SceneResolveBatch batch);
    bool RegisterNextMaterial(RenderServices* renderServices);
    // Gives the ray index the recorded box of the next held entity's mesh, or takes back the one of the model that it
    // had before, so that a ray finds the entity while its model loads. The entity itself gets no LocalBounds before
    // its bind. False when no entity waits.
    bool GiveNextRecordedBounds(ECS::World& world);
    void QueueRecordedBounds(const GUID& modelGuid, ModelWork& work);
    // Takes the box back from the ray index when `held` says that it has one.
    static void DropRecordedBounds(ECS::World& world, ECS::EntityHandle entity, HeldEntity& held);
    void ReleaseEntity(const ECS::World& world, ECS::EntityHandle entity, SceneResolveBatch batch,
                       bool wroteMeshRenderer);
    // `miss` is Model or Material.
    void ReportMiss(Miss miss, const GUID& assetGuid);
    // Loads each asset of m_ReturnedAssets that missed again. An asset that the service still works on waits for a
    // later step.
    void RetryReturnedAssets(RenderServices* renderServices);
    // A model that gives the entity's MeshRenderer no mesh (an animation-only file): named once, with the fix.
    void ReportNothingToDraw(const ECS::World& world, ECS::EntityHandle entity, const GUID& modelGuid);
    void RecordNothingToDraw(const ECS::World& world, ECS::EntityHandle entity, const GUID& modelGuid);
    // Holds again the entities of `modelGuid` that draw nothing, and removes them from the record.
    void HoldNothingToDraw(RenderServices* renderServices, const GUID& modelGuid);
    void AddBatchItem(SceneResolveBatch batch);
    void FinishBatchItem(SceneResolveBatch batch);
    bool WaitForOneLoad();

    std::unordered_map<GUID, std::unique_ptr<ModelWork>> m_Models;
    std::vector<GUID> m_LoadingModels;
    // Landed models whose surfaces a job parses (ModelWork::SurfaceParse).
    std::vector<GUID> m_PreparingModels;
    // A heap: the model whose next entity is the most urgent first, then the one that landed first.
    struct ReadyModel
    {
        GUID Model;
        float32 Urgency = 0.0f;
        uint64 Landed = 0;
        bool operator<(const ReadyModel& other) const
        {
            return Urgency != other.Urgency ? Urgency < other.Urgency : Landed > other.Landed;
        }
    };
    std::vector<ReadyModel> m_ReadyModels;
    uint64 m_LandedModels = 0;
    // An entity or an order changed the urgency of a ready model: the next bind makes the heap again.
    bool m_ReadyOrderChanged = false;
    // Models of scenes that load at AssetLoadPriority::Low, behind the awaited ones. The most urgent is at the back.
    std::vector<GUID> m_ModelsInLine;
    std::size_t m_AwaitedModels = 0; // the other loads of models, counted again in each step
    // A scene was handed over, or the recorded sizes of its models were read, since the last order.
    bool m_IsOrderDue = false;
    std::unique_ptr<ResolveViewPoints> m_ViewPoints;
    // Models whose record was read and that hold entities not offered their box yet (WaitingEntity::WasOfferedItsBox).
    std::vector<GUID> m_ModelsWithBoundsToGive;
    std::unique_ptr<MeshBoundsRecords> m_BoundsRecords;
    // Each held entity, the model it waits for and its batch.
    std::unordered_map<ECS::EntityHandle, HeldEntity, ECS::EntityHandleHash> m_Held;
    // Entities resolved on the headless path (where meshGpuHandleId remains 0), keyed by handle
    // with the MeshRenderer model/submesh tuple they were resolved against.
    FastHashMap<ECS::EntityHandle, HeadlessResolvedKey, ECS::EntityHandleHash> m_HeadlessResolved;

    std::unordered_map<GUID, std::unique_ptr<KeptModel>> m_Kept;

    // Each entity bound with no mesh to draw or whose model missed, and its model. An entity leaves when it binds, is
    // handed over again, or its model reloads or comes back. Destroyed entities and entities whose model changed leave
    // when the record reaches m_NothingToDrawCompactAt (64, or twice the entries kept). Only an entry past 64 can
    // allocate.
    FlatMap<ECS::EntityHandle, GUID> m_NothingToDraw;
    std::size_t m_NothingToDrawCompactAt = 0;

    std::unordered_map<GUID, std::unique_ptr<MaterialWork>> m_Materials;
    std::vector<GUID> m_LoadingMaterials;
    // Landed materials whose surfaces a job parses (MaterialWork::SurfaceParse).
    std::vector<GUID> m_PreparingMaterials;
    std::deque<GUID> m_ReadyMaterials;

    std::unordered_map<uint32, BatchState> m_Batches;

    // The scene.resolve gate; null until ReportLoadingWork.
    struct LoadReport;
    std::shared_ptr<LoadReport> m_LoadReport;
    uint32 m_NextBatch = 1;

    // The world the held handles belong to; another world, or this one after a
    // clear, drops them (a stale handle could alias a new entity).
    uint64 m_WorldId = 0;
    uint64 m_WorldGeneration = 0;
    bool m_HasWorld = false;

    // The sweep for held entities that no longer exist: it walks m_Held's
    // buckets a bounded number per step while the world has changed
    // structurally since the last complete pass.
    std::size_t m_SweptStructuralVersion = 0;
    std::size_t m_HeadlessSweptStructuralVersion = 0;
    std::size_t m_SweepStartVersion = 0;
    std::size_t m_SweepBucket = 0;
    bool m_Sweeping = false;

    // Assets whose miss, or whose lack of a mesh to draw, has been logged: such an asset is
    // named once, however many spawns ask for it, until it is invalidated or its file comes back.
    std::unordered_map<GUID, Miss> m_ReportedMisses;
    // The missed assets, and the ones still worked on, whose file changed since the last step.
    std::vector<GUID> m_ReturnedAssets;
    // The session totals; the held, pending and kept counts are the containers' sizes.
    SceneResolveCounts m_Counts;
    uint64 m_HandBackGeneration = 0;
    // Check windows: a kept registration is checked against the asset manager
    // and the mesh registry on its first use in each window. A window ends where
    // a step begins and where it ends, so the enqueues of a frame and its step
    // each check once.
    uint64 m_Steps = 0;
    // Re-entrancy guard: registration mutates the world and must not re-enter.
    bool m_InStep = false;
};

/// Whether the resolve of the engine's rendering loop, or an editor build that runs, holds `entity`: it loads its model
/// in its own order and will bind it. Only the main thread changes what they hold, and never while systems run, so a
/// system can ask.
bool IsHeldBySceneResolve(const ECS::World& world, ECS::EntityHandle entity);

} // namespace Engine::Renderer
} // namespace GameEngine
