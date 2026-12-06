#pragma once

// GameSDK/AiNames.h: give the AI programs of a project the names of the game's inputs, tasks, conditions,
// events and commands. Each macro registers one name in AIECS::AiRegistry::Get() when its module loads. The user page
// docs/ai/ai-state-trees.mdx states the rules.

#include "AIECS/AiArgument.h"
#include "AIECS/AiArguments.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "ECS/Reflection.h"

#include <span>

/// Registers the input `Function` (AIECS::AiInputFunction) under `Name` when its module loads. `Threading` is
/// an AIECS::AiCallThreading value: CallingThread or JobThreads. The editor shows `Caption` and `Unit` for
/// the input; either can be "".
#define GE_REGISTER_AI_INPUT(Function, Threading, Name, Caption, Unit)                                    \
    static_assert(sizeof(Name) > 1, "GE_REGISTER_AI_INPUT: the name is empty. Give the name that a "       \
                                    "program file uses in a consideration's \"input\".");                  \
    namespace                                                                                              \
    {                                                                                                      \
    [[maybe_unused]] const ::GameEngine::uint16 GE_PP_CONCAT(ge_ai_input_, __LINE__) =                     \
        ::GameEngine::AIECS::AiRegistry::Get().RegisterInput(                                              \
            Function, ::GameEngine::AIECS::AiCallThreading::Threading, Name, Caption, Unit);               \
    }

/// Registers a task under `Name` when its module loads. `Enter` and `Exit` can be nullptr; `Tick` cannot
/// (AIECS::AiTaskDefinition). An optional last parameter names an array of AIECS::AiArgument: the arguments that a
/// program file can give the task.
#define GE_REGISTER_AI_TASK(Enter, Tick, Exit, Name, ...)                                                  \
    static_assert(sizeof(Name) > 1, "GE_REGISTER_AI_TASK: the name is empty. Give the name that a "        \
                                    "program file uses in a \"tasks\" list.");                             \
    namespace                                                                                              \
    {                                                                                                      \
    [[maybe_unused]] const ::GameEngine::uint16 GE_PP_CONCAT(ge_ai_task_, __LINE__) =                      \
        ::GameEngine::AIECS::AiRegistry::Get().RegisterTask(                                               \
            {Enter, Tick, Exit, Name, std::span<const ::GameEngine::AIECS::AiArgument>{__VA_ARGS__}});     \
    }

/// Registers a task like GE_REGISTER_AI_TASK that keeps `MemoryCells` cells of memory: each use of the task in a
/// state-tree program reads and writes its own cells through AIECS::AiTaskContext::GetMemory. A count of 0 or of
/// more than the largest cell class (64) stops the build. An option set refuses the task.
#define GE_REGISTER_AI_TASK_WITH_MEMORY(Enter, Tick, Exit, Name, MemoryCells, ...)                         \
    static_assert(sizeof(Name) > 1, "GE_REGISTER_AI_TASK_WITH_MEMORY: the name is empty. Give the name "   \
                                    "that a program file uses in a \"tasks\" list.");                      \
    static_assert((MemoryCells) > 0, "GE_REGISTER_AI_TASK_WITH_MEMORY: the task keeps no memory. Use "     \
                                     "GE_REGISTER_AI_TASK.");                                              \
    static_assert((MemoryCells) <= ::GameEngine::Components::AiCellsLarge::kCount,                         \
                  "GE_REGISTER_AI_TASK_WITH_MEMORY: the task keeps more memory cells than the largest cell "  \
                  "class (AiCellsLarge) holds. Give the task 64 memory cells or fewer.");                  \
    namespace                                                                                              \
    {                                                                                                      \
    [[maybe_unused]] const ::GameEngine::uint16 GE_PP_CONCAT(ge_ai_task_, __LINE__) =                      \
        ::GameEngine::AIECS::AiRegistry::Get().RegisterTask(                                               \
            {Enter, Tick, Exit, Name, std::span<const ::GameEngine::AIECS::AiArgument>{__VA_ARGS__},       \
             static_cast<::GameEngine::uint16>(MemoryCells)});                                             \
    }

/// Registers the condition `Function` (AIECS::AiConditionFunction) under `Name` when its module loads. An optional
/// last parameter names an array of AIECS::AiArgument: the arguments that a program file can give the condition.
#define GE_REGISTER_AI_CONDITION(Function, Name, ...)                                                      \
    static_assert(sizeof(Name) > 1, "GE_REGISTER_AI_CONDITION: the name is empty. Give the name that a "   \
                                    "program file uses in a \"condition\" field.");                        \
    namespace                                                                                              \
    {                                                                                                      \
    [[maybe_unused]] const ::GameEngine::uint16 GE_PP_CONCAT(ge_ai_condition_, __LINE__) =                 \
        ::GameEngine::AIECS::AiRegistry::Get().RegisterCondition(                                          \
            Function, Name, std::span<const ::GameEngine::AIECS::AiArgument>{__VA_ARGS__});                \
    }

/// Registers the event type `Name` when its module loads, and defines `Id`: a const uint16 in the enclosing
/// namespace that holds the id for AIECS::AiEvent::Type. A program names the event in an "event" field. Another
/// file gets the id at run time from AIECS::AiRegistry::FindEventType.
#define GE_REGISTER_AI_EVENT(Id, Name)                                                                     \
    static_assert(sizeof(Name) > 1, "GE_REGISTER_AI_EVENT: the name is empty. Give the name that a "       \
                                    "program file uses in an \"event\" field.");                           \
    [[maybe_unused]] const ::GameEngine::uint16 Id = ::GameEngine::AIECS::AiRegistry::Get().RegisterEventType(Name);

/// Registers the command `Function` (AIECS::AiCommandFunction) under `Name` when its module loads, and defines `Id`: a
/// const uint16 in the enclosing namespace that holds the id for AIECS::AiCommand::Type. A C# task gives the command by
/// this name. Another file gets the id at run time from AIECS::AiRegistry::FindCommand.
#define GE_REGISTER_AI_COMMAND(Id, Function, Name)                                                         \
    static_assert(sizeof(Name) > 1, "GE_REGISTER_AI_COMMAND: the name is empty. Give the name that a C# "  \
                                    "task gives to IssueCommand.");                                        \
    [[maybe_unused]] const ::GameEngine::uint16 Id =                                                       \
        ::GameEngine::AIECS::AiRegistry::Get().RegisterCommand(Function, Name);
