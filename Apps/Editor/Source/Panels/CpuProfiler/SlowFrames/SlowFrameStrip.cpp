#include "Panels/CpuProfiler/SlowFrames/SlowFrameStrip.h"

#include "UI/ElementBuilder.h"
#include "UI/StyleProperties.h"
#include "UI/StyleUtil.h"
#include "UI/UIEvents.h"
#include "UI/UIStyle.h"

#include <memory>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kHoveredClass = "cpu-profiler-mark-shape-hovered";
} // namespace

SlowFrameStrip::SlowFrameStrip()
{
    AddClass("cpu-profiler-mark-strip");
}

void SlowFrameStrip::SetMarks(const SlowFrameMarks* marks)
{
    m_Marks = marks;
    m_Groups.clear();
    m_LastClickedFrame.reset();
    PostRebuild();
}

void SlowFrameStrip::SetSelectedFrame(std::size_t frame)
{
    m_SelectedFrame = frame;
    if (m_LastClickedFrame != frame)
        m_LastClickedFrame.reset();
    SyncSelection();
}

void SlowFrameStrip::SetOnFrameClicked(std::function<void(std::size_t frame)> onFrameClicked)
{
    m_OnFrameClicked = std::move(onFrameClicked);
}

void SlowFrameStrip::OnPostLayout()
{
    if (m_Marks && GetLayoutWidth() != m_GroupedWidthPx)
        PostRebuild();
}

void SlowFrameStrip::PostRebuild()
{
    if (m_RebuildPosted)
        return;
    m_RebuildPosted = PostAction([this] {
        m_RebuildPosted = false;
        Rebuild();
    });
}

void SlowFrameStrip::Rebuild()
{
    RemoveAllChildren();
    m_Shapes.clear();
    m_GroupedWidthPx = GetLayoutWidth();
    m_Groups = m_Marks && m_GroupedWidthPx > 0.0f ? m_Marks->GroupsAt(m_GroupedWidthPx)
                                                  : std::vector<SlowFrameMarks::Group>();
    for (std::size_t index = 0; index < m_Groups.size(); ++index)
    {
        const SlowFrameMarks::Group& group = m_Groups[index];
        std::unique_ptr<UIElement> shape = UI::Element<UIElement>().Class("cpu-profiler-mark-shape").Build();
        shape->Style()
            .Set(Style::PositionLeft, StyleLength::Px(group.Left - group.HitLeft))
            .Set(Style::Width, StyleLength::Px(group.Right - group.Left));
        UIUtil::SetClassPresent(*shape, "cpu-profiler-mark-shape-slowest", m_Marks->HoldsSlowest(group));
        m_Shapes.push_back(shape.get());

        std::unique_ptr<UIElement> hitBox = UI::Element<UIElement>().Class("cpu-profiler-mark").Build();
        hitBox->Style()
            .Set(Style::PositionLeft, StyleLength::Px(group.HitLeft))
            .Set(Style::Width, StyleLength::Px(group.HitRight - group.HitLeft));
        hitBox->SetTooltip(m_Marks->Describe(group));
        // The line of the chart is below the mark.
        hitBox->SetTooltipPlacement(TooltipPlacement::Above);
        UIElement* const drawn = m_Shapes.back();
        hitBox->RegisterEventHandler(kEventMouseEnter, [drawn](UIEvent&) { drawn->AddClass(kHoveredClass); });
        hitBox->RegisterEventHandler(kEventMouseLeave, [drawn](UIEvent&) { drawn->RemoveClass(kHoveredClass); });
        hitBox->RegisterEventHandler(kEventMouseDown, [this, index](UIEvent& e) {
            if (e.Button != 0)
                return;
            OnGroupPressed(index);
            e.Stop();
        });
        hitBox->AddChild(std::move(shape));
        AddChild(std::move(hitBox));
    }
    SyncSelection();
}

void SlowFrameStrip::SyncSelection()
{
    for (std::size_t index = 0; index < m_Shapes.size() && index < m_Groups.size(); ++index)
        UIUtil::SetClassPresent(*m_Shapes[index], "cpu-profiler-mark-shape-selected",
                                m_Marks->Holds(m_Groups[index], m_SelectedFrame));
}

void SlowFrameStrip::OnGroupPressed(std::size_t group)
{
    if (!m_Marks || group >= m_Groups.size() || !m_OnFrameClicked)
        return;
    const std::size_t frame = m_Marks->FrameForClick(m_Groups[group], m_LastClickedFrame);
    m_LastClickedFrame = frame;
    m_OnFrameClicked(frame);
}

} // namespace GameEngine::Editor
