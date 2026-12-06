#include "AIECS/AiScriptApi.h"

#include "AIECS/AiEvent.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/Components/AiAgent.h"
#include "AiProgramAccess.h"
#include "AssetCore/AssetTypes.h"
#include "ECS/ECSTemplates.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::AIECS::Script
{
namespace
{

// The thread rule of the AI's calls from game code, the rule of PostAiEvent's assert (AiEventQueue.cpp).
[[maybe_unused]] constexpr const char* kMainThreadRule =
    "AIECS::Script calls (PostEvent, SendSignal, IsInState, GetActiveState, SetProgram) run on the main thread only, "
    "outside any job: call them from a native system's OnUpdate, a command, or a system that asks for an exclusive "
    "update";

// The state-tree program whose state names a read uses: the program of the active path, else the agent's program.
// Null when neither is a state-tree program.
const AiStateTreeProgram* FindNamedProgram(const AiRegistry& registry, const Components::AiAgent& agent,
                                           uint16& outProgram)
{
    outProgram = agent.PathProgram != Components::AiAgent::kNoProgram ? agent.PathProgram : agent.Program;
    return registry.FindStateTree(outProgram);
}

// Logs one warning for each program and state name that IsInState read and the program does not have. Main thread.
void ReportMissingState(ECS::EntityHandle mover, uint16 program, const AiRegistry& registry, std::string_view state)
{
    static std::vector<std::pair<uint16, std::string>> s_Reported;
    const auto reported = [program, state](const std::pair<uint16, std::string>& entry)
    { return entry.first == program && entry.second == state; };
    if (std::any_of(s_Reported.begin(), s_Reported.end(), reported))
        return;
    s_Reported.emplace_back(program, std::string(state));
    Logger::Log::Warning("Ai.IsInState: the program {} of the AI entity {} has no state named '{}', so the answer is "
                         "false. Use a state name of the program file. A renamed state keeps its place in a save, but a "
                         "script must use its new name.",
                         registry.GetStableId(program).ToString(), mover.ToString(), state);
}

// The program of the AI program asset `asset` through the registry's asset lookup and GUID resolve, which the engine's
// program loader sets. Logs the refusal.
uint16 FindOrReserveProgram(AiRegistry& registry, const GUID& asset, ECS::EntityHandle mover)
{
    const auto currentGuid = [&registry](const GUID& guid) { return AiProgramAccess::CurrentGuid(registry, guid); };
    const auto findType = [&registry](const GUID& guid, AssetType& outType)
    { return AiProgramAccess::FindAssetType(registry, guid, outType); };
    std::string error;
    const uint16 id = AiProgramAccess::FindOrReserveProgram(registry, asset, currentGuid, findType, error);
    if (id == Components::AiAgent::kNoProgram)
        Logger::Log::Error("Ai.SetProgram: {}. The program of the AI entity {} does not change.", error,
                           mover.ToString());
    return id;
}

} // namespace

bool PostEvent(ECS::World& world, ECS::EntityHandle target, std::string_view eventName, ECS::EntityHandle source,
               std::uint32_t payload0, std::uint32_t payload1)
{
    const AiRegistry& registry = AiRegistry::Get();
    const uint16 type = registry.FindEventType(eventName);
    if (type == AiRegistry::kNoId)
    {
        Logger::Log::Error("Ai.PostEvent: no loaded code registers the AI event '{}', so nothing is posted. Register it "
                           "with GE_REGISTER_AI_EVENT, or use one of the registered events: {}.",
                           eventName, Join(registry.GetEventTypeNames(), ", "));
        return false;
    }
    return PostAiEvent(world, {.Type = type, .Source = source, .Target = target, .Payload = {payload0, payload1}});
}

bool SendSignal(ECS::World& world, std::string_view signal, ECS::EntityHandle source, std::uint32_t payload0,
                std::uint32_t payload1)
{
    const uint16 number = AiRegistry::Get().FindSignal(signal);
    if (number == AiRegistry::kNoId)
    {
        Logger::Log::Error("Ai.SendSignal: the game's signals have no signal named '{}', so nothing is sent. Use a name "
                           "of the list that AiRegistry::SetSignals takes, or add the signal to that list.",
                           signal);
        return false;
    }
    return SendAiSignal(world, number, source, {payload0, payload1});
}

bool IsInState(ECS::World& world, ECS::EntityHandle mover, std::string_view state)
{
    assert(!JobSystem::WorkStealingThreadPool::IsExecutingJob() && kMainThreadRule);
    const Components::AiAgent* agent = world.GetComponent<Components::AiAgent>(mover);
    if (agent == nullptr)
        return false;
    const AiRegistry& registry = AiRegistry::Get();
    uint16 programId = Components::AiAgent::kNoProgram;
    const AiStateTreeProgram* program = FindNamedProgram(registry, *agent, programId);
    if (program == nullptr)
        return false;
    const std::vector<std::string>& names = program->StateNames;
    const auto named = std::find(names.begin(), names.end(), state);
    if (named == names.end())
    {
        ReportMissingState(mover, programId, registry, state);
        return false;
    }
    if (agent->PathProgram != programId)
        return false;
    // A state with no name reads as "State <id>", which a named state can be too, so each state of the path counts.
    const std::span<const uint16> path(agent->ActivePath.data(), agent->PathDepth);
    return std::any_of(path.begin(), path.end(),
                       [&names, state](uint16 index) { return index < names.size() && names[index] == state; });
}

std::string GetActiveState(ECS::World& world, ECS::EntityHandle mover)
{
    assert(!JobSystem::WorkStealingThreadPool::IsExecutingJob() && kMainThreadRule);
    const Components::AiAgent* agent = world.GetComponent<Components::AiAgent>(mover);
    if (agent == nullptr || agent->PathDepth == 0)
        return {};
    const AiStateTreeProgram* program = AiRegistry::Get().FindStateTree(agent->PathProgram);
    const uint16 deepest = agent->ActivePath[agent->PathDepth - 1];
    if (program == nullptr || deepest >= program->StateNames.size())
        return {};
    return program->StateNames[deepest];
}

bool SetProgram(ECS::World& world, ECS::EntityHandle mover, const GUID& program)
{
    assert(!JobSystem::WorkStealingThreadPool::IsExecutingJob() && kMainThreadRule);
    const Components::AiAgent* agent = world.GetComponent<Components::AiAgent>(mover);
    if (agent == nullptr)
    {
        Logger::Log::Error("Ai.SetProgram: the entity {} has no AiAgent, so it runs no program. Add an AiAgent to the "
                           "entity first.",
                           mover.ToString());
        return false;
    }
    uint16 id = Components::AiAgent::kNoProgram;
    if (!program.IsNull())
    {
        id = FindOrReserveProgram(AiRegistry::Get(), program, mover);
        if (id == Components::AiAgent::kNoProgram)
            return false;
    }
    if (agent->Program == id)
        return true;
    Components::AiAgent& changed = *world.GetComponentForWrite<Components::AiAgent>(mover);
    changed.Program = id;
    changed.Wake();
    return true;
}

} // namespace GameEngine::AIECS::Script
