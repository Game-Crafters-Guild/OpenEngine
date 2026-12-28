// WorldDrawBuilder: per-view batch-key derivation for the GPU-driven draw path.

#pragma once

#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/FalseSharing.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <thread>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{
namespace Rendering
{
class MeshPoolGroupPlan;
}
namespace Engine::Renderer
{
class KeyedWorldSubmissions;
class Material;

// Engine-level helper that consumes WorldSubmissionRecord batches from
// extraction systems and derives per-view sets of unique (Material*, mesh,
// materialIndex, meshIndex) batch keys for the GPU-driven indirect-draw
// path. The bucketer dispatch scheduler reads the keys to schedule one
// compute pass per (view, batch); the world color / depth-pass execute
// lambdas iterate the same keys and issue one DrawIndexedIndirectCount per
// batch, consuming the bucketer-written indirection slot for the per-batch
// firstInstance->GPUScene-index mapping.
//
// The views persist across frames. A frame whose submits are all record sets
// (KeyedWorldSubmissions) that follow the revisions of the last build patches the
// views by the records the sets erased and appended: the work follows the change,
// and a frame with no change does none.
//
// Ownership and lifetime are managed by RenderServices; this type is
// exposed so systems can reason about behavior in tests and advanced
// integrations.
class WorldDrawBuilder
{
  public:
    // `jobSystem` is the pool whose workers submit: one submission buffer per
    // worker plus one for callers off its workers (the render thread). Null
    // when every submit comes from a single thread (hosts without a pool).
    explicit WorldDrawBuilder(const JobSystem::WorkStealingThreadPool* jobSystem);

    // Called once per frame on the render thread before any submissions.
    void BeginFrame();

    // Submit a batch of records that belong to no record set; the next
    // BuildBatchKeys derives every view again. Each worker of the construction pool
    // appends to its own buffer. Off the pool, only the constructing thread may
    // submit. Call MergeSubmissions() on the render thread after all submissions are done.
    void Submit(std::span<const WorldSubmissionRecord> records);

    // Submit the records of `set` and publish its edits (KeyedWorldSubmissions::Publish).
    // The builder reads the set in this frame's BuildBatchKeys or merge: the set must
    // stay alive and unedited until then. The thread rule of the record submit holds.
    void Submit(KeyedWorldSubmissions& set);

    // Merge per-thread submission buffers into the per-view map, in worker-id
    // order with the off-pool buffer last. Must be called on the render thread
    // after all parallel submissions are done and before BuildBatchKeys.
    void MergeSubmissions();

    // Derive per-view batch-key sets from the merged submissions. Calls
    // MergeSubmissions() internally. The mesh registry is required so
    // submissions whose mesh entry isn't resident yet (async upload race)
    // are filtered out before the unique sort. `materialColorClass` (indexed
    // by materialIndex) is the P2 color-class map: when non-empty, keys are
    // grouped/deduped on (colorClassId, meshIndex) so same-PSO opaque
    // materials share one batch; an empty span keeps the (materialIndex,
    // meshIndex) key identity (colorClassId == materialIndex), today's path.
    // Returns the number of views whose keys were derived whole this call — the
    // A2 STEP-0 sort-bracket view count.
    //
    // Patches the last build and returns 0 while the submits are record sets that
    // follow the revisions of the last build, and the mesh content revision, the
    // generation (it guards the material pointers) and the key inputs of each
    // material read stay the same. Call order in a frame: BeginFrame, the submits,
    // one BuildBatchKeys; a repeat with no new submit keeps the views.
    uint32_t BuildBatchKeys(const Rendering::MeshGPURegistry& meshRegistry,
                            std::span<const uint32_t> materialColorClass,
                            uint64_t drawnStateGeneration); // MaterialSystem::DrawnStateGeneration

    // Build batch keys for a single view without touching other views. Used
    // by editor-driven one-shot views (e.g. thumbnail renders) so a late
    // thumbnail submission doesn't clobber Scene/Game view state mid-frame.
    void BuildBatchKeysForView(Rendering::ViewId viewId,
                               const Rendering::MeshGPURegistry& meshRegistry,
                               std::span<const uint32_t> materialColorClass = {});

    // Unique (material, mesh, materialIndex, meshIndex) keys per view. The
    // bucketer dispatch scheduler and the world/depth-pass execute lambdas
    // both consume this set — one bucketer dispatch + one indirect draw per
    // entry. The (materialIndex, meshIndex) pair is the streamKey identity;
    // the (Material*, MeshGPUHandle) pair gives the execute lambdas the
    // resources they need to bind without an extra registry lookup.
    struct BatchKey
    {
        const Material* material;
        Rendering::MeshGPUHandle mesh;
        uint32_t materialIndex;
        uint32_t meshIndex;
        // P2 color-class id (== materialIndex when the merge is off). The color
        // pass + main-view depth prepass look up their draw range by this;
        // shadow cascades substitute a shared-depth sentinel for eligible
        // casters and keep this id for the rest. ResolveDrawStreamLookupKey
        // owns that derivation — never key a range lookup off these fields
        // directly.
        uint32_t colorClassId;
    };
    std::span<const BatchKey> GetBatchKeys(Rendering::ViewId viewId) const;

    // The pass classes of the keys. Each class is a subset of GetBatchKeys in the same order, set by the material
    // of the group's representative and, for the caster classes, by the cast-shadows bit of any record of the
    // group. The keys of one color class fall in the same classes, apart from the caster bit.
    enum class KeySpan : uint8_t
    {
        OpaqueColor,         // no transmission, not an order-dependent blend: the opaque color pass
        Transmissive,        // transmission, not an order-dependent blend: the transmissive color pass
        OrderDependentBlend, // IsOrderDependentBlendMaterial: the sorted transparent pass peels these
        OccluderDepth,       // not Blend, no transmission, a prepass head with no fragment stage
        FragmentDepth,       // not Blend, no transmission, a prepass head with a fragment stage
                             // (PrepassHeadRunsFragmentStage: a Mask cutoff or the relief's depth)
        CasterDepth,         // not Blend, no transmission, a shadow caster in the group, a cascade head with no
                             // fragment stage: the shadow passes
        CasterFragmentDepth, // as CasterDepth, a cascade head with a fragment stage (CasterHeadRunsFragmentStage):
                             // the shadow passes draw these after their other heads
        TintCaster,         // not Blend, transmission, a shadow caster in the group: the glass tint cascades
        Deforming,           // the deforming-motion lane (MaterialDeformationClassify.h); the mover lane
                             // excludes exactly these keys
        Count
    };
    // The keys of one pass class of the view. Kept with the keys, so they carry the same staleness; empty for a
    // view with no key of the class, so a pass with nothing to draw pays one branch.
    std::span<const BatchKey> GetBatchKeys(Rendering::ViewId viewId, KeySpan span) const;
    // The revision of one pass class of the view: it moves when a build or a patch changes the span's keys and stays
    // while they are equal. 0 names an empty span (a view that the last build did not hold, or a span with no keys
    // since its view came), so a result kept from the span stays valid while the revision is equal.
    uint64_t GetSpanRevision(Rendering::ViewId viewId, KeySpan span) const;

    // True when this view has at least one submission with the cast-shadows
    // bit, drawable or not. Kept with the batch keys, so the shadow gates that
    // ask it several times per view per frame read one count.
    bool HasShadowCastingSubmissions(Rendering::ViewId viewId) const;

    // True when the view has a key of the TintCaster span: glass that is not Blend, in a group with a shadow
    // caster. The tint cascade draws nothing else, as the shadow cull drops non-casters (InstanceInPass in
    // frustum_culling.comp and hzb_culling.comp). A view with no such key declares no tint pass.
    bool HasTransmissiveCasterSubmissions(Rendering::ViewId viewId) const;

    // True when this view has at least one submission whose material moves its
    // own vertices, and the shadow-casting subset of the same question. Such a
    // surface is displaced in the vertex stage from the shared animation clock,
    // so its rasterized depth differs from last frame's while every instance
    // record stays byte-identical — the depth-derived caches have no other
    // signal for it. Kept with the batch keys, the one place every producer's
    // records meet, so it costs one branch for each record that enters or leaves.
    bool HasAnimatedVertexModifierSubmissions(Rendering::ViewId viewId) const;
    bool HasAnimatedVertexModifierCasterSubmissions(Rendering::ViewId viewId) const;
    // The GPUScene instance index of every shadow-casting submission of the view
    // whose material moves its own vertices, drawable or not, in no set order. The
    // span is valid until the next BeginFrame or key derivation.
    std::span<const uint32_t> GetDeformingCasterInstances(Rendering::ViewId viewId) const;
    // A hash of the set of GetDeformingCasterInstances, the same in any order: it
    // changes when a deforming caster joins or leaves the view.
    uint64_t GetDeformingCasterSetHash(Rendering::ViewId viewId) const;

    static constexpr size_t kMaxTintCandidates = 64;
    /// Sorted slot hints after BuildBatchKeys. Slots can repeat. Use the scatter table
    /// to prove coverage before excluding a material. Valid until the next view mutation.
    std::span<const uint32_t> GetTintCandidates(Rendering::ViewId viewId) const;

    // Per-instance merged submissions for a view (pre-dedup, unlike GetBatchKeys).
    // The sorted transparent path (T2) needs per-instance identity — the GPUScene
    // instanceIndex on each record — which the deduped batch keys discard, so it
    // reads this list, filters to Blend materials, and sorts by view distance.
    // A record with no material and no flags is an erased slot: it draws nothing
    // and casts nothing. The live records of one set keep the order of that set; the
    // order between the records of two sets is not defined. A reader that orders
    // records breaks a tie by a key of the record, never by its place in this list.
    // Empty span for a view with no submissions.
    std::span<const WorldSubmissionRecord> GetSubmissions(Rendering::ViewId viewId) const;
    // The records of GetSubmissions whose material is an order-dependent blend (IsOrderDependentBlendMaterial),
    // drawable or not, in no set order: the sorted transparent pass reads these alone. Kept with the keys.
    std::span<const WorldSubmissionRecord> GetOrderDependentBlendSubmissions(Rendering::ViewId viewId) const;

    // Clear submissions + batch keys for a single view. This is useful for
    // editor-driven one-shot views (e.g. thumbnail renders) so the view
    // doesn't keep re-rendering stale state across frames.
    void ClearView(Rendering::ViewId viewId);

    // Optional: clear all internal state without starting a new frame.
    void Clear();

    // The work of the builds so far, for the debug port and tests. A frame that
    // patches its views adds the records its sets erased and appended; a still
    // frame adds nothing.
    struct WorkCounts
    {
        uint64_t RecordsVisited = 0; // records that a derivation or a patch read
        uint64_t KeysEdited = 0;     // keys a derivation made, or groups whose final keys a patch changed
        uint64_t FullBuilds = 0;     // builds that derived every view whole
    };
    const WorkCounts& GetWorkCounts() const { return m_WorkCounts; }

  private:
    // One (materialIndex, meshIndex) pair of a view and the drawable records that name it.
    struct Member
    {
        BatchKey Key;
        uint32_t Count = 0;
        uint32_t CasterCount = 0; // the records with the cast-shadows bit
    };
    static constexpr size_t kKeySpanCount = static_cast<size_t>(KeySpan::Count);
    // A group whose members a patch changed.
    struct PatchedGroup
    {
        Rendering::ViewId View;
        BatchKey Group;
    };

    // One view's records and everything derived from them.
    friend struct ForwardDrawGroups;
    struct ViewBatchState
    {
        // Live records and erased slots. The records of one set keep their order; the
        // order between two sets is not defined (GetSubmissions).
        std::vector<WorldSubmissionRecord> Submissions;
        uint32_t ErasedSlots = 0;
        // The erase index: per instance index the position of its first record
        // here, and per position the next record of the same instance. Built at
        // the first patch that erases after a derivation or a compaction.
        std::vector<uint32_t> FirstRecordOfInstance;
        std::vector<uint32_t> NextRecordOfInstance;
        bool HasEraseIndex = false;
        // Sorted by (colorClassId, meshIndex, materialIndex). The first member of
        // each (colorClassId, meshIndex) group is its key in Keys.
        std::vector<Member> Members;
        std::vector<BatchKey> Keys;
        // The subsets of Keys by pass class, each in the order of Keys. A derivation compares each span with the
        // span it replaces, so Reset and ResetDerived keep them.
        std::array<std::vector<BatchKey>, kKeySpanCount> Spans;
        // GetSpanRevision, one for each span.
        std::array<uint64_t, kKeySpanCount> SpanRevisions{};
        // First draw in each opaque color range.
        // A key edit, a new group-map walk or a material content change invalidates the list.
        std::vector<BatchKey> OpaqueDraws;
        const Rendering::MeshPoolGroupPlan* DrawGroups = nullptr;
        uint64_t GroupWalk = 0;
        uint64_t MaterialEpoch = 0;
        // GetOrderDependentBlendSubmissions.
        std::vector<WorldSubmissionRecord> OrderDependentBlendRecords;
        // GetDeformingCasterInstances.
        std::vector<uint32_t> DeformingCasterInstances;
        uint64_t DeformingCasterSetHash = 0;
        std::array<uint32_t, kMaxTintCandidates> TintCandidates{};
        size_t TintCandidateCount = 0; // above capacity disables the hint until the next derivation
        uint32_t ShadowCasterCount = 0;
        uint32_t AnimatedVertexModifierCount = 0;

        // Empties the state but the spans, and keeps the vector capacity.
        void Reset();
        // Empties everything derived from the records but the spans, and keeps the records.
        void ResetDerived();
        // Grows the capacity of the records and the erase index when too few slots are free
        // for the appends of later patches (kFreeSlotDivisor, WorldDrawBuilder.cpp).
        void KeepFreeSlots();
        size_t LiveRecordCount() const { return Submissions.size() - ErasedSlots; }
    };

    // The inputs of the last build. A patch follows it while they compare equal.
    struct BuildInputs
    {
        std::vector<uint64_t> SetRevisions; // sorted
        uint64_t MeshRowRevision = 0;
        uint64_t DrawnStateGeneration = 0;
        // False when a Submit named no set, a merge ran after the build, a view was cleared,
        // or a frame ran no build.
        bool Certified = false;
    };

    // The key inputs one material gave the last full build.
    struct MaterialKeyState
    {
        const Material* Source = nullptr;
        uint32_t MaterialIndex = 0;
        uint32_t ColorClassId = 0;
        uint32_t Predicates = 0; // bits of MaterialKeyPredicates (WorldDrawBuilder.cpp)
    };

    // One submit of a frame: a set, or a run of records of the buffer when Set is null.
    struct SubmitEntry
    {
        KeyedWorldSubmissions* Set = nullptr;
        uint32_t RecordBegin = 0;
        uint32_t RecordEnd = 0;
    };

    // The inputs that a derivation and a patch read beside the records.
    struct KeyInputs
    {
        const Rendering::MeshGPURegistry& MeshRegistry;
        std::span<const uint32_t> MaterialColorClass;
        // True when the material key states take each material read.
        bool NoteMaterials;
    };

    // Derive the members, keys and counts of a view whole from its records.
    void DeriveView(ViewBatchState& view, const KeyInputs& inputs);
    // Counts one record that enters (`sign` 1) or leaves (`sign` -1) a view. True with its
    // `key` when the record draws: a material with a valid pipeline and a resident mesh.
    bool CountRecord(ViewBatchState& view, const WorldSubmissionRecord& record, const KeyInputs& inputs,
                     int32_t sign, BatchKey& key);
    // AddMember and RemoveMember note the group of a changed member in m_PatchedGroups. PatchViews places it.
    void AddMember(Rendering::ViewId viewId, ViewBatchState& view, const BatchKey& key, bool castsShadows);
    // False when the view holds no record of the key.
    bool RemoveMember(Rendering::ViewId viewId, ViewBatchState& view, const BatchKey& key, bool castsShadows);
    // Puts the representative of the group of `group` in Keys and in the spans of its classes, or takes the
    // group out of Keys when it has no member, and out of each span whose class it is not in.
    void PlaceGroup(ViewBatchState& view, const BatchKey& group);
    // Gives the span `span` of `view` a new revision.
    void MoveSpanRevision(ViewBatchState& view, size_t span) { view.SpanRevisions[span] = ++m_LastSpanRevision; }

    // Applies the published edits of every set of this frame, then places each changed group once against the
    // keys before the patch. False when an erased record was not held.
    bool PatchViews(const Rendering::MeshGPURegistry& meshRegistry, std::span<const uint32_t> materialColorClass);
    bool AppendedMaterialsAreIndexed() const;
    void AppendRecord(ViewBatchState& view, const WorldSubmissionRecord& record, const KeyInputs& inputs);
    // False when the view holds no such record.
    bool EraseRecord(ViewBatchState& view, const WorldSubmissionRecord& record, const KeyInputs& inputs);
    void BuildEraseIndex(ViewBatchState& view);
    void CompactSubmissions(ViewBatchState& view);
    void DropEmptyViews();

    // Fills m_FrameInputs and m_FrameBases, reusing their capacity.
    void CaptureInputs(const Rendering::MeshGPURegistry& meshRegistry, uint64_t drawnStateGeneration);
    bool MaterialsGiveSameKeyInputs(std::span<const uint32_t> materialColorClass) const;
    void NoteMaterial(const Material& material, std::span<const uint32_t> materialColorClass);
    void ForgetMaterials();
    // Marks every submit as merged without merging it.
    void DropUnmergedSubmissions();
    // Brings the parked views back to m_Views.
    void UnparkViews();

#if GE_DEBUG_INSTRUMENTATION
    // Derives every view whole from the records of this frame's sets and asserts that the
    // patched views hold the same records (in any order), keys and counts. Logs the first
    // difference as an error, and each check that passes with its number at Debug level.
    void CheckPatchedViews(const Rendering::MeshGPURegistry& meshRegistry,
                           std::span<const uint32_t> materialColorClass);
    // False, with a log line that names the key or the record, when the views differ.
    bool PatchedViewMatches(Rendering::ViewId viewId, const ViewBatchState& patched, ViewBatchState& derived);
    FlatMap<Rendering::ViewId, ViewBatchState> m_CheckViews;
    // The live records of one patched view, sorted for the comparison.
    std::vector<WorldSubmissionRecord> m_CheckRecords;
    // The order-dependent blend records of one patched view, sorted for the comparison.
    std::vector<WorldSubmissionRecord> m_CheckBlendRecords;
    uint64_t m_PatchChecksPassed = 0;
    uint32_t m_PatchedBuildsSinceCheck = 0;
#endif

    // --- Per-thread submission buffers (thread-safe Submit) ---

    struct ThreadSubmissionBuffer
    {
        std::vector<WorldSubmissionRecord> records;
        // The submits of this frame, in submit order.
        std::vector<SubmitEntry> entries;
        uint32 drained = 0; // entries.size() at the time of last MergeSubmissions drain
    };
    // The buffer of the calling thread.
    ThreadSubmissionBuffer& CallerBuffer();

    // Null when the builder serves no pool; every submit then lands in the
    // off-pool buffer.
    const JobSystem::WorkStealingThreadPool* m_JobSystem;
    // The pool's worker count, which is also the index of the off-pool buffer.
    size_t m_OffPoolBufferIndex;
    // Indexed by worker id; the last entry takes every caller off the pool.
    // Sized once at construction and never resized, so a buffer's address is
    // stable while workers append to it.
    std::vector<FalseSharingPadded<ThreadSubmissionBuffer>> m_ThreadBuffers;
    // The one thread off the pool that may submit. Debug builds assert it.
    std::thread::id m_OwnerThreadId;

    // The views readers see. From BeginFrame to the frame's build they hold only
    // what a merge of this frame put there.
    FlatMap<Rendering::ViewId, ViewBatchState> m_Views;
    // The built views while they wait for the frame's build, else an empty spare.
    FlatMap<Rendering::ViewId, ViewBatchState> m_ParkedViews;
    bool m_ViewsParked = false;
    BuildInputs m_LastBuildInputs;
    BuildInputs m_FrameInputs;
    // The base revision of each set submit of this frame, sorted.
    std::vector<uint64_t> m_FrameBases;
    std::vector<MaterialKeyState> m_LastBuildMaterials;
    // The material of each material index in m_LastBuildMaterials.
    std::vector<const Material*> m_MaterialByIndex;
    // True when the build read a material that has no material index, or two materials on one index.
    bool m_ReadUnindexedMaterial = false;
    // True once a merge took a submit this frame.
    bool m_MergedThisFrame = false;
    // True once BuildBatchKeys ran this frame.
    bool m_BuiltThisFrame = false;
    WorkCounts m_WorkCounts;
    // The spans that a derivation replaces, kept for the comparison with the spans it derives.
    std::array<std::vector<BatchKey>, kKeySpanCount> m_ReplacedSpans;
    // The groups that the current patch changed, with repeats. PatchViews places each after the last edit, so a
    // group that the patch takes out and puts back with equal keys moves no span revision.
    std::vector<PatchedGroup> m_PatchedGroups;
    // The last revision that a span took. Revisions count up for the builder's life, so a view that leaves and
    // comes back takes new ones.
    uint64_t m_LastSpanRevision = 0;
};

} // namespace Engine::Renderer
} // namespace GameEngine
