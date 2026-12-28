#pragma once

#include "AIECS/AiArgument.h"
#include "AIECS/AiArguments.h"
#include "AIECS/AiProgram.h"
#include "AIECS/AiScriptCommand/AiScriptCommand.h"
#include "AIECS/AiScriptTask/AiScriptTask.h"
#include "AIECS/AiSignal.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskDefinition.h"
#include "AIECS/Assets/AiOptionSetAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Components/AiAgent.h"
#include "ECS/ECS.h"
#include "ECS/ModuleRegistration.h"
#include "Types/FlatMap.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <cassert>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace GameEngine::AI
{
class RecordStore;
struct StateTreeCompileError;
}

namespace GameEngine::ECS
{
class SystemScheduleBuilder;
class World;
}

namespace GameEngine::AIECS
{

struct AiCommand;
struct AiStateTreeData;
struct AiStateTreeSource;
class AiStateTreeLinker;

/// Fills out[i] with the input's value for agents[i]. The agents are due agents of one program:
/// all of them on the calling thread, or one job's share of them on a job thread (AiCallThreading).
using AiInputFunction = void (*)(const ECS::World& world, std::span<const ECS::EntityHandle> agents,
                                 std::span<float32> out);

/// The threads an input or a condition may run on.
enum class AiCallThreading : uint8
{
    /// One call for all due agents of a program, on the thread that runs AiDecideSystem, before the jobs start. Of the
    /// AI components, it reads only its own agents': the agents of other programs may have decided this tick.
    CallingThread,
    /// One call per job, on job threads, at the same time as other calls of the input. The input
    /// only reads; no other system runs while AiDecideSystem runs. Of the AI components (AiAgent,
    /// AiStateTree, the cells, AiPathTrace), it reads only its own agents': other jobs write the rest.
    JobThreads,
};
/// Sets out[i] to 1 when the condition holds for agents[i], else to 0, with the values of this use in the file, or
/// the defaults. It runs on job threads for one job's share of a program's due agents: it only reads the world, and of
/// the AI components (AiAgent, AiStateTree, the cells, AiPathTrace) only those of its own agents.
using AiConditionFunction = void (*)(const ECS::World& world, const AiArguments& arguments,
                                     std::span<const ECS::EntityHandle> agents, std::span<uint8> out);
/// An input that a function with a value of its own provides, for example script code (AiScriptNames): Function fills
/// out[i] for agents[i], i below count, and gets Context back as its first argument. It runs on the calling thread
/// (AiCallThreading::CallingThread) and only reads: a structural change of the world throws during the call
/// (ECS::StructuralChangeRefusal).
struct AiBoundInput
{
    void (*Function)(uint64 context, const ECS::EntityHandle* agents, uint32 count, float32* out) = nullptr;
    uint64 Context = 0;
};
/// A condition of a function with a value of its own, like AiBoundInput: Function sets out[i] to 1 when it holds for
/// agents[i]. `arguments` holds the struct of the use: one for the call when `argumentStride` is 0, else one for each
/// agent, whose Entity arguments differ. It runs and reads like AiBoundInput.
struct AiBoundCondition
{
    void (*Function)(uint64 context, const ECS::EntityHandle* agents, uint32 count, const uint8* arguments,
                     uint32 argumentStride, uint8* out) = nullptr;
    uint64 Context = 0;
    uint32 ArgumentBytes = 0;
};
/// Writes what one group sees into its records. Runs on the main thread once per group per AI
/// tick, in entity order of the groups, before the decisions.
using AiSensorFunction = void (*)(ECS::World& world, ECS::EntityHandle group, AI::RecordStore& records, uint32 tick);
/// Carries out an order a task issued. Runs on the main thread, in entity order.
using AiCommandFunction = void (*)(ECS::World& world, ECS::EntityHandle agent, const AiCommand& command);

/// The inputs, conditions, tasks, sensors, commands and programs the AI systems use, each named by the id
/// its registration returns. Register on the main thread while no AI system runs; the AI
/// systems read it from job threads without a lock. Each entry records the module generation
/// that registered it (ECS/ModuleRegistration.h), so a module's entries go away with its code.
class AiRegistry
{
public:
    /// The id each Register function returns for a null function. AddProgram and
    /// AiTaskContext::IssueCommand refuse it.
    static constexpr uint16 kNoId = 0xFFFF;

    AiRegistry() = default;
    AiRegistry(const AiRegistry&) = delete;
    AiRegistry& operator=(const AiRegistry&) = delete;

    /// The registry of the engine's schedule. A game registers here.
    static AiRegistry& Get();

    /// Adds AiTickSystem (10), AiKnowledgeSystem (12), AiDecideSystem (14) and AiApplySystem (16), in that
    /// order, on the Simulation cadence in the Early phase. The registry must outlive the schedule.
    /// The world the schedule runs needs RegisterAiWorldHooks.
    void AddSystemsToSchedule(ECS::SystemScheduleBuilder& schedule);

    /// An input that a file can name, with the text the editor shows for it.
    struct NamedInput
    {
        /// The name a file gives in a consideration's "input".
        std::string Name;
        /// The words the editor shows for the input, for example "Threat level". Empty: the editor shows Name.
        std::string Caption;
        /// The unit of the input's value, for example "m". Empty: the value has no unit.
        std::string Unit;
    };

    /// Adds an input. AiProgram::ColumnInputs holds the id. JobThreads runs it beside the scoring.
    /// `name` is the name an option-set file gives in a consideration's "input"; empty, no file can name
    /// it. `caption` and `unit` are the text the editor shows for it (NamedInput); either can be empty.
    /// A newer generation of its module, or any owner of a removed name, replaces it and keeps the id.
    /// @return kNoId when `input` is null or another owner registered `name`; an error names the fix.
    uint16 RegisterInput(AiInputFunction input, AiCallThreading threading, std::string_view name = {},
                         std::string_view caption = {}, std::string_view unit = {});
    /// Adds an input of a bound function, like the RegisterInput above, on the calling thread.
    /// @return kNoId when the function is null or another owner registered `name`; an error names the fix.
    uint16 RegisterInput(AiBoundInput input, std::string_view name, std::string_view caption = {},
                         std::string_view unit = {});
    /// The inputs that a file can name now, in id order: an input with no name or that its module removed
    /// is left out.
    std::vector<NamedInput> GetNamedInputs() const;
    /// The names of GetNamedInputs, in the same order.
    std::vector<std::string> GetInputNames() const;
    /// An argument of a task or a condition as the registry keeps it: AiArgument with the registry's own text.
    struct NamedArgument
    {
        std::string Name;
        AiArgumentType Type = AiArgumentType::Number;
        /// Empty when a file that uses the task or the condition must give the argument.
        std::optional<AiArgumentValue> Default;
        std::string Caption;
        std::string Unit;
        /// For an Asset argument: the type of asset it takes; Unknown takes any.
        AssetType AssetKind = AssetType::Unknown;
    };

    /// Adds a condition that a state-tree file names in a "condition" field, with the arguments that a file can give
    /// it, in the order AiArguments reads them. A name is replaced like a task name (RegisterTask).
    /// @return kNoId when the registration is refused; an error names the cause and the fix.
    uint16 RegisterCondition(AiConditionFunction condition, std::string_view name,
                             std::span<const AiArgument> arguments = {});
    /// Adds a condition of a bound function, with the arguments that a file can give it, like the RegisterCondition
    /// above. It runs on the calling thread, once for each use for all due agents of a program, before the jobs start.
    /// condition.ArgumentBytes is the size of its arguments struct (AiScriptTask/AiScriptArgumentBytes.h).
    /// @return kNoId when the registration is refused; an error names the cause and the fix.
    uint16 RegisterCondition(AiBoundCondition condition, std::string_view name, std::span<const AiArgument> arguments);
    /// The arguments of the task `task` that loaded code registers, in the order that AiArguments reads them; empty
    /// when no loaded code registers the name or the task has no argument.
    std::vector<NamedArgument> GetTaskArguments(std::string_view task) const;
    /// The arguments of the condition `condition`, like GetTaskArguments.
    std::vector<NamedArgument> GetConditionArguments(std::string_view condition) const;
    /// Adds an event type. `name` is the name a state-tree program file gives in an "event" field; AiEvent::Type
    /// holds the id. The module that registered the name owns it like an input name, and a reload that drops the
    /// name removes it. A name that its module removed keeps its id and registers again only in a module load.
    /// @return kNoId when `name` is empty, another owner registered `name`, or a call outside a module load
    ///         names a removed event type; an error names the fix.
    uint16 RegisterEventType(std::string_view name);
    /// The id of the event type `name`, for AiEvent::Type. Registers nothing.
    /// @return kNoId when no loaded code registers `name`.
    uint16 FindEventType(std::string_view name) const;
    /// Makes `signals` the game's signals, on the main thread while no AI system runs. An id keeps its number for the
    /// registry's life; a program that waits for a signal outside the list does not run.
    /// @return false, with the list unchanged and an error, for a null id, an empty name or a repeated id or name.
    bool SetSignals(std::span<const AiSignal> signals);
    /// The number of the signal `name`, upper and lower case ignored, for SendAiSignal.
    /// @return kNoId when the list of SetSignals has no signal of that name.
    uint16 FindSignal(std::string_view name) const;
    /// The names of the conditions that a file can name now, in id order: a condition that its module removed
    /// is left out.
    std::vector<std::string> GetConditionNames() const;
    /// The names of the event types that a file can name now, in id order: an event type that its module
    /// removed is left out.
    std::vector<std::string> GetEventTypeNames() const;
    /// The names of the tasks that a file can name now, in id order: a task that its module removed is left out.
    std::vector<std::string> GetTaskNames() const;
    /// Adds a task. OptionSet::Option::Action holds the id. A name is replaced like an input name; a replacement with
    /// other arguments stops the programs compiled for the old ones, and a LoadStateTree program compiles again.
    /// @return kNoId when the registration is refused; an error names the cause and the fix.
    uint16 RegisterTask(const AiTaskDefinition& task);
    /// Adds a task of script code (AiScriptTask) named `name`, with its arguments and `memoryCells` cells of memory and
    /// one cell for its last result. It runs in a batch after the jobs of AiDecideSystem; an option set refuses it. A
    /// name is replaced like the name of an input.
    /// @return kNoId when the registration is refused; an error names the cause and the fix.
    uint16 RegisterTask(AiScriptTask task, std::string_view name, uint16 memoryCells,
                        std::span<const AiArgument> arguments);
    /// Adds a sensor. Every sensor runs for every group on each AI tick.
    /// @return kNoId when `sensor` is null; an error names the fix.
    uint16 RegisterSensor(AiSensorFunction sensor);
    /// Adds a command. AiCommand::Type holds the id. `name` is the name that a C# task gives to IssueCommand; empty,
    /// only code that has the id gives the command. A name is replaced like the name of a task.
    /// @return kNoId when `command` is null or another owner registered `name`; an error names the fix.
    uint16 RegisterCommand(AiCommandFunction command, std::string_view name);
    /// The id of the command `name` that loaded code registers, for AiCommand::Type. Registers nothing.
    /// @return kNoId when no loaded code registers `name`.
    uint16 FindCommand(std::string_view name) const;
    /// Interns a program. AiAgent::Program holds the id.
    /// @return AiAgent::kNoProgram when the program names a task, input, consideration, curve or cell
    ///         that does not exist, or has a cooldown with no CooldownCell; an error names the fix.
    uint16 AddProgram(AiProgram program);
    /// Interns the program of an option-set file: each task and input name resolves to its registered id.
    /// @return AiAgent::kNoProgram when the file names a task or input that no loaded code registers, also one
    ///         that its module removed (the error lists the registered names), or when AddProgram refuses the program.
    uint16 CompileProgram(const AiOptionSetData& data);
    /// Interns the program of a loaded option-set asset like CompileProgram, and follows the asset: when the asset
    /// publishes new data, AiTickSystem compiles it under the same id at the next AI tick and moves the agents to it
    /// (ReloadPrograms).
    /// @return AiAgent::kNoProgram when the asset has no data or CompileProgram refuses it.
    uint16 LoadProgram(SharedPtr<const AiOptionSetAsset> asset);
    /// Interns the program of a state-tree file: its names resolve to registered ids and its arguments to values.
    /// AiAgent::Program holds the id, which has AiAgent::kStateTreeProgramBit set.
    /// @return AiAgent::kNoProgram when CheckStateTreeNames or CheckStateTreeArguments refuses it, or when a state of
    ///         the file runs a program: such a file loads only as an asset (LoadStateTree). See the log.
    uint16 CompileStateTree(const AiStateTreeData& data);
    /// Interns the program of a loaded state-tree asset like CompileStateTree. A save of the file, or of a file that a
    /// state runs, compiles it again under the same id at the next AI tick (ReloadPrograms). The id is pending
    /// (IsProgramPending) until the engine's program loader has loaded the files that its states run.
    /// @return AiAgent::kNoProgram when the asset has no data, the program is refused, or a bound input, condition
    ///         or task runs (see the log).
    uint16 LoadStateTree(SharedPtr<const AiStateTreeAsset> asset);
    /// True while the program waits for its asset (a scene named it) or for the files that its states run. After a
    /// failed load or compile, it stays pending until the AI registrations change (see the log). Its agents do not
    /// decide while the program is pending.
    bool IsProgramPending(uint16 id) const;
    /// The asset GUID that a scene save writes for the program of either kind; null for an id that names no program
    /// and for a program with none.
    GUID GetStableId(uint16 id) const;
    /// One refusal for each use of a task, condition, event or input name that no loaded code registers, with its
    /// state and item, and one for each state name that more than one state uses, on the second state with the
    /// name; empty when the file has no such name. The order is state by state; in a state: its name, enterIf,
    /// tasks, transitions, modifiers, then option inputs. Adds nothing. A name that no state uses has the item Program.
    std::vector<AI::StateTreeCompileError> CheckStateTreeNames(const AiStateTreeSource& source) const;
    /// One refusal, with its state and item, for each argument that an item leaves out or gives wrong (also a parameter
    /// or an asset that is not there), and for each "program" that names no .scribe asset or a parameter that the file
    /// does not have. Adds nothing. The order is state by state: enterIf, tasks, transitions, modifiers, program.
    std::vector<AI::StateTreeCompileError> CheckStateTreeArguments(const AiStateTreeSource& source) const;
    /// Changes at each register, purge and retire call, so that a caller knows when to check its names again.
    uint64 GetVersion() const { return m_Version; }

    /// Module purge: undoes what the load {moduleId, generation} registered, for an aborted load or a module that
    /// leaves. An entry it replaced gets the replaced registration back; an entry it added is removed.
    void PurgeModuleRegistrations(std::string_view moduleId, uint64 generation);
    /// Module reload: removes the entries that an older generation of `moduleId` registered and
    /// `currentGeneration` did not register again, before the older code is unmapped. Logs one warning that
    /// names the removed inputs, conditions, events, tasks and named commands, when there are any.
    void RetireSupersededModuleRegistrations(std::string_view moduleId, uint64 currentGeneration);
    /// The end of the load {moduleId, generation}, before its code is unmapped: removes the entries that the load
    /// registered and that no newer generation of `moduleId` registered again, and logs like
    /// RetireSupersededModuleRegistrations. An entry that replaced one of an older load that is still open gets that
    /// entry back. The entries of another generation stay.
    /// @return false, with an error and nothing removed, while a bound input, condition or task runs.
    bool RetireModuleLoad(std::string_view moduleId, uint64 generation);

    /// False when the module of the input with the id removed it. The id must come from RegisterInput.
    bool HasInput(uint16 id) const { return m_Inputs[id].IsLoaded(); }
    /// Calls the input with the id: out[i] for agents[i]. The input must be loaded (HasInput). While a bound input, a
    /// bound condition or a task of script code runs, the world refuses each structural change and the registry refuses
    /// ReserveProgram, the registration of a bound input, condition or task or an event type, and RetireModuleLoad.
    void ReadInput(uint16 id, const ECS::World& world, std::span<const ECS::EntityHandle> agents,
                   std::span<float32> out) const;
    /// The threads the input with the id may run on. The id must come from RegisterInput.
    AiCallThreading GetInputThreading(uint16 id) const { return m_Inputs[id].Threading; }
    /// False when the module of the condition with the id removed it. The id must come from RegisterCondition.
    bool HasCondition(uint16 id) const { return m_Conditions[id].IsLoaded(); }
    /// Calls the condition with the id: out[i] for agents[i]. The condition must be loaded (HasCondition).
    void TestCondition(uint16 id, const ECS::World& world, const AiArguments& arguments,
                       std::span<const ECS::EntityHandle> agents, std::span<uint8> out) const;
    /// The threads the condition with the id may run on. The id must come from RegisterCondition.
    AiCallThreading GetConditionThreading(uint16 id) const { return m_Conditions[id].Threading; }
    /// The task with the id; its Tick is null when its module removed it or script code provides it, and its Name and
    /// Arguments are empty (the registry keeps their copies). The id must come from RegisterTask.
    const AiTaskDefinition& GetTask(uint16 id) const { return m_Tasks[id].Definition; }
    /// The name of the task with the id, also after its module removed it. The id must come from RegisterTask.
    std::string_view GetTaskName(uint16 id) const { return m_TaskNames[id]; }
    /// All sensors, in registration order. A sensor that its module removed is null.
    std::span<const AiSensorFunction> GetSensors() const { return m_Sensors; }
    /// The command with the id, or null when its module removed it or script code provides it. The id must come from
    /// RegisterCommand.
    AiCommandFunction GetCommand(uint16 id) const
    {
        assert(id < m_Commands.size() && "AiRegistry::GetCommand: the id is not registered");
        return m_Commands[id].Function;
    }
    /// The number of registered commands. A command id is below it.
    size_t GetCommandCount() const { return m_Commands.size(); }
    /// The utility program, or null when no utility program has the id. A pending program has only its StableId.
    const AiProgram* FindProgram(uint16 id) const
    {
        return (id & Components::AiAgent::kStateTreeProgramBit) == 0 && id < m_Programs.size() ? &m_Programs[id]
                                                                                              : nullptr;
    }
    /// The state-tree program, or null when no state-tree program has the id. A pending program has only its
    /// StableId.
    const AiStateTreeProgram* FindStateTree(uint16 id) const;
    /// False when the program is pending or uses a task, a condition, an event or an input that its module removed.
    /// The id must name a program of either kind.
    bool IsProgramRunnable(uint16 id) const;

private:
    // Checks and resolves the arguments over the entries' argument lists.
    friend class AiArgumentResolver;
    // Give a task its arguments: the program's values or the entry's defaults.
    friend class AiDecideSystem;
    friend class AiEntityParameterBinder;
    friend class AiStateTreeDecider;
    friend class AiTickSystem;
    friend class AiScriptTaskBatch;
    // Find the commands of script code and their names; AiScriptNames registers them.
    friend class AiApplySystem;
    friend class AiScriptCommandCalls;
    friend class AiScriptNames;
    friend class AiStateTreeReload;
    // The host side of a scene's program: the scene reader reserves and checks, the engine's loader binds.
    friend class AiProgramLoader;
    friend struct AiRegistryTestAccess;
    friend struct AiProgramAccess;

    // Adds a command of script code under `name`, replaced like a task name. Its function runs once for all its orders
    // of an AI tick, after the native commands, in the order of the names (AiScriptCommandCall). Returns kNoId, with
    // an error that names the fix, when it refuses the registration.
    uint16 RegisterCommand(AiScriptCommand command, std::string_view name);

    // Reserves a pending program id for the AI program asset `stableId` (AssetType::AiOptionSet or
    // AssetType::AiStateTree). Returns AiAgent::kNoProgram, with an error, when the id or type is not valid or the
    // registry is full. Call it on the main thread while no AI system runs.
    uint16 ReserveProgram(const GUID& stableId, AssetType type);
    // Compiles the asset's option set into the pending utility program `id`, like CompileProgram, and follows the
    // asset like BindStateTree. False, with the program still pending, when the asset has no data or the data does not
    // compile. Call it on the main thread while no AI system runs.
    bool BindProgram(uint16 id, SharedPtr<const AiOptionSetAsset> asset);
    // Compiles the asset into the pending state-tree program `id`, like LoadStateTree, and follows the asset. True also
    // when the program stays pending for the files that its states run; false, still pending, when it does not
    // compile. Call it on the main thread while no AI system runs.
    bool BindStateTree(uint16 id, SharedPtr<const AiStateTreeAsset> asset);
    // The pending programs whose asset the loader loads, in the order of ReserveProgram. A pending program that has its
    // asset and waits for the files that its states run is not in it.
    std::span<const uint16> GetPendingPrograms() const { return m_PendingPrograms; }
    // The program files (.scribe) that a state of a program runs and the registry does not have, each GUID once.
    std::span<const GUID> GetMissingProgramFiles() const { return m_MissingProgramFiles; }
    // Keeps a loaded program file that a state runs. A pending program that waits for its files binds when it has
    // them all; a program that follows its asset compiles again at the next AI tick when its last compile waited for
    // the file. Call it on the main thread while no AI system runs.
    void AddProgramFile(SharedPtr<const AiStateTreeAsset> asset);
    // Clears the agent's active path, with one warning, when the path's program does not have the path's option.
    // A pending program keeps the path. Call it on the main thread while no AI system runs.
    void KeepPathInProgram(ECS::EntityHandle entity, Components::AiAgent& agent) const;
    // True, with the asset's type, when the project has an asset with the GUID.
    using AssetLookup = std::function<bool(const GUID& guid, AssetType& outType)>;
    // The current GUID of a GUID: a former GUID of a renamed or merged asset gives the current one.
    using GuidResolve = std::function<GUID(const GUID& guid)>;
    // Sets the lookup that the check of a program's Asset arguments and a program by asset (AiProgramAccess) use, and
    // the GUID resolve of a program by asset; empty ones find no asset and keep each GUID. The engine's program loader
    // sets them to the project's asset registry. Call it on the main thread.
    void SetAssetLookup(AssetLookup lookup, GuidResolve resolve)
    {
        m_AssetLookup = std::move(lookup);
        m_GuidResolve = std::move(resolve);
    }

    struct InputEntry
    {
        // One of the two functions is set while the input is loaded; both are null after its module removed it.
        AiInputFunction Function = nullptr;
        AiBoundInput Bound;
        AiCallThreading Threading = AiCallThreading::CallingThread;
        // The entry keeps the caption and the unit, so that a purge restores them with the function.
        std::string Caption;
        std::string Unit;

        bool IsLoaded() const { return Function != nullptr || Bound.Function != nullptr; }
    };
    // The arguments of a task or a condition. The entry keeps them, so that a purge restores them with the function.
    struct ArgumentList
    {
        std::vector<NamedArgument> Arguments;
        // The default of each argument; the zero value of its type for an argument with no default.
        std::vector<AiArgumentValue> Defaults;
        // True when an argument has no default.
        bool HasRequired = false;
        // A hash of the names, the types and the defaults, and of a task's memory cells: equal lists have equal stamps.
        uint64 Stamp = 0;
    };
    struct TaskEntry
    {
        // A task of script code has the functions of Script and none of Definition; both are null after its module
        // removed it.
        AiTaskDefinition Definition;
        AiScriptTask Script;
        ArgumentList Arguments;

        bool IsLoaded() const { return Definition.Tick != nullptr || Script.Tick != nullptr; }
    };
    struct ConditionEntry
    {
        // One of the two functions is set while the condition is loaded, like InputEntry.
        AiConditionFunction Function = nullptr;
        AiBoundCondition Bound;
        AiCallThreading Threading = AiCallThreading::JobThreads;
        ArgumentList Arguments;

        bool IsLoaded() const { return Function != nullptr || Bound.Function != nullptr; }
    };
    struct CommandEntry
    {
        // A command of script code has the function of Script and no Function; both are null after its module removed
        // it.
        AiCommandFunction Function = nullptr;
        AiScriptCommand Script;

        bool IsLoaded() const { return Function != nullptr || Script.Function != nullptr; }
    };
    // Adds the input entry under `name`, or replaces the entry of the name; `caller` names the function in an error.
    uint16 AddInput(const char* caller, InputEntry entry, std::string_view name);
    // Adds the condition entry under `name` like AddInput.
    uint16 AddCondition(const char* caller, ConditionEntry entry, std::string_view name);
    // Adds the task entry under `name` like AddInput; a replacement with another stamp logs that the programs of the
    // old one compile again.
    uint16 AddTask(const char* caller, TaskEntry entry, std::string_view name);
    // Adds the command entry under `name` like AddInput. An empty name adds a new entry each time.
    uint16 AddCommand(const char* caller, CommandEntry entry, std::string_view name);
    // The command with the id when loaded script code provides it, else null. AiApplySystem collects its orders in
    // place of a call.
    const AiScriptCommand* FindScriptCommand(uint16 id) const
    {
        return m_Commands[id].Script.Function != nullptr ? &m_Commands[id].Script : nullptr;
    }
    // The name of the command with the id, also after its module removed it; empty for a command with no name.
    std::string_view GetCommandName(uint16 id) const { return m_CommandNames[id]; }
    // The functions of the task with the id when loaded script code provides it, else null. A state-tree host function
    // writes a row for such a task in place of a call.
    const AiScriptTask* FindScriptTask(uint16 id) const
    {
        return m_Tasks[id].Script.Tick != nullptr ? &m_Tasks[id].Script : nullptr;
    }
    // Calls `function` of a task of script code for the rows of `call`, while the world refuses each structural change
    // and the registry refuses to grow, like a bound input.
    void CallScriptTask(AiScriptTaskFunction function, uint64 context, const ECS::World& world,
                        AiScriptTaskCall& call) const;
    /// The module generation that registered an entry, and the one that registered the entry it
    /// replaced. An empty stamp is not module-owned.
    struct EntryOwner
    {
        ECS::ModuleRegistrationStamp Current;
        ECS::ModuleRegistrationStamp Replaced;
    };

    // `replaced` is null for a table whose entries have no names and are never replaced (the sensors).
    template <typename T>
    static void PurgeTable(std::vector<T>& values, std::vector<EntryOwner>& owners,
                           std::type_identity_t<std::vector<T>>* replaced, std::string_view moduleId,
                           uint64 generation);
    // The entries that a retire removes: those of the generations of the module below a generation, or those of one.
    enum class RetireScope : uint8
    {
        OlderGenerations,
        OneGeneration,
    };
    // True when a retire of `scope` removes the registration `stamp`.
    static bool IsRetired(const ECS::ModuleRegistrationStamp& stamp, std::string_view moduleId, uint64 generation,
                          RetireScope scope);
    // Returns the id of each entry whose registration it removed.
    template <typename T>
    static std::vector<uint16> RetireTable(std::vector<T>& values, std::vector<EntryOwner>& owners,
                            std::type_identity_t<std::vector<T>>* replaced, std::string_view moduleId,
                            uint64 generation, RetireScope scope);
    // Removes the entries of `scope` from every table, logs their names, and checks the programs again.
    void Retire(std::string_view moduleId, uint64 generation, RetireScope scope);
    // The index of `name` in `names`, or kNoId. An empty name is never found.
    static uint16 FindName(const std::vector<std::string>& names, std::string_view name);
    // Resolves each name to its id in `table`. Logs the first name that is not in `registered`, the names that
    // loaded code registers, with the registered ones; `source` names the caller and the file kind.
    static bool ResolveNames(const char* source, const std::vector<std::string>& names,
                             const std::vector<std::string>& registered, const std::vector<std::string>& table,
                             const char* kind, std::vector<uint16>& outIds);
    // The id of each name of `names` in `registered`; kNoId for a name that it does not hold.
    static std::vector<uint16> ResolveCheckedNames(const std::vector<std::string>& names,
                                                   const std::vector<std::string>& registered);
    // The number of the signal `id` of the list of SetSignals; kNoId when the list does not hold it.
    uint16 FindSignalNumber(const GUID& id) const;
    // False for an event type, kNoId, and a signal that the list of SetSignals does not hold.
    bool IsSignalInList(uint16 type) const;
    // The id of the first signal that state-tree program `programId` waits for and the list of SetSignals does not
    // hold; a null GUID when there is none. AiDecideSystem names it in its error.
    GUID FindMissingSignal(uint16 programId) const;
    // The default values of the arguments of the task with the id: an option of a utility program runs the task with
    // them, and so does a task of a program compiled for other arguments.
    AiArguments GetTaskDefaults(uint16 id) const { return AiArguments(m_Tasks[id].Arguments.Defaults); }
    // True, with an error from `caller`, while a bound input, condition or task runs: the call would grow or change the
    // tables that the decide that called it reads (program reservation, name registration, the retire of a load).
    bool RefuseInBoundCall(const char* caller) const;
    bool IsRunnable(const AiProgram& program) const;
    bool IsRunnable(const AiStateTreeProgram& program) const;
    // True when the stamps of the program are the stamps of its tasks and conditions in the registry. A task or a
    // condition that its module removed is not counted: the program does not run until the name registers again.
    bool HasCurrentArguments(const AiStateTreeProgram& program) const;
    // The arguments of task `task` (of kind `kind`) of `program`: its values, or the registration's defaults when the
    // program was compiled for other arguments of the task.
    AiArguments TaskArgumentsOf(const AiStateTreeProgram& program, uint32 task, uint16 kind) const;
    // Refuses, with an error from `caller`, an option of the program whose task keeps memory cells or has an argument
    // with no default: an option set gives a task neither.
    bool CheckOptionTasks(const char* caller, const AiProgram& program) const;
    // Resolves the task and input names of the option set into `out`. `source` names the caller in the error.
    bool ResolveProgram(const char* source, const AiOptionSetData& data, AiProgram& out) const;
    // ResolveProgram, then the checks of AddProgram. `source` names the caller in the error.
    bool CompileOptionSet(const char* source, const AiOptionSetData& data, AiProgram& out) const;
    // Marks the pending program `id` as filled, and adds it to the binds that each world checks.
    void FinishBind(uint16 id);
    // Copies into `out` the programs that a bind filled since the last call for `worldId`; all of them at the
    // first call for a world. AiTickSystem calls it at each AI tick of a world.
    void TakeBoundPrograms(uint64 worldId, std::vector<uint16>& out);
    // Links the file with the files that its states run when `linker` is not null, checks each file with
    // CheckStateTreeNames and CheckStateTreeArguments, and resolves the names and the arguments into `out`. `source`
    // names the caller in the error, and `fileName` the file in a refusal of the link.
    bool ResolveStateTree(const char* source, const AiStateTreeData& data, std::string_view fileName,
                          const AiStateTreeLinker* linker, AiStateTreeProgram& out) const;
    // What the compile of a program file with the files that its states run gives.
    enum class FileCompile : uint8
    {
        Compiled,
        // A file that a state runs is not in the registry yet; it is in m_MissingProgramFiles.
        WaitsForFiles,
        Refused,
    };
    // A program file that a state runs, and the data that a program linked last.
    struct LinkedFile
    {
        SharedPtr<const AiStateTreeAsset> Asset;
        SharedPtr<const AiStateTreeData> Data;
    };
    // Compiles the data of `asset` with the program files that its states run into `out`, and gives in `outFiles` each
    // such file with the data that it linked. `source` names the caller in the error.
    FileCompile CompileProgramFile(const char* source, const AiStateTreeAsset& asset, const AiStateTreeData& data,
                                   AiStateTreeProgram& out, std::vector<LinkedFile>& outFiles);
    // Binds the pending program `index` that waits for its files, when the registry has them all.
    void BindWaitingProgram(size_t index);
    // Adds the compiled program as a new state-tree program, with no asset to follow. `caller` names the caller in
    // the error. Returns its id, or AiAgent::kNoProgram when the registry is full.
    uint16 InternStateTree(AiStateTreeProgram program, const char* caller);
    // Compiles the new data of each program of an asset (LoadProgram, BindProgram, LoadStateTree, BindStateTree) under
    // the same id; a refused file keeps the old program. Then calls the remap of the program's kind once per id
    // replaced since the last call for `worldId`, with the program that the world's agents run.
    void ReloadPrograms(uint64 worldId, FunctionRef<void(uint16 id, const AiProgram& oldProgram)> remapOptions,
                        FunctionRef<void(uint16 id, const AiStateTreeProgram& oldProgram)> remapStateTree);
    // Keeps the old program of each changed file in m_RetiredPrograms under a new reload generation.
    void CompileReloadedPrograms();
    // Forgets the worlds that do not exist, then frees each retired program that every AI world remapped.
    void FreeRetiredPrograms();
    void RefreshRunnablePrograms();

    // An entry its module removed holds a null function; its name stays so that the name can register again.
    std::vector<InputEntry> m_Inputs;
    std::vector<std::string> m_InputNames;
    std::vector<EntryOwner> m_InputOwners;
    std::vector<InputEntry> m_ReplacedInputs;
    std::vector<ConditionEntry> m_Conditions;
    std::vector<std::string> m_ConditionNames;
    std::vector<EntryOwner> m_ConditionOwners;
    std::vector<ConditionEntry> m_ReplacedConditions;
    // An event type has no function: 1 while registered, 0 when its module removed it.
    std::vector<uint8> m_EventTypes;
    std::vector<std::string> m_EventTypeNames;
    std::vector<EntryOwner> m_EventTypeOwners;
    std::vector<uint8> m_ReplacedEventTypes;
    // Every signal id that a list held, in first-set order: signal n has the number kSignalTypeBit | n.
    struct SignalEntry
    {
        std::string Name;
        // False when the last list did not hold the id.
        bool InList = false;
    };
    std::vector<SignalEntry> m_Signals;
    // The index in m_Signals of each signal id.
    FlatMap<GUID, uint16> m_SignalIndices;
    std::vector<TaskEntry> m_Tasks;
    std::vector<std::string> m_TaskNames;
    std::vector<EntryOwner> m_TaskOwners;
    std::vector<TaskEntry> m_ReplacedTasks;
    uint64 m_Version = 0;
    std::vector<AiSensorFunction> m_Sensors;
    std::vector<EntryOwner> m_SensorOwners;
    std::vector<CommandEntry> m_Commands;
    // Empty for a command that only code with its id gives.
    std::vector<std::string> m_CommandNames;
    std::vector<EntryOwner> m_CommandOwners;
    std::vector<CommandEntry> m_ReplacedCommands;
    // The asset of a program that follows its asset, and the data it compiled last; a null asset for a program that
    // does not follow one.
    template <typename TData>
    struct AssetSource
    {
        SharedPtr<const DataAsset<TData>> Asset;
        SharedPtr<const TData> Data;
    };

    std::vector<AiProgram> m_Programs;
    std::vector<AssetSource<AiOptionSetData>> m_ProgramSources;
    std::vector<uint8> m_ProgramRunnable;
    // 1 while the program waits for its bind. A pending program is never runnable.
    std::vector<uint8> m_ProgramPending;
    // State-tree program id & ~AiAgent::kStateTreeProgramBit indexes these.
    std::vector<AiStateTreeProgram> m_StateTrees;
    std::vector<uint8> m_StateTreeRunnable;
    std::vector<uint8> m_StateTreePending;
    std::vector<uint16> m_PendingPrograms;
    // Each bound program in bind order, and the number of them that each AI world checked, by world id.
    std::vector<uint16> m_BoundPrograms;
    FlatMap<uint64, uint32> m_CheckedBinds;
    // The source of a state-tree program, with the program files that its states run.
    struct StateTreeSource : AssetSource<AiStateTreeData>
    {
        std::vector<LinkedFile> Files;
        // True while the last compile waits for a program file that m_MissingProgramFiles lists.
        bool WaitsForFiles = false;
    };
    std::vector<StateTreeSource> m_StateTreeSources;
    // Each program file that a state of a program runs, by its GUID, as the loader gave it (AddProgramFile), and the
    // asset of each state-tree program that follows its asset.
    FlatMap<GUID, SharedPtr<const AiStateTreeAsset>> m_ProgramFiles;
    std::vector<GUID> m_MissingProgramFiles;
    // The reload of a program is a generation. The old program stays until each AI world remapped its agents.
    // Only the main thread writes these tables, m_Programs and m_StateTrees, at the AI tick of a world, while no AI
    // job runs.
    struct RetiredProgram
    {
        uint16 Id = 0;
        uint32 Generation = 0;
        std::variant<AiProgram, AiStateTreeProgram> Program;
    };
    // Ordered by generation.
    std::vector<RetiredProgram> m_RetiredPrograms;
    // The generation at the last remap of each AI world, by world id.
    FlatMap<uint64, uint32> m_RemappedGenerations;
    uint32 m_ReloadGeneration = 0;
    // The bound inputs, conditions and tasks that run now (ReadInput, TestCondition, CallScriptTask): main thread only,
    // as the calls.
    mutable uint32 m_BoundCallDepth = 0;
    // The arguments structs of the bound condition that runs now (TestCondition): main thread only, as the calls.
    mutable std::vector<uint8> m_ConditionArguments;
    AssetLookup m_AssetLookup;
    GuidResolve m_GuidResolve;
    // The state-tree programs in m_StateTrees that have an entity parameter. AiEntityParameterBinder does nothing at 0.
    uint32 m_EntityParameterPrograms = 0;
};

} // namespace GameEngine::AIECS
