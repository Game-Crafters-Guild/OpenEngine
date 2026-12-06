#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "SceneView/GizmoPoint.h"

namespace GameEngine::Editor::SceneTools
{

class GizmoRenderContext;

/// A model matrix into the frame that the Scene View gizmo pass draws in: a matrix relative to an exact world
/// position, with that position narrowed into its translation. Only `GizmoRenderContext::ToDrawFrame` makes one.
class GizmoFrame
{
public:
    /// The local point in the drawn frame. It has the bits of `Matrix4x4::TransformPoint` with the narrowed
    /// translation, so in sector (0,0,0) it equals the 32-bit world matrix's `TransformPoint`.
    GizmoPoint TransformPoint(const Mathematics::Vector3& local) const
    {
        return GizmoPoint(m_ToDrawFrame.TransformPoint(local));
    }

    /// This frame followed by the local matrix `local`: the product in 32 bits, as `Matrix4x4::operator*`.
    GizmoFrame Compose(const Mathematics::Matrix4x4& local) const { return GizmoFrame(m_ToDrawFrame * local); }

private:
    friend class GizmoRenderContext;

    explicit GizmoFrame(const Mathematics::Matrix4x4& toDrawFrame)
        : m_ToDrawFrame(toDrawFrame)
    {
    }

    Mathematics::Matrix4x4 m_ToDrawFrame;
};

} // namespace GameEngine::Editor::SceneTools
