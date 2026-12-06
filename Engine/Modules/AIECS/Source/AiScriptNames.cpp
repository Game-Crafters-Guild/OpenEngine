#include "AIECS/AiScriptNames.h"

#include "ECS/ModuleRegistration.h"
#include "Logger/Logger.h"

#include <utility>

namespace GameEngine::AIECS
{

AiScriptNames::AiScriptNames(AiRegistry& registry) : m_Registry(registry)
{
}

AiScriptNames& AiScriptNames::Get()
{
    static AiScriptNames names(AiRegistry::Get());
    return names;
}

uint64 AiScriptNames::OpenLoad(std::string_view assembly)
{
    if (assembly.empty())
    {
        Logger::Log::Error("AiScriptNames::OpenLoad: the assembly has no name, so its AI names do not register. Give "
                           "the script assembly a name.");
        return kNoLoad;
    }
    ++m_LastLoad;
    // The prefix keeps a script assembly apart from a native module of the same name.
    m_Loads.InsertOrAssign(m_LastLoad, std::string(ECS::kManagedModuleId) + ":" + std::string(assembly));
    return m_LastLoad;
}

bool AiScriptNames::CloseLoad(uint64 load)
{
    const std::string* moduleId = FindLoad(load, "AiScriptNames::CloseLoad");
    if (moduleId == nullptr)
        return false;
    // Only this load's names go: another load of the assembly that is still open keeps its names.
    if (!m_Registry.RetireModuleLoad(*moduleId, load))
        return false;
    m_Loads.Erase(load);
    return true;
}

uint16 AiScriptNames::RegisterInput(uint64 load, AiBoundInput input, std::string_view name, std::string_view caption,
                                    std::string_view unit)
{
    const std::string* moduleId = FindLoad(load, "AiScriptNames::RegisterInput");
    if (moduleId == nullptr)
        return AiRegistry::kNoId;
    const ECS::ActiveRegistrationModuleScope scope(*moduleId, load);
    return m_Registry.RegisterInput(input, name, caption, unit);
}

uint16 AiScriptNames::RegisterCondition(uint64 load, AiBoundCondition condition, std::string_view name,
                                        std::span<const AiArgument> arguments)
{
    const std::string* moduleId = FindLoad(load, "AiScriptNames::RegisterCondition");
    if (moduleId == nullptr)
        return AiRegistry::kNoId;
    const ECS::ActiveRegistrationModuleScope scope(*moduleId, load);
    return m_Registry.RegisterCondition(condition, name, arguments);
}

uint16 AiScriptNames::RegisterTask(uint64 load, AiScriptTask task, std::string_view name, uint16 memoryCells,
                                   std::span<const AiArgument> arguments)
{
    const std::string* moduleId = FindLoad(load, "AiScriptNames::RegisterTask");
    if (moduleId == nullptr)
        return AiRegistry::kNoId;
    const ECS::ActiveRegistrationModuleScope scope(*moduleId, load);
    return m_Registry.RegisterTask(task, name, memoryCells, arguments);
}

uint16 AiScriptNames::RegisterEventType(uint64 load, std::string_view name)
{
    const std::string* moduleId = FindLoad(load, "AiScriptNames::RegisterEventType");
    if (moduleId == nullptr)
        return AiRegistry::kNoId;
    const ECS::ActiveRegistrationModuleScope scope(*moduleId, load);
    return m_Registry.RegisterEventType(name);
}

uint16 AiScriptNames::RegisterCommand(uint64 load, AiScriptCommand command, std::string_view name)
{
    const std::string* moduleId = FindLoad(load, "AiScriptNames::RegisterCommand");
    if (moduleId == nullptr)
        return AiRegistry::kNoId;
    const ECS::ActiveRegistrationModuleScope scope(*moduleId, load);
    return m_Registry.RegisterCommand(std::move(command), name);
}

AiCommandDataKind AiScriptNames::GetCommandData(uint16 id, uint64& outContext) const
{
    const AiScriptCommand* script = m_Registry.FindScriptCommand(id);
    outContext = script != nullptr ? script->Context : 0;
    return script != nullptr ? script->DataKind : AiCommandDataKind::OrderData;
}

const std::string* AiScriptNames::FindLoad(uint64 load, const char* caller) const
{
    const std::string* moduleId = m_Loads.Find(load);
    if (moduleId == nullptr)
        Logger::Log::Error("{}: the load {} of a script assembly is not open, so nothing changes. Register the names "
                           "of a load between AiScriptNames::OpenLoad and CloseLoad.",
                           caller, load);
    return moduleId;
}

} // namespace GameEngine::AIECS
