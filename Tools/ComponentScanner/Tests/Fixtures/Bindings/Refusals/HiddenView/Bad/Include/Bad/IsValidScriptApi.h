#pragma once

// The IsValid script module: the member Entity.IsValid hides its view of an entity. Never compiled: the scanner reads it.

#include "ECS/ECS.h"

namespace GameEngine::Bad::Script
{

/// Pushes the entity.
// @ge-script
void Push(ECS::EntityHandle entity);

} // namespace GameEngine::Bad::Script
