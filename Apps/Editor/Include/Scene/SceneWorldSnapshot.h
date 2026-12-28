#pragma once

#include "Scene/WorldSnapshot.h"

namespace GameEngine::Editor
{
/** The world that Play takes at entry and puts back at Stop, with the scene document's mark of changes
 *  outside the history at that time. A World without bytes is a failed capture. HoldsFileContent: the scene had no change
 *  against its file, also none that nobody reported. */
struct SceneWorldSnapshot
{
    Scene::WorldSnapshot World;
    bool UntrackedDirty = false;
    bool HoldsFileContent = false;
};
} // namespace GameEngine::Editor
