#include "SceneLoadPauseReport.h"

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <utility>

namespace GameEngine
{
namespace
{
using Clock = std::chrono::steady_clock;

// Seconds as a fraction; the report reads steady times that do not go back.
using Seconds = std::chrono::duration<double>;

// The tracker row of the texture uploads; TextureService registers it.
constexpr std::string_view kTextureUploadCategory = "render.texture-upload";

// The queued and running Frame tickets of the tracker row `id`; zeros when no owner registered it.
std::pair<uint32_t, uint32_t> QueuedAndRunningOf(const SceneLoadTracker::LoadStatus& status, std::string_view id)
{
    const auto row = std::ranges::find(status.Categories, id, &SceneLoadTracker::CategoryStatus::Id);
    if (row == status.Categories.end())
        return {0, 0};
    return {row->Queued, row->Running};
}
} // namespace

std::pair<uint32_t, uint32_t> QueuedAndRunning(const SceneLoadTracker::LoadStatus& status,
                                               SceneLoadTracker::CostUnit unit)
{
    std::pair<uint32_t, uint32_t> tickets{0, 0};
    for (const SceneLoadTracker::CategoryStatus& row : status.Categories)
        if (row.Unit == unit)
        {
            tickets.first += row.Queued;
            tickets.second += row.Running;
        }
    return tickets;
}

void SceneLoadPauseReport::Tick(Clock::time_point now, const std::filesystem::path& scene, std::string_view waitingFor,
                                const SceneLoadTracker& tracker)
{
    if (m_Frames++ == 0)
    {
        m_Start = now;
        m_NextLine = now + kLineInterval;
    }
    else
        TrackLongestFrame(now, waitingFor);
    m_LastTick = now;
    m_LastStep = waitingFor;
    TrackGateWaits(now, tracker);
    if (now < m_NextLine)
        return;
    m_NextLine = now + kLineInterval;
    const SceneLoadTracker::LoadStatus& status = tracker.GetStatus();
    if (status.ReadyToShow)
        return;

    m_Line.clear();
    std::format_to(std::back_inserter(m_Line), "SceneLoad: '{}' paused for {:.1f} s and {} frame(s), waiting for {}; ",
                   PathToUtf8(scene), Seconds(now - m_Start).count(), m_Frames, waitingFor);
    AppendResolveCounts();
    const auto [uploadsQueued, uploadsRunning] = QueuedAndRunningOf(status, kTextureUploadCategory);
    std::format_to(std::back_inserter(m_Line), "texture uploads {} queued, {} running; ", uploadsQueued,
                   uploadsRunning);
    const auto [buildsQueued, buildsRunning] = QueuedAndRunning(status, SceneLoadTracker::CostUnit::Pipelines);
    const auto [compilesQueued, compilesRunning] = QueuedAndRunning(status, SceneLoadTracker::CostUnit::Variants);
    std::format_to(std::back_inserter(m_Line),
                   "pipeline builds {} queued, {} running; shader compiles {} queued, {} running; holding: {}",
                   buildsQueued, buildsRunning, compilesQueued, compilesRunning, tracker.Describe());
    Logger::Log::Info("{}", m_Line);
}

void SceneLoadPauseReport::AppendResolveCounts()
{
    EngineCore& engine = EngineCore::GetInstance();
    std::format_to(std::back_inserter(m_Line), "asset loads in flight {}; ",
                   engine.GetAssetManager().GetInFlightLoadCount());
    Engine::Renderer::RenderingLoop* loop = engine.GetRenderingLoop();
    if (!loop)
        return;
    const Engine::Renderer::SceneResolveService& resolve = loop->GetSceneResolveService();
    const Engine::Renderer::SceneResolveBatchProgress batch = resolve.BatchProgress(m_ResolveBatch);
    const Engine::Renderer::SceneResolveCounts counts = resolve.Counts();
    std::format_to(std::back_inserter(m_Line),
                   "scene resolve {} of {} item(s) done; models {} loading, {} of these behind the others "
                   "with {} first, {} parsing surfaces, {} ready with no entity bound; materials {} loading, "
                   "{} parsing surfaces; ",
                   batch.Done, batch.Total, counts.LoadingModels, counts.ModelsInLine,
                   counts.IsReadingSizes ? "the nearest" : "the largest on screen", counts.PreparingModels,
                   counts.ModelsWithNoEntityBound, counts.LoadingMaterials, counts.PreparingMaterials);
}

void SceneLoadPauseReport::TrackGateWaits(Clock::time_point now, const SceneLoadTracker& tracker)
{
    for (const SceneLoadTracker::CategoryStatus& row : tracker.GetStatus().Categories)
    {
        auto wait = std::ranges::find(m_GateWaits, row.Id, &GateWait::Id);
        if (wait == m_GateWaits.end())
        {
            if (!row.HoldsReady())
                continue;
            wait = m_GateWaits.insert(m_GateWaits.end(), GateWait{.Id = row.Id});
        }
        if (!row.HoldsReady())
        {
            wait->Holding = false;
            continue;
        }
        if (!wait->Holding)
        {
            wait->Holding = true;
            wait->Since = now;
        }
        wait->LongestSeconds = std::max(wait->LongestSeconds, Seconds(now - wait->Since).count());
    }
}

void SceneLoadPauseReport::TrackLongestFrame(Clock::time_point now, std::string_view step)
{
    const double seconds = Seconds(now - m_LastTick).count();
    if (seconds <= m_LongestFrameSeconds)
        return;
    m_LongestFrameSeconds = seconds;
    m_LongestFrameStep = step;
}

std::string SceneLoadPauseReport::Summarize(Clock::time_point now, const std::filesystem::path& scene,
                                            const SceneLoadTracker& tracker)
{
    // The frame that ends at the resume is the last paused frame.
    if (m_Frames != 0)
        TrackLongestFrame(now, m_LastStep);
    TrackGateWaits(now, tracker);
    std::ranges::sort(m_GateWaits, std::ranges::greater{}, &GateWait::LongestSeconds);
    std::string text = std::format("SceneLoad: '{}' paused the world for {:.2f} s and {} frame(s)", PathToUtf8(scene),
                                   Seconds(now - m_Start).count(), m_Frames);
    if (!m_LongestFrameStep.empty())
        std::format_to(std::back_inserter(text), "; the longest frame took {:.2f} s, while the load waited for {}",
                       m_LongestFrameSeconds, m_LongestFrameStep);
    if (m_GateWaits.empty())
        return text + "; no gate held it";
    std::format_to(std::back_inserter(text), "; the longest wait of one gate: {} for {:.1f} s (each gate: ",
                   m_GateWaits.front().Id, m_GateWaits.front().LongestSeconds);
    for (std::size_t i = 0; i < m_GateWaits.size(); ++i)
        std::format_to(std::back_inserter(text), "{}{} {:.1f} s", i == 0 ? "" : ", ", m_GateWaits[i].Id,
                       m_GateWaits[i].LongestSeconds);
    return text + ")";
}
} // namespace GameEngine
