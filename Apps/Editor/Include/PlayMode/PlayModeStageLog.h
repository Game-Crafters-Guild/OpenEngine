#pragma once

#include "Types/Types.h"

#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

/**
 * @brief Times the stages of a Play start or of a Stop, and writes them to the log as one line when the first
 * whole frame after it ends.
 *
 * The stages follow each other without a gap, so their sum is the total. The two frame stages include the wait for the
 * display. The clock is SystemWaveTrace::NowNs, the time line of FramePhaseHistory. Main thread only.
 */
class PlayModeStageLog
{
  public:
    /// Starts the times of `transition`, the first word of the line. A line that still waits for its frame is
    /// written first. The names here and below are string literals: the log keeps the views. `frameCount` is
    /// Application::GetFrameCount() now.
    void Begin(std::string_view transition, uint64 frameCount);
    /// Ends the running stage under `stage` and starts the next one.
    void EndStage(std::string_view stage);
    /// Adds a stage that was timed elsewhere, inside the running stage. The running stage does not count its time.
    void AddStage(std::string_view stage, uint64 nanoseconds);
    /// Brackets the refresh that a transition posts to the Hierarchy panel. It runs after the transition: at the end
    /// of the event that started it, or in a later UI update.
    void BeginPostedRefresh();
    void EndPostedRefresh();
    /// Call it at the start of each update with Application::GetFrameCount(). An event handler runs before the update
    /// of its own frame, so only a changed count ends a frame: the first change ends the frame of the transition, and
    /// the second one ends the first whole frame after it and writes the line.
    void NotifyFrameStarted(uint64 frameCount);
    /// Drops the times of a transition that did not take place.
    void Cancel();

  private:
    struct Stage
    {
        std::string_view Name;
        uint64 Nanoseconds = 0;
    };

    void Write();

    std::string_view m_Transition; // empty while no transition is timed
    std::vector<Stage> m_Stages;
    uint64 m_BeginNs = 0;
    uint64 m_StageBeginNs = 0;
    uint64 m_PostedRefreshBeginNs = 0; // 0 while no posted refresh runs
    uint64 m_FrameCount = 0;           // of the frame that runs
    bool m_IsOwnFrameOver = false;
};

} // namespace GameEngine::Editor
