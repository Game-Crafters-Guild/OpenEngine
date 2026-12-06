#pragma once

#include <cstdint>
#include "Mathematics/Ray.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"

namespace GameEngine {
namespace Editor {
namespace SceneTools {

enum class PointerButton : std::uint8_t
{
    None,
    Left,
    Right,
    Middle
};

enum class PointerPhase : std::uint8_t
{
    Down,
    Up,
    Move
};

// Editor-side alias for the shared engine ray type so call sites remain
// descriptive in the tools/gizmos context while reusing a generic 3D ray.
using GizmoRay = ::GameEngine::Mathematics::Ray3D;

struct ScenePointerEvent
{
    float         viewX = 0.0f;
    float         viewY = 0.0f;
    float         viewW = 0.0f;
    float         viewH = 0.0f;
    PointerButton button = PointerButton::None;
    PointerPhase  phase  = PointerPhase::Move;

    bool alt   = false;
    bool ctrl  = false;
    bool shift = false;
    // Raw key poll (not a modifier bit): true while the ` / Grave key is held.
    bool grave = false;
    // Raw key poll: true while S is held (rotate gizmo: snap to 45° increments).
    bool rotateSnap45 = false;

    // The origin of the eye's render-origin sector, held from a button press to its release. Every 32-bit
    // field below is an offset from it. In sector (0,0,0) it is the world origin.
    Mathematics::WorldPosition Anchor;
    // The pointer ray with its exact origin: the eye (perspective) or the eye plus the orthographic offset.
    Mathematics::WorldRay Ray;
    // Ray with its origin as a 32-bit offset from Anchor. A tool reads its points against Anchor too.
    GizmoRay AnchorRay;

    // The camera, written by SceneTools::PopulateScenePointerEvent (SceneViewProjection.h). CameraOffset is the
    // eye as an offset from Anchor. Project a world point to view pixels through SceneTools::ProjectWorldToView.
    Mathematics::Vector3 CameraOffset{0.0f, 0.0f, 0.0f};
    Mathematics::Vector3 CameraRight{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 CameraUp{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 CameraForward{0.0f, 0.0f, 1.0f};
    // Perspective: tan(vertical FOV / 2), OrthoHeight == 0.
    // Orthographic: full vertical extent in world units, TanHalfFovY == 0.
    float TanHalfFovY = 0.0f;
    float OrthoHeight = 0.0f;
    bool IsEditor2D = false;
};

struct SceneKeyEvent
{
    std::uint32_t keyCode = 0;
    bool          pressed = false;

    bool alt   = false;
    bool ctrl  = false;
    bool shift = false;
};

void PopulateScenePointerMods(ScenePointerEvent& ev, std::uint32_t mods);

} // namespace SceneTools
} // namespace Editor
} // namespace GameEngine
