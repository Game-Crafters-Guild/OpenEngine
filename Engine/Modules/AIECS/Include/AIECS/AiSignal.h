#pragma once

#include "AssetCore/GUID.h"

#include <string>

namespace GameEngine::AIECS
{

/// A signal of the game's list. A transition of a program file with "on": "signal" waits for it by Id, and game
/// code sends it with SendAiSignal (AiEvent.h). Each agent of the world whose program waits for it gets it.
/// A rename changes Name only, so no program changes. AiRegistry::SetSignals takes the list.
struct AiSignal
{
    /// Made once, with the signal, and never changed. A program file holds it.
    GUID Id;
    /// The words that a user sees, for example "Gate entered". Not empty; one signal per name, with upper and lower
    /// case ignored.
    std::string Name;
};

} // namespace GameEngine::AIECS
