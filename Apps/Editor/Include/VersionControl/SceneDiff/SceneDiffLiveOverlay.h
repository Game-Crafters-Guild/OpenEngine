#pragma once

#include "ECS/ECS.h"
#include "VersionControl/SceneDiff/SceneDiff.h"

namespace GameEngine::Editor
{

// Puts the live component values of `entity` over a diff of the saved file against its base revision, because
// BuildSceneDiff reads the file on disk and does not see an edit made after the last save. A field that another
// component drives keeps the state that the two files give it. The keys have the name that each component has in a file
// now, so a component whose name in the file changed is one component. The place of the entity among its siblings is left
// out: it is no value of one entity. Main thread only.
SceneObjectDiff OverlaySceneDiffWithLiveValues(SceneObjectDiff object,
                                               ECS::World& world,
                                               ECS::EntityHandle entity);

} // namespace GameEngine::Editor
