// WorldDrawBuilder.cpp
#include "Engine/Rendering/WorldDrawBuilder.h"

#include "Core/CpuProfiler.h"
#include "ECSModules/Rendering/Systems/KeyedWorldSubmissions.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialDeformationClassify.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Rendering/Core/ThreadingUtils.h"
#include "Types/Fnv1a.h"

#if GE_DEBUG_INSTRUMENTATION
#include "Logger/Logger.h"
#endif

#include <algorithm>
#include <cassert>
#include <functional>
#include <iterator>
#include <thread>

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

namespace
{
using BatchKey = WorldDrawBuilder::BatchKey;

// The material facts the key derivation reads, one bit each.
constexpr uint32_t kPipelineValid = 1u << 0;
constexpr uint32_t kTransmission = 1u << 1;
constexpr uint32_t kDeformsVertices = 1u << 2;
constexpr uint32_t kSupportsDeformationMotion = 1u << 3;
constexpr uint32_t kAlphaBlend = 1u << 4;
constexpr uint32_t kOrderDependentBlend = 1u << 5;
constexpr uint32_t kPrepassFragmentStage = 1u << 6;
constexpr uint32_t kCasterFragmentStage = 1u << 7;

// The end of an erase index chain.
constexpr uint32_t kNoRecord = ~0u;
// The instance index of an erased slot. A record set never holds it: it sizes its tables by the index.
constexpr uint32_t kErasedSlotInstance = ~0u;
// A view compacts its records when erased slots are more than half of them.
constexpr size_t kCompactErasedSlotsRatio = 2;
// A full view compacts before it grows. After a derivation or a compaction, at least
// 1/kFreeSlotDivisor of its slots are free, so two compactions are at least that many
// appends apart, and the view grows only when its live records fill more than the rest.
constexpr size_t kFreeSlotDivisor = 8;
#if GE_DEBUG_INSTRUMENTATION
// Patched builds between two cross-checks against a full derivation (as the extraction feed validator).
constexpr uint32_t kPatchCheckInterval = 256;
#endif

uint32_t MaterialKeyPredicates(const Material& material)
{
    uint32_t predicates = 0;
    if (material.GetGraphicsPipelineId().IsValid())
        predicates |= kPipelineValid;
    if (HasKeyword(material.GetVariantKey().materialKeywords, MaterialKeyword::Transmission))
        predicates |= kTransmission;
    if (MaterialDeformsVertices(material))
        predicates |= kDeformsVertices;
    if (SupportsDeformationMotion(material))
        predicates |= kSupportsDeformationMotion;
    if (material.GetAlphaMode() == MaterialAlphaMode::Blend)
        predicates |= kAlphaBlend;
    if (IsOrderDependentBlendMaterial(material))
        predicates |= kOrderDependentBlend;
    if (PrepassHeadRunsFragmentStage(material))
        predicates |= kPrepassFragmentStage;
    if (CasterHeadRunsFragmentStage(material))
        predicates |= kCasterFragmentStage;
    return predicates;
}

constexpr uint32_t SpanBit(WorldDrawBuilder::KeySpan span)
{
    return 1u << static_cast<uint32_t>(span);
}

// The pass classes of a group from its representative's material and whether a record of the group casts
// shadows. The depth passes draw neither Blend nor glass (FilterDepthPassMaterial); the tint pass draws glass.
uint32_t KeySpansOf(const Material& material, bool groupCastsShadows)
{
    using KeySpan = WorldDrawBuilder::KeySpan;
    const uint32_t predicates = MaterialKeyPredicates(material);
    const bool transmissive = (predicates & kTransmission) != 0u;
    uint32_t spans = 0;
    if ((predicates & kOrderDependentBlend) != 0u)
        spans |= SpanBit(KeySpan::OrderDependentBlend);
    else
        spans |= SpanBit(transmissive ? KeySpan::Transmissive : KeySpan::OpaqueColor);
    if ((predicates & kAlphaBlend) == 0u)
    {
        if (!transmissive)
        {
            spans |= SpanBit((predicates & kPrepassFragmentStage) != 0u ? KeySpan::FragmentDepth
                                                                        : KeySpan::OccluderDepth);
            if (groupCastsShadows)
                spans |= SpanBit((predicates & kCasterFragmentStage) != 0u ? KeySpan::CasterFragmentDepth
                                                                           : KeySpan::CasterDepth);
        }
        else if (groupCastsShadows)
            spans |= SpanBit(KeySpan::TintCaster);
    }
    if ((predicates & kSupportsDeformationMotion) != 0u)
        spans |= SpanBit(KeySpan::Deforming);
    return spans;
}

bool CastsShadows(const WorldSubmissionRecord& record)
{
    return (record.flags & kSubmissionFlagCastShadows) != 0u;
}

// colorClassId == materialIndex when the merge is off (empty map) or the
// material is not merge-eligible (identity entry).
uint32_t ColorClassOf(uint32_t materialIndex, std::span<const uint32_t> materialColorClass)
{
    return materialIndex < materialColorClass.size() ? materialColorClass[materialIndex] : materialIndex;
}

// The key order: (colorClassId, meshIndex) groups, the lowest materialIndex of a group first.
// With the merge off, colorClassId == materialIndex, so this is the (materialIndex, meshIndex) order.
bool MemberBefore(const BatchKey& a, const BatchKey& b)
{
    if (a.colorClassId != b.colorClassId)
        return a.colorClassId < b.colorClassId;
    if (a.meshIndex != b.meshIndex)
        return a.meshIndex < b.meshIndex;
    return a.materialIndex < b.materialIndex;
}

bool GroupBefore(const BatchKey& a, const BatchKey& b)
{
    if (a.colorClassId != b.colorClassId)
        return a.colorClassId < b.colorClassId;
    return a.meshIndex < b.meshIndex;
}

bool SameGroup(const BatchKey& a, const BatchKey& b)
{
    return a.colorClassId == b.colorClassId && a.meshIndex == b.meshIndex;
}

bool SameMember(const BatchKey& a, const BatchKey& b)
{
    return SameGroup(a, b) && a.materialIndex == b.materialIndex;
}

bool SameKey(const BatchKey& a, const BatchKey& b)
{
    return SameMember(a, b) && a.material == b.material && a.mesh == b.mesh;
}

// Puts `key` in the place of the group of `group` in the key-ordered `keys`, or takes that place away (`key`
// null). True when `keys` changed.
bool PlaceGroupKey(std::vector<BatchKey>& keys, const BatchKey& group, const BatchKey* key)
{
    const auto it = std::lower_bound(keys.begin(), keys.end(), group, GroupBefore);
    const bool held = it != keys.end() && SameGroup(*it, group);
    if (!key)
    {
        if (held)
            keys.erase(it);
        return held;
    }
    if (!held)
        keys.insert(it, *key);
    else if (SameKey(*it, *key))
        return false;
    else
        *it = *key;
    return true;
}

bool SameRecord(const WorldSubmissionRecord& a, const WorldSubmissionRecord& b)
{
    return a.viewId == b.viewId && a.meshHandle == b.meshHandle && a.material == b.material &&
           a.instanceIndex == b.instanceIndex && a.renderLayerMask.Bits == b.renderLayerMask.Bits &&
           a.flags == b.flags;
}

// An erased slot has no material and no flags, so every reader of the records skips it.
WorldSubmissionRecord ErasedSlot(ViewId viewId)
{
    WorldSubmissionRecord slot{};
    slot.viewId = viewId;
    slot.instanceIndex = kErasedSlotInstance;
    return slot;
}

bool IsErasedSlot(const WorldSubmissionRecord& record)
{
    return record.instanceIndex == kErasedSlotInstance && !record.material;
}

// A sum of one mixed value per instance: the same set gives the same hash in any
// order, and a repeated index (two submissions of one instance) stays stable.
uint64_t DeformingCasterTerm(uint32_t instance)
{
    return Hashing::SplitMix64(instance);
}

// The view of `viewId` in `views`, looked up again only when the id changes. `insert` adds a
// missing view. An insert moves the other views, so the caller holds one pointer at a time.
template <typename Views>
auto* ViewOf(Views& views, ViewId viewId, ViewId& cachedId, decltype(views.Find(viewId)) cached, bool insert)
{
    if (cached && cachedId == viewId)
        return cached;
    cachedId = viewId;
    return insert ? &views.GetOrInsert(viewId) : views.Find(viewId);
}
} // namespace

void WorldDrawBuilder::ViewBatchState::ResetDerived()
{
    DrawGroups = nullptr;
    Members.clear();
    Keys.clear();
    OrderDependentBlendRecords.clear();
    DeformingCasterInstances.clear();
    TintCandidateCount = 0;
    DeformingCasterSetHash = 0;
    ShadowCasterCount = 0;
    AnimatedVertexModifierCount = 0;
}

void WorldDrawBuilder::ViewBatchState::Reset()
{
    Submissions.clear();
    ErasedSlots = 0;
    NextRecordOfInstance.clear();
    HasEraseIndex = false;
    ResetDerived();
}

void WorldDrawBuilder::ViewBatchState::KeepFreeSlots()
{
    if ((Submissions.capacity() - Submissions.size()) * kFreeSlotDivisor >= Submissions.capacity())
        return;
    Submissions.reserve(Submissions.size() * 2);
    NextRecordOfInstance.reserve(Submissions.capacity());
}

WorldDrawBuilder::WorldDrawBuilder(const JobSystem::WorkStealingThreadPool* jobSystem)
    : m_JobSystem(jobSystem),
      m_OffPoolBufferIndex(jobSystem ? jobSystem->GetWorkerCount() : 0),
      m_ThreadBuffers(m_OffPoolBufferIndex + 1),
      m_OwnerThreadId(std::this_thread::get_id())
{
}

void WorldDrawBuilder::BeginFrame()
{
    // Each submitting thread owns one buffer; buffers on separate lines keep the
    // threads from invalidating each other's records.
    static_assert(alignof(decltype(m_ThreadBuffers)::value_type) == kFalseSharingSeparation);

    for (auto& entry : m_ThreadBuffers)
    {
        ThreadSubmissionBuffer& buffer = entry.Value;
        buffer.records.clear();
        buffer.entries.clear();
        buffer.drained = 0;
    }

    // A frame with no build did not follow its sets, so the next build must derive.
    if (!m_BuiltThisFrame)
        m_LastBuildInputs.Certified = false;
    m_BuiltThisFrame = false;

    // The built views wait for the frame's build: until then a reader sees no view.
    if (!m_ViewsParked)
    {
        std::swap(m_Views, m_ParkedViews);
        m_ViewsParked = true;
    }
    // What is left is the spare, or the merges of a frame that built nothing.
    m_Views.Clear();
    m_MergedThisFrame = false;
}

void WorldDrawBuilder::UnparkViews()
{
    assert(m_ViewsParked && m_Views.Empty() && "only a frame with no merge brings its built views back");
    std::swap(m_Views, m_ParkedViews);
    m_ViewsParked = false;
}

WorldDrawBuilder::ThreadSubmissionBuffer& WorldDrawBuilder::CallerBuffer()
{
    // A worker of the construction pool owns the buffer at its id. Every other
    // thread, a worker of another pool included, uses the off-pool buffer.
    const size_t index = JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(m_JobSystem)
                             ? m_JobSystem->GetCurrentWorkerId()
                             : m_OffPoolBufferIndex;
    assert(index < m_ThreadBuffers.size() && "Submit worker id is outside the construction pool");
    assert((index != m_OffPoolBufferIndex || std::this_thread::get_id() == m_OwnerThreadId)
           && "Submit off the pool must come from the thread that constructed the builder");
    return m_ThreadBuffers[index].Value;
}

void WorldDrawBuilder::Submit(std::span<const WorldSubmissionRecord> records)
{
    if (records.empty())
        return;
    ThreadSubmissionBuffer& buffer = CallerBuffer();
    const uint32_t begin = static_cast<uint32_t>(buffer.records.size());
    buffer.records.insert(buffer.records.end(), records.begin(), records.end());
    buffer.entries.push_back(SubmitEntry{nullptr, begin, static_cast<uint32_t>(buffer.records.size())});
}

void WorldDrawBuilder::Submit(KeyedWorldSubmissions& set)
{
    ThreadSubmissionBuffer& buffer = CallerBuffer();
    set.Publish();
    buffer.entries.push_back(SubmitEntry{&set, 0, 0});
}

void WorldDrawBuilder::MergeSubmissions()
{
    // Drain only the submits added since the last call, so a late submit (a
    // thumbnail view after the main scene built its keys) lands on the next call.
    for (auto& entry : m_ThreadBuffers)
    {
        ThreadSubmissionBuffer& buffer = entry.Value;
        const uint32 total = static_cast<uint32>(buffer.entries.size());
        for (uint32 entryIndex = buffer.drained; entryIndex < total; ++entryIndex)
        {
            m_MergedThisFrame = true;
            const SubmitEntry& submit = buffer.entries[entryIndex];
            const std::span<const WorldSubmissionRecord> records =
                submit.Set ? submit.Set->Records()
                           : std::span<const WorldSubmissionRecord>(buffer.records)
                                 .subspan(submit.RecordBegin, submit.RecordEnd - submit.RecordBegin);
            // Records of one view arrive in runs: one view lookup per run.
            ViewBatchState* view = nullptr;
            ViewId viewId = 0;
            for (const WorldSubmissionRecord& record : records)
            {
                view = ViewOf(m_Views, record.viewId, viewId, view, true);
                view->Submissions.push_back(record);
                view->HasEraseIndex = false;
            }
        }
        buffer.drained = total;
    }
}

void WorldDrawBuilder::DropUnmergedSubmissions()
{
    for (auto& entry : m_ThreadBuffers)
        entry.Value.drained = static_cast<uint32>(entry.Value.entries.size());
}

void WorldDrawBuilder::CaptureInputs(const Rendering::MeshGPURegistry& meshRegistry,
                                     uint64_t drawnStateGeneration)
{
    BuildInputs& inputs = m_FrameInputs;
    inputs.SetRevisions.clear();
    m_FrameBases.clear();
    inputs.Certified = true;
    for (const auto& entry : m_ThreadBuffers)
    {
        for (const SubmitEntry& submit : entry.Value.entries)
        {
            if (!submit.Set)
            {
                inputs.Certified = false;
                continue;
            }
            const KeyedWorldSubmissions::Delta delta = submit.Set->Published();
            inputs.SetRevisions.push_back(delta.Revision);
            m_FrameBases.push_back(delta.BaseRevision);
        }
    }
    // The worker that submits a set changes from frame to frame; the sets do not.
    std::sort(inputs.SetRevisions.begin(), inputs.SetRevisions.end());
    std::sort(m_FrameBases.begin(), m_FrameBases.end());
    inputs.MeshRowRevision = meshRegistry.GetMeshRowRevision();
    inputs.DrawnStateGeneration = drawnStateGeneration;
}

bool WorldDrawBuilder::MaterialsGiveSameKeyInputs(std::span<const uint32_t> materialColorClass) const
{
    // Called only after the drawn state generation compared equal, so every
    // pointer here still names a live material.
    for (const MaterialKeyState& state : m_LastBuildMaterials)
    {
        const Material& material = *state.Source;
        const uint32_t materialIndex = material.GetGpuSceneMaterialIndex();
        if (materialIndex != state.MaterialIndex ||
            ColorClassOf(materialIndex, materialColorClass) != state.ColorClassId ||
            MaterialKeyPredicates(material) != state.Predicates)
            return false;
    }
    return true;
}

void WorldDrawBuilder::NoteMaterial(const Material& material, std::span<const uint32_t> materialColorClass)
{
    const uint32_t materialIndex = material.GetGpuSceneMaterialIndex();
    if (materialIndex == Material::kInvalidSSBOIndex)
    {
        m_ReadUnindexedMaterial = true;
        return;
    }
    if (materialIndex >= m_MaterialByIndex.size())
        m_MaterialByIndex.resize(static_cast<size_t>(materialIndex) + 1u, nullptr);
    const Material*& known = m_MaterialByIndex[materialIndex];
    if (known == &material)
        return;
    // Two materials on one index cannot be told apart by index.
    if (known != nullptr)
    {
        m_ReadUnindexedMaterial = true;
        return;
    }
    known = &material;
    m_LastBuildMaterials.push_back(MaterialKeyState{&material, materialIndex,
                                                    ColorClassOf(materialIndex, materialColorClass),
                                                    MaterialKeyPredicates(material)});
}

void WorldDrawBuilder::ForgetMaterials()
{
    for (const MaterialKeyState& state : m_LastBuildMaterials)
        m_MaterialByIndex[state.MaterialIndex] = nullptr;
    m_LastBuildMaterials.clear();
    m_ReadUnindexedMaterial = false;
}

bool WorldDrawBuilder::AppendedMaterialsAreIndexed() const
{
    for (const auto& entry : m_ThreadBuffers)
    {
        for (const SubmitEntry& submit : entry.Value.entries)
        {
            for (const WorldSubmissionRecord& record : submit.Set->Published().Appended)
            {
                if (!record.material)
                    continue;
                const uint32_t materialIndex = record.material->GetGpuSceneMaterialIndex();
                if (materialIndex == Material::kInvalidSSBOIndex)
                    return false;
                if (materialIndex < m_MaterialByIndex.size() && m_MaterialByIndex[materialIndex] != nullptr &&
                    m_MaterialByIndex[materialIndex] != record.material)
                    return false;
            }
        }
    }
    return true;
}

uint32_t WorldDrawBuilder::BuildBatchKeys(const Rendering::MeshGPURegistry& meshRegistry,
                                          std::span<const uint32_t> materialColorClass,
                                          uint64_t drawnStateGeneration)
{
    CaptureInputs(meshRegistry, drawnStateGeneration);
    const BuildInputs& last = m_LastBuildInputs;
    const bool keyInputsHold = last.Certified && m_FrameInputs.Certified &&
                               last.MeshRowRevision == m_FrameInputs.MeshRowRevision &&
                               last.DrawnStateGeneration == m_FrameInputs.DrawnStateGeneration &&
                               MaterialsGiveSameKeyInputs(materialColorClass);
    if (m_BuiltThisFrame)
    {
        // A repeat build in the same frame with no new submit already holds the views of this frame.
        if (keyInputsHold && m_FrameInputs.SetRevisions == last.SetRevisions)
            return 0;
    }
    else if (keyInputsHold && m_FrameBases == last.SetRevisions && AppendedMaterialsAreIndexed())
    {
        // Every set starts from the revision the views hold: apply the edits alone.
        GE_CPU_PROFILE_SCOPE("WorldDrawBuilder.PatchBatchKeys");
        UnparkViews();
        if (PatchViews(meshRegistry, materialColorClass))
        {
            DropUnmergedSubmissions();
            std::swap(m_LastBuildInputs.SetRevisions, m_FrameInputs.SetRevisions);
            m_LastBuildInputs.Certified = !m_ReadUnindexedMaterial;
            m_BuiltThisFrame = true;
#if GE_DEBUG_INSTRUMENTATION
            if (++m_PatchedBuildsSinceCheck >= kPatchCheckInterval)
            {
                m_PatchedBuildsSinceCheck = 0;
                CheckPatchedViews(meshRegistry, materialColorClass);
            }
#endif
            return 0;
        }
        // An erased record the views did not hold: derive every view from the records again.
    }

    const bool fromAllRecords = !m_BuiltThisFrame && !m_MergedThisFrame;
    {
        GE_CPU_PROFILE_SCOPE("WorldDrawBuilder.MergeSubmissions");
        if (m_ViewsParked)
        {
            if (!m_MergedThisFrame)
                UnparkViews(); // reuse the capacity of the built views
            else
            {
                m_ParkedViews.Clear();
                m_ViewsParked = false;
            }
        }
        if (fromAllRecords)
        {
            for (auto& [viewId, view] : m_Views)
                view.Reset();
            for (auto& entry : m_ThreadBuffers)
                entry.Value.drained = 0;
        }
        MergeSubmissions();
    }

    GE_CPU_PROFILE_SCOPE("WorldDrawBuilder.DeriveBatchKeys");
    ForgetMaterials();
    const KeyInputs inputs{meshRegistry, materialColorClass, true};
    for (auto& [viewId, view] : m_Views)
    {
        DeriveView(view, inputs);
        m_WorkCounts.RecordsVisited += view.Submissions.size();
        m_WorkCounts.KeysEdited += view.Keys.size();
    }
    // A view that no submit of this frame named leaves the map.
    DropEmptyViews();
    ++m_WorkCounts.FullBuilds;

    m_FrameInputs.Certified = m_FrameInputs.Certified && !m_ReadUnindexedMaterial;
    // Swapped, not copied: the next capture reuses the old vector's capacity.
    std::swap(m_LastBuildInputs, m_FrameInputs);
    // The merge above ran inside the build; a later merge this frame ends the patch.
    m_MergedThisFrame = false;
    m_BuiltThisFrame = true;
#if GE_DEBUG_INSTRUMENTATION
    m_PatchedBuildsSinceCheck = 0;
#endif
    return static_cast<uint32_t>(m_Views.Size());
}

bool WorldDrawBuilder::PatchViews(const Rendering::MeshGPURegistry& meshRegistry,
                                  std::span<const uint32_t> materialColorClass)
{
    const KeyInputs inputs{meshRegistry, materialColorClass, true};
    // Each erased or appended record notes one group at most, so a patch of a size seen before does not grow the
    // list.
    size_t editedRecords = 0;
    for (const auto& entry : m_ThreadBuffers)
    {
        for (const SubmitEntry& submit : entry.Value.entries)
        {
            const KeyedWorldSubmissions::Delta delta = submit.Set->Published();
            editedRecords += delta.Erased.size() + delta.Appended.size();
        }
    }
    m_PatchedGroups.clear();
    m_PatchedGroups.reserve(editedRecords);
    bool heldEveryErased = true;
    for (const auto& entry : m_ThreadBuffers)
    {
        for (const SubmitEntry& submit : entry.Value.entries)
        {
            const KeyedWorldSubmissions& set = *submit.Set;
            [[maybe_unused]] const bool editedAfterSubmit = set.EditedSincePublish();
            assert(!editedAfterSubmit &&
                   "a record set was edited after its submit: submit it after the last edit of the frame");
            const KeyedWorldSubmissions::Delta delta = set.Published();
            ViewBatchState* view = nullptr;
            ViewId viewId = 0;
            for (const WorldSubmissionRecord& record : delta.Erased)
            {
                view = ViewOf(m_Views, record.viewId, viewId, view, false);
                heldEveryErased = view && EraseRecord(*view, record, inputs) && heldEveryErased;
            }
            view = nullptr;
            for (const WorldSubmissionRecord& record : delta.Appended)
            {
                view = ViewOf(m_Views, record.viewId, viewId, view, true);
                AppendRecord(*view, record, inputs);
            }
        }
    }
    // The spans still hold the keys from before the patch: a group placed again with equal keys edits nothing. A
    // repeat of a group finds it placed already.
    ViewBatchState* placedView = nullptr;
    ViewId placedViewId = 0;
    for (const PatchedGroup& patched : m_PatchedGroups)
    {
        placedView = ViewOf(m_Views, patched.View, placedViewId, placedView, false);
        assert(placedView && "a patch drops no view before its groups are placed");
        PlaceGroup(*placedView, patched.Group);
    }
    for (auto& [id, view] : m_Views)
    {
        if (view.ErasedSlots * kCompactErasedSlotsRatio > view.Submissions.size())
            CompactSubmissions(view);
    }
    DropEmptyViews();
    return heldEveryErased;
}

void WorldDrawBuilder::AppendRecord(ViewBatchState& view, const WorldSubmissionRecord& record,
                                    const KeyInputs& inputs)
{
    ++m_WorkCounts.RecordsVisited;
    if (view.Submissions.size() == view.Submissions.capacity())
    {
        if (view.ErasedSlots != 0)
            CompactSubmissions(view);
        view.KeepFreeSlots();
    }
    const uint32_t position = static_cast<uint32_t>(view.Submissions.size());
    view.Submissions.push_back(record);
    if (view.HasEraseIndex)
    {
        const uint32_t instance = record.instanceIndex;
        if (instance >= view.FirstRecordOfInstance.size())
            view.FirstRecordOfInstance.resize(static_cast<size_t>(instance) + 1u, kNoRecord);
        view.NextRecordOfInstance.push_back(view.FirstRecordOfInstance[instance]);
        view.FirstRecordOfInstance[instance] = position;
    }
    BatchKey key{};
    if (CountRecord(view, record, inputs, 1, key))
        AddMember(record.viewId, view, key, CastsShadows(record));
}

bool WorldDrawBuilder::EraseRecord(ViewBatchState& view, const WorldSubmissionRecord& record,
                                   const KeyInputs& inputs)
{
    ++m_WorkCounts.RecordsVisited;
    if (!view.HasEraseIndex)
        BuildEraseIndex(view);
    const uint32_t instance = record.instanceIndex;
    if (instance >= view.FirstRecordOfInstance.size())
        return false;
    uint32_t previous = kNoRecord;
    uint32_t position = view.FirstRecordOfInstance[instance];
    while (position != kNoRecord && !SameRecord(view.Submissions[position], record))
    {
        previous = position;
        position = view.NextRecordOfInstance[position];
    }
    if (position == kNoRecord)
        return false;
    const uint32_t next = view.NextRecordOfInstance[position];
    if (previous == kNoRecord)
        view.FirstRecordOfInstance[instance] = next;
    else
        view.NextRecordOfInstance[previous] = next;
    view.Submissions[position] = ErasedSlot(record.viewId);
    ++view.ErasedSlots;

    BatchKey key{};
    if (CountRecord(view, record, inputs, -1, key))
        return RemoveMember(record.viewId, view, key, CastsShadows(record));
    return true;
}

void WorldDrawBuilder::BuildEraseIndex(ViewBatchState& view)
{
    std::fill(view.FirstRecordOfInstance.begin(), view.FirstRecordOfInstance.end(), kNoRecord);
    // As large as the records can grow without a reallocation, so an append does not grow the index.
    view.NextRecordOfInstance.reserve(view.Submissions.capacity());
    view.NextRecordOfInstance.assign(view.Submissions.size(), kNoRecord);
    for (uint32_t position = 0; position < view.Submissions.size(); ++position)
    {
        const WorldSubmissionRecord& record = view.Submissions[position];
        if (IsErasedSlot(record))
            continue;
        const uint32_t instance = record.instanceIndex;
        if (instance >= view.FirstRecordOfInstance.size())
            view.FirstRecordOfInstance.resize(static_cast<size_t>(instance) + 1u, kNoRecord);
        view.NextRecordOfInstance[position] = view.FirstRecordOfInstance[instance];
        view.FirstRecordOfInstance[instance] = position;
    }
    view.HasEraseIndex = true;
}

void WorldDrawBuilder::CompactSubmissions(ViewBatchState& view)
{
    std::erase_if(view.Submissions, IsErasedSlot);
    view.ErasedSlots = 0;
    view.HasEraseIndex = false;
}

void WorldDrawBuilder::DropEmptyViews()
{
    m_Views.EraseIf([](ViewId, const ViewBatchState& view) { return view.LiveRecordCount() == 0; });
}

bool WorldDrawBuilder::CountRecord(ViewBatchState& view, const WorldSubmissionRecord& record,
                                   const KeyInputs& inputs, int32_t sign, BatchKey& key)
{
    // A census of submitted casters, ahead of every drawability filter.
    const bool castsShadows = (record.flags & kSubmissionFlagCastShadows) != 0u;
    if (castsShadows)
        view.ShadowCasterCount += static_cast<uint32_t>(sign);
    if (!record.material)
        return false;
    const Material& material = *record.material;
    // Every material read below: a later build re-checks its key inputs.
    if (inputs.NoteMaterials && sign > 0)
        NoteMaterial(material, inputs.MaterialColorClass);
    // Ahead of the pipeline and mesh-residency filters: the sorted transparent pass applies its own each frame.
    if (IsOrderDependentBlendMaterial(material))
    {
        std::vector<WorldSubmissionRecord>& blends = view.OrderDependentBlendRecords;
        if (sign > 0)
            blends.push_back(record);
        else
        {
            // The list holds no order: a swap with the last entry erases one. The search reads only this list.
            const auto it = std::find_if(blends.begin(), blends.end(), [&record](const WorldSubmissionRecord& held)
                                         { return SameRecord(held, record); });
            if (it != blends.end())
            {
                *it = blends.back();
                blends.pop_back();
            }
        }
    }
    // Ahead of the pipeline and mesh-residency filters on purpose: this is a
    // census of what was submitted, not of what is drawable this frame. A
    // deforming caster whose mesh or pipeline is still pending invalidates
    // the caches from its first submitted frame, a re-render on frames that
    // already pay for the upload, rather than from the frame it first draws.
    // Either way the caches never hold a layer rasterized without a drawn
    // caster, because this derivation precedes every reader in the frame.
    // Every deforming caster is listed: the point shadow planner tests each
    // one against the lights it renders.
    if (MaterialDeformsVertices(material))
    {
        view.AnimatedVertexModifierCount += static_cast<uint32_t>(sign);
        if (castsShadows)
        {
            std::vector<uint32_t>& casters = view.DeformingCasterInstances;
            if (sign > 0)
            {
                casters.push_back(record.instanceIndex);
                view.DeformingCasterSetHash += DeformingCasterTerm(record.instanceIndex);
            }
            else
            {
                // The list holds no order: a swap with the last entry erases one.
                const auto it = std::find(casters.begin(), casters.end(), record.instanceIndex);
                if (it != casters.end())
                {
                    *it = casters.back();
                    casters.pop_back();
                }
                view.DeformingCasterSetHash -= DeformingCasterTerm(record.instanceIndex);
            }
        }
    }
    // Glass that casts no shadow must not exhaust the hint. If another row
    // can draw through a shared material, the scatter capacity check rejects
    // incomplete coverage.
    if (castsShadows && view.TintCandidateCount <= kMaxTintCandidates &&
        HasKeyword(material.GetVariantKey().materialKeywords, MaterialKeyword::Transmission))
    {
        // Keep duplicates for patch removals. The bounded list stays sorted for the
        // distinct-slot check. Overflow only loses the optimization.
        auto& slots = view.TintCandidates;
        auto end = slots.begin() + view.TintCandidateCount;
        auto it = std::lower_bound(slots.begin(), end, record.instanceIndex);
        if (sign > 0)
        {
            if (view.TintCandidateCount < kMaxTintCandidates)
            {
                std::move_backward(it, end, end + 1);
                *it = record.instanceIndex;
            }
            ++view.TintCandidateCount;
        }
        else if (it != end && *it == record.instanceIndex)
        {
            std::move(it + 1, end, it);
            --view.TintCandidateCount;
        }
    }
    if (!material.GetGraphicsPipelineId().IsValid())
        return false;
    const auto* entry = inputs.MeshRegistry.Find(record.meshHandle);
    if (!entry || entry->gpuMeshIndex == ~0u || entry->indexCount == 0u)
        return false;
    const uint32_t materialIndex = material.GetGpuSceneMaterialIndex();
    key = BatchKey{&material, record.meshHandle, materialIndex, entry->gpuMeshIndex,
                   ColorClassOf(materialIndex, inputs.MaterialColorClass)};
    return true;
}

void WorldDrawBuilder::AddMember(ViewId viewId, ViewBatchState& view, const BatchKey& key, bool castsShadows)
{
    auto it = std::lower_bound(view.Members.begin(), view.Members.end(), key,
                               [](const Member& member, const BatchKey& k) { return MemberBefore(member.Key, k); });
    const uint32_t casters = castsShadows ? 1u : 0u;
    if (it != view.Members.end() && SameMember(it->Key, key))
    {
        // A (materialIndex, meshIndex) pair maps to exactly one (Material*, mesh).
        assert(SameKey(it->Key, key) && "BatchKey (matIdx, meshIdx) maps to multiple (Material*/mesh/class)");
        ++it->Count;
        it->CasterCount += casters;
        // The first caster of a member can put its group in the caster spans.
        if (it->CasterCount == casters && casters != 0u)
            m_PatchedGroups.push_back(PatchedGroup{viewId, key});
        return;
    }
    view.Members.insert(it, Member{key, 1u, casters});
    m_PatchedGroups.push_back(PatchedGroup{viewId, key});
}

bool WorldDrawBuilder::RemoveMember(ViewId viewId, ViewBatchState& view, const BatchKey& key, bool castsShadows)
{
    auto it = std::lower_bound(view.Members.begin(), view.Members.end(), key,
                               [](const Member& member, const BatchKey& k) { return MemberBefore(member.Key, k); });
    if (it == view.Members.end() || !SameMember(it->Key, key) || it->Count == 0)
        return false;
    const uint32_t casters = castsShadows ? 1u : 0u;
    if (it->CasterCount < casters)
        return false;
    it->CasterCount -= casters;
    if (--it->Count != 0)
    {
        // The last caster of a member can take its group out of the caster spans.
        if (casters != 0u && it->CasterCount == 0u)
            m_PatchedGroups.push_back(PatchedGroup{viewId, key});
        return true;
    }
    view.Members.erase(it);
    m_PatchedGroups.push_back(PatchedGroup{viewId, key});
    return true;
}

void WorldDrawBuilder::PlaceGroup(ViewBatchState& view, const BatchKey& group)
{
    // The members of a group are contiguous, the lowest materialIndex first: that one represents the group.
    auto member = std::lower_bound(view.Members.begin(), view.Members.end(), group,
                                   [](const Member& held, const BatchKey& target)
                                   { return GroupBefore(held.Key, target); });
    const BatchKey* representative =
        member != view.Members.end() && SameGroup(member->Key, group) ? &member->Key : nullptr;
    bool castsShadows = false;
    for (; member != view.Members.end() && SameGroup(member->Key, group); ++member)
        castsShadows = castsShadows || member->CasterCount != 0u;
    const uint32_t spans = representative ? KeySpansOf(*representative->material, castsShadows) : 0u;

    bool edited = PlaceGroupKey(view.Keys, group, representative);
    for (size_t span = 0; span < kKeySpanCount; ++span)
    {
        if (!PlaceGroupKey(view.Spans[span], group, (spans & (1u << span)) != 0u ? representative : nullptr))
            continue;
        MoveSpanRevision(view, span);
        edited = true;
    }
    if (edited)
    {
        view.DrawGroups = nullptr;
        ++m_WorkCounts.KeysEdited;
    }
}

void WorldDrawBuilder::DeriveView(ViewBatchState& view, const KeyInputs& inputs)
{
    if (view.ErasedSlots != 0)
        CompactSubmissions(view);
    view.KeepFreeSlots();
    view.ResetDerived();
    for (size_t span = 0; span < kKeySpanCount; ++span)
    {
        std::swap(view.Spans[span], m_ReplacedSpans[span]);
        view.Spans[span].clear();
    }
    std::vector<Member>& members = view.Members;
    members.reserve(view.Submissions.size());
    for (const WorldSubmissionRecord& record : view.Submissions)
    {
        BatchKey key{};
        if (CountRecord(view, record, inputs, 1, key))
            members.push_back(Member{key, 1u, CastsShadows(record) ? 1u : 0u});
    }

    // Sort by (colorClassId, meshIndex, materialIndex): grouping by
    // (colorClassId, meshIndex) makes the merge members contiguous, and
    // ordering materialIndex last makes the FIRST member of each group the
    // lowest-materialIndex member -- the deterministic class representative
    // (P2-d). With the merge off, colorClassId == materialIndex, so this
    // reduces to the (materialIndex, meshIndex) order exactly.
    std::sort(members.begin(), members.end(),
              [](const Member& a, const Member& b) { return MemberBefore(a.Key, b.Key); });
    // One member per (materialIndex, meshIndex) pair with the count of its records.
    size_t kept = 0;
    for (const Member& member : members)
    {
        if (kept != 0 && SameMember(members[kept - 1].Key, member.Key))
        {
            // Identity invariant: a (materialIndex, meshIndex) pair maps to
            // exactly one (Material*, mesh) -- materialIndex is owned by
            // Material, meshIndex by MeshGPURegistry -- and a material maps to a
            // single color class. Different materials sharing (colorClassId,
            // meshIndex) is the merge, NOT a violation.
            assert(SameKey(members[kept - 1].Key, member.Key)
                   && "BatchKey (matIdx, meshIdx) maps to multiple (Material*/mesh/class)");
            ++members[kept - 1].Count;
            members[kept - 1].CasterCount += member.CasterCount;
            continue;
        }
        members[kept++] = member;
    }
    members.resize(kept);

    // One representative per (colorClassId, meshIndex): merged opaque materials
    // of a class draw the shared range once; identity keys (merge off /
    // material-dependent) keep their per-material row because colorClassId ==
    // materialIndex there. The spans take the representative of each group of their classes. A deforming
    // material is never colour-merge eligible, so the deforming span names the deforming material itself.
    for (size_t first = 0; first < members.size();)
    {
        size_t end = first + 1;
        bool castsShadows = members[first].CasterCount != 0u;
        for (; end < members.size() && SameGroup(members[first].Key, members[end].Key); ++end)
            castsShadows = castsShadows || members[end].CasterCount != 0u;
        const BatchKey& representative = members[first].Key;
        view.Keys.push_back(representative);
        const uint32_t spans = KeySpansOf(*representative.material, castsShadows);
        for (size_t span = 0; span < kKeySpanCount; ++span)
        {
            if ((spans & (1u << span)) != 0u)
                view.Spans[span].push_back(representative);
        }
        first = end;
    }
    for (size_t span = 0; span < kKeySpanCount; ++span)
    {
        if (!std::ranges::equal(view.Spans[span], m_ReplacedSpans[span], SameKey))
            MoveSpanRevision(view, span);
    }
}

void WorldDrawBuilder::BuildBatchKeysForView(Rendering::ViewId viewId,
                                             const Rendering::MeshGPURegistry& meshRegistry,
                                             std::span<const uint32_t> materialColorClass)
{
    MergeSubmissions();
    // A late merge adds records the views of the next frame must not hold.
    if (m_MergedThisFrame)
        m_LastBuildInputs.Certified = false;
    ViewBatchState* view = m_Views.Find(viewId);
    if (!view)
        return;
    DeriveView(*view, KeyInputs{meshRegistry, materialColorClass, false});
}

std::span<const WorldDrawBuilder::BatchKey> WorldDrawBuilder::GetBatchKeys(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    if (!view)
        return {};
    return view->Keys;
}

std::span<const WorldSubmissionRecord> WorldDrawBuilder::GetSubmissions(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    if (!view)
        return {};
    return view->Submissions;
}

std::span<const WorldSubmissionRecord> WorldDrawBuilder::GetOrderDependentBlendSubmissions(
    Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    if (!view)
        return {};
    return view->OrderDependentBlendRecords;
}

std::span<const WorldDrawBuilder::BatchKey> WorldDrawBuilder::GetBatchKeys(Rendering::ViewId viewId,
                                                                          KeySpan span) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    if (!view)
        return {};
    return view->Spans[static_cast<size_t>(span)];
}

uint64_t WorldDrawBuilder::GetSpanRevision(Rendering::ViewId viewId, KeySpan span) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    return view ? view->SpanRevisions[static_cast<size_t>(span)] : 0u;
}

bool WorldDrawBuilder::HasShadowCastingSubmissions(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    return view && view->ShadowCasterCount != 0;
}

bool WorldDrawBuilder::HasTransmissiveCasterSubmissions(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    return view && !view->Spans[static_cast<size_t>(KeySpan::TintCaster)].empty();
}

bool WorldDrawBuilder::HasAnimatedVertexModifierSubmissions(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    return view && view->AnimatedVertexModifierCount != 0;
}

bool WorldDrawBuilder::HasAnimatedVertexModifierCasterSubmissions(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    return view && !view->DeformingCasterInstances.empty();
}

std::span<const uint32_t> WorldDrawBuilder::GetDeformingCasterInstances(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    if (!view)
        return {};
    return view->DeformingCasterInstances;
}

std::span<const uint32_t> WorldDrawBuilder::GetTintCandidates(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    if (!view || view->TintCandidateCount > kMaxTintCandidates)
        return {};
    return {view->TintCandidates.data(), view->TintCandidateCount};
}

uint64_t WorldDrawBuilder::GetDeformingCasterSetHash(Rendering::ViewId viewId) const
{
    const ViewBatchState* view = m_Views.Find(viewId);
    return view ? view->DeformingCasterSetHash : 0u;
}

void WorldDrawBuilder::ClearView(Rendering::ViewId viewId)
{
    m_Views.Erase(viewId);
    m_ParkedViews.Erase(viewId);
    m_LastBuildInputs.Certified = false;
}

void WorldDrawBuilder::Clear()
{
    m_Views.Clear();
    m_ParkedViews.Clear();
    m_LastBuildInputs.Certified = false;
}

#if GE_DEBUG_INSTRUMENTATION
namespace
{
// An order of records by view, instance, mesh, material, layers and flags: two lists of records
// hold the same records when they are equal in this order.
bool RecordBefore(const WorldSubmissionRecord& a, const WorldSubmissionRecord& b)
{
    if (a.viewId != b.viewId)
        return a.viewId < b.viewId;
    if (a.instanceIndex != b.instanceIndex)
        return a.instanceIndex < b.instanceIndex;
    if (a.meshHandle != b.meshHandle)
        return a.meshHandle < b.meshHandle;
    if (a.material != b.material)
        return std::less<const Material*>{}(a.material, b.material);
    if (a.renderLayerMask.Bits != b.renderLayerMask.Bits)
        return a.renderLayerMask.Bits < b.renderLayerMask.Bits;
    return a.flags < b.flags;
}

// The first key in which two key lists differ, taken from the list that holds it, or null when they are equal.
const BatchKey* FirstDifferentKey(std::span<const BatchKey> patched, std::span<const BatchKey> derived)
{
    const auto [patchedEnd, derivedEnd] =
        std::mismatch(patched.begin(), patched.end(), derived.begin(), derived.end(), SameKey);
    if (patchedEnd != patched.end())
        return &*patchedEnd;
    return derivedEnd != derived.end() ? &*derivedEnd : nullptr;
}

// One key list of a patched view and of the same view derived whole.
struct NamedKeyLists
{
    const char* Field;
    std::span<const BatchKey> Patched;
    std::span<const BatchKey> Derived;
};

// The names of the key spans in the order of KeySpan.
constexpr std::array<const char*, static_cast<size_t>(WorldDrawBuilder::KeySpan::Count)> kKeySpanNames{
    "OpaqueColor", "Transmissive", "OrderDependentBlend", "OccluderDepth",
    "FragmentDepth", "CasterDepth", "CasterFragmentDepth", "TintCaster", "Deforming"};

constexpr const char* kCheckHint = "A key input changed without a revision that the builder reads.";
constexpr const char* kRecordsHint = "Likely cause: a patch applied a set's delta to other records than the delta names. Fix: make the set's Published() delta and EraseRecord/AppendRecord agree with Records().";
constexpr const char* kMissingViewHint = "Likely cause: a patch dropped the view while a set still holds its records. Fix: make ErasedSlots count only the slots that EraseRecord cleared.";
constexpr const char* kViewCountHint = "Likely cause: a patch kept a view whose records all left. Fix: make ErasedSlots count every slot that EraseRecord cleared, so DropEmptyViews drops the view.";
} // namespace

bool WorldDrawBuilder::PatchedViewMatches(ViewId viewId, const ViewBatchState& patched, ViewBatchState& derived)
{
    // The live records as a multiset: a patch keeps the order inside each set, not between sets.
    m_CheckRecords.clear();
    for (const WorldSubmissionRecord& record : patched.Submissions)
    {
        if (!IsErasedSlot(record))
            m_CheckRecords.push_back(record);
    }
    std::sort(m_CheckRecords.begin(), m_CheckRecords.end(), RecordBefore);
    std::sort(derived.Submissions.begin(), derived.Submissions.end(), RecordBefore);
    const auto [patchedEnd, derivedEnd] = std::mismatch(m_CheckRecords.begin(), m_CheckRecords.end(),
                                                        derived.Submissions.begin(), derived.Submissions.end(),
                                                        SameRecord);
    if (patchedEnd != m_CheckRecords.end() || derivedEnd != derived.Submissions.end())
    {
        const WorldSubmissionRecord& record = patchedEnd != m_CheckRecords.end() ? *patchedEnd : *derivedEnd;
        Logger::Log::Error("WorldDrawBuilder: the patched view {} differs from a full derivation of its records in "
                           "the records of instance {}. {}",
                           viewId, record.instanceIndex, kRecordsHint);
        return false;
    }
    std::array<NamedKeyLists, kKeySpanCount + 1> keyLists{};
    keyLists[0] = NamedKeyLists{"Keys", patched.Keys, derived.Keys};
    for (size_t span = 0; span < kKeySpanCount; ++span)
        keyLists[span + 1] = NamedKeyLists{kKeySpanNames[span], patched.Spans[span], derived.Spans[span]};
    for (const NamedKeyLists& lists : keyLists)
    {
        if (const BatchKey* key = FirstDifferentKey(lists.Patched, lists.Derived))
        {
            Logger::Log::Error("WorldDrawBuilder: the patched view {} differs from a full derivation of its records in "
                               "{}, at the key of material index {} and mesh index {}. {}",
                               viewId, lists.Field, key->materialIndex, key->meshIndex, kCheckHint);
            return false;
        }
    }
    m_CheckBlendRecords.assign(patched.OrderDependentBlendRecords.begin(), patched.OrderDependentBlendRecords.end());
    std::sort(m_CheckBlendRecords.begin(), m_CheckBlendRecords.end(), RecordBefore);
    std::sort(derived.OrderDependentBlendRecords.begin(), derived.OrderDependentBlendRecords.end(), RecordBefore);
    const char* field = nullptr;
    if (!std::equal(m_CheckBlendRecords.begin(), m_CheckBlendRecords.end(),
                    derived.OrderDependentBlendRecords.begin(), derived.OrderDependentBlendRecords.end(), SameRecord))
        field = "OrderDependentBlendRecords";
    else if (patched.ShadowCasterCount != derived.ShadowCasterCount)
        field = "ShadowCasterCount";
    else if (patched.AnimatedVertexModifierCount != derived.AnimatedVertexModifierCount)
        field = "AnimatedVertexModifierCount";
    else if (patched.DeformingCasterSetHash != derived.DeformingCasterSetHash ||
             patched.DeformingCasterInstances.size() != derived.DeformingCasterInstances.size())
        field = "DeformingCasterInstances";
    else if (patched.TintCandidateCount <= kMaxTintCandidates &&
             (patched.TintCandidateCount != derived.TintCandidateCount ||
              !std::equal(patched.TintCandidates.begin(), patched.TintCandidates.begin() + patched.TintCandidateCount,
                          derived.TintCandidates.begin())))
        field = "TintCandidates";
    if (field)
    {
        Logger::Log::Error("WorldDrawBuilder: the patched view {} differs from a full derivation of its records in {}. {}",
                           viewId, field, kCheckHint);
        return false;
    }
    return true;
}

void WorldDrawBuilder::CheckPatchedViews(const Rendering::MeshGPURegistry& meshRegistry,
                                         std::span<const uint32_t> materialColorClass)
{
    for (auto& [viewId, view] : m_CheckViews)
        view.Reset();
    size_t sets = 0;
    for (const auto& entry : m_ThreadBuffers)
    {
        for (const SubmitEntry& submit : entry.Value.entries)
        {
            ++sets;
            for (const WorldSubmissionRecord& record : submit.Set->Records())
                m_CheckViews.GetOrInsert(record.viewId).Submissions.push_back(record);
        }
    }
    m_CheckViews.EraseIf([](ViewId, const ViewBatchState& view) { return view.Submissions.empty(); });

    const KeyInputs inputs{meshRegistry, materialColorClass, false};
    bool matches = true;
    size_t records = 0;
    for (auto& [viewId, derived] : m_CheckViews)
    {
        DeriveView(derived, inputs);
        records += derived.Submissions.size();
        const ViewBatchState* patched = m_Views.Find(viewId);
        if (!patched)
            Logger::Log::Error("WorldDrawBuilder: the patched views hold no view {}, which a full derivation of the "
                               "records gives. {}",
                               viewId, kMissingViewHint);
        matches = patched && PatchedViewMatches(viewId, *patched, derived);
        if (!matches)
            break;
    }
    if (matches && m_Views.Size() != m_CheckViews.Size())
    {
        Logger::Log::Error("WorldDrawBuilder: the patched views number {}, and a full derivation of the records gives "
                           "{}. {}",
                           m_Views.Size(), m_CheckViews.Size(), kViewCountHint);
        matches = false;
    }
    assert(matches && "the patched batch keys differ from a full derivation (named above)");
    if (!matches)
        return;
    ++m_PatchChecksPassed;
    Logger::Log::Debug("WorldDrawBuilder: cross-check {} passed: the patched views equal a full derivation of {} "
                       "records of {} sets in {} views.",
                       m_PatchChecksPassed, records, sets, m_CheckViews.Size());
}
#endif

} // namespace Engine::Renderer
} // namespace GameEngine
