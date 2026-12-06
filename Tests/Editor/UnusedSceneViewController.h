#pragma once

#include "SceneView/SceneViewController.h"

#include <cstddef>

namespace GameEngine::Editor::TestStubs
{

/// Zeroed storage of the controller's size and alignment, never constructed: for a tool under test whose path
/// reads no member of its owner (a key press, a knot click).
inline SceneViewController& UnusedSceneViewController()
{
    alignas(SceneViewController) static std::byte s_Storage[sizeof(SceneViewController)] = {};
    return *reinterpret_cast<SceneViewController*>(s_Storage);
}

} // namespace GameEngine::Editor::TestStubs
