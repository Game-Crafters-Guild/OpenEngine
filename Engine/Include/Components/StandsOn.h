#pragma once

#include "ECS/Entity.h"

namespace GameEngine::Components
{

/// The entity that a character stands on, or no entity in the air. An entity with a CharacterController holds one, and
/// each physics step writes it. Scripts read it; the engine itself does not. A game that moves a character without a
/// CharacterController can add it and write it itself.
// @ge-no-add        comes with a CharacterController
// [DoNotSerialize]  each session finds the ground again
struct StandsOn
{
    static constexpr bool NotToggleable = true;

    /// Changes only when the character comes to another ground. Changed<StandsOn> skips the chunks in which no
    /// character did, and finds each character of the other chunks. The last value stays when the CharacterController
    /// is removed.
    ECS::EntityHandle Ground{};
};

} // namespace GameEngine::Components
