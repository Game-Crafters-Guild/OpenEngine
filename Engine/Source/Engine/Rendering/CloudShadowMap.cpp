#include "Engine/Rendering/CloudShadowMap.h"

#include "Mathematics/Interpolation.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Engine::Renderer
{
namespace
{
// Sines of the sun's height between which the shadow fades in: 3 and 12 degrees.
constexpr float kNoShadowSunSine = 0.05f;
constexpr float kFullShadowSunSine = 0.2f;

// A step of the march is about this long. The bounds keep the layers of a low sun's long ray affordable and give a thin
// layer enough samples over its height.
constexpr float kMarchStepMeters = 150.0f;
constexpr int kMinMarchSteps = 12;
constexpr int kMaxMarchSteps = 40;

double SnapToLattice(double meters, double cell)
{
    return std::round(meters / cell) * cell;
}
} // namespace

float CloudShadowSunStrength(const Mathematics::Vector3& towardSun)
{
    const float length = towardSun.Length();
    if (!(length > 0.0f))
        return 0.0f;
    return Math::SmoothStep(kNoShadowSunSine, kFullShadowSunSine, towardSun.y / length);
}

std::optional<CloudShadowProjection> ComputeCloudShadowProjection(const Mathematics::WorldPosition& eye,
                                                                  const Mathematics::Vector3& towardSun,
                                                                  double layerFloor, float distance)
{
    if (!(CloudShadowSunStrength(towardSun) > 0.0f) || !(distance > 0.0f) || !std::isfinite(distance) ||
        !std::isfinite(layerFloor) || !std::isfinite(eye.X) || !std::isfinite(eye.Y) || !std::isfinite(eye.Z))
        return std::nullopt;

    CloudShadowProjection projection;
    projection.ShearX = towardSun.x / towardSun.y;
    projection.ShearZ = towardSun.z / towardSun.y;
    projection.PathPerHeight = towardSun.Length() / towardSun.y;
    projection.Span = 2.0f * distance;

    const double texel = static_cast<double>(projection.Span) / kCloudShadowMapSide;
    const double toFloor = std::max(layerFloor - eye.Y, 0.0);
    projection.Center = Mathematics::WorldPosition{SnapToLattice(eye.X + projection.ShearX * toFloor, texel), layerFloor,
                                                   SnapToLattice(eye.Z + projection.ShearZ * toFloor, texel)};
    return projection;
}

int CloudShadowSteps(float layerThickness, float pathPerHeight)
{
    const float steps = std::ceil(layerThickness * pathPerHeight / kMarchStepMeters);
    return static_cast<int>(std::clamp(steps, static_cast<float>(kMinMarchSteps), static_cast<float>(kMaxMarchSteps)));
}

} // namespace GameEngine::Engine::Renderer
