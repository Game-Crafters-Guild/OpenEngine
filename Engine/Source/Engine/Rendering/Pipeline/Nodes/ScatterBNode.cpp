#include "Engine/Rendering/Pipeline/Nodes/ScatterBNode.h"

#include "Engine/Rendering/RenderServices.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

bool ScatterBNode::Initialize(std::string nodeId, std::string /*nodeJson*/, std::string* /*outError*/)
{
    m_Id = std::move(nodeId);
    return true;
}

void ScatterBNode::DeclareForView(ViewDeclare& d)
{
    // Register + schedule the phase-B recover scatter. Returns false for any
    // view without a reserved phase-B slice (every non-HZB view) — nothing to
    // recover, so declare no recover pass.
    if (!d.Services.ScheduleWorldOcclusionRecoverScatterForView(d.Frame, d.View.id))
        return;

    // Phase-B depth recover: loads the phase-A depth and depth-tests the
    // newly-revealed fragments into it (GreaterOrEqual), consuming SlicePhase::B
    // ranges. The view depth is complete after it, before its first reader.
    d.Services.AddWorldDepthRecoverPassForView(d.Frame, d.View.id, d.ViewDepth);
}

void ScatterBNode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The gates of ScheduleWorldOcclusionRecoverScatterForView. The request also covers the view's
    // phase-A scatter of its first live frame, with its group compaction.
    GPUDrawStreamBuilder* drawStream = ahead.Services.GetDrawStreamBuilder();
    if (!drawStream || ahead.Services.GetProfile().IsCompat() || !ahead.ReservesOcclusionSliceOnceUnpaused())
        return;
    drawStream->RequestScatterPipelines();
}
} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
