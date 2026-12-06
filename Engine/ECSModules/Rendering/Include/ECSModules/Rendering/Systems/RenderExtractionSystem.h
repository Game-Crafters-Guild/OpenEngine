#pragma once

#include "Particles/Rendering/ParticleExtraction.h"
#include "Types/ScopedSubscription.h"
#include "ECS/ChangeFilter.h"
#include "ECS/Systems.h"
#include "ECS/SwapGenerationGuard.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/KeyedWorldSubmissions.h"
#include "ECSModules/Rendering/Systems/RecentlyChangedCasters.h"
#include "ECSModules/Rendering/Systems/RenderExtractionStats.h"
#include "Engine/Rendering/PointShadowAtlasPlanner.h" // ShadowCasterChangeSphere
#include "Engine/Rendering/PostProcessVolumeExtract.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/VolumetricFogTypes.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Rendering/Core/Device.h"
#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Transform.h"
#include "Types/Types.h"
#include <array>
#include <atomic>
#include <deque>
#include <memory>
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
    // Test seam for the GE_EXTRACTION_FEED fast path (fusion S2b): the env
    // flag is a process-static latch, so unit tests select the lane here
    // instead of pinning per-fixture env vars (the flip arc's G1 lesson; the
    // TransformHierarchySystem precedent). The env latch only wires the
    // default through the other constructor.
    RenderExtractionSystem(RenderServices* renderServices, bool feedFastPathEnabled);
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
        // Components::GIEmitter presence, resolved once at gather time.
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
        bool hasActiveAnimation = false; // True when entity has AnimatorRef with a valid clip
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
    // fast frames (GE_EXTRACTION_FEED) the vector is not regathered, so the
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
        kEscalationFeedDisabled       = 1u << 0,  // E1: flag off / world unsubscribed
        kEscalationFeedOverflow       = 1u << 1,  // E2
        kEscalationMissedWindow       = 1u << 2,  // E3
        kEscalationStructuralChange   = 1u << 3,  // E4
        kEscalationProbeMeshRenderer  = 1u << 4,  // E5
        kEscalationProbeLocalBounds   = 1u << 5,  // E5
        kEscalationProbeLodGroup      = 1u << 7,  // E5
        kEscalationMeshReload         = 1u << 8,  // E6
        kEscalationMaterialDrawnState = 1u << 9,  // E7
        kEscalationPendingTransient   = 1u << 10, // E8
        kEscalationViewSet            = 1u << 11, // E9
        kEscalationSubsetOverBudget   = 1u << 13, // E10 (always-refresh subset)
        kEscalationCachesUnprimed     = 1u << 14, // E11
        kEscalationValidator          = 1u << 15, // D9 shadow validator (debug builds)
        kEscalationHlodResidency      = 1u << 16, // HLOD cluster flip: proxy/member residency changed
        kEscalationRowOverrides       = 1u << 17, // the row overrides changed (InstanceRowOverrides)
    };

    // Force the next extraction Update onto the full lane. The HLODSelectSystem
    // calls this when a cluster flips (proxy-enter/exit): eviction frees member
    // slots directly (batched RemoveInstances), but re-adding the winning set —
    // the proxy on enter, the members on exit — happens only in the full lane
    // (Op::Add on instanceIndex == 0xFFFFFFFF). A residency flip is not a
    // WorldTransform edit, so it never reaches the dirty feed on its own; this is
    // the explicit escalation, mirroring the E6 mesh-reload atomic. Defined in the
    // .cpp (routes through RenderServices, which is only forward-declared here).
    void RequestFullExtractionNextFrame();

private:
    RenderServices* m_RenderServices = nullptr; // non-owning

    void ExtractPostProcessVolumes(ECS::World& world, uint64 worldId, RenderServices* rs);

    // --- GE_EXTRACTION_FEED fast path (fusion S2b) ---
    // All-or-nothing per frame: every precondition E1-E11 is evaluated every
    // frame regardless of lane (triggers consumed, never latched stale — D3),
    // any failure runs the shipped full lane, which self-repairs everything
    // and re-primes every cache below. All mutable consumer state lives on
    // this system object (the image-split rule concerns inline globals, not
    // object members).
    bool EvaluateFastPathPreconditions(ECS::World& world, uint64 worldId, uint32& reasons);

    // --- Structural delta lane (S8b) ---
    // A frame whose only escalations are a structural change (E4), the four
    // column probes (E5) and records left pending (E8) re-prepares only the
    // renderables in the chunks those columns changed in (placement and
    // archetype moves stamp whole chunks, so new and moved renderables are
    // among them) and the pending records, and drops the submissions of
    // the slots GPUScene freed since the last run. Everything else the fast
    // lane does runs as on a fast frame. The lane checks the world's enabled
    // renderable count against what it tracks; any case it cannot account for
    // (a disable, a MeshRenderer removed from a live entity, a carrier of the
    // always-refresh subset that is not yet in it) falls back to the full lane
    // the same frame.
    bool IsStructuralDeltaEligible(uint32 reasons) const;
    struct StructuralDeltaResult
    {
        bool Applied = false;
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
                                             Rendering::MeshGPURegistry& meshReg, MaterialRegistry& matReg,
                                             bool extractDiag);
    // Records of the enabled renderables in the chunks a probed column changed
    // in since m_ProbeSince and of the live ones in m_PendingRetry, one per
    // entity. False when one is HLOD-evicted, waits on its pose or is a carrier
    // of the always-refresh subset that is not in it yet.
    bool GatherStructuralDeltaRecords(ECS::World& world, std::vector<WorldRenderableRecord>& out);
    // Full lane: the slot-keyed state the delta lane edits, rebuilt from the
    // pass's records.
    void RebuildKeyedRenderableState(const Rendering::GPUScene& scene, uint32 hlodSkipped);
    // Releases or tombstones the GPUScene slots of renderables the gather no
    // longer sees (MeshRenderer gone, entity or renderer disabled). Runs before
    // every full lane.
    void ReleaseUngatheredInstances(ECS::World& world, Rendering::GPUScene& scene);
    // Tombstones the row of a renderable that stops drawing. It names the row's caster at its last bounds first:
    // a tombstone casts nothing.
    void TombstoneInstance(Rendering::GPUScene& scene, GameEngine::Components::MeshGPUData& meshGpu);
    uint32 PatchDirtyInstances(ECS::World& world, Rendering::GPUScene& scene);
    uint32 RefreshAlwaysRefreshSubset(ECS::World& world, Rendering::GPUScene& scene,
                                      Rendering::MeshGPURegistry& meshReg,
                                      MaterialRegistry& matReg, uint64 worldId);
    void RebuildAlwaysRefreshSubset(ECS::World& world);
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
    // Record the world sphere around a changed caster's old and new bounds. A change where neither row
    // casts is ignored, and past the cap the frame is unattributed. Call BEFORE the GPUScene write that
    // overwrites `previous`.
    void TrackChangedCasterSphere(const Rendering::GPUInstance& previous,
                                  const Rendering::GPUInstance& current);
    // Record the last sphere of every caster of this world released since `releaseCursor`.
    // A cursor older than the scene's release retention leaves the frame unattributed.
    void TrackReleasedCasterSpheres(const Rendering::GPUScene& scene, uint64 releaseCursor, uint64 worldId);
    // Record the sphere of a shadow caster drawn with an animated palette, for
    // AttributeSkinPoseChange. Past the cap the pose change stays unattributed.
    void TrackPosedCasterSphere(const Rendering::GPUInstance& previous,
                                const Rendering::GPUInstance& current);
    // Track a written row's caster change, and start the recent frames of a caster drawn as
    // dynamic only because it changed (`recentlyChanged`). `write`: an update, or a row new in its slot.
    // Call BEFORE the write, as above.
    void TrackWrittenCaster(uint32 slot, bool recentlyChanged, const Rendering::GPUInstance& previous,
                            const Rendering::GPUInstance& current, RecentlyChangedCasters::RowWrite write);

    bool m_FeedFastPath = false;      // constructor latch (env default / test seam)
    uint32 m_MaxAlwaysRefresh = 0;    // E10 always-refresh subset ceiling
    ECS::SwapGenerationGuard m_FeedGuard;         // E3
    ECS::ChangeGate m_ProbeGateMeshRenderer;      // E5 — one gate per probe query (R8)
    ECS::ChangeGate m_ProbeGateLocalBounds;
    ECS::ChangeGate m_ProbeGateLodGroup;
    // The oldest of the four probe gates before this frame's probes advanced
    // them: what the structural delta lane's changed-chunk query compares against.
    ECS::ChangeGate m_ProbeSince;
    std::size_t m_FullPassStructuralVersion = 0;  // E4 — the entry version of the last full pass
    std::size_t m_FrameStructuralVersion = 0;     // E4 — this frame's entry version
    std::atomic<bool> m_MeshReloadPending{false}; // E6
    // Unsubscribes on destruction; safe even if the registry died first.
    ScopedSubscription m_MeshReloadSubscription;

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
    // lights keep their cached shadow maps. Cleared every Update; overflow past
    // the cap degrades the frame to an unattributed (every-light) bump.
    std::vector<ShadowCasterChangeSphere> m_ChangedCasterSpheres;
    bool m_ChangedCasterOverflow = false;      // static spheres past the cap
    uint32 m_DynamicChangedCasterCount = 0;    // dynamic spheres in m_ChangedCasterSpheres
    bool m_DynamicCasterOverflow = false;      // dynamic spheres past the cap
    // The spheres of every shadow caster drawn with an animated palette this
    // frame, which name the casters behind a skin pose change. Cleared every Update.
    std::vector<ShadowCasterChangeSphere> m_PosedCasterSpheres;
    bool m_PosedCasterOverflow = false;
    // Log gate: set on the first overflow of an episode, cleared by the first
    // frame that completes without overflowing (persistent crowds log once).
    bool m_OverflowLogLatched = false;
    // Written only by the serial row writes and by the join after the lanes.
    RecentlyChangedCasters m_RecentlyChangedCasters;
    uint64 m_LastViewFingerprint = 0;             // E9
    uint64 m_LastPersistentViewFingerprint = 0;   // E9, Always views only
    uint32 m_LastPendingTransient = 0;            // E8 — total at the last full or delta pass
    uint32 m_LastPendingMeshEntry = 0;            // E8 per-shape breakdown (D7/A6)
    uint32 m_LastPendingMaterialLoad = 0;
    uint32 m_LastPendingPipeline = 0;
    uint32 m_LastPendingSentinelIndex = 0;
    uint32 m_LastPendingUnresolvedTransform = 0;
    // Renderers the last full or delta pass found no GPU scene row for. They are not drawn
    // and are not pending: only a pass that frees rows lets them in.
    uint32 m_LastRefusedRows = 0;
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
    std::vector<ECS::EntityHandle> m_AlwaysRefresh; // D5 subset, rebuilt each full pass
    // Per entity index up to the highest member's: the handle of the member of m_AlwaysRefresh
    // at that index, or EntityHandle{}. A rebuild clears only the slots of the last members, so the storage stays.
    std::vector<ECS::EntityHandle> m_AlwaysRefreshSlots;
    bool IsAlwaysRefreshMember(ECS::EntityHandle e) const
    {
        return e.Index < m_AlwaysRefreshSlots.size() && m_AlwaysRefreshSlots[e.Index] == e;
    }
    void AddAlwaysRefreshMember(ECS::EntityHandle e);
    // Adds every renderable that holds C (ForEachRefreshedEachFrameComponent).
    template <typename C>
    void AddAlwaysRefreshMembers(ECS::World& world);
#if GE_DEBUG_INSTRUMENTATION
    uint32 m_ValidateCounter = 0;     // D9 shadow validator cadence (every 256th fast frame)
    bool m_ValidatorForceFull = false;
#endif

    std::vector<WorldRenderableRecord> m_Records;
    KeyedWorldSubmissions m_Submissions;          // retained, keyed by GPUScene slot
    std::vector<WorldSubmissionRecord> m_LaneSubmissions; // one lane's emissions, before keying

    // Slot-keyed renderable state the structural delta lane edits; the full
    // lane rebuilds it. m_SlotDigest holds each tracked slot's membership
    // digest term (m_CachedMeshDigest is their sum plus the slotless records').
    std::vector<uint64> m_SlotDigest;
    std::vector<uint8> m_SlotTracked;
    uint32 m_TrackedSlots = 0;          // gathered renderables that own a slot
    // The records the last pass left pending (E8), with a slot or without, in handle order: the delta lane prepares
    // them again with the changed records.
    std::vector<ECS::EntityHandle> m_PendingRetry;
    uint64 m_PendingSlotlessDigest = 0; // the digest terms of the slotless records in m_PendingRetry
    uint32 m_UnlistedSlotless = 0;      // gathered renderables with no slot that are not pending (unrenderable, refused)
    std::vector<ECS::EntityHandle> m_RetriedIds; // the retries the delta gather read per entity, in handle order
    uint32 m_TrackedHlodSkipped = 0;    // renderables the last gather skipped as HLOD-evicted
    bool m_KeyedStatePrimed = false;    // the full lane built the state above for this world
    uint64 m_ReleaseCursor = 0;         // GPUScene release-log entries already applied
    std::vector<uint32> m_ReleasedScratch;
    std::vector<uint32> m_EraseSlots; // slots whose retained records the delta lane drops
    std::vector<WorldRenderableRecord> m_DeltaRecords;
    // Entities the delta lane prepared this run, sorted. It runs before the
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
        bool fastFrame = false; // GE_EXTRACTION_FEED fast path taken this tick
    };
    std::array<ExtractionStatSample, kExtractionStatsWindow> m_StatWindow{};
    std::size_t m_StatWindowHead = 0;
    std::size_t m_StatWindowCount = 0;
    RenderExtractionStats m_Stats{};

    // A2.1: the full lane runs PROCESS as parallel prepare + serial apply.
    std::unique_ptr<RenderExtractionParallelState> m_ParallelState;

    std::vector<PostProcessExtractedVolume> m_Volumes; // retains capacity across frames

};

} } // namespace GameEngine::Engine::Renderer
