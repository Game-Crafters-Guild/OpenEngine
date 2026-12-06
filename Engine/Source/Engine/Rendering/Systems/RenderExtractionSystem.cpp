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
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelMaterialState/ModelMaterialStateSetup.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "CameraExposureStamp.h"
#include "Engine/Rendering/Exposure.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Systems/WorldInstanceRow.h"
#include "InstanceRowOverrides.h"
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
#include "Components/Rendering/Ocean.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "GPUFogParticles/GPUFogParticlesMaterial.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Ocean/OceanRenderFeature.h"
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
    static bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_FRAME_TRACE");
        if (!env || !*env)
        {
            return false;
        }

        // Treat "0" as explicit off; anything else enables tracing.
        return !(env[0] == '0' && env[1] == '\0');
    }();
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

// Fusion S3 lane selector: the dirty-feed fast path is the default;
// GE_EXTRACTION_FEED=0 pins the full lane (ON-unless-"0", the standard
// flag idiom — unset/empty/non-"0" all mean ON). Process-static latch —
// unit tests select the lane through the constructor bool seam instead of
// per-fixture env pins (the flip arc's G1 lesson).
inline bool IsExtractionFeedEnabled()
{
    static bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_EXTRACTION_FEED");
        if (!env || !*env)
            return true;
        return !(env[0] == '0' && env[1] == '\0');
    }();
    return s_Enabled;
}

// Ceiling on the always-refresh subset, in unique carrier entities: its
// re-prepare loop is serial and re-resolves every input of a carrier, so past
// this many carriers the parallel full lane is cheaper. 4096 is the value the
// subset shipped against; a skinned-N sweep is the datum that could move it.
// Bulk motion has no ceiling: the patch lane runs in parallel at any count.
constexpr uint32_t kMaxAlwaysRefreshDefault = 4096u;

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
        // Drop only: the record waits on an asset or pipeline still arriving (E8), so the next pass retries it.
        bool pending = false;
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
    struct DiagCounters
    {
        uint32 skipNoMeshHandle = 0u;
        uint32 skipNoMeshEntry = 0u;
        uint32 skipNoMatGuid = 0u;
        uint32 skipNoMatFound = 0u;
        uint32 skipNoPipeline = 0u;
        uint32 rebuildCount = 0u;
        uint32 skippedCount = 0u;
        // Fusion E8 pending-transient shapes counted UNCONDITIONALLY (the
        // diag-gated skipNoMatFound above stays diagnostics-only). Together
        // with skipNoMeshEntry/skipNoPipeline these are the records the fast
        // path must keep retrying via the full lane until they render —
        // load-bearing for the sentinel->valid mesh re-register shape
        // (correctness F2), not just streaming latency.
        uint32 pendingMaterialLoad = 0u;
        uint32 pendingSentinelIndex = 0u;
    };

    struct ChunkResult
    {
        uint64 digestPartial = 0u;               // Σ recDigest over this chunk (wrapping)
        uint32 digestHashCount = 0u;             // RecordDigestTerm evaluations in this chunk
        DiagCounters diag{};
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
    std::vector<RenderServices::FrameMoverRecord> patchMovers;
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
                                   const Components::SceneViewHidden*,
                                   const Components::SceneViewHiddenInHierarchy*>;
    std::vector<RefreshRead> refreshReads;
};

namespace
{
using WorldRenderableRecord = RenderExtractionSystem::WorldRenderableRecord;

// L1b: cap on per-frame changed-caster attribution spheres. Past this many
// changed casters the frame is effectively a bulk change — attribution would
// cost more than it saves — so it degrades to an unattributed (every-light)
// bump, exactly the pre-L1b behavior.
constexpr std::size_t kMaxChangedCasterSpheres = 64u;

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

// This frame's and last frame's atlas offsets for an entity's skin palette.
// Current == 0 means "not skinned this frame" (atlas slot 0 is the identity
// block, so a zero offset renders bind pose). Previous ==
// kNoPreviousSkinPalette means there is no last-frame pose to pair with.
//
// That needs its own value rather than Previous := Current: the atlas
// bump-allocates in a stable order, so a settled character keeps the SAME
// offset frame to frame and Previous == Current is the STEADY-STATE case. A
// consumer could not tell the two apart, and would happily index last frame's
// atlas at a range that belonged to whichever runtime occupied it then.
struct SkinPaletteOffsets
{
    uint32 Current = 0u;
    uint32 Previous = RenderServices::kNoPreviousSkinPalette;

    bool Active() const { return Current != 0u; }
};

SkinPaletteOffsets ResolveSkinPaletteOffsets(uint32 skeletonId, bool hasActiveAnimation,
                                             uint32 runtimeId)
{
    SkinPaletteOffsets offsets{};
    if (skeletonId == 0 || !hasActiveAnimation || runtimeId == 0)
        return offsets;
    const auto* runtime = SkeletonStore::Instance().GetRuntime(runtimeId);
    if (runtime == nullptr || runtime->CompactSkinMatrices.empty())
        return offsets;
    offsets.Current = runtime->AtlasPaletteOffsetBones;
    offsets.Previous = runtime->PrevAtlasPaletteValid
                           ? runtime->PrevAtlasPaletteOffsetBones
                           : RenderServices::kNoPreviousSkinPalette;
    return offsets;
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

// Appends the record of one renderable that RenderableQuery visits. HLOD
// residency suppression: a member whose cluster
// is proxy-active (or an inactive proxy entity) has had its GPUScene slot freed
// by the HLODSelectSystem; it is counted in `hlodSkipped`, not recorded, so it
// is not re-added to any view while suppressed. Clearing hlodEvicted
// (proxy-exit) lets the next full lane re-add it via Op::Add. C6: eviction
// never touches mr.enabled / ECS::Disabled, so picking + outline + undo keep
// working off the still-live entity. A renderable whose WorldTransform the
// hierarchy has not resolved yet (Version 0 beside a Transform: created after
// it ran this tick) is counted in `pendingUnresolved`, not recorded: preparing
// it now would draw it at the origin and give its next frame a motion vector
// from there; the pending count (E8) brings it in next frame.
void AppendRenderableRecord(ECS::EntityHandle e, const Components::WorldTransform& xf,
                            const Components::MeshRenderer& mr, const Components::LocalBounds* wb,
                            const Components::SkinnedMeshRenderer* smr, const Components::SkeletonRef* skelRef,
                            const Components::AnimatorRef* anim, const Components::LODGroup* lodGroup,
                            Components::MeshGPUData* meshGpu, bool giEmitter, bool hasLocal, bool editorHidden,
                            std::vector<WorldRenderableRecord>& out, uint32& hlodSkipped, uint32& pendingUnresolved)
{
    if (meshGpu && meshGpu->hlodEvicted)
    {
        ++hlodSkipped;
        return;
    }
    if (!xf.HoldsPose(hasLocal))
    {
        ++pendingUnresolved;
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
    if (smr && smr->skeletonId != 0)
        rec.skeletonId = smr->skeletonId;
    if (skelRef && skelRef->runtimeId != 0)
        rec.runtimeId = skelRef->runtimeId;
    if (anim && anim->ClipIndex != 0)
        rec.hasActiveAnimation = true;
    if (lodGroup)
        rec.lodBias = lodGroup->Bias;
    out.push_back(rec);
}

// Appends a record for every renderable `query` (a RenderableQuery, possibly
// change-filtered) visits.
template <typename QueryT>
void AppendRenderableRecords(QueryT& query, std::vector<WorldRenderableRecord>& out, uint32& hlodSkipped,
                             uint32& pendingUnresolved)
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
                   AppendRenderableRecord(e, xf, mr, wb, smr, skelRef, anim, lodGroup, meshGpu, giEmitter != nullptr,
                                          local != nullptr, hidden != nullptr || hiddenInHierarchy != nullptr, out,
                                          hlodSkipped, pendingUnresolved);
               });
}

// Appends `e`'s record as RenderableQuery would visit it: alive and active, with WorldTransform and MeshRenderer
// present and switched on. An entity that left the query appends nothing. MeshGPUData is read without a write grant:
// the caller stamps it before a row is written.
void AppendEntityRenderableRecord(const ECS::World& world, ECS::EntityHandle e, std::vector<WorldRenderableRecord>& out,
                                  uint32& hlodSkipped, uint32& pendingUnresolved)
{
    if (!world.IsValid(e) || world.HasComponent<ECS::Disabled>(e) || world.HasComponent<ECS::DisabledInHierarchy>(e))
        return;
    const auto* xf = EnabledComponent<Components::WorldTransform>(world, e);
    const auto* mr = EnabledComponent<Components::MeshRenderer>(world, e);
    if (!xf || !mr)
        return;
    AppendRenderableRecord(
        e, *xf, *mr, EnabledComponent<Components::LocalBounds>(world, e),
        EnabledComponent<Components::SkinnedMeshRenderer>(world, e), EnabledComponent<Components::SkeletonRef>(world, e),
        EnabledComponent<Components::AnimatorRef>(world, e), EnabledComponent<Components::LODGroup>(world, e),
        const_cast<Components::MeshGPUData*>(EnabledComponent<Components::MeshGPUData>(world, e)),
        EnabledComponent<Components::GIEmitter>(world, e) != nullptr,
        EnabledComponent<Components::Transform>(world, e) != nullptr,
        EnabledComponent<Components::SceneViewHidden>(world, e) != nullptr ||
            EnabledComponent<Components::SceneViewHiddenInHierarchy>(world, e) != nullptr,
        out, hlodSkipped, pendingUnresolved);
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
                   RenderServices& rs, uint64 worldId, bool extractDiag,
                   const GPUScene& scene, bool allowPrevSettle, const InstanceRowOverrides* rowOverrides)
{
    using Op = RenderExtractionParallelState::Op;
    out.op = Op::Drop;
    out.subCount = 0u;
    out.pending = false;
    out.hasFarSphere = false;

    // Membership digest term — accumulated for EVERY record BEFORE the readiness
    // gates below (so streaming/recompiling assets don't thrash probe rebakes).
    const uint64 digestTerm = RecordDigestTerm(rec, cr.digestHashCount);
    out.digestTerm = digestTerm;
    cr.digestPartial += digestTerm;

    MeshGPUHandle meshHandle(rec.meshRenderer.meshGpuHandleId);
    if (!meshHandle.IsValid())
    {
        ++cr.diag.skipNoMeshHandle;
        return;
    }
    const auto* meshEntry = meshReg.Find(meshHandle);
    if (!meshEntry)
    {
        ++cr.diag.skipNoMeshEntry;
        out.pending = true;
        return;
    }

    const Material* material = nullptr;
    {
        const GameEngine::GUID matGuid = DrawnMaterialGuid(rec.meshRenderer, meshEntry);
        if (!matGuid.IsNull())
        {
            material = matReg.Find(matGuid);
            if (!material)
            {
                // Non-null GUID with no registered material: may still stream
                // in — E8-pending. A GUID whose asset was deleted from disk
                // never resolves and is retried by every pass, silently but
                // attributably (the per-shape stats row, correctness F6).
                ++cr.diag.pendingMaterialLoad;
                out.pending = true;
                if (extractDiag)
                    ++cr.diag.skipNoMatFound;
            }
        }
        else if (extractDiag)
        {
            // Null GUID is permanently unrenderable, NOT pending: a later
            // assignment is a MeshRenderer value write -> E5, and a later
            // follow material is a mesh registry event -> E6.
            ++cr.diag.skipNoMatGuid;
        }
    }
    if (!material)
        return;
    if (!material->GetGraphicsPipelineId().IsValid())
    {
        ++cr.diag.skipNoPipeline;
        out.pending = true;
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
        ++cr.diag.pendingSentinelIndex;
        out.pending = true;
        return;
    }

    const uint32 flags = ComputeInstanceFlags(rec.meshRenderer.shadowCasting,
                                              !hasBounds || rec.bounds.CastShadows,
                                              rec.meshRenderer.receiveShadows,
                                              rs.Materials().GetMaterialDepthClass(matIdx),
                                              IsOrderDependentBlendMaterial(*material),
                                              rec.giEmitter, rec.editorHidden,
                                              IsShadowDynamic(rec.skeletonId, *material), worldId);

    // Bone-palette atlas offset (SkinDiag logging is intentionally omitted here —
    // it is env-gated diagnostics that would log unordered from workers).
    const SkinPaletteOffsets paletteOffsets =
        ResolveSkinPaletteOffsets(rec.skeletonId, rec.hasActiveAnimation, rec.runtimeId);
    const uint32 skinPaletteOffset = paletteOffsets.Current;

    const float boundsRadius = hasBounds ? rec.bounds.Box.Radius() : -1.0f;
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
        !(allowPrevSettle && meshGpu->LastPrevDiffers) &&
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
        ++cr.diag.skippedCount;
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
    ++cr.diag.rebuildCount;
    Mathematics::Vector3Int sector;
    const Mathematics::Matrix4x4 localMatrix =
        GameEngine::Engine::Renderer::SectorLocalMatrix(rec.worldTransform, sector);
    const bool hasHistory = meshGpu->instanceIndex != GPUScene::kInvalidInstanceIndex;
    const Mathematics::Matrix4x4 prevMatrix =
        hasHistory ? LastFrameMatrix(scene.GetInstances()[meshGpu->instanceIndex].transform, *meshGpu, sector)
                   : localMatrix;
    const int32 secX = sector.x;
    const int32 secY = sector.y;
    const int32 secZ = sector.z;
    BuildGpuInstancePayload(out.payload, localMatrix, prevMatrix, hasBounds,
                            boundsCenter, boundsRadius, mshIdx, matIdx, flags,
                            lodBias, skinPaletteOffset, rec.runtimeId, secX, secY, secZ,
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

// The patch lane's per-write build for writes [begin, end): the GPUScene row
// from the fresh WorldTransform and the entity's Last* caches, and, when its
// prevTransform differs, its frame-mover record. Skinned entities never reach
// this lane (every one is an always-refresh member), so no mover carries a pose
// delta or a previous palette. Reads GPUScene rows (the previous transform) and
// writes only the writes' own slots and their entities' MeshGPUData, so
// disjoint ranges run concurrently; GPUScene is not written here.
void BuildPatchedInstances(std::span<const RenderExtractionParallelState::DirtyRead> reads,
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
        const bool hasBounds = meshGpu->LastBoundsRadius >= 0.0f; // -1 = extracted without bounds
        Mathematics::Vector3Int sector;
        const Mathematics::Matrix4x4 localMatrix = GameEngine::Engine::Renderer::SectorLocalMatrix(*wt, sector);
        const Mathematics::Matrix4x4 prevMatrix =
            LastFrameMatrix(rows[meshGpu->instanceIndex].transform, *meshGpu, sector);
        BuildGpuInstancePayload(write.Instance, localMatrix, prevMatrix, hasBounds,
                                Vector3(meshGpu->LastBoundsCenter[0], meshGpu->LastBoundsCenter[1],
                                        meshGpu->LastBoundsCenter[2]),
                                meshGpu->LastBoundsRadius,
                                meshGpu->meshIndex, meshGpu->materialIndex, meshGpu->LastFlags,
                                meshGpu->LastLodBias, meshGpu->LastSkinPaletteOffset,
                                meshGpu->LastRuntimeId, sector.x, sector.y, sector.z, mr->RenderLayers);
        const bool differs = PayloadPrevDiffers(write.Instance);
        isMover[i] = (differs && mr) ? 1u : 0u;
        if (isMover[i] != 0u)
            moverRecords[i] = {write.InstanceIndex, MeshGPUHandle(mr->meshGpuHandleId),
                               write.Instance.skinPaletteOffset,
                               RenderServices::kNoPreviousSkinPalette};
        meshGpu->LastTransformVersion = wt->Version;
        meshGpu->LastSectorX = sector.x;
        meshGpu->LastSectorY = sector.y;
        meshGpu->LastSectorZ = sector.z;
        meshGpu->LastPrevDiffers = differs;
    }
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
    MeshGPURegistry& meshReg, MaterialRegistry& matReg, bool extractDiag,
    const std::vector<WorldRenderableRecord>& records,
    std::vector<WorldSubmissionRecord>& submissions,
    RenderExtractionParallelState& state,
    uint64& contentDigest, uint32_t& digestTermsHashed, uint32_t& rebuildCount, uint32_t& skippedCount,
    uint32_t& skipNoMeshHandle, uint32_t& skipNoMeshEntry, uint32_t& skipNoMatGuid,
    uint32_t& skipNoMatFound, uint32_t& skipNoPipeline,
    uint32_t& pendingMaterialLoad, uint32_t& pendingSentinelIndex, uint32_t& refusedRows,
    double& prepareMs, double& applyMs, bool allowPrevSettle, const InstanceRowOverrides* rowOverrides,
    FunctionRef<void(uint32 slot, bool recentlyChanged, const GPUInstance& previous, const GPUInstance& current,
                     RecentlyChangedCasters::RowWrite write)>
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
        cr.diag = {};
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
                          matchingViews, rs, worldId, extractDiag, scene, allowPrevSettle, rowOverrides);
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
        rebuildCount += cr.diag.rebuildCount;
        skippedCount += cr.diag.skippedCount;
        skipNoMeshHandle += cr.diag.skipNoMeshHandle;
        skipNoMeshEntry += cr.diag.skipNoMeshEntry;
        skipNoMatGuid += cr.diag.skipNoMatGuid;
        skipNoMatFound += cr.diag.skipNoMatFound;
        skipNoPipeline += cr.diag.skipNoPipeline;
        pendingMaterialLoad += cr.diag.pendingMaterialLoad;
        pendingSentinelIndex += cr.diag.pendingSentinelIndex;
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
            break;
        case Op::Skip:
            // Skip already emitted its submissions (stable index) in prepare.
            // A deforming character still qualifies here: its root transform
            // and every cached field are unchanged, and its palette offset is
            // stable frame to frame (the atlas bump-allocates in a stable
            // order), so nothing about the payload moves even though the pose
            // does. Without this the in-place-animating case — the common one
            // — would never reach the motion-vector pass.
            if (prep.skinPaletteOffset != 0u)
                rs.AddFrameMover(prep.stableInstanceIndex, prep.meshHandle,
                                 prep.skinPaletteOffset, prep.prevSkinPaletteOffset);
            if (prep.hasFarSphere)
                scene.SetInstanceFarSphere(prep.stableInstanceIndex, prep.farSphere);
            break;
        case Op::Update:
        {
            const bool recentlyChanged = RecentlyChangedCasters::MarkChanged(prep.payload);
            trackRowWrite(prep.stableInstanceIndex, recentlyChanged, scene.GetInstances()[prep.stableInstanceIndex],
                          prep.payload, RecentlyChangedCasters::RowWrite::Update);
            scene.UpdateInstance(prep.stableInstanceIndex, prep.payload);
            if (prep.hasFarSphere)
                scene.SetInstanceFarSphere(prep.stableInstanceIndex, prep.farSphere);
            if (prep.continuityBreak)
                scene.BumpInstanceContinuityStamp(prep.stableInstanceIndex);
            // Object motion, pose deformation, or both -> the TAA movers pass
            // draws it this frame.
            if (prep.skinPaletteOffset != 0u || PayloadPrevDiffers(prep.payload))
                rs.AddFrameMover(prep.stableInstanceIndex, prep.meshHandle,
                                 prep.skinPaletteOffset, prep.prevSkinPaletteOffset);
            break;
        }
        case Op::Add:
        {
            // A new row is its own previous row: a new caster is named at its first bounds.
            const bool recentlyChanged = RecentlyChangedCasters::MarkChanged(prep.payload);
            prep.meshGpu->instanceIndex = scene.AddInstance(prep.payload);
            // The scene holds its row limit: the renderer stays slotless and gets no submission.
            if (prep.meshGpu->instanceIndex == GPUScene::kInvalidInstanceIndex)
            {
                ++refusedRows;
                break;
            }
            trackRowWrite(prep.meshGpu->instanceIndex, recentlyChanged, prep.payload, prep.payload,
                          RecentlyChangedCasters::RowWrite::Add);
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

} // namespace

RenderExtractionSystem::RenderExtractionSystem(RenderServices* renderServices)
    : RenderExtractionSystem(renderServices, IsExtractionFeedEnabled())
{
}

RenderExtractionSystem::RenderExtractionSystem(RenderServices* renderServices, std::shared_ptr<Particles::ParticleWorldState> particles)
    : RenderExtractionSystem(renderServices)
{
    m_Particles.SetSimulationState(std::move(particles));
}

RenderExtractionSystem::RenderExtractionSystem(RenderServices* renderServices,
                                               bool feedFastPathEnabled)
    : m_RenderServices(renderServices)
{
    m_ParallelState = std::make_unique<RenderExtractionParallelState>();

    m_FeedFastPath = feedFastPathEnabled;
    if (m_FeedFastPath)
    {
        // The subset is re-prepared every fast frame (heavier per entity than
        // the patch), so a heavy-animation scene stays on the parallel full
        // lane past this ceiling.
        m_MaxAlwaysRefresh = kMaxAlwaysRefreshDefault;
        if (m_RenderServices)
        {
            // E6: mesh registry reload/unregister events. Covers model
            // reloads, the in-place valid->sentinel re-register, and submesh
            // unregisters — a freed GPU row referenced by cached submissions
            // is the one enumerated-trigger hole that fails non-conservatively
            // (wrong-mesh render, correctness F2).
            m_MeshReloadSubscription = m_RenderServices->GetMeshGPURegistry().SubscribeReload(
                [this](const GameEngine::GUID& /*assetGuid*/)
                {
                    // Fires on whatever thread drives the reload; consumed on
                    // the extraction thread in Update (TLAS precedent).
                    m_MeshReloadPending.store(true, std::memory_order_relaxed);
                });
        }
    }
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
    std::vector<VolumetricFogLocalVolume> FogVolumes;
    // True when at least one volume blended into Settings.
    bool Any = false;
    // Dominant spatially contributing volume carrying a ShadowSettingsEffect.
    const PostProcessExtractedVolume* ShadowVolume = nullptr;
};

// Folds the priority-sorted volumes, as seen from the camera's eye, into one settings
// block. With camera volume layers, volumes whose VolumeLayers miss them are skipped.
ResolvedVolumeStack ResolveVolumeStack(std::span<const PostProcessExtractedVolume> volumes,
                                       const Rendering::CameraData* camera,
                                       std::optional<RenderLayerMask> cameraVolumeLayers)
{
    ResolvedVolumeStack stack;
    DominantVolume dominant;
    DominantVolume dominantCubeLut;
    DominantVolume dominantBloomLensDirt;
    DominantVolume dominantFog;
    DominantVolume dominantShadow;
    for (const PostProcessExtractedVolume& v : volumes)
    {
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
            stack.FogVolumes.size() < kMaxVolumetricFogLocalVolumes)
        {
            // The list moves to its frame owner. It is sized at its first local fog volume, so a stack with
            // no local fog volume asks for no memory.
            if (stack.FogVolumes.empty())
                stack.FogVolumes.reserve(std::min<size_t>(volumes.size(), kMaxVolumetricFogLocalVolumes));
            stack.FogVolumes.push_back(v.LocalFogVolume);
        }
        if (v.HasVolumetricFog)
            dominantFog.Consider(v, fogWeight);
    }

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

    // The registry's descriptors in registration order, read in place: the span
    // stays valid for the process lifetime, and reading it allocates nothing.
    const std::span<const GameEngine::Rendering::PostProcessEffectDescriptor* const> effects =
        GameEngine::Rendering::PostProcessEffectRegistry::AllDescriptors();
    const PostProcessExtractContext extractCtx = MakePostProcessExtractContext(world, rs);

    world.Query<
             GameEngine::ECS::Read<GameEngine::Components::PostProcessVolume>,
             GameEngine::ECS::Read<GameEngine::Components::WorldTransform>>()
        .Each([&](GameEngine::ECS::EntityHandle eHandle,
                  const GameEngine::Components::PostProcessVolume& vol,
                  const GameEngine::Components::WorldTransform& xf)
              {
                  PostProcessExtractedVolume ev{};
                  ev.Priority = vol.Priority;
                  ev.BaseWeight = vol.Weight;
                  ev.VolumeLayers = vol.VolumeLayers;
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

                  m_Volumes.push_back(ev); });

    if (m_Volumes.empty())
    {
        // No active volumes: ensure defaults are applied (clears any stale settings from prior frames).
        // Still stamp the default Auto sensor so camera-less views (the editor Scene View) auto-meter
        // even with zero volumes, matching the resolved-volumes path below.
        PostProcessSettings worldSettings{};
        ApplyCameraExposure(worldSettings, ViewRegistry::CameraExposure{});
        rs->SetWorldPostProcessSettings(worldId, worldSettings);
        rs->SetWorldVolumetricFogVolumes(worldId, {});
    }
    else
    {
        std::stable_sort(m_Volumes.begin(), m_Volumes.end(),
                         [](const PostProcessExtractedVolume& a, const PostProcessExtractedVolume& b)
                         { return a.Priority < b.Priority; });

        const Rendering::CameraData* worldCamData = rs->Views().FindMainCameraData(worldId);
        ResolvedVolumeStack worldStack = ResolveVolumeStack(m_Volumes, worldCamData, std::nullopt);
        // Directional shadows are world-global, so the dominant spatially
        // contributing volume carrying a ShadowSettingsEffect wins.
        if (worldStack.ShadowVolume)
            rs->SetWorldShadowSettings(worldId, worldStack.ShadowVolume->ShadowSettings);
        // Exposure is not a volume property; camera-less views (the editor Scene View, which re-derives
        // from the world settings) expose from the world default. Stamp the default Auto sensor onto
        // the blended world settings so a scene with post-processing auto-meters even though no volume
        // carries exposure. Camera-driven views override this per-view from their own sensor below.
        PostProcessSettings worldSettings = worldStack.Any ? worldStack.Settings : PostProcessSettings{};
        ApplyCameraExposure(worldSettings, ViewRegistry::CameraExposure{});
        rs->SetWorldPostProcessSettings(worldId, worldSettings);
        rs->SetWorldVolumetricFogVolumes(worldId, std::move(worldStack.FogVolumes));
    }

    // Per-view filtering: views whose camera registered volume layers via
    // CameraSystem get a filtered blend that only includes volumes whose
    // VolumeLayers intersect the camera's. Views without registered
    // volume layers (e.g. the editor Scene View, which manages its own override) are
    // left untouched and fall back to the world-level settings.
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
            ResolvedVolumeStack viewStack = ResolveVolumeStack(m_Volumes, cam, cameraMask);
            PostProcessSettings perView = viewStack.Settings;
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

            if (any)
            {
                rs->Views().SetViewPostProcessOverride(view.id, perView);
                rs->Views().SetViewVolumetricFogVolumesOverride(view.id, std::move(viewStack.FogVolumes));
            }
            else if (camExp)
            {
                rs->Views().SetViewPostProcessOverride(view.id, perView);
                rs->Views().ClearViewVolumetricFogVolumesOverride(view.id);
            }
            else
            {
                rs->Views().ClearViewPostProcessOverride(view.id);
                rs->Views().ClearViewVolumetricFogVolumesOverride(view.id);
            }
        }
    }
}


bool RenderExtractionSystem::EvaluateFastPathPreconditions(ECS::World& world, uint64 worldId,
                                                           uint32& reasons)
{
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

    // E5 — Changed<> probes over the three record columns extraction reads
    // and never writes, morph carriers included (their MeshRenderer/
    // LocalBounds edits change submission fields the replay depends on).
    // Evaluated every frame on both lanes so the gates advance and edits are
    // consumed, not latched stale (D3).
    const uint64 probeVersion = world.GetGlobalSystemVersion();
    m_ProbeSince.LastRunVersion = std::min({m_ProbeGateMeshRenderer.LastRunVersion,
                                            m_ProbeGateLocalBounds.LastRunVersion,
                                            m_ProbeGateLodGroup.LastRunVersion});
    // Morph carriers are probed too: their MeshRenderer and LocalBounds edits change the submissions that the fast
    // path replays. Idle morph frames take no grants, because the MorphTargetSystem writes are value-gated.
    if (ColumnChangedSince<Components::MeshRenderer>(world, m_ProbeGateMeshRenderer, probeVersion))
        reasons |= kEscalationProbeMeshRenderer;
    if (ColumnChangedSince<Components::LocalBounds>(world, m_ProbeGateLocalBounds, probeVersion))
        reasons |= kEscalationProbeLocalBounds;
    if (ColumnChangedSince<Components::LODGroup>(world, m_ProbeGateLodGroup, probeVersion))
        reasons |= kEscalationProbeLodGroup;

    // E6 — mesh registry reload/unregister event since the last consume.
    if (m_MeshReloadPending.exchange(false, std::memory_order_relaxed))
        reasons |= kEscalationMeshReload;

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

    // E8 — records the last full or delta pass skipped as transiently unrenderable
    // must be retried until they render. Load-bearing for correctness, not
    // just streaming latency: the sentinel->valid mesh re-register shape is
    // covered ONLY by this counter (correctness F2).
    if (m_LastPendingTransient != 0)
        reasons |= kEscalationPendingTransient;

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
    if (m_AlwaysRefresh.size() > m_MaxAlwaysRefresh)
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
           world.GetComponentDirtyFeed().SnapshotSize() == 0 && m_AlwaysRefresh.empty();
}

namespace
{
// A row with the flags and bounds of a released instance: what its caster sphere reads.
Rendering::GPUInstance ReleasedCasterRow(const Rendering::GPUScene::ReleasedInstance& released)
{
    Rendering::GPUInstance row{};
    row.flags = released.Flags;
    row.boundingCenter = released.BoundingCenter;
    row.boundingRadius = released.BoundingRadius;
    row.sectorPacked[0] = released.SectorPacked[0];
    row.sectorPacked[1] = released.SectorPacked[1];
    return row;
}
} // namespace

void RenderExtractionSystem::TrackChangedCasterSphere(const Rendering::GPUInstance& previous,
                                                      const Rendering::GPUInstance& current)
{
    // A change where neither row casts cannot alter any light's shadow depth and is not tracked.
    // A caster that stops casting changes the shadow at its previous bounds.
    if (((previous.flags | current.flags) & Rendering::kInstanceFlagCastsShadows) == 0u)
        return;
    if (m_ChangedCasterOverflow)
        return;
    // Widened as the culling widens a deforming caster, so the sphere holds its swaying tips.
    const std::span<const float> deformationMargins =
        m_RenderServices->Materials().MaterialDeformationMarginSpanAsLastCulled();
    const ShadowCasterClass casterClass = ChangedCasterClass(previous, current);
    if (casterClass == ShadowCasterClass::Dynamic)
    {
        // Past the cap, dynamic changes read as unbounded to every consumer
        // except a static layer, which still sees each static sphere.
        if (m_DynamicChangedCasterCount >= kMaxChangedCasterSpheres)
            m_DynamicCasterOverflow = true;
        if (m_DynamicCasterOverflow)
            return;
        ++m_DynamicChangedCasterCount;
        m_ChangedCasterSpheres.push_back(EnclosingCasterSphere(previous, current, 1.0f, deformationMargins));
        return;
    }
    if (m_ChangedCasterSpheres.size() - m_DynamicChangedCasterCount >= kMaxChangedCasterSpheres)
    {
        // Once per overflow episode: without this line, the perf cliff at the
        // N+1th mover (every point light re-rendering every frame) is silent
        // and indistinguishable from a genuine bulk change.
        if (!m_OverflowLogLatched)
        {
            m_OverflowLogLatched = true;
            Logger::Log::Info("[PointShadow] caster attribution overflow (>{} changed casters this "
                              "frame) — shadow invalidation globalized",
                              kMaxChangedCasterSpheres);
        }
        m_ChangedCasterSpheres.clear();
        m_DynamicChangedCasterCount = 0;
        m_ChangedCasterOverflow = true;
        return;
    }
    m_ChangedCasterSpheres.push_back(EnclosingCasterSphere(previous, current, 1.0f, deformationMargins));
}

void RenderExtractionSystem::TrackWrittenCaster(uint32 slot, bool recentlyChanged,
                                                const Rendering::GPUInstance& previous,
                                                const Rendering::GPUInstance& current,
                                                RecentlyChangedCasters::RowWrite write)
{
    TrackChangedCasterSphere(previous, current);
    m_RecentlyChangedCasters.TrackWrite(slot, recentlyChanged, previous, write);
}

void RenderExtractionSystem::TrackReleasedCasterSpheres(const GPUScene& scene, uint64 releaseCursor,
                                                        uint64 worldId)
{
    const uint32 worldKey16 = Rendering::PackWorldKey16(worldId);
    // The release log is shared by every world: another world's row is not this world's caster.
    const bool retained = scene.ForEachReleasedInstanceSince(
        releaseCursor,
        [this, worldKey16](const GPUScene::ReleasedInstance& released)
        {
            if (Rendering::UnpackWorldKey16(released.Flags) != worldKey16)
                return;
            const GPUInstance row = ReleasedCasterRow(released);
            TrackChangedCasterSphere(row, row);
        });
    if (!retained)
    {
        m_ChangedCasterSpheres.clear();
        m_DynamicChangedCasterCount = 0;
        m_ChangedCasterOverflow = true;
    }
}

void RenderExtractionSystem::TrackPosedCasterSphere(const Rendering::GPUInstance& previous,
                                                    const Rendering::GPUInstance& current)
{
    if ((current.flags & Rendering::kInstanceFlagCastsShadows) == 0u || m_PosedCasterOverflow)
        return;
    if (m_PosedCasterSpheres.size() >= kMaxChangedCasterSpheres)
    {
        m_PosedCasterSpheres.clear();
        m_PosedCasterOverflow = true;
        return;
    }
    // The engine keeps no animated bounds. A pose reaches at most the slack the
    // frustum test grants a skinned mesh; a pose past it is already culled wrong.
    m_PosedCasterSpheres.push_back(
        EnclosingCasterSphere(previous, current, Rendering::kCullMarginConservative,
                              m_RenderServices->Materials().MaterialDeformationMarginSpanAsLastCulled()));
}

uint32 RenderExtractionSystem::PatchDirtyInstances(ECS::World& world, GPUScene& scene)
{
    // Dedupe complete handles before reading components: both feed windows may
    // contain the same mover, and applying a duplicate would settle its fresh
    // motion vector within the same frame. The ordering pass also gives the
    // lane its entity order (row writes, caster attribution and movers are
    // reproducible whatever order the producers appended in), in O(n) however
    // scattered the producers' order is.
    world.GetComponentDirtyFeed().Snapshot(m_FeedScratch);
    m_ParallelState->feedOrder.OrderUnique(m_FeedScratch, world.GetEntityIndexBound());
    if (!m_AlwaysRefresh.empty())
        std::erase_if(m_FeedScratch, [&](ECS::EntityHandle e)
                      { return IsAlwaysRefreshMember(e); });
    // The delta lane rebuilt these from their current pose earlier in this run.
    // A second pass would read the LastPrevDiffers latch it just set as a
    // stopped mover's settle and zero the motion vector it wrote.
    if (!m_DeltaPreparedIds.empty())
        std::erase_if(m_FeedScratch, [&](ECS::EntityHandle e)
                      { return std::binary_search(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end(), e); });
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

    // Build every write's row on the world's pool (inline when it has none),
    // then attribute changed casters against the rows still holding the
    // previous pose, then write the rows, then publish the movers. Each step
    // keeps the entity-index order, so the rows, the caster spheres and the
    // mover list match a per-entity loop's exactly, and the dirty words match
    // it as a set (the flush sorts their list).
    auto& writes = m_ParallelState->patchWrites;
    auto& isMover = m_ParallelState->patchIsMover;
    auto& moverRecords = m_ParallelState->patchMoverRecords;
    writes.resize(writeCount);
    isMover.resize(writeCount);
    moverRecords.resize(writeCount);
    ForkJoinRanges(js, writeCount, [&](std::size_t begin, std::size_t end)
                   { BuildPatchedInstances(reads, scene, writes, isMover, moverRecords, begin, end); });
    for (std::size_t i = 0; i < writeCount; ++i)
    {
        const bool recentlyChanged = RecentlyChangedCasters::MarkChanged(writes[i].Instance);
        TrackWrittenCaster(writes[i].InstanceIndex, recentlyChanged, scene.GetInstances()[writes[i].InstanceIndex],
                           writes[i].Instance, RecentlyChangedCasters::RowWrite::Update);
    }
    scene.UpdateInstances(writes, [js](std::size_t count, FunctionRef<void(std::size_t, std::size_t)> body)
                          { ForkJoinRanges(js, count, body); });
    SetMovedFarSpheres(scene, writes, m_FeedScratch, m_FrameRowOverrides);

    auto& movers = m_ParallelState->patchMovers;
    movers.clear();
    movers.reserve(writeCount);
    for (std::size_t i = 0; i < writeCount; ++i)
        if (isMover[i] != 0u)
            movers.push_back(moverRecords[i]);
    m_RenderServices->AddFrameMovers(movers);
    return static_cast<uint32>(writeCount);
}

void RenderExtractionSystem::RebuildAlwaysRefreshSubset(ECS::World& world)
{
    // D5: entities with record inputs that are legitimately per-frame
    // volatile through channels no probe covers (SkinningUpload's palette
    // offsets, AnimatorRef playback state, SkeletonStore runtime state) get
    // a full per-entity re-prepare every fast frame instead. Rebuilt on
    // every full pass. Membership changes are component add/removes and
    // Disabled-tag flips, all structural (E4). Between full passes the
    // structural delta lane keeps the set usable: a frame that would add a
    // carrier the set lacks takes the full lane (GatherStructuralDeltaRecords);
    // a destroyed member's reads resolve to nothing and are skipped; a member
    // that stops being a carrier stays in the set, refreshed needlessly, until
    // the next full pass. Require an extraction bridge: animation controllers
    // and skeleton-only entities cannot update GPU instances and must not spend
    // the subset budget or pin an otherwise static scene onto the full lane.
    // Adding their rendering components escalates via E4 and rebuilds this set.
    // Disabled entities are excluded from re-prepare by the query engine.
    for (const ECS::EntityHandle e : m_AlwaysRefresh)
        m_AlwaysRefreshSlots[e.Index] = ECS::EntityHandle{};
    m_AlwaysRefresh.clear();
    ForEachRefreshedEachFrameComponent([this, &world]<typename C>() { AddAlwaysRefreshMembers<C>(world); });
}

template <typename C>
void RenderExtractionSystem::AddAlwaysRefreshMembers(ECS::World& world)
{
    world.Query<ECS::Read<C>>()
        .template With<Components::WorldTransform, Components::MeshRenderer, Components::MeshGPUData>()
        .Each([this](ECS::EntityHandle e, const C&) { AddAlwaysRefreshMember(e); });
}

void RenderExtractionSystem::AddAlwaysRefreshMember(ECS::EntityHandle e)
{
    // The table grows to the highest member index by the vector's geometric rule,
    // so a request comes only when a member index passes its capacity.
    if (e.Index >= m_AlwaysRefreshSlots.size())
        m_AlwaysRefreshSlots.resize(std::size_t{e.Index} + 1u);
    if (m_AlwaysRefreshSlots[e.Index] == e)
        return; // an earlier query of this rebuild added it
    m_AlwaysRefreshSlots[e.Index] = e;
    m_AlwaysRefresh.push_back(e);
}

uint32 RenderExtractionSystem::RefreshAlwaysRefreshSubset(ECS::World& world, GPUScene& scene,
                                                          MeshGPURegistry& meshReg,
                                                          MaterialRegistry& matReg,
                                                          uint64 worldId)
{
    uint32 refreshed = 0;
    if (m_AlwaysRefresh.empty())
        return refreshed;
    auto& reads = m_ParallelState->refreshReads;
    reads.resize(m_AlwaysRefresh.size());
    world.GetComponentsBatch<Components::WorldTransform, Components::MeshGPUData,
                             Components::MeshRenderer, Components::GIEmitter,
                             Components::LocalBounds, Components::SkinnedMeshRenderer,
                             Components::SkeletonRef, Components::AnimatorRef,
                             Components::LODGroup, ECS::ComponentDisabled<Components::MeshRenderer>,
                             ECS::ComponentDisabled<Components::SkinnedMeshRenderer>,
                             Components::SceneViewHidden, Components::SceneViewHiddenInHierarchy>(
        std::span{m_AlwaysRefresh}, std::span{reads});
    for (std::size_t i = 0; i < m_AlwaysRefresh.size(); ++i)
    {
        // Full per-entity re-prepare from FRESH reads of every record input —
        // the per-frame-volatile inputs no probe covers (a palette offset
        // reassigned by SkinningUpload, AnimatorRef playback state) are
        // picked up here, same frame, same as today's gather latency.
        const ECS::EntityHandle e = m_AlwaysRefresh[i];
        // The delta lane re-prepared this carrier from the same fresh reads
        // earlier in this run; a second pass would read the LastPrevDiffers
        // latch it set as a stopped mover's settle and zero its motion vector.
        if (std::binary_search(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end(), e))
            continue;
        const auto& [wt, mgRead, mr, giEmitterTag, lb, smr, skelRef, anim, lodGroup, rendererOff, skinnedOff,
                     hidden, hiddenInHierarchy] = reads[i];
        if (!wt || !mgRead || mgRead->instanceIndex == GPUScene::kInvalidInstanceIndex)
            continue; // never extracted / released: creation is the full lane's job (E4)
        // Tag component: presence is the signal (Components::GIEmitter).
        const bool giEmitter = giEmitterTag != nullptr;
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
                    ++refreshed;
                }
            }
            continue;
        }

        MeshGPUHandle meshHandle(mr->meshGpuHandleId);
        if (!meshHandle.IsValid())
            continue; // unrenderable; a later assignment is an E5/E6-covered transition
        const auto* meshEntry = meshReg.Find(meshHandle);
        if (!meshEntry)
            continue; // registry transitions fire the E6 reload/unregister event
        const Material* material = nullptr;
        {
            const GameEngine::GUID matGuid = DrawnMaterialGuid(*mr, meshEntry);
            if (!matGuid.IsNull())
                material = matReg.Find(matGuid);
        }
        if (!material || !material->GetGraphicsPipelineId().IsValid())
            continue; // a freed material moves E7; a record that waits for one is on the retry list (E8)
        const uint32 mshIdx = meshEntry->gpuMeshIndex;
        const uint32 matIdx = material->GetGpuSceneMaterialIndex();
        if (mshIdx == 0xFFFFFFFFu || matIdx == 0xFFFFFFFFu)
            continue; // sentinel: the E6 event and the retry list (E8) cover the transition

        const bool hasBounds = lb != nullptr;
        const uint32 skeletonId =
            (smr && !skinnedOff && smr->skeletonId != 0) ? smr->skeletonId : 0u;
        const uint32 runtimeId = (skelRef && skelRef->runtimeId != 0) ? skelRef->runtimeId : 0u;
        const bool hasActiveAnimation = anim && anim->ClipIndex != 0;
        const float lodBias = lodGroup ? lodGroup->Bias : 0.0f;

        const uint32 flags =
            ComputeInstanceFlags(mr->shadowCasting, !hasBounds || lb->CastShadows, mr->receiveShadows,
                                 m_RenderServices->Materials().GetMaterialDepthClass(matIdx),
                                 IsOrderDependentBlendMaterial(*material), giEmitter,
                                 hidden != nullptr || hiddenInHierarchy != nullptr,
                                 IsShadowDynamic(skeletonId, *material), worldId);

        const SkinPaletteOffsets paletteOffsets =
            ResolveSkinPaletteOffsets(skeletonId, hasActiveAnimation, runtimeId);
        const uint32 skinPaletteOffset = paletteOffsets.Current;

        const float boundsRadius = hasBounds ? lb->Box.Radius() : -1.0f;
        // Same split as PrepareRecord: the non-transform inputs decide
        // continuity, the transform version only decides the rebuild.
        const bool nonTransformInputsUnchanged =
            mgRead->meshIndex == mshIdx &&
            mgRead->materialIndex == matIdx &&
            mgRead->LastMeshUploadSequence == meshEntry->uploadSeq &&
            mgRead->LastFlags == flags &&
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
            !(m_AllowPrevSettle && mgRead->LastPrevDiffers) &&
            mgRead->LastTransformVersion == wt->Version;
        if (instanceUnchanged)
        {
            // Deforming in place: the payload is byte-identical (stable palette
            // offset, unchanged transform version) yet the pose moved. Qualify
            // it as a mover WITHOUT taking a write grant — a GetComponentForWrite
            // here would stamp the chunk and defeat the change-gate this loop
            // exists to satisfy.
            if (paletteOffsets.Active())
            {
                m_RenderServices->AddFrameMover(mgRead->instanceIndex, meshHandle,
                                                paletteOffsets.Current, paletteOffsets.Previous);
                const GPUInstance& instance = scene.GetInstances()[mgRead->instanceIndex];
                TrackPosedCasterSphere(instance, instance);
            }
            continue;
        }

        auto* meshGpu = world.GetComponentForWrite<Components::MeshGPUData>(e);
        if (!meshGpu)
            continue;
        const Vector3 boundsCenter = hasBounds ? lb->Box.center : Vector3(0.0f, 0.0f, 0.0f);
        GPUInstance payload;
        const GPUInstance& previousInstance = scene.GetInstances()[meshGpu->instanceIndex];
        Mathematics::Vector3Int sector;
        const Mathematics::Matrix4x4 localMatrix = GameEngine::Engine::Renderer::SectorLocalMatrix(*wt, sector);
        const Mathematics::Matrix4x4 prevMatrix = LastFrameMatrix(previousInstance.transform, *meshGpu, sector);
        BuildGpuInstancePayload(payload, localMatrix, prevMatrix, hasBounds, boundsCenter,
                                boundsRadius, mshIdx, matIdx, flags, lodBias,
                                skinPaletteOffset, runtimeId, sector.x, sector.y, sector.z, mr->RenderLayers);
        const bool prevDiffers = PayloadPrevDiffers(payload);
        // Before UpdateInstance overwrites the mirror `previousInstance` aliases.
        // A refreshed caster counts as changed whatever field moved — a palette
        // re-offset implies a new skinned pose, i.e. a new shadow silhouette.
        const bool recentlyChanged = RecentlyChangedCasters::MarkChanged(payload);
        TrackWrittenCaster(meshGpu->instanceIndex, recentlyChanged, previousInstance, payload,
                           RecentlyChangedCasters::RowWrite::Update);
        if (paletteOffsets.Active() || previousInstance.skinPaletteOffset != 0u)
            TrackPosedCasterSphere(previousInstance, payload);
        // Patch only — the fast path never allocates or frees GPUScene slots
        // (D4): tombstoned slots keep their instanceIndex, so a re-enable
        // repaints in place; brand-new entities arrive via the full lane.
        // GPUScene-only is sufficient here because the inputs that reach a
        // fast frame are the non-submission fields (skinPaletteOffset /
        // lodBias / runtimeId); submission-visible edits — material, mesh
        // handle, layer mask, shadow flags — stamp MeshRenderer/LocalBounds
        // and escalate via the E5 probes before any stale replay (D5).
        scene.UpdateInstance(meshGpu->instanceIndex, payload);
        if (!nonTransformInputsUnchanged)
            scene.BumpInstanceContinuityStamp(meshGpu->instanceIndex);
        if (prevDiffers || paletteOffsets.Active())
            m_RenderServices->AddFrameMover(meshGpu->instanceIndex, meshHandle,
                                            paletteOffsets.Current, paletteOffsets.Previous);
        WriteLastCaches(*meshGpu, mshIdx, matIdx, meshEntry->uploadSeq, wt->Version, flags,
                        skinPaletteOffset, lodBias, runtimeId, boundsCenter, boundsRadius,
                        sector.x, sector.y, sector.z, prevDiffers);
        ++refreshed;
    }
    return refreshed;
}

void RenderExtractionSystem::ReleaseUngatheredInstances(ECS::World& world, GPUScene& scene)
{
    // A row the gather skips keeps its GPU slot; this pass is what releases it
    // (MeshRenderer gone) or tombstones it in place (entity or renderer
    // disabled). Removing rows into the free set leaves holes below
    // GetInstanceCount(), so the slot-scanning culling / draw-command passes
    // must see an explicit tombstone.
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
                  } });
}

void RenderExtractionSystem::TombstoneInstance(GPUScene& scene, Components::MeshGPUData& meshGpu)
{
    if (meshGpu.instanceIndex < scene.GetInstances().size())
    {
        const GPUInstance& last = scene.GetInstances()[meshGpu.instanceIndex];
        TrackChangedCasterSphere(last, last);
    }
    ClearMeshGpuInstance(scene, meshGpu);
}

bool RenderExtractionSystem::IsStructuralDeltaEligible(uint32 reasons) const
{
    constexpr uint32 kCoverable = kEscalationStructuralChange | kEscalationProbeMeshRenderer |
                                  kEscalationProbeLocalBounds | kEscalationProbeLodGroup |
                                  kEscalationPendingTransient;
    // E8 is covered only when every pending record is on the retry list: an
    // unresolved pose is pending but is no record. Unlisted slotless and
    // HLOD-skipped renderables are tracked by no slot, so the count check
    // could not see them leave: such a world keeps the full lane.
    return m_FeedFastPath && m_KeyedStatePrimed && reasons != 0 && (reasons & ~kCoverable) == 0 &&
           m_PendingRetry.size() == m_LastPendingTransient && m_UnlistedSlotless == 0 && m_TrackedHlodSkipped == 0;
}

bool RenderExtractionSystem::GatherStructuralDeltaRecords(ECS::World& world, std::vector<WorldRenderableRecord>& out)
{
    out.clear();
    m_RetriedIds.clear();
    uint32 hlodSkipped = 0;
    uint32 pendingUnresolved = 0;
    auto changed = RenderableQuery(world);
    changed.Changed<Components::MeshRenderer, Components::LocalBounds, Components::LODGroup>(m_ProbeSince);
    AppendRenderableRecords(changed, out, hlodSkipped, pendingUnresolved);
    // The records the last pass left pending are prepared again, each once. The sorted changed handles go in
    // m_DeltaPreparedIds, which RunStructuralDelta fills with every delta record before a lane reads it.
    if (!m_PendingRetry.empty())
    {
        m_DeltaPreparedIds.clear();
        for (const WorldRenderableRecord& rec : out)
            m_DeltaPreparedIds.push_back(rec.entity);
        std::sort(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end());
        for (const ECS::EntityHandle e : m_PendingRetry)
        {
            if (std::binary_search(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end(), e))
                continue;
            const std::size_t before = out.size();
            AppendEntityRenderableRecord(world, e, out, hlodSkipped, pendingUnresolved);
            if (out.size() != before)
                m_RetriedIds.push_back(e);
        }
    }
    // An unresolved pose waits for the full lane's pending count (E8).
    if (hlodSkipped != 0 || pendingUnresolved != 0)
        return false;
    // A carrier joins a subset only the full lane builds.
    for (const WorldRenderableRecord& rec : out)
    {
        if (!rec.meshGpu || (rec.alwaysRefreshCarrier && !IsAlwaysRefreshMember(rec.entity)))
            return false;
    }
    bool newMorphCarrier = false;
    auto morphs = world.Query<ECS::Read<Components::MorphTargetWeights>>();
    morphs.With<Components::WorldTransform, Components::MeshRenderer>();
    morphs.Changed<Components::MorphTargetWeights>(m_ProbeSince);
    morphs.Each([&](ECS::EntityHandle e, const Components::MorphTargetWeights&)
                { newMorphCarrier = newMorphCarrier || !IsAlwaysRefreshMember(e); });
    return !newMorphCarrier;
}

void RenderExtractionSystem::RebuildKeyedRenderableState(const GPUScene& scene, uint32 hlodSkipped)
{
    m_Submissions.Clear();
    for (const WorldSubmissionRecord& record : m_LaneSubmissions)
        m_Submissions.Append(record);
    const std::size_t slots = scene.GetInstances().size();
    m_SlotDigest.assign(slots, 0u);
    m_SlotTracked.assign(slots, 0u);
    m_TrackedSlots = 0;
    m_UnlistedSlotless = 0;
    m_PendingRetry.clear();
    m_PendingSlotlessDigest = 0;
    const auto& prepared = m_ParallelState->prepared;
    assert(prepared.size() >= m_Records.size() && "the full lane's records were not prepared");
    for (std::size_t i = 0; i < m_Records.size(); ++i)
    {
        const WorldRenderableRecord& rec = m_Records[i];
        const bool pending = prepared[i].pending;
        if (pending)
            m_PendingRetry.push_back(rec.entity);
        const uint32 slot = rec.meshGpu ? rec.meshGpu->instanceIndex : GPUScene::kInvalidInstanceIndex;
        if (slot < slots)
        {
            m_SlotTracked[slot] = 1u;
            m_SlotDigest[slot] = prepared[i].digestTerm;
            ++m_TrackedSlots;
        }
        else if (pending)
        {
            m_PendingSlotlessDigest += prepared[i].digestTerm;
        }
        else
        {
            ++m_UnlistedSlotless;
        }
    }
    std::sort(m_PendingRetry.begin(), m_PendingRetry.end());
    m_TrackedHlodSkipped = hlodSkipped;
    m_ReleaseCursor = scene.GetReleasedSlotCount();
    m_KeyedStatePrimed = true;
}

RenderExtractionSystem::StructuralDeltaResult RenderExtractionSystem::RunStructuralDelta(
    ECS::World& world, GPUScene& scene, RenderServices& rs, uint64 worldId,
    const std::vector<const ViewDesc*>& matchingViews, MeshGPURegistry& meshReg, MaterialRegistry& matReg,
    bool extractDiag)
{
    StructuralDeltaResult result;

    // Read-only first: anything this lane cannot carry is refused before a
    // cache is touched.
    if (!GatherStructuralDeltaRecords(world, m_DeltaRecords))
        return result;
    if (!scene.ReadReleasedSlotsSince(m_ReleaseCursor, m_ReleasedScratch))
        return result;

    // Slots freed since the last run (destroyed renderables; another world's
    // slots are tracked by no record here and change nothing).
    m_EraseSlots.clear();
    const auto untrack = [this](uint32 slot)
    {
        m_EraseSlots.push_back(slot);
        if (slot < m_SlotTracked.size() && m_SlotTracked[slot] != 0u)
        {
            m_SlotTracked[slot] = 0u;
            m_CachedMeshDigest -= m_SlotDigest[slot];
            --m_TrackedSlots;
        }
    };
    for (const uint32 slot : m_ReleasedScratch)
        untrack(slot);
    // The re-prepared renderables drop what they held; the prepare restates it.
    for (const WorldRenderableRecord& rec : m_DeltaRecords)
        untrack(rec.meshGpu->instanceIndex);
    // The listed slotless records leave the digest too; the live ones are delta
    // records and restate their terms below.
    m_CachedMeshDigest -= m_PendingSlotlessDigest;

    // Every enabled renderable stays accounted for: tracked by a slot, or one
    // of this pass's records (each ends tracked or slotless). A renderable that
    // left the gather without freeing its slot (a disable, a MeshRenderer
    // removed from a live entity) breaks the equality, and the full lane
    // releases or tombstones it. Checked before a row is written, so the full
    // lane starts from the rows the frame began with: a row this lane rebuilt
    // would read to the full lane as a stopped mover to settle.
    const std::size_t renderables =
        world.Query<ECS::Read<Components::WorldTransform>, ECS::Read<Components::MeshRenderer>>().Count();
    if (renderables != static_cast<std::size_t>(m_TrackedSlots) + m_DeltaRecords.size())
        return result;

    m_DeltaPreparedIds.clear();
    for (const WorldRenderableRecord& rec : m_DeltaRecords)
        m_DeltaPreparedIds.push_back(rec.entity);
    std::sort(m_DeltaPreparedIds.begin(), m_DeltaPreparedIds.end());
    // The gather read the retried records' MeshGPUData without a write grant.
    world.StampComponentWriteBatch(m_RetriedIds.data(), m_RetriedIds.size(),
                                   ECS::GetComponentTypeId<Components::MeshGPUData>());

    m_LaneSubmissions.clear();
    uint64 laneDigest = 0;
    uint32 digestTermsHashed = 0;
    uint32 rebuildCount = 0, skippedCount = 0;
    uint32 skipNoMeshHandle = 0, skipNoMeshEntry = 0, skipNoMatGuid = 0, skipNoMatFound = 0, skipNoPipeline = 0;
    uint32 pendingMaterialLoad = 0, pendingSentinelIndex = 0, refusedRows = 0;
    if (!m_DeltaRecords.empty())
    {
        ProcessRecordsParallel(world, scene, rs, worldId, matchingViews, meshReg, matReg, extractDiag,
                               m_DeltaRecords, m_LaneSubmissions, *m_ParallelState, laneDigest, digestTermsHashed,
                               rebuildCount, skippedCount, skipNoMeshHandle, skipNoMeshEntry, skipNoMatGuid,
                               skipNoMatFound, skipNoPipeline, pendingMaterialLoad, pendingSentinelIndex, refusedRows,
                               result.PrepareMs, result.ApplyMs, m_AllowPrevSettle, m_FrameRowOverrides,
                               [this](uint32 slot, bool recentlyChanged, const GPUInstance& previous,
                                      const GPUInstance& current, RecentlyChangedCasters::RowWrite write)
                               { TrackWrittenCaster(slot, recentlyChanged, previous, current, write); });
    }

    // A slot handed to a new tenant may still hold a previous tenant's records
    // when that tenant's release came after the last run; clear before keying.
    if (m_SlotTracked.size() < scene.GetInstances().size())
    {
        m_SlotTracked.resize(scene.GetInstances().size(), 0u);
        m_SlotDigest.resize(scene.GetInstances().size(), 0u);
    }
    // Every record the last pass left pending is a delta record of this one, so
    // the retry list and the slotless terms are rebuilt from this pass alone.
    [[maybe_unused]] uint32 slotless = 0;
    m_UnlistedSlotless = 0;
    m_PendingRetry.clear();
    m_PendingSlotlessDigest = 0;
    for (std::size_t i = 0; i < m_DeltaRecords.size(); ++i)
    {
        const WorldRenderableRecord& rec = m_DeltaRecords[i];
        const auto& prepared = m_ParallelState->prepared[i];
        const bool pending = prepared.pending;
        if (pending)
            m_PendingRetry.push_back(rec.entity);
        const uint32 slot = rec.meshGpu->instanceIndex;
        const uint64 term = prepared.digestTerm;
        m_CachedMeshDigest += term;
        if (slot < m_SlotTracked.size())
        {
            m_EraseSlots.push_back(slot);
            m_SlotTracked[slot] = 1u;
            m_SlotDigest[slot] = term;
            ++m_TrackedSlots;
        }
        else
        {
            ++slotless;
            if (pending)
                m_PendingSlotlessDigest += term;
            else
                ++m_UnlistedSlotless;
        }
    }
    std::sort(m_PendingRetry.begin(), m_PendingRetry.end());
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
    assert(renderables == static_cast<std::size_t>(m_TrackedSlots) + slotless &&
           "a delta record ended neither tracked nor slotless");

    // The records this pass left pending are the next pass's retries (E8).
    m_LastPendingMeshEntry = skipNoMeshEntry;
    m_LastPendingMaterialLoad = pendingMaterialLoad;
    m_LastPendingPipeline = skipNoPipeline;
    m_LastPendingSentinelIndex = pendingSentinelIndex;
    m_LastPendingTransient = skipNoMeshEntry + pendingMaterialLoad + skipNoPipeline + pendingSentinelIndex;
    // The delta lane runs only when every slotless renderer was pending, and a refused one is not, so its count is
    // every refused renderer.
    m_LastRefusedRows = refusedRows;
    m_FullPassStructuralVersion = m_FrameStructuralVersion;
    result.Applied = true;
    return result;
}

void RenderExtractionSystem::Update(ECS::World& world, float32 deltaTime)
{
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
    double lightsMs = 0.0;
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

    // ---- GE_EXTRACTION_FEED lane decision (fusion S2b) ----
    // All-or-nothing per frame: every precondition E1-E11 is evaluated every
    // frame regardless of lane (triggers consumed, never latched stale — the
    // TLAS m_NeedsReconcile precedent); any failure runs the shipped full
    // lane below unchanged, which self-repairs everything and re-primes
    // every fast-path cache at its end.
    uint32_t escalationReasons = 0;
    bool fastFrame = false;
    // Set when this frame's fast lane walked the always-refresh subset.
    bool posedCastersWalked = false;
    // Releases that this frame's structural lane makes or finds have log numbers from here on.
    const uint64 releaseCursor = m_ReleaseCursor;
    m_DeltaPreparedIds.clear();
    uint32_t feedPatchedCount = 0;
    uint32_t subsetRefreshedCount = 0;
    // L1b: fresh caster-change attribution each frame (the published set explains
    // exactly this frame's caster content-version bump, if one happens). A frame
    // that ends without overflow closes the log episode, so a persistent crowd
    // logs once, not per frame.
    if (!m_ChangedCasterOverflow)
        m_OverflowLogLatched = false;
    m_ChangedCasterSpheres.clear();
    m_ChangedCasterOverflow = false;
    m_DynamicChangedCasterCount = 0;
    m_DynamicCasterOverflow = false;
    m_PosedCasterSpheres.clear();
    m_PosedCasterOverflow = false;
    m_RecentlyChangedCasters.NextRun();
    // The overrides of this tick, written before extraction.
    const InstanceRowOverridesState* overridesState = world.GetSingleton<InstanceRowOverridesState>();
    m_FrameRowOverrides = overridesState ? overridesState->Overrides : nullptr;
    m_FrameRowOverridesVersion = m_FrameRowOverrides ? m_FrameRowOverrides->GetVersion() : 0u;
    if (m_FeedFastPath)
        fastFrame = EvaluateFastPathPreconditions(world, worldId, escalationReasons);
    else
        escalationReasons = kEscalationFeedDisabled;
    // Sampled before the full lane re-primes the caches it compares against.
    const bool onDemandViewChurnOnly =
        !fastFrame && IsOnDemandViewChurnOnly(world, escalationReasons);

    // Note: BeginWorldDrawFrame() is now called by RenderingLoop::Update()
    // before any system runs, so all extraction systems (terrain, render,
    // particles) start from a clean slate.

    bool deltaFrame = !fastFrame && IsStructuralDeltaEligible(escalationReasons);
    StructuralDeltaResult delta;

    // Fast and delta frames skip CLEANUP: disable/removal transitions are E4/E5
    // triggers the fast lane escalates on and the delta lane's count check
    // sends to the full lane, so tombstoning happens on the full-lane frame
    // (Q3) — and the O(N) Write<MeshGPUData> grant stops stamping idle chunks.
    if (!fastFrame && !deltaFrame)
        ReleaseUngatheredInstances(world, *scene);

    // Extract lights (CPU-side) for future Forward+/Deferred lighting passes.
    // Today this is used for diagnostics and to establish a stable data path.
    const auto lightsStart = ExtractionClock::now();
    uint32_t lightCount = 0;
    {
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

    ExtractPostProcessVolumes(world, worldId, rs);
    m_Particles.Extract(world, worldId, rs, deltaTime);
    // Single source of truth: order the world's lights strongest-first after
    // every SubmitLight, the particle lights included, and before any consumer
    // (LightUploadNode packing and the shadow-index builders both walk this
    // list in the same order).
    if (rs) rs->FinalizeWorldLights(worldId);
    if (rs && IsLightDiagEnabled())
        Logger::Log::Info("RenderExtraction: extracted {} lights, {} of them from particles (worldId={})",
                          rs->GetWorldLights(worldId).size(), rs->GetWorldLights(worldId).size() - lightCount, worldId);

    // World mesh extraction: MeshRenderer entities resolved via MeshGPURegistry +
    // MaterialRegistry and backed by GPUScene instances via MeshGPUData.
    {
        const auto& views = rs->Views().GetViews();
        if (!views.empty())
        {
            auto& meshReg = rs->GetMeshGPURegistry();
            auto& matReg = rs->Materials().Registry();

            std::vector<const GameEngine::Rendering::ViewDesc*> matchingViews;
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

            if (deltaFrame)
            {
                delta = RunStructuralDelta(world, *scene, *rs, worldId, matchingViews, meshReg, matReg,
                                           IsExtractionDiagEnabled());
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
                feedPatchedCount = PatchDirtyInstances(world, *scene);
                subsetRefreshedCount =
                    RefreshAlwaysRefreshSubset(world, *scene, meshReg, matReg, worldId);
                posedCastersWalked = fastFrame;
                processMs = elapsedMs(processStart, ExtractionClock::now());

                // Counters describe the last full pass on fast frames (D8).
                recordCountOut = static_cast<uint32_t>(m_Records.size());
                submissionCountOut = static_cast<uint32_t>(m_Submissions.Size());
                // This world freed no slot since the last run (a release is a
                // structural change), so the entries are other worlds'.
                if (fastFrame)
                    m_ReleaseCursor = scene->GetReleasedSlotCount();

                // Replay: the retained submissions are valid because their
                // inputs changed only where a lane re-prepared them: none on a
                // fast frame (E4/E5/E7/E9 guard them), and on a delta frame
                // the delta lane re-prepared every renderable in a changed
                // chunk and every pending one, and dropped the records of the
                // slots GPUScene freed.
                // Order: the last full lane's record order, edited by delta
                // frames (see KeyedWorldSubmissions). The zero-matching-views transition escalates via E9 and the
                // full lane rebuilds the cache (empty), so the replay can't
                // run outside its validity domain (correctness A9); the
                // views-empty state never reaches here (outer gate mirrors
                // the full lane's).
                if (m_Submissions.Size() != 0)
                {
                    const auto submitStart = ExtractionClock::now();
                    rs->SubmitWorldSubmissions(m_Submissions.Records(), m_Submissions.Revision());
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
                        .Each([&](GameEngine::ECS::EntityHandle e,
                                  const GameEngine::Components::WorldTransform& wt,
                                  const GameEngine::Components::MeshGPUData& mg)
                              {
                                  if (mg.instanceIndex == GPUScene::kInvalidInstanceIndex ||
                                      mg.meshIndex == 0xFFFFFFFFu)
                                      return; // pending / tombstoned: not patched
                                  if (IsAlwaysRefreshMember(e))
                                      return; // refreshed through the subset lane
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
            uint32 hlodSkipped = 0;

            uint32_t pendingUnresolvedTransform = 0;
            const auto gatherStart = ExtractionClock::now();
            auto renderables = RenderableQuery(world);
            AppendRenderableRecords(renderables, records, hlodSkipped, pendingUnresolvedTransform);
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

            uint32_t skipNoMeshHandle = 0, skipNoMeshEntry = 0;
            // skipNoMatType retained as 0 in the diagnostic struct after the
            // material-asset-type field was dropped from MeshRenderer; the
            // material-presence gate now reads the GUID directly.
            uint32_t skipNoMatType = 0, skipNoMatGuid = 0, skipNoMatFound = 0;
            uint32_t skipNoPipeline = 0;
            // Fusion E8 pending-transient shapes (unconditional).
            uint32_t pendingMaterialLoad = 0, pendingSentinelIndex = 0;
            uint32_t refusedRows = 0;

            const auto processStart = ExtractionClock::now();
            if (!records.empty())
            {
                // PROCESS (A2.1): parallel prepare + serial apply. Fills
                // submissions, contentDigest, rebuild/skipped + skipNo*
                // counters, plus the prepare/apply sub-splits.
                ProcessRecordsParallel(
                    world, *scene, *rs, worldId, matchingViews, meshReg, matReg,
                    extractDiag, records, submissions, *m_ParallelState,
                    contentDigest, digestTermsHashed, rebuildCount, skippedCount,
                    skipNoMeshHandle, skipNoMeshEntry, skipNoMatGuid,
                    skipNoMatFound, skipNoPipeline,
                    pendingMaterialLoad, pendingSentinelIndex, refusedRows, prepareMs, applyMs,
                    m_AllowPrevSettle, m_FrameRowOverrides,
                    [this](uint32 slot, bool recentlyChanged, const GPUInstance& previous, const GPUInstance& current,
                           RecentlyChangedCasters::RowWrite write)
                    { TrackWrittenCaster(slot, recentlyChanged, previous, current, write); });
                processMs = elapsedMs(processStart, ExtractionClock::now());
                submissionCountOut = static_cast<uint32_t>(submissions.size());
                if (!submissions.empty())
                {
                    const auto submitStart = ExtractionClock::now();
                    std::span<const WorldSubmissionRecord> batch(submissions.data(), submissions.size());
                    rs->SubmitWorldSubmissions(batch);
                    submitMs = elapsedMs(submitStart, ExtractionClock::now());
                }
                if (extractDiag)
                {
                    // Delta-only: only log when submission counts change.
                    struct ExtrPrev
                    {
                        uint32_t subs;
                        uint32_t sMH;
                        uint32_t sME;
                        uint32_t sMT;
                        uint32_t sMG;
                        uint32_t sMF;
                        uint32_t sP;
                    };
                    static thread_local ExtrPrev s_Prev{};
                    ExtrPrev cur{static_cast<uint32_t>(submissions.size()), skipNoMeshHandle, skipNoMeshEntry, skipNoMatType, skipNoMatGuid, skipNoMatFound, skipNoPipeline};
                    if (std::memcmp(&s_Prev, &cur, sizeof(cur)) != 0)
                    {
                        s_Prev = cur;
                        Logger::Log::Info(
                            "RenderExtraction: submissions={} skipMeshHandle={} skipMeshEntry={} "
                            "skipMatType={} skipMatGuid={} skipMatFound={} skipPipeline={} (changed)",
                            cur.subs, cur.sMH, cur.sME, cur.sMT, cur.sMG, cur.sMF, cur.sP);
                    }
                }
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

            m_LastRefusedRows = refusedRows;
            RebuildKeyedRenderableState(*scene, hlodSkipped);

            // Fast-path cache re-prime. The full lane is the sole repair
            // path: everything the fast frames patch against or replay is
            // rebuilt here, unconditionally, whatever the escalation reason.
            if (m_FeedFastPath)
            {
                // Mesh-only digest (the per-frame ocean term is re-added on
                // both lanes below, before the publish).
                m_CachedMeshDigest = contentDigest;
                RebuildAlwaysRefreshSubset(world);
                m_LastPendingMeshEntry = skipNoMeshEntry;
                m_LastPendingMaterialLoad = pendingMaterialLoad;
                m_LastPendingPipeline = skipNoPipeline;
                m_LastPendingSentinelIndex = pendingSentinelIndex;
                m_LastPendingUnresolvedTransform = pendingUnresolvedTransform;
                m_LastPendingTransient = skipNoMeshEntry + pendingMaterialLoad +
                                         skipNoPipeline + pendingSentinelIndex +
                                         pendingUnresolvedTransform;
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
            }
            } // full lane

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
        else if (m_FeedFastPath)
        {
            // Neither lane ran, but the entry evaluation already consumed
            // the window-delivered triggers (E3 guard window, E5 gates, E6
            // reload flag) with no lane to act on them. Drop the prime so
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
            TrackChangedCasterSphere(row, still);
            scene->UpdateInstance(slot, still);
        });
    // The casters changed when the full lane ran (not only for OnDemand view churn), the fast lane patched a
    // moved row or refreshed or tombstoned a skinned or animated carrier, or a still caster joined the static class.
    // Camera motion is none of these; RaiseAnimatedVertexModifierContentSignals posts vertex-modifier content.
    const bool contentChanged = (!fastFrame && !onDemandViewChurnOnly) ||
                                feedPatchedCount > 0 || subsetRefreshedCount > 0 || joinedCasters > 0;
    // The fast lane walked every carrier drawn with an animated palette, so its
    // posed spheres name the casters behind this frame's skin pose change.
    if (posedCastersWalked && !m_PosedCasterOverflow && IsShadowProximityKeyingEnabled())
        rs->AttributeSkinPoseChange(worldId, m_PosedCasterSpheres);
    if (contentChanged && !fastFrame)
        TrackReleasedCasterSpheres(*scene, releaseCursor, worldId);
    // Causes whose shadow change no row write names: a mesh reload, a material's content, the view set.
    constexpr uint32 kCausesNoRowNames = kEscalationMeshReload | kEscalationMaterialDrawnState | kEscalationViewSet;
    // A changed frame posts a caster change, except a full-lane frame that names no caster. The change names
    // the caster rows that every lane wrote or released, so far lights keep their maps. An unnamed cause or an
    // overflow affects every light.
    const bool unattributed = m_ChangedCasterOverflow || !IsShadowProximityKeyingEnabled() ||
                              (!fastFrame && (escalationReasons & kCausesNoRowNames) != 0u);
    if (contentChanged && (fastFrame || unattributed || !m_ChangedCasterSpheres.empty() || m_DynamicCasterOverflow))
    {
        rs->NotifyShadowCasterContentChanged(
            worldId,
            unattributed ? std::span<const ShadowCasterChangeSphere>{}
                         : std::span<const ShadowCasterChangeSphere>(m_ChangedCasterSpheres),
            unattributed ? ShadowCasterChangeScope::Unbounded : ShadowCasterChangeScope::Bounded);
        if (!unattributed && m_DynamicCasterOverflow)
            rs->NotifyShadowCasterContentChanged(worldId, {}, ShadowCasterChangeScope::DynamicUnbounded);
    }
    // Idle-recompute-elision content version: the same lane verdict. The
    // animated-vertex term that also belongs here is raised by the batch-key
    // derivation, which sees every producer's records rather than this lane's.
    if (contentChanged)
        rs->NotifyRenderContentChanged(worldId);

    // Publish A2.1 sub-phase timings. Ring the last-frame totals so a single
    // poll sees a stable windowed mean/max under the bench's low FPS.
    {
        const double totalMs = elapsedMs(extractStart, ExtractionClock::now());
        m_StatWindow[m_StatWindowHead] =
            ExtractionStatSample{totalMs, gatherMs, processMs, prepareMs, applyMs, fastFrame};
        m_StatWindowHead = (m_StatWindowHead + 1) % kExtractionStatsWindow;
        if (m_StatWindowCount < kExtractionStatsWindow)
            ++m_StatWindowCount;

        double totalSum = 0.0, gatherSum = 0.0, processSum = 0.0, totalMax = 0.0;
        double prepareSum = 0.0, applySum = 0.0;
        uint32_t fastFramesInWindow = 0;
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
        }
        const double invCount = m_StatWindowCount ? 1.0 / static_cast<double>(m_StatWindowCount) : 0.0;

        RenderExtractionStats stats{};
        stats.TotalMs = totalMs;
        stats.LightsMs = lightsMs;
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
        stats.PendingMeshEntry = m_LastPendingMeshEntry;
        stats.PendingMaterialLoad = m_LastPendingMaterialLoad;
        stats.PendingPipeline = m_LastPendingPipeline;
        stats.PendingSentinelIndex = m_LastPendingSentinelIndex;
        stats.PendingUnresolvedTransform = m_LastPendingUnresolvedTransform;
        stats.RefusedRowCount = m_LastRefusedRows;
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
