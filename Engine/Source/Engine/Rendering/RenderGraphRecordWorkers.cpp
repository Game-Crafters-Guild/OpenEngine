#include "Engine/Rendering/RenderGraphRecordWorkers.h"

#include "Core/Engine.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/FunctionRef.h"

#include <cstddef>
#include <cstdint>

namespace GameEngine::Rendering
{

namespace
{

// Runs body(i) for each i in [0, count) on the calling thread and the engine's job workers. The calling thread
// records until no pass is left, then waits only for the passes that a worker records at that moment.
void RecordOnJobWorkers(uint32_t count, FunctionRef<void(uint32_t)> body)
{
    JobSystem::ParallelFor(EngineCore::GetInstance().FindJobSystem(), count,
                           [body](size_t index) { body(static_cast<uint32_t>(index)); });
}

} // namespace

void ConnectRecordWorkers(RenderGraph::RGFrame& frame)
{
    frame.SetRecordParallel(&RecordOnJobWorkers);
}

} // namespace GameEngine::Rendering
