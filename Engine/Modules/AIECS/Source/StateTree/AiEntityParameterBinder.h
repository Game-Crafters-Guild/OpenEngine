#pragma once

#include "ECS/ChangeFilter.h"
#include "ECS/ECS.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::Components
{
struct AiEntityParameters;
struct AiStateTree;
} // namespace GameEngine::Components

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AIECS
{

class AiRegistry;
struct AiStateTreeProgram;

/// The gate of the entity parameters: an agent decides only while it gives a live entity for each parameter that an
/// item of its program reads. The check runs when the program, its file or the agent's AiEntityParameters change.
class AiEntityParameterBinder
{
public:
    explicit AiEntityParameterBinder(const AiRegistry& registry);

    /// True when the agent may decide with `program` (id `programId`): the program has no entity parameter, or the
    /// last check of `tree`'s agent passed for it.
    static bool IsBound(const Components::AiStateTree& tree, const AiStateTreeProgram& program, uint16 programId);

    /// Checks each agent whose program has entity parameters and changed, whose AiEntityParameters changed, or
    /// whose program is in `changedPrograms` (a bind or a reload of this AI tick). Main thread, before the decisions.
    void Bind(ECS::World& world, std::span<const uint16> changedPrograms);

private:
    // A refused agent: the program it was refused for, and whether a change asks for a new check.
    struct Refusal
    {
        uint16 Program = 0;
        bool Retry = false;
    };

    // Forgets the refusals of destroyed agents, and asks for a new check of the refusals that a change reaches.
    void MarkChangedRefusals(ECS::World& world, std::span<const uint16> changedPrograms);
    // Checks the agent's entities for `program`, writes the result into its AiStateTree, and logs a new refusal.
    void BindAgent(ECS::World& world, ECS::EntityHandle agent, const AiStateTreeProgram& program, uint16 programId);
    // Logs the refusal of the parameter `parameter` of the program.
    static void Report(ECS::EntityHandle agent, uint16 programId, const AiStateTreeProgram& program, size_t parameter,
                       bool gone);

    const AiRegistry& m_Registry;
    std::vector<ECS::EntityHandle> m_Candidates;
    FlatMap<ECS::EntityHandle, Refusal> m_Refusals;
    ECS::ChangeGate m_ParametersGate;
    uint64 m_WorldId = 0;
};

} // namespace GameEngine::AIECS
