#pragma once

// The AI names of C# code: a script assembly registers its AI inputs, conditions, tasks, events and commands in the
// engine's AI registry, one load of the assembly at a time (AIECS/AiScriptNames.h). Main thread only, while no AI system
// runs.

#include "Scripting/ScriptingABI.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Fills out[i] with the input's value for agents[i], i below count; `context` is the value of the registration.
typedef void (GE_CDECL *GE_AI_InputBatchFn)(uint64_t context, const GE_ECS_Entity* agents, uint32_t count, float* out);
// Sets out[i] to 1 when the condition holds for agents[i], else to 0. `arguments` holds the arguments struct of the
// use: one for the call when `argumentStride` is 0, else one for agents[i] at arguments + i * argumentStride.
typedef void (GE_CDECL *GE_AI_ConditionBatchFn)(uint64_t context, const GE_ECS_Entity* agents, uint32_t count,
                                                const uint8_t* arguments, uint32_t argumentStride, uint8_t* out);

// An event that a task posts in its call, from the agent of row Row (AIECS/AiScriptTask.h, AiScriptTaskEvent).
typedef struct GE_AI_TaskEvent
{
    GE_ECS_Entity Target;
    uint32_t Payload[2];
    uint32_t Row;
    uint16_t Type;
    uint16_t Padding;
} GE_AI_TaskEvent;

// The data of an order of a native command, and of a C# command whose Apply takes AiOrderData: an entity and a number
// that the command gives their meaning (AIECS/AiScriptCommand/AiScriptCommand.h, AiOrderData).
typedef struct GE_AI_OrderData
{
    GE_ECS_Entity Target;
    int32_t Argument;
    uint32_t Padding;
} GE_AI_OrderData;

// An order that a task gives in its call, from the agent of row Row, with Size bytes of Data
// (AIECS/AiScriptCommand/AiScriptCommand.h, AiScriptTaskOrder).
typedef struct GE_AI_TaskCommand
{
    uint32_t Row;
    uint16_t Command;
    uint16_t Size;
    uint8_t Data[64];
} GE_AI_TaskCommand;

// The rows of one kind of one task in one AI tick (AIECS/AiScriptTask.h, AiScriptTaskCall): row i is the instance of
// the task of Agents[i], with MemoryCells cells of its memory struct at Memory + i * MemoryCells and its arguments
// struct at Arguments + i * ArgumentBytes.
typedef struct GE_AI_TaskCall
{
    const GE_ECS_Entity* Agents;
    uint32_t* Memory;
    const uint8_t* Reasons;
    uint8_t* Results;
    uint8_t* EventRooms;
    const uint32_t* RoomOf;
    GE_AI_TaskEvent* Events;
    uint8_t* OrderRooms;
    GE_AI_TaskCommand* Orders;
    const uint8_t* Arguments;
    uint32_t EventCapacity;
    uint32_t EventCount;
    uint32_t OrderCapacity;
    uint32_t OrderCount;
    uint32_t Count;
    uint32_t MemoryCells;
    uint32_t Tick;
    uint32_t ArgumentBytes;
} GE_AI_TaskCall;

// Calls one method of a task for each row of `call`; `context` is the value of the registration.
typedef void (GE_CDECL *GE_AI_TaskBatchFn)(uint64_t context, GE_AI_TaskCall* call);

// What the Apply of a command takes (AIECS/AiScriptCommand/AiScriptCommand.h, AiCommandDataKind).
typedef enum GE_AI_CommandDataKind
{
    GE_AI_CommandData_None = 0,
    GE_AI_CommandData_OrderData = 1,
    GE_AI_CommandData_Struct = 2,
} GE_AI_CommandDataKind;

// The orders of one command in one AI tick, in entity order (AIECS/AiScriptCommand/AiScriptCommand.h,
// AiScriptCommandCall): order i is of Agents[i], with DataSize bytes of data at Data + i * DataSize. World is the handle
// of the world of the AI that gave the orders, as GE_ECSABI_GetPrimaryWorld gives a handle.
typedef struct GE_AI_CommandCall
{
    uint64_t World;
    const GE_ECS_Entity* Agents;
    const uint8_t* Data;
    uint32_t DataSize;
    uint32_t Count;
} GE_AI_CommandCall;

// Calls Apply for each order of `call`; `context` is the value of the registration.
typedef void (GE_CDECL *GE_AI_CommandBatchFn)(uint64_t context, const GE_AI_CommandCall* call);

// The type of an argument of a condition or a task (AIECS/AiArgument.h, AiArgumentType).
typedef enum GE_AI_ArgumentType
{
    GE_AI_Argument_Number = 0,
    GE_AI_Argument_WholeNumber = 1,
    GE_AI_Argument_Vector3 = 2,
    GE_AI_Argument_Asset = 3,
    GE_AI_Argument_Entity = 4,
} GE_AI_ArgumentType;

// The bytes of the largest default of an argument: the GUID of an asset.
#define GE_AI_ARGUMENT_DEFAULT_BYTES 16

// One argument of a condition or a task of script code (AIECS/AiArgument.h, AiArgument): its name, its
// GE_AI_ArgumentType, and its caption and unit, as UTF-8 that the engine copies. When HasDefault is 1, Default holds the
// default as the bytes of the argument's field in the arguments struct.
typedef struct GE_AI_Argument
{
    const char* Name;
    uint32_t NameLength;
    uint32_t Type;
    const char* Caption;
    uint32_t CaptionLength;
    uint32_t HasDefault;
    const char* Unit;
    uint32_t UnitLength;
    uint32_t Padding;
    uint8_t Default[GE_AI_ARGUMENT_DEFAULT_BYTES];
} GE_AI_Argument;

// Starts a load of the script assembly named `assembly` and writes its id. GE_Result_InvalidArg for an empty name.
GE_API GE_Result GE_CDECL GE_AI_OpenScriptNames(const char* assemblyUtf8, uint32_t assemblyLength, uint64_t* outLoad);
// Ends the load when its code unloads: removes the names that no newer load of the assembly registered again.
// GE_Result_NotFound when the load is not open.
GE_API GE_Result GE_CDECL GE_AI_CloseScriptNames(uint64_t load);
// Registers an input of the load. The AI calls `function` once for all due agents of a program, on the thread that
// runs the AI. GE_Result_Fail when the registry refuses the name; the engine log names the cause and the fix.
GE_API GE_Result GE_CDECL GE_AI_RegisterScriptInput(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                    const char* captionUtf8, uint32_t captionLength,
                                                    const char* unitUtf8, uint32_t unitLength,
                                                    GE_AI_InputBatchFn function, uint64_t context);
// Registers a condition of the load, called like an input, with `argumentCount` arguments that a program file sets.
// `argumentBytes` is the size of its arguments struct; the registry refuses a size that is not the sum of the sizes of
// the arguments. GE_Result_Fail when the registry refuses the condition; the engine log names the cause and the fix.
GE_API GE_Result GE_CDECL GE_AI_RegisterScriptCondition(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                        const GE_AI_Argument* arguments, uint32_t argumentCount,
                                                        uint32_t argumentBytes, GE_AI_ConditionBatchFn function,
                                                        uint64_t context);
// Registers an event type of the load.
GE_API GE_Result GE_CDECL GE_AI_RegisterScriptEvent(uint64_t load, const char* nameUtf8, uint32_t nameLength);
// Registers a task of the load, with `memoryCells` cells of 4 bytes and the arguments of GE_AI_RegisterScriptCondition.
// The AI calls `enter`, `tick` and `exit` (enter and exit may be null) in one batch after its decisions of an AI tick.
// GE_Result_Fail when the registry refuses the task; the engine log names the cause and the fix.
GE_API GE_Result GE_CDECL GE_AI_RegisterScriptTask(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                   uint32_t memoryCells, const GE_AI_Argument* arguments,
                                                   uint32_t argumentCount, uint32_t argumentBytes,
                                                   GE_AI_TaskBatchFn enter, GE_AI_TaskBatchFn tick,
                                                   GE_AI_TaskBatchFn exit, uint64_t context);
// The id of the event type `name` that loaded code registers, for GE_AI_TaskEvent::Type; 0xFFFF when none does. A task
// calls it from its batch, on the thread that runs the AI.
GE_API uint16_t GE_CDECL GE_AI_FindScriptEvent(const char* nameUtf8, uint32_t nameLength);
// Registers a command of the load that a task gives by its name. Its Apply takes `dataKind` (a GE_AI_CommandDataKind) of
// `dataSize` bytes; `dataName` names the struct in the error of an order that a C++ task gives. The AI calls `function`
// once for all orders of the command in an AI tick, on the thread that runs the AI, after its native commands.
// GE_Result_Fail when the registry refuses the command; the engine log names the cause and the fix.
GE_API GE_Result GE_CDECL GE_AI_RegisterScriptCommand(uint64_t load, const char* nameUtf8, uint32_t nameLength,
                                                      const char* dataNameUtf8, uint32_t dataNameLength,
                                                      uint32_t dataSize, uint32_t dataKind,
                                                      GE_AI_CommandBatchFn function, uint64_t context);
// The id of the command `name` that loaded code provides, for GE_AI_TaskCommand::Command; 0xFFFF when no code provides
// it. `outDataKind` gets the GE_AI_CommandDataKind of its data (GE_AI_CommandData_OrderData for a native command), and
// `outContext` the context of its registration (0 for a native command). A task calls it from its batch.
GE_API uint16_t GE_CDECL GE_AI_FindScriptCommand(const char* nameUtf8, uint32_t nameLength, uint32_t* outDataKind,
                                                 uint64_t* outContext);

#ifdef __cplusplus
}
#endif
