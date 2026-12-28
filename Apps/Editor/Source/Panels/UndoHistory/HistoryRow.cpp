#include "Panels/UndoHistory/HistoryRow.h"

#include "Logger/LogSink.h"
#include "Types/StringId.h"
#include "Types/StringUtils.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/StyleUtil.h"
#include "UI/UIEvents.h"
#include "UndoRedo/UndoRedoService.h"

#include <chrono>
#include <format>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
using HistoryNode = HistoryGraph::Node;

constexpr const char* kStyleAssetPath = "UI/controls/UndoHistory/UndoHistory.css";
constexpr const char* kStepLayoutAssetPath = "UI/controls/UndoHistory/HistoryRevision.uxml";
constexpr const char* kLaneLayoutAssetPath = "UI/controls/UndoHistory/HistoryLane.uxml";
constexpr const char* kHintLayoutAssetPath = "UI/controls/UndoHistory/HistoryNotice.uxml";

constexpr const char* kPassedOverText = "Skipped: the object this step changed no longer exists or is not open. "
                                        "Undo and Redo move past this step without changing anything.";
constexpr const char* kPendingText = "Recorded as a step when a held drag ends or the next edit starts. Undo "
                                     "restores the state from before it.";

std::string FormatStepTime(std::chrono::system_clock::time_point timestamp)
{
    if (timestamp == std::chrono::system_clock::time_point{})
        return {};
    constexpr std::size_t kClockTimeLength = 8; // HH:MM:SS without milliseconds.
    return Logger::FormatTimestamp(timestamp).substr(0, kClockTimeLength);
}

std::string RowTitle(const HistoryRowPlan& plan, const HistoryNode* step, const UndoRedoService& undo)
{
    if (plan.Kind == HistoryRowKind::Pending)
        return undo.GetPendingTitle();
    return step ? step->GetTitle() : "Starting state";
}

std::string RowTooltip(const HistoryRowPlan& plan, const HistoryNode* step, const std::string& title,
                       const std::string& detail)
{
    if (plan.Kind == HistoryRowKind::Pending)
        return title + "\n" + kPendingText;
    if (!step)
        return "The state before the first step. Select it to undo every step.";
    std::string tooltip = title;
    const std::string time = FormatStepTime(step->Timestamp);
    if (!time.empty())
        tooltip += "\nMade at " + time;
    if (plan.StartsBranch)
        tooltip += plan.ParentNumber == 0 ? std::string("\nBranches from the starting state")
                                          : std::format("\nBranches from step {}", plan.ParentNumber);
    if (!detail.empty())
        tooltip += "\n" + detail;
    if (const std::string reason = step->GetSkipReason(); !reason.empty())
        tooltip += std::format("\nSkipped {}. Undo and Redo move past this step.", reason);
    else if (step->PassedOver)
        tooltip += std::string("\n") + kPassedOverText;
    return tooltip;
}

// The part `id` of a layout, without its id: the id only names the part in the file, and each row has the same parts.
UIElement* TakePart(UIElement& layout, const char* id)
{
    UIElement* part = layout.FindById(HashStringId(id));
    part->SetId("");
    return part;
}

// A line on the redo path takes the accent.
void ShowLine(UIElement& line, bool shown, bool next)
{
    UIUtil::SetShown(line, shown);
    UIUtil::SetClassPresent(line, "history-line-next", next);
}

} // namespace

HistoryRow::HistoryRow(StepHandler onStepClicked) : m_OnStepClicked(std::move(onStepClicked))
{
    AddClass("history-row");
    constexpr std::string_view required[] = {"HistoryBranches", "HistoryIndex",   "HistoryCurrent", "HistoryContent",
                                             "HistoryTitle",    "HistorySkipped", "HistoryDetails"};
    auto layout = ControlLayoutLoader::Load(kStepLayoutAssetPath, required);
    m_Step = dynamic_cast<Button*>(layout.get());
    if (!m_Step)
        return;
    m_Step->RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    m_Gutter = TakePart(*m_Step, "HistoryBranches");
    m_Content = m_Step->FindById(HashStringId("HistoryContent"));
    m_Number = dynamic_cast<Label*>(m_Step->FindById(HashStringId("HistoryIndex")));
    m_Title = dynamic_cast<Label*>(m_Step->FindById(HashStringId("HistoryTitle")));
    m_Skipped = dynamic_cast<Label*>(m_Step->FindById(HashStringId("HistorySkipped")));
    m_Details = dynamic_cast<Label*>(m_Step->FindById(HashStringId("HistoryDetails")));
    m_Badge = dynamic_cast<Label*>(m_Step->FindById(HashStringId("HistoryCurrent")));
    m_Step->RegisterEventHandler(kEventButtonClick, [this](UIEvent& event)
    {
        if (!m_TakesClick)
            return;
        m_OnStepClicked(m_StepId);
        event.Stop();
    });
    AddChild(std::move(layout));
}

void HistoryRow::Show(const HistoryRowPlan& plan, const UndoRedoService& undo)
{
    const HistoryNode* step = plan.Kind == HistoryRowKind::Step ? undo.FindHistoryNode(plan.Id) : nullptr;
    // A step can leave the history before the panel plans its rows again. The row then keeps what it shows.
    if (!m_Step || (plan.Kind == HistoryRowKind::Step && !step))
        return;
    const bool pending = plan.Kind == HistoryRowKind::Pending;
    if (m_StepId != plan.Id)
    {
        // A press that began on another step ends without a click.
        UIEvent cancel{};
        cancel.Id = kEventMouseCancel;
        m_Step->OnEvent(cancel);
    }
    m_StepId = plan.Id;
    m_HeightClass = HistoryRowHeightClass(plan);
    m_TakesClick = !pending;

    m_Step->SetId(pending ? std::string("HistoryPending") : "HistoryNode" + std::to_string(plan.Id));
    const std::string title = RowTitle(plan, step, undo);
    const std::string detail = pending ? undo.GetPendingDescription() : step ? step->GetDescription() : std::string{};
    m_Step->SetTooltip(RowTooltip(plan, step, title, detail));
    m_Number->SetText(plan.Number == 0 ? std::string{} : std::to_string(plan.Number));
    m_Title->SetText(pending ? title + " (pending)" : title);
    // The row shows the detail on one line, so the rows with a detail have one height; the tooltip has every line.
    m_Details->SetText(ReplaceAll(detail, "\n", "; "));
    UIUtil::SetShown(*m_Details, !detail.empty());

    ShowGutter(plan.Lanes);
    ShowStateStyle(plan, step && step->PassedOver);
    ShowBadge(plan);
}

void HistoryRow::ShowStateStyle(const HistoryRowPlan& plan, bool passedOver)
{
    const bool pending = plan.Kind == HistoryRowKind::Pending;
    const bool recorded = !pending;
    UIUtil::SetClassPresent(*m_Step, "history-applied", recorded && plan.State == HistoryStepState::Applied);
    UIUtil::SetClassPresent(*m_Step, "history-next", recorded && plan.State == HistoryStepState::Next);
    UIUtil::SetClassPresent(*m_Step, "history-other", recorded && plan.State == HistoryStepState::Other);
    UIUtil::SetClassPresent(*m_Step, "history-pending", pending);
    UIUtil::SetClassPresent(*m_Step, "history-current", plan.Current);
    UIUtil::SetClassPresent(*m_Step, "history-selection", plan.Selection);
    UIUtil::SetClassPresent(*m_Step, "history-passed-over", passedOver);
    UIUtil::SetClassPresent(*m_Content, "history-content-pending", pending);
    UIUtil::SetClassPresent(*m_Title, "history-title-pending", pending);
    UIUtil::SetClassPresent(*m_Title, "history-title-quiet", plan.Selection);
    UIUtil::SetClassPresent(*m_Title, "history-title-passed-over", passedOver);
    m_Skipped->SetId(passedOver ? "HistorySkipped" : "");
    UIUtil::SetShown(*m_Skipped, passedOver);
    // A step of another branch, and a step that Redo applies after the next one, have a quieter title.
    // The number and the detail keep their gray, so they keep 4.5:1 on the panel. A Skipped title has
    // the detail gray already and does not fade, so it is never fainter than its detail.
    const bool canFade = recorded && !passedOver;
    UIUtil::SetClassPresent(*m_Title, "history-faded", canFade && plan.State == HistoryStepState::Other);
    UIUtil::SetClassPresent(*m_Title, "history-faded-redo",
                            canFade && plan.State == HistoryStepState::Next && !plan.RedoNext);
}

void HistoryRow::ShowBadge(const HistoryRowPlan& plan)
{
    m_Badge->SetId(plan.Current ? "HistoryCurrent" : plan.RedoNext ? "HistoryRedoNext" : "");
    m_Badge->SetText(plan.RedoNext ? "Redo" : "Current");
    UIUtil::SetClassPresent(*m_Badge, "history-redo-label", plan.RedoNext);
    UIUtil::SetShown(*m_Badge, plan.Current || plan.RedoNext);
}

// The number of columns changes only with a new plan of the rows, so a scroll adds and removes no element.
void HistoryRow::ShowGutter(const std::vector<HistoryLaneParts>& lanes)
{
    while (m_Lanes.size() > lanes.size())
    {
        m_Gutter->RemoveChild(m_Lanes.back().Root);
        m_Lanes.pop_back();
    }
    while (m_Lanes.size() < lanes.size())
        if (!AddLane())
            return;
    for (std::size_t lane = 0; lane < lanes.size(); ++lane)
        ShowLane(m_Lanes[lane], lanes[lane]);
}

bool HistoryRow::AddLane()
{
    constexpr std::string_view required[] = {"HistoryLineUp", "HistoryLineDown", "HistoryLineLeft", "HistoryLineRight",
                                             "HistoryMark"};
    auto layout = ControlLayoutLoader::Load(kLaneLayoutAssetPath, required);
    if (!layout)
        return false;
    Lane lane;
    lane.Root = layout.get();
    lane.Up = TakePart(*layout, "HistoryLineUp");
    lane.Down = TakePart(*layout, "HistoryLineDown");
    lane.Left = TakePart(*layout, "HistoryLineLeft");
    lane.Right = TakePart(*layout, "HistoryLineRight");
    lane.Mark = TakePart(*layout, "HistoryMark");
    m_Lanes.push_back(lane);
    m_Gutter->AddChild(std::move(layout));
    return true;
}

void HistoryRow::ShowLane(const Lane& lane, const HistoryLaneParts& parts)
{
    ShowLine(*lane.Up, parts.test(HistoryLane::kUp), parts.test(HistoryLane::kUpNext));
    ShowLine(*lane.Down, parts.test(HistoryLane::kDown), parts.test(HistoryLane::kDownNext));
    ShowLine(*lane.Left, parts.test(HistoryLane::kLeft), parts.test(HistoryLane::kLeftNext));
    ShowLine(*lane.Right, parts.test(HistoryLane::kRight), parts.test(HistoryLane::kRightNext));
    // A line that a connector crosses has a gap around the connector.
    UIUtil::SetClassPresent(*lane.Up, "history-line-up-crossed", parts.test(HistoryLane::kCrossed));
    UIUtil::SetClassPresent(*lane.Down, "history-line-down-crossed", parts.test(HistoryLane::kCrossed));
    UIUtil::SetShown(*lane.Mark, parts.test(HistoryLane::kMark));
    UIUtil::SetClassPresent(*lane.Mark, "history-node-applied", parts.test(HistoryLane::kApplied));
    UIUtil::SetClassPresent(*lane.Mark, "history-node-next", parts.test(HistoryLane::kNext));
    UIUtil::SetClassPresent(*lane.Mark, "history-node-pending", parts.test(HistoryLane::kPending));
    UIUtil::SetClassPresent(*lane.Mark, "history-node-current", parts.test(HistoryLane::kCurrent));
    UIUtil::SetClassPresent(*lane.Mark, "history-node-fork", parts.test(HistoryLane::kFork));
    UIUtil::SetClassPresent(*lane.Mark, "history-node-passed-over", parts.test(HistoryLane::kPassedOver));
}

void HistoryRow::ShowNotices(const std::string& error, bool emptyHint)
{
    if (!error.empty() && !m_ErrorNotice)
    {
        auto notice = std::make_unique<EditorUI::InspectorNotice>(error, EditorUI::InspectorNotice::Kind::Error);
        m_ErrorNotice = notice.get();
        AddChild(std::move(notice));
    }
    if (m_ErrorNotice)
    {
        m_ErrorNotice->SetText(error);
        m_ErrorNotice->SetId(error.empty() ? "" : "HistoryError");
        UIUtil::SetShown(*m_ErrorNotice, !error.empty());
    }
    if (emptyHint && !m_EmptyHint)
    {
        constexpr std::string_view required[] = {"HistoryNotice"};
        auto hint = ControlLayoutLoader::Load(kHintLayoutAssetPath, required);
        if (!hint)
            return;
        hint->RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
        m_EmptyHint = hint.get();
        AddChild(std::move(hint));
    }
    if (m_EmptyHint)
    {
        m_EmptyHint->SetId(emptyHint ? "HistoryEmpty" : "");
        UIUtil::SetShown(*m_EmptyHint, emptyHint);
    }
}

float HistoryRow::GetStepHeight() const
{
    return m_Step ? m_Step->GetLayoutHeight() : 0.0f;
}

float HistoryRow::GetNoticesHeight() const
{
    return GetLayoutHeight() - GetStepHeight();
}

} // namespace GameEngine::Editor
