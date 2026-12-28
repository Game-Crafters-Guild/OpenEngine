#pragma once

#include "Mathematics/Vector3.h"

#include <cstddef>
#include <cstdint>

namespace GameEngine::Editor::SceneTools
{

/// A gizmo line wider than one pixel, with the layout that gizmo_thick_line.vert reads. The vertex stage makes the
/// quad that faces the camera, so the line does not depend on the view. `DrawThickLine` and `AppendThickLine` fill one.
struct GizmoThickLine
{
    Mathematics::Vector3 From; // meters from the render origin
    float HalfWidth = 0.0f;    // meters, before the distance scale
    Mathematics::Vector3 To;
    float DistancePower = 0.0f; // the half width grows with the view distance to this power: 0, 0.5 or 1
};
static_assert(sizeof(GizmoThickLine) == 32 && offsetof(GizmoThickLine, To) == 16,
              "GizmoThickLine must match the instance of gizmo_thick_line.vert");

/// The solids that gizmo_marker.vert generates.
enum class GizmoMarkerShape : std::uint8_t
{
    Cube = 0,
    Sphere = 1
};

/// One solid cube or sphere on the world axes, with the layout that gizmo_marker.vert reads.
struct GizmoMarker
{
    Mathematics::Vector3 Center; // meters from the render origin
    float HalfExtent = 0.0f;     // the cube's half extent or the sphere's radius, in meters
};
static_assert(sizeof(GizmoMarker) == 16, "GizmoMarker must match the instance of gizmo_marker.vert");

} // namespace GameEngine::Editor::SceneTools
