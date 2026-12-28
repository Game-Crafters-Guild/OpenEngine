#include "PlayerPerfReport.h"

#include "Core/Engine.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/Hosting/RuntimeFrameReadback.h"
#include "Engine/Rendering/FrameOrchestrator.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Settings/PlayerSettings.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "PlayerRunOptions.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <fstream>
#include <utility>

#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace
{
using Json = nlohmann::json;
using StatisticsState = Rendering::RenderGraph::RGFrame::RGPassStatisticsState;

Json CameraPose(const std::optional<Engine::Renderer::Camera>& camera)
{
    if (!camera)
        return nullptr;
    const auto& eye = camera->Eye();
    const auto& basis = camera->WorldTransform();
    return {{"position", {eye.X, eye.Y, eye.Z}}, {"forward", {basis[2].x, basis[2].y, basis[2].z}},
            {"up", {basis[1].x, basis[1].y, basis[1].z}}, {"fovY", camera->params.FovY},
            {"requestedMsaa", camera->params.MSAASamples}};
}

bool AddPipelineStatistics(Json& row, PlayerPipelineStatistics mode, StatisticsState state,
                           const Rendering::PipelineStatistics& counters)
{
    if (!mode.Supported)
        state = StatisticsState::Unsupported;
    else if (!mode.Enabled)
        state = StatisticsState::Off;

    switch (state)
    {
    case StatisticsState::Measured:
        row["stats"] = {{"inputAssemblyVertices", counters.InputAssemblyVertices},
                        {"inputAssemblyPrimitives", counters.InputAssemblyPrimitives},
                        {"vertexShaderInvocations", counters.VertexShaderInvocations},
                        {"clippingInvocations", counters.ClippingInvocations},
                        {"clippingPrimitives", counters.ClippingPrimitives},
                        {"fragmentShaderInvocations", counters.FragmentShaderInvocations},
                        {"computeShaderInvocations", counters.ComputeShaderInvocations}};
        return true;
    case StatisticsState::Off: row["statsMissing"] = "off"; break;
    case StatisticsState::Unsupported: row["statsMissing"] = "unsupported"; break;
    case StatisticsState::NotGraphicsQueue: row["statsMissing"] = "notGraphicsQueue"; break;
    case StatisticsState::QueriesUsedUp: row["statsMissing"] = "queriesUsedUp"; break;
    case StatisticsState::NotReady: row["statsMissing"] = "notReady"; break;
    }
    return false;
}
} // namespace

Json DescribePlayerGpuProfile(uint64_t graphFrame, std::span<const uint8_t> declaredQueues,
                              const Rendering::RenderGraph::RGFrame::RGProfilingSnapshot& profile,
                              PlayerPipelineStatistics statistics)
{
    const auto& stats = profile.ResolveStats;
    if (profile.Passes.empty() || stats.Frame != graphFrame)
        return nullptr;

    size_t measuredPasses = 0;
    size_t measuredScopes = 0;
    Json passes = Json::array();
    for (const auto& pass : profile.Passes)
    {
        const auto declared = pass.PassId < declaredQueues.size() ? declaredQueues[pass.PassId]
                                                                  : Rendering::RenderGraph::kQueueCount;
        const bool known = declared < Rendering::RenderGraph::kQueueCount;
        passes.push_back({{"name", pass.Name},
                          {"declaredQueue", known ? Json(declared) : Json(nullptr)},
                          {"physicalQueue", static_cast<uint8_t>(pass.Queue)},
                          {"cpuMs", pass.CpuMs},
                          {"gpuSpanMs", pass.GpuSpanMs}, {"shared", pass.SpanShared},
                          {"counted", pass.SpanCounted}, {"timestamps", pass.QueueSupportsTimestamps}});
        if (statistics.Requested &&
            AddPipelineStatistics(passes.back(), statistics, pass.StatisticsState, pass.Statistics))
            ++measuredPasses;
    }
    Json skipped = Json::array();
    for (const auto& pass : profile.Skipped)
        skipped.push_back({{"name", pass.Name}, {"state", pass.State}});
    Json scopes = Json::array();
    for (const auto& scope : profile.Scopes)
    {
        scopes.push_back({{"name", scope.Name}, {"passRow", scope.PassRow},
                          {"cpuMs", scope.CpuMs}, {"gpuSpanMs", scope.GpuSpanMs}});
        if (statistics.Requested &&
            AddPipelineStatistics(scopes.back(), statistics, scope.StatisticsState, scope.Statistics))
            ++measuredScopes;
    }
    Json result = {{"graphFrame", stats.Frame}, {"resolved", stats.ResolvedPasses},
                   {"readFailures", stats.ReadFailures}, {"invalidQueries", stats.InvalidQueryIndices},
                   {"nonMonotonic", stats.NonMonotonic}, {"distinctSpanGpuMs", stats.DistinctSpanGpuMs},
                   {"passes", std::move(passes)}, {"skipped", std::move(skipped)}, {"scopes", std::move(scopes)}};
    if (statistics.Requested)
        result["pipelineStatistics"] = {{"measuredPasses", measuredPasses}, {"measuredScopes", measuredScopes}};
    return result;
}

PlayerPerfReport::PlayerPerfReport(const PlayerRunOptions& options)
    : m_Options(options)
    , m_WarmupLeft(options.PerfWarmup)
{
    m_Frames.reserve(options.PerfFrames);
}

void PlayerPerfReport::BeginUpdate(const Application::FramePhaseTimings& phases)
{
    const auto now = Clock::now();
    if (m_Pending)
    {
        Sample& frame = m_Frames.back();
        frame.PeriodMs = std::chrono::duration<double, std::milli>(now - m_UpdateStart).count();
        frame.Cpu = phases;
        m_Pending = false;
    }
    m_UpdateStart = now;
}

void PlayerPerfReport::BeforeSubmit(RuntimeFrameReadback& readback)
{
    m_Graph = &readback.GetFrame();
    m_Device = &readback.GetDevice();
    if (m_Options.PerfPasses && !m_Graph->ProfilingEnabled())
        m_Graph->SetProfilingEnabled(true);
    m_Profiling = m_Options.PerfPasses && m_Graph->ProfilingEnabled();
    if (m_Options.PerfPipelineStatistics)
    {
        // Enabling statistics forces inline recording even when the device has no counters.
        m_PipelineStatistics.Requested = true;
        m_PipelineStatistics.Supported = m_Graph->PipelineStatisticsSupported();
        if (m_Profiling && m_PipelineStatistics.Supported && !m_Graph->PipelineStatisticsEnabled())
            m_Graph->SetPipelineStatisticsEnabled(true);
        m_PipelineStatistics.Enabled = m_Profiling && m_Graph->PipelineStatisticsEnabled();
    }

    // RuntimeHost passes one world view to the pipeline, or none when the HUD covers the scene.
    // Copy its actual target sizes before submission releases the frame's resource table.
    m_View.reset();
    auto* services = EngineCore::GetInstance().GetRenderServices();
    const auto* pipeline = services ? services->Spine().PipelineInstanceForFrame(*m_Graph) : nullptr;
    const auto* resources = pipeline ? pipeline->FrameResourcesFor(m_Graph) : nullptr;
    if (!resources || resources->Views.size() != 1)
        return;
    const auto& [id, view] = *resources->Views.begin();
    const auto color = resources->Textures.find({id, Engine::Renderer::Pipeline::Names::View::Color});
    if (color == resources->Textures.end() || !color->second.IsValid())
        return;
    const auto& desc = m_Graph->Graph().ResourceDesc(color->second.Id);
    m_View = ViewSample{view.RenderWidth, view.RenderHeight, view.OutputWidth, view.OutputHeight, desc.SampleCount};
}

void PlayerPerfReport::CollectProfile(const GraphFrame& graph)
{
    // The query slot returns several frames later. An empty slot leaves the last result in place.
    if (!m_Profiling || m_Frames.empty())
        return;
    const uint64_t id = graph.LastResolveStats().Frame;
    const auto sample = std::lower_bound(m_Frames.begin(), m_Frames.end(), id,
        [](const Sample& row, uint64_t frame) { return row.GraphFrameId < frame; });
    if (sample != m_Frames.end() && sample->GraphFrameId == id && sample->Profile.Passes.empty())
        sample->Profile = graph.LastFrameProfiling();
}

bool PlayerPerfReport::EndRender(bool ready, bool rendered)
{
    const GraphFrame* graph = std::exchange(m_Graph, nullptr);
    const Rendering::IDevice* device = std::exchange(m_Device, nullptr);
    if (!ready || (!m_Options.Headless && !rendered))
        return false;
    if (!m_Options.Headless && !graph)
    {
        m_MissingCamera = true;
        return true;
    }
    if (m_WarmupLeft > 0)
    {
        --m_WarmupLeft;
        return false;
    }
    if (graph)
        CollectProfile(*graph);
    if (m_Frames.size() == m_Options.PerfFrames)
        return !m_Frames.back().Profile.Passes.empty() || m_DrainLeft == 0 || --m_DrainLeft == 0;

    Sample& sample = m_Frames.emplace_back();
    m_Pending = true;
    if (graph)
    {
        if (m_Frames.size() == 1 || m_Frames.size() == m_Options.PerfFrames)
        {
            if (auto* world = EngineCore::GetInstance().GetPrimaryWorld())
            {
                m_LastCamera = Engine::Renderer::FindActiveCamera(*world);
                if (m_Frames.size() == 1)
                    m_FirstCamera = m_LastCamera;
            }
        }
        sample.View = m_View;
        sample.GraphFrameId = graph->FrameIndex();
        sample.Render = m_RenderTimestamps;
        sample.Graph = graph->Stats();
        // The loop owns the latest snapshot. A rendered frame can reuse a previous extraction.
        const auto* loop = EngineCore::GetInstance().GetRenderingLoop();
        if (const auto* stats = loop ? loop->GetExtractionStats() : nullptr)
            sample.LastExtraction = *stats;
        const auto& plan = graph->Graph();
        const auto& submissions = plan.Submissions();
        if (m_Profiling)
        {
            // Pass IDs belong to this plan, which is gone by the time its timestamps return. The pass
            // row holds the queue that ran the pass; the declared queue is read here.
            sample.DeclaredQueues.resize(plan.PassCount(), Rendering::RenderGraph::kQueueCount);
            for (const auto id : plan.ScheduledOrder())
                sample.DeclaredQueues[id] = static_cast<uint8_t>(plan.PassQueue(id));
        }
        for (const auto& submission : submissions)
        {
            if (submission.PhysicalQueue == static_cast<uint8_t>(Rendering::RenderGraph::RGQueue::Compute))
                ++sample.ComputeSubmissions;
            sample.QueueWaits += submission.WaitCount;
        }
        Rendering::IDevice::FrameSyncTimings sync{};
        if (device->GetLastFrameSyncTimings(sync))
            sample.Sync = sync;
        if (m_Frames.size() == 1)
        {
            m_AsyncComputeEnabled = graph->AsyncComputeEnabled();
            m_Api = device->GetAPI();
            m_Vendor = device->GetCapabilities().vendorId;
            m_GraphicsFamily = device->GetGraphicsQueueFamilyIndex();
            m_ComputeFamily = device->GetComputeQueueFamilyIndex();
            device->GetSwapchainSize(m_Width, m_Height);
            m_VsyncRequested = device->IsVsyncEnabled();
            m_DisplayPaced = device->IsPresentDisplayPaced();
            m_FrameRateLimit = EngineCore::GetInstance().GetPlayerSettings().GetDisplay().FrameRateLimit;
        }
        if (m_Profiling)
            m_DrainLeft = device->GetFrameRingDepth() + 1;
    }
    return m_Frames.size() == m_Options.PerfFrames && m_DrainLeft == 0;
}

bool PlayerPerfReport::Write(const Application::FramePhaseTimings& last, const GameConfig& game)
{
    BeginUpdate(last);
    if (m_MissingCamera)
    {
        Logger::Log::Error("Player: no camera view for --perf-report. Start a scene with an active camera "
                           "or use --headless for a CPU-only run.");
        return false;
    }
    if (m_Frames.size() != m_Options.PerfFrames)
    {
        Logger::Log::Error("Player: stopped after {} of {} measured frames. Check the scene and game exit requests.",
                           m_Frames.size(), m_Options.PerfFrames);
        return false;
    }

    std::vector<double> periods;
    periods.reserve(m_Frames.size());
    for (const Sample& sample : m_Frames)
        periods.push_back(sample.PeriodMs);
    std::sort(periods.begin(), periods.end());
    const auto percentile = [&](size_t p) { return periods[(periods.size() * p - 1) / 100]; };
    const double median = percentile(50);
    const auto firstLongFrame = std::upper_bound(periods.begin(), periods.end(), 2.0 * median);
    Json report = {
        {"version", 1}, {"scene", game.startupScene}, {"headless", m_Options.Headless},
        {"warmupFrames", m_Options.PerfWarmup}, {"gpuProfiling", m_Profiling},
        {"periodMs", {{"p50", median}, {"p95", percentile(95)}, {"p99", percentile(99)}, {"max", periods.back()}}},
        {"framesOverTwiceMedian", periods.end() - firstLongFrame},
        {"frames", Json::array()}};
    if (m_PipelineStatistics.Requested)
        report["pipelineStatistics"] = {{"requested", true}, {"supported", m_PipelineStatistics.Supported},
                                        {"enabled", m_PipelineStatistics.Enabled}};
    if (!m_Options.Headless)
    {
        report["firstCamera"] = CameraPose(m_FirstCamera);
        report["lastCamera"] = CameraPose(m_LastCamera);
        report["device"] = {{"api", m_Api == Rendering::GraphicsAPI::Metal ? "Metal" : "Vulkan"},
                            {"vendorId", m_Vendor}, {"width", m_Width}, {"height", m_Height},
                            {"requestedVsync", m_VsyncRequested}, {"displayPaced", m_DisplayPaced},
                            {"frameRateLimit", m_FrameRateLimit}, {"graphicsFamily", m_GraphicsFamily},
                            {"computeFamily", m_ComputeFamily}, {"asyncComputeEnabled", m_AsyncComputeEnabled}};
    }
    for (const Sample& sample : m_Frames)
    {
        const auto& cpu = sample.Cpu;
        Json row = {{"periodMs", sample.PeriodMs}, {"pollMs", cpu.PollEventsMs}, {"inputMs", cpu.InputMs},
                    {"appUpdateMs", cpu.AppUpdateMs}, {"engineUpdateMs", cpu.EngineUpdateMs},
                    {"renderMs", cpu.RenderMs}, {"sleepMs", cpu.SleepMs}, {"sync", nullptr}, {"view", nullptr}};
        if (sample.View)
        {
            const auto& view = *sample.View;
            row["view"] = {{"renderWidth", view.RenderWidth}, {"renderHeight", view.RenderHeight},
                           {"outputWidth", view.OutputWidth}, {"outputHeight", view.OutputHeight},
                           {"colorSamples", view.ColorSamples}};
        }
        if (sample.Sync)
        {
            const auto& sync = *sample.Sync;
            row["sync"] = {{"fenceWaitMs", sync.beginFrameWaitMs}, {"acquireMs", sync.acquireMs},
                           {"presentSubmitMs", sync.presentTransitionSubmitMs}, {"presentMs", sync.presentMs},
                           {"lastGpuPeriodMs", sync.frameGpuPeriodMs > 0 ? Json(sync.frameGpuPeriodMs) : Json(nullptr)}};
        }
        if (!m_Options.Headless)
        {
            // These intervals partition RuntimeHost::Render. The device sync and graph counters
            // overlap them: e.g. recordAndSubmitMs is inside executeMs.
            const auto ms = [](Clock::time_point begin, Clock::time_point end) {
                return std::chrono::duration<double, std::milli>(end - begin).count();
            };
            const auto& t = sample.Render;
            row["renderStages"] = {
                {"beginFrameMs", ms(t.Begin, t.DeviceReady)}, {"prepareMs", ms(t.DeviceReady, t.BuildBegin)},
                {"buildFrameGraphMs", ms(t.BuildBegin, t.BuildEnd)}, {"compositeMs", ms(t.BuildEnd, t.ExecuteBegin)},
                {"executeMs", ms(t.ExecuteBegin, t.ExecuteEnd)}, {"finishMs", ms(t.ExecuteEnd, t.Presented)}};
            const auto& graph = sample.Graph;
            row["graphFrame"] = sample.GraphFrameId;
            row["graph"] = {{"compiledPlans", graph.CompiledPlans}, {"planReuses", graph.PlanReuses},
                            {"retainedPlanBytes", graph.RetainedPlanBytes},
                            {"compileMs", graph.CompileMs}, {"scheduleMs", graph.ScheduleMs},
                            {"barriersMs", graph.GenerateBarriersMs}, {"planMs", graph.BuildSubmissionPlanMs},
                            {"recordAndSubmitMs", graph.RecordAndSubmitMs}, {"workerPasses", graph.WorkerPasses},
                            {"barrierEmitMs", graph.BarrierEmitMs}, {"submitMs", graph.QueueSubmitMs},
                            {"submissions", graph.SubmissionsMade},
                            {"computeSubmissions", sample.ComputeSubmissions}, {"queueWaits", sample.QueueWaits}};
            const auto& extraction = sample.LastExtraction;
            row["lastExtraction"] = nullptr;
            if (extraction.WindowTicks != 0)
            {
                row["lastExtraction"] = {
                    {"totalMs", extraction.TotalMs}, {"fast", extraction.FastFrame != 0},
                    {"delta", extraction.DeltaFrame != 0}, {"escalationBits", extraction.EscalationReasonBits},
                    {"patched", extraction.FeedPatchedCount}, {"refreshed", extraction.SubsetRefreshedCount},
                    {"deltaPrepared", extraction.DeltaPreparedCount}};
            }
        }
        report["frames"].push_back(std::move(row));
    }
    // Stream profiles individually. A single JSON tree of all passes multiplies peak memory.
    const auto temporary = FileSystem::MakeTemporarySiblingPath(m_Options.PerfReportPath);
    std::filesystem::path extended;
    const auto& systemPath = FileSystem::SystemPathOf(temporary, extended);
    std::ofstream file(systemPath, std::ios::binary | std::ios::trunc);
    file << '{';
    for (const auto& [key, value] : report.items())
        file << Json(key) << ':' << value << ',';
    file << R"("gpuProfiles":[)";
    bool first = true;
    for (const auto& frame : m_Frames)
    {
        const auto profile = DescribePlayerGpuProfile(frame.GraphFrameId, frame.DeclaredQueues, frame.Profile,
                                                      m_PipelineStatistics);
        if (profile.is_null())
            continue;
        if (!first)
            file << ',';
        first = false;
        file << profile;
    }
    file << "]}\n";
    file.close();
    if (file)
        return FileSystem::PublishFile(temporary, m_Options.PerfReportPath);

    std::error_code ignored;
    std::filesystem::remove(systemPath, ignored);
    Logger::Log::Error("Player: could not write --perf-report '{}'. Check the folder and free space.",
                       PathToUtf8(m_Options.PerfReportPath));
    return false;
}
} // namespace GameEngine
