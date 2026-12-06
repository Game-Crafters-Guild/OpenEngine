#pragma once

#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Common/Math.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector4.h"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace GameEngine
{
namespace Rendering
{

// All per-frame camera quantities downstream culling / LOD / debug code
// needs in one struct. Lives alongside CameraData (the GPU-uploaded layout)
// rather than on it because the derivation pulls in Mathematics types we
// don't want every CameraData consumer to drag in.
struct CameraDerivedData
{
    Matrix4x4 ViewMatrix;
    Matrix4x4 ProjMatrix;
    Matrix4x4 ViewProjMatrix;
    Vector3 Forward;
    float NearPlane = 0.0f;
    // The camera's culling range in meters.
    float FarPlane = 0.0f;
    // Vertical screen-space slope of the projection. Unifies perspective
    // and orthographic LOD math:
    //   perspective: ScreenScale = tan(fovY/2)       (size shrinks with distance)
    //   ortho:       ScreenScale = orthoHalfHeight   (size independent of distance)
    // Derived from the projection's m[1][1] entry. 1.0 if the matrix degenerates.
    float ScreenScale = 1.0f;
    // True when ProjMatrix is orthographic (homogeneous-w row == 1).
    bool IsOrthographic = false;
};

// Single source of truth for the camera-math any per-view system needs.
// CPU-side derivations only — does not extract frustum planes (that's
// `Rendering::ExtractFrustumPlanes(viewProj, out)` and lives in
// Common/Frustum.h). Near and the culling range come from `ranges`, never
// from the matrix; the ranges must be positive with the range past near.
CameraDerivedData DeriveCameraData(const CameraData& source, const CameraRanges& ranges);

// Snaps a camera projection to an integer raster grid; the camera transform does not change.
// `uvTransform` receives the compensation for a raster shown at another resolution. Any
// low-resolution orthographic or fixed-angle render pass can use it.
inline CameraData StabilizeCameraToPixelGrid(const CameraData& camera, uint32_t width, uint32_t height,
                                             float focusDistance, Mathematics::Vector4& uvTransform,
                                             uint32_t guardPixels = 1)
{
    // The smallest x or y scale term of the projection that the snap accepts; unitless.
    constexpr float kMinProjectionScale = 1e-6f;
    // A projection whose w term proj[3][3] is below this is a perspective projection; unitless.
    constexpr float kPerspectiveWTolerance = 1e-6f;
    // The nearest focus distance of a perspective snap, in meters.
    constexpr float kMinFocusDistance = 0.01f;
    uvTransform = {1, 1, 0, 0};
    assert(camera.renderOriginSector[3] != 0 && "the camera has no eye: call SetCameraEye");
    if (width == 0 || height == 0) return camera;
    auto result = camera;
    const float scaleX = float(width) / (width + 2 * guardPixels);
    const float scaleY = float(height) / (height + 2 * guardPixels);
    float shiftX = 0, shiftY = 0;
    if (focusDistance > 0 && std::abs(camera.proj[0][0]) > kMinProjectionScale &&
        std::abs(camera.proj[1][1]) > kMinProjectionScale)
    {
        const bool perspective = std::abs(camera.proj[3][3]) < kPerspectiveWTolerance;
        const double focus = perspective ? std::max(kMinFocusDistance, focusDistance) : 1.0;
        const double pixelX = 2.0 * focus / (std::abs(camera.proj[0][0]) * width);
        const double pixelY = 2.0 * focus / (std::abs(camera.proj[1][1]) * height);
        // The grid is anchored to the world origin. The view's world translation is the translation of viewRel,
        // the one the GPU projects with, minus the rotated render origin, in double: exact at any distance.
        const Mathematics::WorldPosition origin = Mathematics::WorldPosition::FromSector(
            Mathematics::Vector3Int{camera.renderOriginSector[0], camera.renderOriginSector[1],
                                    camera.renderOriginSector[2]},
            Mathematics::Vector3{});
        const Mathematics::Matrix4x4& view = camera.viewRel;
        const double x =
            (view[3][0] - (view[0][0] * origin.X + view[1][0] * origin.Y + view[2][0] * origin.Z)) / pixelX;
        const double y =
            (view[3][1] - (view[0][1] * origin.X + view[1][1] * origin.Y + view[2][1] * origin.Z)) / pixelY;
        shiftX = static_cast<float>(2.0 * (std::round(x) - x) / width);
        shiftY = static_cast<float>(2.0 * (std::round(y) - y) / height);
    }
    for (int column = 0; column < 4; ++column)
    {
        result.proj[column][0] = scaleX * (camera.proj[column][0] + shiftX * camera.proj[column][3]);
        result.proj[column][1] = scaleY * (camera.proj[column][1] + shiftY * camera.proj[column][3]);
    }
    result.viewProj = result.proj * result.view;
    uvTransform = {scaleX, scaleY, 0.5f * shiftX * scaleX, -0.5f * shiftY * scaleY};
    return result;
}

} // namespace Rendering
} // namespace GameEngine
