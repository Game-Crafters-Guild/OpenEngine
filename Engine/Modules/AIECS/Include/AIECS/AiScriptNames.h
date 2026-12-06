#pragma once

#include "AIECS/AiRegistry.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <string>
#include <string_view>

namespace GameEngine::AIECS
{

/// The inputs, conditions, tasks, events and commands that script code registers in an AiRegistry, grouped by the load
/// of the script assembly that registers them. Each load registers under a new generation of the assembly's module id
/// (ECS/ModuleRegistration.h), so a newer load of the assembly takes over each name that it registers again, and the
/// close of the older load removes each name that the newer load did not register
/// (AiRegistry::RetireModuleLoad). Call it on the main thread while no AI system runs.
class AiScriptNames
{
public:
    /// The id of no load. OpenLoad never returns it.
    static constexpr uint64 kNoLoad = 0;

    explicit AiScriptNames(AiRegistry& registry);
    AiScriptNames(const AiScriptNames&) = delete;
    AiScriptNames& operator=(const AiScriptNames&) = delete;

    /// The script names of AiRegistry::Get(). The scripting interface registers here.
    static AiScriptNames& Get();

    /// Starts a load of the script assembly `assembly`. Its names register with the load's id.
    /// @return kNoLoad, with an error, when `assembly` is empty.
    uint64 OpenLoad(std::string_view assembly);
    /// Ends the load `load` when its code unloads: removes each name that it registered and that no newer load of
    /// its assembly registered again. A program that uses a removed name does not run until code registers it again.
    /// @return false, with an error, when `load` is not open, or while a bound input, condition or task runs (the load
    ///         stays open).
    bool CloseLoad(uint64 load);

    /// Registers the input `input` of the load `load` like AiRegistry::RegisterInput, on the calling thread.
    /// @return AiRegistry::kNoId when `load` is not open or the registry refuses the input; an error names the fix.
    uint16 RegisterInput(uint64 load, AiBoundInput input, std::string_view name, std::string_view caption,
                         std::string_view unit);
    /// Registers the condition `condition` of the load `load` like AiRegistry::RegisterCondition, on the calling
    /// thread, with the arguments that a program file can give it.
    /// @return AiRegistry::kNoId when `load` is not open or the registry refuses the condition.
    uint16 RegisterCondition(uint64 load, AiBoundCondition condition, std::string_view name,
                             std::span<const AiArgument> arguments);
    /// Registers the task `task` of the load `load` like AiRegistry::RegisterTask for script code: `memoryCells` is the
    /// size of its memory struct in cells.
    /// @return AiRegistry::kNoId when `load` is not open or the registry refuses the task.
    uint16 RegisterTask(uint64 load, AiScriptTask task, std::string_view name, uint16 memoryCells,
                        std::span<const AiArgument> arguments);
    /// Registers the event type `name` of the load `load` like AiRegistry::RegisterEventType.
    /// @return AiRegistry::kNoId when `load` is not open or the registry refuses the name.
    uint16 RegisterEventType(uint64 load, std::string_view name);
    /// Registers the command `command` of the load `load` like AiRegistry::RegisterCommand for script code.
    /// @return AiRegistry::kNoId when `load` is not open or the registry refuses the command.
    uint16 RegisterCommand(uint64 load, AiScriptCommand command, std::string_view name);
    /// What the command with the id takes, for a task of script code that gives it: AiOrderData for a native command.
    /// `outContext` is the value of the registration of a command of script code, and 0 for a native command. The id
    /// must name a loaded command (AiRegistry::FindCommand).
    AiCommandDataKind GetCommandData(uint16 id, uint64& outContext) const;

private:
    // The module id of the open load `load`, or null with an error from `caller`.
    const std::string* FindLoad(uint64 load, const char* caller) const;

    AiRegistry& m_Registry;
    // The module id of each open load, by load id. A load id is the generation that its names register with.
    FlatMap<uint64, std::string> m_Loads;
    uint64 m_LastLoad = kNoLoad;
};

} // namespace GameEngine::AIECS
