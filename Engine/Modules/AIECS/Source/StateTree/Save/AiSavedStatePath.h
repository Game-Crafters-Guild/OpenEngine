#pragma once

#include "AI/StateTree/StateTreeProgram.h"
#include "AI/StateTree/StateTreeTypes.h"
#include "AIECS/Components/AiStateTree.h"
#include "Types/Types.h"

#include <array>
#include <type_traits>

namespace GameEngine::Components
{

/// The active path of a state-tree agent as a game save holds it: each state by its stable id. A scene load adds it.
/// AiTickSystem moves it into the agent's AiStateTree when the agent's program can run, and then removes it.
struct AiSavedStatePath
{
    /// One state of the path, with the run state of StateTreeState::Frame.
    struct Frame
    {
        uint32 StateId = 0;
        /// AIECS::AiStatePathRestorer::TaskListKey of the state when the game saved.
        uint32 TaskListKey = 0;
        uint32 EnteredTick = 0;
        uint32 DoneTasks = 0;
        uint16 TaskCursor = 0;
        uint16 RepeatsLeft = 0;
    };

    std::array<Frame, AI::StateTreeProgram::kMaxDepth> Path{};
    uint8 Depth = 0;
    AI::StateTreeTaskStatus Result = AI::StateTreeTaskStatus::Running;
    /// AiStateTree::LastStepTick when the game saved.
    uint32 LastStepTick = AiStateTree::kNotStepped;
    /// AIECS::AiStatePathRestorer::CooldownLayoutKey of the program when the game saved.
    uint32 CooldownLayoutKey = 0;
    /// The program's cooldown slot count when the game saved: the cooldowns took the last cells of this count.
    uint16 CooldownSlots = 0;
    /// False when the save holds no cooldown layout; the load then ends the cooldowns.
    bool HasCooldownLayout = false;
};

static_assert(std::is_trivially_copyable_v<AiSavedStatePath>);

} // namespace GameEngine::Components
