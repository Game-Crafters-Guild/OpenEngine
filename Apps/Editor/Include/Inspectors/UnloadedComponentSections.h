#pragma once

#include "ECS/Entity.h"

namespace GameEngine
{
class UIElement;
struct EditorContext;
}

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// Appends to `parent` one section for each component of `entity` whose type no loaded code registers, with a text
/// field for each value that the scene keeps. An edit of a value marks the scene as changed through `editorContext`
/// (null: nothing to mark). Returns the number of sections.
int AddUnloadedComponentSections(UIElement& parent, ECS::World& world, ECS::EntityHandle entity,
                                 const EditorContext* editorContext);

} // namespace GameEngine::Editor
