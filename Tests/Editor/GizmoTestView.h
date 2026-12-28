#pragma once

#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/Angle.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"

namespace GameEngine::Editor::TestStubs
{

/// The vertical field of view of `MakeGizmoTestView`: one meter at one meter covers half of the view's height.
inline constexpr float kGizmoTestViewFovY = Mathematics::ToRadians(90.0f);

/// A camera block with real matrices, for a gizmo test that reads what is in the view: a square perspective view from
/// `eye` along `forward`, with world up as its up vector.
inline Rendering::CameraData MakeGizmoTestView(const Mathematics::WorldPosition& eye, const Mathematics::Vector3& forward)
{
    const Mathematics::Vector3 eye32 = eye - Mathematics::WorldPosition{};
    Rendering::CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eye32, eye32 + forward, Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(kGizmoTestViewFovY, 1.0f, 0.1f, 5000.0f);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

} // namespace GameEngine::Editor::TestStubs
