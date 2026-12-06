#include "SceneView/SceneViewProjection.h"

#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/Ray.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/VectorOps.h"
#include "SceneView/SceneViewEvents.h"

#include <cmath>

namespace GameEngine::Editor::SceneTools
{

namespace
{

// Nearest view depth, in meters, a perspective projection accepts; a nearer
// point is treated as behind the camera.
constexpr float kMinPerspectiveViewDepth = 0.01f;

// The view basis of the camera's yaw and pitch, the basis the Scene View renders with.
struct ViewBasis
{
    Mathematics::Vector3 Forward;
    Mathematics::Vector3 Right;
    Mathematics::Vector3 Up;
};

// Degrees to radians in the camera's order of operations, so a ray and a view basis have the bits the camera
// renders with.
ViewBasis MakeViewBasis(const ScenePointerCamera& camera)
{
    using Mathematics::Vector3;
    const float yawR = camera.YawDeg * Mathematics::Pi / 180.0f;
    const float pitR = camera.PitchDeg * Mathematics::Pi / 180.0f;
    ViewBasis basis;
    basis.Forward = Vector3(std::cos(pitR) * std::cos(yawR), std::sin(pitR), std::cos(pitR) * std::sin(yawR))
                        .NormalizeOrZero();
    basis.Right = Vector3::Cross(Vector3(0.0f, 1.0f, 0.0f), basis.Forward).NormalizeOrZero();
    basis.Up = Vector3::Cross(basis.Forward, basis.Right).NormalizeOrZero();
    return basis;
}

float TanHalfFieldOfView(const ScenePointerCamera& camera)
{
    return std::tan(camera.FieldOfViewDeg * Mathematics::Pi / 360.0f);
}

// The exact ray through a view pixel, for a camera whose view basis is `basis`.
Mathematics::WorldRay RayThroughPixel(const ScenePointerCamera& camera, const ViewBasis& basis, float viewX,
                                      float viewY, float viewW, float viewH)
{
    using Mathematics::Vector3;
    Mathematics::WorldRay ray{camera.Eye, basis.Forward};
    if (viewW <= 0.0f || viewH <= 0.0f)
        return ray;

    // View-local pixels to normalized device coordinates in [-1, 1], UI y down to NDC y up.
    const float ndcX = (2.0f * viewX) / viewW - 1.0f;
    const float ndcY = 1.0f - (2.0f * viewY) / viewH;
    const float aspect = viewW / viewH;

    if (camera.OrthoHeight > 0.0f)
    {
        // Parallel rays: the origin moves over the view plane. The offset adds to the eye in double.
        const float halfH = camera.OrthoHeight * 0.5f;
        const float halfW = halfH * aspect;
        const Vector3 offset = basis.Right * ndcX * halfW + basis.Up * ndcY * halfH;
        ray.Origin = camera.Eye + offset;
        return ray;
    }

    const float tanHalfFovY = TanHalfFieldOfView(camera);
    const float tanHalfFovX = tanHalfFovY * aspect;
    const Vector3 dirCamera = Vector3(ndcX * tanHalfFovX, ndcY * tanHalfFovY, 1.0f).NormalizeOrZero();
    ray.Direction =
        (basis.Right * dirCamera.x + basis.Up * dirCamera.y + basis.Forward * dirCamera.z).NormalizeOrZero();
    return ray;
}

} // namespace

Mathematics::WorldPosition PointerAnchorOf(const Mathematics::WorldPosition& eye)
{
    return Mathematics::WorldPosition::FromSector(Engine::Renderer::ComputeRenderOriginSector(eye),
                                                  Mathematics::Vector3{});
}

Mathematics::WorldPosition HoldPointerAnchor(ScenePointerAnchorHold& hold, const ScenePointerEvent& event,
                                             const Mathematics::WorldPosition& eye)
{
    // A press of the held button again means its release was lost: it takes a new anchor.
    const bool press = event.phase == PointerPhase::Down && event.button != PointerButton::None;
    if (press && (hold.Button == PointerButton::None || hold.Button == event.button))
    {
        hold.Anchor = PointerAnchorOf(eye);
        hold.Button = event.button;
    }
    const Mathematics::WorldPosition anchor = HeldPointerAnchor(hold, eye);
    if (event.phase == PointerPhase::Up && event.button == hold.Button)
        hold.Button = PointerButton::None;
    return anchor;
}

Mathematics::WorldPosition HeldPointerAnchor(const ScenePointerAnchorHold& hold, const Mathematics::WorldPosition& eye)
{
    return hold.Button != PointerButton::None ? hold.Anchor : PointerAnchorOf(eye);
}

Mathematics::WorldRay MakeScenePointerRay(const ScenePointerCamera& camera, float viewX, float viewY, float viewW,
                                          float viewH)
{
    return RayThroughPixel(camera, MakeViewBasis(camera), viewX, viewY, viewW, viewH);
}

void PopulateScenePointerEvent(const ScenePointerCamera& camera, const Mathematics::WorldPosition& anchor,
                               ScenePointerEvent& event)
{
    const ViewBasis basis = MakeViewBasis(camera);
    event.Ray = RayThroughPixel(camera, basis, event.viewX, event.viewY, event.viewW, event.viewH);
    event.Anchor = anchor;
    event.AnchorRay = GizmoRay{event.Ray.Origin - anchor, event.Ray.Direction};
    event.CameraOffset = camera.Eye - anchor;
    event.IsEditor2D = camera.IsEditor2D;
    event.CameraForward = basis.Forward;
    event.CameraRight = basis.Right;
    event.CameraUp = basis.Up;
    if (camera.OrthoHeight > 0.0f)
    {
        event.TanHalfFovY = 0.0f;
        event.OrthoHeight = camera.OrthoHeight;
    }
    else
    {
        event.TanHalfFovY = TanHalfFieldOfView(camera);
        event.OrthoHeight = 0.0f;
    }
}

Mathematics::WorldPosition PointerOnViewPlane(const ScenePointerEvent& event, float distance)
{
    const Mathematics::Vector3 planePoint = event.CameraOffset + event.CameraForward * distance;
    float t = 0.0f;
    Mathematics::Vector3 hit;
    if (Mathematics::IntersectRayPlane(event.AnchorRay, planePoint, event.CameraForward, t, hit))
        return event.Anchor + hit;
    return event.Anchor + event.AnchorRay.origin;
}

Mathematics::Ray3D WorldOriginRay(const ScenePointerEvent& event)
{
    return Mathematics::Ray3D{event.Ray.Origin - Mathematics::WorldPosition{}, event.Ray.Direction};
}

bool ProjectWorldToView(const ScenePointerEvent& view,
                        const Mathematics::WorldPosition& world,
                        Mathematics::Vector2& outPixel)
{
    using Mathematics::Vector3;

    if (view.viewW <= 0.0f || view.viewH <= 0.0f)
        return false;

    const Vector3 fromEye = (world - view.Anchor) - view.CameraOffset;
    const float vx = Vector3::Dot(fromEye, view.CameraRight);
    const float vy = Vector3::Dot(fromEye, view.CameraUp);
    const float aspect = view.viewW / view.viewH;

    float ndcX = 0.0f;
    float ndcY = 0.0f;
    if (view.TanHalfFovY <= 0.0f)
    {
        const float halfH = view.OrthoHeight * 0.5f;
        if (halfH <= 0.0f)
            return false;
        ndcX = vx / (halfH * aspect);
        ndcY = vy / halfH;
    }
    else
    {
        const float vz = Vector3::Dot(fromEye, view.CameraForward);
        if (vz <= kMinPerspectiveViewDepth)
            return false;
        ndcX = (vx / vz) / (view.TanHalfFovY * aspect);
        ndcY = (vy / vz) / view.TanHalfFovY;
    }

    outPixel = Mathematics::Vector2((ndcX * 0.5f + 0.5f) * view.viewW,
                                    (1.0f - (ndcY * 0.5f + 0.5f)) * view.viewH);
    return true;
}

} // namespace GameEngine::Editor::SceneTools
