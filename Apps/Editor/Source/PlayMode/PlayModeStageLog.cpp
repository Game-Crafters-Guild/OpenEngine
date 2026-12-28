#include "PlayMode/PlayModeStageLog.h"

#include "ECS/SystemWaveTrace.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <string>

namespace GameEngine::Editor
{

static float64 ToMilliseconds(uint64 nanoseconds)
{
    return static_cast<float64>(nanoseconds) * 1e-6;
}

void PlayModeStageLog::Begin(std::string_view transition, uint64 frameCount)
{
    if (!m_Transition.empty())
        Write();
    m_Transition = transition;
    m_Stages.clear();
    m_PostedRefreshBeginNs = 0;
    m_FrameCount = frameCount;
    m_IsOwnFrameOver = false;
    m_BeginNs = ECS::SystemWaveTrace::NowNs();
    m_StageBeginNs = m_BeginNs;
}

void PlayModeStageLog::EndStage(std::string_view stage)
{
    if (m_Transition.empty())
        return;
    const uint64 now = ECS::SystemWaveTrace::NowNs();
    m_Stages.push_back({stage, now - m_StageBeginNs});
    m_StageBeginNs = now;
}

void PlayModeStageLog::AddStage(std::string_view stage, uint64 nanoseconds)
{
    if (m_Transition.empty())
        return;
    m_Stages.push_back({stage, nanoseconds});
    m_StageBeginNs += nanoseconds;
}

void PlayModeStageLog::BeginPostedRefresh()
{
    m_PostedRefreshBeginNs = ECS::SystemWaveTrace::NowNs();
}

void PlayModeStageLog::EndPostedRefresh()
{
    if (m_PostedRefreshBeginNs == 0)
        return;
    // The two calls are separate posted actions. A stage that ended between them already holds the time before its end.
    const uint64 beginNs = std::max(m_PostedRefreshBeginNs, m_StageBeginNs);
    AddStage("Hierarchy refresh", ECS::SystemWaveTrace::NowNs() - beginNs);
    m_PostedRefreshBeginNs = 0;
}

void PlayModeStageLog::NotifyFrameStarted(uint64 frameCount)
{
    if (m_Transition.empty() || frameCount == m_FrameCount)
        return;
    m_FrameCount = frameCount;
    if (!m_IsOwnFrameOver)
    {
        m_IsOwnFrameOver = true;
        EndStage("rest of its frame");
        return;
    }
    EndStage("next frame");
    Write();
}

void PlayModeStageLog::Cancel()
{
    m_Transition = {};
}

void PlayModeStageLog::Write()
{
    std::string stages;
    for (const Stage& stage : m_Stages)
        std::format_to(std::back_inserter(stages), "{} {} {:.1f}", stages.empty() ? "" : ",", stage.Name,
                       ToMilliseconds(stage.Nanoseconds));
    Logger::Log::Info("PlayMode: {} took {:.1f} ms:{}", m_Transition, ToMilliseconds(m_StageBeginNs - m_BeginNs),
                      stages);
    m_Transition = {};
}

} // namespace GameEngine::Editor
