#include "StateTree/Save/AiStatePathRestorer.h"

#include "AI/StateTree/StateTreeInterpreter.h"
#include "AI/StateTree/StateTreeProgram.h"
#include "AI/StateTree/StateTreeState.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskDefinition.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiCells/AiCellsMedium.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiStateTree.h"
#include "AiDueAgent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "StateTree/AiStateTreeDecider.h"
#include "StateTree/Save/AiSavedStatePath.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::AIECS
{

namespace
{

// True when the saved progress fits state `state`: a cursor and stopped-task bits only for tasks it has, and no more
// runs left than its repeat count gives.
bool FitsState(const AI::StateTreeProgram& program, uint16 state, const Components::AiSavedStatePath::Frame& frame)
{
    return frame.TaskCursor <= program.GetStates()[state].TaskCount &&
           (frame.DoneTasks & ~program.GetAllTasksMask(state)) == 0 && frame.RepeatsLeft <= program.GetRepeatCount(state);
}

} // namespace

AiStatePathRestorer::AiStatePathRestorer(const AiRegistry& registry) : m_Registry(registry)
{
}

uint32 AiStatePathRestorer::TaskListKey(const AiRegistry& registry, const AiStateTreeProgram& program, uint16 state)
{
    const AI::StateTreeProgram::State& entry = program.Program.GetStates()[state];
    uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, entry.Join);
    const uint32 taskEnd = uint32{entry.FirstTask} + entry.TaskCount;
    for (uint32 index = entry.FirstTask; index < taskEnd; ++index)
    {
        const AI::StateTreeProgram::Task& task = program.Program.GetTasks()[index];
        hash = Hashing::Fnv1a64(registry.GetTaskName(program.Tasks[task.Kind]), hash);
        // The end mark keeps the names "ab", "c" apart from "a", "bc".
        hash = Hashing::Fnv1a64Value(hash, uint8{0});
        // The saved cells hold the task's memory in its place. A task with no memory adds nothing to the key.
        if (task.MemoryCells > 0)
        {
            hash = Hashing::Fnv1a64Value(hash, task.MemoryCells);
            hash = Hashing::Fnv1a64Value(hash, program.Program.GetTaskMemoryFromEnd(index));
        }
    }
    return static_cast<uint32>(hash ^ (hash >> 32));
}

uint32 AiStatePathRestorer::CooldownLayoutKey(const AiStateTreeProgram& program)
{
    std::vector<uint32> stateIds(program.Program.GetCooldownSlotCount());
    for (const AI::StateTreeProgram::State& state : program.Program.GetStates())
    {
        if (state.CooldownSlot != AI::kStateTreeNone)
            stateIds[state.CooldownSlot] = state.StableId;
    }
    const uint64 hash = Hashing::Fnv1a64Values(Hashing::kFnv1a64OffsetBasis, stateIds);
    return static_cast<uint32>(hash ^ (hash >> 32));
}

void AiStatePathRestorer::Restore(ECS::World& world, uint32 tick)
{
    m_Restored.clear();
    world.Query<ECS::Read<Components::AiAgent>, ECS::Read<Components::AiSavedStatePath>>().Each(
        [this](ECS::EntityHandle entity, const Components::AiAgent& agent, const Components::AiSavedStatePath&)
        {
            // A program that waits for its asset or its module restores the path later.
            if (m_Registry.FindStateTree(agent.Program) == nullptr || m_Registry.IsProgramRunnable(agent.Program))
                m_Restored.push_back(entity);
        });
    for (const ECS::EntityHandle entity : m_Restored)
    {
        const Components::AiSavedStatePath saved = *world.GetComponent<Components::AiSavedStatePath>(entity);
        if (Components::AiStateTree* tree = world.GetComponentForWrite<Components::AiStateTree>(entity))
            RestoreAgent(world, entity, saved, tick, *tree);
        world.RemoveComponentImmediate<Components::AiSavedStatePath>(entity);
    }
}

uint8 AiStatePathRestorer::CountMatchingFrames(const AiStateTreeProgram& program,
                                               const Components::AiSavedStatePath& saved, std::span<uint16> outStates,
                                               bool& outProgressDoesNotFit) const
{
    const std::span<const AI::StateTreeProgram::State> states = program.Program.GetStates();
    uint16 parent = AI::kStateTreeNone;
    uint8 depth = 0;
    outProgressDoesNotFit = false;
    for (; depth < saved.Depth; ++depth)
    {
        const Components::AiSavedStatePath::Frame& frame = saved.Path[depth];
        const uint16 state = program.Program.FindState(frame.StateId);
        if (state == AI::kStateTreeNone || states[state].Parent != parent ||
            TaskListKey(m_Registry, program, state) != frame.TaskListKey)
            break;
        if (!FitsState(program.Program, state, frame))
        {
            outProgressDoesNotFit = true;
            break;
        }
        outStates[depth] = state;
        parent = state;
    }
    return depth;
}

void AiStatePathRestorer::RestoreAgent(ECS::World& world, ECS::EntityHandle entity,
                                       const Components::AiSavedStatePath& saved, uint32 tick,
                                       Components::AiStateTree& tree) const
{
    Components::AiAgent& agent = *world.GetComponentForWrite<Components::AiAgent>(entity);
    const AiStateTreeProgram* program = m_Registry.FindStateTree(agent.Program);
    if (program == nullptr)
        return;
    std::array<uint16, AI::StateTreeProgram::kMaxDepth> states{};
    bool progressDoesNotFit = false;
    const uint8 kept = CountMatchingFrames(*program, saved, states, progressDoesNotFit);
    const uint16 slots = program->Program.GetCooldownSlotCount();
    // A save with no cooldown layout has none to end when the program has no cooldown states.
    const bool sameCooldowns = saved.HasCooldownLayout ? saved.CooldownSlots == slots &&
                                                             saved.CooldownLayoutKey == CooldownLayoutKey(*program)
                                                       : slots == 0;
    if (kept < saved.Depth)
        ReportMismatch(entity, agent.Program, *program, saved.Path[kept].StateId, kept,
                       kept == 0 ? AI::kStateTreeNone : states[kept - 1], progressDoesNotFit);
    else if (!sameCooldowns)
        ReportCooldownChange(entity, agent.Program, *program, saved.HasCooldownLayout);
    if (kept < saved.Depth || !sameCooldowns)
    {
        // The cooldown cells of either program can belong to other states now.
        AI::StateTreeInterpreter::EndCooldowns(SelectCells(world.GetComponentForWrite<Components::AiCellsSmall>(entity),
                                                           world.GetComponentForWrite<Components::AiCellsMedium>(entity),
                                                           world.GetComponentForWrite<Components::AiCellsLarge>(entity)),
                                               saved.CooldownSlots, slots);
    }
    // With no state kept, the next decision starts the program at its root. A path that never started keeps nothing.
    if (kept == 0 && (saved.Depth > 0 || saved.Result == AI::StateTreeTaskStatus::Running))
        return;

    AI::StateTreeState& state = tree.State;
    state = {};
    for (uint8 depth = 0; depth < kept; ++depth)
    {
        const Components::AiSavedStatePath::Frame& from = saved.Path[depth];
        AI::StateTreeState::Frame& frame = state.Path[depth];
        frame.State = states[depth];
        frame.EnteredTick = std::min(from.EnteredTick, tick);
        frame.DoneTasks = from.DoneTasks;
        frame.TaskCursor = from.TaskCursor;
        frame.RepeatsLeft = from.RepeatsLeft;
    }
    state.Depth = kept;
    state.Result = kept == saved.Depth ? saved.Result : AI::StateTreeTaskStatus::Running;
    tree.LastStepTick = saved.LastStepTick == Components::AiStateTree::kNotStepped ? saved.LastStepTick
                                                                                  : std::min(saved.LastStepTick, tick);
    agent.PathProgram = agent.Program;
    AiStateTreeDecider::MirrorPath(state, tick, agent);
}

void AiStatePathRestorer::ReportMismatch(ECS::EntityHandle entity, uint16 programId, const AiStateTreeProgram& program,
                                         uint32 stateId, uint8 depth, uint16 parent, bool progressDoesNotFit)
{
    // The children of a state that runs a program are in the file that it runs.
    const std::span<const AI::StateTreeProgram::State> states = program.Program.GetStates();
    uint16 fileOf = 0;
    if (parent != AI::kStateTreeNone && parent < program.StateFiles.size())
        fileOf = program.StateFiles[states[parent].ChildCount > 0 ? states[parent].FirstChild : parent];
    // The file by its name; by its GUID when it has no name.
    const bool named = fileOf < program.FileNames.size() && !program.FileNames[fileOf].empty();
    const std::string file = named                         ? program.FileNames[fileOf]
                             : fileOf < program.Files.size() ? program.Files[fileOf].ToString()
                                                             : GUID().ToString();
    const std::string_view cause =
        progressDoesNotFit ? "its saved progress does not fit the state (a stopped task it does not have, or more runs "
                             "left than its repeat gives)"
                           : "it is not in the program under the same parent with the same join, tasks and task memory "
                             "cells";
    const std::string outcome =
        depth == 0 ? std::string("So the agent starts the program at its root.")
                   : "The agent keeps the " + std::to_string(depth) +
                         " saved states above it and enters the states below them again at its next step.";
    const std::string_view fix =
        progressDoesNotFit ? "The program file changed after the save: the state now has a lower repeat count or fewer "
                             "tasks than the save holds. Keep the repeat count and the tasks of a state when a save "
                             "must keep its progress."
                           : "The program file changed after the save: keep a state's id when you rename it or change "
                             "its place among its siblings.";
    // The program by the name of its own file, when it has one.
    const std::string name = program.FileNames.empty() || program.FileNames.front().empty()
                                 ? std::string()
                                 : program.FileNames.front() + " ";
    Logger::Log::Warning("AiTickSystem: agent {} loads a saved path of state-tree program {}(id {:#x}, stable id {}), "
                         "but for state {} of the saved path, a state of the program file {}, {}. {} {}",
                         entity.ToString(), name, programId, program.StableId.ToString(), stateId, file, cause, outcome,
                         fix);
}

void AiStatePathRestorer::ReportCooldownChange(ECS::EntityHandle entity, uint16 programId,
                                               const AiStateTreeProgram& program, bool hasLayout)
{
    const std::string_view cause = hasLayout ? "the program's cooldown states changed after the save"
                                             : "the save holds no cooldown layout (no AiStateTree.cooldowns line)";
    Logger::Log::Warning("AiTickSystem: agent {} loads a saved path of state-tree program {:#x} (stable id {}), and {}, "
                         "so the agent's cooldowns end, as at a reload of the program file.",
                         entity.ToString(), programId, program.StableId.ToString(), cause);
}

} // namespace GameEngine::AIECS
