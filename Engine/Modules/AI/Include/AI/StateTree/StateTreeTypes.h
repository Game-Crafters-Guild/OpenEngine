#pragma once

#include "Types/Types.h"

namespace GameEngine::AI
{

/// The index a state tree uses for "no state", "no condition" and "no slot".
inline constexpr uint16 kStateTreeNone = 0xFFFF;

/// How a state with children chooses the child it runs.
enum class StateTreePolicy : uint8
{
    First,    ///< The first child, in order, whose entry condition passes.
    Sequence, ///< The children in order: each starts after the one before it succeeds.
    Utility,  ///< The child with the best utility score; the state scores its children again at each step.
    Random,   ///< A seeded draw over the children, in proportion to their weights.
};

/// How the tasks of one state run together, and when the state completes.
enum class StateTreeJoin : uint8
{
    Sequence, ///< One task at a time, in order. All succeed: Succeeded. One fails: Failed.
    All,      ///< Side by side. All succeed: Succeeded. One fails: Failed.
    Any,      ///< Side by side. The first task that stops gives its result.
    Primary,  ///< Side by side. The first task gives the result; the other tasks only run beside it.
};

/// What makes a transition fire.
enum class StateTreeTrigger : uint8
{
    Condition,  ///< Its condition is true at a step.
    Completion, ///< Its state completes with the result in `On`.
    Timeout,    ///< Its state is active for `TimeoutTicks` ticks.
    Event,      ///< Its event is in the events of the step.
};

/// The result a completion transition accepts.
enum class StateTreeCompletion : uint8
{
    Any,
    Succeeded,
    Failed,
};

/// A rule on a state that holds while the state is active, or that guards its entry.
enum class StateTreeModifierKind : uint8
{
    AbortIf,  ///< When `Condition` is true, the state stops and completes with Failed.
    Cooldown, ///< After the state stops, nothing enters it for `Value` ticks.
    Repeat,   ///< After the state succeeds, it runs again, `Value` more times, before it completes.
};

/// One modifier of a state.
struct StateTreeModifier
{
    StateTreeModifierKind Kind = StateTreeModifierKind::AbortIf;
    /// The condition of AbortIf; kStateTreeNone for the other kinds.
    uint16 Condition = kStateTreeNone;
    /// The ticks of Cooldown, the count of Repeat.
    uint32 Value = 0;
};

/// The result of one tick of a task, and of a state tree.
enum class StateTreeTaskStatus : uint8
{
    Running,
    Succeeded,
    Failed,
};

/// Why a task stops.
enum class StateTreeExitReason : uint8
{
    Completed, ///< Its tick returned Succeeded.
    Failed,    ///< Its tick returned Failed.
    Preempted, ///< A transition, a modifier, a utility choice or the join of its state stopped it.
    Reloaded,  ///< Its state is not in the reloaded program, or its state's task list changed.
};

/// What changed an agent's active path. A transition that fires is always the cause, also when an AbortIf or a
/// completion started the change.
enum class StateTreeMoveCause : uint8
{
    None,       ///< The path did not change: the tasks ran.
    Start,      ///< The tree started at its root.
    Transition, ///< A transition of Source fired; its trigger is in the program.
    AbortIf,    ///< An AbortIf modifier of Source stopped it, and no transition fired.
    Utility,    ///< The Utility state Source chose another child.
    Choice,     ///< The state Source had no active child and entered one by its policy.
    Completed,  ///< The tasks of Source completed, and no transition fired.
};

/// The rule that changed an agent's active path, as indices in the program. Plain data with no padding, so a
/// trace record that holds it compares byte for byte.
struct StateTreeMove
{
    /// The state that holds the transition or the modifier, the Utility or Choice parent, or the completed state;
    /// kStateTreeNone for None and Start.
    uint16 Source = kStateTreeNone;
    /// The state the rule entered: the transition's target, the chosen child, the next child of a Sequence, the
    /// state a Repeat runs again, or the root at Start; kStateTreeNone when the rule entered no state.
    uint16 Target = kStateTreeNone;
    /// The index in StateTreeProgram::GetTransitions of the transition that fired; kStateTreeNone when none fired.
    uint16 Transition = kStateTreeNone;
    /// What changed the path; None when nothing changed it.
    StateTreeMoveCause Cause = StateTreeMoveCause::None;
    /// The result that Source completed with, for a completion, an AbortIf or a Completion transition; else Running.
    StateTreeTaskStatus Result = StateTreeTaskStatus::Running;
};

static_assert(sizeof(StateTreeMove) == 8, "StateTreeMove must have no padding");

} // namespace GameEngine::AI
