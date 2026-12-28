#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "ECS/Components.h"
#include "ECS/Entity.h"
#include "ECS/OrderedHandleSet.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialDeformationClassify.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelMaterialState/ModelMaterialStateSetup.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Engine/Rendering/WindField.h"
#include "CameraExposureStamp.h"
#include "Engine/Rendering/Exposure.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Systems/WorldInstanceRow.h"
#include "InstanceRowOverrides.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "Rendering/Common/MatrixUtils.h"

#include "AssetCore/AssetRegistry.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/LODGroup.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/GIEmitter.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/SceneViewHidden.h"
#include "Components/TransformHistoryCut.h"
#include "Components/Rendering/Ocean.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "GPUFogParticles/GPUFogParticlesMaterial.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/ScratchScope.h"
#include "Ocean/OceanRenderFeature.h"
#include "Platform/Environment.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Types/FalseSharing.h"
#include "Types/Fnv1a.h"
#include "Types/FunctionRef.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

inline bool IsFrameTraceEnabled()
{
    static const bool s_Enabled = GameEngine::Platform::EnvironmentSwitchEnabled("GE_FRAME_TRACE", false);
    return s_Enabled;
}

inline bool IsLightDiagEnabled()
{
    static bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_RENDER_DIAG_LIGHTS");
        if (!env || !*env)
        {
            return false;
        }
        return !(env[0] == '0' && env[1] == '\0');
    }();
    return s_Enabled;
}

inline bool IsExtractionDiagEnabled()
{
    static bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_RENDER_DIAG_WORLD_DRAW_VALUES");
        if (!env || !*env)
            return false;
        return !(env[0] == '0' && env[1] == '\0');
    }();
    return s_Enabled;
}

// The subset visits carriers serially. Above this count, use the parallel full pass.
// The parallel rigid patch has no such limit.
constexpr uint32_t kMaxAlwaysRefresh = 4096u;

// A light basis axis of zero length gives +Y.
constexpr GameEngine::Mathematics::Vector3 kFallbackLightAxis(0.0f, 1.0f, 0.0f);

void StoreLightAxis(const GameEngine::Mathematics::Vector3& axis, float (&out)[3])
{
    const GameEngine::Mathematics::Vector3 unit = axis.NormalizeOr(kFallbackLightAxis);
    out[0] = unit.x;
    out[1] = unit.y;
    out[2] = unit.z;
}

inline void ReleaseMeshGpuInstance(GameEngine::Rendering::GPUScene& scene,
                                   GameEngine::Components::MeshGPUData& meshGpu)
{
    if (meshGpu.instanceIndex != GameEngine::Rendering::GPUScene::kInvalidInstanceIndex)
    {
        scene.RemoveInstance(meshGpu.instanceIndex);
        meshGpu.instanceIndex = GameEngine::Rendering::GPUScene::kInvalidInstanceIndex;
    }
    meshGpu.meshIndex = 0xFFFFFFFFu;
    meshGpu.materialIndex = 0xFFFFFFFFu;
}

inline void ClearMeshGpuInstance(GameEngine::Rendering::GPUScene& scene,
                                 GameEngine::Components::MeshGPUData& meshGpu)
{
    if (meshGpu.instanceIndex == GameEngine::Rendering::GPUScene::kInvalidInstanceIndex)
        return;
    const auto& instances = scene.GetInstances();
    if (meshGpu.instanceIndex >= instances.size())
    {
        meshGpu.instanceIndex = GameEngine::Rendering::GPUScene::kInvalidInstanceIndex;
        meshGpu.meshIndex = 0xFFFFFFFFu;
        meshGpu.materialIndex = 0xFFFFFFFFu;
        return;
    }
    if (instances[meshGpu.instanceIndex].meshIndex == 0xFFFFFFFFu &&
        instances[meshGpu.instanceIndex].materialIndex == 0xFFFFFFFFu)
    {
        meshGpu.meshIndex = 0xFFFFFFFFu;
        meshGpu.materialIndex = 0xFFFFFFFFu;
        return;
    }

    GameEngine::Rendering::GPUInstance cleared{};
    cleared.meshIndex = 0xFFFFFFFFu;
    cleared.materialIndex = 0xFFFFFFFFu;
    scene.UpdateInstance(meshGpu.instanceIndex, cleared);
    meshGpu.meshIndex = 0xFFFFFFFFu;
    meshGpu.materialIndex = 0xFFFFFFFFu;
}




} // namespace

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

// A2.1 parallel-extraction scratch state (this defines the type the header
// forward-declares). Kept in the .cpp so GPUScene/GPUInstance stay out of the
// public header. All members retain capacity across frames.
struct RenderExtractionParallelState
{
    enum class Op : uint8_t { Drop, Skip, Update, Add };

    // One per record, index-aligned with m_Records: chunk c owns the slots in
    // its range exclusively, so prepare never shares a write target.
    struct Prepared
    {
        Op op = Op::Drop;
        Components::MeshGPUData* meshGpu = nullptr;
        GPUInstance payload{};                       // valid for Update/Add
        MeshGPUHandle meshHandle{};
        const Material* material = nullptr;
        uint32 flags = 0u;
        RenderLayerMask renderLayerMask = RenderLayerMask::None();
        uint32 stableInstanceIndex = GPUScene::kInvalidInstanceIndex; // Update/Skip emission index
        // Mover qualification needs both palette endpoints, and Skip carries no
        // payload to read the current one from.
        uint32 skinPaletteOffset = 0u;
        uint32 prevSkinPaletteOffset = RenderServices::kNoPreviousSkinPalette;
        // Update only: a payload input other than the transform changed, so the
        // apply moves the slot's continuity stamp along with the row.
        bool continuityBreak = false;
        // Update only: the mesh was uploaded again under its mesh row, so an equal row is a changed caster.
        bool meshUploaded = false;
        // Drawn for every op but Drop, and for an Add until the apply finds no free row.
        RenderableState state = RenderableState::Drawn;
        // Drop only: the record waits, and its row still draws the mesh of the renderer.
        bool keepsRow = false;
        // Skip/Update: how many submissions prepare emitted into its chunk's
        // list, which the apply splices back in record order.
        uint32 subCount = 0u;
        // The record's term of the membership digest. The serial apply reads it and does not hash again.
        uint64 digestTerm = 0u;
        // Skip/Update/Add of a record with a row override: the far sphere that the apply sets on its slot.
        bool hasFarSphere = false;
        GPUFarSphere farSphere{};
    };

    // Per-chunk accumulators merged in the serial apply (conc-F1): a racing ++
    // on any of these would corrupt the P0 kill-criterion cross-check itself.
    struct ChunkResult
    {
        uint64 digestPartial = 0u;               // Σ recDigest over this chunk (wrapping)
        uint32 digestHashCount = 0u;             // RecordDigestTerm evaluations in this chunk
        uint32 rebuildCount = 0u;
        uint32 skippedCount = 0u;
        std::vector<WorldSubmissionRecord> subs; // Update/Skip emissions (stable index)
    };

    std::vector<Prepared> prepared;   // index-aligned with m_Records
    // One per chunk. A worker writes the counters and the list of its chunk once per
    // record; the padding keeps workers on neighboring chunks off one another's lines.
    std::vector<FalseSharingPadded<ChunkResult>> chunks;

    // Fast-frame reads are resolved under one world lock. No structural writes
    // occur on this lane, so these pointers remain valid through serial apply.
    using DirtyRead = std::tuple<const Components::WorldTransform*,
                                 const Components::MeshGPUData*,
                                 const Components::MeshRenderer*>;
    std::vector<DirtyRead> dirtyReads;
    // Patch-lane scratch, index-aligned with dirtyReads after compaction: each
    // write's GPUScene row, whether it is a frame mover (its prevTransform
    // differs) and its mover record, built where the row is.
    std::vector<GPUScene::InstanceWrite> patchWrites;
    std::vector<uint8_t> patchIsMover;
    std::vector<RenderServices::FrameMoverRecord> patchMoverRecords;
    // Serial apply collects one world's movers in extraction order. Each world owns its scratch.
    std::vector<RenderServices::FrameMoverRecord> frameMovers;
    // Renderers whose record has no mesh handle, no registered mesh or no material. The run tombstones their rows; a
    // later bind draws them again.
    std::vector<Components::MeshGPUData*> emptyRenderers;
    // Patch-lane ordering of the feed snapshot: unique, by entity index. The
    // snapshot spans two windows, so a steady mover appears twice.
    ECS::OrderedHandleSet feedOrder;
    using RefreshRead = std::tuple<const Components::WorldTransform*,
                                   const Components::MeshGPUData*,
                                   const Components::MeshRenderer*,
                                   const Components::GIEmitter*,
                                   const Components::LocalBounds*,
                                   const Components::SkinnedMeshRenderer*,
                                   const Components::SkeletonRef*,
                                   const Components::AnimatorRef*,
                                   const Components::LODGroup*,
                                   const ECS::ComponentDisabled<Components::MeshRenderer>*,
                                   const ECS::ComponentDisabled<Components::SkinnedMeshRenderer>*,
                                   const ECS::ComponentDisabled<Components::GIEmitter>*,
                                   const Components::SceneViewHidden*,
                                   const Components::SceneViewHiddenInHierarchy*>;
    // The reads align with subsetReadEntities. The subset pass reuses the consumed prefix for written rows.
    std::vector<RefreshRead> refreshReads;
    // ReleaseUngatheredInstances: the tracked slots that a MeshGPUData names, and the rows that none names.
    std::vector<uint8> namedSlots;
    std::vector<uint32> unnamedSlots;
    // Visits follow member order. Motion and pose visits keep both palette offsets.
    struct SubsetVisit
    {
        uint32 Position = 0;
        AnimatedRowSubset::VisitKind Kind = AnimatedRowSubset::VisitKind::Pose;
        uint32 PoseCurrent = 0;
        uint32 PosePrevious = RenderServices::kNoPreviousSkinPalette;
    };
    std::vector<SubsetVisit> subsetVisits;
    std::vector<ECS::EntityHandle> subsetReadEntities;
};

namespace
{
using WorldRenderableRecord = RenderExtractionSystem::WorldRenderableRecord;

// The caster changes that each class collects in a tick: one more than the change store can name, so the store sees
// the overflow and applies its rule. The counts go on.
constexpr uint32 kMaxTrackedCasterChanges = kMaxCasterChangesPerClass + 1u;

// GE_SHADOW_PROXIMITY=0 forces every caster bump unattributed — the pre-L1b
// world-scoped invalidation (A/B lane and kill switch, standard GE_ flag
// idiom: ON unless explicitly "0"). Read once; stable for the process.
bool IsShadowProximityKeyingEnabled()
{
    static const bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_SHADOW_PROXIMITY");
        return !env || std::strcmp(env, "0") != 0;
    }();
    return s_Enabled;
}

// The Last* cache write, isolated so prepare (Update/Add) and the fast
// path's always-refresh subset stay identical.
// Field-based (not record-based) because the fast path has no record — it
// writes the same caches from fresh component reads.
void WriteLastCaches(Components::MeshGPUData& meshGpu, uint32 mshIdx, uint32 matIdx,
                     uint64 meshUploadSequence, uint32 transformVersion, uint32 flags,
                     uint32 skinPaletteOffset, float lodBias, uint32 runtimeId,
                     const Vector3& boundsCenter, float boundsRadius, int32 sectorX,
                     int32 sectorY, int32 sectorZ, bool prevDiffers)
{
    meshGpu.meshIndex = mshIdx;
    meshGpu.materialIndex = matIdx;
    meshGpu.LastMeshUploadSequence = meshUploadSequence;
    meshGpu.LastTransformVersion = transformVersion;
    meshGpu.LastFlags = flags;
    meshGpu.LastSkinPaletteOffset = skinPaletteOffset;
    meshGpu.LastLodBias = lodBias;
    meshGpu.LastRuntimeId = runtimeId;
    meshGpu.LastBoundsCenter[0] = boundsCenter.x;
    meshGpu.LastBoundsCenter[1] = boundsCenter.y;
    meshGpu.LastBoundsCenter[2] = boundsCenter.z;
    meshGpu.LastBoundsRadius = boundsRadius;
    meshGpu.LastSectorX = sectorX;
    meshGpu.LastSectorY = sectorY;
    meshGpu.LastSectorZ = sectorZ;
    meshGpu.LastPrevDiffers = prevDiffers;
}

// The runtime whose skin palette a renderer draws with, or null when it draws the bind pose: it has no skeleton, no
// clip or graph poses it, or its runtime holds no palette.
const SkeletonRuntimeState* DrawnPaletteRuntime(uint32 skeletonId, bool hasComputedPose, uint32 runtimeId)
{
    if (skeletonId == 0 || !hasComputedPose || runtimeId == 0)
        return nullptr;
    const SkeletonRuntimeState* runtime = SkeletonStore::Instance().GetRuntime(runtimeId);
    return runtime != nullptr && !runtime->CompactSkinMatrices.empty() ? runtime : nullptr;
}

// This frame's and last frame's atlas offsets for an entity's skin palette.
// Current == 0 means "not skinned this frame" (atlas slot 0 is the identity
// block, so a zero offset renders bind pose). Previous ==
// kNoPreviousSkinPalette means there is no last-frame pose to pair with.
//
// That needs its own value rather than Previous := Current: a runtime keeps its atlas range while it publishes, so
// Previous == Current is the steady case. A consumer could not tell the two apart, and would index last frame's
// atlas at a range that belonged to whichever runtime held it then.
struct SkinPaletteOffsets
{
    uint32 Current = 0u;
    uint32 Previous = RenderServices::kNoPreviousSkinPalette;

    bool Active() const { return Current != 0u; }
};

// `historyCut`: the instance carries TransformHistoryCut, so it has no previous pose. The cut is per instance,
// not on the runtime, which the other submeshes of the model share. `poses`: a range that last frame's skinning
// dispatch left out holds no previous pose.
SkinPaletteOffsets ResolveSkinPaletteOffsets(uint32 skeletonId, bool hasComputedPose,
                                             uint32 runtimeId, bool historyCut, const SkinnedPoseChoice& poses)
{
    SkinPaletteOffsets offsets{};
    const SkeletonRuntimeState* runtime = DrawnPaletteRuntime(skeletonId, hasComputedPose, runtimeId);
    if (runtime == nullptr)
        return offsets;
    offsets.Current = runtime->AtlasPaletteOffsetBones;
    offsets.Previous = runtime->PrevAtlasPaletteValid && !historyCut &&
                               !poses.WasSkippedLastFrame(runtime->PrevAtlasPaletteOffsetBones)
                           ? runtime->PrevAtlasPaletteOffsetBones
                           : RenderServices::kNoPreviousSkinPalette;
    return offsets;
}

// True when `entity` is in `historyCut`, the sorted set of the entities that carry TransformHistoryCut at this run.
// An empty set, the usual frame, costs one test.
bool IsHistoryCut(std::span<const ECS::EntityHandle> historyCut, ECS::EntityHandle entity)
{
    return !historyCut.empty() && std::binary_search(historyCut.begin(), historyCut.end(), entity);
}

// True when a built payload carries a nonzero object motion vector — the
// value WriteLastCaches latches (see MeshGPUData::LastPrevDiffers).
bool PayloadPrevDiffers(const GPUInstance& payload)
{
    return std::memcmp(payload.transform.Data(), payload.prevTransform.Data(),
                       sizeof(float) * 16) != 0;
}

// Last frame's model matrix (the GPUScene row) in this frame's sector (PreviousMatrixInSector).
Mathematics::Matrix4x4 LastFrameMatrix(const Mathematics::Matrix4x4& row, const Components::MeshGPUData& meshGpu,
                                       const Mathematics::Vector3Int& sector)
{
    const Mathematics::Vector3Int lastSector(meshGpu.LastSectorX, meshGpu.LastSectorY, meshGpu.LastSectorZ);
    return PreviousMatrixInSector(row, lastSector, sector);
}

// Whether the caster's depth can change while its instance record does not. The
// deforming test is the one that raises the vertex deformation advance.
bool IsShadowDynamic(uint32 skeletonId, const Material& material)
{
    return skeletonId != 0 || MaterialDeformsVertices(material);
}

// Morph targets refresh LocalBounds with the mesh. Animation carriers can move
// beyond the material's own displacement even when they have no active clip.
uint32 CameraBoundsFlags(float radius, bool animationCarrier, const Material& material)
{
    return radius > 0.0f && !animationCarrier ? MaterialCameraBoundsFlags(material) : 0u;
}

// One renderable's term of the world's membership digest (an order-independent
// wrapping sum over the gathered records): what it renders, not where.
uint64 RecordDigestTerm(const WorldRenderableRecord& rec, uint32& hashCount)
{
    ++hashCount;
    using ::GameEngine::Hashing::Fnv1a64Value;
    uint64 recDigest =
        Fnv1a64Value(::GameEngine::Hashing::kFnv1a64OffsetBasis, rec.meshRenderer.meshGpuHandleId);
    recDigest = Fnv1a64Value(recDigest, rec.meshRenderer.materialAssetGuid);
    recDigest = Fnv1a64Value(recDigest, rec.meshRenderer.shadowCasting);
    recDigest = Fnv1a64Value(recDigest, rec.meshRenderer.RenderLayers.Bits);
    // In the digest or a live toggle does nothing until an unrelated field
    // happens to re-arm extraction.
    recDigest = Fnv1a64Value(recDigest, rec.giEmitter);
    return recDigest;
}

// The world-mesh gather query: every enabled renderable with what its record reads.
auto RenderableQuery(ECS::World& world)
{
    return world.Query<
        ECS::Read<Components::WorldTransform>,
        ECS::Read<Components::MeshRenderer>,
        ECS::Optional<Components::LocalBounds>,
        ECS::Optional<Components::SkinnedMeshRenderer>,
        ECS::Optional<Components::SkeletonRef>,
        ECS::Optional<Components::AnimatorRef>,
        ECS::Optional<Components::LODGroup>,
        ECS::Optional<Components::MeshGPUData>,
        ECS::Optional<Components::GIEmitter>,
        ECS::Optional<Components::Transform>,
        ECS::Optional<Components::SceneViewHidden>,
        ECS::Optional<Components::SceneViewHiddenInHierarchy>>();
}

// Appends the record of one renderable that RenderableQuery visits. One that HLOD evicted, or whose pose is not ready,
// has no record: it goes to `undrawn`, with no digest term.
void AppendRenderableRecord(ECS::EntityHandle e, const Components::WorldTransform& xf,
                            const Components::MeshRenderer& mr, const Components::LocalBounds* wb,
                            const Components::SkinnedMeshRenderer* smr, const Components::SkeletonRef* skelRef,
                            const Components::AnimatorRef* anim, const Components::LODGroup* lodGroup,
                            Components::MeshGPUData* meshGpu, bool giEmitter, bool hasLocal, bool editorHidden,
                            std::vector<WorldRenderableRecord>& out, std::vector<UndrawnRenderables::Entry>& undrawn)
{
    const auto leaveUndrawn = [&](RenderableState state)
    {
        undrawn.push_back({e, MeshGPUHandle(mr.meshGpuHandleId), {}, 0u,
                           meshGpu ? meshGpu->instanceIndex : GPUScene::kInvalidInstanceIndex, state});
    };
    if (meshGpu && meshGpu->hlodEvicted)
    {
        leaveUndrawn(RenderableState::HeldByHlod);
        return;
    }
    const uint32 skeletonId = smr ? smr->skeletonId : 0u;
    const uint32 runtimeId = skelRef ? skelRef->runtimeId : 0u;
    const bool hasComputedPose = anim && anim->HasComputedPose();
    const SkeletonRuntimeState* palette = DrawnPaletteRuntime(skeletonId, hasComputedPose, runtimeId);
    // Created after the hierarchy ran: it would draw at the origin, and its next frame would have motion from there.
    // Switched on after SkinningUploadSystem ran: another runtime can own the atlas range that its runtime had.
    if (!xf.HoldsPose(hasLocal) || (palette && !palette->AtlasPaletteWrittenThisFrame))
    {
        leaveUndrawn(RenderableState::PendingPose);
        return;
    }
    WorldRenderableRecord rec{};
    rec.entity = e;
    rec.worldTransform = xf;
    rec.meshRenderer = mr;
    rec.giEmitter = giEmitter;
    rec.editorHidden = editorHidden;
    rec.alwaysRefreshCarrier = smr != nullptr || skelRef != nullptr || anim != nullptr;
    rec.meshGpu = meshGpu;
    if (wb)
    {
        rec.hasBounds = true;
        rec.bounds = *wb;
    }
    rec.skeletonId = skeletonId;
    rec.runtimeId = runtimeId;
    rec.hasComputedPose = hasComputedPose;
    if (lodGroup)
        rec.lodBias = lodGroup->Bias;
    out.push_back(rec);
}

bool IsActiveGIEmitter(const Components::GIEmitter* emitter)
{
    return emitter != nullptr && emitter->Active;
}

// AppendRenderableRecord for every renderable that `query` (a RenderableQuery, possibly change-filtered) visits.
template <typename QueryT>
void AppendRenderableRecords(QueryT& query, std::vector<WorldRenderableRecord>& out,
                             std::vector<UndrawnRenderables::Entry>& undrawn)
{
    query.Each([&](ECS::EntityHandle e, const Components::WorldTransform& xf,
                   const Components::MeshRenderer& mr, const Components::LocalBounds* wb,
                   const Components::SkinnedMeshRenderer* smr,
                   const Components::SkeletonRef* skelRef, const Components::AnimatorRef* anim,
                   const Components::LODGroup* lodGroup, Components::MeshGPUData* meshGpu,
                   const Components::GIEmitter* giEmitter, const Components::Transform* local,
                   const Components::SceneViewHidden* hidden,
                   const Components::SceneViewHiddenInHierarchy* hiddenInHierarchy)
               {
                   AppendRenderableRecord(e, xf, mr, wb, smr, skelRef, anim, lodGroup, meshGpu,
                                          IsActiveGIEmitter(giEmitter), local != nullptr,
                                          hidden != nullptr || hiddenInHierarchy != nullptr, out, undrawn);
               });
}

// True when RenderableQuery visits `e`: alive and active, with WorldTransform and MeshRenderer present and switched on.
bool IsRenderable(const ECS::World& world, ECS::EntityHandle e)
{
    return world.IsValid(e) && !world.HasComponent<ECS::Disabled>(e) &&
           !world.HasComponent<ECS::DisabledInHierarchy>(e) &&
           EnabledComponent<Components::WorldTransform>(world, e) != nullptr &&
           EnabledComponent<Components::MeshRenderer>(world, e) != nullptr;
}

// AppendRenderableRecord for `e` alone. An entity that is not renderable appends nothing. MeshGPUData is read without a
// write grant: the caller stamps it before a row is written.
void AppendEntityRenderableRecord(const ECS::World& world, ECS::EntityHandle e, std::vector<WorldRenderableRecord>& out,
                                  std::vector<UndrawnRenderables::Entry>& undrawn)
{
    if (!IsRenderable(world, e))
        return;
    const auto* xf = EnabledComponent<Components::WorldTransform>(world, e);
    const auto* mr = EnabledComponent<Components::MeshRenderer>(world, e);
    AppendRenderableRecord(
        e, *xf, *mr, EnabledComponent<Components::LocalBounds>(world, e),
        EnabledComponent<Components::SkinnedMeshRenderer>(world, e), EnabledComponent<Components::SkeletonRef>(world, e),
        EnabledComponent<Components::AnimatorRef>(world, e), EnabledComponent<Components::LODGroup>(world, e),
        const_cast<Components::MeshGPUData*>(EnabledComponent<Components::MeshGPUData>(world, e)),
        IsActiveGIEmitter(EnabledComponent<Components::GIEmitter>(world, e)),
        EnabledComponent<Components::Transform>(world, e) != nullptr,
        EnabledComponent<Components::SceneViewHidden>(world, e) != nullptr ||
            EnabledComponent<Components::SceneViewHiddenInHierarchy>(world, e) != nullptr,
        out, undrawn);
}

// The mesh row of a part that has none: of a new MeshGPUData, and of a row that ClearMeshGpuInstance cleared.
constexpr uint32 kNoMeshRow = 0xFFFFFFFFu;

// A row that waits stays only while it draws the mesh of its renderer: a freed mesh row can go to another mesh.
bool RowDrawsMesh(const Components::MeshGPUData* meshGpu, const MeshGPUEntry& mesh)
{
    return meshGpu && meshGpu->meshIndex == mesh.gpuMeshIndex;
}

// Pure per-record prepare (parallel-safe). Reads rec + const registries; writes
// ONLY this record's Prepared slot, its chunk's ChunkResult, and — for entities
// that already own MeshGPUData — that entity's disjoint Last* caches. No
// GPUScene mutation: every write is deferred to the serial apply (§3).
// allowPrevSettle: true only on the first extraction run of a feed swap
// window. The LastPrevDiffers settle (prev := current for a stopped mover)
// must not fire on a same-window re-run (editor passive refresh steps the
// same frame twice) — that would zero a fresh mover's motion vector.
void PrepareRecord(const WorldRenderableRecord& rec,
                   RenderExtractionParallelState::Prepared& out,
                   RenderExtractionParallelState::ChunkResult& cr,
                   MeshGPURegistry& meshReg, MaterialRegistry& matReg,
                   const std::vector<const ViewDesc*>& matchingViews,
                   RenderServices& rs, uint64 worldId,
                   const GPUScene& scene, bool allowPrevSettle, const InstanceRowOverrides* rowOverrides,
                   std::span<const ECS::EntityHandle> historyCut)
{
    using Op = RenderExtractionParallelState::Op;
    out.op = Op::Drop;
    out.subCount = 0u;
    out.state = RenderableState::Drawn;
    out.keepsRow = false;
    out.hasFarSphere = false;

    // Membership digest term — accumulated for EVERY record BEFORE the readiness
    // gates below (so streaming/recompiling assets don't thrash probe rebakes).
    const uint64 digestTerm = RecordDigestTerm(rec, cr.digestHashCount);
    out.digestTerm = digestTerm;
    cr.digestPartial += digestTerm;

    MeshGPUHandle meshHandle(rec.meshRenderer.meshGpuHandleId);
    if (!meshHandle.IsValid())
    {
        out.state = RenderableState::WaitsForMesh;
        return;
    }
    const auto* meshEntry = meshReg.Find(meshHandle);
    if (!meshEntry)
    {
        out.state = RenderableState::PendingMesh;
        return;
    }

    const Material* material = nullptr;
    {
        const GameEngine::GUID matGuid = DrawnMaterialGuid(meshReg, rec.meshRenderer, meshEntry);
        if (matGuid.IsNull())
        {
            out.state = RenderableState::WaitsForMaterial;
            return;
        }
        material = matReg.Find(matGuid);
    }
    if (!material)
    {
        // The material can still load. A GUID whose asset was deleted from disk never resolves: PendingMaterialLoad of
        // the statistics shows it.
        out.state = RenderableState::PendingMaterial;
        out.keepsRow = RowDrawsMesh(rec.meshGpu, *meshEntry);
        return;
    }
    if (!material->GetGraphicsPipelineId().IsValid())
    {
        out.state = RenderableState::PendingPipeline;
        out.keepsRow = RowDrawsMesh(rec.meshGpu, *meshEntry);
        return;
    }

    // An override replaces the row's mesh row and gives the row a far sphere (InstanceRowOverrides). The row keeps the
    // entity's own sphere and bias, and the material that the entity's own mesh resolves.
    const InstanceRowOverride* rowOverride = rowOverrides ? rowOverrides->Find(rec.entity) : nullptr;
    const MeshGPUEntry* overrideEntry = rowOverride ? meshReg.Find(rowOverride->Mesh) : nullptr;
    if (overrideEntry)
    {
        meshHandle = rowOverride->Mesh;
        meshEntry = overrideEntry;
    }
    else
    {
        rowOverride = nullptr;
    }
    const bool hasBounds = rec.hasBounds;
    const Vector3 boundsCenter = rec.bounds.Box.center;
    const float lodBias = rec.lodBias;

    // MeshRenderer requires MeshGPUData (MeshRenderer.h), so every record
    // carries one from the entity's creation.
    Components::MeshGPUData* meshGpu = rec.meshGpu;
    assert(meshGpu && "A MeshRenderer entity without MeshGPUData: the requirement in MeshRenderer.h was bypassed");
    if (!meshGpu)
        return;
    // A reset may leave a derived component without a backing row. Re-enter
    // the existing Add path before reading either its layer or transform.
    if (meshGpu->instanceIndex != GPUScene::kInvalidInstanceIndex &&
        meshGpu->instanceIndex >= scene.GetInstances().size())
        meshGpu->instanceIndex = GPUScene::kInvalidInstanceIndex;

    const uint32 mshIdx = meshEntry->gpuMeshIndex;
    const uint32 matIdx = material->GetGpuSceneMaterialIndex();
    if (mshIdx == 0xFFFFFFFFu || matIdx == 0xFFFFFFFFu)
    {
        // GPU index still the sentinel: asset not GPU-resident yet (E8; this
        // shape covers sentinel->valid mesh re-registers, correctness F2).
        out.state = RenderableState::PendingGpuIndex;
        out.keepsRow = RowDrawsMesh(meshGpu, *meshEntry);
        return;
    }

    uint32 flags = ComputeInstanceFlags(rec.meshRenderer.shadowCasting,
                                        !hasBounds || rec.bounds.CastShadows,
                                        rec.meshRenderer.receiveShadows,
                                        rs.Materials().GetMaterialDepthClass(matIdx),
                                        material->IsDoubleSided(),
                                        IsOrderDependentBlendMaterial(*material),
                                        IsTransmissiveMaterial(*material),
                                        rec.giEmitter, rec.editorHidden,
                                        IsShadowDynamic(rec.skeletonId, *material), worldId);

    // The record carries TransformHistoryCut: `historyCut` is the sorted set of the tagged entities.
    const bool cut = IsHistoryCut(historyCut, rec.entity);
    // Bone-palette atlas offset (SkinDiag logging is intentionally omitted here —
    // it is env-gated diagnostics that would log unordered from workers).
    const SkinPaletteOffsets paletteOffsets =
        ResolveSkinPaletteOffsets(rec.skeletonId, rec.hasComputedPose, rec.runtimeId, cut,
                                  rs.GetGPUAnimationDataStore().GetPoseChoice());
    const uint32 skinPaletteOffset = paletteOffsets.Current;

    const float boundsRadius = hasBounds ? rec.bounds.Box.Radius() : -1.0f;
    flags |= CameraBoundsFlags(boundsRadius, rec.alwaysRefreshCarrier, *material);
    // Every payload input except the transform. Split out from the no-op
    // check because it also decides continuity: a rebuild caused by any of
    // these breaks the instance's frame-to-frame continuity (the payload the
    // previous frame rendered with is not the payload this one renders with),
    // whereas a transform-only rebuild does not — prevTransform carries that
    // history exactly. The sector is a function of the transform, so it is not
    // in this list. The upload sequence is what sees an in-place mesh
    // reload: the handle and the mesh row survive it, the geometry does not.
    const bool nonTransformInputsUnchanged =
        meshGpu->instanceIndex != GPUScene::kInvalidInstanceIndex &&
        meshGpu->meshIndex == mshIdx &&
        meshGpu->materialIndex == matIdx &&
        meshGpu->LastMeshUploadSequence == meshEntry->uploadSeq &&
        meshGpu->LastFlags == flags &&
        scene.GetInstances()[meshGpu->instanceIndex].renderLayerMask == rec.meshRenderer.RenderLayers.Bits &&
        scene.GetInstances()[meshGpu->instanceIndex].normalMatrixCol1.w == meshReg.PoseReachOf(*meshEntry) &&
        meshGpu->LastSkinPaletteOffset == skinPaletteOffset &&
        meshGpu->LastLodBias == lodBias &&
        meshGpu->LastRuntimeId == rec.runtimeId &&
        meshGpu->LastBoundsRadius == boundsRadius &&
        (!hasBounds ||
         (meshGpu->LastBoundsCenter[0] == boundsCenter.x &&
          meshGpu->LastBoundsCenter[1] == boundsCenter.y &&
          meshGpu->LastBoundsCenter[2] == boundsCenter.z));
    const bool instanceUnchanged =
        nonTransformInputsUnchanged &&
        // Stopped mover: force ONE settle rebuild (prev := current), but only
        // on the first run of a new feed window (see allowPrevSettle).
        // A cut row that still carries motion is rebuilt on a re-run too (the editor's passive refresh).
        !((allowPrevSettle || cut) && meshGpu->LastPrevDiffers) &&
        meshGpu->LastTransformVersion == rec.worldTransform.Version;

#ifdef _DEBUG
    // Version-contract tripwire. The read of GPUScene here happens during the
    // parallel phase; it is safe because no thread WRITES GPUScene in prepare
    // (§2.3). The warn-once guard is atomic so concurrent chunks can't tear it.
    Mathematics::Vector3Int tripwireSector;
    if (instanceUnchanged &&
        std::memcmp(scene.GetInstances()[meshGpu->instanceIndex].transform.Data(),
                    GameEngine::Engine::Renderer::SectorLocalMatrix(rec.worldTransform, tripwireSector).Data(),
                    sizeof(float) * 16u) != 0)
    {
        static std::atomic<bool> s_VersionContractWarned{false};
        if (!s_VersionContractWarned.exchange(true, std::memory_order_relaxed))
        {
            Logger::Log::Error(
                "RenderExtraction: WorldTransform changed without a Version bump "
                "(entity={}) — it will render at a stale transform. See the direct-writer "
                "contract in Transform.h.",
                rec.entity.ToString());
        }
    }
#endif

    out.meshGpu = meshGpu;
    out.meshHandle = meshHandle;
    out.material = material;
    out.flags = flags;
    out.renderLayerMask = rec.meshRenderer.RenderLayers;
    out.skinPaletteOffset = paletteOffsets.Current;
    out.prevSkinPaletteOffset = paletteOffsets.Previous;
    if (rowOverride)
    {
        Mathematics::Vector3Int farSector;
        out.farSphere =
            MakeFarSphere(GameEngine::Engine::Renderer::SectorLocalMatrix(rec.worldTransform, farSector),
                          rowOverride->FarCenter, rowOverride->FarRadius, rowOverride->FarLodBias);
        out.hasFarSphere = true;
    }

    if (instanceUnchanged)
    {
        ++cr.skippedCount;
        out.op = Op::Skip;
        out.stableInstanceIndex = meshGpu->instanceIndex;
        const std::size_t emittedBefore = cr.subs.size();
        EmitSubmissions(cr.subs, matchingViews, meshHandle, material,
                        meshGpu->instanceIndex, flags, rec.meshRenderer.RenderLayers);
        out.subCount = static_cast<uint32>(cr.subs.size() - emittedBefore);
        return;
    }

    // Rebuild: compute the GPUInstance payload (pure f(rec) — legal in prepare
    // even for a null meshGpu, CONC-F2). Motion-vector history: last frame's
    // transform still sits in the GPUScene CPU mirror (prepare only READS the
    // scene, §2.3 — the same guarantee the tripwire above relies on). A sector
    // change moves that matrix into the new sector, so the motion vector holds.
    ++cr.rebuildCount;
    Mathematics::Vector3Int sector;
    const Mathematics::Matrix4x4 localMatrix =
        GameEngine::Engine::Renderer::SectorLocalMatrix(rec.worldTransform, sector);
    // A new row, a tombstoned row and a cut row have no history: the current matrix is the previous one.
    const bool hasHistory = meshGpu->instanceIndex != GPUScene::kInvalidInstanceIndex &&
                            meshGpu->meshIndex != kNoMeshRow && !cut;
    const Mathematics::Matrix4x4 prevMatrix =
        hasHistory ? LastFrameMatrix(scene.GetInstances()[meshGpu->instanceIndex].transform, *meshGpu, sector)
                   : localMatrix;
    const int32 secX = sector.x;
    const int32 secY = sector.y;
    const int32 secZ = sector.z;
    BuildGpuInstancePayload(out.payload, localMatrix, prevMatrix, hasBounds,
                            boundsCenter, boundsRadius, mshIdx, matIdx, flags,
                            lodBias, meshReg.PoseReachOf(*meshEntry), skinPaletteOffset, rec.runtimeId, secX, secY, secZ,
                            rec.meshRenderer.RenderLayers);
    const bool prevDiffers = PayloadPrevDiffers(out.payload);

    if (meshGpu->instanceIndex == GPUScene::kInvalidInstanceIndex)
    {
        // Component present but no GPUScene slot yet: defer AddInstance + emission
        // (index unknown until apply). Last* caches are per-entity disjoint, so
        // writing them here is safe.
        out.op = Op::Add;
        WriteLastCaches(*meshGpu, mshIdx, matIdx, meshEntry->uploadSeq,
                        rec.worldTransform.Version, flags, skinPaletteOffset, lodBias,
                        rec.runtimeId, boundsCenter, boundsRadius, secX, secY, secZ,
                        prevDiffers);
        return;
    }
    out.op = Op::Update;
    out.stableInstanceIndex = meshGpu->instanceIndex;
    // A slot that keeps its tenant but changes what it renders: the serial
    // apply moves the continuity stamp (GPUScene is read-only in prepare).
    out.continuityBreak = !nonTransformInputsUnchanged;
    out.meshUploaded = meshGpu->LastMeshUploadSequence != meshEntry->uploadSeq;
    WriteLastCaches(*meshGpu, mshIdx, matIdx, meshEntry->uploadSeq, rec.worldTransform.Version,
                    flags, skinPaletteOffset, lodBias, rec.runtimeId, boundsCenter,
                    boundsRadius, secX, secY, secZ, prevDiffers);
    const std::size_t emittedBefore = cr.subs.size();
    EmitSubmissions(cr.subs, matchingViews, meshHandle, material,
                    meshGpu->instanceIndex, flags, rec.meshRenderer.RenderLayers);
    out.subCount = static_cast<uint32>(cr.subs.size() - emittedBefore);
}

// A2.1 parallel PROCESS: fork the pure per-record prepare over m_Records index
// ranges (one ParallelFor unit per chunk, legal on a worker), then a serial
// apply that performs every GPUScene mutation and merges the per-chunk
// accumulators in record order (D6).
// The fork-join chunk plan both extraction lanes use: about kChunksPerWorker
// chunks per worker, so idle workers steal when per-item cost is uneven, and
// never under kMinChunkItems, so small inputs do not over-split (the same
// order of magnitude as Query::Parallel's MinBatchSizeDefault). A null pool
// plans for one worker.
struct ChunkPlan
{
    std::size_t Workers = 1;
    std::size_t ChunkSize = 0;
    std::size_t ChunkCount = 0;
};

ChunkPlan PlanChunks(JobSystem::WorkStealingThreadPool* js, std::size_t count)
{
    constexpr std::size_t kChunksPerWorker = 4;
    constexpr std::size_t kMinChunkItems = 1000;
    ChunkPlan plan;
    plan.Workers = js ? std::max<std::size_t>(1, js->GetWorkerCount()) : 1;
    const std::size_t targetChunks = plan.Workers * kChunksPerWorker;
    plan.ChunkSize = std::max(kMinChunkItems, (count + targetChunks - 1) / targetChunks);
    plan.ChunkCount = (count + plan.ChunkSize - 1) / plan.ChunkSize;
    return plan;
}

// Runs body(begin, end) over [0, count) as fork-join chunks on `js` when the
// plan has more than one chunk, inline otherwise; legal from a pool worker.
void ForkJoinRanges(JobSystem::WorkStealingThreadPool* js, std::size_t count,
                    FunctionRef<void(std::size_t begin, std::size_t end)> body)
{
    if (count == 0)
        return;
    const ChunkPlan plan = PlanChunks(js, count);
    if (!js || plan.ChunkCount < 2)
    {
        body(0, count);
        return;
    }
    const auto runChunk = [&body, &plan, count](std::size_t c)
    {
        const std::size_t begin = c * plan.ChunkSize;
        body(begin, std::min(begin + plan.ChunkSize, count));
    };
    JobSystem::ParallelForOptions options;
    options.Helpers = plan.Workers;
    JobSystem::ParallelFor(js, plan.ChunkCount, runChunk, options);
}

// Resolves handles [begin, end) into their reads. GetComponentsBatch takes
// the world's shared lock and writes only its own output range, so disjoint
// ranges run concurrently.
void ResolveDirtyReads(const ECS::World& world, std::span<const ECS::EntityHandle> handles,
                       std::span<RenderExtractionParallelState::DirtyRead> reads, std::size_t begin,
                       std::size_t end)
{
    world.GetComponentsBatch<Components::WorldTransform, Components::MeshGPUData,
                             Components::MeshRenderer>(handles.subspan(begin, end - begin),
                                                       reads.subspan(begin, end - begin));
}

// A row whose only change is its transform keeps the last mesh, material and local bounds.
void BuildMovedInstance(GPUInstance& payload, const GPUInstance& previous, const Components::WorldTransform& wt,
                        Components::MeshGPUData& meshGpu, const Components::MeshRenderer& renderer, bool cut)
{
    const bool hasBounds = meshGpu.LastBoundsRadius >= 0.0f; // -1 = extracted without bounds
    Mathematics::Vector3Int sector;
    const Mathematics::Matrix4x4 localMatrix = GameEngine::Engine::Renderer::SectorLocalMatrix(wt, sector);
    const Mathematics::Matrix4x4 prevMatrix =
        cut ? localMatrix : LastFrameMatrix(previous.transform, meshGpu, sector);
    BuildGpuInstancePayload(payload, localMatrix, prevMatrix, hasBounds,
                            Vector3(meshGpu.LastBoundsCenter[0], meshGpu.LastBoundsCenter[1],
                                    meshGpu.LastBoundsCenter[2]),
                            meshGpu.LastBoundsRadius,
                            meshGpu.meshIndex, meshGpu.materialIndex, meshGpu.LastFlags,
                            meshGpu.LastLodBias, previous.normalMatrixCol1.w, meshGpu.LastSkinPaletteOffset,
                            meshGpu.LastRuntimeId, sector.x, sector.y, sector.z, renderer.RenderLayers);
    meshGpu.LastTransformVersion = wt.Version;
    meshGpu.LastSectorX = sector.x;
    meshGpu.LastSectorY = sector.y;
    meshGpu.LastSectorZ = sector.z;
    meshGpu.LastPrevDiffers = PayloadPrevDiffers(payload);
}

// The patch lane's per-write build for writes [begin, end): the GPUScene row
// from the fresh WorldTransform and the entity's Last* caches, and, when its
// prevTransform differs, its frame-mover record. Skinned entities never reach
// this lane (every one is an always-refresh member), so no mover carries a pose
// delta or a previous palette. Reads GPUScene rows (the previous transform) and
// writes only the writes' own slots and their entities' MeshGPUData, so
// disjoint ranges run concurrently; GPUScene is not written here.
void BuildPatchedInstances(std::span<const RenderExtractionParallelState::DirtyRead> reads,
                           std::span<const ECS::EntityHandle> handles, // index-aligned with `reads`
                           std::span<const ECS::EntityHandle> historyCut, // a cut handle has no history
                           const GPUScene& scene, std::span<GPUScene::InstanceWrite> writes,
                           std::span<uint8_t> isMover,
                           std::span<RenderServices::FrameMoverRecord> moverRecords,
                           std::size_t begin, std::size_t end)
{
    const std::vector<GPUInstance>& rows = scene.GetInstances();
    for (std::size_t i = begin; i < end; ++i)
    {
        const auto& [wt, mgRead, mr] = reads[i];
        // Granted before the build (StampComponentWriteBatch); see PatchDirtyInstances.
        auto* meshGpu = const_cast<Components::MeshGPUData*>(mgRead);
        // Every non-transform GPUInstance input lives in the Last* caches
        // (D2); their inputs either escalate (E5/E6/E7) or live in the
        // always-refresh subset, so on a fast frame they are current.
        GPUScene::InstanceWrite& write = writes[i];
        write.InstanceIndex = meshGpu->instanceIndex;
        BuildMovedInstance(write.Instance, rows[write.InstanceIndex], *wt, *meshGpu, *mr,
                           IsHistoryCut(historyCut, handles[i]));
        isMover[i] = meshGpu->LastPrevDiffers ? 1u : 0u;
        if (isMover[i] != 0u)
            moverRecords[i] = {write.InstanceIndex, MeshGPUHandle(mr->meshGpuHandleId),
                               write.Instance.skinPaletteOffset,
                               RenderServices::kNoPreviousSkinPalette};
    }
}

// True when `sphere` differs from the far sphere of row `slot`. The far decision of the shadow slices reads it.
bool FarSphereChanges(const GPUScene& scene, uint32 slot, const GPUFarSphere& sphere)
{
    const std::vector<GPUFarSphere>& spheres = scene.GetFarSpheres();
    return slot >= spheres.size() || std::memcmp(&spheres[slot], &sphere, sizeof(GPUFarSphere)) != 0;
}

// The patch lane's far spheres: each moved row whose entity has an override takes the far sphere of its new matrix.
// `entities` is index-aligned with `writes`.
void SetMovedFarSpheres(GPUScene& scene, std::span<const GPUScene::InstanceWrite> writes,
                        std::span<const ECS::EntityHandle> entities, const InstanceRowOverrides* rowOverrides)
{
    if (rowOverrides == nullptr)
        return;
    for (std::size_t i = 0; i < writes.size(); ++i)
        if (const InstanceRowOverride* rowOverride = rowOverrides->Find(entities[i]))
            scene.SetInstanceFarSphere(writes[i].InstanceIndex,
                                       MakeFarSphere(writes[i].Instance.transform, rowOverride->FarCenter,
                                                     rowOverride->FarRadius, rowOverride->FarLodBias));
}

void ProcessRecordsParallel(
    ECS::World& world, GPUScene& scene, RenderServices& rs, uint64 worldId,
    const std::vector<const ViewDesc*>& matchingViews,
    MeshGPURegistry& meshReg, MaterialRegistry& matReg,
    const std::vector<WorldRenderableRecord>& records,
    std::vector<WorldSubmissionRecord>& submissions,
    RenderExtractionParallelState& state,
    uint64& contentDigest, uint32_t& digestTermsHashed, uint32_t& rebuildCount, uint32_t& skippedCount,
    double& prepareMs, double& applyMs, bool allowPrevSettle, const InstanceRowOverrides* rowOverrides,
    std::span<const ECS::EntityHandle> historyCut,
    FunctionRef<void(uint32 slot, bool recentlyChanged, const GPUInstance& previous, const GPUInstance& current,
                     RecentlyChangedCasters::RowWrite write, bool changedOutsideRow)>
        trackRowWrite)
{
    using Op = RenderExtractionParallelState::Op;
    using PrepClock = std::chrono::steady_clock;
    const auto elapsed = [](PrepClock::time_point a, PrepClock::time_point b)
    { return std::chrono::duration<double, std::milli>(b - a).count(); };

    const std::size_t recCount = records.size();

    // Chunking: PlanChunks, shared with the patch lane (rebuild cost is
    // unevenly distributed across records, which is what the per-worker
    // chunk count is for).
    // World::GetJobSystem() is authoritative: non-null = fork on that pool,
    // null = deliberately serial (thumbnail/preview and bare test worlds run
    // the inline chunk below) — EngineCore is never consulted. The primary
    // world is wired at creation (EnsurePrimaryWorld) to the same engine pool
    // the SystemManager dispatched THIS extraction on (RenderingLoop::Initialize
    // → EngineCore::GetJobSystem); the fork claims chunks on that pool from
    // whichever thread runs this extraction, a worker included.
    auto* js = world.GetJobSystem();
    const ChunkPlan plan = PlanChunks(js, recCount);
    const std::size_t workers = plan.Workers;
    const std::size_t chunkSize = plan.ChunkSize;
    const std::size_t numChunks = plan.ChunkCount;

    // §7 Q2 diagnostic (logged once per process): does extraction fork from a
    // worker (one worker fewer to help, contending with sibling wave systems) or
    // the main thread (every worker free to help)? This is the single fact that
    // attributes a failed prepare speedup, so it is worth one line at process
    // start.
    {
        static std::atomic<bool> s_LoggedWorkerContext{false};
        // Latch on the first world that actually forks (numChunks > 1), so
        // previews/thumbnails — tiny worlds that run a single inline chunk and
        // may lack a job system — don't consume the once-per-process log.
        if (numChunks > 1 && !s_LoggedWorkerContext.exchange(true, std::memory_order_relaxed))
        {
            const std::size_t wid = js ? js->GetCurrentWorkerId()
                                       : std::numeric_limits<std::size_t>::max();
            const bool onWorker = js && wid != std::numeric_limits<std::size_t>::max();
            Logger::Log::Warning(
                "[A2.1] parallel prepare: jsNull={} onWorker={} workerId={} workers={} records={} chunks={} chunkSize={} forked={}",
                js ? 0 : 1, onWorker ? 1 : 0,
                onWorker ? static_cast<long long>(wid) : -1,
                workers, recCount, numChunks, chunkSize, (js && numChunks > 1) ? 1 : 0);
        }
    }

    // ---- PREPARE (parallel) ----
    const auto prepareStart = PrepClock::now();
    state.prepared.resize(recCount);
    state.chunks.resize(numChunks);
    for (std::size_t c = 0; c < numChunks; ++c)
    {
        auto& cr = state.chunks[c].Value;
        cr.digestPartial = 0u;
        cr.digestHashCount = 0u;
        cr.rebuildCount = 0u;
        cr.skippedCount = 0u;
        cr.subs.clear(); // retains capacity across frames
        const std::size_t begin = c * chunkSize;
        const std::size_t end = std::min(begin + chunkSize, recCount);
        cr.subs.reserve((end - begin) * std::max<std::size_t>(1, matchingViews.size()));
    }

    auto prepareChunk = [&](std::size_t c)
    {
        const std::size_t begin = c * chunkSize;
        const std::size_t end = std::min(begin + chunkSize, recCount);
        auto& cr = state.chunks[c].Value;
        for (std::size_t i = begin; i < end; ++i)
            PrepareRecord(records[i], state.prepared[i], cr, meshReg, matReg,
                          matchingViews, rs, worldId, scene, allowPrevSettle, rowOverrides,
                          historyCut);
    };

#ifdef _DEBUG
    const std::size_t capBefore = scene.GetInstances().capacity();
#endif

    JobSystem::ParallelFor(js, numChunks, prepareChunk);

#ifdef _DEBUG
    // R3: prepare defers every AddInstance to apply, so the instance buffer must
    // not have reallocated under the concurrent readers.
    assert(scene.GetInstances().capacity() == capBefore &&
           "GPUScene instance buffer reallocated during parallel prepare");
#endif
    prepareMs = elapsed(prepareStart, PrepClock::now());

    // ---- APPLY (serial, record order) ----
    const auto applyStart = PrepClock::now();
    for (const auto& [cr] : state.chunks)
    {
        contentDigest += cr.digestPartial;
        digestTermsHashed += cr.digestHashCount;
        rebuildCount += cr.rebuildCount;
        skippedCount += cr.skippedCount;
    }

    // Submissions leave in record order, each record's in place: a new
    // instance's (emitted here, once AddInstance gave it a slot) beside its
    // neighbours' (emitted in prepare), so a spawn frame emits the same order
    // a still frame replays. That order is the slot order wherever slots were
    // handed out in record order, which keeps the compat lists' per-frame sort
    // (CpuDrawStreamBuilder::EmitLists) cheap after a spawn, and it is the
    // order sorted transparency breaks depth ties on (SortedTransparentRuns).
    // Prepare filled chunk c's list with records [c * chunkSize, ...) in
    // order, so a chunk's cursor ends exactly at the end of its list.
    std::size_t spliceChunk = 0;
    std::size_t spliceCursor = 0;
    for (std::size_t i = 0; i < recCount; ++i)
    {
        auto& prep = state.prepared[i];
        if (const std::size_t chunk = i / chunkSize; chunk != spliceChunk)
        {
            assert(spliceCursor == state.chunks[spliceChunk].Value.subs.size() &&
                   "the apply's splice left submissions of a prepare chunk unread");
            spliceChunk = chunk;
            spliceCursor = 0;
        }
        if (prep.subCount != 0u)
        {
            const auto& chunkSubs = state.chunks[spliceChunk].Value.subs;
            const auto first = chunkSubs.begin() + static_cast<std::ptrdiff_t>(spliceCursor);
            submissions.insert(submissions.end(), first, first + prep.subCount);
            spliceCursor += prep.subCount;
        }
        switch (prep.op)
        {
        case Op::Drop:
            if (Components::MeshGPUData* const meshGpu = records[i].meshGpu;
                meshGpu && !prep.keepsRow && meshGpu->meshIndex != kNoMeshRow)
                state.emptyRenderers.push_back(meshGpu);
            break;
        case Op::Skip:
            // Skip already emitted its submissions (stable index) in prepare. A deforming character lands here too:
            // its row and palette offset stay (a runtime keeps its atlas range while it publishes), yet the pose
            // moves. Without this mover the motion-vector pass misses the common in-place-animating case.
            if (prep.skinPaletteOffset != 0u)
                state.frameMovers.push_back({prep.stableInstanceIndex, prep.meshHandle,
                                             prep.skinPaletteOffset, prep.prevSkinPaletteOffset});
            if (prep.hasFarSphere)
                scene.SetInstanceFarSphere(prep.stableInstanceIndex, prep.farSphere);
            break;
        case Op::Update:
        {
            const GPUInstance& previous = scene.GetInstances()[prep.stableInstanceIndex];
            // A cleared row holds no pose: the part comes back as a new row, named at its own bounds.
            const bool cleared = previous.meshIndex == kNoMeshRow;
            const bool changedOutsideRow =
                prep.meshUploaded ||
                (prep.hasFarSphere && FarSphereChanges(scene, prep.stableInstanceIndex, prep.farSphere));
            const bool recentlyChanged =
                RecentlyChangedCasters::MarkChanged(prep.payload, changedOutsideRow || cleared ? nullptr : &previous);
            trackRowWrite(prep.stableInstanceIndex, recentlyChanged, cleared ? prep.payload : previous, prep.payload,
                          cleared ? RecentlyChangedCasters::RowWrite::Add : RecentlyChangedCasters::RowWrite::Update,
                          changedOutsideRow);
            scene.UpdateInstance(prep.stableInstanceIndex, prep.payload);
            if (prep.hasFarSphere)
                scene.SetInstanceFarSphere(prep.stableInstanceIndex, prep.farSphere);
            if (prep.continuityBreak)
                scene.BumpInstanceContinuityStamp(prep.stableInstanceIndex);
            // Object motion, pose deformation, or both -> the TAA movers pass
            // draws it this frame.
            if (prep.skinPaletteOffset != 0u || PayloadPrevDiffers(prep.payload))
                state.frameMovers.push_back({prep.stableInstanceIndex, prep.meshHandle,
                                             prep.skinPaletteOffset, prep.prevSkinPaletteOffset});
            break;
        }
        case Op::Add:
        {
            // A new row is its own previous row: a new caster is named at its first bounds.
            const bool recentlyChanged = RecentlyChangedCasters::MarkChanged(prep.payload, nullptr);
            prep.meshGpu->instanceIndex = scene.AddInstance(prep.payload);
            // The scene holds its row limit: the renderer stays slotless and gets no submission.
            if (prep.meshGpu->instanceIndex == GPUScene::kInvalidInstanceIndex)
            {
                prep.state = RenderableState::Refused;
                break;
            }
            trackRowWrite(prep.meshGpu->instanceIndex, recentlyChanged, prep.payload, prep.payload,
                          RecentlyChangedCasters::RowWrite::Add, false);
            if (prep.hasFarSphere)
                scene.SetInstanceFarSphere(prep.meshGpu->instanceIndex, prep.farSphere);
            EmitSubmissions(submissions, matchingViews, prep.meshHandle, prep.material,
                            prep.meshGpu->instanceIndex, prep.flags, prep.renderLayerMask);
            break;
        }
        }
    }
    assert((recCount == 0 || spliceCursor == state.chunks[spliceChunk].Value.subs.size()) &&
           "the apply's splice left submissions of the last prepare chunk unread");

    applyMs = elapsed(applyStart, PrepClock::now());
}

// True when what a pending renderable lacked is here. It reads the registries and not a signal, so no writer can be
// missed. A pose has no such test: it can come in any frame.
bool HasWhatItWaitedFor(const UndrawnRenderables::Entry& entry, const MeshGPURegistry& meshes,
                        const MaterialRegistry& materials)
{
    if (entry.State == RenderableState::PendingPose)
        return true;
    if (!IsPending(entry.State))
        return false;
    const MeshGPUEntry* const mesh = meshes.Find(entry.Mesh);
    if (entry.State == RenderableState::PendingMesh)
        return mesh != nullptr;
    const Material* const material = materials.Find(entry.Material);
    if (entry.State == RenderableState::PendingMaterial)
        return material != nullptr;
    if (entry.State == RenderableState::PendingPipeline)
        return material != nullptr && material->GetGraphicsPipelineId().IsValid();
    return mesh != nullptr && mesh->gpuMeshIndex != kNoMeshRow && material != nullptr &&
           material->GetGpuSceneMaterialIndex() != Material::kInvalidSSBOIndex;
}

// With the extraction diagnostics on: what a full pass submitted and could not draw, when it differs from the last line.
void LogUndrawnCounts(std::size_t submissions, const UndrawnRenderables& undrawn)
{
    struct Counts
    {
        std::size_t Submissions = 0;
        uint32 NoMeshHandle = 0;
        uint32 NoMesh = 0;
        uint32 NoMaterialGuid = 0;
        uint32 NoMaterial = 0;
        uint32 NoPipeline = 0;
        bool operator==(const Counts&) const = default;
    };
    static thread_local Counts s_Last{};
    const Counts counts{submissions,
                        undrawn.Count(RenderableState::WaitsForMesh),
                        undrawn.Count(RenderableState::PendingMesh),
                        undrawn.Count(RenderableState::WaitsForMaterial),
                        undrawn.Count(RenderableState::PendingMaterial),
                        undrawn.Count(RenderableState::PendingPipeline)};
    if (counts == s_Last)
        return;
    s_Last = counts;
    Logger::Log::Info("RenderExtraction: submissions={} skipMeshHandle={} skipMeshEntry={} skipMatGuid={} "
                      "skipMatFound={} skipPipeline={} (changed)",
                      counts.Submissions, counts.NoMeshHandle, counts.NoMesh, counts.NoMaterialGuid,
                      counts.NoMaterial, counts.NoPipeline);
}

// True when the structural delta lane covers every reason. It then checks its own records (RunStructuralDelta).
constexpr bool IsCoveredByDeltaLane(uint32 reasons)
{
    using enum RenderExtractionSystem::EscalationReason;
    constexpr uint32 kCovered = kEscalationStructuralChange | kEscalationProbeMeshRenderer |
                                kEscalationProbeLocalBounds | kEscalationProbeLodGroup | kEscalationProbeGIEmitter |
                                kEscalationMeshReload | kEscalationPendingTransient | kEscalationFreeRow;
    return (reasons & ~kCovered) == 0u;
}

} // namespace

RenderExtractionSystem::RenderExtractionSystem(RenderServices* renderServices)
    : m_RenderServices(renderServices)
{
    m_ParallelState = std::make_unique<RenderExtractionParallelState>();
    m_ChangedCasterSpheres.reserve(kReservedCasterChanges);
    m_PosedCasterSpheres.reserve(kReservedCasterChanges);
}

RenderExtractionSystem::RenderExtractionSystem(RenderServices* renderServices, std::shared_ptr<Particles::ParticleWorldState> particles)
    : RenderExtractionSystem(renderServices)
{
    m_Particles.SetSimulationState(std::move(particles));
}

void RenderExtractionSystem::RequestFullExtractionNextFrame()
{
    if (m_RenderServices)
        m_RenderServices->RequestHlodResidencyExtraction();
}

// Out of line to anchor the vtable; ParticleExtraction's destructor releases
// the particle upload buffers.
RenderExtractionSystem::~RenderExtractionSystem() = default;

namespace
{
constexpr float kDominantWeightEpsilon = 1e-4f;

bool ComputeSpatialWeight(const PostProcessExtractedVolume& vol, const Rendering::CameraData* camera,
                          float& outSpatialWeight)
{
    outSpatialWeight = 1.0f;
    if (vol.IsGlobal)
        return true;
    if (!camera || !vol.ValidSpatial)
        return false;

    const Mathematics::Vector3 eye = CameraEyeRelativeToOrigin(*camera);
    const Mathematics::Vector3 center = ViewRelativePoint(*camera, vol.Center);
    const float vx = eye.x - center.x;
    const float vy = eye.y - center.y;
    const float vz = eye.z - center.z;

    const float lx = vx * vol.AxisX[0] + vy * vol.AxisX[1] + vz * vol.AxisX[2];
    const float ly = vx * vol.AxisY[0] + vy * vol.AxisY[1] + vz * vol.AxisY[2];
    const float lz = vx * vol.AxisZ[0] + vy * vol.AxisZ[1] + vz * vol.AxisZ[2];

    const float hx = vol.HalfExtents[0];
    const float hy = vol.HalfExtents[1];
    const float hz = vol.HalfExtents[2];

    float dist = 0.0f;
    const auto shape = static_cast<GameEngine::Components::PostProcessVolumeShape>(vol.Shape);
    if (shape == GameEngine::Components::PostProcessVolumeShape::Sphere)
    {
        const float k1x = lx / hx, k1y = ly / hy, k1z = lz / hz;
        const float k1 = std::sqrt(k1x * k1x + k1y * k1y + k1z * k1z);
        const float k2x = lx / (hx * hx);
        const float k2y = ly / (hy * hy);
        const float k2z = lz / (hz * hz);
        const float k2 = std::sqrt(k2x * k2x + k2y * k2y + k2z * k2z);
        dist = std::max(0.0f, k1 > 0.0f && k2 > 0.0f ? k1 * (k1 - 1.0f) / k2 : 0.0f);
    }
    else if (shape == GameEngine::Components::PostProcessVolumeShape::Capsule ||
             shape == GameEngine::Components::PostProcessVolumeShape::Cylinder)
    {
        // Volume local Y is capsule/cylinder axis.
        const float radial = std::max(hx, hz);
        const float halfHeight = hy;
        const float axisCore = std::max(0.0f, halfHeight - radial);
        const float qx = lx;
        const float qy = std::fabs(ly) - axisCore;
        const float qz = lz;
        const float qLen = std::sqrt(qx * qx + qz * qz);
        if (shape == GameEngine::Components::PostProcessVolumeShape::Capsule)
        {
            const float dx = qLen;
            const float dy = std::max(qy, 0.0f);
            dist = std::max(0.0f, std::sqrt(dx * dx + dy * dy) - radial);
        }
        else
        {
            const float dx = qLen - radial;
            const float dy = std::max(qy, 0.0f);
            dist = std::max(dx, 0.0f);
            if (dy > 0.0f)
                dist = std::sqrt(std::max(0.0f, dx) * std::max(0.0f, dx) + dy * dy);
        }
    }
    else
    {
        const float dx = std::max(0.0f, std::fabs(lx) - hx);
        const float dy = std::max(0.0f, std::fabs(ly) - hy);
        const float dz = std::max(0.0f, std::fabs(lz) - hz);
        dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    const float blend = std::max(0.0f, vol.BlendDistance);
    if (dist <= 0.0f)
    {
        outSpatialWeight = 1.0f;
        return true;
    }
    if (blend <= 0.0f || dist >= blend)
        return false;

    const float t = 1.0f - (dist / blend);
    outSpatialWeight = t * t * (3.0f - 2.0f * t);
    return true;
}

// Blends only the volumetric-fog block (plus the shared glow block the volume
// authored) of fogSettings over base.
PostProcessSettings BlendOnlyVolumetricFog(const PostProcessSettings& base,
                                           const PostProcessSettings& fogSettings, float weight)
{
    using GameEngine::Rendering::SettingsBlendGroup;
    PostProcessSettings fogOnly = base;
    CopySettingsGroup(fogOnly, fogSettings, SettingsBlendGroup::VolumetricFog);
    CopySettingsGroup(fogOnly, fogSettings, SettingsBlendGroup::FogGlow);
    SettingsBlendGroupMask groups = SettingsBlendGroupMask::None();
    groups.Set(SettingsBlendGroup::VolumetricFog, true);
    return BlendPostProcessSettings(base, fogOnly, weight, groups);
}

PostProcessSettings BlendOnlyHeightFog(const PostProcessSettings& base,
                                       const PostProcessSettings& fogSettings, float weight,
                                       bool includeSharedGlow)
{
    using GameEngine::Rendering::SettingsBlendGroup;
    PostProcessSettings heightFogOnly = base;
    CopySettingsGroup(heightFogOnly, fogSettings, SettingsBlendGroup::HeightFog);
    if (includeSharedGlow)
        CopySettingsGroup(heightFogOnly, fogSettings, SettingsBlendGroup::FogGlow);
    SettingsBlendGroupMask groups = SettingsBlendGroupMask::None();
    groups.Set(SettingsBlendGroup::HeightFog, true);
    return BlendPostProcessSettings(base, heightFogOnly, weight, groups);
}

// The groups a volume contributes to the spatial blend. Height fog is
// screen-space and blends separately at volume weight (BlendOnlyHeightFog).
SettingsBlendGroupMask SpatialBlendGroups(const PostProcessExtractedVolume& volume)
{
    using GameEngine::Rendering::SettingsBlendGroup;
    SettingsBlendGroupMask groups = SettingsBlendGroupMask::None();
    groups.Set(SettingsBlendGroup::ColorGrade, volume.HasColorGrade);
    groups.Set(SettingsBlendGroup::VolumetricFog, volume.HasVolumetricFog);
    groups.Set(SettingsBlendGroup::AtmosphericCloud, volume.HasAtmosphericCloud);
    groups.Set(SettingsBlendGroup::VolumetricClouds, volume.HasVolumetricClouds);
    groups.Set(SettingsBlendGroup::AmbientOcclusion, volume.HasAmbientOcclusion);
    return groups;
}

// Highest priority wins; equal priority goes to the heavier (or later, on a
// tie) volume. Discrete state follows the dominant volume so crossing a blend
// boundary never pops between two volumes' values.
struct DominantVolume
{
    const PostProcessExtractedVolume* Volume = nullptr;
    float Weight = 0.0f;
    int32 Priority = std::numeric_limits<int32>::min();

    void Consider(const PostProcessExtractedVolume& volume, float weight)
    {
        if (weight <= kDominantWeightEpsilon)
            return;
        if (Volume && (volume.Priority < Priority || (volume.Priority == Priority && weight < Weight)))
            return;
        Volume = &volume;
        Priority = volume.Priority;
        Weight = weight;
    }
};

struct ResolvedVolumeStack
{
    PostProcessSettings Settings{};
    // The local fog volumes, in the storage that the caller gives to ResolveVolumeStack.
    std::span<const VolumetricFogLocalVolume> FogVolumes;
    // True when at least one volume blended into Settings.
    bool Any = false;
    // Dominant spatially contributing volume carrying a ShadowSettingsEffect.
    const PostProcessExtractedVolume* ShadowVolume = nullptr;
};

// Folds the volumes in priority order, as seen from the camera's eye, into one settings block.
// An empty order means the volumes already follow priority order.
// A camera layer mask skips volumes whose VolumeLayers do not intersect it.
// The local fog volumes go into `fogStorage`, as many as it holds; the result's list points into it.
ResolvedVolumeStack ResolveVolumeStack(std::span<const PostProcessExtractedVolume> volumes,
                                       std::span<const std::size_t> order,
                                       const Rendering::CameraData* camera,
                                       std::optional<RenderLayerMask> cameraVolumeLayers,
                                       std::span<VolumetricFogLocalVolume> fogStorage)
{
    ResolvedVolumeStack stack;
    std::size_t fogCount = 0;
    DominantVolume dominant;
    DominantVolume dominantCubeLut;
    DominantVolume dominantBloomLensDirt;
    DominantVolume dominantFog;
    DominantVolume dominantShadow;
    for (std::size_t i = 0; i < volumes.size(); ++i)
    {
        const auto& v = volumes[order.empty() ? i : order[i]];
        if (cameraVolumeLayers && !v.VolumeLayers.Intersects(*cameraVolumeLayers))
            continue;
        float spatialWeight = 1.0f;
        const bool spatialContributes = ComputeSpatialWeight(v, camera, spatialWeight);
        const float weight = v.BaseWeight * spatialWeight;
        if (spatialContributes)
        {
            stack.Settings = BlendPostProcessSettings(stack.Settings, v.Settings, weight, SpatialBlendGroups(v));
            stack.Any = true;
            dominant.Consider(v, weight);
            if (v.HasCubeLutAsset && v.Settings.LutIntensity > kDominantWeightEpsilon)
                dominantCubeLut.Consider(v, weight);
            if (v.HasBloomLensDirtAsset && v.Settings.BloomLensDirtEnabled != 0 &&
                v.Settings.BloomLensDirtIntensity > kDominantWeightEpsilon)
                dominantBloomLensDirt.Consider(v, weight);
            if (v.HasShadowSettings)
                dominantShadow.Consider(v, weight);
        }

        float fogWeight = spatialContributes ? weight : 0.0f;
        if (v.HasVolumetricFog && !spatialContributes && !v.IsGlobal && v.ValidSpatial)
        {
            fogWeight = v.BaseWeight;
            stack.Settings = BlendOnlyVolumetricFog(stack.Settings, v.Settings, fogWeight);
            stack.Any = true;
        }
        if (v.HasHeightFog && spatialContributes)
        {
            stack.Settings = BlendOnlyHeightFog(stack.Settings, v.Settings, weight, !v.HasVolumetricFog);
            stack.Any = true;
        }
        if (v.HasVolumetricFog && !v.IsGlobal && v.ValidSpatial && v.LocalFogVolume.enabled &&
            fogCount < fogStorage.size())
            fogStorage[fogCount++] = v.LocalFogVolume;
        if (v.HasVolumetricFog)
            dominantFog.Consider(v, fogWeight);
    }
    stack.FogVolumes = fogStorage.first(fogCount);

    PostProcessSettings& resolved = stack.Settings;
    if (stack.Any && dominant.Volume)
    {
        // Stack order is discrete; use the dominant active volume to avoid
        // threshold-driven order popping while crossing blend boundaries.
        resolved.CasStackOrder = dominant.Volume->Settings.CasStackOrder;
        if (dominantCubeLut.Volume)
        {
            resolved.LutStage = dominantCubeLut.Volume->Settings.LutStage;
            const auto& gd = dominantCubeLut.Volume->CubeLutAssetGuid.GetData();
            std::memcpy(resolved.LutAssetGuidWords, gd.data(), sizeof(resolved.LutAssetGuidWords));
        }
        else
        {
            resolved.LutStage = dominant.Volume->Settings.LutStage;
            resolved.LutAssetGuidWords[0] = 0;
            resolved.LutAssetGuidWords[1] = 0;
        }
    }
    if (dominantBloomLensDirt.Volume)
    {
        const auto& gd = dominantBloomLensDirt.Volume->BloomLensDirtAssetGuid.GetData();
        std::memcpy(resolved.BloomLensDirtAssetGuidWords, gd.data(),
                    sizeof(resolved.BloomLensDirtAssetGuidWords));
    }
    else
    {
        resolved.BloomLensDirtAssetGuidWords[0] = 0;
        resolved.BloomLensDirtAssetGuidWords[1] = 0;
    }
    // A local fog volume's bounds go on stack.FogVolumes; only the dominant volume's scope is a setting.
    if (dominantFog.Volume)
        resolved.VolumetricFogIsGlobal = dominantFog.Volume->IsGlobal ? 1 : 0;
    stack.ShadowVolume = dominantShadow.Volume;
    return stack;
}
} // namespace

void RenderExtractionSystem::ExtractPostProcessVolumes(ECS::World& world, uint64 worldId, RenderServices* rs)
{
    m_Volumes.clear();
    bool hasLayerlessVolume = false;

    // The registry's descriptors in registration order, read in place: the span
    // stays valid for the process lifetime, and reading it allocates nothing.
    const std::span<const GameEngine::Rendering::PostProcessEffectDescriptor* const> effects =
        GameEngine::Rendering::PostProcessEffectRegistry::AllDescriptors();
    const PostProcessExtractContext extractCtx = MakePostProcessExtractContext(world, rs);
    Pipeline::UndrawnEffects& undrawnEffects = rs->Spine().UndrawnEffects();

    world.Query<
             GameEngine::ECS::Read<GameEngine::Components::PostProcessVolume>,
             GameEngine::ECS::Read<GameEngine::Components::WorldTransform>>()
        .Each([&](GameEngine::ECS::EntityHandle eHandle,
                  const GameEngine::Components::PostProcessVolume& vol,
                  const GameEngine::Components::WorldTransform& xf)
              {
                  PostProcessExtractedVolume& ev = m_Volumes.emplace_back();
                  ev.Priority = vol.Priority;
                  ev.BaseWeight = vol.Weight;
                  ev.VolumeLayers = vol.VolumeLayers;
                  hasLayerlessVolume |= vol.VolumeLayers == RenderLayerMask::None();
                  ev.IsGlobal = vol.IsGlobal;
                  ev.Shape = static_cast<int32>(vol.Shape);
                  ev.BlendDistance = vol.BlendDistance;
                  ev.Center = xf.GetPosition();
                  // Exposure is not a volume property — it belongs to the camera (the sensor), applied
                  // per-view below, or to the world default for camera-less views. Volumes contribute
                  // only grading / tonemap / bloom / fog.
                  ev.Settings.Look           = static_cast<int32>(vol.Look);
                  ev.ValidSpatial = true;

                  const GameEngine::Mathematics::Vector3 ax(xf.Basis[0]);
                  const GameEngine::Mathematics::Vector3 ay(xf.Basis[1]);
                  const GameEngine::Mathematics::Vector3 az(xf.Basis[2]);
                  const float sx = std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
                  const float sy = std::sqrt(ay[0] * ay[0] + ay[1] * ay[1] + ay[2] * ay[2]);
                  const float sz = std::sqrt(az[0] * az[0] + az[1] * az[1] + az[2] * az[2]);
                  if (sx <= 0.0f || sy <= 0.0f || sz <= 0.0f)
                  {
                      ev.ValidSpatial = false;
                  }
                  else
                  {
                      const float invSx = 1.0f / sx;
                      const float invSy = 1.0f / sy;
                      const float invSz = 1.0f / sz;

                      ev.AxisX[0] = ax[0] * invSx; ev.AxisX[1] = ax[1] * invSx; ev.AxisX[2] = ax[2] * invSx;
                      ev.AxisY[0] = ay[0] * invSy; ev.AxisY[1] = ay[1] * invSy; ev.AxisY[2] = ay[2] * invSy;
                      ev.AxisZ[0] = az[0] * invSz; ev.AxisZ[1] = az[1] * invSz; ev.AxisZ[2] = az[2] * invSz;
                      ev.HalfExtents[0] = sx * 0.5f;
                      ev.HalfExtents[1] = sy * 0.5f;
                      ev.HalfExtents[2] = sz * 0.5f;
                  }

                  // Per-effect folds live on the effect registrations
                  // (PostProcessEffectDescriptors.cpp). NeutralizeSettings runs
                  // for every volume (baselines effects whose struct defaults
                  // are not authored-off); Extract folds the component when
                  // present + enabled. Hook order = registration order — the
                  // shared fog-glow merge depends on it.
                  for (const auto* effectDesc : effects)
                  {
                      if (effectDesc->NeutralizeSettings)
                          effectDesc->NeutralizeSettings(ev.Settings);
                      if (effectDesc->Extract)
                          effectDesc->Extract(world, eHandle, extractCtx, ev);
                  }
                  if (!undrawnEffects.IsEmpty())
                      undrawnEffects.Report(world, eHandle, *rs);
              });

    // Sort indices because each volume holds a full settings block.
    // The index breaks ties, so the later entry of equal priority blends last.
    std::optional<Memory::ScratchScope> sortScratch;
    std::span<std::size_t> order;
    if (!std::ranges::is_sorted(m_Volumes, {}, &PostProcessExtractedVolume::Priority))
    {
        order = sortScratch.emplace().AllocateArrayForOverwrite<std::size_t>(m_Volumes.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::sort(order.begin(), order.end(), [this](std::size_t a, std::size_t b)
                  { return std::tie(m_Volumes[a].Priority, a) < std::tie(m_Volumes[b].Priority, b); });
    }

    // The world and each view resolve their local fog list into this storage in turn. The owners copy the
    // list into storage that they keep across frames, so a warm frame asks the heap for nothing.
    Memory::ScratchScope fogScratch;
    const std::span<VolumetricFogLocalVolume> fogStorage = fogScratch.AllocateArrayForOverwrite<VolumetricFogLocalVolume>(
        std::min<std::size_t>(m_Volumes.size(), kMaxVolumetricFogLocalVolumes));

    const auto* worldCamData = m_Volumes.empty() ? nullptr : rs->Views().FindMainCameraData(worldId);
    const ResolvedVolumeStack worldStack = ResolveVolumeStack(m_Volumes, order, worldCamData, std::nullopt, fogStorage);
    // Directional shadows are world-global. The dominant spatial shadow volume wins.
    if (worldStack.ShadowVolume)
        rs->SetWorldShadowSettings(worldId, worldStack.ShadowVolume->ShadowSettings);

    // Stamp the default Auto sensor for camera-less views even when the stack is empty.
    // Keep the unexposed settings for views driven by the main camera.
    PostProcessSettings worldSettings = worldStack.Any ? worldStack.Settings : PostProcessSettings{};
    ApplyCameraExposure(worldSettings, ViewRegistry::CameraExposure{});
    worldSettings.LimitReflections(rs->GetReflectionsLimit());
    rs->SetWorldPostProcessSettings(worldId, worldSettings);
    rs->SetWorldVolumetricFogVolumes(worldId, worldStack.FogVolumes);

    // Views with registered camera layers blend only volumes that intersect those layers.
    // The Scene View registers all layers. Views without a mask use the world settings.
    {
        const auto& views = rs->Views().GetViews();
        for (const auto& view : views)
        {
            if (view.worldId != 0 && view.worldId != worldId)
                continue;
            if (view.cameraId == 0)
                continue;
            if (!rs->Views().HasCameraVolumeLayers(view.cameraId))
                continue;

            const RenderLayerMask cameraMask = rs->Views().GetCameraVolumeLayers(view.cameraId);
            const auto* cam = rs->Views().FindCameraData(view.cameraId);
            // A layerless volume contributes to the world but even an all-layer camera misses it.
            // A view with a wildcard world cannot rely on this world's fog list at draw time.
            const bool useWorld = cam && cam == worldCamData && view.worldId == worldId &&
                                  cameraMask == RenderLayerMask::All() && !hasLayerlessVolume;
            ResolvedVolumeStack viewStack = useWorld
                ? ResolvedVolumeStack{worldStack.Settings, {}, worldStack.Any}
                : ResolveVolumeStack(m_Volumes, order, cam, cameraMask, fogStorage);
            PostProcessSettings& perView = viewStack.Settings;
            const bool any = viewStack.Any;

            // The camera owns its exposure: if this view's camera registered one, it sets the view's
            // exposure (volumes no longer carry exposure). With no contributing volume we still publish
            // an override so the camera exposure applies, starting from the world grade so global
            // post-fx is kept.
            const ViewRegistry::CameraExposure* camExp = rs->Views().FindCameraExposure(view.cameraId);
            if (camExp)
            {
                if (!any)
                {
                    perView = rs->GetWorldPostProcessSettings(worldId);
                    // The world grade stays as the baseline, but exposure modifiers are
                    // per-volume contributions: a camera whose mask matched no volume must
                    // not inherit them from the mask-ignoring world blend.
                    perView.ExposureCompensationEv = 0.0f;
                    perView.ExposureClampMinEv = kExposureClampNoOpMinEv;
                    perView.ExposureClampMaxEv = kExposureClampNoOpMaxEv;
                    perView.ExposureClampMinWeight = 0.0f;
                    perView.ExposureClampMaxWeight = 0.0f;
                }
                ApplyCameraExposure(perView, *camExp);
            }
            else if (any)
            {
                // Masked but camera-less view (e.g. the bookmark preview): the contributing volume
                // carries only grading, so stamp the world-default Auto sensor instead of leaving the
                // static Exposure=1.0 default, which would blow the preview out under physical lighting.
                ApplyCameraExposure(perView, ViewRegistry::CameraExposure{});
            }

            perView.LimitReflections(rs->GetReflectionsLimit());
            if (any || camExp)
                rs->Views().SetViewPostProcessOverride(view.id, perView);
            else
                rs->Views().ClearViewPostProcessOverride(view.id);

            // Without an override the view reads the world's local fog list.
            if (any && !useWorld)
                rs->Views().SetViewVolumetricFogVolumesOverride(view.id, viewStack.FogVolumes);
            else
                rs->Views().ClearViewVolumetricFogVolumesOverride(view.id);
        }
    }
}


void RenderExtractionSystem::ListRenderablesOfChangedMeshes(uint32& reasons)
{
    const MeshGPURegistry& meshes = m_RenderServices->GetMeshGPURegistry();
    const uint64 contentRevision = meshes.GetContentRevision();
    const bool contentMoved = std::exchange(m_LastMeshContentRevision, contentRevision) != contentRevision;
    const MeshGPUChangeReader::Result read = m_MeshChanges.Read(meshes);
    if (read == MeshGPUChangeReader::Result::Lost)
    {
        reasons |= kEscalationMeshReload | kEscalationMeshLogLost;
        return;
    }
    const std::size_t listed = m_PrepareAgain.size();
    if (read == MeshGPUChangeReader::Result::Named)
    {
        // One pass with a flag for each mesh: its cost does not grow with the number of changed meshes.
        for (std::size_t slot = 0; slot < m_SlotMesh.size(); ++slot)
        {
            if (m_MeshChanges.NamesIndex(m_SlotMesh[slot]) && m_SlotTracked[slot] != 0u)
                m_PrepareAgain.push_back(m_SlotEntity[slot]);
        }
        // The mesh of a renderable that waits can name another material now, or be gone.
        for (const UndrawnRenderables::Entry& entry : m_Undrawn.Entries())
        {
            if (!entry.OwnsRow() && IsPending(entry.State) && m_MeshChanges.NamesIndex(entry.Mesh.Index()))
                m_PrepareAgain.push_back(entry.Entity);
        }
    }
    // The first material that a model gives a mesh is no change of the mesh: no row has drawn it yet.
    if (contentMoved && m_Undrawn.Count(RenderableState::WaitsForMaterial) != 0u)
    {
        for (const UndrawnRenderables::Entry& entry : m_Undrawn.Entries())
        {
            if (entry.State != RenderableState::WaitsForMaterial)
                continue;
            const MeshGPUEntry* const mesh = meshes.Find(entry.Mesh);
            if (mesh && !meshes.FollowMaterialOf(*mesh).IsNull())
                m_PrepareAgain.push_back(entry.Entity);
        }
    }
    if (m_PrepareAgain.size() != listed)
        reasons |= kEscalationMeshReload;
}

void RenderExtractionSystem::ListUndrawnRenderablesToTry(uint32& reasons)
{
    const GPUScene& scene = *m_RenderServices->GetGPUScene();
    const bool rowIsFree = scene.GetLiveInstanceCount() < scene.GetInstanceRowLimit();
    const bool tryRefused = rowIsFree && m_Undrawn.Count(RenderableState::Refused) != 0u;
    if (m_Undrawn.PendingCount() == 0u && !tryRefused)
        return;
    const MeshGPURegistry& meshes = m_RenderServices->GetMeshGPURegistry();
    const MaterialRegistry& materials = m_RenderServices->Materials().Registry();
    for (const UndrawnRenderables::Entry& entry : m_Undrawn.Entries())
    {
        const bool refused = entry.State == RenderableState::Refused;
        if (refused ? !tryRefused : !HasWhatItWaitedFor(entry, meshes, materials))
            continue;
        reasons |= refused ? kEscalationFreeRow : kEscalationPendingTransient;
        m_PrepareAgain.push_back(entry.Entity);
    }
}

bool RenderExtractionSystem::EvaluateFastPathPreconditions(ECS::World& world, uint64 worldId,
                                                           uint32& reasons)
{
    m_PrepareAgain.clear();

    // E3 — consumed first, once per run, on every path (compare-then-assign:
    // a skipped consume accrues a false gap that buys a spurious full frame).
    if (m_FeedGuard.ConsumeAndCheckMissed(worldId,
                                          world.GetComponentDirtyFeed().SwapGeneration()))
        reasons |= kEscalationMissedWindow;

    // E1 — per-world subscription (thumbnail/preview worlds are deliberately
    // unsubscribed at bootstrap; their extraction instances stay full-lane).
    if (!world.IsComponentDirtyFeedEnabledFor(
            ECS::GetComponentTypeId<Components::WorldTransform>()))
        reasons |= kEscalationFeedDisabled;

    // E2 — either readable buffer dropped appends: Snapshot() is incomplete.
    if (world.GetComponentDirtyFeed().Overflowed())
        reasons |= kEscalationFeedOverflow;

    // E4 — structural version vs the one the last full pass entered with.
    m_FrameStructuralVersion = world.GetStructuralChangeVersion();
    if (m_FrameStructuralVersion != m_FullPassStructuralVersion)
        reasons |= kEscalationStructuralChange;

    // E5 — Changed<> probes over the four record columns extraction reads
    // and never writes, morph carriers included (their MeshRenderer/
    // LocalBounds edits change submission fields the replay depends on).
    // Evaluated every frame on both lanes so the gates advance and edits are
    // consumed, not latched stale (D3).
    const uint64 probeVersion = world.GetGlobalSystemVersion();
    m_FrameEntryVersion = probeVersion;
    m_ProbeSince.LastRunVersion = std::min({m_ProbeGateMeshRenderer.LastRunVersion,
                                            m_ProbeGateLocalBounds.LastRunVersion,
                                            m_ProbeGateLodGroup.LastRunVersion,
                                            m_ProbeGateGIEmitter.LastRunVersion});
    // Morph carriers are probed too: their MeshRenderer and LocalBounds edits change the submissions that the fast
    // path replays. Idle morph frames take no grants, because the MorphTargetSystem writes are value-gated.
    if (ColumnChangedSince<Components::MeshRenderer>(world, m_ProbeGateMeshRenderer, probeVersion))
        reasons |= kEscalationProbeMeshRenderer;
    if (ColumnChangedSince<Components::LocalBounds>(world, m_ProbeGateLocalBounds, probeVersion))
        reasons |= kEscalationProbeLocalBounds;
    if (ColumnChangedSince<Components::LODGroup>(world, m_ProbeGateLodGroup, probeVersion))
        reasons |= kEscalationProbeLodGroup;
    if (ColumnChangedSince<Components::GIEmitter>(world, m_ProbeGateGIEmitter, probeVersion))
        reasons |= kEscalationProbeGIEmitter;

    // E6: a mesh that a row draws changed its content or its follow material, or is gone. A cached submission that
    // names a freed mesh row would draw the wrong mesh.
    ListRenderablesOfChangedMeshes(reasons);

    // HLOD cluster flip: a member/proxy residency change was requested. Eviction
    // frees slots directly, but re-adding the winning set is a full-lane Op::Add,
    // so this frame must run the full lane. The request is routed through
    // RenderServices so HLODSelectSystem and this system stay decoupled.
    if (m_RenderServices && m_RenderServices->ConsumeHlodResidencyExtractionPending())
        reasons |= kEscalationHlodResidency;

    // E7: a material that records may already draw changed what they read. Read at entry, stored at full-lane end, so
    // a change in mid-frame escalates the next frame. An Unregister moves it, so no replay reads a freed Material*.
    // A first registration does not: its waiting records are retried (E8) and its new records are changed (E4, E5).
    m_FrameMaterialDrawnState = m_RenderServices->Materials().DrawnStateGeneration();
    if (m_FrameMaterialDrawnState != m_LastMaterialDrawnState)
        reasons |= kEscalationMaterialDrawnState;

    // E8: a renderable that waits for an asset is tried again when the asset is here. A mesh that gets its GPU table
    // row late is covered by nothing else.
    ListUndrawnRenderablesToTry(reasons);

    // The row overrides changed: only a full prepare writes an override into a row and its caches.
    if (m_FrameRowOverridesVersion != m_LastRowOverridesVersion)
        reasons |= kEscalationRowOverrides;

    // E9 — ordered view-set fingerprint.
    m_FrameViewFingerprints = ComputeViewFingerprints(worldId);
    if (m_FrameViewFingerprints.All != m_LastViewFingerprint)
        reasons |= kEscalationViewSet;

    // E10 — the always-refresh subset's ceiling. Motion alone never escalates:
    // the patch lane is O(dirty) and parallel at any mover count; a feed that
    // overflowed its cap escalates through E2 above.
    if (m_Subset.Size() > kMaxAlwaysRefresh)
        reasons |= kEscalationSubsetOverBudget;

    // E11 — defensive: never primed, or last primed against a different
    // world (instance reuse across worlds).
    if (!m_CachesPrimed || m_CachesWorldId != worldId)
        reasons |= kEscalationCachesUnprimed;

#if GE_DEBUG_INSTRUMENTATION
    if (m_ValidatorForceFull)
    {
        m_ValidatorForceFull = false;
        reasons |= kEscalationValidator;
    }
#endif

    return reasons == 0;
}

RenderExtractionSystem::ViewFingerprints
RenderExtractionSystem::ComputeViewFingerprints(uint64 worldId) const
{
    // E9: ORDERED hash (sequence-sensitive, api-perf F11) — a pure view
    // reorder must escalate, because the replayed submission vector would
    // diverge byte-wise from a fresh walk even though draws are unaffected
    // (WorldDrawBuilder re-sorts). Camera movement does not invalidate —
    // submissions carry no matrices. OnDemand views (probe rebakes, ocean
    // mirror) flip ActiveRenderLayerMask() with participationFrames, so
    // activation AND expiry each cost one full-lane frame; both are
    // semantically required (submissions must appear/disappear for that
    // view), and E9's dedicated telemetry bit keeps soak analysis from
    // misreading the churn as an escalation storm. The persistent hash leaves
    // the OnDemand views out, so that churn is distinguishable from a change
    // to what the Always views draw (IsOnDemandViewChurnOnly).
    const auto& views = m_RenderServices->Views().GetViews();
    return ViewFingerprints{HashWorldViews(views, worldId, false), HashWorldViews(views, worldId, true)};
}

bool RenderExtractionSystem::IsOnDemandViewChurnOnly(const ECS::World& world, uint32 reasons) const
{
    // Every other trigger can change an instance record or a persistent
    // view's submissions. With E9 alone, the Always views unchanged, nothing in
    // the dirty feed and no always-refresh carrier, the full lane rebuilds the
    // same records the fast path would have replayed (lane parity) and only
    // the OnDemand view's own submissions appear or disappear. Bumping the
    // content versions there would revoke the TAA stationary certification
    // and the shadow caches on every probe capture of a static scene.
    return reasons == kEscalationViewSet &&
           m_FrameViewFingerprints.Persistent == m_LastPersistentViewFingerprint &&
           world.GetComponentDirtyFeed().SnapshotSize() == 0 && m_Subset.Empty();
}

namespace
{
// The steady scene wind along world X and Z (m/s) where the world's main camera stood last frame, or at the world's
// origin when it has none. Water reads it for its ripples.
Mathematics::Vector2 SceneWindAtMainCamera(const ECS::World& world, const RenderServices& rs, uint64 worldId)
{
    const Rendering::CameraData* const camera = rs.Views().FindMainCameraData(worldId);
    const Mathematics::WorldPosition point =
        camera && CameraEyeMatchesSector(*camera) ? CameraEye(*camera) : Mathematics::WorldPosition{};
    const Mathematics::Vector3 velocity = WindField::Read(world).SampleMean(point).Velocity;
    return Mathematics::Vector2(velocity.x, velocity.z);
}
} // namespace

void RenderExtractionSystem::TrackChangedCasterSphere(const Rendering::GPUInstance& previous,
                                                      const Rendering::GPUInstance& current,
                                                      ShadowCasterChangeSource source)
{
    // A change where neither row casts cannot alter any light's shadow depth and is not tracked.
    // A caster that stops casting changes the shadow at its previous bounds.
    if (((previous.flags | current.flags) & Rendering::kInstanceFlagCastsShadows) == 0u)
        return;
    const bool staticClass = ChangedCasterClass(previous, current) == ShadowCasterClass::Static;
    uint32& changedCount = staticClass ? m_MovedStaticCasterCount : m_MovedDynamicCasterCount;
    if (++changedCount > kMaxTrackedCasterChanges)
        return;
    // Widened as the culling widens a deforming caster, so the sphere holds its swaying tips.
    m_ChangedCasterSpheres.push_back(
        EnclosingCasterSphere(previous, current, source,
                              m_RenderServices->Materials().MaterialDeformationMarginSpanAsLastCulled()));
}

uint32 RenderExtractionSystem::UnnamedRowChangeCauses(uint32 escalationReasons, bool fullLane) const
{
    uint32 causes = 0u;
    if (m_ReleaseLogLost)
        causes |= kUnboundedReleaseLogLost;
    // The delta lane prepares each part of a changed mesh and names its caster.
    if (fullLane && (escalationReasons & kEscalationMeshReload) != 0u)
        causes |= kUnboundedMeshReload;
    if ((escalationReasons & kEscalationMaterialDrawnState) != 0u)
        causes |= kUnboundedMaterialDrawnState;
    if ((escalationReasons & kEscalationViewSet) != 0u)
        causes |= kUnboundedViewSet;
    if (!IsShadowProximityKeyingEnabled())
        causes |= kUnboundedProximityOff;
    return causes;
}

void RenderExtractionSystem::TrackWrittenCaster(uint32 slot, bool recentlyChanged,
                                                const Rendering::GPUInstance& previous,
                                                const Rendering::GPUInstance& current,
                                                RecentlyChangedCasters::RowWrite write, bool changedOutsideRow)
{
    // An update that keeps every caster input, its mesh upload and its far sphere changes no shadow. A new row is
    // its own previous row. The one compare of the row serves both the test and the change's source.
    const bool add = write == RecentlyChangedCasters::RowWrite::Add;
    const bool sameRow = add || SameCasterRow(previous, current);
    const bool keepsCasterInputs = !changedOutsideRow && sameRow;
    if (add || !keepsCasterInputs)
        TrackChangedCasterSphere(previous, current,
                                 sameRow ? ShadowCasterChangeSource::Presence : ShadowCasterChangeSource::Transform);
    m_RecentlyChangedCasters.TrackWrite(slot, recentlyChanged, previous, keepsCasterInputs, write);
}

void RenderExtractionSystem::TrackReleasedCasterSpheres(const GPUScene& scene, uint64 releaseCursor,
                                                        uint64 worldId)
{
    const uint32 worldKey16 = Rendering::PackWorldKey16(worldId);
    // The release log is shared by every world: another world's row is not this world's caster.
    const bool retained = scene.ForEachReleasedInstanceSince(
        releaseCursor,
        [this, worldKey16](const GPUInstance& released)
        {
            if (Rendering::UnpackWorldKey16(released.flags) == worldKey16)
                TrackChangedCasterSphere(released, released, ShadowCasterChangeSource::Presence);
        });
    if (!retained)
    {
        m_ChangedCasterSpheres.clear();
        m_ReleaseLogLost = true;
    }
}

void RenderExtractionSystem::NamePosedCasters(const GPUScene& scene, uint64 worldId)
{
    const uint32 worldKey16 = Rendering::PackWorldKey16(worldId);
    // The rows of every world share the GPU scene. A renderer that waits for an asset, its pose or its pipeline is
    // named too: no lane refreshes its row, but the row still draws the skin pose.
    for (const uint32 slot : scene.GetSkinnedRows())
    {
        const GPUInstance& row = scene.GetInstances()[slot];
        if (Rendering::UnpackWorldKey16(row.flags) == worldKey16)
            TrackPosedCasterSphere(row);
    }
    if (IsShadowProximityKeyingEnabled())
        m_RenderServices->AttributeSkinPoseChange(worldId, m_PosedCasterSpheres);
}

void RenderExtractionSystem::TrackPosedCasterSphere(const Rendering::GPUInstance& row)
{
    if ((row.flags & Rendering::kInstanceFlagCastsShadows) == 0u)
        return;
    if (++m_PosedCasterCount > kMaxTrackedCasterChanges)
        return;
    m_PosedCasterSpheres.push_back(
        EnclosingCasterSphere(row, row, ShadowCasterChangeSource::Pose,
                              m_RenderServices->Materials().MaterialDeformationMarginSpanAsLastCulled()));
}

uint32 RenderExtractionSystem::PatchDirtyInstances(ECS::World& world, GPUScene& scene, bool fastFrame)
{
    // Dedupe complete handles before reading components: both feed windows may
    // contain the same mover, and applying a duplicate would settle its fresh
    // motion vector within the same frame. The ordering pass also gives the
    // lane its entity order (row writes, caster attribution and movers are
    // reproducible whatever order the producers appended in), in O(n) however
    // scattered the producers' order is.
    world.GetComponentDirtyFeed().Snapshot(m_FeedScratch);
    m_ParallelState->feedOrder.OrderUnique(m_FeedScratch, world.GetEntityIndexBound());
    // The subset handles its moving members after the rigid rows.
    if (!m_Subset.Empty())
    {
        // A structural delta can change other inputs. Only a fast frame can carry the previous draw state.
        const auto kind = fastFrame ? AnimatedRowSubset::VisitKind::Motion : AnimatedRowSubset::VisitKind::Read;
        std::erase_if(m_FeedScratch, [&](ECS::EntityHandle e) { return m_Subset.MarkForRead(e, kind); });
    }
    // The delta lane rebuilt these from their current pose earlier in this run.
    // A second pass would read the LastPrevDiffers latch it just set as a
    // stopped mover's settle and zero the motion vector it wrote.
    if (!m_DeltaPreparedIds.empty())
        std::erase_if(m_FeedScratch, [&](ECS::EntityHandle e)
                      { return std::binary_search(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end(), e); });
    // A renderable that waits keeps its last row, also when it moves, until a pass prepares it.
    if (m_Undrawn.Entries().size() != m_Undrawn.RowlessCount())
        std::erase_if(m_FeedScratch, [&](ECS::EntityHandle e) { return m_Undrawn.OwnsRow(e); });
    if (m_FeedScratch.empty())
        return 0;

    auto& reads = m_ParallelState->dirtyReads;
    reads.resize(m_FeedScratch.size());
    JobSystem::WorkStealingThreadPool* js = world.GetJobSystem();
    ForkJoinRanges(js, m_FeedScratch.size(), [&](std::size_t begin, std::size_t end)
                   { ResolveDirtyReads(world, m_FeedScratch, reads, begin, end); });

    // Compact the actual writes before acquiring a grant. Stale handles, feed
    // re-deliveries and static neighbors never stamp MeshGPUData. Complete
    // handles (including generation) were resolved by World, so a recycled
    // entity index cannot substitute a different entity's cached GPU slot.
    std::size_t writeCount = 0;
    for (std::size_t i = 0; i < reads.size(); ++i)
    {
        const auto* wt = std::get<0>(reads[i]);
        if (!wt)
            continue; // died mid-window
        // Const read first: re-delivered duplicates and same-version entries
        // must stay grant-free (reads never stamp).
        const auto* mgRead = std::get<1>(reads[i]);
        if (!mgRead || mgRead->instanceIndex == GPUScene::kInvalidInstanceIndex ||
            mgRead->meshIndex == 0xFFFFFFFFu)
            continue; // no slot yet / tombstoned / released: creation,
                      // readiness and disable transitions are escalation
                      // triggers (E4/E5/E8), never patched here
        // A tagged row never has its latch set here: the tag's add is structural, and its writes clear it.
        if (mgRead->LastTransformVersion == wt->Version &&
            !(m_AllowPrevSettle && mgRead->LastPrevDiffers))
            continue; // duplicate / re-delivery / multi-step window: no-op.
                      // == on purpose, not <: an undo byte-restore brings an
                      // OLDER Version back and must repaint (T9). A set
                      // LastPrevDiffers latch overrides the no-op on the first
                      // run of a NEW window: the feed re-delivers a write for
                      // one extra window, and that re-delivery is the settle
                      // rebuild that advances a stopped mover's prevTransform
                      // to equal its transform.
        m_FeedScratch[writeCount] = m_FeedScratch[i];
        reads[writeCount] = reads[i];
        ++writeCount;
    }
    m_FeedScratch.resize(writeCount);
    reads.resize(writeCount);
    // This is the same write-grant contract as GetComponentForWrite, batched
    // once for the selected entities. The owning World is mutable and the fast
    // lane performs no structural changes; only these granted pointers are cast.
    world.StampComponentWriteBatch(m_FeedScratch.data(), writeCount,
                                   ECS::GetComponentTypeId<Components::MeshGPUData>());

    // Build rows in parallel. Check changed casters against the previous poses before writing the rows.
    // Keep rows, caster spheres and movers in entity order. The flush sorts the dirty words.
    auto& writes = m_ParallelState->patchWrites;
    auto& isMover = m_ParallelState->patchIsMover;
    auto& moverRecords = m_ParallelState->patchMoverRecords;
    writes.resize(writeCount);
    isMover.resize(writeCount);
    moverRecords.resize(writeCount);
    ForkJoinRanges(js, writeCount, [&](std::size_t begin, std::size_t end)
                   { BuildPatchedInstances(reads, m_FeedScratch, m_HistoryCut, scene, writes, isMover, moverRecords,
                                           begin, end); });
    for (std::size_t i = 0; i < writeCount; ++i)
    {
        const GPUInstance& previous = scene.GetInstances()[writes[i].InstanceIndex];
        const bool recentlyChanged = RecentlyChangedCasters::MarkChanged(writes[i].Instance, &previous);
        TrackWrittenCaster(writes[i].InstanceIndex, recentlyChanged, previous, writes[i].Instance,
                           RecentlyChangedCasters::RowWrite::Update, false);
    }
    scene.UpdateInstances(writes, [js](std::size_t count, FunctionRef<void(std::size_t, std::size_t)> body)
                          { ForkJoinRanges(js, count, body); });
    SetMovedFarSpheres(scene, writes, m_FeedScratch, m_FrameRowOverrides);

    auto& movers = m_ParallelState->frameMovers;
    movers.reserve(movers.size() + writeCount);
    for (std::size_t i = 0; i < writeCount; ++i)
        if (isMover[i] != 0u)
            movers.push_back(moverRecords[i]);
    return static_cast<uint32>(writeCount);
}

RenderExtractionSystem::SubsetRefreshCounts RenderExtractionSystem::RefreshAlwaysRefreshSubset(
    ECS::World& world, GPUScene& scene, MeshGPURegistry& meshReg, MaterialRegistry& matReg, uint64 worldId)
{
    SubsetRefreshCounts counts;
    if (m_Subset.Empty())
        return counts;
    // A cut changes the previous matrix and the previous palette of its rows.
    for (const ECS::EntityHandle e : m_HistoryCut)
        m_Subset.MarkForRead(e);

    const std::span<const AnimatedRowSubset::Visit> visits = m_Subset.CollectVisits(world, m_FrameEntryVersion);
    // The delta lane prepared these from fresh reads in this run: a second read would see the settle latch it set and
    // zero the motion vector. The next run reads them, so the kept inputs follow the delta lane's writes. Mark them
    // after CollectVisits, because CollectVisits takes the marks for the next run.
    for (const ECS::EntityHandle e : m_DeltaPreparedIds)
        m_Subset.MarkForNextRun(e);
    auto& subsetVisits = m_ParallelState->subsetVisits;
    auto& readEntities = m_ParallelState->subsetReadEntities;
    using Kind = AnimatedRowSubset::VisitKind;
    // The rigid rows have been applied. Reuse their scratch for animated rows that only moved.
    auto& motionReads = m_ParallelState->dirtyReads;
    bool needsFullRead = false;
    subsetVisits.clear();
    readEntities.clear();
    for (const AnimatedRowSubset::Visit& visit : visits)
    {
        const ECS::EntityHandle e = m_Subset.Entity(visit.Position);
        if (std::binary_search(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end(), e))
            continue;
        RenderExtractionParallelState::SubsetVisit next{visit.Position, visit.Kind};
        if (visit.Kind != Kind::Read)
        {
            // A new palette offset changes the row even when the only mark came from motion.
            const AnimatedRowSubset::Member& kept = m_Subset.Kept(visit.Position);
            const SkinPaletteOffsets offsets =
                ResolveSkinPaletteOffsets(kept.SkeletonId, kept.HasComputedPose, kept.RuntimeId, false,
                                          m_RenderServices->GetGPUAnimationDataStore().GetPoseChoice());
            next.PoseCurrent = offsets.Current;
            next.PosePrevious = offsets.Previous;
            if (offsets.Current != kept.SkinPaletteOffset || (visit.Kind == Kind::Motion && !offsets.Active()))
                next.Kind = Kind::Read;
        }
        if (next.Kind != Kind::Pose)
        {
            readEntities.push_back(e);
            needsFullRead |= next.Kind == Kind::Read;
        }
        subsetVisits.push_back(next);
    }
    counts.Read = static_cast<uint32>(readEntities.size());

    // A second batch would take the world locks again. Read all inputs together for a mixed batch.
    if (needsFullRead)
    {
        auto& reads = m_ParallelState->refreshReads;
        reads.resize(readEntities.size());
        world.GetComponentsBatch<Components::WorldTransform, Components::MeshGPUData,
                                 Components::MeshRenderer, Components::GIEmitter,
                                 Components::LocalBounds, Components::SkinnedMeshRenderer,
                                 Components::SkeletonRef, Components::AnimatorRef,
                                 Components::LODGroup, ECS::ComponentDisabled<Components::MeshRenderer>,
                                 ECS::ComponentDisabled<Components::SkinnedMeshRenderer>,
                                 ECS::ComponentDisabled<Components::GIEmitter>,
                                 Components::SceneViewHidden, Components::SceneViewHiddenInHierarchy>(
            std::span{readEntities}, std::span{reads});
    }
    else if (!readEntities.empty())
    {
        counts.Motion = counts.Read;
        motionReads.resize(readEntities.size());
        ResolveDirtyReads(world, readEntities, motionReads, 0, motionReads.size());
    }
    std::size_t readIndex = 0;
    std::size_t writeCount = 0;
    for (const RenderExtractionParallelState::SubsetVisit& visit : subsetVisits)
    {
        if (needsFullRead && visit.Kind != Kind::Pose)
        {
            AnimatedRowSubset::Member kept{};
            const ECS::EntityHandle entity = readEntities[readIndex];
            const SubsetMemberRead read =
                ReadSubsetMember(world, scene, meshReg, matReg, worldId, entity, readIndex++, kept);
            // Only ordinary writes reuse the consumed prefix. A tombstone takes its own grant.
            if (read.Written && read.Posable)
                readEntities[writeCount++] = entity;
            // A moved member settles in the next window, when the feed delivers its write again.
            m_Subset.Keep(visit.Position, read.Posable ? &kept : nullptr);
            counts.Refreshed += read.Written ? 1u : 0u;
            continue;
        }
        if (visit.PoseCurrent == 0u)
            continue;
        const AnimatedRowSubset::Member& kept = m_Subset.Kept(visit.Position);
        const GPUInstance& previous = scene.GetInstances()[kept.InstanceIndex];
        m_ParallelState->frameMovers.push_back({kept.InstanceIndex, MeshGPUHandle(kept.MeshGpuHandleId),
                                                 visit.PoseCurrent, visit.PosePrevious});
        if (visit.Kind == Kind::Motion)
        {
            const ECS::EntityHandle entity = readEntities[readIndex];
            const auto& [wt, mesh, renderer] = motionReads[readIndex++];
            // A fast frame has the same slots and draw inputs (E4 to E8). The subset checks the skeleton,
            // runtime, pose state and palette above. A cut or a change to any of them needs a full read.
            assert(wt && mesh && renderer && mesh->instanceIndex == kept.InstanceIndex &&
                   mesh->LastSkinPaletteOffset == visit.PoseCurrent && renderer->meshGpuHandleId == kept.MeshGpuHandleId);
            // The feed may repeat a move. A stopped mover needs one last write to settle its previous matrix.
            if (mesh->LastTransformVersion != wt->Version || (m_AllowPrevSettle && mesh->LastPrevDiffers))
            {
                GPUInstance payload;
                // The same joined write grant as a full read covers this update.
                auto& writable = *const_cast<Components::MeshGPUData*>(mesh);
                BuildMovedInstance(payload, previous, *wt, writable, *renderer, false);
                const bool changed = RecentlyChangedCasters::MarkChanged(payload, &previous);
                TrackWrittenCaster(kept.InstanceIndex, changed, previous, payload,
                                   RecentlyChangedCasters::RowWrite::Update, false);
                scene.UpdateInstance(kept.InstanceIndex, payload);
                readEntities[writeCount++] = entity;
                ++counts.Refreshed;
            }
        }
    }
    assert(readIndex == readEntities.size());
    if (writeCount != 0u)
        world.StampComponentWriteBatch(readEntities.data(), writeCount,
                                       ECS::GetComponentTypeId<Components::MeshGPUData>());
    return counts;
}

RenderExtractionSystem::SubsetMemberRead RenderExtractionSystem::ReadSubsetMember(
    ECS::World& world, GPUScene& scene, MeshGPURegistry& meshReg, MaterialRegistry& matReg, uint64 worldId,
    ECS::EntityHandle e, std::size_t readIndex, AnimatedRowSubset::Member& kept)
{
    // Full per-entity re-prepare from FRESH reads of every record input.
    SubsetMemberRead result;
    const auto& [wt, mgRead, mr, giEmitterTag, lb, smr, skelRef, anim, lodGroup, rendererOff, skinnedOff,
                 giEmitterOff, hidden, hiddenInHierarchy] = m_ParallelState->refreshReads[readIndex];
    if (!wt || !mgRead || mgRead->instanceIndex == GPUScene::kInvalidInstanceIndex)
        return result; // it has no row: the delta lane or the full lane gives it one (E4)
    const bool giEmitter = !giEmitterOff && IsActiveGIEmitter(giEmitterTag);
    if (!mr || rendererOff)
    {
        // A renderer disable or removal is structural (E4): the full lane tombstones the row, so here it is a
        // tombstone already. A disable that gets past the escalation is tombstoned here as the full lane does it,
        // and the tombstone counts as a row write, so the frame posts the caster change.
        if (mgRead->meshIndex != 0xFFFFFFFFu)
        {
            if (auto* meshGpu = world.GetComponentForWrite<Components::MeshGPUData>(e))
            {
                TombstoneInstance(scene, *meshGpu);
                result.Written = true;
            }
        }
        return result;
    }

    MeshGPUHandle meshHandle(mr->meshGpuHandleId);
    if (!meshHandle.IsValid())
        return result; // tombstoned by the lane that E5 took; a later assignment is an E5/E6-covered transition
    const auto* meshEntry = meshReg.Find(meshHandle);
    if (!meshEntry)
        return result; // a mesh that goes or changes is in the change log (E6)
    const Material* material = nullptr;
    {
        const GameEngine::GUID matGuid = DrawnMaterialGuid(meshReg, *mr, meshEntry);
        if (!matGuid.IsNull())
            material = matReg.Find(matGuid);
    }
    if (!material || !material->GetGraphicsPipelineId().IsValid())
        return result; // a freed material moves E7; a record that waits for one is tried again (E8)
    const uint32 mshIdx = meshEntry->gpuMeshIndex;
    const uint32 matIdx = material->GetGpuSceneMaterialIndex();
    if (mshIdx == 0xFFFFFFFFu || matIdx == 0xFFFFFFFFu)
        return result; // sentinel: the change log (E6) and the pending state (E8) cover the transition

    const bool hasBounds = lb != nullptr;
    const uint32 skeletonId = (smr && !skinnedOff && smr->skeletonId != 0) ? smr->skeletonId : 0u;
    const uint32 runtimeId = (skelRef && skelRef->runtimeId != 0) ? skelRef->runtimeId : 0u;
    const bool hasComputedPose = anim && anim->HasComputedPose();
    const float lodBias = lodGroup ? lodGroup->Bias : 0.0f;

    uint32 flags = ComputeInstanceFlags(mr->shadowCasting, !hasBounds || lb->CastShadows, mr->receiveShadows,
                                        m_RenderServices->Materials().GetMaterialDepthClass(matIdx),
                                        material->IsDoubleSided(), IsOrderDependentBlendMaterial(*material),
                                        IsTransmissiveMaterial(*material), giEmitter,
                                        hidden != nullptr || hiddenInHierarchy != nullptr,
                                        IsShadowDynamic(skeletonId, *material), worldId);

    const bool cut = IsHistoryCut(m_HistoryCut, e);
    const SkinPaletteOffsets paletteOffsets = ResolveSkinPaletteOffsets(
        skeletonId, hasComputedPose, runtimeId, cut, m_RenderServices->GetGPUAnimationDataStore().GetPoseChoice());
    const uint32 skinPaletteOffset = paletteOffsets.Current;
    kept = AnimatedRowSubset::Member{mgRead->instanceIndex, mr->meshGpuHandleId, skeletonId,
                                     runtimeId,             skinPaletteOffset,   hasComputedPose};

    const float boundsRadius = hasBounds ? lb->Box.Radius() : -1.0f;
    flags |= CameraBoundsFlags(boundsRadius, smr || skelRef || anim, *material);
    // Same split as PrepareRecord: the non-transform inputs decide
    // continuity, the transform version only decides the rebuild.
    const bool nonTransformInputsUnchanged =
        mgRead->meshIndex == mshIdx &&
        mgRead->materialIndex == matIdx &&
        mgRead->LastMeshUploadSequence == meshEntry->uploadSeq &&
        mgRead->LastFlags == flags &&
        scene.GetInstances()[mgRead->instanceIndex].normalMatrixCol1.w == meshReg.PoseReachOf(*meshEntry) &&
        mgRead->LastSkinPaletteOffset == skinPaletteOffset &&
        mgRead->LastLodBias == lodBias &&
        mgRead->LastRuntimeId == runtimeId &&
        mgRead->LastBoundsRadius == boundsRadius &&
        (!hasBounds ||
         (mgRead->LastBoundsCenter[0] == lb->Box.center.x &&
          mgRead->LastBoundsCenter[1] == lb->Box.center.y &&
          mgRead->LastBoundsCenter[2] == lb->Box.center.z));
    const bool instanceUnchanged =
        nonTransformInputsUnchanged &&
        // Stopped mover: one settle rebuild (prev := current), first run
        // of a new feed window only (see m_AllowPrevSettle).
        // A tagged row never has its latch set here: the tag's add is structural, and its writes clear it.
        !(m_AllowPrevSettle && mgRead->LastPrevDiffers) &&
        mgRead->LastTransformVersion == wt->Version;
    if (instanceUnchanged)
    {
        result.Posable = true;
        // Deforming in place: the payload is byte-identical (stable palette
        // offset, unchanged transform version) yet the pose moved. Qualify
        // it as a mover WITHOUT taking a write grant — a GetComponentForWrite
        // here would stamp the chunk and defeat the change-gate this loop
        // exists to satisfy.
        if (paletteOffsets.Active())
            m_ParallelState->frameMovers.push_back({mgRead->instanceIndex, meshHandle,
                                                     paletteOffsets.Current, paletteOffsets.Previous});
        return result;
    }

    // The mutable world's batch pointers stay valid through this nonstructural pass.
    // RefreshAlwaysRefreshSubset stamps the updated rows before returning.
    auto* meshGpu = const_cast<Components::MeshGPUData*>(mgRead);
    const Vector3 boundsCenter = hasBounds ? lb->Box.center : Vector3(0.0f, 0.0f, 0.0f);
    GPUInstance payload;
    const GPUInstance& previousInstance = scene.GetInstances()[meshGpu->instanceIndex];
    Mathematics::Vector3Int sector;
    const Mathematics::Matrix4x4 localMatrix = GameEngine::Engine::Renderer::SectorLocalMatrix(*wt, sector);
    const Mathematics::Matrix4x4 prevMatrix =
        cut ? localMatrix : LastFrameMatrix(previousInstance.transform, *meshGpu, sector);
    BuildGpuInstancePayload(payload, localMatrix, prevMatrix, hasBounds, boundsCenter,
                            boundsRadius, mshIdx, matIdx, flags, lodBias, meshReg.PoseReachOf(*meshEntry),
                            skinPaletteOffset, runtimeId, sector.x, sector.y, sector.z, mr->RenderLayers);
    const bool prevDiffers = PayloadPrevDiffers(payload);
    // Before UpdateInstance overwrites the mirror `previousInstance` aliases.
    // A refreshed caster counts as changed when a caster input or its mesh upload changed. A palette
    // re-offset is one: it gives a new skinned pose, i.e. a new shadow silhouette.
    const bool meshUploaded = meshGpu->LastMeshUploadSequence != meshEntry->uploadSeq;
    const bool recentlyChanged =
        RecentlyChangedCasters::MarkChanged(payload, meshUploaded ? nullptr : &previousInstance);
    TrackWrittenCaster(meshGpu->instanceIndex, recentlyChanged, previousInstance, payload,
                       RecentlyChangedCasters::RowWrite::Update, meshUploaded);
    // Patch only — the fast path never allocates or frees GPUScene slots
    // (D4): tombstoned slots keep their instanceIndex, so a re-enable
    // repaints in place; a new entity gets its row in the delta lane or the full lane.
    // GPUScene-only is sufficient here because the inputs that reach a
    // fast frame are the non-submission fields (skinPaletteOffset /
    // lodBias / runtimeId); submission-visible edits — material, mesh
    // handle, layer mask, shadow flags — stamp MeshRenderer/LocalBounds
    // and escalate via the E5 probes before any stale replay (D5).
    scene.UpdateInstance(meshGpu->instanceIndex, payload);
    if (!nonTransformInputsUnchanged)
        scene.BumpInstanceContinuityStamp(meshGpu->instanceIndex);
    if (prevDiffers || paletteOffsets.Active())
        m_ParallelState->frameMovers.push_back({meshGpu->instanceIndex, meshHandle,
                                                 paletteOffsets.Current, paletteOffsets.Previous});
    WriteLastCaches(*meshGpu, mshIdx, matIdx, meshEntry->uploadSeq, wt->Version, flags,
                    skinPaletteOffset, lodBias, runtimeId, boundsCenter, boundsRadius,
                    sector.x, sector.y, sector.z, prevDiffers);
    result.Written = true;
    result.Posable = true;
    return result;
}

void RenderExtractionSystem::ReleaseUngatheredInstances(ECS::World& world, GPUScene& scene)
{
    // A row the gather skips keeps its GPU slot; this pass is what releases it
    // (MeshRenderer gone) or tombstones it in place (entity or renderer
    // disabled). Removing rows into the free set leaves holes below
    // GetInstanceCount(), so the slot-scanning culling / draw-command passes
    // must see an explicit tombstone.
    auto& named = m_ParallelState->namedSlots;
    named.assign(m_SlotTracked.size(), 0u);
    world.Query<
             GameEngine::ECS::Write<GameEngine::Components::MeshGPUData>,
             GameEngine::ECS::Optional<GameEngine::Components::MeshRenderer>,
             GameEngine::ECS::Optional<GameEngine::ECS::Disabled>,
             GameEngine::ECS::Optional<GameEngine::ECS::DisabledInHierarchy>,
             GameEngine::ECS::Optional<
                 GameEngine::ECS::ComponentDisabled<GameEngine::Components::MeshRenderer>>>()
        .IncludeDisabled()
        .Each([&](GameEngine::Components::MeshGPUData& meshGpu,
                  const GameEngine::Components::MeshRenderer* mr,
                  const GameEngine::ECS::Disabled* disabled,
                  const GameEngine::ECS::DisabledInHierarchy* inactive,
                  const GameEngine::ECS::ComponentDisabled<
                      GameEngine::Components::MeshRenderer>* rendererOff)
              {
                  if (!mr)
                  {
                      ReleaseMeshGpuInstance(scene, meshGpu);
                  }
                  else if (disabled || inactive || rendererOff)
                  {
                      TombstoneInstance(scene, meshGpu);
                  }
                  if (meshGpu.instanceIndex < named.size())
                      named[meshGpu.instanceIndex] = 1u; });

    // A writer that puts a new MeshGPUData over the old one takes the row's only name away, and its entity can be gone
    // too. The slots that the last run of this world tracked still show the row. A slot that was freed since that run
    // can have another owner, and with a lost log each slot can.
    if (m_CachesWorldId != world.GetWorldId() || !scene.ReadReleasedSlotsSince(m_ReleaseCursor, m_ReleasedScratch))
        return;
    for (const uint32 slot : m_ReleasedScratch)
        if (slot < named.size())
            named[slot] = 1u;
    auto& unnamed = m_ParallelState->unnamedSlots;
    unnamed.clear();
    for (std::size_t slot = 0; slot < named.size(); ++slot)
        if (m_SlotTracked[slot] != 0u && named[slot] == 0u)
            unnamed.push_back(static_cast<uint32>(slot));
    scene.RemoveInstances(unnamed);
}

void RenderExtractionSystem::TombstoneInstance(GPUScene& scene, Components::MeshGPUData& meshGpu)
{
    if (meshGpu.instanceIndex < scene.GetInstances().size())
    {
        const GPUInstance& last = scene.GetInstances()[meshGpu.instanceIndex];
        TrackChangedCasterSphere(last, last, ShadowCasterChangeSource::Presence);
    }
    ClearMeshGpuInstance(scene, meshGpu);
}

void RenderExtractionSystem::ListVisitedRenderables()
{
    m_DeltaPreparedIds.clear();
    for (const WorldRenderableRecord& rec : m_DeltaRecords)
        m_DeltaPreparedIds.push_back(rec.entity);
    for (const UndrawnRenderables::Entry& entry : m_GatheredUndrawn)
        m_DeltaPreparedIds.push_back(entry.Entity);
    std::sort(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end());
}

bool RenderExtractionSystem::GatherStructuralDeltaRecords(ECS::World& world)
{
    m_DeltaRecords.clear();
    m_GatheredUndrawn.clear();
    m_RetriedIds.clear();
    auto changed = RenderableQuery(world);
    changed.Changed<Components::MeshRenderer, Components::LocalBounds, Components::LODGroup,
                    Components::GIEmitter>(m_ProbeSince);
    AppendRenderableRecords(changed, m_DeltaRecords, m_GatheredUndrawn);
    ListVisitedRenderables();
    if (!m_PrepareAgain.empty())
    {
        std::sort(m_PrepareAgain.begin(), m_PrepareAgain.end());
        m_PrepareAgain.erase(std::unique(m_PrepareAgain.begin(), m_PrepareAgain.end()), m_PrepareAgain.end());
        for (const ECS::EntityHandle e : m_PrepareAgain)
        {
            if (std::binary_search(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end(), e))
                continue;
            const std::size_t before = m_DeltaRecords.size();
            AppendEntityRenderableRecord(world, e, m_DeltaRecords, m_GatheredUndrawn);
            if (m_DeltaRecords.size() != before)
                m_RetriedIds.push_back(e);
        }
        ListVisitedRenderables();
    }
    for (const WorldRenderableRecord& rec : m_DeltaRecords)
    {
        if (!rec.meshGpu)
            return false;
        if (rec.alwaysRefreshCarrier)
            m_Subset.Add(rec.entity);
    }
    auto morphs = world.Query<ECS::Read<Components::MorphTargetWeights>>();
    morphs.With<Components::WorldTransform, Components::MeshRenderer, Components::MeshGPUData>();
    morphs.Changed<Components::MorphTargetWeights>(m_ProbeSince);
    morphs.Each([this](ECS::EntityHandle e, const Components::MorphTargetWeights&) { m_Subset.Add(e); });
    return true;
}

void RenderExtractionSystem::KeepVisitedRenderables(std::span<const WorldRenderableRecord> records)
{
    const auto trackRow = [this](const UndrawnRenderables::Entry& renderable)
    {
        m_SlotTracked[renderable.Slot] = 1u;
        m_SlotDigest[renderable.Slot] = renderable.DigestTerm;
        m_SlotEntity[renderable.Slot] = renderable.Entity;
        m_SlotMesh[renderable.Slot] = static_cast<uint32>(renderable.Mesh.Index());
        ++m_TrackedSlots;
    };
    const auto rowOf = [this](uint32 slot)
    { return slot < m_SlotTracked.size() ? slot : GPUScene::kInvalidInstanceIndex; };
    for (UndrawnRenderables::Entry& entry : m_GatheredUndrawn)
    {
        entry.Slot = rowOf(entry.Slot);
        if (entry.OwnsRow())
            trackRow(entry);
    }
    const MeshGPURegistry& meshes = m_RenderServices->GetMeshGPURegistry();
    const auto& prepared = m_ParallelState->prepared;
    assert(prepared.size() >= records.size() && "the records of this pass were not prepared");
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        const WorldRenderableRecord& rec = records[i];
        UndrawnRenderables::Entry renderable{
            rec.entity, MeshGPUHandle(rec.meshRenderer.meshGpuHandleId), {}, prepared[i].digestTerm,
            rowOf(rec.meshGpu ? rec.meshGpu->instanceIndex : GPUScene::kInvalidInstanceIndex), prepared[i].state};
        if (renderable.OwnsRow())
            trackRow(renderable);
        if (renderable.State == RenderableState::Drawn)
            continue;
        renderable.Material = DrawnMaterialGuid(meshes, rec.meshRenderer, meshes.Find(renderable.Mesh));
        m_GatheredUndrawn.push_back(renderable);
    }
    m_Undrawn.Add(m_GatheredUndrawn);
}

void RenderExtractionSystem::RebuildKeyedRenderableState(const GPUScene& scene)
{
    m_Submissions.Clear();
    for (const WorldSubmissionRecord& record : m_LaneSubmissions)
        m_Submissions.Append(record);
    const std::size_t slots = scene.GetInstances().size();
    m_SlotDigest.assign(slots, 0u);
    m_SlotTracked.assign(slots, 0u);
    m_SlotEntity.resize(slots);
    m_SlotMesh.resize(slots);
    m_TrackedSlots = 0;
    m_Undrawn.Clear();
    KeepVisitedRenderables(m_Records);
    m_ReleaseCursor = scene.GetReleasedSlotCount();
}

RenderExtractionSystem::StructuralDeltaResult RenderExtractionSystem::RunStructuralDelta(
    ECS::World& world, GPUScene& scene, RenderServices& rs, uint64 worldId,
    const std::vector<const ViewDesc*>& matchingViews, MeshGPURegistry& meshReg, MaterialRegistry& matReg)
{
    StructuralDeltaResult result;

    // Read-only first: anything this lane cannot carry is refused before a
    // cache is touched.
    if (!GatherStructuralDeltaRecords(world))
    {
        result.RefusalReasons = kEscalationUncounted;
        return result;
    }
    if (!scene.ReadReleasedSlotsSince(m_ReleaseCursor, m_ReleasedScratch))
    {
        result.RefusalReasons = kEscalationReleaseLogLost;
        return result;
    }

    // Slots freed since the last run (destroyed renderables; another world's slots are tracked by no renderable here
    // and change nothing), and the renderables that this pass visits: each drops what it held, and the visited ones
    // state it anew.
    m_EraseSlots.clear();
    m_LeavingIds.assign(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end());
    const auto untrack = [this](uint32 slot)
    {
        m_EraseSlots.push_back(slot);
        if (slot >= m_SlotTracked.size() || m_SlotTracked[slot] == 0u)
            return;
        m_SlotTracked[slot] = 0u;
        m_CachedMeshDigest -= m_SlotDigest[slot];
        --m_TrackedSlots;
        m_LeavingIds.push_back(m_SlotEntity[slot]);
    };
    for (const uint32 slot : m_ReleasedScratch)
        untrack(slot);
    for (const WorldRenderableRecord& rec : m_DeltaRecords)
        untrack(rec.meshGpu->instanceIndex);
    for (const UndrawnRenderables::Entry& entry : m_GatheredUndrawn)
        untrack(entry.Slot);
    std::sort(m_LeavingIds.begin(), m_LeavingIds.end());
    m_CachedMeshDigest -= m_Undrawn.Remove(m_LeavingIds);

    // An enabled renderable owns a tracked row, is visited by this pass, or has an entry without a row. One that left
    // and kept its row breaks the equality, and the full lane frees the row. Checked before a row is written: a row that
    // this lane rebuilt would read to the full lane as a stopped mover.
    const std::size_t renderables =
        world.Query<ECS::Read<Components::WorldTransform>, ECS::Read<Components::MeshRenderer>>().Count();
    const auto accounted = [this]
    { return static_cast<std::size_t>(m_TrackedSlots) + m_DeltaPreparedIds.size() + m_Undrawn.RowlessCount(); };
    // An entry without a row has no row to free, so one that was destroyed or switched off is found here.
    if (accounted() > renderables)
        m_CachedMeshDigest -= m_Undrawn.RemoveIf([&world](const UndrawnRenderables::Entry& entry)
                                                 { return !entry.OwnsRow() && !IsRenderable(world, entry.Entity); });
    if (accounted() != renderables)
    {
        result.RefusalReasons = kEscalationUncounted;
        return result;
    }

    // The gather read the retried records' MeshGPUData without a write grant.
    world.StampComponentWriteBatch(m_RetriedIds.data(), m_RetriedIds.size(),
                                   ECS::GetComponentTypeId<Components::MeshGPUData>());

    m_LaneSubmissions.clear();
    uint64 laneDigest = 0;
    uint32 digestTermsHashed = 0;
    uint32 rebuildCount = 0, skippedCount = 0;
    if (!m_DeltaRecords.empty())
    {
        ProcessRecordsParallel(world, scene, rs, worldId, matchingViews, meshReg, matReg,
                               m_DeltaRecords, m_LaneSubmissions, *m_ParallelState, laneDigest, digestTermsHashed,
                               rebuildCount, skippedCount,
                               result.PrepareMs, result.ApplyMs, m_AllowPrevSettle, m_FrameRowOverrides,
                               m_HistoryCut,
                               [this](uint32 slot, bool recentlyChanged, const GPUInstance& previous,
                                      const GPUInstance& current, RecentlyChangedCasters::RowWrite write,
                                      bool changedOutsideRow)
                               {
                                   TrackWrittenCaster(slot, recentlyChanged, previous, current, write,
                                                      changedOutsideRow);
                               });
    }

    m_CachedMeshDigest += laneDigest;
    if (m_SlotTracked.size() < scene.GetInstances().size())
    {
        m_SlotTracked.resize(scene.GetInstances().size(), 0u);
        m_SlotDigest.resize(scene.GetInstances().size(), 0u);
        m_SlotEntity.resize(scene.GetInstances().size());
        m_SlotMesh.resize(scene.GetInstances().size());
    }
    // A slot handed to a new tenant may still hold a previous tenant's records
    // when that tenant's release came after the last run; clear before keying.
    for (const WorldRenderableRecord& rec : m_DeltaRecords)
        m_EraseSlots.push_back(rec.meshGpu->instanceIndex);
    KeepVisitedRenderables(m_DeltaRecords);
    // One order-keeping pass over the retained records for every slot this
    // frame freed or re-prepared, then this frame's records after them.
    m_Submissions.Erase(m_EraseSlots);
    for (const WorldSubmissionRecord& record : m_LaneSubmissions)
        m_Submissions.Append(record);

    m_ReleaseCursor = scene.GetReleasedSlotCount();
    result.Prepared = static_cast<uint32>(m_DeltaRecords.size());
    result.Rebuilt = rebuildCount;
    result.Skipped = skippedCount;
    result.DigestTermsHashed = digestTermsHashed;
    assert(renderables == static_cast<std::size_t>(m_TrackedSlots) + m_Undrawn.RowlessCount() &&
           "a visited renderable ended with neither a row nor an entry");
    m_FullPassStructuralVersion = m_FrameStructuralVersion;
    result.Applied = true;
    return result;
}

void RenderExtractionSystem::GatherHistoryCut(ECS::World& world)
{
    m_HistoryCut.clear();
    world.Query<ECS::Read<Components::TransformHistoryCut>>().IncludeDisabled().Each(
        [this](ECS::EntityHandle e, const Components::TransformHistoryCut&) { m_HistoryCut.push_back(e); });
    if (m_HistoryCut.empty())
        return;
    std::sort(m_HistoryCut.begin(), m_HistoryCut.end());
    // The removals apply at the world's next command flush. A flush in the middle of a frame can remove a tag before a
    // later run of that frame, which is safe: this run wrote the row with no motion. Queue once: a remove of an absent
    // component still moves the structural version.
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    if (m_HistoryCutRemovalVersion == structuralVersion)
        return;
    for (const ECS::EntityHandle e : m_HistoryCut)
        world.RemoveComponent<Components::TransformHistoryCut>(e);
    m_HistoryCutRemovalVersion = structuralVersion;
}

void RenderExtractionSystem::Update(ECS::World& world, float32 deltaTime)
{
    // Before the early returns: a world that draws nothing still queues the removal of its cuts.
    GatherHistoryCut(world);

    RenderServices* rs = m_RenderServices;
    if (!rs)
        return;

    auto* scene = rs->GetGPUScene();
    if (!scene)
        return;

    const uint64 worldId = world.GetWorldId();
    // The host declares its game view after extraction, so the camera's pause reaches the view here,
    // before the view fingerprints and the submissions read it.
    ApplyActiveCameraWorldPause(rs->Views(), world);

    // prevTransform settle discipline: the LastPrevDiffers settle rebuild may
    // fire only on the FIRST extraction run of a feed swap window — a
    // same-window re-run (editor passive refresh) steps the same frame again
    // and must not zero a fresh mover's motion vector.
    {
        const uint64 swapGen = world.GetComponentDirtyFeed().SwapGeneration();
        m_AllowPrevSettle = (m_SettleWorldId != worldId) || (m_SettleSwapGen != swapGen);
        m_SettleWorldId = worldId;
        m_SettleSwapGen = swapGen;
    }

    // A2.1 sub-phase timing. Wall-clock at phase boundaries only — no
    // per-instance timers. Accumulators stay local; a snapshot is published to
    // RenderServices at the end for get_render_stats.
    using ExtractionClock = std::chrono::steady_clock;
    const auto extractStart = ExtractionClock::now();
    double changeProbesMs = 0.0;
    double lightsMs = 0.0;
    double volumesMs = 0.0;
    double particlesMs = 0.0;
    double lightSortMs = 0.0;
    double gatherMs = 0.0;
    double processMs = 0.0;
    double prepareMs = 0.0; // full-lane parallel prepare (0 on fast frames)
    double applyMs = 0.0;   // full-lane serial apply (0 on fast frames)
    double submitMs = 0.0;
    uint32_t rebuildCount = 0;
    uint32_t skippedCount = 0;
    uint32_t digestTermsHashed = 0;
    uint32_t recordCountOut = 0;
    uint32_t submissionCountOut = 0;
    uint32_t oceanCountOut = 0;
    const auto elapsedMs = [](ExtractionClock::time_point a, ExtractionClock::time_point b)
    { return std::chrono::duration<double, std::milli>(b - a).count(); };

    const bool trace = IsFrameTraceEnabled();
    const uint32_t sceneFrameIndex = scene->GetFrameIndex();
    if (trace)
    {
        Logger::Log::Debug(
            "[FrameTrace] frame={} phase=RenderExtraction.Begin world={} worldId={}",
            sceneFrameIndex,
            static_cast<const void*>(&world),
            worldId);
    }

    // ---- Dirty-feed lane decision (fusion S2b) ----
    // All-or-nothing per frame: every precondition E1-E11 is evaluated every
    // frame regardless of lane (triggers consumed, never latched stale — the
    // TLAS m_NeedsReconcile precedent); any failure runs the shipped full
    // lane below unchanged, which self-repairs everything and re-primes
    // every fast-path cache at its end.
    uint32_t escalationReasons = 0;
    bool fastFrame = false;
    // Set when a lane ran: with no view, none does.
    bool laneRan = false;
    // Releases that this frame's structural lane makes or finds have log numbers from here on.
    const uint64 releaseCursor = m_ReleaseCursor;
    m_DeltaPreparedIds.clear();
    uint32_t feedPatchedCount = 0;
    uint32_t subsetRefreshedCount = 0;
    uint32_t subsetReadCount = 0;
    uint32_t subsetMotionCount = 0;
    // L1b: fresh caster-change attribution each frame (the published set explains
    // exactly this frame's caster content-version bump, if one happens).
    m_ChangedCasterSpheres.clear();
    m_MovedStaticCasterCount = 0;
    m_MovedDynamicCasterCount = 0;
    m_ReleaseLogLost = false;
    m_PosedCasterSpheres.clear();
    m_PosedCasterCount = 0;
    m_RecentlyChangedCasters.NextRun();
    // The overrides of this tick, written before extraction.
    const InstanceRowOverridesState* overridesState = world.GetSingleton<InstanceRowOverridesState>();
    m_FrameRowOverrides = overridesState ? overridesState->Overrides : nullptr;
    m_FrameRowOverridesVersion = m_FrameRowOverrides ? m_FrameRowOverrides->GetVersion() : 0u;
    {
        GE_CPU_PROFILE_SCOPE("RenderExtraction.ChangeProbes");
        const auto changeProbesStart = ExtractionClock::now();
        fastFrame = EvaluateFastPathPreconditions(world, worldId, escalationReasons);
        changeProbesMs = elapsedMs(changeProbesStart, ExtractionClock::now());
    }
    // Sampled before the full lane re-primes the caches it compares against.
    const bool onDemandViewChurnOnly =
        !fastFrame && IsOnDemandViewChurnOnly(world, escalationReasons);

    // Note: BeginWorldDrawFrame() is now called by RenderingLoop::Update()
    // before any system runs, so all extraction systems (terrain, render,
    // particles) start from a clean slate.

    bool deltaFrame = !fastFrame && IsCoveredByDeltaLane(escalationReasons);
    StructuralDeltaResult delta;

    // Fast and delta frames skip CLEANUP: disable/removal transitions are E4/E5
    // triggers the fast lane escalates on and the delta lane's count check
    // sends to the full lane, so their rows are tombstoned on the full-lane frame
    // (Q3) — and the O(N) Write<MeshGPUData> grant stops stamping idle chunks.
    if (!fastFrame && !deltaFrame)
        ReleaseUngatheredInstances(world, *scene);

    // Extract lights (CPU-side) for future Forward+/Deferred lighting passes.
    // Today this is used for diagnostics and to establish a stable data path.
    const auto lightsStart = ExtractionClock::now();
    uint32_t lightCount = 0;
    {
        GE_CPU_PROFILE_SCOPE("RenderExtraction.Lights");
        world.Query<
                 GameEngine::ECS::Read<GameEngine::Components::WorldTransform>,
                 GameEngine::ECS::Read<GameEngine::Components::Light>>()
            .Each([&](GameEngine::ECS::EntityHandle e,
                      const GameEngine::Components::WorldTransform& xf,
                      const GameEngine::Components::Light& light)
                  {
                      GameEngine::Engine::Renderer::ExtractedLight out{};
                      out.SortId = e.Bits(); // stable tie-break for the contribution sort
                      out.type = light.Type;
                      // Resolve photometric controls (color temperature + physical-intensity unit)
                      // into the plain GPU color/intensity — the same resolve ocean/terrain use, so
                      // every light consumer agrees. The GPU path is unchanged.
                      GameEngine::Components::ResolveLightColorIntensity(light, out.color, out.intensity);
                      out.range = light.Range;
                      out.innerAngle = light.InnerAngle;
                      out.outerAngle = light.OuterAngle;
                      out.areaShape = light.AreaShape;
                      out.areaWidth = light.AreaWidth;
                      out.areaHeight = light.AreaHeight;
                      out.areaRadius = light.AreaRadius;
                      out.falloff = light.Falloff;
                      out.decay = light.Decay;
                      out.fogContribution = std::max(light.FogContribution, 0.0f);
                      out.fogDensityBoost = std::max(light.FogDensityBoost, 0.0f);
                      out.fogAnisotropy = std::clamp(light.FogAnisotropy, -0.95f, 0.95f);
                      out.fogOriginFade = Math::Clamp01(light.FogOriginFade);
                      out.castsLight = light.CastsLight ? 1u : 0u;
                      out.castsShadows = light.CastsShadows ? 1u : 0u;
                      out.cascadeCount = light.CascadeCount;
                      static_assert(static_cast<uint32_t>(Components::LightShadowTier::Inherit) == 0u,
                                    "kPunctualShadowTierInherit must match LightShadowTier::Inherit");
                      out.shadowResolutionTier =
                          static_cast<uint32_t>(light.ShadowResolutionTier);
                      out.shadowAngularDiameter = std::max(light.ShadowAngularDiameter, 0.0f);

                      out.positionWS = xf.GetPosition();

                      // Shine along entity forward (+Z column). Matches cameras and Unity.
                      StoreLightAxis(Mathematics::Vector3(xf.Basis[2]), out.directionWS);
                      StoreLightAxis(Mathematics::Vector3(xf.Basis[0]), out.rightWS);
                      StoreLightAxis(Mathematics::Vector3(xf.Basis[1]), out.upWS);

                      rs->SubmitLight(worldId, out);
                      ++lightCount; });
    }
    lightsMs = elapsedMs(lightsStart, ExtractionClock::now());

    {
        GE_CPU_PROFILE_SCOPE("RenderExtraction.Volumes");
        const auto volumesStart = ExtractionClock::now();
        ExtractPostProcessVolumes(world, worldId, rs);
        volumesMs = elapsedMs(volumesStart, ExtractionClock::now());
    }
    rs->SetWorldWind(worldId, SceneWindAtMainCamera(world, *rs, worldId));

    // World mesh extraction: MeshRenderer entities resolved via MeshGPURegistry +
    // MaterialRegistry and backed by GPUScene instances via MeshGPUData.
    {
        GE_CPU_PROFILE_SCOPE("RenderExtraction.Meshes");
        const auto& views = rs->Views().GetViews();
        if (!views.empty())
        {
            auto& meshReg = rs->GetMeshGPURegistry();
            auto& matReg = rs->Materials().Registry();

            std::vector<const GameEngine::Rendering::ViewDesc*>& matchingViews = m_MatchingViews;
            matchingViews.clear();
            matchingViews.reserve(views.size());
            for (const auto& view : views)
            {
                if (!ViewDrawsWorld(view, worldId))
                    continue;
                matchingViews.push_back(&view);
                // Every participating view is extracted this frame, one on no layer included: its
                // image (clear and sky) is current, so its controller presents it instead of the
                // last one.
                if (view.Participates())
                    rs->Views().MarkViewExtracted(view.id, sceneFrameIndex);
            }
            rs->Views().MarkWorldExtracted(worldId, sceneFrameIndex);

            if (IsExtractionDiagEnabled())
            {
                // Delta-only: only log when values change.
                static thread_local uint32_t s_PrevTotal = 0, s_PrevMatching = 0;
                const uint32_t curTotal = static_cast<uint32_t>(views.size());
                const uint32_t curMatching = static_cast<uint32_t>(matchingViews.size());
                if (s_PrevTotal != curTotal || s_PrevMatching != curMatching)
                {
                    s_PrevTotal = curTotal;
                    s_PrevMatching = curMatching;
                    Logger::Log::Info(
                        "RenderExtraction: worldId={} totalViews={} matchingViews={} (changed)",
                        worldId, curTotal, curMatching);
                }
            }

            static bool sWorldDiagLogged = false;

            // Renderable-membership digest for this world: what content is
            // rendered, not where it is. Terms hash STABLE identities (registry
            // handle, material asset ref) so recycled GPUScene slot indices
            // can't alias distinct content, and are combined with a wrapping
            // SUM so archetype iteration order can't move the digest. Published
            // every frame — including an empty one, so deleting the last
            // renderable still registers as a change. Visibility toggles count
            // as membership by design (a hidden object should leave probe
            // captures); transforms and transient particles are excluded.
            using GameEngine::Hashing::kFnv1a64OffsetBasis;
            uint64 contentDigest = kFnv1a64OffsetBasis;

            // A structural delta contributes before the patch and animated rows. Publish the whole
            // list under one lock after the last contributing pass.
            auto& movers = m_ParallelState->frameMovers;
            movers.clear();
            m_ParallelState->emptyRenderers.clear();
            laneRan = true;
            if (deltaFrame)
            {
                delta = RunStructuralDelta(world, *scene, *rs, worldId, matchingViews, meshReg, matReg);
                if (delta.Applied)
                {
                    prepareMs = delta.PrepareMs;
                    applyMs = delta.ApplyMs;
                    rebuildCount = delta.Rebuilt;
                    skippedCount = delta.Skipped;
                    digestTermsHashed = delta.DigestTermsHashed;
                }
                else
                {
                    // Nothing it could not account for is left half-done: the
                    // full lane rebuilds every cache it edited.
                    deltaFrame = false;
                    escalationReasons |= delta.RefusalReasons;
                    ReleaseUngatheredInstances(world, *scene);
                }
            }

            if (fastFrame || deltaFrame)
            {
                // FAST PATH (fusion S2b), also the rest of a structural delta
                // frame: no CLEANUP, no gather, no record store. An O(dirty)
                // patch from the Last* caches + fresh WorldTransform reads, an
                // O(subset) re-prepare for the always-refresh archetypes (both
                // skip what the delta lane re-prepared this run), and a replay
                // of the retained submission set and mesh digest. On a fast
                // frame every input that could invalidate the replay escalated
                // at Update entry; on a delta frame the delta lane re-prepared
                // the renderables whose inputs changed and dropped the freed
                // slots' records.
                const auto processStart = ExtractionClock::now();
                feedPatchedCount = PatchDirtyInstances(world, *scene, fastFrame);
                const SubsetRefreshCounts subset =
                    RefreshAlwaysRefreshSubset(world, *scene, meshReg, matReg, worldId);
                subsetRefreshedCount = subset.Refreshed;
                subsetReadCount = subset.Read;
                subsetMotionCount = subset.Motion;
                rs->AddFrameMovers(movers);
                processMs = elapsedMs(processStart, ExtractionClock::now());

                // Counters describe the last full pass on fast frames (D8).
                recordCountOut = static_cast<uint32_t>(m_Records.size());
                submissionCountOut = static_cast<uint32_t>(m_Submissions.Size());
                // This world freed no slot since the last run (a release is a
                // structural change), so the entries are other worlds'.
                if (fastFrame)
                    m_ReleaseCursor = scene->GetReleasedSlotCount();

                // The retained records are valid. No input of theirs changed on a fast frame. A delta frame prepared
                // each renderable in a changed chunk and each waiting one whose asset is here, and dropped the records
                // of the freed rows. A change of the views takes the full lane.
                if (m_Submissions.Size() != 0)
                {
                    const auto submitStart = ExtractionClock::now();
                    rs->SubmitWorldSubmissions(m_Submissions);
                    submitMs = elapsedMs(submitStart, ExtractionClock::now());
                }

                // Mesh-membership digest replays from the cache; the ocean
                // term is genuinely per-frame and re-added below on both
                // lanes.
                contentDigest = m_CachedMeshDigest;

#if GE_DEBUG_INSTRUMENTATION
                // D9 shadow validator (GE_DEBUG_INSTRUMENTATION — active in
                // Debug and DebugFast, deliberately NOT the adjacent
                // #ifdef _DEBUG tripwire idiom, which DebugFast never
                // compiles): every 256th fast frame,
                // every entity in the patched population must satisfy
                // LastTransformVersion == live Version. A stale entity means
                // a producer bumped Version without a feed emission (managed
                // chunk-span writers are the known A4 residual) or a
                // fast-path bug. No silent reconcile in release — loud, and
                // force the full lane next frame.
                if ((++m_ValidateCounter & 255u) == 0u)
                {
                    uint32_t staleCount = 0;
                    world.Query<GameEngine::ECS::Read<GameEngine::Components::WorldTransform>,
                                GameEngine::ECS::Read<GameEngine::Components::MeshGPUData>>()
                        .Each([&](GameEngine::ECS::EntityHandle entity,
                                  const GameEngine::Components::WorldTransform& wt,
                                  const GameEngine::Components::MeshGPUData& mg)
                              {
                                  if (mg.instanceIndex == GPUScene::kInvalidInstanceIndex ||
                                      mg.meshIndex == 0xFFFFFFFFu || m_Undrawn.OwnsRow(entity))
                                      return; // waits, is a tombstone or has no row: not patched
                                  if (mg.LastTransformVersion != wt.Version)
                                      ++staleCount;
                              });
                    if (staleCount != 0)
                    {
                        Logger::Log::Error(
                            "RenderExtraction: feed shadow validator found {} stale "
                            "instance(s) after a fast frame — a WorldTransform writer "
                            "bumped Version without emitting to the dirty feed (managed "
                            "chunk-span writers are the known residual) or the fast path "
                            "failed to patch. Forcing the full lane.",
                            staleCount);
                        m_ValidatorForceFull = true;
                    }
                }
#endif
            }
            else
            {
            m_Records.clear();
            m_LaneSubmissions.clear();
            auto& records = m_Records;
            auto& submissions = m_LaneSubmissions;

            m_GatheredUndrawn.clear();
            const auto gatherStart = ExtractionClock::now();
            auto renderables = RenderableQuery(world);
            AppendRenderableRecords(renderables, records, m_GatheredUndrawn);
            gatherMs = elapsedMs(gatherStart, ExtractionClock::now());
            recordCountOut = static_cast<uint32_t>(records.size());

            const bool extractDiag = IsExtractionDiagEnabled();
            if (extractDiag)
            {
                // Delta-only: only log when entity count changes.
                static thread_local uint32_t s_PrevRecords = 0xFFFFFFFFu;
                const uint32_t curRecords = static_cast<uint32_t>(records.size());
                if (s_PrevRecords != curRecords)
                {
                    s_PrevRecords = curRecords;
                    Logger::Log::Info("RenderExtraction: entityRecords={} (changed)", curRecords);
                }
            }

            const auto processStart = ExtractionClock::now();
            if (!records.empty())
            {
                // PROCESS (A2.1): parallel prepare + serial apply. Fills
                // submissions, contentDigest and the rebuild and skipped
                // counters, plus the prepare/apply sub-splits.
                ProcessRecordsParallel(
                    world, *scene, *rs, worldId, matchingViews, meshReg, matReg,
                    records, submissions, *m_ParallelState,
                    contentDigest, digestTermsHashed, rebuildCount, skippedCount, prepareMs, applyMs,
                    m_AllowPrevSettle, m_FrameRowOverrides, m_HistoryCut,
                    [this](uint32 slot, bool recentlyChanged, const GPUInstance& previous, const GPUInstance& current,
                           RecentlyChangedCasters::RowWrite write, bool changedOutsideRow)
                    { TrackWrittenCaster(slot, recentlyChanged, previous, current, write, changedOutsideRow); });
                rs->AddFrameMovers(movers);
                processMs = elapsedMs(processStart, ExtractionClock::now());
                submissionCountOut = static_cast<uint32_t>(submissions.size());
                if (trace && !sWorldDiagLogged)
                {
                    sWorldDiagLogged = true;
                    Logger::Log::Info(
                        "RenderExtraction: views={}, records={}, submissions={}",
                        static_cast<uint32_t>(views.size()),
                        static_cast<uint32_t>(records.size()),
                        static_cast<uint32_t>(submissions.size()));
                }
            }

            RebuildKeyedRenderableState(*scene);
            if (extractDiag)
                LogUndrawnCounts(submissions.size(), m_Undrawn);
            // The retained set, not the lane's list: the draw lists follow its revision, so the next frame patches them.
            if (m_Submissions.Size() != 0)
            {
                const auto submitStart = ExtractionClock::now();
                // A world without a dirty feed gives a copy: this extraction can run for the next world, which edits the
                // retained set, before the records are merged (the lanes of the model thumbnails).
                if ((escalationReasons & kEscalationFeedDisabled) != 0u)
                    rs->SubmitWorldSubmissions(m_Submissions.Records());
                else
                    rs->SubmitWorldSubmissions(m_Submissions);
                submitMs = elapsedMs(submitStart, ExtractionClock::now());
            }

            // Fast-path cache re-prime. The full lane is the sole repair
            // path: everything the fast frames patch against or replay is
            // rebuilt here, unconditionally, whatever the escalation reason.
            // Mesh-only digest (the per-frame ocean term is re-added on
            // both lanes below, before the publish).
            m_CachedMeshDigest = contentDigest;
            m_Subset.Rebuild(world, m_FrameEntryVersion);
            m_LastMaterialDrawnState = m_FrameMaterialDrawnState;
            m_LastRowOverridesVersion = m_FrameRowOverridesVersion;
            m_LastViewFingerprint = m_FrameViewFingerprints.All;
            m_LastPersistentViewFingerprint = m_FrameViewFingerprints.Persistent;
            // E4 compare value: the version this frame entered with. The
            // full lane makes no structural change (MeshGPUData exists from
            // the entity's creation), so a structural change made beside it
            // this frame still escalates the next one.
            m_FullPassStructuralVersion = m_FrameStructuralVersion;
            m_CachesPrimed = true;
            m_CachesWorldId = worldId;
            } // full lane

            // A row left behind would draw its old mesh, material and shadow while another renderer uses both.
            for (Components::MeshGPUData* const meshGpu : m_ParallelState->emptyRenderers)
                TombstoneInstance(*scene, *meshGpu);

            // Ocean surfaces are feature-rendered (no MeshRenderer record) but
            // still change what a probe capture photographs — fold their
            // presence in so creating or removing an ocean recaptures a "Once"
            // probe like any other geometry change. Terrain and particle
            // emitters are NOT covered yet: content rendered by those features
            // does not reach this digest.
            {
                // Arbitrary stable tag for "an ocean renderer".
                constexpr uint64 kOceanContentTag = 0x0CEA0CEAull;
                const uint64 oceanTerm =
                    GameEngine::Hashing::Fnv1a64Value(kFnv1a64OffsetBasis, kOceanContentTag);
                world.Query<GameEngine::ECS::Read<GameEngine::Components::OceanRenderer>>()
                    .Each([&](const GameEngine::Components::OceanRenderer&)
                          {
                              contentDigest += oceanTerm;
                              ++oceanCountOut;
                          });
            }

            rs->SetWorldRenderContentDigest(worldId, contentDigest);
        }
        else
        {
            // Neither lane ran, but the entry evaluation already consumed
            // the window-delivered triggers (E3 guard window, E5 gates, E6
            // mesh changes) with no lane to act on them. Drop the prime so
            // the next gated frame takes the full lane locally, instead of
            // relying on the E9 fingerprint's storage point and view-id
            // monotonicity to force it from a distance.
            m_CachesPrimed = false;
        }
    }

    // After every lane: a caster written this frame is not still. A join posts its own static change, so
    // the frame it lands on draws the static layers it touches again: no frame draws a caster in neither class.
    const uint32 joinedCasters = m_RecentlyChangedCasters.JoinStillCasters(
        scene->GetInstances(), Rendering::PackWorldKey16(worldId),
        [scene, this](uint32 slot, const GPUInstance& row, const GPUInstance& still)
        {
            // The join clears the dynamic flag: the rows differ in a caster input.
            TrackChangedCasterSphere(row, still, ShadowCasterChangeSource::Transform);
            scene->UpdateInstance(slot, still);
        });
    // The casters changed when the full lane ran (not only for OnDemand view churn), the fast lane patched a
    // moved row or refreshed or tombstoned a skinned or animated carrier, or a still caster joined the static class.
    // Camera motion is none of these; RaiseAnimatedVertexModifierContentSignals posts vertex-modifier content.
    const bool contentChanged = (!fastFrame && !onDemandViewChurnOnly) ||
                                feedPatchedCount > 0 || subsetRefreshedCount > 0 || joinedCasters > 0;
    const bool poseChanged = rs->HasUnnamedSkinPoseChange(worldId);
    if (poseChanged && laneRan)
        NamePosedCasters(*scene, worldId);
    if (contentChanged && !fastFrame)
        TrackReleasedCasterSpheres(*scene, releaseCursor, worldId);
    // A changed frame posts a caster change, except a full-lane frame that names no caster. The change names
    // the caster rows that every lane wrote or released, so far lights keep their maps. An unnamed cause affects
    // every light.
    const uint32 unnamedRowCauses = UnnamedRowChangeCauses(escalationReasons, !fastFrame && !deltaFrame);
    const bool unattributed = unnamedRowCauses != 0u;
    if (contentChanged && (fastFrame || unattributed || !m_ChangedCasterSpheres.empty()))
        rs->NotifyShadowCasterContentChanged(
            worldId,
            unattributed ? std::span<const ShadowCasterChangeSphere>{}
                         : std::span<const ShadowCasterChangeSphere>(m_ChangedCasterSpheres),
            unattributed ? ShadowCasterChangeScope::Unbounded : ShadowCasterChangeScope::Bounded);
    // The posts of the tick come first, so an overflow of the extraction's own changes shows in the same tick.
    const uint32 casterOverflow = rs->TakeShadowCasterSphereOverflow(worldId);
    uint32 unboundedCasterCauses = contentChanged ? unnamedRowCauses : 0u;
    if (casterOverflow != 0u)
        unboundedCasterCauses |= kUnboundedListOverflow;
    if (poseChanged && !laneRan)
        unboundedCasterCauses |= kUnboundedPoseUnnamed;
    if (poseChanged && !IsShadowProximityKeyingEnabled())
        unboundedCasterCauses |= kUnboundedProximityOff;
    // Idle-recompute-elision content version: the same lane verdict. The
    // animated-vertex term that also belongs here is raised by the batch-key
    // derivation, which sees every producer's records rather than this lane's.
    if (contentChanged)
        rs->NotifyRenderContentChanged(worldId);

    // The particles come last: their simulation runs on the job workers beside everything above, and Extract joins it.
    {
        GE_CPU_PROFILE_SCOPE("RenderExtraction.Particles");
        const auto particlesStart = ExtractionClock::now();
        m_Particles.Extract(world, worldId, rs, deltaTime);
        particlesMs = elapsedMs(particlesStart, ExtractionClock::now());
    }
    // Single source of truth: order the world's lights strongest-first after
    // every SubmitLight, the particle lights included, and before any consumer
    // (LightUploadNode packing and the shadow-index builders both walk this
    // list in the same order).
    {
        GE_CPU_PROFILE_SCOPE("RenderExtraction.LightSort");
        const auto lightSortStart = ExtractionClock::now();
        rs->FinalizeWorldLights(worldId);
        lightSortMs = elapsedMs(lightSortStart, ExtractionClock::now());
    }
    if (IsLightDiagEnabled())
        Logger::Log::Info("RenderExtraction: extracted {} lights, {} of them from particles (worldId={})",
                          rs->GetWorldLights(worldId).size(), rs->GetWorldLights(worldId).size() - lightCount, worldId);

    // Publish A2.1 sub-phase timings. Ring the last-frame totals so a single
    // poll sees a stable windowed mean/max under the bench's low FPS.
    {
        const double totalMs = elapsedMs(extractStart, ExtractionClock::now());
        m_StatWindow[m_StatWindowHead] =
            ExtractionStatSample{totalMs,   gatherMs,  processMs, prepareMs,
                                 applyMs,   fastFrame, unboundedCasterCauses != 0u};
        m_StatWindowHead = (m_StatWindowHead + 1) % kExtractionStatsWindow;
        if (m_StatWindowCount < kExtractionStatsWindow)
            ++m_StatWindowCount;

        double totalSum = 0.0, gatherSum = 0.0, processSum = 0.0, totalMax = 0.0;
        double prepareSum = 0.0, applySum = 0.0;
        uint32_t fastFramesInWindow = 0;
        uint32_t unboundedCasterFramesInWindow = 0;
        for (std::size_t i = 0; i < m_StatWindowCount; ++i)
        {
            const auto& s = m_StatWindow[i];
            totalSum += s.totalMs;
            gatherSum += s.gatherMs;
            processSum += s.processMs;
            prepareSum += s.prepareMs;
            applySum += s.applyMs;
            totalMax = std::max(totalMax, s.totalMs);
            if (s.fastFrame)
                ++fastFramesInWindow;
            if (s.unboundedCasters)
                ++unboundedCasterFramesInWindow;
        }
        const double invCount = m_StatWindowCount ? 1.0 / static_cast<double>(m_StatWindowCount) : 0.0;

        RenderExtractionStats stats{};
        stats.TotalMs = totalMs;
        stats.ChangeProbesMs = changeProbesMs;
        stats.LightsMs = lightsMs;
        stats.VolumesMs = volumesMs;
        stats.ParticlesMs = particlesMs;
        stats.LightSortMs = lightSortMs;
        stats.GatherMs = gatherMs;
        stats.ProcessMs = processMs;
        stats.PrepareMs = prepareMs;
        stats.ApplyMs = applyMs;
        stats.SubmitMs = submitMs;
        stats.TotalMsMean = totalSum * invCount;
        stats.GatherMsMean = gatherSum * invCount;
        stats.ProcessMsMean = processSum * invCount;
        stats.PrepareMsMean = prepareSum * invCount;
        stats.ApplyMsMean = applySum * invCount;
        stats.TotalMsMax = totalMax;
        stats.RecordCount = recordCountOut;
        stats.SubmissionCount = submissionCountOut;
        stats.RebuildCount = rebuildCount;
        stats.SkippedCount = skippedCount;
        stats.FastFrame = fastFrame ? 1u : 0u;
        stats.FastFramesInWindow = fastFramesInWindow;
        stats.WindowTicks = static_cast<uint32_t>(m_StatWindowCount);
        stats.EscalationReasonBits = escalationReasons;
        stats.FeedPatchedCount = feedPatchedCount;
        stats.DeltaFrame = deltaFrame ? 1u : 0u;
        stats.DeltaPreparedCount = delta.Prepared;
        stats.DigestTermsHashed = digestTermsHashed;
        stats.SubsetRefreshedCount = subsetRefreshedCount;
        stats.SubsetReadCount = subsetReadCount;
        stats.SubsetMotionCount = subsetMotionCount;
        stats.SubsetMemberCount = static_cast<uint32_t>(m_Subset.Size());
        stats.PendingMeshEntry = m_Undrawn.Count(RenderableState::PendingMesh);
        stats.PendingMaterialLoad = m_Undrawn.Count(RenderableState::PendingMaterial);
        stats.PendingPipeline = m_Undrawn.Count(RenderableState::PendingPipeline);
        stats.PendingSentinelIndex = m_Undrawn.Count(RenderableState::PendingGpuIndex);
        stats.PendingPose = m_Undrawn.Count(RenderableState::PendingPose);
        stats.WaitingCount = m_Undrawn.Count(RenderableState::WaitsForMesh) +
                             m_Undrawn.Count(RenderableState::WaitsForMaterial);
        stats.RefusedRowCount = m_Undrawn.Count(RenderableState::Refused);
        stats.PosedCasterCount = m_PosedCasterCount;
        stats.MovedDynamicCasterCount = m_MovedDynamicCasterCount;
        stats.MovedStaticCasterCount = m_MovedStaticCasterCount;
        stats.CasterChangeOverflowBits = casterOverflow;
        stats.UnboundedCasterCauseBits = unboundedCasterCauses;
        stats.UnboundedCasterFramesInWindow = unboundedCasterFramesInWindow;
        const Particles::ParticleExtractionStats particles = m_Particles.Stats();
        stats.ParticleEmitterCount = particles.EmitterCount;
        stats.LiveParticles = particles.LiveParticles;
        stats.ParticleSimulationMs = particles.SimulationMs;
        stats.VolumeCount = static_cast<uint32_t>(m_Volumes.size());
        stats.OceanCount = oceanCountOut;
        m_Stats = stats;
    }

    if (trace)
    {
        Logger::Log::Debug(
            "[FrameTrace] frame={} phase=RenderExtraction.End world={} worldId={}",
            sceneFrameIndex,
            static_cast<const void*>(&world),
            worldId);
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
