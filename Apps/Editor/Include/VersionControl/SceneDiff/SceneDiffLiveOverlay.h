#pragma once

#include "ECS/ECS.h"
#include "VersionControl/SceneDiff/SceneDiff.h"

namespace GameEngine::Editor
{

// Puts the live component values of `entity` over a diff of the saved file against its base revision, because
// BuildSceneDiff reads the file on disk and does not see an edit made after the last save. A field that another
// component drives keeps the state that the two files give it.
SceneObjectDiff OverlaySceneDiffWithLiveValues(SceneObjectDiff object,
                                               ECS::World& world,
                                               ECS::EntityHandle entity);

} // namespace GameEngine::Editor
