#pragma once

#include "Mathematics/Vector2.h"

#include <span>

namespace GameEngine::Editor::SceneTools
{

/// The points (cosine, sine) of a unit circle in `segments` equal steps from angle 0, and the first point again to
/// close it: `segments + 1` points. The shared gizmo primitives and the line shapes read them here and compute no sine
/// in a drawn frame. The points stay valid on the thread that asked for them.
std::span<const Mathematics::Vector2> UnitCircle(int segments);

} // namespace GameEngine::Editor::SceneTools
