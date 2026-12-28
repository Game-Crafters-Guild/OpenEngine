#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <array>
#include <string>
#include <type_traits>

namespace GameEngine::AIECS
{

/// The most bytes of the data of one order of a command of script code.
inline constexpr uint32 kMaxCommandDataBytes = 64;

/// The data of an order of a command that takes AiCommand::Target and AiCommand::Argument: the data of each native
/// command, and of a command of script code whose Apply takes AiOrderData.
struct AiOrderData
{
    ECS::EntityHandle Target;
    int32 Argument = 0;
    uint32 Padding = 0;
};

/// What the Apply of a command of script code takes.
enum class AiCommandDataKind : uint8
{
    /// No data: Apply takes the agent only.
    None,
    /// AiOrderData, so a C++ task can give the command with AiCommand::Target and AiCommand::Argument.
    OrderData,
    /// A struct of the class: only a task of script code gives it. AiCommand::Argument is the place of its bytes.
    Struct,
};

/// One call of a command of script code: all its orders of one AI tick, in the order of the walk of AiApplySystem.
/// Order i is of Agents[i], and its data is the DataSize bytes at Data + i * DataSize. The function of the call runs on
/// the calling thread of AiApplySystem and may change the world of World as a native command function does.
struct AiScriptCommandCall
{
    /// The ECS::World of the call, as the script interface names a world (its address).
    uint64 World = 0;
    const ECS::EntityHandle* Agents = nullptr;
    const uint8* Data = nullptr;
    uint32 DataSize = 0;
    uint32 Count = 0;
};

/// The batch function of a command of script code: it calls Apply for each order of `call`. `context` is the value of
/// the registration.
using AiScriptCommandFunction = void (*)(uint64 context, const AiScriptCommandCall* call);

/// A command that script code provides (AiScriptNames): its batch function and the shape of its data.
struct AiScriptCommand
{
    AiScriptCommandFunction Function = nullptr;
    uint64 Context = 0;
    /// The bytes of the data struct; 0 for None, sizeof(AiOrderData) for OrderData.
    uint32 DataSize = 0;
    AiCommandDataKind DataKind = AiCommandDataKind::None;
    /// The name of the data struct in the class's language, for the error of an order that a C++ task gives.
    std::string DataName;
};

/// One order that a task of script code gives in its call (AiScriptTaskCall::Orders). The engine checks it as
/// AiTaskContext::IssueCommand checks an order, and that Size is the size that the command registered.
struct AiScriptTaskOrder
{
    /// The row of the call whose agent gives the order.
    uint32 Row = 0;
    /// The id of the command (AiRegistry::FindCommand).
    uint16 Command = 0;
    uint16 Size = 0;
    std::array<uint8, kMaxCommandDataBytes> Data{};
};

static_assert(std::is_standard_layout_v<AiOrderData> && sizeof(AiOrderData) == 16);
// GE_AI_CommandCall of the script interface has this layout; AiNamesABI.cpp compares the two at every pointer width.
// The size below is the size where pointers have 8 bytes.
static_assert(std::is_standard_layout_v<AiScriptCommandCall> &&
                  (sizeof(void*) != 8 || sizeof(AiScriptCommandCall) == 32),
              "AiScriptCommandCall changed size: change GE_AI_CommandCall and AiCommandCallNative to match, then "
              "update this size");
static_assert(std::is_standard_layout_v<AiScriptTaskOrder> && sizeof(AiScriptTaskOrder) == 72);

} // namespace GameEngine::AIECS
