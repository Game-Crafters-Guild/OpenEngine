#pragma once

#include "Panels/CpuProfiler/SlowFrames/SlowFrameMarks.h"
#include "UI/UIElement.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <vector>

namespace GameEngine::Editor
{

/// The marks over the top edge of a paused CPU Profiler chart. Each group of marks is an element that is as wide as the
/// part of the strip that takes it (SlowFrameMarks::Group), so the hover, the cursor, the tooltip and the click go to
/// the nearest group. The host gives the strip the width of the chart. UI thread only.
class SlowFrameStrip final : public UIElement
{
  public:
    SlowFrameStrip();

    /// Shows `marks`, which the host keeps until the next call. Null shows none.
    void SetMarks(const SlowFrameMarks* marks);
    /// Shows the group that holds `frame` as the selected one.
    void SetSelectedFrame(std::size_t frame);
    /// Called with the frame that a click on a group selects.
    void SetOnFrameClicked(std::function<void(std::size_t frame)> onFrameClicked);

    void OnPostLayout() override;

  private:
    // The tree does not change inside a layout pass or an event of its elements, so the groups are made after it.
    void PostRebuild();
    void Rebuild();
    void SyncSelection();
    void OnGroupPressed(std::size_t group);

    const SlowFrameMarks* m_Marks = nullptr;
    std::vector<SlowFrameMarks::Group> m_Groups;
    // The drawn shape of each group.
    std::vector<UIElement*> m_Shapes;
    float m_GroupedWidthPx = 0.0f;
    std::size_t m_SelectedFrame = 0;
    // The frame that the last click on a mark selected, until something else selects another frame.
    std::optional<std::size_t> m_LastClickedFrame;
    bool m_RebuildPosted = false;
    std::function<void(std::size_t)> m_OnFrameClicked;
};

} // namespace GameEngine::Editor
