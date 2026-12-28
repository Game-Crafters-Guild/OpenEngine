#include "Panels/UndoHistory/HistoryRowPlan.h"

#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
using NodeId = HistoryGraph::NodeId;
using HistoryNode = HistoryGraph::Node;

// The line target of the column that leads down to the pending row.
constexpr NodeId kPendingTarget = std::numeric_limits<NodeId>::max();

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

PathSets ReadPaths(const UndoRedoService& undo, bool pending)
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
            parts.set(HistoryLane::kUp);
            parts.set(HistoryLane::kDown);
            parts.set(HistoryLane::kUpNext, LeadsToNext(next, through));
            parts.set(HistoryLane::kDownNext, LeadsToNext(next, through));
        }
        if (column == lines.Lane)
        {
            parts |= mark;
            parts.set(HistoryLane::kMark);
            parts.set(HistoryLane::kUp, lines.HasUp);
            parts.set(HistoryLane::kUpNext, lines.UpNext);
            parts.set(HistoryLane::kDown, lines.DownTarget != 0);
            parts.set(HistoryLane::kDownNext, LeadsToNext(next, lines.DownTarget));
            parts.set(HistoryLane::kRight, !lines.BranchLanes.empty());
            parts.set(HistoryLane::kRightNext, nextBranchLane != 0);
        }
        else if (column > lines.Lane && column <= lastBranchLane)
        {
            parts.set(HistoryLane::kLeft);
            parts.set(HistoryLane::kRight, column < lastBranchLane);
            parts.set(HistoryLane::kLeftNext, nextBranchLane >= column);
            parts.set(HistoryLane::kRightNext, nextBranchLane > column);
            parts.set(HistoryLane::kCrossed, through != 0);
            if (std::find(lines.BranchLanes.begin(), lines.BranchLanes.end(), column) != lines.BranchLanes.end())
            {
                parts.set(HistoryLane::kDown);
                parts.set(HistoryLane::kDownNext, column == nextBranchLane);
            }
        }
    }
    return lanes;
}

HistoryStepState StateOf(const PathSets& paths, const HistoryNode* node)
{
    if (!node || paths.Applied.Contains(node->Id))
        return HistoryStepState::Applied;
    return paths.Next.Contains(node->Id) ? HistoryStepState::Next : HistoryStepState::Other;
}

} // namespace

// A column carries a line down to the row it leads to.
std::vector<HistoryRowPlan> PlanHistoryRows(const UndoRedoService& undo)
{
    FlatMap<NodeId, std::vector<const HistoryNode*>> children;
    for (const auto& node : undo.GetHistoryNodes())
        children.GetOrInsert(node.Parent).push_back(&node);
    const bool pending = undo.GetPendingActionId() != 0;
    const PathSets paths = ReadPaths(undo, pending);
    const NodeId current = undo.GetCurrentNodeId();

    std::vector<HistoryRowPlan> rows;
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
        HistoryRowPlan row;
        row.Kind = visit.Pending ? HistoryRowKind::Pending : visit.Node ? HistoryRowKind::Step : HistoryRowKind::Start;
        row.StartsBranch = visit.StartsBranch;
        row.ParentNumber = visit.ParentNumber;
        HistoryLaneParts mark;
        if (visit.Pending)
        {
            row.Id = undo.GetPendingActionId();
            row.Number = undo.GetNextStepNumber();
            row.State = HistoryStepState::Other;
            row.HasDetail = !undo.GetPendingDescription().empty();
            lines.HasUp = true;
            lineTargets[visit.Lane] = 0;
            mark.set(HistoryLane::kPending);
            row.Lanes = DrawRowLanes(lines, paths.Next, mark);
            rows.push_back(std::move(row));
            continue;
        }

        row.Id = visit.Node ? visit.Node->Id : undo.GetRootNodeId();
        row.Number = visit.Node ? visit.Node->Number : 0;
        row.State = StateOf(paths, visit.Node);
        row.Current = row.Id == current;
        row.RedoNext = paths.RedoNext != 0 && row.Id == paths.RedoNext;
        row.Selection = visit.Node && IsSelectionStepTypeName(visit.Node->GetTypeName());
        row.HasDetail = visit.Node && !visit.Node->GetDescription().empty();
        const auto* descendants = children.Find(row.Id);
        const std::size_t childCount = descendants ? descendants->size() : 0;
        const bool pendingAfter = pending && row.Current;
        lines.HasUp = visit.Node != nullptr;
        lines.UpNext = row.State == HistoryStepState::Next;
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
        mark.set(HistoryLane::kCurrent, row.Current);
        mark.set(HistoryLane::kFork, childCount > 1);
        mark.set(HistoryLane::kPassedOver, visit.Node && visit.Node->PassedOver);
        mark.set(HistoryLane::kApplied, row.State == HistoryStepState::Applied);
        mark.set(HistoryLane::kNext, row.State == HistoryStepState::Next);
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
    for (const HistoryRowPlan& row : rows)
        gutterWidth = std::max(gutterWidth, row.Lanes.size());
    for (HistoryRowPlan& row : rows)
        row.Lanes.resize(gutterWidth);
    return rows;
}

} // namespace GameEngine::Editor
