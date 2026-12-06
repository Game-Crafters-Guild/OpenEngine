#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

namespace GameEngine::AIECS
{

/// An order a task issues. AiApplySystem gives it to the command function registered as Type,
/// on the main thread, in entity order. The command function gives Target and Argument their meaning.
struct AiCommand
{
    ECS::EntityHandle Target;
    /// For a command of script code that takes a struct of its class (AiCommandDataKind::Struct), the engine sets it to
    /// the place of the order's data, which only a task of script code gives.
    int32 Argument = 0;
    uint16 Type = 0;
};

} // namespace GameEngine::AIECS
