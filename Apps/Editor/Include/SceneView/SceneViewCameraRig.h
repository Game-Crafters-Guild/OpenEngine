#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"

#include <cmath>

// Double math for the Scene View camera rig: positions are world positions and directions are Vector3F64.
// A far position plus a small offset stays in double and rounds to fp32 once, at the hand-off to rendering.
// A fp32 MakeLookAtLH(eye, eye + look) steps the view direction with the size of eye.
//
// Conventions match SceneViewController: left-handed, +Y world up, yaw/pitch
// in degrees with yaw 90 => +Z forward; view matrix layout is identical to
// Mathematics::MakeLookAtLH (glm::lookAtLH, column-major).
namespace GameEngine::Editor::CameraRig
{

inline constexpr double kDegToRad = 0.017453292519943295769; // pi / 180

// Orthographic wheel levels: whole rendered pixels per world unit when
// magnifying, reciprocal whole-number reductions when zoomed farther out.
inline double StepOrthographicPixelZoom(double height, double rasterHeight, int direction)
{
    if (!(height > 0) || !(rasterHeight > 0) || direction == 0 ||
        !std::isfinite(height) || !std::isfinite(rasterHeight)) return height;
    const double scale = rasterHeight / height;
    constexpr double epsilon = 1e-5;
    double next;
    if (direction > 0)
        next = scale < 1 - epsilon ? 1.0 / std::fmax(1.0, std::ceil(1.0 / scale - epsilon) - 1.0)
                                   : std::floor(scale + epsilon) + 1.0;
    else
        next = scale > 1 + epsilon ? std::fmax(1.0, std::ceil(scale - epsilon) - 1.0)
                                   : 1.0 / (std::floor(1.0 / scale + epsilon) + 1.0);
    return rasterHeight / next;
}

// Unit look direction for yaw/pitch (degrees).
inline Mathematics::Vector3F64 LookDirection(double yawDeg, double pitchDeg)
{
    const double yaw = yawDeg * kDegToRad;
    const double pit = pitchDeg * kDegToRad;
    const double cp = std::cos(pit);
    const Mathematics::Vector3F64 f{cp * std::cos(yaw), std::sin(pit), cp * std::sin(yaw)};
    const double len = f.Length();
    return len > 0.0 ? f / len : f;
}

// Camera position on the orbit sphere: pivot - look * distance.
inline Mathematics::WorldPosition OrbitCameraPosition(const Mathematics::WorldPosition& pivot, double yawDeg,
                                                      double pitchDeg, double distance)
{
    return pivot + LookDirection(yawDeg, pitchDeg) * -distance;
}

// Pivot ahead of the camera: camera + look * distance.
inline Mathematics::WorldPosition OrbitPivotFromCamera(const Mathematics::WorldPosition& camPos, double yawDeg,
                                                       double pitchDeg, double distance)
{
    return camPos + LookDirection(yawDeg, pitchDeg) * distance;
}

// Pan basis used by camera drag-pan: right is the horizontal (XZ) vector
// perpendicular to the look direction, up completes it via cross(right, look).
// Mirrors the historical fp32 pan basis exactly (including the straight-down
// fallback) so pan feel is unchanged.
inline void PanBasis(double yawDeg, double pitchDeg, Mathematics::Vector3F64& outRight,
                     Mathematics::Vector3F64& outUp)
{
    const Mathematics::Vector3F64 look = LookDirection(yawDeg, pitchDeg);

    double flatX = look.X;
    double flatZ = look.Z;
    const double lenFlatSq = flatX * flatX + flatZ * flatZ;
    if (lenFlatSq > 1e-12)
    {
        const double invLen = 1.0 / std::sqrt(lenFlatSq);
        flatX *= invLen;
        flatZ *= invLen;
    }
    else
    {
        flatX = 0.0;
        flatZ = 1.0;
    }
    outRight = Mathematics::Vector3F64{flatZ, 0.0, -flatX};

    // up = cross(right, look), normalized.
    const Mathematics::Vector3F64 up = Mathematics::Vector3F64::Cross(outRight, look);
    const double upLen = up.Length();
    outUp = upLen > 0.0 ? up / upLen : up;
}

// LH view matrix with the layout of Mathematics::MakeLookAtLH(eye, eye + look, worldUp).
// The look direction comes exactly from yaw and pitch, and all products are in double.
// Each element is rounded to fp32 once, so the basis does not step with the magnitude of eye.
inline Mathematics::Matrix4x4 BuildViewMatrixLH(const Mathematics::WorldPosition& eye, double yawDeg, double pitchDeg)
{
    const Mathematics::Vector3F64 f = LookDirection(yawDeg, pitchDeg);

    // s = normalize(cross(worldUp, f)) with worldUp = (0,1,0) => (f.Z, 0, -f.X).
    double sX = f.Z;
    double sZ = -f.X;
    const double sLen = std::sqrt(sX * sX + sZ * sZ);
    if (sLen > 1e-12)
    {
        sX /= sLen;
        sZ /= sLen;
    }
    else
    {
        // Looking straight up/down (pitch is clamped before reaching here, but
        // stay finite): pick +X as the side vector.
        sX = 1.0;
        sZ = 0.0;
    }

    // u = cross(f, s), s.Y == 0.
    const double uX = f.Y * sZ;
    const double uY = f.Z * sX - f.X * sZ;
    const double uZ = -f.Y * sX;

    Mathematics::Matrix4x4 view;
    float* out = view.Data();
    out[0] = static_cast<float>(sX);
    out[1] = static_cast<float>(uX);
    out[2] = static_cast<float>(f.X);
    out[3] = 0.0f;
    out[4] = 0.0f; // s.Y
    out[5] = static_cast<float>(uY);
    out[6] = static_cast<float>(f.Y);
    out[7] = 0.0f;
    out[8] = static_cast<float>(sZ);
    out[9] = static_cast<float>(uZ);
    out[10] = static_cast<float>(f.Z);
    out[11] = 0.0f;
    out[12] = static_cast<float>(-(sX * eye.X + sZ * eye.Z));
    out[13] = static_cast<float>(-(uX * eye.X + uY * eye.Y + uZ * eye.Z));
    out[14] = static_cast<float>(-(f.X * eye.X + f.Y * eye.Y + f.Z * eye.Z));
    out[15] = 1.0f;
    return view;
}

} // namespace GameEngine::Editor::CameraRig
