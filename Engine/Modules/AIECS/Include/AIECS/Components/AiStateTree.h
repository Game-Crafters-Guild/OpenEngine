#pragma once

#include "AI/StateTree/StateTreeState.h"
#include "AIECS/Components/AiAgent.h"
#include "Types/Types.h"

#include <type_traits>

namespace GameEngine::Components
{

/// The run state of an agent whose AiAgent::Program is a state-tree program. AiTickSystem adds and removes it, and
/// restores the path that a game save keeps in the AiStateTree lines. AiDecideSystem starts the tree at the first
/// decision when no path was restored, and steps it at each decision.
struct AiStateTree
{
    static constexpr uint32 kNotStepped = 0xFFFFFFFF;
    /// Run state has no on/off state: an agent with a state-tree program always has it.
    static constexpr bool NotToggleable = true;

    /// The active path and the result. AiAgent::ActivePath holds a copy of the path's states, and
    /// AiAgent::PathProgram the program that the path belongs to.
    AI::StateTreeState State;
    /// The AI tick of the agent's last step, or kNotStepped. The next step gets the events posted at or after it.
    uint32 LastStepTick = kNotStepped;
    /// The program whose read entity parameters the agent gave at the last check of AiTickSystem, or
    /// AiAgent::kNoProgram. AiDecideSystem runs a program with entity parameters only for its own id here.
    uint16 ParametersBoundTo = AiAgent::kNoProgram;
};

static_assert(std::is_trivially_copyable_v<AiStateTree>);
static_assert(sizeof(AiStateTree) <= 144, "AiStateTree is one fixed-size row per agent");

} // namespace GameEngine::Components
