#pragma once

#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"

#include <cstdint>

namespace GameEngine::Mathematics
{
struct Vector2;
struct Ray3D;
} // namespace GameEngine::Mathematics

namespace GameEngine::Editor::SceneTools
{

struct ScenePointerEvent;
enum class PointerButton : std::uint8_t;

/// The Scene View camera that a pointer ray starts from: the exact eye, the yaw and pitch in degrees
/// (look = (cos(pitch)cos(yaw), sin(pitch), cos(pitch)sin(yaw))), and the lens.
struct ScenePointerCamera
{
    Mathematics::WorldPosition Eye;
    float YawDeg = 0.0f;
    float PitchDeg = 0.0f;
    /// The vertical field of view in degrees of a perspective view.
    float FieldOfViewDeg = 60.0f;
    /// The full visible height in meters of an orthographic or 2D view; 0 for a perspective view.
    float OrthoHeight = 0.0f;
    bool IsEditor2D = false;
};

/// The origin of the render-origin sector of `eye`: the anchor of a pointer event that no press holds.
/// In sector (0,0,0) it is the world origin.
Mathematics::WorldPosition PointerAnchorOf(const Mathematics::WorldPosition& eye);

/// The anchor that a button press holds until the release of that button, so a drag keeps one frame while the
/// eye moves; Button is None when no press holds one.
struct ScenePointerAnchorHold
{
    Mathematics::WorldPosition Anchor{};
    PointerButton Button{};
};

/// The anchor of `event`, the pointer event of a view whose exact eye is `eye`, updating `hold` by the event's
/// button and phase: a press holds the eye's anchor when no other button holds one, and the release event of the
/// held button gets the held anchor and ends the hold. A second press of the held button (its release was lost)
/// takes a new anchor.
Mathematics::WorldPosition HoldPointerAnchor(ScenePointerAnchorHold& hold, const ScenePointerEvent& event,
                                             const Mathematics::WorldPosition& eye);

/// The anchor that `hold` holds, or the anchor of `eye` when no press holds one.
Mathematics::WorldPosition HeldPointerAnchor(const ScenePointerAnchorHold& hold, const Mathematics::WorldPosition& eye);

/// The exact pointer ray through the pixel (`viewX`, `viewY`) of a `viewW` by `viewH` view (y down): from the
/// eye (perspective), or from the eye plus the pixel's offset on the view plane, added in double (orthographic).
/// A view with no area gives the ray along the view direction.
Mathematics::WorldRay MakeScenePointerRay(const ScenePointerCamera& camera, float viewX, float viewY, float viewW,
                                          float viewH);

/// Fills the ray and camera fields of `event` for its view fields: Ray from MakeScenePointerRay, and Anchor,
/// AnchorRay and CameraOffset in the frame of `anchor`, each rounded once.
void PopulateScenePointerEvent(const ScenePointerCamera& camera, const Mathematics::WorldPosition& anchor,
                               ScenePointerEvent& event);

/// The point under the pointer of `event` on the plane that faces the camera `distance` meters in front of the eye,
/// solved on the anchor ray and added to the anchor in double. The ray's origin when the ray is parallel to the plane.
Mathematics::WorldPosition PointerOnViewPlane(const ScenePointerEvent& event, float distance);

/// The pointer ray narrowed to the world origin, for a reader whose own points are 32-bit world values.
/// Its origin rounds by up to half a 32-bit step of the eye's largest axis: 15.6 mm at 300 km.
Mathematics::Ray3D WorldOriginRay(const ScenePointerEvent& event);

/// Projects a world point into Scene View pixels: x right and y down from
/// the view's top-left corner, over a view of `view.viewW` by `view.viewH` pixels.
///
/// The camera is the state `PopulateScenePointerEvent` writes into `view`: the anchor and the eye's offset
/// from it, the right, up and forward basis, and either `TanHalfFovY` (perspective, when positive) or
/// `OrthoHeight` (the orthographic frustum's full vertical extent in meters, when `TanHalfFovY` is zero).
/// The point is read as an offset from `view.Anchor`, rounded once. The pointer fields of `view` are not read.
///
/// Returns false and leaves `outPixel` unchanged when the view has no area,
/// when the orthographic height is not positive, or when the point lies less
/// than 1 cm in front of a perspective camera (behind it included). A point
/// outside the view frustum still projects, to a pixel outside the view.
bool ProjectWorldToView(const ScenePointerEvent& view,
                        const Mathematics::WorldPosition& world,
                        Mathematics::Vector2& outPixel);

} // namespace GameEngine::Editor::SceneTools
