#pragma once

// HLOD runtime switch decision (design v0.2 §5.2). Pure functions the
// HLODSelectSystem uses to decide, once per frame per cluster, whether a
// cluster shows its members or its merged proxy. Kept free of ECS/GPU so the
// screen-coverage math (which MUST agree with the GPU per-instance LOD pick in
// draw_command_scatter.comp's ge_SelectLOD, so the CPU cluster switch and the
// GPU mesh LOD are commensurate at the boundary) and the hysteresis state
// machine are unit-tested directly.

#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/LodProjection.h"
#include "Types/Types.h"

#include <cstdint>

namespace GameEngine {
namespace Hlod {

// Main-view LOD inputs, as ViewLodPolicy::CameraSlice fills them. Projection is
// ViewLodPolicy::Projection of the camera; a ScaleY <= 0 (no camera, 2D editor view) keeps the
// cluster on its members, as ge_SelectLOD keeps LOD0. Eye is the exact eye the view draws
// from (CameraEye).
struct ViewLod {
    Mathematics::WorldPosition Eye;
    Rendering::LodProjection Projection;
    float LodBiasGlobal = 0.0f;
};

// Per-volume switch thresholds resolved from HLODVolume (SwitchCoverage +
// SwitchHysteresis). EnterCoverage is the proxy-engage threshold; ExitCoverage
// (>= EnterCoverage) is the proxy-disengage threshold — the hysteresis band.
struct SwitchConfig {
    float EnterCoverage = 0.08f;
    float ExitCoverage = 0.10f;
};

// Build a SwitchConfig from the volume's coverage + hysteresis fraction.
SwitchConfig MakeSwitchConfig(float switchCoverage, float switchHysteresis);

// Screen-space coverage of a cluster bounding sphere for the given view — the
// ge_SelectLOD metric, Rendering::LodProjection::Coverage, scaled by
// exp2(lodBiasGlobal). The distance subtracts the exact center from the exact eye
// in double and rounds once. Returns a large value (kAlwaysMembersCoverage) when
// LOD is disabled (Projection.ScaleY <= 0) so the caller keeps members.
float ClusterCoverage(const ViewLod& view, const Mathematics::WorldPosition& sphereCenter, float sphereRadius);

// Coverage returned when LOD is disabled — above any EnterCoverage, so the
// cluster stays on members.
inline constexpr float kAlwaysMembersCoverage = 1.0e9f;

// Hysteresis update: given the previous proxy-active state and this frame's
// coverage, return the new state. Far (coverage below Enter) -> proxy; near
// (coverage above Exit) -> members; in the band -> unchanged.
bool UpdateProxyActive(bool wasProxyActive, float coverage, const SwitchConfig& config);

} // namespace Hlod
} // namespace GameEngine
