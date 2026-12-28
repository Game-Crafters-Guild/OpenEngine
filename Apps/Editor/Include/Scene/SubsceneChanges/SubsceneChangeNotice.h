#pragma once

#include "ECS/ECS.h"

namespace GameEngine
{
struct InspectorContext;
}

namespace GameEngine::Editor
{

/// Says in the Scene View that a save of the open scene keeps no change of an object of `subscene`, a subscene that
/// Scene::FindSubsceneOf gives. The button opens the scene file that keeps it, and the editor asks first about the
/// changes that are not saved. Shows nothing for a `subscene` that is none. Main thread only.
void ShowSubsceneChangeNotice(const ECS::World& world, ECS::EntityHandle subscene);

/// The Inspector banner of an object of a subscene: the text and the button of ShowSubsceneChangeNotice. Adds nothing
/// for an object of the open scene's own.
void AddSubsceneChangeBanner(const InspectorContext& context);

} // namespace GameEngine::Editor
