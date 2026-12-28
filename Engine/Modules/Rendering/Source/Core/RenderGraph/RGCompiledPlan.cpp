#include "Rendering/Core/RenderGraph/RGCompiledPlan.h"

#include <algorithm>
#include <cassert>

namespace GameEngine::Rendering::RenderGraph
{

namespace
{
// Equal in every field that the compile reads. The name is not one of them.
bool SameDeclaredResource(const RGResourceDesc& a, const RGResourceDesc& b)
{
    return a.Kind == b.Kind && a.SizeBytes == b.SizeBytes && a.Width == b.Width && a.Height == b.Height &&
           a.Format == b.Format && a.MipLevels == b.MipLevels && a.ArrayLayers == b.ArrayLayers &&
           a.SampleCount == b.SampleCount && a.Usage == b.Usage && a.UsageNotStated == b.UsageNotStated &&
           a.SampledInGeneralLayout == b.SampledInGeneralLayout && a.OrderingProxy == b.OrderingProxy;
}

bool SameSubmissionStructure(const RGSubmission& a, const RGSubmission& b)
{
    return a.Queue == b.Queue && a.PhysicalQueue == b.PhysicalQueue && a.ScheduledFirst == b.ScheduledFirst &&
           a.ScheduledCount == b.ScheduledCount && a.AsyncComputeRequester == b.AsyncComputeRequester;
}

template <typename T>
size_t CapacityBytes(const std::vector<T>& v)
{
    return v.capacity() * sizeof(T);
}

// The heap bytes that a plan holds.
size_t PlanBytes(const RGCompiledPlan& p)
{
    return CapacityBytes(p.Passes) + CapacityBytes(p.Accesses) + CapacityBytes(p.Resources) +
           CapacityBytes(p.ResourceExternal) + CapacityBytes(p.ResourceImported) + CapacityBytes(p.ImportLayouts) +
           CapacityBytes(p.ExportLayouts) + CapacityBytes(p.OrderingEdges) + CapacityBytes(p.ResourceNeeded) +
           CapacityBytes(p.ResourceUsedByLive) + CapacityBytes(p.ScheduledOrder) + CapacityBytes(p.Level) +
           CapacityBytes(p.WorkingSetId) + CapacityBytes(p.SuccessorOffsets) + CapacityBytes(p.Successors) +
           CapacityBytes(p.Barriers) + CapacityBytes(p.BarrierBatches) + CapacityBytes(p.FinalLayouts) +
           CapacityBytes(p.Submissions) + CapacityBytes(p.BarrierSubmissions) + CapacityBytes(p.SubmissionWaits) +
           CapacityBytes(p.PlannedAccesses);
}

bool SameQueueMap(const uint8_t (&kept)[kQueueCount], const uint8_t physicalOfLogical[kQueueCount])
{
    return std::equal(kept, kept + kQueueCount, physicalOfLogical);
}
} // namespace

bool RGGraph::DeclarationEquals(const RGCompiledPlan& plan, const uint8_t physicalOfLogical[kQueueCount]) const
{
    if (!plan.Valid || plan.DeclarationKey != m_DeclarationKey || !SameQueueMap(plan.QueueMap, physicalOfLogical) ||
        plan.Passes.size() != m_Passes.size() || plan.Resources.size() != m_Resources.size() ||
        plan.Accesses != m_Accesses || plan.OrderingEdges != m_OrderingEdges ||
        plan.ResourceExternal != m_ResourceExternal || plan.ResourceImported != m_ResourceImported ||
        plan.ImportLayouts != m_ResourceInitLayout || plan.ExportLayouts != m_ResourceExportLayout)
        return false;
    for (size_t p = 0; p < m_Passes.size(); ++p)
    {
        const RGPassRec& pass = m_Passes[p];
        const RGPlannedPass& kept = plan.Passes[p];
        if (kept.Phase != pass.Desc.Phase || kept.ViewId != pass.Desc.ViewId || kept.Queue != pass.Desc.Queue ||
            kept.PreventCull != pass.PreventCull || kept.RequestsAsyncCompute != pass.RequestsAsyncCompute)
            return false;
    }
    for (size_t r = 0; r < m_Resources.size(); ++r)
        if (!SameDeclaredResource(plan.Resources[r], m_Resources[r]))
            return false;
    return true;
}

void RGGraph::CaptureCompiledPlan(RGCompiledPlan& plan, const uint8_t physicalOfLogical[kQueueCount]) const
{
    plan.Valid = true;
    plan.DeclarationKey = m_DeclarationKey;
    std::copy(physicalOfLogical, physicalOfLogical + kQueueCount, plan.QueueMap);
    plan.Passes.resize(m_Passes.size());
    for (size_t p = 0; p < m_Passes.size(); ++p)
    {
        const RGPassRec& pass = m_Passes[p];
        plan.Passes[p] = RGPlannedPass{pass.Desc.Phase,    pass.Desc.ViewId,   pass.Desc.Queue,
                                       pass.PreventCull,   pass.RequestsAsyncCompute,
                                       pass.Culled,        pass.CullReason,    pass.ExecutionQueue,
                                       pass.EndsSubmission, pass.Submission};
    }
    plan.Accesses = m_Accesses;
    plan.Resources = m_Resources;
    for (RGResourceDesc& resource : plan.Resources)
        resource.Name = nullptr; // the frame arena owns the text; the plan outlives it
    plan.ResourceExternal = m_ResourceExternal;
    plan.ResourceImported = m_ResourceImported;
    plan.ImportLayouts = m_ResourceInitLayout;
    plan.ExportLayouts = m_ResourceExportLayout;
    plan.OrderingEdges = m_OrderingEdges;

    plan.ResourceNeeded = m_ResourceNeeded;
    plan.ResourceUsedByLive = m_ResourceUsedByLive;
    plan.LivePassCount = m_LivePassCount;
    plan.ScheduledOrder = m_ScheduledOrder;
    plan.Level = m_Level;
    plan.WorkingSetId = m_WorkingSetId;
    plan.WorkingSetTransitions = m_WorkingSetTransitions;
    plan.SuccessorOffsets = m_SuccessorOffsets;
    plan.Successors = m_Successors;
    plan.Barriers = m_Barriers;
    plan.BarrierBatches = m_BarrierBatches;
    plan.FinalLayouts = m_FinalLayouts;
    plan.Submissions = m_Submissions;
    plan.BarrierSubmissions = m_BarrierSub;
    plan.SubmissionWaits = m_SubmissionWaits;
    plan.PlannedAccesses = m_PlannedAccesses;
    plan.CrossQueueConsidered = m_CrossQueueConsidered;
    plan.CrossQueueDeclined = m_CrossQueueDeclined;
}

void RGGraph::RestoreCompiledPlan(const RGCompiledPlan& plan)
{
    for (size_t p = 0; p < m_Passes.size(); ++p)
    {
        RGPassRec& pass = m_Passes[p];
        const RGPlannedPass& kept = plan.Passes[p];
        pass.Culled = kept.Culled;
        pass.CullReason = kept.CullReason;
        pass.ExecutionQueue = kept.ExecutionQueue;
        pass.EndsSubmission = kept.EndsSubmission;
        pass.Submission = kept.Submission;
    }
    m_ResourceNeeded = plan.ResourceNeeded;
    m_ResourceUsedByLive = plan.ResourceUsedByLive;
    m_LivePassCount = plan.LivePassCount;
    m_ScheduledOrder = plan.ScheduledOrder;
    m_Level = plan.Level;
    m_WorkingSetId = plan.WorkingSetId;
    m_WorkingSetTransitions = plan.WorkingSetTransitions;
    m_SuccessorOffsets = plan.SuccessorOffsets;
    m_Successors = plan.Successors;
    m_Barriers = plan.Barriers;
    m_BarrierBatches = plan.BarrierBatches;
    m_FinalLayouts = plan.FinalLayouts;
    m_Submissions = plan.Submissions;
    m_BarrierSub = plan.BarrierSubmissions;
    m_SubmissionWaits = plan.SubmissionWaits;
    m_PlannedAccesses = plan.PlannedAccesses;
    m_CrossQueueConsidered = plan.CrossQueueConsidered;
    m_CrossQueueDeclined = plan.CrossQueueDeclined;
    m_SubmissionsPlanned = true;
}

bool RGGraph::ReuseCompiledPlan(const uint8_t physicalOfLogical[kQueueCount])
{
    for (uint32_t i = 0; i < m_Plans.size(); ++i)
    {
        RGCompiledPlan& plan = m_Plans[i];
        if (!DeclarationEquals(plan, physicalOfLogical))
            continue;
        RestoreCompiledPlan(plan);
        plan.LastUse = ++m_PlanUseClock;
        m_MatchedPlan = i;
        return true;
    }
    return false;
}

void RGGraph::KeepCompiledPlan(const uint8_t physicalOfLogical[kQueueCount])
{
    assert(m_SubmissionsPlanned && "KeepCompiledPlan: PlanSubmissions has not run");
    // The plan this frame matched, else an empty entry, else the least recently used one.
    uint32_t slot = m_MatchedPlan;
    for (uint32_t i = 0; slot == kInvalidId && i < m_Plans.size(); ++i)
        if (!m_Plans[i].Valid)
            slot = i;
    if (slot == kInvalidId)
    {
        slot = 0;
        for (uint32_t i = 1; i < m_Plans.size(); ++i)
            if (m_Plans[i].LastUse < m_Plans[slot].LastUse)
                slot = i;
    }
    CaptureCompiledPlan(m_Plans[slot], physicalOfLogical);
    m_Plans[slot].LastUse = ++m_PlanUseClock;
    m_MatchedPlan = slot;

    m_RetainedPlanBytes = 0;
    for (const RGCompiledPlan& plan : m_Plans)
        m_RetainedPlanBytes += PlanBytes(plan);
    // Above the cap, the least recently used other plans give back their storage.
    while (m_RetainedPlanBytes > kKeptPlanByteCap)
    {
        uint32_t oldest = kInvalidId;
        for (uint32_t i = 0; i < m_Plans.size(); ++i)
            if (i != slot && PlanBytes(m_Plans[i]) != 0 &&
                (oldest == kInvalidId || m_Plans[i].LastUse < m_Plans[oldest].LastUse))
                oldest = i;
        if (oldest == kInvalidId)
            break;
        m_RetainedPlanBytes -= PlanBytes(m_Plans[oldest]);
        m_Plans[oldest] = RGCompiledPlan{};
    }
}

void RGGraph::DropCompiledPlans()
{
    // The entries keep their storage, so the next plans ask for no memory.
    for (RGCompiledPlan& plan : m_Plans)
        plan.Valid = false;
    m_MatchedPlan = kInvalidId;
}

std::optional<RGPassId> RGGraph::FirstPassDifferingFromMatchedPlan() const
{
    assert(m_MatchedPlan != kInvalidId && "FirstPassDifferingFromMatchedPlan: no kept plan matched this frame");
    const RGCompiledPlan& plan = m_Plans[m_MatchedPlan];

    // A pass's own outputs, in declaration order.
    for (RGPassId p = 0; p < m_Passes.size(); ++p)
    {
        const RGPassRec& pass = m_Passes[p];
        const RGPlannedPass& kept = plan.Passes[p];
        const bool samePass = kept.Culled == pass.Culled && kept.CullReason == pass.CullReason &&
                              kept.ExecutionQueue == pass.ExecutionQueue &&
                              kept.EndsSubmission == pass.EndsSubmission && kept.Submission == pass.Submission;
        const bool sameSchedule = p < m_Level.size() && p < plan.Level.size() && plan.Level[p] == m_Level[p] &&
                                  plan.WorkingSetId[p] == m_WorkingSetId[p];
        const auto successors = PassSuccessors(p);
        const bool sameSuccessors =
            std::equal(successors.begin(), successors.end(), plan.Successors.begin() + plan.SuccessorOffsets[p],
                       plan.Successors.begin() + plan.SuccessorOffsets[p + 1]);
        if (!samePass || !sameSchedule || !sameSuccessors)
            return p;
    }
    // The order, then each pass's barriers, in scheduled order.
    const size_t scheduled = std::min(m_ScheduledOrder.size(), plan.ScheduledOrder.size());
    for (size_t i = 0; i < scheduled; ++i)
        if (m_ScheduledOrder[i] != plan.ScheduledOrder[i])
            return m_ScheduledOrder[i];
    if (m_ScheduledOrder.size() != plan.ScheduledOrder.size())
        return kInvalidId;
    const size_t batches = std::min(m_BarrierBatches.size(), plan.BarrierBatches.size());
    for (size_t b = 0; b < batches; ++b)
    {
        const RGBarrierBatch& batch = m_BarrierBatches[b];
        const bool sameBarriers =
            batch == plan.BarrierBatches[b] && batch.First + batch.Count <= plan.Barriers.size() &&
            std::equal(m_Barriers.begin() + batch.First, m_Barriers.begin() + batch.First + batch.Count,
                       plan.Barriers.begin() + batch.First) &&
            std::equal(m_BarrierSub.begin() + batch.First, m_BarrierSub.begin() + batch.First + batch.Count,
                       plan.BarrierSubmissions.begin() + batch.First);
        if (!sameBarriers)
            return batch.Pass;
    }
    if (m_BarrierBatches.size() != plan.BarrierBatches.size() || m_Barriers.size() != plan.Barriers.size())
        return kInvalidId;
    // The submissions: the first pass of the first submission that differs.
    if (m_Submissions.size() != plan.Submissions.size())
        return kInvalidId;
    for (size_t s = 0; s < m_Submissions.size(); ++s)
        if (!SameSubmissionStructure(m_Submissions[s], plan.Submissions[s]) ||
            m_SubmissionWaits[s] != plan.SubmissionWaits[s])
            return m_ScheduledOrder[m_Submissions[s].ScheduledFirst];
    const bool sameRest = m_PlannedAccesses == plan.PlannedAccesses && m_ResourceNeeded == plan.ResourceNeeded &&
                          m_ResourceUsedByLive == plan.ResourceUsedByLive && m_LivePassCount == plan.LivePassCount &&
                          m_FinalLayouts == plan.FinalLayouts &&
                          m_WorkingSetTransitions == plan.WorkingSetTransitions &&
                          m_CrossQueueConsidered == plan.CrossQueueConsidered &&
                          m_CrossQueueDeclined == plan.CrossQueueDeclined;
    if (!sameRest)
        return kInvalidId;
    return std::nullopt;
}

} // namespace GameEngine::Rendering::RenderGraph
