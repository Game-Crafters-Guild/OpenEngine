#pragma once

#include "SceneLoadTracker/SceneLoadTracker.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{
enum class SceneResolveBatch : uint32_t;
} // namespace Engine::Renderer

/// The queued and running Frame tickets of the tracker rows that `unit` counts.
std::pair<uint32_t, uint32_t> QueuedAndRunning(const SceneLoadTracker::LoadStatus& status,
                                               SceneLoadTracker::CostUnit unit);

/// While a load pauses the world (SceneLoadRequest::PauseWorldDrawing), logs the counts of each gate once each
/// kLineInterval, and at the resume the time, the frames, the longest frame and the longest wait of each gate.
/// Main thread; a frame between two lines allocates nothing.
class SceneLoadPauseReport
{
  public:
    static constexpr std::chrono::seconds kLineInterval{1};

    /// The resolve batch of the load's entities, from SceneResolveService::EnqueueWorld.
    void SetResolveBatch(Engine::Renderer::SceneResolveBatch batch) { m_ResolveBatch = batch; }

    /// Once per loader tick while the world is paused for the load. `waitingFor` names the load's
    /// step; the report keeps it, so it must be static text. Logs the status line when kLineInterval
    /// has passed since the last one and the tracker holds the load.
    void Tick(std::chrono::steady_clock::time_point now, const std::filesystem::path& scene, std::string_view waitingFor,
              const SceneLoadTracker& tracker);

    /// The summary of the pause, for the resume line: seconds paused, frames paused, the longest frame
    /// and the step at its end, and the longest wait of each gate, the largest named first.
    std::string Summarize(std::chrono::steady_clock::time_point now, const std::filesystem::path& scene,
                          const SceneLoadTracker& tracker);

  private:
    // How long one tracker category held the load without a break, at the last tick.
    struct GateWait
    {
        std::string Id;
        std::chrono::steady_clock::time_point Since{};
        double LongestSeconds = 0.0;
        bool Holding = false;
    };

    void TrackGateWaits(std::chrono::steady_clock::time_point now, const SceneLoadTracker& tracker);
    // Keeps the frame from the last tick to `now` when it is the longest, with `step`, the step at its end.
    void TrackLongestFrame(std::chrono::steady_clock::time_point now, std::string_view step);
    void AppendResolveCounts();

    std::chrono::steady_clock::time_point m_Start{};
    std::chrono::steady_clock::time_point m_NextLine{};
    std::chrono::steady_clock::time_point m_LastTick{};
    std::string_view m_LastStep;
    double m_LongestFrameSeconds = 0.0;
    std::string_view m_LongestFrameStep;
    uint64_t m_Frames = 0;
    Engine::Renderer::SceneResolveBatch m_ResolveBatch{};
    std::vector<GateWait> m_GateWaits;
    // The status line, built in place so that its storage stays across lines.
    std::string m_Line;
};
} // namespace GameEngine
