#pragma once

// The GameCamera script API: rays through the picture of the game's active camera, the camera the
// Game View and the Player draw. Every marked declaration is generated into the C# binding
// (GameCamera); a native script calls the same functions. The bodies are in Engine
// (Engine/Source/Engine/Rendering/GameCameraScriptApi.cpp), beside the active camera they read.

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Rendering::Script
{

/// A ray in world space: it starts at origin, in meters, and goes along direction, which has length 1.
// @ge-script
struct WorldRay
{
    Mathematics::WorldPosition origin;
    Mathematics::Vector3 direction{0.0f, 0.0f, 1.0f};
};

/// The ray through a point of the play surface for the active game camera: give it the position from
/// Input.GetMousePosition, in the same units, to get the ray under the cursor. The ray starts on the
/// camera's near plane and goes away from the camera. The same point of the picture gives the same ray
/// in the editor's Game View and in the Player. False when the world has no camera, when the point is
/// in the black bars of a camera with an aspect ratio preset or outside the surface, before the host
/// has the surface, and for an orthographic pixel-perfect camera.
// @ge-script @ge-script-try @ge-context @ge-engine-thread
bool ScreenPointToRay(ECS::World& world, Mathematics::Vector2 point, WorldRay& ray);

} // namespace GameEngine::Rendering::Script
