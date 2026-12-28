#pragma once

// RenderGraph per-frame graph core: declaration, ref-count cull, scheduling,
//
// Immediate-mode: the whole graph is declared fresh each frame, compiled in a
// single sweep, then BeginFrame() clears it (capacity retained — zero
// steady-state heap allocs). There is no retained pass state, no enable/disable,
// no invalidate. A pass that should not run is simply not declared.
//
// barrier generation, and the submission plan — all over flat dense-id arrays.
// Physical realization and command recording live in RGFrame/RGRecord.

#include "Memory/Arena.h"
#include "Rendering/Core/RenderGraph/RGBarrier.h"
#include "Rendering/Core/RenderGraph/RGCrossFrameAccesses.h"
#include "Rendering/Core/RenderGraph/RGTypes.h"
#include "Types/DisjointSets.h"

#include <cstdint>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace GameEngine::Rendering::RenderGraph
{

struct RGCompiledPlan;

// Implementation scratch types for barrier generation / scheduling (RGBarriers.cpp,
// RGSchedule.cpp). At namespace scope only so the graph can own capacity-retained
// member scratch for them — not part of the public surface.
namespace Detail
{
struct ResolvedRange
{
    uint32_t BaseMip, MipCount, BaseLayer, LayerCount;

    bool operator==(const ResolvedRange&) const = default;
};
// A pass's combined requirement on one (resource, range).
struct CombinedAccess
{
    RGResourceId Res;
    ResolvedRange Range;
    uint32_t Stage;
    uint32_t Access;
    RGImageLayout Layout;
    bool HasWrite;
    bool HasSampled; // descriptor-sampled read (Sampled/SampledCompute) — see the fold assert
};
// Source scope of a needed transition (the rectangle-merge group key).
struct BarrierSrcScope
{
    uint32_t Stage;
    uint32_t Access;
    RGImageLayout OldLayout;
    uint8_t Queue;

    bool operator==(const BarrierSrcScope&) const = default;
};
struct BarrierGroup
{
    BarrierSrcScope Src;
    uint32_t NeedyBase; // offset of this group's (LayerCount × MipCount) mask in flat scratch
    // True only while EVERY contributing cell is on its first frame-touch — the
    // ground truth for the recording layer's submission-front hoist (a barrier
    // with any intra-frame access before it must stay in schedule position).
    bool FirstTouch = true;
};
// Cluster-DAG emission tiebreak: (component phase, component rank, phase, insertion).
using ClusterKey = std::tuple<int32_t, uint32_t, int32_t, uint32_t>;
// The submissions of this frame that one submission waits for: the latest one on each physical
// queue (kInvalidId = none). A submission's signal value rises with its index on its queue, so the
// latest submission gives the largest wait value.
struct SubmissionWaitSources
{
    uint32_t Producer[kQueueCount] = {kInvalidId, kInvalidId, kInvalidId};

    bool operator==(const SubmissionWaitSources&) const = default;
};
// A submission records its use of an import or recycled transient for later frames. WaitsCrossFrame
// also orders it after conflicting accesses on other queues. A layout change counts as a write.
struct PlannedAccess
{
    uint32_t Submission = kInvalidId;
    RGResourceId Resource = kInvalidId;
    bool Writes = false;
    bool WaitsCrossFrame = false;

    bool operator==(const PlannedAccess&) const = default;
};
} // namespace Detail

struct RGResourceDesc
{
    RGResourceKind Kind = RGResourceKind::Texture;
    // Scheduling-relevant fields only. Sizing/format/layout matter at realization;
    // they are intentionally absent from the scheduling logic.
    uint64_t SizeBytes = 0;         // buffers
    uint32_t Width = 0, Height = 0; // textures
    uint32_t Format = 0;
    uint32_t MipLevels = 1;   // textures: drives subresource state granularity
    uint32_t ArrayLayers = 1; // textures: drives subresource state granularity
    uint32_t SampleCount = 1; // textures: MSAA (drives the pipeline format key)
    // Textures: the TextureUsage bits that the creator's TextureDesc states, without the transfer
    // bits that the graph derives from copies. Meaningful only when UsageNotStated is false.
    uint32_t Usage = 0;
    // Textures: true for an outside import, whose usage the graph does not know. A consumer that
    // needs a usage treats such a texture as having it.
    bool UsageNotStated = false;
    // Descriptor-claim constraint, mirrored from TextureDesc::
    // sampledInGeneralLayout at import: the physical sampled descriptors claim
    // GENERAL (storage co-use), so every SAMPLED read must observe GENERAL — a
    // ShaderReadOnly transition would contradict the claimed layout
    // (VUID-09600) and ping-pong the layout against storage users across
    // queues. Storage accesses are natively General; non-sampled reads
    // (copies) keep their API-required layouts, ordered by the submission
    // plan's RAW/WAR-on-layout edges.
    bool SampledInGeneralLayout = false;
    // Buffers: an ordering proxy stands for buffers that the graph does not track. The recording
    // layer emits each of its barriers as a global memory barrier, so that the barrier also orders
    // and makes visible the accesses to the untracked buffers.
    bool OrderingProxy = false;
    const char* Name = nullptr;
};

struct RGPassDesc
{
    const char* Name = nullptr;
    int32_t Phase = 0;
    RGQueue Queue = RGQueue::Graphics;
    // Optional grouping hint for per-view resource lifetime/naming. NOT used by
    // the scheduler — clustering is derived from declared attachments.
    uint32_t ViewId = kInvalidId;
};

// Flat access record: appended in any order; carries its owning pass so cull and
// the scheduler can scan/group without per-pass nested containers.
struct RGAccessRecord
{
    RGPassId Pass = kInvalidId;
    RGResourceId Resource = kInvalidId;
    RGAccess Access = RGAccess::Sampled;
    RGRange Range{}; // subresource granularity (whole resource by default)
    // A write that replaces every pixel of the resource, so an earlier write is dead unless a pass
    // reads it in between. Set only through RGGraph::WriteEveryPixel.
    bool WritesEveryPixel = false;

    bool operator==(const RGAccessRecord&) const = default;
};

// A GPU submission: a maximal run of consecutive same-queue passes in the
// scheduled order. Cross-queue producer->consumer dependencies become
// timeline-semaphore waits; a single graphics queue collapses to one submission.
struct RGSemaphoreWait
{
    uint32_t Queue = 0; // PHYSICAL queue index
    uint64_t Value = 0;
    // Stages this wait must block (RGStage mask). None = all stages (the
    // conservative full-pipe wait); narrowed during command-recording wiring.
    uint32_t DstStage = RGStage::None;
};
struct RGSubmission
{
    RGQueue Queue = RGQueue::Graphics; // logical queue of the run's passes
    uint8_t PhysicalQueue = 0;         // after remap; partition/sync key
    uint32_t ScheduledFirst = 0;       // first index into ScheduledOrder
    uint32_t ScheduledCount = 0;
    uint64_t SignalValue = 0; // timeline value signaled on PhysicalQueue at completion
    // Waits are deduped per producer physical queue and a submission never waits
    // on its own queue, so the count is bounded by construction — flat storage,
    // no per-submission heap.
    RGSemaphoreWait Waits[kQueueCount]{};
    uint32_t WaitCount = 0;
    // The first pass that asked for the compute queue (RequestAsyncCompute) in a submission of a kept compute
    // run; kInvalidId in every other submission.
    RGPassId AsyncComputeRequester = kInvalidId;
};

class RGGraph
{
  public:
    RGGraph();
    ~RGGraph();

    // Begin a fresh frame: clear per-frame declarations (capacity retained) and
    // reset the arena. Call before declaring passes/resources.
    void BeginFrame();

    // ── Declaration ─────────────────────────────────────────────────────────
    RGResourceId CreateResource(const RGResourceDesc& desc);

    // Mark a resource as an external sink (presented / exported / read outside the
    // graph). Sinks anchor cull: any pass transitively feeding a sink is kept.
    void MarkExternal(RGResourceId id);

    // Mark a resource as imported from the cross-frame pool with a known current
    // layout, so barrier generation transitions from that real layout rather than
    // Undefined (import-at-tracked-layout; no execute-time staleness).
    void MarkImported(RGResourceId id, RGImageLayout initialLayout);

    // The handle of an import or a pooled transient. BuildSubmissionPlan uses it to order this
    // frame's accesses on one physical queue after earlier frames' conflicting accesses on the
    // others (RGCrossFrameAccesses). A resource without one is not ordered across frames.
    void SetCrossFramePhysical(RGResourceId id, uint64_t physical);

    // The value each physical queue's timeline has signaled. BuildSubmissionPlan drops a cross-frame
    // wait on a value at or below it: that work has finished.
    void SetCompletedTimelineValues(const uint64_t (&completedValues)[kQueueCount])
    {
        m_CrossFrameAccesses.SetCompleted(completedValues);
    }

    // Forgets the cross-frame accesses: the timeline values they name belong to semaphores that
    // died with the device.
    void ResetCrossFrameAccesses() { m_CrossFrameAccesses.Clear(); }

    // The accesses earlier plans recorded, which the next plan orders its own accesses after.
    const RGCrossFrameAccesses& CrossFrameAccesses() const { return m_CrossFrameAccesses; }

    // Contractual final layout for an exported texture (UI-sampled outputs):
    // GenerateBarriers emits one trailing transition after the resource's last
    // access, and FinalLayout()/the pool write-back then carry it. Only
    // ShaderReadOnly and General are supported consumer contracts today.
    void SetExportLayout(RGResourceId id, RGImageLayout layout);

    RGPassId AddPass(const RGPassDesc& desc);
    void Read(RGPassId pass, RGResourceId resource, RGAccess access, RGRange range = RGRange::All());
    void Write(RGPassId pass, RGResourceId resource, RGAccess access, RGRange range = RGRange::All());
    // A color attachment write that replaces every pixel of a one-mip, one-layer texture and reads
    // none. Compile culls an earlier write to it with no read in between (RGCullReason::Overwritten).
    void WriteEveryPixel(RGPassId pass, RGResourceId resource);
    // Force a pass to survive cull even with no consumed output (side effects,
    // queries, debug). Equivalent intent to RDG's PreventCulling.
    void PreventCulling(RGPassId pass);
    // Asks for the compute queue: the compute pass's GPU work is larger than a queue split costs (a submission
    // on each side and a semaphore wait). PlaceQueues keeps a compute run on its queue only when a pass asks.
    void RequestAsyncCompute(RGPassId pass);
    // Removes every access of the pass and its PreventCulling, so Compile culls it (NoConsumer).
    // For a pass whose declaration was refused.
    void DiscardPassDeclarations(RGPassId pass);
    // Explicit execution-order edge: `after` schedules after `before`. Emits NO
    // barrier (memory visibility stays with declared accesses / the caller's
    // manual barriers) and does NOT keep either pass alive — pair with
    // PreventCulling/MarkExternal for lifetime. Edges touching culled passes
    // are dropped; a cycle culls loudly like any hazard cycle. Cross-physical-
    // queue edges get a timeline wait in the submission plan.
    void AddOrderingEdge(RGPassId before, RGPassId after);

    // ── Compile ─────────────────────────────────────────────────────────────
    // Ref-count cull: marks each pass live or culled (with a reason) by backward reachability from
    // external sinks and prevent-cull passes. It replaces a plan that ReuseCompiledPlan restored.
    void Compile();

    // ── Kept compiled plans ──────────────────────────────────────────────────
    // Up to kKeptPlanCount kept outputs of Compile, Schedule, PlaceQueues, GenerateBarriers and
    // PlanSubmissions. A plan holds no physical resource and no timeline value (BuildSubmissionPlan binds them).
    static constexpr uint32_t kKeptPlanCount = 8;
    // The kept plans hold CPU arrays only. Above this many bytes, KeepCompiledPlan frees the least
    // recently used other plans.
    static constexpr size_t kKeptPlanByteCap = size_t{16} << 20;
    // The bytes that the kept plans hold (their array capacities), including the storage of
    // dropped plans, which the next plans reuse.
    size_t RetainedPlanBytes() const { return m_RetainedPlanBytes; }

    // Restores the kept plan whose declaration and queue map equal this frame's and returns true, else
    // false. The key only selects a candidate; DeclarationEquals compares every input of the compile
    // (passes, accesses, descriptors, sinks, import and export layouts, ordering edges).
    bool ReuseCompiledPlan(const uint8_t physicalOfLogical[kQueueCount]);
    // Keeps this frame's compiled plan, after PlanSubmissions, in place of the least recently used one.
    // Plans above kKeptPlanByteCap free their storage, least recently used first.
    void KeepCompiledPlan(const uint8_t physicalOfLogical[kQueueCount]);
    // Forgets every kept plan.
    void DropCompiledPlans();
    // The DebugFast witness: after a full compile of a frame whose declaration matched a kept plan,
    // compares the compile with that plan. Empty when they are equal; else the first pass whose
    // plan differs, or kInvalidId when the difference is outside every pass (the export barriers).
    std::optional<RGPassId> FirstPassDifferingFromMatchedPlan() const;

    // ── Schedule ──────────────────────────────────────────────────────────────
    // Compute dependency levels + an execution order over the LIVE passes.
    // Requires Compile() first. Structural working-set scheduling, derived
    // entirely from declared accesses (no hand-curated phases/tags):
    //  1. COMPONENTS — weakly-connected components of the hazard-edge graph are
    //     emitted contiguously. An independent secondary view (e.g. a thumbnail
    //     with its own target chain) therefore can never interleave with the
    //     main view's span: the Mac M1 TBDR thrash fix, by construction.
    //  2. CLUSTERS — within a component, passes binding the IDENTICAL attachment
    //     working-set group into one contiguous cluster (CSM cascades over one
    //     shadow array), splitting only where a data dependency forces an
    //     outside pass between members (keeps the cluster DAG acyclic).
    //  3. Cluster-DAG topological order, tiebroken (component, phase, insertion);
    //     within a cluster: dependency level, then phase, then insertion.
    // Deterministic and platform-independent: same graph ⇒ same schedule (the
    // contiguity that TBDR needs is harmless/slightly beneficial on desktop).
    // Hazard edges (RAW/WAR/WAW) derive from declared accesses in recording
    // order, at resource granularity (conservative w.r.t. subresource ranges).
    void Schedule();

    // After Schedule, before GenerateBarriers: a compute run keeps its queue only when graphics work it does
    // not read or feed (layout-change waits included) runs beside it and a pass of the run asks for the queue
    // (RequestAsyncCompute), else the whole run runs on graphics.
    // A kept run ends the graphics submission before it after its last feeder and the next before its first consumer.
    void PlaceQueues(const uint8_t physicalOfLogical[kQueueCount]);

    const std::vector<RGPassId>& ScheduledOrder() const { return m_ScheduledOrder; }
    uint32_t Level(RGPassId p) const { return m_Level[p]; }
    // Hazard-edge successors of p (RAW/WAR/WAW, deduped). Valid after
    // Schedule() or ReuseCompiledPlan() until the next BeginFrame. Drives the
    // MCP dependency listing.
    std::span<const RGPassId> PassSuccessors(RGPassId p) const
    {
        return {m_Successors.data() + m_SuccessorOffsets[p], m_Successors.data() + m_SuccessorOffsets[p + 1]};
    }
    // Interned attachment working-set id (kInvalidId = neutral: no attachments,
    // e.g. compute/transfer). Passes with equal id bind the same attachment set.
    uint32_t WorkingSetId(RGPassId p) const { return m_WorkingSetId[p]; }
    // Count of attachment working-set transitions between consecutive scheduled
    // raster passes — the integer cost the scheduler minimizes (lower = less thrash).
    uint32_t WorkingSetTransitions() const { return m_WorkingSetTransitions; }

    // Cross-physical layout transitions BuildSubmissionPlan considered relocating
    // onto their producer's tail, and how many of those it refused because the
    // resource's accessors spanned physical queues. A refused crossing keeps
    // today's behaviour — it records on the consumer with a source scope the
    // recording queue cannot express, sanitized away — so this pair is the size
    // of the residual any release/acquire pair design would still have to carry.
    //
    // Read them together. Declined alone has a false zero: a frame with no
    // crossings at all reports the same 0 as a frame where every crossing
    // relocated, and only Considered separates them.
    uint32_t CrossQueueTransitionsConsidered() const { return m_CrossQueueConsidered; }
    uint32_t CrossQueueRelocationsDeclined() const { return m_CrossQueueDeclined; }

    // ── Barriers ──────────────────────────────────────────────────────────────
    // Derive minimal resource transitions for the whole frame from the declared
    // accesses, walking the scheduled order and tracking per-resource state in a
    // flat array. Requires Schedule() first. All transitions a pass needs are
    // coalesced into one batch emitted before it (per-pass batching — correct for
    // the working-set-contiguous execution order); read-after-read with an
    // unchanged layout emits nothing.
    //
    // physicalOfLogical MUST be the same map BuildSubmissionPlan receives:
    // hazard coverage is keyed by PHYSICAL queue so that logical queues sharing
    // one physical queue (the collapsed default) share one coverage slot —
    // barrier generation and the submission plan's semaphores then partition
    // responsibility identically (same-physical = barrier, cross-physical =
    // semaphore), with no WAR falling between the two.
    void GenerateBarriers(const uint8_t physicalOfLogical[kQueueCount]);

    // Logical == physical (each logical queue on its own physical queue). The
    // production default is RGFrame's collapsed map; identity is the map for
    // core tests pinning cross-queue semantics.
    static constexpr uint8_t kIdentityQueueMap[kQueueCount] = {0, 1, 2};

    const std::vector<RGBarrier>& Barriers() const { return m_Barriers; }
    const std::vector<RGBarrierBatch>& BarrierBatches() const { return m_BarrierBatches; }
    size_t BarrierCount() const { return m_Barriers.size(); }

    // Final image layout of a resource after the frame (after GenerateBarriers or ReuseCompiledPlan),
    // written back to the cross-frame pool. Debug-asserts that an imported resource ends the frame with
    // one layout in every subresource (a name-keyed pool keeps one state).
    RGImageLayout FinalLayout(RGResourceId r) const;

    // ── Submission plan / cross-queue sync ──────────────────────────────────
    // Binds this frame's signal values, wait values and cross-frame accesses to the planned submissions,
    // after PlanSubmissions when ReuseCompiledPlan did not restore them. physicalQueueOfLogical maps
    // RGQueue to the device's queues; aliased queues (MoltenVK) collapse into one submission.
    void BuildSubmissionPlan(const uint8_t physicalQueueOfLogical[3]);
    // The part of the submission plan that only the declared graph decides: the
    // partition, the barrier placement, the submissions each submission waits
    // for, and the accesses to imported resources. Requires GenerateBarriers.
    void PlanSubmissions(const uint8_t physicalQueueOfLogical[kQueueCount]);
    void BuildSubmissionPlan()
    {
        static constexpr uint8_t kIdentity[3] = {0, 1, 2};
        BuildSubmissionPlan(kIdentity);
    }
    const std::vector<RGSubmission>& Submissions() const { return m_Submissions; }
    // Derived placement, parallel to Barriers(): the submission index (into
    // Submissions()) at whose TAIL a barrier records, or kInvalidId for the
    // barriers that record in schedule position (their pass's own batch, or
    // the submission-front hoist when FirstTouch). Two classes carry a
    // placement — export/normalize sentinels, which no pass owns, and
    // cross-physical layout transitions relocated onto their producing queue.
    // Filled by BuildSubmissionPlan (the placement rules are documented
    // there); the recording layer emits each barrier exactly where this says.
    const std::vector<uint32_t>& BarrierSubmissions() const { return m_BarrierSub; }

    // ── Introspection (tests and debug port) ───────────────────────────────────
    size_t PassCount() const { return m_Passes.size(); }
    size_t ResourceCount() const { return m_Resources.size(); }
    // Count only imports, including their export transitions, on a diagnostic request.
    size_t PlannedImportAccessCount() const;
    bool IsCulled(RGPassId p) const { return m_Passes[p].Culled; }
    RGCullReason CullReason(RGPassId p) const { return m_Passes[p].CullReason; }
    bool IsResourceNeeded(RGResourceId r) const { return m_ResourceNeeded[r]; }
    bool IsExternal(RGResourceId r) const { return m_ResourceExternal[r] != 0; }
    // True for cross-frame pool imports (MarkImported): the "persistent" class.
    bool IsImported(RGResourceId r) const { return m_ResourceImported[r] != 0; }
    // The layout the importer claimed for r (MarkImported); Undefined for a resource the graph creates.
    RGImageLayout ImportLayout(RGResourceId r) const { return m_ResourceInitLayout[r]; }
    // r's contractual final layout (SetExportLayout); Undefined when r has none.
    RGImageLayout ExportLayout(RGResourceId r) const { return m_ResourceExportLayout[r]; }
    // True when any LIVE pass accesses r. This is the REALIZATION gate: a live
    // pass's depth attachment must exist even if nothing downstream reads it
    // (needed = reaches a sink, drives culling; used = must be allocated).
    bool IsResourceUsed(RGResourceId r) const { return m_ResourceUsedByLive[r]; }
    size_t LivePassCount() const { return m_LivePassCount; }
    size_t CulledPassCount() const { return m_Passes.size() - m_LivePassCount; }
    // Debug-lint support (linear scan): did the pass declare ANY read on r?
    bool HasReadAccess(RGPassId p, RGResourceId r) const
    {
        for (const RGAccessRecord& a : m_Accesses)
            if (a.Pass == p && a.Resource == r && !IsWrite(a.Access))
                return true;
        return false;
    }
    bool HasWriteAccess(RGPassId p, RGResourceId r) const
    {
        for (const RGAccessRecord& a : m_Accesses)
            if (a.Pass == p && a.Resource == r && IsWrite(a.Access))
                return true;
        return false;
    }
    // Flat declared-access records (each carries its owning Pass). Valid after
    // declaration; drives the per-pass read/write listing in the inspector.
    const std::vector<RGAccessRecord>& Accesses() const { return m_Accesses; }
    const char* PassName(RGPassId p) const { return m_Passes[p].Desc.Name; }
    const char* ResourceName(RGResourceId r) const { return m_Resources[r].Name; } // arena-copied
    const RGResourceDesc& ResourceDesc(RGResourceId r) const { return m_Resources[r]; }
    // The declared queue. PassExecutionQueue is the logical queue after PlaceQueues, which the barrier layer reads;
    // the physical queue of the pass's submission runs it.
    RGQueue PassQueue(RGPassId p) const { return m_Passes[p].Desc.Queue; }
    RGQueue PassExecutionQueue(RGPassId p) const { return m_Passes[p].ExecutionQueue; }
    // True when the pass asked for the compute queue (RequestAsyncCompute).
    bool PassRequestsAsyncCompute(RGPassId p) const { return m_Passes[p].RequestsAsyncCompute; }
    // The index into Submissions() of the submission that records p (BuildSubmissionPlan); kInvalidId before it.
    uint32_t PassSubmission(RGPassId p) const { return m_Passes[p].Submission; }
    // The index into Submissions() of the submission that signals `wait`; kInvalidId when an earlier frame signals it.
    uint32_t WaitedSubmission(const RGSemaphoreWait& wait) const;
    int32_t PassPhase(RGPassId p) const { return m_Passes[p].Desc.Phase; }

    Memory::Arena& Arena() { return m_Arena; }
    // Copy a caller string into the frame arena. The copy lives until the next BeginFrame,
    // so a name that the caller builds on the stack can be read later in the frame.
    const char* CopyName(const char* name);

  private:
    struct RGPassRec
    {
        RGPassDesc Desc{};
        bool PreventCull = false;
        bool RequestsAsyncCompute = false;
        bool Culled = false;
        RGCullReason CullReason = RGCullReason::NotCulled;
        RGQueue ExecutionQueue = RGQueue::Graphics; // set by Schedule and PlaceQueues
        bool EndsSubmission = false;                 // the plan ends a submission after it
        uint32_t Submission = kInvalidId;            // set by BuildSubmissionPlan
    };

    // What one pass does to one resource, merged over the pass's accesses to it (Compile scratch).
    struct RGPassTouch
    {
        RGPassId Pass = kInvalidId;
        bool Reads = false;
        bool Writes = false;
        bool WritesEveryPixel = false;
    };
    void CollectLiveWriters();

    // Per-frame declarations (cleared in BeginFrame, capacity retained).
    std::vector<RGResourceDesc> m_Resources;
    std::vector<uint8_t> m_ResourceExternal;       // parallel to m_Resources
    std::vector<uint8_t> m_ResourceImported;       // parallel; 1 if imported with a known layout
    std::vector<RGImageLayout> m_ResourceInitLayout; // parallel; layout for imported resources
    std::vector<RGImageLayout> m_ResourceExportLayout; // parallel; Undefined = no export contract
    std::vector<uint64_t> m_ResourceCrossFramePhysical; // parallel; 0 = not ordered across frames
    std::vector<RGPassRec> m_Passes;
    std::vector<RGAccessRecord> m_Accesses;
    std::vector<std::pair<RGPassId, RGPassId>> m_OrderingEdges; // {before, after}
    // A hash of every declaration call of this frame, in call order. It selects the kept plan to
    // compare; it is never the proof of equality (DeclarationEquals).
    uint64_t m_DeclarationKey = 0;

    // Kept compiled plans (RGCompiledPlan.cpp): kKeptPlanCount entries, made at construction.
    std::vector<RGCompiledPlan> m_Plans;
    size_t m_RetainedPlanBytes = 0;
    uint64_t m_PlanUseClock = 0;            // stamps a plan at each keep and reuse (least recently used out)
    uint32_t m_MatchedPlan = kInvalidId;    // the kept plan that this frame's declaration matched
    bool m_SubmissionsPlanned = false;      // PlanSubmissions or ReuseCompiledPlan ran since Compile
    bool DeclarationEquals(const RGCompiledPlan& plan, const uint8_t physicalOfLogical[kQueueCount]) const;
    void CaptureCompiledPlan(RGCompiledPlan& plan, const uint8_t physicalOfLogical[kQueueCount]) const;
    void RestoreCompiledPlan(const RGCompiledPlan& plan);

    // Compile scratch / outputs (sized per frame, capacity retained).
    std::vector<uint8_t> m_ResourceNeeded;     // parallel to m_Resources (cull semantics)
    std::vector<uint8_t> m_ResourceUsedByLive; // parallel (realization gate)
    size_t m_LivePassCount = 0;

    // Schedule outputs (per pass id; culled passes excluded from m_ScheduledOrder).
    std::vector<RGPassId> m_ScheduledOrder;
    std::vector<uint32_t> m_Level;        // longest-path dependency level
    std::vector<uint32_t> m_WorkingSetId; // interned attachment-set id; kInvalidId = neutral
    uint32_t m_WorkingSetTransitions = 0;
    // Hazard-edge successors per pass (PassSuccessors), flat: pass p owns
    // m_Successors[m_SuccessorOffsets[p], m_SuccessorOffsets[p + 1]).
    std::vector<uint32_t> m_SuccessorOffsets;
    std::vector<RGPassId> m_Successors;

    // Cross-queue relocation accounting; both reset at the top of every
    // PlanSubmissions. See CrossQueueTransitionsConsidered().
    uint32_t m_CrossQueueConsidered = 0;
    uint32_t m_CrossQueueDeclined = 0;

    // Barrier outputs.
    std::vector<RGBarrier> m_Barriers;
    std::vector<RGBarrierBatch> m_BarrierBatches;
    std::vector<RGImageLayout> m_FinalLayouts; // per resource (FinalLayout)

    // Per-subresource sync state (one cell per (mip, layer); buffers = 1 cell).
    // WriteStage/WriteAccess = the producer scope (last write or last layout
    // transition); ReadStages/ReadAccesses = reader scopes ALREADY synchronized
    // since that producer (accumulated — a reader at an uncovered stage gets an
    // expansion barrier from the producer; a later write WAR-waits on the union).
    // Queue = queue of the last PRODUCER — a write OR a read-layout transition,
    // both of which rewrite WriteStage/Layout and so must own the cell so a later
    // barrier computes the cross-queue edge correctly (RGBarriers.cpp:~350). PURE
    // reads still never take ownership (a cross-queue read needs a semaphore, not
    // an ownership transfer — RGBarriers.cpp:~374). Members so capacity is
    // retained frame-to-frame and final states can be exported.
    struct RGCellState
    {
        uint32_t WriteStage;
        uint32_t WriteAccess;
        // Reader scopes already synchronized against the producer, PER QUEUE.
        // Coverage must be queue-local: a reader on queue Q is only covered by
        // scopes synchronized on Q — a graphics reader's "compute stage" bit says
        // nothing about the compute queue's timeline (queue-blind accumulation
        // let W(C)→R1(G)→R2(C) skip R2's barrier entirely).
        uint32_t ReadStages[kQueueCount];
        uint32_t ReadAccesses[kQueueCount];
        RGImageLayout Layout;
        uint8_t Queue;
        bool Init;
        // Imported resources AND freshly-created pooled resources carry an
        // unknown prior producer (last frame's contents / a recycled physical a
        // prior in-flight frame still touches): the FIRST touch this frame must
        // emit an execution dependency (BottomOfPipe src) even when nothing else
        // requires a barrier. Cleared by the first emitted barrier on the cell.
        bool PendingImportSync;
    };
    std::vector<RGCellState> m_Cells;
    std::vector<uint32_t> m_CellOff;  // per-resource offset into m_Cells (+1 sentinel)
    std::vector<uint32_t> m_CellMips; // per-resource mip count (1 for buffers)

    // Pass -> access CSR index, shared by barrier gen + submission planning.
    std::vector<uint32_t> m_PassAccOff;
    std::vector<uint32_t> m_PassAccIdx;
    bool m_PassAccValid = false;
    void EnsurePassAccessIndex();

    // The stage, access and layout of a recorded access, the layout as the barrier layer sets it.
    RGAccessInfo AccessInfo(const RGAccessRecord& access, RGQueue declaredQueue) const;

    // PlaceQueues: adds to Schedule's closure, in scheduled order, an edge into each texture read that
    // changes the layout after other reads since the last write, and from it into the reads after it.
    void AddLayoutTransitionReach();
    // `source` and every pass that reaches it now reach `target` and all that `target` reaches.
    void LinkReach(RGPassId source, RGPassId target);
    // True when `to` depends on `from` in the closure that m_ScratchReach holds.
    bool Feeds(RGPassId from, RGPassId to) const;

    // Per-queue timeline counters. Deliberately NOT reset per frame: frames
    // overlap in flight, so per-frame values would collide with frame N-1's
    // still-pending signals.
    uint64_t m_QueueTimelineNext[kQueueCount] = {0, 0, 0};
    // Earlier frames can still use the same physical on a different queue.
    RGCrossFrameAccesses m_CrossFrameAccesses;
    // Sets this frame's signal values, wait values and cross-frame accesses on the planned
    // submissions. Reads the physicals (SetCrossFramePhysical) and the completed timeline values.
    void BindSubmissionValues();

    // Submission plan (per frame).
    std::vector<RGSubmission> m_Submissions;
    std::vector<uint32_t> m_BarrierSub; // see BarrierSubmissions()
    std::vector<Detail::SubmissionWaitSources> m_SubmissionWaits; // parallel to m_Submissions
    std::vector<Detail::PlannedAccess> m_PlannedAccesses;           // in plan order

    // ── Frame scratch (members so capacity persists; cleared, never freed) ──
    // Inner vectors of vector<vector> members are cleared individually — an
    // outer clear() would free them. Outer sizes grow only.
    // Compile:
    std::vector<uint8_t> m_ScratchPassNeeded;
    std::vector<RGPassId> m_ScratchWorklist;
    std::vector<std::vector<RGPassId>> m_ScratchWritersOf;
    std::vector<std::vector<RGResourceId>> m_ScratchReadsOf;
    std::vector<uint8_t> m_ScratchResHasReader;
    std::vector<std::vector<RGPassTouch>> m_ScratchTouchesOf;
    std::vector<uint8_t> m_ScratchPassOverwritten;
    // Schedule:
    std::vector<std::vector<RGResourceId>> m_ScratchAttSet;
    std::vector<std::vector<RGPassId>> m_ScratchSucc;
    std::vector<uint32_t> m_ScratchIndeg;
    std::vector<uint32_t> m_ScratchIndegWork;
    std::vector<RGPassId> m_ScratchLastWriter;
    std::vector<std::vector<RGPassId>> m_ScratchReadersSince;
    std::vector<RGPassId> m_ScratchTopo;
    std::vector<uint64_t> m_ScratchReach; // PlaceQueues adds layout-change edges, then reads it
    std::vector<RGPassId> m_ScratchNextGraphics;
    std::vector<RGImageLayout> m_ScratchLayoutOf;
    std::vector<RGPassId> m_ScratchLayoutProducer;
    DisjointSets m_ScratchComponents;
    std::vector<uint32_t> m_ScratchClusterOf;
    std::vector<uint64_t> m_ScratchUnionReach;
    std::vector<uint64_t> m_ScratchGroupMask;
    std::vector<RGPassId> m_ScratchClusterCur;
    std::vector<uint32_t> m_ScratchReady;
    std::vector<std::vector<RGResourceId>> m_ScratchSets;     // interned working sets (logical count local)
    std::vector<std::vector<RGPassId>> m_ScratchWsMembers;    // per-set member lists
    std::vector<std::vector<RGPassId>> m_ScratchClusters;     // cluster member lists (logical count local)
    std::vector<std::vector<uint32_t>> m_ScratchCSucc;        // contracted cluster DAG edges
    std::vector<std::pair<int32_t, uint32_t>> m_ScratchCompRank; // per-component (phase, rank)
    std::vector<uint32_t> m_ScratchCIndeg;                       // cluster-DAG in-degrees
    std::vector<Detail::ClusterKey> m_ScratchCKey;               // cluster emission keys
    // Barriers (flat CSR scratch — see RGBarriers.cpp):
    std::vector<Detail::CombinedAccess> m_ScratchCombos;
    std::vector<Detail::BarrierGroup> m_ScratchGroups;
    std::vector<uint8_t> m_ScratchGroupNeedy;                 // flat per-group needy masks
    std::vector<std::pair<uint32_t, uint32_t>> m_ScratchRuns; // (startMip, mipCount), CSR by layer
    std::vector<uint32_t> m_ScratchRunOff;                    // per-layer offsets (+1 sentinel)
    // Submission:
    std::vector<uint32_t> m_ScratchSubOfSched;
    std::vector<uint32_t> m_ScratchSubOfPass;
    std::vector<uint32_t> m_ScratchLastPlannedAccess; // last plan record per resource
    std::vector<uint32_t> m_ScratchSubLastWriter;
    // Parallel to m_ScratchSubLastWriter: the submission of the most-recent read
    // that transitioned a resource's layout (a producer in the barrier layer that
    // is NOT a write). A later cross-physical-queue accessor waits on it so it
    // cannot observe the layout mid-transition (Finding A).
    std::vector<uint32_t> m_ScratchSubLastLayoutProducer;
    // Pass -> its barrier batch index (kInvalidId if none), so the submission plan
    // can consult the already-generated barrier IR to classify read-transitions.
    std::vector<uint32_t> m_ScratchPassBatchOf;
    std::vector<std::vector<uint32_t>> m_SubReadersSince; // capacity retained
    std::vector<uint64_t> m_ScratchWaitValues; // kQueueCount per submission (BindSubmissionValues)

    Memory::Arena m_Arena;
};

} // namespace GameEngine::Rendering::RenderGraph
