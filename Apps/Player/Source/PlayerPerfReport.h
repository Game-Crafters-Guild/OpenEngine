#pragma once

#include "Core/Application.h"
#include "ECSModules/Rendering/Systems/RenderExtractionStats.h"
#include "Engine/Hosting/RuntimeHost.h"
#include "Engine/Rendering/Camera.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <chrono>
#include <optional>
#include <span>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace GameEngine
{
struct GameConfig;
struct PlayerRunOptions;
class RuntimeFrameReadback;

struct PlayerPipelineStatistics
{
    bool Requested = false;
    bool Supported = false;
    bool Enabled = false;
};

/// Match delayed results to the queue declarations saved at submission. Return null without a matching profile.
nlohmann::json DescribePlayerGpuProfile(uint64_t graphFrame, std::span<const uint8_t> declaredQueues,
                                        const Rendering::RenderGraph::RGFrame::RGProfilingSnapshot& profile,
                                        PlayerPipelineStatistics statistics);

/// One desktop Player run. Collect on the main thread and serialize only after the loop stops.
class PlayerPerfReport
{
public:
    explicit PlayerPerfReport(const PlayerRunOptions& options);

    void BeginUpdate(const Application::FramePhaseTimings& previous);
    RuntimeRenderTimestamps& RenderTimestamps() { return m_RenderTimestamps; }
    void BeforeSubmit(RuntimeFrameReadback& readback);
    bool EndRender(bool ready, bool rendered);
    bool Write(const Application::FramePhaseTimings& last, const GameConfig& game);

private:
    using Clock = std::chrono::steady_clock;
    using GraphFrame = Rendering::RenderGraph::RGFrame;
    struct ViewSample
    {
        uint32_t RenderWidth;
        uint32_t RenderHeight;
        uint32_t OutputWidth;
        uint32_t OutputHeight;
        uint32_t ColorSamples;
    };
    struct Sample
    {
        double PeriodMs = 0;
        Application::FramePhaseTimings Cpu;
        std::optional<Rendering::IDevice::FrameSyncTimings> Sync;
        std::optional<ViewSample> View;
        uint64_t GraphFrameId = 0;
        RuntimeRenderTimestamps Render;
        GraphFrame::FrameStats Graph;
        Engine::Renderer::RenderExtractionStats LastExtraction;
        uint32_t ComputeSubmissions = 0;
        uint32_t QueueWaits = 0;
        std::vector<uint8_t> DeclaredQueues;
        GraphFrame::RGProfilingSnapshot Profile;
    };

    void CollectProfile(const GraphFrame& graph);

    const PlayerRunOptions& m_Options;
    RuntimeRenderTimestamps m_RenderTimestamps;
    std::optional<Engine::Renderer::Camera> m_FirstCamera;
    std::optional<Engine::Renderer::Camera> m_LastCamera;
    std::vector<Sample> m_Frames;
    Clock::time_point m_UpdateStart;
    uint32_t m_WarmupLeft;
    uint32_t m_DrainLeft = 0;
    bool m_Pending = false;
    bool m_MissingCamera = false;
    bool m_Profiling = false;
    PlayerPipelineStatistics m_PipelineStatistics;
    bool m_AsyncComputeEnabled = false;

    // The view is copied. The graph and device are borrowed until this Render returns.
    std::optional<ViewSample> m_View;
    GraphFrame* m_Graph = nullptr;
    Rendering::IDevice* m_Device = nullptr;
    Rendering::GraphicsAPI m_Api = Rendering::GraphicsAPI::Auto;
    uint32_t m_Vendor = 0;
    uint32_t m_GraphicsFamily = 0;
    uint32_t m_ComputeFamily = 0;
    uint32_t m_Width = 0;
    uint32_t m_Height = 0;
    bool m_VsyncRequested = false;
    bool m_DisplayPaced = false;
    uint32_t m_FrameRateLimit = 0;
};
} // namespace GameEngine
