#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <cstdint>
#include <optional>

namespace GameEngine::Engine::Renderer
{

/// Texels along one side of the volumetric clouds' shadow map.
inline constexpr uint32_t kCloudShadowMapSide = 512;

/// Where the clouds' shadow map lies in the world. The map is indexed by the point where a sun ray meets the floor of
/// the cloud layer: a receiver finds its texel by the ray through it, at any height under the layer.
struct CloudShadowProjection
{
    /// The map's center on the layer's floor (Y = the floor), on a lattice of whole texels of the world: the texels do
    /// not slide over the ground as the eye or the sun moves.
    Mathematics::WorldPosition Center;
    /// Horizontal meters of the sun ray per meter of height.
    float ShearX = 0.0f;
    float ShearZ = 0.0f;
    /// Meters along the sun ray per meter of height.
    float PathPerHeight = 1.0f;
    /// Meters the map covers along one axis.
    float Span = 0.0f;
};

/// The projection for an eye: the map reaches `distance` meters from the point where the sun ray through the eye meets
/// the layer's floor (from the point under the eye, for an eye above the floor). Empty where the sun is too low to cast
/// the clouds' shadow (CloudShadowSunStrength is 0) or an input is not a finite number.
std::optional<CloudShadowProjection> ComputeCloudShadowProjection(const Mathematics::WorldPosition& eye,
                                                                  const Mathematics::Vector3& towardSun,
                                                                  double layerFloor, float distance);

/// 0 to 1: how much of their shadow the clouds cast for the sun's height. Full over most of the day; it fades out as the
/// sun comes near the horizon, where its rays cross the layer far outside the map.
float CloudShadowSunStrength(const Mathematics::Vector3& towardSun);

/// Steps of the march through the layer, for the length of the sun ray in it.
int CloudShadowSteps(float layerThickness, float pathPerHeight);

/// A view's cloud shadow map as the shading passes reach it. VolumetricCloudsShadowNode publishes it per view and frame
/// to ShadowMapRenderFeature, which writes it into ShadowData for GE_SampleShadow.
struct CloudShadowMap
{
    CloudShadowProjection Projection;
    /// The map: R16F, kCloudShadowMapSide square, the share of the sun's light that passes through the layer. As
    /// imported into the publishing frame's render graph (valid in that frame only), and its physical texture.
    Rendering::RenderGraph::RGTexture Map{};
    Rendering::TextureHandle Texture{};
    float LayerThickness = 0.0f;
    /// The authored strength times CloudShadowSunStrength.
    float Strength = 0.0f;
};

} // namespace GameEngine::Engine::Renderer
