#pragma once

#include "SceneView/SceneViewCameraPose.h"

#include <nlohmann/json_fwd.hpp>

namespace GameEngine::Editor
{

// The pose a camera move reaches at eased progress `t` in [0, 1]: position (in doubles) and distance on the
// straight line, yaw and pitch along the shorter arc. Is2D is the mode of `from`.
SceneViewCameraPose InterpolateCameraPose(const SceneViewCameraPose& from, const SceneViewCameraPose& to, float t);

// The pose as a camera bookmark stores it: {"pos": [x, y, z], "yawDeg", "pitchDeg", "distance", "is2D"},
// the position in doubles.
nlohmann::json CameraPoseToBookmarkJson(const SceneViewCameraPose& pose);

// Reads each field of a stored bookmark pose that is present and of the right kind into `pose`.
// A field that is missing or of another kind keeps its value.
void ReadBookmarkCameraPose(const nlohmann::json& json, SceneViewCameraPose& pose);

} // namespace GameEngine::Editor
