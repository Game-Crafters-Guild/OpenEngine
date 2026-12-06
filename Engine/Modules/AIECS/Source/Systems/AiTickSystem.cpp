#include "Systems/AiTickSystem.h"

#include "AIECS/AiProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskDefinition.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiCells/AiCellsMedium.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiStateTree.h"
#include "AiGroup/AiGroupStore.h"
#include "ECS/ECSTemplates.h"
#include "Events/AiEventQueue.h"
#include "Systems/AiDecideSystem.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace GameEngine::AIECS
{

namespace
{

// True when option `active` of the old program is in the new program, runs the same task, and the agent's `cells`
// hold the new program's cooldown cells. An option set has no stable id for an option, so the index and the task are
// its identity.
bool KeepsOption(const AiProgram& oldProgram, const AiProgram& newProgram, uint16 active, std::span<const uint32> cells)
{
    const std::vector<AI::OptionSet::Option>& oldOptions = oldProgram.Options.Options;
    const std::vector<AI::OptionSet::Option>& newOptions = newProgram.Options.Options;
    return active < oldOptions.size() && active < newOptions.size() &&
           oldOptions[active].Action == newOptions[active].Action && CellsHoldCooldowns(newProgram, cells.size());
}

} // namespace

AiTickSystem::AiTickSystem(AiRegistry& registry, std::shared_ptr<std::vector<AiDecisionRow>> rows,
                           std::shared_ptr<AiScriptTaskRows> scriptRows)
    : m_Registry(registry), m_Rows(std::move(rows)), m_ScriptRows(std::move(scriptRows)), m_StateTrees(registry),
      m_Parameters(registry), m_SavedPaths(registry)
{
}

void AiTickSystem::Update(ECS::World& world, float32)
{
    Components::AiClock* clock = world.GetSingleton<Components::AiClock>();
    if (clock == nullptr)
    {
        world.SetSingleton(Components::AiClock{});
        clock = world.GetSingleton<Components::AiClock>();
    }
    const ECS::SimulationClock& simulation = world.GetSimulationClock();
    const float64 stepsPerTick = 1.0 / (simulation.GetFixedDeltaSeconds() * static_cast<float64>(clock->RateHz));
    clock->Divider = std::max<uint32>(1, static_cast<uint32>(std::lround(stepsPerTick)));
    const uint64 step = simulation.GetTick();
    clock->Tick = static_cast<uint32>(step / clock->Divider);
    clock->Due = step % clock->Divider == 0;
    if (!clock->Due)
        return;

    // Main thread, before the jobs of AiDecideSystem: the delivered events and the programs do not change while
    // the jobs read them.
    AiEventQueue& events = AiEventQueue::FindOrMakeForWorld(world.GetWorldId());
    events.DropEventsOfAnEarlierReset(world.GetLifecycleResetGeneration());
    events.Deliver(clock->Tick);
    const uint32 tick = clock->Tick;
    m_ChangedPrograms.clear();
    m_Registry.ReloadPrograms(
        world.GetWorldId(),
        [this, &world, tick](uint16 id, const AiProgram& oldProgram) { RemapOptionAgents(world, tick, id, oldProgram); },
        [this, &world, tick](uint16 id, const AiStateTreeProgram& oldProgram)
        { RemapAgents(world, tick, id, oldProgram); });
    m_Registry.TakeBoundPrograms(world.GetWorldId(), m_Bound);
    if (!m_Bound.empty())
        KeepPathsInBoundPrograms(world);
    KeepStateTreesWithPrograms(world);
    m_SavedPaths.Restore(world, tick);
    // After the remaps of the reloads: a remap reads the entity parameters by id, with no bind.
    m_ChangedPrograms.insert(m_ChangedPrograms.end(), m_Bound.begin(), m_Bound.end());
    m_Parameters.Bind(world, m_ChangedPrograms);
}

void AiTickSystem::KeepStateTreesWithPrograms(ECS::World& world)
{
    m_Changed.clear();
    world.Query<ECS::Read<Components::AiAgent>>().Without<Components::AiStateTree>().Each(
        [this](ECS::EntityHandle entity, const Components::AiAgent& agent)
        {
            if (m_Registry.FindStateTree(agent.Program) != nullptr)
                m_Changed.push_back(entity);
        });
    for (const ECS::EntityHandle entity : m_Changed)
        world.AddComponentImmediate(entity, Components::AiStateTree{});

    // The tree stays while its path runs: AiDecideSystem exits that path with the tree's tasks first.
    m_Changed.clear();
    world.Query<ECS::Read<Components::AiAgent>>().With<Components::AiStateTree>().Each(
        [this](ECS::EntityHandle entity, const Components::AiAgent& agent)
        {
            if (m_Registry.FindStateTree(agent.Program) == nullptr &&
                m_Registry.FindStateTree(agent.PathProgram) == nullptr)
                m_Changed.push_back(entity);
        });
    for (const ECS::EntityHandle entity : m_Changed)
        world.RemoveComponentImmediate<Components::AiStateTree>(entity);
}

void AiTickSystem::KeepPathsInBoundPrograms(ECS::World& world)
{
    // Read first, and write only the agents whose path the check clears.
    m_BoundAgents.clear();
    world.Query<ECS::Read<Components::AiAgent>>().Each(
        [this](ECS::EntityHandle entity, const Components::AiAgent& agent)
        {
            if (std::find(m_Bound.begin(), m_Bound.end(), agent.PathProgram) != m_Bound.end())
                m_BoundAgents.push_back(entity);
        });
    for (const ECS::EntityHandle entity : m_BoundAgents)
    {
        Components::AiAgent agent = *world.GetComponent<Components::AiAgent>(entity);
        const uint8 depth = agent.PathDepth;
        m_Registry.KeepPathInProgram(entity, agent);
        if (agent.PathDepth != depth)
            *world.GetComponentForWrite<Components::AiAgent>(entity) = agent;
    }
}

void AiTickSystem::RemapAgents(ECS::World& world, uint32 tick, uint16 id, const AiStateTreeProgram& oldProgram)
{
    m_ChangedPrograms.push_back(id);
    m_Remapped.clear();
    world
        .Query<ECS::Write<Components::AiAgent>, ECS::Write<Components::AiStateTree>,
               ECS::Optional<Components::AiCellsSmall>, ECS::Optional<Components::AiCellsMedium>,
               ECS::Optional<Components::AiCellsLarge>>()
        .Each(
            [this, id](ECS::EntityHandle entity, Components::AiAgent& agent, Components::AiStateTree& tree,
                       Components::AiCellsSmall* small, Components::AiCellsMedium* medium,
                       Components::AiCellsLarge* large)
            {
                if (agent.PathProgram == id)
                {
                    m_Remapped.push_back(
                        {&agent, &tree, SelectCells(small, medium, large), nullptr, nullptr, entity, id});
                }
            });
    std::sort(m_Remapped.begin(), m_Remapped.end(),
              [](const AiDueAgent& left, const AiDueAgent& right) { return left.Entity < right.Entity; });
    const AiStateTreeProgram& newProgram = *m_Registry.FindStateTree(id);
    const AiGroupStore* groups = AiGroupStore::FindForWorld(world.GetWorldId());
    for (const AiDueAgent& due : m_Remapped)
    {
        AiDecisionRow& row = m_Rows->emplace_back();
        row.Agent = due.Entity;
        const uint32 rowIndex = static_cast<uint32>(m_Rows->size() - 1);
        m_StateTrees.RemapPath(world, due, oldProgram, newProgram, tick, {row, rowIndex, *m_ScriptRows}, groups);
    }
}

void AiTickSystem::RemapOptionAgents(ECS::World& world, uint32 tick, uint16 id, const AiProgram& oldProgram)
{
    const AiProgram& newProgram = *m_Registry.FindProgram(id);
    m_Remapped.clear();
    world
        .Query<ECS::Write<Components::AiAgent>, ECS::Optional<Components::AiCellsSmall>,
               ECS::Optional<Components::AiCellsMedium>, ECS::Optional<Components::AiCellsLarge>>()
        .Each(
            [this, id, &oldProgram, &newProgram](ECS::EntityHandle entity, Components::AiAgent& agent,
                                                 Components::AiCellsSmall* small, Components::AiCellsMedium* medium,
                                                 Components::AiCellsLarge* large)
            {
                const std::span<uint32> cells = SelectCells(small, medium, large);
                if (agent.PathProgram == id && agent.PathDepth > 0 &&
                    !KeepsOption(oldProgram, newProgram, agent.ActivePath[0], cells))
                    m_Remapped.push_back({&agent, nullptr, cells, nullptr, nullptr, entity, id});
            });
    std::sort(m_Remapped.begin(), m_Remapped.end(),
              [](const AiDueAgent& left, const AiDueAgent& right) { return left.Entity < right.Entity; });
    const AiGroupStore* groups = AiGroupStore::FindForWorld(world.GetWorldId());
    for (const AiDueAgent& due : m_Remapped)
    {
        AiDecisionRow& row = m_Rows->emplace_back();
        row.Agent = due.Entity;
        const uint16 active = due.Agent->ActivePath[0];
        if (active < oldProgram.Options.Options.size())
            AiDecideSystem::ExitOption(world, m_Registry, due, oldProgram, active, tick, row, groups,
                                       AiTaskExitReason::Reloaded);
        due.Agent->ActivePath.fill(Components::AiAgent::kNoState);
        due.Agent->PathDepth = 0;
        // The agent is due in this AI tick at any cadence. AiDecideSystem::CanDecide still refuses an agent whose
        // cells cannot hold the new cooldowns, until the cells grow or the file changes.
        due.Agent->Wake();
    }
}

} // namespace GameEngine::AIECS
