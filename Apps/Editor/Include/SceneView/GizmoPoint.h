#pragma once

#include "Mathematics/Vector3.h"

namespace GameEngine::Editor::SceneTools
{

class GizmoFrame;
class GizmoLineBatch;
class GizmoRenderContext;

/// A point in the frame that the Scene View gizmo pass draws in: meters from the origin of the view's
/// render-origin sector, the frame of `CameraData::viewProjRel`. Only `GizmoRenderContext::ToDrawFrame` makes one,
/// from an exact world position, so a 32-bit world point does not convert to it. A point is valid only for the
/// context that made it: do not keep one across frames or views, because the render origin can change between them.
/// Offsets add in 32 bits in the order the emitter writes them. In sector (0,0,0) a point therefore has the bits
/// of the same arithmetic on the 32-bit world point.
class GizmoPoint
{
public:
    /// The offset from the render origin in meters: the vertex value that the overlay pass draws.
    const Mathematics::Vector3& FromRenderOrigin() const { return m_FromRenderOrigin; }

    /// The point moved by `offset`, added in 32 bits.
    friend GizmoPoint operator+(const GizmoPoint& point, const Mathematics::Vector3& offset)
    {
        return GizmoPoint(point.m_FromRenderOrigin + offset);
    }

    /// The point moved by `-offset`, subtracted in 32 bits.
    friend GizmoPoint operator-(const GizmoPoint& point, const Mathematics::Vector3& offset)
    {
        return GizmoPoint(point.m_FromRenderOrigin - offset);
    }

    /// The offset from `b` to `a`.
    friend Mathematics::Vector3 operator-(const GizmoPoint& a, const GizmoPoint& b)
    {
        return a.m_FromRenderOrigin - b.m_FromRenderOrigin;
    }

    /// The point halfway between `a` and `b`: (a + b) * 0.5 in 32 bits.
    static GizmoPoint Midpoint(const GizmoPoint& a, const GizmoPoint& b)
    {
        return GizmoPoint((a.m_FromRenderOrigin + b.m_FromRenderOrigin) * 0.5f);
    }

private:
    friend class GizmoFrame;
    friend class GizmoLineBatch;
    friend class GizmoRenderContext;

    GizmoPoint() = default;
    explicit GizmoPoint(const Mathematics::Vector3& fromRenderOrigin)
        : m_FromRenderOrigin(fromRenderOrigin)
    {
    }

    Mathematics::Vector3 m_FromRenderOrigin;
};

} // namespace GameEngine::Editor::SceneTools
