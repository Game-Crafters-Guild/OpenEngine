#include "Scripting/AiNamesABI.h"

#include "AbiMainThread.h"
#include "AIECS/AiArgument.h"
#include "AIECS/AiScriptNames.h"
#include "AIECS/AiScriptTask/AiScriptArgumentBytes.h"
#include "ECS/ECS.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

using GameEngine::AIECS::AiArgument;
using GameEngine::AIECS::AiArgumentType;
using GameEngine::AIECS::AiBoundCondition;
using GameEngine::AIECS::AiCommandDataKind;
using GameEngine::AIECS::AiOrderData;
using GameEngine::AIECS::AiScriptCommand;
using GameEngine::AIECS::AiScriptCommandCall;
using GameEngine::AIECS::AiScriptCommandFunction;
using GameEngine::AIECS::AiBoundInput;
using GameEngine::AIECS::AiRegistry;
using GameEngine::AIECS::AiScriptNames;
using GameEngine::AIECS::AiScriptTask;
using GameEngine::AIECS::AiScriptTaskCall;
using GameEngine::AIECS::AiScriptTaskEvent;
using GameEngine::AIECS::AiScriptTaskFunction;
using GameEngine::AIECS::AiScriptTaskOrder;

// A GE_ECS_Entity is the bytes of an EntityHandle (EntityHandle::Bits), so a batch function of the C interface is
// called as the registry's bound function.
static_assert(sizeof(GameEngine::ECS::EntityHandle) == sizeof(GE_ECS_Entity));
static_assert(std::is_trivially_copyable_v<GameEngine::ECS::EntityHandle>);

// The structs of a task's call are the engine's AiScriptTaskCall, AiScriptTaskEvent and AiScriptTaskOrder, so a batch
// function of a task is called as the registry's task function.
static_assert(sizeof(GE_AI_TaskEvent) == sizeof(AiScriptTaskEvent));
static_assert(offsetof(GE_AI_TaskEvent, Payload) == offsetof(AiScriptTaskEvent, Payload));
static_assert(offsetof(GE_AI_TaskEvent, Row) == offsetof(AiScriptTaskEvent, Row));
static_assert(offsetof(GE_AI_TaskEvent, Type) == offsetof(AiScriptTaskEvent, Type));
static_assert(sizeof(GE_AI_TaskCall) == sizeof(AiScriptTaskCall));
static_assert(offsetof(GE_AI_TaskCall, Memory) == offsetof(AiScriptTaskCall, Memory));
static_assert(offsetof(GE_AI_TaskCall, Reasons) == offsetof(AiScriptTaskCall, Reasons));
static_assert(offsetof(GE_AI_TaskCall, Results) == offsetof(AiScriptTaskCall, Results));
static_assert(offsetof(GE_AI_TaskCall, EventRooms) == offsetof(AiScriptTaskCall, EventRooms));
static_assert(offsetof(GE_AI_TaskCall, RoomOf) == offsetof(AiScriptTaskCall, RoomOf));
static_assert(offsetof(GE_AI_TaskCall, Events) == offsetof(AiScriptTaskCall, Events));
static_assert(offsetof(GE_AI_TaskCall, OrderRooms) == offsetof(AiScriptTaskCall, OrderRooms));
static_assert(offsetof(GE_AI_TaskCall, Orders) == offsetof(AiScriptTaskCall, Orders));
static_assert(offsetof(GE_AI_TaskCall, Arguments) == offsetof(AiScriptTaskCall, Arguments));
static_assert(offsetof(GE_AI_TaskCall, EventCapacity) == offsetof(AiScriptTaskCall, EventCapacity));
static_assert(offsetof(GE_AI_TaskCall, EventCount) == offsetof(AiScriptTaskCall, EventCount));
static_assert(offsetof(GE_AI_TaskCall, OrderCapacity) == offsetof(AiScriptTaskCall, OrderCapacity));
static_assert(offsetof(GE_AI_TaskCall, OrderCount) == offsetof(AiScriptTaskCall, OrderCount));
static_assert(sizeof(GE_AI_OrderData) == sizeof(AiOrderData));
static_assert(offsetof(GE_AI_OrderData, Target) == offsetof(AiOrderData, Target));
static_assert(offsetof(GE_AI_OrderData, Argument) == offsetof(AiOrderData, Argument));
static_assert(sizeof(GE_AI_TaskCommand) == sizeof(AiScriptTaskOrder));
static_assert(offsetof(GE_AI_TaskCommand, Command) == offsetof(AiScriptTaskOrder, Command));
static_assert(offsetof(GE_AI_TaskCommand, Size) == offsetof(AiScriptTaskOrder, Size));
static_assert(offsetof(GE_AI_TaskCommand, Data) == offsetof(AiScriptTaskOrder, Data));
static_assert(offsetof(GE_AI_TaskCall, Count) == offsetof(AiScriptTaskCall, Count));
static_assert(offsetof(GE_AI_TaskCall, MemoryCells) == offsetof(AiScriptTaskCall, MemoryCells));
static_assert(offsetof(GE_AI_TaskCall, Tick) == offsetof(AiScriptTaskCall, Tick));
static_assert(offsetof(GE_AI_TaskCall, ArgumentBytes) == offsetof(AiScriptTaskCall, ArgumentBytes));

// The struct of a command's call is the engine's AiScriptCommandCall, so a batch function of a command is called as the
// registry's command function, and the kinds of its data are the engine's.
static_assert(sizeof(GE_AI_CommandCall) == sizeof(AiScriptCommandCall));
static_assert(offsetof(GE_AI_CommandCall, World) == offsetof(AiScriptCommandCall, World));
static_assert(offsetof(GE_AI_CommandCall, Agents) == offsetof(AiScriptCommandCall, Agents));
static_assert(offsetof(GE_AI_CommandCall, Data) == offsetof(AiScriptCommandCall, Data));
static_assert(offsetof(GE_AI_CommandCall, DataSize) == offsetof(AiScriptCommandCall, DataSize));
static_assert(offsetof(GE_AI_CommandCall, Count) == offsetof(AiScriptCommandCall, Count));
static_assert(GE_AI_CommandData_None == static_cast<int>(AiCommandDataKind::None));
static_assert(GE_AI_CommandData_OrderData == static_cast<int>(AiCommandDataKind::OrderData));
static_assert(GE_AI_CommandData_Struct == static_cast<int>(AiCommandDataKind::Struct));

// The types of an argument are the engine's, and a default holds the largest of them. The C# AiArgumentNative copies
// the layout, and a binding test compares it.
static_assert(GE_AI_Argument_Number == static_cast<int>(AiArgumentType::Number));
static_assert(GE_AI_Argument_WholeNumber == static_cast<int>(AiArgumentType::WholeNumber));
static_assert(GE_AI_Argument_Vector3 == static_cast<int>(AiArgumentType::Vector3));
static_assert(GE_AI_Argument_Asset == static_cast<int>(AiArgumentType::Asset));
static_assert(GE_AI_Argument_Entity == static_cast<int>(AiArgumentType::Entity));
static_assert(GE_AI_ARGUMENT_DEFAULT_BYTES == GameEngine::AIECS::GetArgumentByteCount(AiArgumentType::Asset));
static_assert(sizeof(GE_AI_Argument) == 64);
static_assert(offsetof(GE_AI_Argument, Type) == 12);
static_assert(offsetof(GE_AI_Argument, Caption) == 16);
static_assert(offsetof(GE_AI_Argument, HasDefault) == 28);
static_assert(offsetof(GE_AI_Argument, Unit) == 32);
static_assert(offsetof(GE_AI_Argument, Default) == 48);

// The registry's task function of a batch function of the C interface; null for null.
AiScriptTaskFunction TaskFunctionOf(GE_AI_TaskBatchFn function)
{
    return reinterpret_cast<AiScriptTaskFunction>(function);
}

std::string_view TextOf(const char* utf8, uint32_t length)
{
    return utf8 != nullptr ? std::string_view(utf8, length) : std::string_view();
}

// True on the main thread outside a job; else logs that `function` changes nothing.
bool OnMainThread(const char* function)
{
    if (GameEngine::ScriptingAbi::OnEngineMainThread())
        return true;
    Logger::Log::Error("{}: the call came from a thread that is not the main thread, so no AI name changes. "
                       "Register AI names from the main thread, as the generated module initializers do.",
                       function);
    return false;
}

GE_Result ResultOf(GameEngine::uint16 id)
{
    return id != AiRegistry::kNoId ? GE_Result_Ok : GE_Result_Fail;
}

// The arguments of a registration of script code in `out`, with views into the texts of `arguments`. False, with an
// error that names `function`, when the list is null with a count, or an argument has no GE_AI_ArgumentType.
bool ArgumentsOf(const char* function, const GE_AI_Argument* arguments, uint32_t count, std::vector<AiArgument>& out)
{
    out.clear();
    if (arguments == nullptr && count != 0)
    {
        Logger::Log::Error("{}: the list of {} arguments is null, so nothing is added. Pass the arguments, or a count "
                           "of 0.",
                           function, count);
        return false;
    }
    for (const GE_AI_Argument& argument : std::span(arguments, count))
    {
        if (argument.Type > GE_AI_Argument_Entity)
        {
            Logger::Log::Error("{}: the type {} of the argument '{}' is not a GE_AI_ArgumentType, so nothing is added. "
                               "Pass GE_AI_Argument_Number, WholeNumber, Vector3, Asset or Entity.",
                               function, argument.Type, TextOf(argument.Name, argument.NameLength));
            return false;
        }
        AiArgument& added = out.emplace_back();
        added.Name = TextOf(argument.Name, argument.NameLength);
        added.Type = static_cast<AiArgumentType>(argument.Type);
        if (argument.HasDefault != 0)
            added.Default = GameEngine::AIECS::ReadScriptArgumentValue(added.Type, argument.Default);
        added.Caption = TextOf(argument.Caption, argument.CaptionLength);
        added.Unit = TextOf(argument.Unit, argument.UnitLength);
    }
    return true;
}

} // namespace

extern "C"
{

GE_API GE_Result GE_CDECL GE_AI_OpenScriptNames(const char* assemblyUtf8, uint32_t assemblyLength, uint64_t* outLoad)
{
    if (outLoad == nullptr || !OnMainThread(__func__))
        return GE_Result_InvalidArg;
    *outLoad = AiScriptNames::Get().OpenLoad(TextOf(assemblyUtf8, assemblyLength));
    return *outLoad != AiScriptNames::kNoLoad ? GE_Result_Ok : GE_Result_InvalidArg;
}

GE_API GE_Result GE_CDECL GE_AI_CloseScriptNames(uint64_t load)
{
    if (!OnMainThread(__func__))
        return GE_Result_Fail;
    return AiScriptNames::Get().CloseLoad(load) ? GE_Result_Ok : GE_Result_NotFound;
}

GE_API GE_Result GE_CDECL GE_AI_RegisterScriptInput(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                    const char* captionUtf8, uint32_t captionLength,
                                                    const char* unitUtf8, uint32_t unitLength,
                                                    GE_AI_InputBatchFn function, uint64_t context)
{
    if (!OnMainThread(__func__))
        return GE_Result_Fail;
    const AiBoundInput input{reinterpret_cast<decltype(AiBoundInput::Function)>(function), context};
    return ResultOf(AiScriptNames::Get().RegisterInput(load, input, TextOf(nameUtf8, nameLength),
                                                       TextOf(captionUtf8, captionLength),
                                                       TextOf(unitUtf8, unitLength)));
}

GE_API GE_Result GE_CDECL GE_AI_RegisterScriptCondition(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                        const GE_AI_Argument* arguments, uint32_t argumentCount,
                                                        uint32_t argumentBytes, GE_AI_ConditionBatchFn function,
                                                        uint64_t context)
{
    std::vector<AiArgument> list;
    if (!OnMainThread(__func__) || !ArgumentsOf(__func__, arguments, argumentCount, list))
        return GE_Result_Fail;
    const AiBoundCondition condition{reinterpret_cast<decltype(AiBoundCondition::Function)>(function), context,
                                     argumentBytes};
    return ResultOf(AiScriptNames::Get().RegisterCondition(load, condition, TextOf(nameUtf8, nameLength), list));
}

GE_API GE_Result GE_CDECL GE_AI_RegisterScriptEvent(uint64_t load, const char* nameUtf8, uint32_t nameLength)
{
    if (!OnMainThread(__func__))
        return GE_Result_Fail;
    return ResultOf(AiScriptNames::Get().RegisterEventType(load, TextOf(nameUtf8, nameLength)));
}

GE_API GE_Result GE_CDECL GE_AI_RegisterScriptTask(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                   uint32_t memoryCells, const GE_AI_Argument* arguments,
                                                   uint32_t argumentCount, uint32_t argumentBytes,
                                                   GE_AI_TaskBatchFn enter, GE_AI_TaskBatchFn tick,
                                                   GE_AI_TaskBatchFn exit, uint64_t context)
{
    std::vector<AiArgument> list;
    if (!OnMainThread(__func__) || !ArgumentsOf(__func__, arguments, argumentCount, list))
        return GE_Result_Fail;
    const AiScriptTask task{TaskFunctionOf(enter), TaskFunctionOf(tick), TaskFunctionOf(exit), context,
                            argumentBytes};
    // A count past the registry's limit stays past it, so the registry refuses it with the fix.
    constexpr uint32_t kMostCells = std::numeric_limits<GameEngine::uint16>::max();
    const auto cells = static_cast<GameEngine::uint16>(std::min(memoryCells, kMostCells));
    return ResultOf(AiScriptNames::Get().RegisterTask(load, task, TextOf(nameUtf8, nameLength), cells, list));
}

GE_API uint16_t GE_CDECL GE_AI_FindScriptEvent(const char* nameUtf8, uint32_t nameLength)
{
    return AiRegistry::Get().FindEventType(TextOf(nameUtf8, nameLength));
}

GE_API GE_Result GE_CDECL GE_AI_RegisterScriptCommand(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                      const char* dataNameUtf8, uint32_t dataNameLength,
                                                      uint32_t dataSize, uint32_t dataKind,
                                                      GE_AI_CommandBatchFn function, uint64_t context)
{
    if (!OnMainThread(__func__))
        return GE_Result_Fail;
    if (dataKind > GE_AI_CommandData_Struct)
    {
        Logger::Log::Error("{}: the kind {} of the data of a command is not a GE_AI_CommandDataKind, so no command is "
                           "added. Pass GE_AI_CommandData_None, OrderData or Struct.",
                           __func__, dataKind);
        return GE_Result_Fail;
    }
    AiScriptCommand command;
    command.Function = reinterpret_cast<AiScriptCommandFunction>(function);
    command.Context = context;
    command.DataSize = dataSize;
    command.DataKind = static_cast<AiCommandDataKind>(dataKind);
    command.DataName = TextOf(dataNameUtf8, dataNameLength);
    return ResultOf(AiScriptNames::Get().RegisterCommand(load, std::move(command), TextOf(nameUtf8, nameLength)));
}

GE_API uint16_t GE_CDECL GE_AI_FindScriptCommand(const char* nameUtf8, uint32_t nameLength, uint32_t* outDataKind,
                                                 uint64_t* outContext)
{
    const AiRegistry& registry = AiRegistry::Get();
    const GameEngine::uint16 id = registry.FindCommand(TextOf(nameUtf8, nameLength));
    if (outDataKind == nullptr || outContext == nullptr || id == AiRegistry::kNoId)
        return id;
    GameEngine::uint64 context = 0;
    *outDataKind = static_cast<uint32_t>(AiScriptNames::Get().GetCommandData(id, context));
    *outContext = context;
    return id;
}

} // extern "C"
