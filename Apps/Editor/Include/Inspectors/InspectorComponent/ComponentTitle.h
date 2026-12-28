#pragma once

#include "ECS/ECS.h"

#include <string>

namespace GameEngine::Editor
{
/// The name of a component type as the Inspector shows it: the registered title of the type, else its type name read
/// as words (ComponentTypeAsWords): "MyGame.HealthPool" is "Health Pool", and "Health Pool (MyGame)" when another
/// component has that short name.
std::string ComponentTitle(ECS::ComponentTypeId typeId);

/// The type that has the title `name`. False when none has it, and for the title of a terrain effect or of a type with
/// no registered title: those do not lead back to a type.
bool TryFindComponentTypeByTitle(const std::string& name, ECS::ComponentTypeId& out);
} // namespace GameEngine::Editor
