#include "Panels/CpuProfiler/SlowFrames/SlowFrameNavigator.h"

#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/StyleUtil.h"

#include <array>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kLayoutAssetPath = "UI/panels/CpuProfiler/SlowFrameNavigator.uxml";
constexpr const char* kPreviousId = "slow-frame-previous";
constexpr const char* kPositionId = "slow-frame-position";
constexpr const char* kNextId = "slow-frame-next";
// The ids the constructor looks up. A layout that lacks one does not load.
constexpr std::array<std::string_view, 3> kRequiredIds = {kPreviousId, kPositionId, kNextId};
} // namespace

SlowFrameNavigator::SlowFrameNavigator()
{
    AddClass("slow-frame-navigator");
    UIUtil::SetShown(*this, false);
    std::unique_ptr<UIElement> row = ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!row)
        return;
    m_Previous = dynamic_cast<Button*>(row->FindById(HashStringId(kPreviousId)));
    m_Position = dynamic_cast<Label*>(row->FindById(HashStringId(kPositionId)));
    m_Next = dynamic_cast<Button*>(row->FindById(HashStringId(kNextId)));
    if (m_Previous)
    {
        m_Previous->SetTooltip("Previous slow frame (Left)");
        m_Previous->SetOnClick([this](UIEvent&) { StepBack(); });
    }
    if (m_Next)
    {
        m_Next->SetTooltip("Next slow frame (Right)");
        m_Next->SetOnClick([this](UIEvent&) { StepForward(); });
    }
    AddChild(std::move(row));
}

void SlowFrameNavigator::SetMarks(const SlowFrameMarks* marks)
{
    m_Marks = marks && !marks->Marks().empty() ? marks : nullptr;
    UIUtil::SetShown(*this, m_Marks != nullptr);
    Refresh();
}

void SlowFrameNavigator::SetFrame(std::size_t frame)
{
    m_Frame = frame;
    Refresh();
}

void SlowFrameNavigator::SetCompact(bool compact)
{
    if (m_Compact == compact)
        return;
    m_Compact = compact;
    Refresh();
}

void SlowFrameNavigator::SetOnFrameChosen(std::function<void(std::size_t frame)> onFrameChosen)
{
    m_OnFrameChosen = std::move(onFrameChosen);
}

void SlowFrameNavigator::StepBack()
{
    if (m_Marks)
        Choose(m_Marks->FrameBefore(m_Frame));
}

void SlowFrameNavigator::StepForward()
{
    if (m_Marks)
        Choose(m_Marks->FrameAfter(m_Frame));
}

void SlowFrameNavigator::Choose(std::optional<std::size_t> frame)
{
    if (frame && m_OnFrameChosen)
        m_OnFrameChosen(*frame);
}

void SlowFrameNavigator::Refresh()
{
    if (!m_Marks || !m_Previous || !m_Position || !m_Next)
        return;
    m_Previous->SetEnabled(m_Marks->FrameBefore(m_Frame).has_value());
    m_Next->SetEnabled(m_Marks->FrameAfter(m_Frame).has_value());
    m_Position->SetText(m_Marks->PositionText(m_Frame, m_Compact));
}

} // namespace GameEngine::Editor
