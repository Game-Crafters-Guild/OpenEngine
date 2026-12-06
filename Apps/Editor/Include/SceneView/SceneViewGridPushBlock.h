#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector4.h"
#include "Types/Types.h"

#include <cstddef>

namespace GameEngine::Mathematics
{
struct WorldPosition;
}

namespace GameEngine::Rendering
{
struct CameraData;
}

namespace GameEngine
{

/// The push block of the 3D Scene View grid on the plane y = 0 (`infinite_grid.frag`). Positions are relative to
/// the view's render origin, the origin of the eye's sector, so the shader unprojects with small fp32 values.
struct SceneViewGridPushBlock
{
    /// The inverse of the view-projection relative to the render origin.
    Mathematics::Matrix4x4 InverseViewProjection;
    /// xyz: the eye relative to the render origin. w: the height of the plane y = 0 relative to the render origin.
    Mathematics::Vector4 Eye;
    /// rgb: the color of the lines that are not an axis.
    Mathematics::Vector4 LineColor;
    float32 Opacity = 0.0f;
    float32 FadeStart = 0.0f;
    float32 FadeEnd = 0.0f;
    float32 Padding = 0.0f;
    /// xy: the render origin's x and z modulo the 10 m cell. zw: the render origin's x and z, exact in fp32 (a
    /// multiple of the sector size), for the axis lines.
    Mathematics::Vector4 Origin;
};

/// The push block of the 2D Scene View grid on the plane z = 0 (`infinite_grid_2d.frag`). Positions are relative to
/// the view's render origin.
struct SceneViewGrid2DPushBlock
{
    /// The inverse of the view-projection relative to the render origin.
    Mathematics::Matrix4x4 InverseViewProjection;
    /// xyz: the eye relative to the render origin; the 2D shader does not read it. w: the height of the plane
    /// z = 0 relative to the render origin.
    Mathematics::Vector4 Eye;
    /// rgb: the color of the lines that are not an axis.
    Mathematics::Vector4 LineColor;
    float32 Opacity = 0.0f;
    /// The visible height of the orthographic view, in meters.
    float32 OrthoHeight = 0.0f;
    /// The height of the viewport, in pixels.
    float32 ViewportHeight = 0.0f;
    float32 Padding = 0.0f;
    /// xy: the render origin's x and y modulo 10^(k+3), with k the decade of the grid's cell that the CPU
    /// computes from the zoom. zw: the render origin's x and y, exact in fp32, for the axis lines.
    Mathematics::Vector4 Origin;
};

// One pipeline layout serves both grids, so both blocks have one size. 128 bytes is the engine's push constant
// limit and the Vulkan minimum: the blocks keep no headroom.
static_assert(sizeof(SceneViewGridPushBlock) == 128);
static_assert(sizeof(SceneViewGrid2DPushBlock) == sizeof(SceneViewGridPushBlock));
static_assert(offsetof(SceneViewGridPushBlock, Eye) == 64 && offsetof(SceneViewGridPushBlock, LineColor) == 80 &&
              offsetof(SceneViewGridPushBlock, Opacity) == 96 && offsetof(SceneViewGridPushBlock, Origin) == 112);
static_assert(offsetof(SceneViewGrid2DPushBlock, OrthoHeight) == 100 &&
              offsetof(SceneViewGrid2DPushBlock, Origin) == 112);

/// The 3D grid's push block for a view.
/// @param camera The view's camera block, filled by `SetCameraEye`.
/// @param eye The exact eye of the view.
/// @param opacity The grid opacity setting; the alpha of `argbColor` multiplies it.
/// @param argbColor The color of the lines that are not an axis, packed ARGB.
SceneViewGridPushBlock MakeSceneViewGridPushBlock(const Rendering::CameraData& camera,
                                                  const Mathematics::WorldPosition& eye, float32 opacity,
                                                  uint32 argbColor);

/// The 2D grid's push block for a view.
/// @param orthoHeight The visible height of the orthographic view, in meters.
/// @param viewportHeight The height of the viewport, in pixels.
SceneViewGrid2DPushBlock MakeSceneViewGrid2DPushBlock(const Rendering::CameraData& camera,
                                                      const Mathematics::WorldPosition& eye, float32 orthoHeight,
                                                      float32 viewportHeight, float32 opacity, uint32 argbColor);

} // namespace GameEngine
