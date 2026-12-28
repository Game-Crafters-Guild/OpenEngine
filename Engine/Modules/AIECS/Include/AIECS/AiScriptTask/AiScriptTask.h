#pragma once

#include "AIECS/AiScriptCommand/AiScriptCommand.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <array>
#include <type_traits>

namespace GameEngine::AIECS
{

/// An event that a task of script code posts in its call (AiScriptTaskCall::Events). The engine checks it as
/// AiTaskContext::PostEvent does and posts it from the agent of row Row.
struct AiScriptTaskEvent
{
    ECS::EntityHandle Target;
    std::array<uint32, 2> Payload{};
    /// The row of the call whose agent posts the event.
    uint32 Row = 0;
    /// The id of the event type (AiRegistry::FindEventType).
    uint16 Type = 0;
    uint16 Padding = 0;
};

/// One call of a task of script code: the rows of one kind (enter, tick or exit) of one task in one AI tick, in the
/// order of the batch. Row i is the instance of the task of Agents[i]. The function of the call reads and writes only
/// the spans of the call, on the calling thread of AiDecideSystem. After the call the engine checks each event and each
/// order as AiTaskContext checks them, and adds them to the decision row of the agent.
struct AiScriptTaskCall
{
    const ECS::EntityHandle* Agents = nullptr;
    /// MemoryCells cells for each row: the memory struct of the instance. Zero for an enter; a copy for an exit, whose
    /// writes the engine drops.
    uint32* Memory = nullptr;
    /// An exit: the AiTaskExitReason of each row. Null for an enter and a tick.
    const uint8* Reasons = nullptr;
    /// The AiTaskStatus of each row, Running on entry. A tick sets its result; an enter that fails sets Failed.
    uint8* Results = nullptr;
    /// The events that the agent of a row may still post in its decision: row i uses EventRooms[RoomOf[i]]. Rows of
    /// one agent's decision share one room.
    uint8* EventRooms = nullptr;
    const uint32* RoomOf = nullptr;
    /// The events of the call: EventCount of EventCapacity, in the order of the posts.
    AiScriptTaskEvent* Events = nullptr;
    /// The orders that the agent of a row may still give in its decision: row i uses OrderRooms[RoomOf[i]]. The orders
    /// of the native tasks of the decision count too.
    uint8* OrderRooms = nullptr;
    /// The orders of the call: OrderCount of OrderCapacity, in the order of giving.
    AiScriptTaskOrder* Orders = nullptr;
    /// ArgumentBytes bytes for each row: a copy of the arguments struct of the row's use, written when the row was.
    const uint8* Arguments = nullptr;
    uint32 EventCapacity = 0;
    uint32 EventCount = 0;
    uint32 OrderCapacity = 0;
    uint32 OrderCount = 0;
    uint32 Count = 0;
    uint32 MemoryCells = 0;
    /// The current AI tick.
    uint32 Tick = 0;
    /// The size of the task's arguments struct (AiScriptTask::ArgumentBytes).
    uint32 ArgumentBytes = 0;
};

/// The batch function of one method of a task of script code: it calls the method for each row of `call`. `context`
/// is the value of the registration.
using AiScriptTaskFunction = void (*)(uint64 context, AiScriptTaskCall* call);

/// A task that script code provides (AiScriptNames): its Tick, and its Enter and Exit when the class has them. The
/// state-tree host functions do not call them; they write rows, and AiDecideSystem calls the functions in one batch
/// on its calling thread after its jobs. ArgumentBytes is the size of the class's arguments struct, 0 for none.
struct AiScriptTask
{
    AiScriptTaskFunction Enter = nullptr;
    AiScriptTaskFunction Tick = nullptr;
    AiScriptTaskFunction Exit = nullptr;
    uint64 Context = 0;
    uint32 ArgumentBytes = 0;
};

static_assert(std::is_standard_layout_v<AiScriptTaskEvent> && sizeof(AiScriptTaskEvent) == 24);
// GE_AI_TaskCall of the script interface has this layout; AiNamesABI.cpp compares the two at every pointer width.
// The size below is the size where pointers have 8 bytes.
static_assert(std::is_standard_layout_v<AiScriptTaskCall> &&
                  (sizeof(void*) != 8 || sizeof(AiScriptTaskCall) == 112),
              "AiScriptTaskCall changed size: change GE_AI_TaskCall and AiTaskCallNative to match, then update this "
              "size");

} // namespace GameEngine::AIECS
