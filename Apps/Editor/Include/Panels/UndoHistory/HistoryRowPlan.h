#pragma once

#include "UndoRedo/History/HistoryGraph.h"

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine::Editor
{
class UndoRedoService;

/// What one column of a row's gutter draws, as the bits of HistoryLaneParts: the lines from its center, and the row's mark.
namespace HistoryLane
{
inline constexpr std::size_t kUp = 0;
inline constexpr std::size_t kDown = 1;
inline constexpr std::size_t kLeft = 2;
inline constexpr std::size_t kRight = 3;
inline constexpr std::size_t kMark = 4;
inline constexpr std::size_t kCurrent = 5;
inline constexpr std::size_t kFork = 6;
inline constexpr std::size_t kPassedOver = 7;
// The line parts on the path that Redo takes from the current step.
inline constexpr std::size_t kUpNext = 8;
inline constexpr std::size_t kDownNext = 9;
inline constexpr std::size_t kLeftNext = 10;
inline constexpr std::size_t kRightNext = 11;
// The connector crosses the line of another branch in this column, so that line has a gap.
inline constexpr std::size_t kCrossed = 12;
inline constexpr std::size_t kApplied = 13;
inline constexpr std::size_t kNext = 14;
inline constexpr std::size_t kPending = 15;
inline constexpr std::size_t kPartCount = 16;
} // namespace HistoryLane

using HistoryLaneParts = std::bitset<HistoryLane::kPartCount>;

/// Start: the state before the first step. Pending: a held drag or a pending command, which is no step yet.
enum class HistoryRowKind : std::uint8_t
{
    Start,
    Step,
    Pending
};

/// Applied: on the path from the starting state to the current step. Next: on the path Redo takes.
/// Other: reached only by a click on its row.
enum class HistoryStepState : std::uint8_t
{
    Applied,
    Next,
    Other
};

/// One row of the Undo History panel, planned before an element shows it. It names its step by the id: the list binds
/// a row later than the plan was made, and the history can have moved in between.
struct HistoryRowPlan
{
    HistoryRowKind Kind = HistoryRowKind::Start;
    HistoryStepState State = HistoryStepState::Applied;
    HistoryGraph::NodeId Id = 0;
    /// The order the step was made in; 0 for the starting state.
    std::size_t Number = 0;
    bool Current = false;
    /// True for the first step Redo applies.
    bool RedoNext = false;
    /// True for a step that changes only the selection.
    bool Selection = false;
    /// True when the row has a line of detail under its title.
    bool HasDetail = false;
    /// True when the row starts a branch of a fork; ParentNumber is then the fork's number.
    bool StartsBranch = false;
    std::size_t ParentNumber = 0;
    std::vector<HistoryLaneParts> Lanes;
};

/// The rows of `undo`'s history in the order shown: each step, then the pending row when the step is current, then its
/// first child's whole line, then each later branch.
std::vector<HistoryRowPlan> PlanHistoryRows(const UndoRedoService& undo);

inline constexpr std::size_t kHistoryRowHeightClassCount = 6;

/// The rows of one class have one height: it follows from the row's kind and from its line of detail.
inline std::size_t HistoryRowHeightClass(const HistoryRowPlan& plan)
{
    const std::size_t kind = plan.Kind == HistoryRowKind::Pending ? 2 : plan.Selection ? 1 : 0;
    return kind * 2 + (plan.HasDetail ? 1 : 0);
}

} // namespace GameEngine::Editor
