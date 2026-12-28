// RenderGraphRecordWorkers.h - Connects a render graph frame to the engine's job workers for recording.

#pragma once

namespace GameEngine::Rendering::RenderGraph
{
class RGFrame;
}

namespace GameEngine::Rendering
{

/// @brief Sets how `frame` records its AllowRecordOnWorker passes. Call it before RGFrame::Execute.
///
/// The passes of a submission that may record on a worker (RGPassBuilder::AllowRecordOnWorker) record on the
/// engine's job workers, each into its own command list, and the calling thread records with them until none is
/// left. While every worker is busy, or without an initialized engine, the calling thread records them all.
/// RGFrame::SetRecordParallel tells which devices and frames record every pass inline.
void ConnectRecordWorkers(RenderGraph::RGFrame& frame);

} // namespace GameEngine::Rendering
