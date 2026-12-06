#include "SceneView/SceneViewGridPushBlock.h"

#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"

#include <cmath>

namespace GameEngine
{

namespace
{

// The 3D grid fades out between these distances from the eye, in meters.
constexpr float32 kGridFadeStart = 80.0f;
constexpr float32 kGridFadeEnd = 200.0f;

// The 3D grid's cells are 1 m and 10 m, so a world coordinate modulo 10 m draws the same lines.
constexpr float64 kGridCoarseCell = 10.0;

// infinite_grid_2d.frag: the fine cell is the 1-2-5 snap of the visible height over this many lines.
constexpr float64 kGrid2DTargetLines = 40.0;
// The 2D modulus is 10^(k+3) for the CPU's decade k. Each cell that the shader can choose for the decades k - 1 to
// k + 1 (up to 100 times the decade) divides it; the margin of one decade covers a CPU and a GPU logarithm that
// differ at a decade edge.
constexpr float64 kGrid2DModulusDecades = 3.0;

constexpr float32 kChannelMax = 255.0f;

float32 UnpackChannel(uint32 argbColor, uint32 shift)
{
    return static_cast<float32>((argbColor >> shift) & 0xFFu) / kChannelMax;
}

// `value` modulo `modulus`, in [0, modulus), in double. Exact for a multiple of the sector size and an integer
// modulus; 0 gives 0.
float64 PositiveModulo(float64 value, float64 modulus)
{
    return value - std::floor(value / modulus) * modulus;
}

// The modulus of the 2D grid's coordinate for a visible height: 10^(k+3), with k the decade of the shader's cell.
float64 Grid2DModulus(float32 orthoHeight)
{
    const float64 rawSpacing = static_cast<float64>(orthoHeight) / kGrid2DTargetLines;
    const float64 decade = rawSpacing > 0.0 ? std::floor(std::log10(rawSpacing)) : 0.0;
    return std::pow(10.0, decade + kGrid2DModulusDecades);
}

// The render origin of the camera block, the origin of the eye's sector.
Mathematics::WorldPosition RenderOrigin(const Rendering::CameraData& camera)
{
    return Mathematics::WorldPosition::FromSector(Engine::Renderer::CameraRenderOriginSector(camera),
                                                  Mathematics::Vector3{});
}

// The fields both blocks share: the relative inverse view-projection, the eye relative to the render origin and the
// line color. The alpha of the packed color multiplies the opacity setting.
template <class Block>
void FillCommon(Block& block, const Rendering::CameraData& camera, const Mathematics::WorldPosition& eye,
                float32 opacity, uint32 argbColor)
{
    block.InverseViewProjection = Mathematics::Inverse(camera.viewProjRel);
    const Mathematics::Vector3 eyeFromOrigin = Engine::Renderer::ViewRelativePoint(camera, eye);
    block.Eye = Mathematics::Vector4(eyeFromOrigin.x, eyeFromOrigin.y, eyeFromOrigin.z, 0.0f);
    block.LineColor =
        Mathematics::Vector4(UnpackChannel(argbColor, 16u), UnpackChannel(argbColor, 8u), UnpackChannel(argbColor, 0u), 1.0f);
    block.Opacity = opacity * UnpackChannel(argbColor, 24u);
}

} // namespace

SceneViewGridPushBlock MakeSceneViewGridPushBlock(const Rendering::CameraData& camera,
                                                  const Mathematics::WorldPosition& eye, float32 opacity,
                                                  uint32 argbColor)
{
    SceneViewGridPushBlock block{};
    FillCommon(block, camera, eye, opacity, argbColor);
    block.FadeStart = kGridFadeStart;
    block.FadeEnd = kGridFadeEnd;

    // The plane y = 0 and the coordinates on its axes x and z, relative to the render origin.
    const Mathematics::WorldPosition origin = RenderOrigin(camera);
    block.Eye.w = static_cast<float32>(0.0 - origin.Y);
    block.Origin = Mathematics::Vector4(static_cast<float32>(PositiveModulo(origin.X, kGridCoarseCell)),
                                        static_cast<float32>(PositiveModulo(origin.Z, kGridCoarseCell)),
                                        static_cast<float32>(origin.X), static_cast<float32>(origin.Z));
    return block;
}

SceneViewGrid2DPushBlock MakeSceneViewGrid2DPushBlock(const Rendering::CameraData& camera,
                                                      const Mathematics::WorldPosition& eye, float32 orthoHeight,
                                                      float32 viewportHeight, float32 opacity, uint32 argbColor)
{
    SceneViewGrid2DPushBlock block{};
    FillCommon(block, camera, eye, opacity, argbColor);
    block.OrthoHeight = orthoHeight;
    block.ViewportHeight = viewportHeight;

    // The plane z = 0 and the coordinates on its axes x and y, relative to the render origin.
    const Mathematics::WorldPosition origin = RenderOrigin(camera);
    const float64 modulus = Grid2DModulus(orthoHeight);
    block.Eye.w = static_cast<float32>(0.0 - origin.Z);
    block.Origin = Mathematics::Vector4(static_cast<float32>(PositiveModulo(origin.X, modulus)),
                                        static_cast<float32>(PositiveModulo(origin.Y, modulus)),
                                        static_cast<float32>(origin.X), static_cast<float32>(origin.Y));
    return block;
}

} // namespace GameEngine
