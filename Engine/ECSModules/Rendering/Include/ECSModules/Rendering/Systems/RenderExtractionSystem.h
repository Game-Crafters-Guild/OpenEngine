#pragma once

#include "Particles/Rendering/ParticleExtraction.h"
#include "ECS/ChangeFilter.h"
#include "ECS/Systems.h"
#include "ECS/SwapGenerationGuard.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/AnimatedRowSubset.h"
#include "ECSModules/Rendering/Systems/KeyedWorldSubmissions.h"
#include "ECSModules/Rendering/Systems/RecentlyChangedCasters.h"
#include "ECSModules/Rendering/Systems/RenderExtractionStats.h"
#include "ECSModules/Rendering/Systems/UndrawnRenderables.h"
#include "Engine/Rendering/PointShadowAtlasPlanner.h" // ShadowCasterChangeSphere
#include "Engine/Rendering/PostProcessVolumeExtract.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/MeshGPUChangeReader.h"
#include "Engine/Rendering/VolumetricFogTypes.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Rendering/Core/Device.h"
#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Transform.h"
#include "Types/Types.h"
#include <array>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace GameEngine { namespace Components { struct MeshGPUData; } }
namespace GameEngine { namespace Rendering { class GPUScene; class MeshGPURegistry; struct GPUInstance; struct ViewDesc; } }

namespace GameEngine::Particles { struct ParticleWorldState; }

namespace GameEngine { namespace Engine::Renderer {

class RenderServices;
class MaterialRegistry;
class InstanceRowOverrides;

// A2.1: parallel-extraction scratch state (index-aligned prepared instances +
// per-chunk accumulators). Defined in the .cpp so the GPUScene/GPUInstance
// dependency stays out of this public header. Allocated at construction.
struct RenderExtractionParallelState;

// Maps ECS entities and authoring components into GPUScene instances/materials/meshes
class RenderExtractionSystem : public ECS::ISystem {
public:
    explicit RenderExtractionSystem(RenderServices* renderServices);
    RenderExtractionSystem(RenderServices* renderServices, std::shared_ptr<Particles::ParticleWorldState> particles);
    ~RenderExtractionSystem() override;

    const char* GetName() const override { return "RenderExtractionSystem"; }

    void Update(ECS::World& world, float32 deltaTime) override;

    // Per-entity record published by the extraction walk. Public so
    // downstream Extraction-phase systems (Scene TLAS, future CPU pre-
    // prune) can consume the same per-entity data without re-walking the
    // ECS query. Read-only after Update returns; consumers run later in
    // the Extraction phase via system-schedule dependency.
    struct WorldRenderableRecord
    {
        GameEngine::ECS::EntityHandle entity;
        GameEngine::Components::WorldTransform worldTransform;
        GameEngine::Components::MeshRenderer meshRenderer;
        // Enabled Components::GIEmitter with Active == true, resolved at gather time.
        bool giEmitter = false;
        // Hidden by the Scene View eye (Components::SceneViewHidden or
        // SceneViewHiddenInHierarchy), resolved once at gather time.
        bool editorHidden = false;
        // Holds a component that puts it in the always-refresh subset
        // (SkinnedMeshRenderer, SkeletonRef or AnimatorRef; morph carriers
        // are found by their own column).
        bool alwaysRefreshCarrier = false;
        bool hasBounds = false;
        GameEngine::Components::LocalBounds bounds{};
        uint32 skeletonId = 0;      // Non-zero when entity has SkinnedMeshRenderer
        uint32 runtimeId = 0;       // Per-entity skeleton runtime for independent animation
        bool hasComputedPose = false; // AnimatorRef::HasComputedPose, false without an AnimatorRef
        float lodBias = 0.0f;       // LODGroup.Bias (log2 coverage scale for ge_SelectLOD)

        // Cached GPUScene-index component pointer, captured cache-coherently by
        // the gather query; never null (MeshRenderer requires MeshGPUData).
        // Reading it in the parallel prepare pass avoids the per-entity
        // shared_lock in World::GetComponent; it is only ever WRITTEN back on
        // the serial apply thread. The pointer is stable for the frame:
        // extraction makes no structural change.
        GameEngine::Components::MeshGPUData* meshGpu = nullptr;
    };

    // Read-only view of the records as of the LAST FULL PASS. On dirty-feed
    // fast frames the vector is not regathered, so the
    // transforms in it are NOT per-frame fresh. Downstream extraction-phase
    // consumers deliberately re-walk their own queries instead of consuming
    // this: the editor constructs a second extraction instance for thumbnail
    // worlds, so a process-wide pointer to "the" extraction would read
    // another world's records.
    const std::vector<WorldRenderableRecord>& GetRecords() const { return m_Records; }

    /// This system's timing and counters as of its last tick: they describe its own world only.
    /// The tick writes them on the thread that runs the system. Read them outside the system's tick.
    const RenderExtractionStats& GetStats() const { return m_Stats; }

    // Test-only seam for the lane-parity locks (fusion T4): the per-view
    // submissions most recently handed to SubmitWorldSubmissions — rebuilt on
    // full-lane frames, edited for the instances a structural delta frame
    // touched, replayed verbatim on fast frames.
    std::span<const WorldSubmissionRecord> GetSubmissionsForTest() const { return m_Submissions.Records(); }

    // Escalation reason bits published in RenderExtractionStats (fusion D7).
    // E-numbers per the extraction-fusion design §3.3; E9 is split out so
    // legitimate OnDemand view churn (probe rebakes, mirrors) is
    // distinguishable from real escalation storms in soak.
    enum EscalationReason : uint32
    {
        kEscalationFeedDisabled       = 1u << 0,  // E1: world unsubscribed
        kEscalationFeedOverflow       = 1u << 1,  // E2
        kEscalationMissedWindow       = 1u << 2,  // E3
        kEscalationStructuralChange   = 1u << 3,  // E4
        kEscalationProbeMeshRenderer  = 1u << 4,  // E5
        kEscalationProbeLocalBounds   = 1u << 5,  // E5
        kEscalationProbeGIEmitter     = 1u << 6,  // E5
        kEscalationProbeLodGroup      = 1u << 7,  // E5
        kEscalationMeshReload         = 1u << 8,  // E6: a mesh of a row changed, or changes were lost
        kEscalationMaterialDrawnState = 1u << 9,  // E7
        kEscalationPendingTransient   = 1u << 10, // E8
        kEscalationViewSet            = 1u << 11, // E9
        kEscalationFreeRow            = 1u << 12, // a renderer that the row limit refused can have a row now
        kEscalationSubsetOverBudget   = 1u << 13, // E10 (always-refresh subset)
        kEscalationCachesUnprimed     = 1u << 14, // E11
        kEscalationValidator          = 1u << 15, // D9 shadow validator (debug builds)
        kEscalationHlodResidency      = 1u << 16, // HLOD cluster flip: proxy/member residency changed
        kEscalationRowOverrides       = 1u << 17, // the row overrides changed (InstanceRowOverrides)
        kEscalationMeshLogLost        = 1u << 18, // E6: more meshes changed than the mesh registry names
        // The structural delta lane covered every reason of the frame and stopped at one of these.
        kEscalationReleaseLogLost     = 1u << 19, // more rows were released than the GPU scene names
        kEscalationUncounted          = 1u << 20, // a renderer left without freeing its row, or came without a change
    };

    // Why the casters behind a tick's shadow change have no sphere (RenderExtractionStats::UnboundedCasterCauseBits).
    enum UnboundedCasterCause : uint32
    {
        kUnboundedListOverflow       = 1u << 0, // a caster class passed kMaxCasterChangesPerClass
        kUnboundedPoseUnnamed        = 1u << 1, // a pose changed on a tick with no view, so no lane walked the carriers
        kUnboundedReleaseLogLost     = 1u << 2, // more rows were released than the GPU scene retains
        kUnboundedMeshReload         = 1u << 3, // a mesh changed on a tick of the full lane
        kUnboundedMaterialDrawnState = 1u << 4,
        kUnboundedViewSet            = 1u << 5,
        kUnboundedProximityOff       = 1u << 6, // GE_SHADOW_PROXIMITY=0
    };

    // Force the next extraction Update onto the full lane. The HLODSelectSystem
    // calls this when a cluster flips (proxy-enter/exit): eviction frees member
    // slots directly (batched RemoveInstances), but re-adding the winning set —
    // the proxy on enter, the members on exit — happens only in the full lane
    // (Op::Add on instanceIndex == 0xFFFFFFFF). A residency flip is not a
    // WorldTransform edit, so it never reaches the dirty feed on its own; this is
    // the explicit escalation. Defined in the
    // .cpp (routes through RenderServices, which is only forward-declared here).
    void RequestFullExtractionNextFrame();

private:
    RenderServices* m_RenderServices = nullptr; // non-owning

    void ExtractPostProcessVolumes(ECS::World& world, uint64 worldId, RenderServices* rs);

    // --- Dirty-feed fast path (fusion S2b) ---
    // All-or-nothing per frame: every precondition E1-E11 is evaluated every
    // frame regardless of lane (triggers consumed, never latched stale — D3),
    // any failure runs the shipped full lane, which self-repairs everything
    // and re-primes every cache below. All mutable consumer state lives on
    // this system object (the image-split rule concerns inline globals, not
    // object members).
    bool EvaluateFastPathPreconditions(ECS::World& world, uint64 worldId, uint32& reasons);

    // --- Structural delta lane (S8b) ---
    // Prepares the renderables of the chunks whose columns changed and those in m_PrepareAgain, and drops what the freed
    // rows held. The rest of the frame runs as on a fast frame. When the count of the enabled renderables does not match
    // what it tracks (one was disabled, or lost its MeshRenderer), it refuses the frame, and the full lane runs.

    // Read the changes since the last evaluation, add the renderables that they reach to m_PrepareAgain, and set the
    // reasons of the frame (E6; E8 and a free row). A renderable that waits joins only when what it lacks is here.
    void ListRenderablesOfChangedMeshes(uint32& reasons);
    void ListUndrawnRenderablesToTry(uint32& reasons);
    struct StructuralDeltaResult
    {
        bool Applied = false;
        uint32 RefusalReasons = 0; // EscalationReason bits when the lane was not applied
        uint32 Prepared = 0;
        uint32 Rebuilt = 0;
        uint32 Skipped = 0;
        uint32 DigestTermsHashed = 0;
        double PrepareMs = 0.0;
        double ApplyMs = 0.0;
    };
    StructuralDeltaResult RunStructuralDelta(ECS::World& world, Rendering::GPUScene& scene, RenderServices& rs,
                                             uint64 worldId,
                                             const std::vector<const Rendering::ViewDesc*>& matchingViews,
                                             Rendering::MeshGPURegistry& meshReg, MaterialRegistry& matReg);
    // Fills m_DeltaRecords and m_GatheredUndrawn with the enabled renderables in the chunks a probed column changed in
    // since m_ProbeSince and those in m_PrepareAgain, one entry per entity, and adds the new carriers to the
    // always-refresh subset. False when a record has no MeshGPUData.
    bool GatherStructuralDeltaRecords(ECS::World& world);
    // Makes m_DeltaPreparedIds the renderables of m_DeltaRecords and m_GatheredUndrawn.
    void ListVisitedRenderables();
    // Keeps the state of each renderable that a full or delta pass visited: its row in the slot arrays, and an entry of
    // m_Undrawn when it is not drawn. The slot arrays already hold every slot.
    void KeepVisitedRenderables(std::span<const WorldRenderableRecord> records);
    // Full lane: the slot-keyed state the delta lane edits, rebuilt from the
    // pass's records.
    void RebuildKeyedRenderableState(const Rendering::GPUScene& scene);
    // Releases or tombstones the GPUScene slots of renderables the gather no
    // longer sees (MeshRenderer gone, entity or renderer disabled), and releases
    // each tracked row that no MeshGPUData names any more. Runs before every
    // full lane.
    void ReleaseUngatheredInstances(ECS::World& world, Rendering::GPUScene& scene);
    // Tombstones the row of a renderable that stops drawing. It names the row's caster at its last bounds first:
    // a tombstone casts nothing.
    void TombstoneInstance(Rendering::GPUScene& scene, GameEngine::Components::MeshGPUData& meshGpu);
    uint32 PatchDirtyInstances(ECS::World& world, Rendering::GPUScene& scene, bool fastFrame);
    // What one run of the subset lane did: the members it read, and the rows it wrote or tombstoned.
    struct SubsetRefreshCounts
    {
        uint32 Read = 0;
        uint32 Motion = 0;
        uint32 Refreshed = 0;
    };
    SubsetRefreshCounts RefreshAlwaysRefreshSubset(ECS::World& world, Rendering::GPUScene& scene,
                                                   Rendering::MeshGPURegistry& meshReg,
                                                   MaterialRegistry& matReg, uint64 worldId);
    // What the read of one subset member found.
    struct SubsetMemberRead
    {
        bool Written = false; // the read wrote or tombstoned the row
        bool Posable = false; // the row draws, and `kept` holds what the runs that pose it read
    };
    SubsetMemberRead ReadSubsetMember(ECS::World& world, Rendering::GPUScene& scene,
                                      Rendering::MeshGPURegistry& meshReg, MaterialRegistry& matReg,
                                      uint64 worldId, ECS::EntityHandle e, std::size_t readIndex,
                                      AnimatedRowSubset::Member& kept);
    // E9 fingerprints. All covers every view matching the world and gates the
    // lane; Persistent covers only the Always-participation views, whose
    // submissions are what the world's content versions describe.
    struct ViewFingerprints
    {
        uint64 All = 0;
        uint64 Persistent = 0;
    };
    ViewFingerprints ComputeViewFingerprints(uint64 worldId) const;
    // True when this frame's full lane runs only because an OnDemand view (a
    // probe capture, a mirror) started or stopped participating: nothing a
    // persistent view draws changed, so the content versions stay put.
    bool IsOnDemandViewChurnOnly(const ECS::World& world, uint32 reasons) const;
    // Record the world sphere around a changed caster's old and new reach (EnclosingCasterSphere, with `source`).
    // A change where neither row casts is ignored. Call BEFORE the GPUScene write that overwrites `previous`.
    void TrackChangedCasterSphere(const Rendering::GPUInstance& previous, const Rendering::GPUInstance& current,
                                  ShadowCasterChangeSource source);
    // Record the last sphere of every caster of this world released since `releaseCursor`.
    // A cursor older than the scene's release retention leaves the frame unattributed.
    void TrackReleasedCasterSpheres(const Rendering::GPUScene& scene, uint64 releaseCursor, uint64 worldId);
    // Names each shadow caster drawn with a skin palette as the casters of this tick's skin pose change, on every
    // lane. Call it after the last row write: a carrier that moved also has its row change, which holds its old place.
    void NamePosedCasters(const Rendering::GPUScene& scene, uint64 worldId);
    // Records the reach of one such caster.
    void TrackPosedCasterSphere(const Rendering::GPUInstance& row);
    // The UnboundedCasterCause bits of this tick that leave its changed rows without a sphere. Zero: the spheres name
    // each changed caster row, up to the ceiling of the change store.
    uint32 UnnamedRowChangeCauses(uint32 escalationReasons, bool fullLane) const;
    // Tracks a written row's caster change and starts the recent frames of a caster drawn as dynamic only because
    // it changed (`recentlyChanged`). `write`: an update or a new row. `changedOutsideRow`: the mesh content or the
    // far sphere changed. Call BEFORE the write.
    void TrackWrittenCaster(uint32 slot, bool recentlyChanged, const Rendering::GPUInstance& previous,
                            const Rendering::GPUInstance& current, RecentlyChangedCasters::RowWrite write,
                            bool changedOutsideRow);

    ECS::SwapGenerationGuard m_FeedGuard;         // E3
    ECS::ChangeGate m_ProbeGateMeshRenderer;      // E5 — one gate per probe query (R8)
    ECS::ChangeGate m_ProbeGateLocalBounds;
    ECS::ChangeGate m_ProbeGateLodGroup;
    ECS::ChangeGate m_ProbeGateGIEmitter;
    // The oldest of the four probe gates before this frame's probes advanced
    // them: what the structural delta lane's changed-chunk query compares against.
    ECS::ChangeGate m_ProbeSince;
    std::size_t m_FullPassStructuralVersion = 0;  // E4 — the entry version of the last full pass
    std::size_t m_FrameStructuralVersion = 0;     // E4 — this frame's entry version
    Rendering::MeshGPUChangeReader m_MeshChanges;     // E6
    uint64 m_LastMeshContentRevision = 0;             // E6: MeshGPURegistry::GetContentRevision at the last evaluation
    // The renderables that this run's reasons name by entity. The delta lane prepares them with the changed records.
    std::vector<ECS::EntityHandle> m_PrepareAgain;

    // Particle emitters: per-view sort, particle upload and the late forward draws; the particle
    // simulation system simulates them.
    Particles::ParticleExtraction m_Particles;
    // This system is owned by the ECS world and destroyed AFTER RenderServices
    // (and the registry inside it). Both raw pointers above are dangling by
    // then, so the destructor consults these before calling back in.
    uint64 m_LastMaterialDrawnState = 0;          // E7 — entry-read, stored at full-lane end
    // The world's row overrides this frame (InstanceRowOverridesState), and the version the last full pass prepared.
    const InstanceRowOverrides* m_FrameRowOverrides = nullptr;
    uint64 m_FrameRowOverridesVersion = 0;
    uint64 m_LastRowOverridesVersion = 0;
    // L1b caster-proximity keying: world-space spheres (old ∪ new bounds) of the
    // shadow casters whose instance record changed this frame — the attribution
    // published alongside the caster content-version bump so far-away point
    // lights keep their cached shadow maps. Cleared every Update.
    std::vector<ShadowCasterChangeSphere> m_ChangedCasterSpheres;
    uint32 m_MovedStaticCasterCount = 0;       // changed static casters, counted past the ceiling
    uint32 m_MovedDynamicCasterCount = 0;      // changed dynamic casters, counted past the ceiling
    bool m_ReleaseLogLost = false;             // released casters that no sphere names
    // The reach of each shadow caster drawn with a skin palette, in a tick with a skin pose change. Cleared every Update.
    std::vector<ShadowCasterChangeSphere> m_PosedCasterSpheres;
    uint32 m_PosedCasterCount = 0; // counted past the ceiling
    // Written only by the serial row writes and by the join after the lanes.
    RecentlyChangedCasters m_RecentlyChangedCasters;
    uint64 m_LastViewFingerprint = 0;             // E9
    uint64 m_LastPersistentViewFingerprint = 0;   // E9, Always views only
    bool m_CachesPrimed = false;                  // E11
    uint64 m_CachesWorldId = 0;
    uint64 m_CachedMeshDigest = 0;                // mesh-only digest term (ocean re-added per frame)
    uint64 m_FrameMaterialDrawnState = 0;         // entry samples carried to the full-lane prime
    ViewFingerprints m_FrameViewFingerprints;
    std::vector<ECS::EntityHandle> m_FeedScratch;
    // prevTransform settle-window guard: the LastPrevDiffers settle rebuild
    // fires only on the first extraction run of a feed swap window (a same-
    // window re-run steps the same frame again and must not zero a fresh
    // mover's MV). Computed once per Update from the feed's SwapGeneration.
    uint64 m_SettleSwapGen = ~0ull;
    uint64 m_SettleWorldId = 0;
    bool m_AllowPrevSettle = true;
    // The entities that carry Components::TransformHistoryCut at this run, sorted. Every lane draws them with
    // the current model matrix as the previous one and with no previous skin palette.
    std::vector<ECS::EntityHandle> m_HistoryCut;
    // The structural version at which this system queued the removal of the tags in m_HistoryCut. A run before
    // the commands apply sees the same version and does not queue the removals again.
    std::optional<std::size_t> m_HistoryCutRemovalVersion;
    // Fills m_HistoryCut and queues the removal of each tag, so a cut holds for the frame it is made in.
    void GatherHistoryCut(ECS::World& world);
    // D5: the renderers whose rows change through channels no probe covers (skin palettes, animation, morph
    // weights). The full pass rebuilds it; each fast or delta run reads the members whose inputs can have changed.
    AnimatedRowSubset m_Subset;
    // The world's system version at this run's entry, before any read: the subset's change gates take it.
    uint64 m_FrameEntryVersion = 0;
#if GE_DEBUG_INSTRUMENTATION
    uint32 m_ValidateCounter = 0;     // D9 shadow validator cadence (every 256th fast frame)
    bool m_ValidatorForceFull = false;
#endif

    std::vector<WorldRenderableRecord> m_Records;
    KeyedWorldSubmissions m_Submissions;          // retained, keyed by GPUScene slot
    std::vector<WorldSubmissionRecord> m_LaneSubmissions; // one lane's emissions, before keying

    // The state of every enabled renderable: it owns a tracked slot, or it has an entry in m_Undrawn. One that is not
    // drawn and keeps its row has both. m_SlotDigest holds the digest term of each tracked slot: m_CachedMeshDigest is
    // their sum plus the terms of the entries without a row.
    std::vector<uint64> m_SlotDigest;
    std::vector<uint8> m_SlotTracked;
    // The renderable of each tracked slot, and the handle index of its own mesh. The row of a part under an override
    // (InstanceRowOverrides) draws another mesh row, but it changes with the part's own mesh.
    std::vector<ECS::EntityHandle> m_SlotEntity;
    std::vector<uint32> m_SlotMesh;
    uint32 m_TrackedSlots = 0;          // gathered renderables that own a slot
    UndrawnRenderables m_Undrawn;       // of the last full or delta pass
    // What this pass's gather could make no record of; KeepVisitedRenderables adds the records that were not drawn.
    std::vector<UndrawnRenderables::Entry> m_GatheredUndrawn;
    std::vector<ECS::EntityHandle> m_LeavingIds; // the renderables whose state the delta lane drops, in handle order
    std::vector<ECS::EntityHandle> m_RetriedIds; // the records the delta gather read per entity, in handle order
    uint64 m_ReleaseCursor = 0;         // GPUScene release-log entries already applied
    std::vector<uint32> m_ReleasedScratch;
    std::vector<uint32> m_EraseSlots; // slots whose retained records the delta lane drops
    std::vector<WorldRenderableRecord> m_DeltaRecords;
    // Entities the delta lane visited this run, sorted. It runs before the
    // patch lane, which leaves them alone (see PatchDirtyInstances).
    std::vector<ECS::EntityHandle> m_DeltaPreparedIds;

    // Sub-phase timing window (A2.1). Rolling ring of the last N ticks so a
    // single get_render_stats poll returns a stable mean/max under the bench's
    // low FPS instead of one noisy frame. Cheap: no per-instance timers, just
    // a handful of steady_clock reads at phase boundaries per Update.
    static constexpr std::size_t kExtractionStatsWindow = 64;
    struct ExtractionStatSample
    {
        double totalMs = 0.0;
        double gatherMs = 0.0;
        double processMs = 0.0;
        double prepareMs = 0.0; // A2.1 parallel prepare (0 on fast frames)
        double applyMs = 0.0;   // A2.1 serial apply (0 on fast frames)
        bool fastFrame = false; // dirty-feed fast path taken this tick
        bool unboundedCasters = false; // the tick has an UnboundedCasterCause bit
    };
    std::array<ExtractionStatSample, kExtractionStatsWindow> m_StatWindow{};
    std::size_t m_StatWindowHead = 0;
    std::size_t m_StatWindowCount = 0;
    RenderExtractionStats m_Stats{};

    // A2.1: the full lane runs PROCESS as parallel prepare + serial apply.
    std::unique_ptr<RenderExtractionParallelState> m_ParallelState;

    std::vector<PostProcessExtractedVolume> m_Volumes; // retains capacity across frames
    // The views that draw the world, refilled by each Update before it is read. Between updates the pointers can
    // dangle; nothing reads them there.
    std::vector<const Rendering::ViewDesc*> m_MatchingViews;

};

} } // namespace GameEngine::Engine::Renderer
