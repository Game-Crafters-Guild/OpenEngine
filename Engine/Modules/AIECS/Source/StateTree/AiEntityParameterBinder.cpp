#include "StateTree/AiEntityParameterBinder.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AIECS/Components/AiStateTree.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"

#include <algorithm>

namespace GameEngine::AIECS
{

namespace
{

bool Contains(std::span<const uint16> programs, uint16 program)
{
    return std::find(programs.begin(), programs.end(), program) != programs.end();
}

} // namespace

AiEntityParameterBinder::AiEntityParameterBinder(const AiRegistry& registry) : m_Registry(registry)
{
}

bool AiEntityParameterBinder::IsBound(const Components::AiStateTree& tree, const AiStateTreeProgram& program,
                                      uint16 programId)
{
    return program.ParameterIds.empty() || tree.ParametersBoundTo == programId;
}

void AiEntityParameterBinder::Bind(ECS::World& world, std::span<const uint16> changedPrograms)
{
    // No program has an entity parameter: no agent needs a check.
    if (m_Registry.m_EntityParameterPrograms == 0)
        return;
    if (world.GetWorldId() != m_WorldId)
    {
        m_WorldId = world.GetWorldId();
        m_ParametersGate = {};
        m_Refusals.Clear();
    }
    MarkChangedRefusals(world, changedPrograms);
    m_Candidates.clear();
    world.Query<ECS::Read<Components::AiAgent>, ECS::Read<Components::AiStateTree>>().Each(
        [this, changedPrograms](ECS::EntityHandle entity, const Components::AiAgent& agent,
                                const Components::AiStateTree& tree)
        {
            const AiStateTreeProgram* program = m_Registry.FindStateTree(agent.Program);
            if (program == nullptr || program->ParameterIds.empty())
                return;
            if (tree.ParametersBoundTo == agent.Program && !Contains(changedPrograms, agent.Program))
                return;
            const Refusal* refusal = m_Refusals.Find(entity);
            if (refusal != nullptr && refusal->Program == agent.Program && !refusal->Retry)
                return;
            m_Candidates.push_back(entity);
        });
    for (const ECS::EntityHandle entity : m_Candidates)
    {
        const uint16 programId = world.GetComponent<Components::AiAgent>(entity)->Program;
        BindAgent(world, entity, *m_Registry.FindStateTree(programId), programId);
    }
}

void AiEntityParameterBinder::MarkChangedRefusals(ECS::World& world, std::span<const uint16> changedPrograms)
{
    // The gate runs at each call, so that a change before a refusal does not ask for a second check.
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    auto changed = world.Query<ECS::Read<Components::AiEntityParameters>>();
    const bool filtered = ECS::ChangeFilter::Enabled();
    if (filtered)
        changed.Changed<Components::AiEntityParameters>(m_ParametersGate);
    if (!filtered || !m_Refusals.Empty())
    {
        changed.Each(
            [this](ECS::EntityHandle entity, const Components::AiEntityParameters&)
            {
                if (Refusal* refusal = m_Refusals.Find(entity))
                    refusal->Retry = true;
            });
    }
    m_ParametersGate.LastRunVersion = entryVersion;
    m_Refusals.EraseIf([&world, changedPrograms](ECS::EntityHandle entity, Refusal& refusal)
                       {
                           refusal.Retry = refusal.Retry || Contains(changedPrograms, refusal.Program);
                           return !world.IsValid(entity);
                       });
}

void AiEntityParameterBinder::BindAgent(ECS::World& world, ECS::EntityHandle agent, const AiStateTreeProgram& program,
                                        uint16 programId)
{
    const Components::AiEntityParameters* parameters = world.GetComponent<Components::AiEntityParameters>(agent);
    size_t refused = program.ParameterIds.size();
    bool gone = false;
    for (size_t slot = 0; slot < program.ParameterIds.size() && refused == program.ParameterIds.size(); ++slot)
    {
        // A parameter that no item reads needs no entity.
        if (program.ParameterUses[slot].empty())
            continue;
        const ECS::EntityHandle* entity = parameters != nullptr ? parameters->Find(program.ParameterIds[slot]) : nullptr;
        if (entity == nullptr || !world.IsValid(*entity))
        {
            refused = slot;
            gone = entity != nullptr;
        }
    }
    const bool bound = refused == program.ParameterIds.size();
    world.GetComponentForWrite<Components::AiStateTree>(agent)->ParametersBoundTo =
        bound ? programId : Components::AiAgent::kNoProgram;
    if (bound)
    {
        m_Refusals.Erase(agent);
        return;
    }
    const Refusal* earlier = m_Refusals.Find(agent);
    if (earlier == nullptr || earlier->Program != programId)
        Report(agent, programId, program, refused, gone);
    m_Refusals.InsertOrAssign(agent, {programId, false});
}

void AiEntityParameterBinder::Report(ECS::EntityHandle agent, uint16 programId, const AiStateTreeProgram& program,
                                     size_t parameter, bool gone)
{
    const uint32 id = program.ParameterIds[parameter];
    if (gone)
        Logger::Log::Error("AiTickSystem: agent {} does not decide with state-tree program {:#x}: {}, and the entity "
                           "that the agent gives for it is gone. Give the agent an entity of the scene for parameter "
                           "{} in AiEntityParameters.",
                           agent.ToString(), programId, program.ParameterUses[parameter], id);
    else
        Logger::Log::Error("AiTickSystem: agent {} does not decide with state-tree program {:#x}: {}, and the agent "
                           "gives no entity for it. Give it one: AiEntityParameters.entities = [({}, \"<entity id>\")] "
                           "in the agent's scene block, or, in code, add to the agent an AiEntityParameters filled with "
                           "Set({}, entity).",
                           agent.ToString(), programId, program.ParameterUses[parameter], id, id);
}

} // namespace GameEngine::AIECS
