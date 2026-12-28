#pragma once

namespace GameEngine
{
struct InspectorContext;
}

namespace GameEngine::Editor
{

// The Inspector banner of an object for which a file of the scene did not give a part: its parent
// (Scene::DescribeLostParent), or the parts of its prefab (Scene::DescribeLostPrefab). It says why and what to do. Adds
// nothing for each other object.
void AddLostSourceNotice(const InspectorContext& context);

} // namespace GameEngine::Editor
