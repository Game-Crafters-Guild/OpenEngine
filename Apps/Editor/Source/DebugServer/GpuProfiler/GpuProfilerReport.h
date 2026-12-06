#pragma once

#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <span>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor
{

// What the get_gpu_profiler reply describes: the last resolved frame of the main
// window's render graph and the state of its profiling switches.
struct GpuProfilerReportInput
{
    std::span<const Rendering::RenderGraph::RGFrame::RGPassTiming> Timings;
    // Each scope's PassRow indexes Timings.
    std::span<const Rendering::RenderGraph::RGFrame::RGScopeTiming> Scopes;
    std::span<const Rendering::RenderGraph::RGFrame::RGSkippedPass> Skipped;
    // ResolveStats.Frame is RGFrame::FrameIndex() of the frame that recorded Timings.
    Rendering::RenderGraph::RGFrame::RGProfilingResolveStats ResolveStats;
    bool ProfilingEnabled = false;
    Rendering::TimestampSemantics TimingSemantics = Rendering::TimestampSemantics::PipelinePoint;
    bool StatisticsEnabled = false;
    bool StatisticsSupported = false;
};

// The get_gpu_profiler reply: per-pass CPU and GPU times, resolve counts and warnings, the counters
// and producer scopes while statistics are on, the skipped passes with their state, and the
// frame that recorded the rows ("frame", absent when there are no rows).
nlohmann::json DescribeGpuProfiler(const GpuProfilerReportInput& input);

} // namespace GameEngine::Editor
