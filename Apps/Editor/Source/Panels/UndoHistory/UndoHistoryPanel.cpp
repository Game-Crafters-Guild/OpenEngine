#include "Panels/UndoHistory/UndoHistoryPanel.h"

#include "Logger/LogSink.h"
#include "Panels/ConfirmActionModal.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UndoRedo/UndoRedoService.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <bitset>
#include <chrono>
#include <cstring>
#include <format>
#include <limits>
#include <string>

namespace GameEngine {

namespace {

constexpr std::size_t kLaneUp = 0;
constexpr std::size_t kLaneDown = 1;
constexpr std::size_t kLaneLeft = 2;
constexpr std::size_t kLaneRight = 3;
constexpr std::size_t kLaneMark = 4;
constexpr std::size_t kLaneCurrent = 5;
constexpr std::size_t kLaneFork = 6;
constexpr std::size_t kLanePassedOver = 7;
// The line parts on the path that Redo takes from the current step.
constexpr std::size_t kLaneUpNext = 8;
constexpr std::size_t kLaneDownNext = 9;
constexpr std::size_t kLaneLeftNext = 10;
constexpr std::size_t kLaneRightNext = 11;
// The connector crosses the line of another branch in this column, so that line has a gap.
constexpr std::size_t kLaneCrossed = 12;
constexpr std::size_t kLaneApplied = 13;
constexpr std::size_t kLaneNext = 14;
constexpr std::size_t kLanePending = 15;
constexpr std::size_t kLanePartCount = 16;

using HistoryLaneParts = std::bitset<kLanePartCount>;
using NodeId = Editor::HistoryGraph::NodeId;
using HistoryNode = Editor::HistoryGraph::Node;

// The line target of the column that leads down to the pending row.
constexpr NodeId kPendingTarget = std::numeric_limits<NodeId>::max();

constexpr const char* kPassedOverText = "Skipped: the object this step changed no longer exists. Undo and Redo "
                                        "move past this step without changing anything.";
constexpr const char* kPendingText = "Recorded as a step when a held drag ends or the next edit starts. Undo "
                                     "restores the state from before it.";
constexpr const char* kClearTooltip = "Remove every step of every branch. Clear cannot be undone.";
constexpr const char* kNothingToClear = "Nothing to clear.";

// Applied: on the path from the starting state to the current step. Next: on the path Redo takes.
// Other: reached only by a click on its row.
enum class StepState
{
    Applied,
    Next,
    Other
};

} // namespace

struct UndoHistoryPanel::RowPlan
{
    // Null for the starting state and the pending row.
    const HistoryNode* Node = nullptr;
    NodeId Id = 0;
    // The order the step was made in; 0 for the starting state.
    std::size_t Number = 0;
    bool Pending = false;
    StepState State = StepState::Applied;
    // True for the first step Redo applies.
    bool RedoNext = false;
    // True when the row starts a branch of a fork; ParentNumber is then the fork's number.
    bool StartsBranch = false;
    std::size_t ParentNumber = 0;
    std::vector<HistoryLaneParts> Lanes;
};

namespace {

// Keeps the part `id` when `keep`, else removes it. A kept line on the redo path takes the accent, and
// a kept line that a connector crosses takes `crossedClass`, which leaves a gap around the connector.
void KeepHistoryLanePart(UIElement& lane, const char* id, bool keep, bool next, const char* crossedClass)
{
    auto* part = lane.FindById(HashStringId(id));
    if (!keep)
    {
        lane.RemoveChild(part);
        return;
    }
    part->SetId("");
    if (next)
        part->AddClass("history-line-next");
    if (crossedClass)
        part->AddClass(crossedClass);
}

std::unique_ptr<UIElement> BuildHistoryLane(const HistoryLaneParts& parts)
{
    // A column with no line and no mark keeps only its width.
    if (parts.none())
        return Editor::ControlLayoutLoader::Load("UI/controls/UndoHistory/HistoryLaneEmpty.uxml", {});
    constexpr std::string_view required[] = {"HistoryLineUp", "HistoryLineDown", "HistoryLineLeft", "HistoryLineRight", "HistoryMark"};
    auto lane = Editor::ControlLayoutLoader::Load("UI/controls/UndoHistory/HistoryLane.uxml", required);
    if (!lane)
        return nullptr;
    UIElement* mark = lane->FindById(HashStringId("HistoryMark"));
    if (parts.test(kLaneApplied))
        mark->AddClass("history-node-applied");
    if (parts.test(kLaneNext))
        mark->AddClass("history-node-next");
    if (parts.test(kLanePending))
        mark->AddClass("history-node-pending");
    if (parts.test(kLaneCurrent))
        mark->AddClass("history-node-current");
    if (parts.test(kLaneFork))
        mark->AddClass("history-node-fork");
    if (parts.test(kLanePassedOver))
        mark->AddClass("history-node-passed-over");
    const bool crossed = parts.test(kLaneCrossed);
    KeepHistoryLanePart(*lane, "HistoryLineUp", parts.test(kLaneUp), parts.test(kLaneUpNext),
                        crossed ? "history-line-up-crossed" : nullptr);
    KeepHistoryLanePart(*lane, "HistoryLineDown", parts.test(kLaneDown), parts.test(kLaneDownNext),
                        crossed ? "history-line-down-crossed" : nullptr);
    KeepHistoryLanePart(*lane, "HistoryLineLeft", parts.test(kLaneLeft), parts.test(kLaneLeftNext), nullptr);
    KeepHistoryLanePart(*lane, "HistoryLineRight", parts.test(kLaneRight), parts.test(kLaneRightNext), nullptr);
    KeepHistoryLanePart(*lane, "HistoryMark", parts.test(kLaneMark), false, nullptr);
    return lane;
}

std::string FormatTimestamp(std::chrono::system_clock::time_point timestamp)
{
    if (timestamp == std::chrono::system_clock::time_point{})
        return {};
    constexpr std::size_t kClockTimeLength = 8; // HH:MM:SS without milliseconds.
    return Logger::FormatTimestamp(timestamp).substr(0, kClockTimeLength);
}

bool IsSelectionStep(const HistoryNode& node)
{
    return Editor::IsSelectionStepTypeName(node.GetTypeName());
}

const char* StateClass(StepState state)
{
    switch (state)
    {
    case StepState::Applied:
        return "history-applied";
    case StepState::Next:
        return "history-next";
    case StepState::Other:
        return "history-other";
    }
    return "history-other";
}

// The lowest free column right of `after`: a later branch of a fork takes it for its line to `target`.
std::size_t TakeFreeLane(std::vector<NodeId>& lineTargets, std::size_t after, NodeId target)
{
    std::size_t lane = after + 1;
    while (lane < lineTargets.size() && lineTargets[lane] != 0)
        ++lane;
    if (lane >= lineTargets.size())
        lineTargets.resize(lane + 1, 0);
    lineTargets[lane] = target;
    return lane;
}

// One row visited in the order the rows are shown: a step's first child continues its column, and
// each later child starts a branch in a column of its own. The pending row follows the current step.
struct LaneVisit
{
    const HistoryNode* Node = nullptr;
    std::size_t Lane = 0;
    bool StartsBranch = false;
    std::size_t ParentNumber = 0;
    bool Pending = false;
};

// The ids on the undo and redo paths, to give each row its state.
struct PathSets
{
    FlatSet<NodeId> Applied;
    FlatSet<NodeId> Next;
    NodeId RedoNext = 0;
};

PathSets ReadPaths(const Editor::UndoRedoService& undo, bool pending)
{
    PathSets paths;
    for (NodeId id : undo.GetUndoPath())
        paths.Applied.Insert(id);
    // A pending action becomes the next step first, so Redo has nothing to apply then.
    if (pending)
        return paths;
    const std::vector<NodeId> redo = undo.GetRedoPath();
    for (NodeId id : redo)
        paths.Next.Insert(id);
    paths.RedoNext = redo.empty() ? 0 : redo.front();
    return paths;
}

// What one row's gutter draws, read before the row takes or frees a column.
struct RowLines
{
    // The column of the row's mark.
    std::size_t Lane = 0;
    // For each column, the step that a line passing this row leads down to; 0 for none.
    std::vector<NodeId> Through;
    bool HasUp = false;
    bool UpNext = false;
    // The step that the line below the mark leads to; 0 for none.
    NodeId DownTarget = 0;
    // The columns of the later branches, left to right, and the step each one leads to.
    std::vector<std::size_t> BranchLanes;
    std::vector<NodeId> BranchTargets;
};

bool LeadsToNext(const FlatSet<NodeId>& next, NodeId target)
{
    return target != 0 && next.Contains(target);
}

// The columns of one row: lines that pass it, its mark, and the connector to its later branches.
std::vector<HistoryLaneParts> DrawRowLanes(const RowLines& lines, const FlatSet<NodeId>& next,
                                           const HistoryLaneParts& mark)
{
    // A branch column is always right of the mark, so 0 means that no branch leads to the next step.
    std::size_t nextBranchLane = 0;
    for (std::size_t branch = 0; branch < lines.BranchLanes.size(); ++branch)
        if (LeadsToNext(next, lines.BranchTargets[branch]))
            nextBranchLane = lines.BranchLanes[branch];
    const std::size_t lastBranchLane = lines.BranchLanes.empty() ? lines.Lane : lines.BranchLanes.back();
    std::size_t width = std::max(lastBranchLane, lines.Lane) + 1;
    for (std::size_t column = 0; column < lines.Through.size(); ++column)
        if (lines.Through[column] != 0)
            width = std::max(width, column + 1);

    std::vector<HistoryLaneParts> lanes(width);
    for (std::size_t column = 0; column < width; ++column)
    {
        HistoryLaneParts& parts = lanes[column];
        const NodeId through = column < lines.Through.size() ? lines.Through[column] : 0;
        if (through != 0)
        {
            parts.set(kLaneUp);
            parts.set(kLaneDown);
            parts.set(kLaneUpNext, LeadsToNext(next, through));
            parts.set(kLaneDownNext, LeadsToNext(next, through));
        }
        if (column == lines.Lane)
        {
            parts |= mark;
            parts.set(kLaneMark);
            parts.set(kLaneUp, lines.HasUp);
            parts.set(kLaneUpNext, lines.UpNext);
            parts.set(kLaneDown, lines.DownTarget != 0);
            parts.set(kLaneDownNext, LeadsToNext(next, lines.DownTarget));
            parts.set(kLaneRight, !lines.BranchLanes.empty());
            parts.set(kLaneRightNext, nextBranchLane != 0);
        }
        else if (column > lines.Lane && column <= lastBranchLane)
        {
            parts.set(kLaneLeft);
            parts.set(kLaneRight, column < lastBranchLane);
            parts.set(kLaneLeftNext, nextBranchLane >= column);
            parts.set(kLaneRightNext, nextBranchLane > column);
            parts.set(kLaneCrossed, through != 0);
            if (std::find(lines.BranchLanes.begin(), lines.BranchLanes.end(), column) != lines.BranchLanes.end())
            {
                parts.set(kLaneDown);
                parts.set(kLaneDownNext, column == nextBranchLane);
            }
        }
    }
    return lanes;
}

StepState StateOf(const PathSets& paths, const HistoryNode* node)
{
    if (!node || paths.Applied.Contains(node->Id))
        return StepState::Applied;
    return paths.Next.Contains(node->Id) ? StepState::Next : StepState::Other;
}

} // namespace

// The rows in the order shown: each step, then the pending row when the step is current, then its
// first child's whole line, then each later branch. A column carries a line down to the row it leads to.
std::vector<UndoHistoryPanel::RowPlan> UndoHistoryPanel::PlanHistoryRows(const Editor::UndoRedoService& undo)
{
    FlatMap<NodeId, std::vector<const HistoryNode*>> children;
    for (const auto& node : undo.GetHistoryNodes())
        children.GetOrInsert(node.Parent).push_back(&node);
    const bool pending = undo.GetPendingActionId() != 0;
    const PathSets paths = ReadPaths(undo, pending);
    const NodeId current = undo.GetCurrentNodeId();

    std::vector<RowPlan> rows;
    rows.reserve(undo.GetHistoryNodes().size() + 2);
    std::vector<NodeId> lineTargets;
    std::vector<LaneVisit> visits{{}};
    while (!visits.empty())
    {
        const LaneVisit visit = visits.back();
        visits.pop_back();
        if (lineTargets.size() <= visit.Lane)
            lineTargets.resize(visit.Lane + 1, 0);
        RowLines lines;
        lines.Lane = visit.Lane;
        lines.Through = lineTargets;
        lines.Through[visit.Lane] = 0;
        RowPlan row;
        row.Node = visit.Node;
        row.Pending = visit.Pending;
        row.StartsBranch = visit.StartsBranch;
        row.ParentNumber = visit.ParentNumber;
        HistoryLaneParts mark;
        if (visit.Pending)
        {
            row.Id = undo.GetPendingActionId();
            row.Number = undo.GetNextStepNumber();
            row.State = StepState::Other;
            lines.HasUp = true;
            lineTargets[visit.Lane] = 0;
            mark.set(kLanePending);
            row.Lanes = DrawRowLanes(lines, paths.Next, mark);
            rows.push_back(std::move(row));
            continue;
        }

        row.Id = visit.Node ? visit.Node->Id : undo.GetRootNodeId();
        row.Number = visit.Node ? visit.Node->Number : 0;
        row.State = StateOf(paths, visit.Node);
        row.RedoNext = paths.RedoNext != 0 && row.Id == paths.RedoNext;
        const auto* descendants = children.Find(row.Id);
        const std::size_t childCount = descendants ? descendants->size() : 0;
        const bool pendingAfter = pending && row.Id == current;
        lines.HasUp = visit.Node != nullptr;
        lines.UpNext = row.State == StepState::Next;
        for (std::size_t child = 1; child < childCount; ++child)
        {
            const NodeId target = (*descendants)[child]->Id;
            const std::size_t after = lines.BranchLanes.empty() ? visit.Lane : lines.BranchLanes.back();
            lines.BranchLanes.push_back(TakeFreeLane(lineTargets, after, target));
            lines.BranchTargets.push_back(target);
        }
        std::size_t pendingLane = visit.Lane;
        if (pendingAfter && childCount > 0)
        {
            const std::size_t after = lines.BranchLanes.empty() ? visit.Lane : lines.BranchLanes.back();
            pendingLane = TakeFreeLane(lineTargets, after, kPendingTarget);
            lines.BranchLanes.push_back(pendingLane);
            lines.BranchTargets.push_back(kPendingTarget);
        }
        lines.DownTarget = childCount > 0 ? descendants->front()->Id : pendingAfter ? kPendingTarget : 0;
        lineTargets[visit.Lane] = lines.DownTarget;
        mark.set(kLaneCurrent, row.Id == current);
        mark.set(kLaneFork, childCount > 1);
        mark.set(kLanePassedOver, visit.Node && visit.Node->PassedOver);
        mark.set(kLaneApplied, row.State == StepState::Applied);
        mark.set(kLaneNext, row.State == StepState::Next);
        row.Lanes = DrawRowLanes(lines, paths.Next, mark);

        for (std::size_t child = childCount; child > 1; --child)
            visits.push_back({(*descendants)[child - 1], lines.BranchLanes[child - 2], true, row.Number});
        if (childCount > 0)
            visits.push_back({descendants->front(), visit.Lane, false, row.Number});
        if (pendingAfter)
            visits.push_back({nullptr, pendingLane, childCount > 0, row.Number, true});
        rows.push_back(std::move(row));
    }

    // Every row's gutter has the same number of columns, so the numbers and titles line up.
    std::size_t gutterWidth = 0;
    for (const RowPlan& row : rows)
        gutterWidth = std::max(gutterWidth, row.Lanes.size());
    for (RowPlan& row : rows)
        row.Lanes.resize(gutterWidth);
    return rows;
}

std::string UndoHistoryPanel::RowTitle(const RowPlan& plan) const
{
    if (plan.Pending)
        return m_Undo->GetPendingTitle();
    return plan.Node ? plan.Node->GetTitle() : "Starting state";
}

std::string UndoHistoryPanel::RowTooltip(const RowPlan& plan, const std::string& title)
{
    if (plan.Pending)
        return title + "\n" + kPendingText;
    if (!plan.Node)
        return "The state before the first step. Select it to undo every step.";
    std::string tooltip = title;
    const std::string time = FormatTimestamp(plan.Node->Timestamp);
    if (!time.empty())
        tooltip += "\nMade at " + time;
    if (plan.StartsBranch)
        tooltip += plan.ParentNumber == 0 ? std::string("\nBranches from the starting state")
                                          : std::format("\nBranches from step {}", plan.ParentNumber);
    const std::string description = plan.Node->GetDescription();
    if (!description.empty())
        tooltip += "\n" + description;
    if (plan.Node->PassedOver)
        tooltip += std::string("\n") + kPassedOverText;
    return tooltip;
}

UndoHistoryPanel::UndoHistoryPanel()
    : DockPanel("Undo History")
{
    BuildUI();
}

UndoHistoryPanel::~UndoHistoryPanel() = default;

void UndoHistoryPanel::SetUndoRedoService(Editor::UndoRedoService* undo)
{
    if (m_Undo == undo)
        return;
    m_HistoryChanged.Reset();
    m_Undo = undo;
    if (m_Undo)
        m_HistoryChanged = m_Undo->HistoryChanged().Subscribe([this] { Rebuild(); });
    Rebuild();
}

void UndoHistoryPanel::BuildUI()
{
    constexpr std::string_view required[] = {"HistoryScroll", "HistoryList", "HistoryCount", "HistoryUndo", "HistoryRedo", "HistoryClear"};
    auto root = Editor::ControlLayoutLoader::Load("UI/controls/UndoHistory/UndoHistory.uxml", required);
    if (!root)
        return;
    root->RequestSubtreeStyleAssetPath("UI/controls/UndoHistory/UndoHistory.css", "editor");
    m_List = root->FindById(HashStringId("HistoryList"));
    m_ScrollView = dynamic_cast<ScrollView*>(root->FindById(HashStringId("HistoryScroll")));
    if (m_ScrollView && m_List)
        m_ScrollView->AddContent(m_ScrollView->TakeChild(m_List));
    m_CountLabel = dynamic_cast<Label*>(root->FindById(HashStringId("HistoryCount")));
    m_BackBtn = dynamic_cast<Button*>(root->FindById(HashStringId("HistoryUndo")));
    m_ForwardBtn = dynamic_cast<Button*>(root->FindById(HashStringId("HistoryRedo")));
    m_ClearBtn = dynamic_cast<Button*>(root->FindById(HashStringId("HistoryClear")));
    if (m_BackBtn)
        m_BackBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { if (m_Undo) m_Undo->Undo(); });
    if (m_ForwardBtn)
        m_ForwardBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { if (m_Undo) m_Undo->Redo(); });
    if (m_ClearBtn)
        m_ClearBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { RequestClear(); });
    AddChild(std::move(root));
    Rebuild();
}

void UndoHistoryPanel::RequestClear()
{
    if (!m_Undo)
        return;
    const std::size_t steps = m_Undo->GetHistoryNodes().size();
    if (steps <= 1)
    {
        m_Undo->Clear();
        return;
    }
    if (!m_ClearConfirm)
    {
        auto modal = std::make_unique<ConfirmActionModal>();
        m_ClearConfirm = modal.get();
        m_ClearConfirm->SetId("HistoryClearConfirm");
        AddChild(std::move(modal));
        m_ClearConfirm->SetOnConfirm([this] { if (m_Undo) m_Undo->Clear(); });
    }
    m_ClearConfirm->Show("Clear the undo history?",
                         std::format("This removes all {} steps of every branch. Clear cannot be undone.", steps),
                         "Clear");
}

void UndoHistoryPanel::AddRow(const RowPlan& plan)
{
    constexpr std::string_view required[] = {"HistoryBranches", "HistoryIndex",   "HistoryCurrent", "HistoryContent",
                                             "HistoryTitle",    "HistorySkipped", "HistoryDetails"};
    auto root = Editor::ControlLayoutLoader::Load("UI/controls/UndoHistory/HistoryRevision.uxml", required);
    auto* row = dynamic_cast<Button*>(root.get());
    if (!row)
        return;
    row->RequestSubtreeStyleAssetPath("UI/controls/UndoHistory/UndoHistory.css", "editor");
    const bool current = !plan.Pending && plan.Id == m_Undo->GetCurrentNodeId();
    row->SetId(plan.Pending ? std::string("HistoryPending") : "HistoryNode" + std::to_string(plan.Id));
    const std::string stepTitle = RowTitle(plan);
    row->SetTooltip(RowTooltip(plan, stepTitle));
    auto* gutter = row->FindById(HashStringId("HistoryBranches"));
    gutter->SetId("");
    auto* number = dynamic_cast<Label*>(row->FindById(HashStringId("HistoryIndex")));
    number->SetText(plan.Number == 0 ? std::string{} : std::to_string(plan.Number));
    auto* title = dynamic_cast<Label*>(row->FindById(HashStringId("HistoryTitle")));
    title->SetText(plan.Pending ? stepTitle + " (pending)" : stepTitle);
    auto* content = row->FindById(HashStringId("HistoryContent"));
    auto* details = dynamic_cast<Label*>(row->FindById(HashStringId("HistoryDetails")));
    const std::string description = plan.Pending ? m_Undo->GetPendingDescription()
                                    : plan.Node  ? plan.Node->GetDescription()
                                                 : std::string{};
    // The row shows the detail on one line, so every row has one height; the tooltip has every line.
    if (description.empty())
        content->RemoveChild(details);
    else
        details->SetText(ReplaceAll(description, "\n", "; "));
    for (const HistoryLaneParts& parts : plan.Lanes)
    {
        auto lane = BuildHistoryLane(parts);
        if (!lane)
            return;
        gutter->AddChild(std::move(lane));
    }
    if (plan.Node && IsSelectionStep(*plan.Node))
    {
        row->AddClass("history-selection");
        title->AddClass("history-title-quiet");
    }
    UIElement* skipped = row->FindById(HashStringId("HistorySkipped"));
    const bool passedOver = plan.Node && plan.Node->PassedOver;
    if (passedOver)
    {
        row->AddClass("history-passed-over");
        title->AddClass("history-title-passed-over");
    }
    else
    {
        skipped->GetParent()->RemoveChild(skipped);
    }
    row->AddClass(plan.Pending ? "history-pending" : StateClass(plan.State));
    // A step of another branch, and a step that Redo applies after the next one, have a quieter title.
    // The number and the detail keep their gray, so they keep 4.5:1 on the panel. A Skipped title has
    // the detail gray already and does not fade, so it is never fainter than its detail.
    if (!passedOver && !plan.Pending && plan.State == StepState::Other)
        title->AddClass("history-faded");
    else if (!passedOver && plan.State == StepState::Next && !plan.RedoNext)
        title->AddClass("history-faded-redo");
    if (plan.Pending)
    {
        content->AddClass("history-content-pending");
        title->AddClass("history-title-pending");
    }
    auto* badge = dynamic_cast<Label*>(row->FindById(HashStringId("HistoryCurrent")));
    if (current)
    {
        row->AddClass("history-current");
        m_RevealTarget = row;
    }
    else if (plan.RedoNext)
    {
        badge->SetId("HistoryRedoNext");
        badge->SetText("Redo");
        badge->AddClass("history-redo-label");
    }
    else
    {
        row->RemoveChild(badge);
    }
    if (plan.Pending)
    {
        m_RevealTarget = row;
    }
    else
    {
        const NodeId id = plan.Id;
        row->RegisterEventHandler(kEventButtonClick, [this, id](UIEvent& event)
        {
            if (m_Undo)
                m_Undo->Checkout(id);
            event.Stop();
        });
    }
    m_List->AddChild(std::move(root));
}

void UndoHistoryPanel::AddEmptyHint()
{
    constexpr std::string_view required[] = {"HistoryNotice"};
    auto hint = Editor::ControlLayoutLoader::Load("UI/controls/UndoHistory/HistoryNotice.uxml", required);
    if (!hint)
        return;
    hint->RequestSubtreeStyleAssetPath("UI/controls/UndoHistory/UndoHistory.css", "editor");
    hint->SetId("HistoryEmpty");
    m_List->AddChild(std::move(hint));
}

void UndoHistoryPanel::AddErrorNotice()
{
    const std::string& error = m_Undo->GetLastError();
    if (error.empty())
        return;
    auto notice = std::make_unique<EditorUI::InspectorNotice>(error, EditorUI::InspectorNotice::Kind::Error);
    notice->SetId("HistoryError");
    m_List->AddChild(std::move(notice));
}

void UndoHistoryPanel::OnOwnerManagerChanged(UIManager* owner)
{
    DockPanel::OnOwnerManagerChanged(owner);
    m_RebuildQueued = false;
    if (owner)
        Rebuild();
}

void UndoHistoryPanel::OnMountVisibilityChanged(bool isVisible)
{
    DockPanel::OnMountVisibilityChanged(isVisible);
    // A queued rebuild can be dropped while this panel is unmounted, so the rows it was for are stale.
    m_Stale = m_Stale || m_RebuildQueued;
    m_RebuildQueued = false;
    m_Hidden = !isVisible;
    if (isVisible && m_Stale)
        Rebuild();
}

void UndoHistoryPanel::OnPostLayout()
{
    DockPanel::OnPostLayout();
    if (m_RevealPending)
        RevealRow();
}

void UndoHistoryPanel::RevealRow()
{
    if (!m_ScrollView || !m_List || !m_RevealTarget || m_RevealTarget->GetLayoutHeight() <= 0.0f)
        return;
    m_RevealPending = false;
    const float rowTop = m_RevealTarget->GetLayoutY() - m_List->GetLayoutY();
    const float rowBottom = rowTop + m_RevealTarget->GetLayoutHeight();
    const float viewTop = m_ScrollView->GetScrollY();
    const float viewHeight = m_ScrollView->GetViewportHeight();
    if (rowTop < viewTop)
        m_ScrollView->SetScrollY(rowTop);
    else if (rowBottom > viewTop + viewHeight)
        m_ScrollView->SetScrollY(rowBottom - viewHeight);
}

void UndoHistoryPanel::UpdateHeader()
{
    const std::size_t count = m_Undo ? m_Undo->GetHistoryNodes().size() : 0;
    if (m_CountLabel)
        m_CountLabel->SetText(std::to_string(count) + (count == 1 ? " step" : " steps"));
    if (m_ClearBtn)
    {
        m_ClearBtn->SetEnabled(count > 0);
        m_ClearBtn->SetTooltip(count > 0 ? kClearTooltip : kNothingToClear);
    }
    using StepTitle = Editor::UndoRedoService::StepTitle;
    if (m_BackBtn)
    {
        const StepTitle undone = m_Undo ? m_Undo->GetNextUndoStep() : StepTitle{};
        m_BackBtn->SetEnabled(undone.Number != 0);
        m_BackBtn->SetTooltip(undone.Number == 0 ? std::string("Nothing to undo.")
                                                 : std::format("Undo step {} ({}).", undone.Number, undone.Title));
    }
    if (!m_ForwardBtn)
        return;
    const StepTitle next = m_Undo ? m_Undo->GetNextRedoStep() : StepTitle{};
    m_ForwardBtn->SetEnabled(next.Number != 0);
    m_ForwardBtn->SetTooltip(next.Number == 0
                                 ? std::string("Nothing to redo.")
                                 : std::format("Redo step {} ({}).\nAt a fork, Redo follows the branch visited last.",
                                               next.Number, next.Title));
}

void UndoHistoryPanel::Rebuild()
{
    if (!m_List)
        return;
    if (m_Hidden)
    {
        m_Stale = true;
        return;
    }
    if (UIElement::IsInEventDispatch())
    {
        if (GetOwnerManager() && !m_RebuildQueued)
            m_RebuildQueued = PostSafeAction([this]
            {
                m_RebuildQueued = false;
                Rebuild();
            });
        return;
    }
    m_Stale = false;
    m_List->RemoveAllChildren();
    m_RevealTarget = nullptr;

    std::vector<RowPlan> rows;
    if (m_Undo)
        rows = PlanHistoryRows(*m_Undo);
    const bool pending = m_Undo && m_Undo->GetPendingActionId() != 0;
    for (const RowPlan& plan : rows)
    {
        AddRow(plan);
        // The error notice follows the current step, or the pending row after it.
        if (plan.Pending || (!pending && plan.Id == m_Undo->GetCurrentNodeId()))
            AddErrorNotice();
    }
    if (m_Undo && !pending && m_Undo->GetHistoryNodes().empty())
        AddEmptyHint();
    UpdateHeader();
    m_RevealPending = m_RevealTarget != nullptr;
}

} // namespace GameEngine
