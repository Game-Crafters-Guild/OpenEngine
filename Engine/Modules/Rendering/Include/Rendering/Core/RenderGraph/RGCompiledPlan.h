#pragma once

// A kept compiled plan (RGGraph::KeepCompiledPlan): the declared inputs that decide it, and the
// outputs of cull, schedule, queue placement, barriers and the submission structure. It holds no
// physical resource and no timeline value. Only the render graph's own sources include this file.

#include "Rendering/Core/RenderGraph/RGGraph.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace GameEngine::Rendering::RenderGraph
{

/// One pass of a kept plan: what its declaration states, then what the compile decided for it.
struct RGPlannedPass
{
    int32_t Phase = 0;
    uint32_t ViewId = kInvalidId;
    RGQueue Queue = RGQueue::Graphics;
    bool PreventCull = false;
    bool RequestsAsyncCompute = false;

    bool Culled = false;
    RGCullReason CullReason = RGCullReason::NotCulled;
    RGQueue ExecutionQueue = RGQueue::Graphics;
    bool EndsSubmission = false;
    uint32_t Submission = kInvalidId;

    bool operator==(const RGPlannedPass&) const = default;
};

struct RGCompiledPlan
{
    bool Valid = false;
    uint64_t DeclarationKey = 0;
    uint64_t LastUse = 0; // RGGraph's use clock at the last keep or reuse

    // The declared inputs. Resource names are not inputs: Resources holds them with Name null.
    uint8_t QueueMap[kQueueCount] = {0, 0, 0};
    std::vector<RGPlannedPass> Passes;
    std::vector<RGAccessRecord> Accesses;
    std::vector<RGResourceDesc> Resources;
    std::vector<uint8_t> ResourceExternal;
    std::vector<uint8_t> ResourceImported;
    std::vector<RGImageLayout> ImportLayouts;
    std::vector<RGImageLayout> ExportLayouts;
    std::vector<std::pair<RGPassId, RGPassId>> OrderingEdges;

    // The outputs.
    std::vector<uint8_t> ResourceNeeded;
    std::vector<uint8_t> ResourceUsedByLive;
    size_t LivePassCount = 0;
    std::vector<RGPassId> ScheduledOrder;
    std::vector<uint32_t> Level;
    std::vector<uint32_t> WorkingSetId;
    uint32_t WorkingSetTransitions = 0;
    std::vector<uint32_t> SuccessorOffsets;
    std::vector<RGPassId> Successors;
    std::vector<RGBarrier> Barriers;
    std::vector<RGBarrierBatch> BarrierBatches;
    std::vector<RGImageLayout> FinalLayouts;
    std::vector<RGSubmission> Submissions; // the structure only: BindSubmissionValues sets the values
    std::vector<uint32_t> BarrierSubmissions;
    std::vector<Detail::SubmissionWaitSources> SubmissionWaits;
    std::vector<Detail::PlannedAccess> PlannedAccesses;
    uint32_t CrossQueueConsidered = 0;
    uint32_t CrossQueueDeclined = 0;
};

} // namespace GameEngine::Rendering::RenderGraph
