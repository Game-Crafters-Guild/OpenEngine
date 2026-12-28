#pragma once

#include "Panels/CpuProfiler/SlowFrames/SlowFrameMarks.h"
#include "UI/UIElement.h"

#include <cstddef>
#include <functional>
#include <optional>

namespace GameEngine
{
class Button;
class Label;
} // namespace GameEngine

namespace GameEngine::Editor
{

/// The buttons to the slow frame before and after the shown frame of a paused CPU Profiler panel, and the place of that
/// frame among the slow frames between them. Hidden while the panel is live. UI thread only.
class SlowFrameNavigator final : public UIElement
{
  public:
    SlowFrameNavigator();

    /// Steps through `marks`, which the host keeps until the next call. Null hides the control.
    void SetMarks(const SlowFrameMarks* marks);
    /// The frame that the panel shows.
    void SetFrame(std::size_t frame);
    /// Shortens the text, for a narrow panel.
    void SetCompact(bool compact);
    /// Called with the frame of each step.
    void SetOnFrameChosen(std::function<void(std::size_t frame)> onFrameChosen);

    /// Go to the slow frame before or after the shown one. No step at the first or the last slow frame.
    void StepBack();
    void StepForward();

  private:
    void Choose(std::optional<std::size_t> frame);
    void Refresh();

    // Built in the constructor from the layout; null only when the layout did not load, which is logged.
    Button* m_Previous = nullptr;
    Button* m_Next = nullptr;
    Label* m_Position = nullptr;
    const SlowFrameMarks* m_Marks = nullptr;
    std::size_t m_Frame = 0;
    bool m_Compact = false;
    std::function<void(std::size_t)> m_OnFrameChosen;
};

} // namespace GameEngine::Editor
