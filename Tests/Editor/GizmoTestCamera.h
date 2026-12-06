#pragma once

#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"

namespace GameEngine::Editor::TestStubs
{

/// A camera block whose render origin is the sector of `eye`, for a gizmo render context in a test. Its matrices
/// stay zero: the context reads only the render origin.
inline Rendering::CameraData MakeGizmoTestCamera(const Mathematics::WorldPosition& eye = {})
{
    Rendering::CameraData camera{};
    Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

} // namespace GameEngine::Editor::TestStubs
