// RGFrameTestAccess.h
#pragma once

#include "Rendering/Core/RenderGraph/RGFrame.h"

namespace GameEngine::Rendering::RenderGraph
{

struct RGFrameTestAccess
{
    // Each pass of `frame` that may record on a worker does so, whatever its draw count and also when it is alone
    // in its submission: a small test scene then records as a large one does.
    static void RecordEveryAllowedPassOnWorkers(RGFrame& frame)
    {
        frame.m_MinWorkerPassDraws = 0;
        frame.m_MinWorkerPasses = 1;
    }
};

} // namespace GameEngine::Rendering::RenderGraph
