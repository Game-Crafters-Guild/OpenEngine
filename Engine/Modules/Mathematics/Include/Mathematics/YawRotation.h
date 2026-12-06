#pragma once

#include "Mathematics/Angle.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector2.h"

namespace GameEngine::Mathematics
{

/// A turn about +Y by an entity's yaw, in the XZ plane. A positive yaw sends +Z toward +X, as the
/// engine's Transform does (left-handed, +Y up). It maps XZ offsets between the turned frame and the
/// world. A Vector2 here holds X in `x` and Z in `y`. The default is no turn.
class YawRotation
{
public:
    YawRotation() = default;

    /// The turn by `yaw`, with the same sine and cosine bits on every platform (Math::SinCos).
    static YawRotation FromRadians(Radians yaw)
    {
        const Math::SinAndCos sinCos = Math::SinCos(yaw);
        return YawRotation(sinCos.Sin, sinCos.Cos);
    }

    /// The world XZ offset of the point at (x, z) in the turned frame.
    Vector2 ToWorld(float x, float z) const { return {m_Cos * x + m_Sin * z, m_Cos * z - m_Sin * x}; }

    /// The turned frame's XZ of the world offset (dx, dz). The inverse of ToWorld.
    Vector2 ToLocal(float dx, float dz) const { return {m_Cos * dx - m_Sin * dz, m_Sin * dx + m_Cos * dz}; }

private:
    YawRotation(float sin, float cos) : m_Sin(sin), m_Cos(cos) {}

    float m_Sin = 0.0f;
    float m_Cos = 1.0f;
};

} // namespace GameEngine::Mathematics
