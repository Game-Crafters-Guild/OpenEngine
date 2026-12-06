#pragma once

#include "SceneView/SceneViewToolStripRegistry.h"

#include <functional>
#include <string_view>

namespace GameEngine::Editor
{

// The entry's id: the name of the brush in the tool strip and on the debug server.
inline constexpr std::string_view kTerrainBrushToolId = "terrainBrush";

// The terrain brush's tool strip entry, available while the hosting view's world holds a terrain. The
// answer is cached per world and structural change, so the strip's per-frame read costs a few loads.
SceneViewToolStripEntry MakeTerrainBrushToolStripEntry();

} // namespace GameEngine::Editor
