#pragma once

// Screen-coverage floor math. The scatter's size cull reads CoverageFloorNdc of the Small Object
// Cull setting (ViewLodPolicy::SetSizeCullPx), on camera slices only and with no hysteresis.
// kMinPropCoveragePx and the hysteresis rule serve only the GE_PROP_CENSUS count and the tests.

#include <algorithm>
#include <cstdint>

namespace GameEngine
{
namespace Rendering
{

// Candidate projected-DIAMETER floor in pixels, denominated against
// kCoverageFloorReferenceHeightPx. Deliberately sub-2px so a cull at this
// floor would be visually imperceptible. The GE_PROP_CENSUS histogram reports
// the share of visible instances below this floor (and below its admit band).
inline constexpr float kMinPropCoveragePx = 1.5f;

// Reference viewport height the pixel floor is denominated against. The floor is
// applied as a resolution-INDEPENDENT fraction of screen height
// (floorPx / kCoverageFloorReferenceHeightPx), matching how the LOD coverage
// thresholds are already resolution-independent. At this native height the
// floor equals floorPx device pixels of projected diameter; at higher
// resolutions it culls the same screen FRACTION (a few more device pixels,
// still sub-perceptual).
inline constexpr float kCoverageFloorReferenceHeightPx = 1080.0f;

// Hysteresis band as a fraction of the base floor. A prop culled by the floor
// must grow past floor*(1+kCoverageFloorHysteresis) to be re-admitted, so a
// camera drifting across the boundary sees no per-frame pop.
inline constexpr float kCoverageFloorHysteresis = 0.6f;

// A projected-DIAMETER pixel floor as an NDC coverage (radius) floor: floorPx / viewportHeightPx. The census
// passes kCoverageFloorReferenceHeightPx; the size cull passes the view's world viewport height.
// Returns 0 (disabled) for a floor of 0 or less or a height of 1 px or less.
inline float CoverageFloorNdc(float floorPx, float viewportHeightPx)
{
    if (floorPx <= 0.0f || viewportHeightPx <= 1.0f)
        return 0.0f;
    return floorPx / viewportHeightPx;
}

// The re-admit threshold: a floor-culled instance stays culled until its
// coverage reaches this. Only the census and the tests read it; no shader does.
inline float CoverageFloorAdmitNdc(float floorNdc, float hysteresis)
{
    return floorNdc * (1.0f + std::max(hysteresis, 0.0f));
}

// True when the instance is culled this frame. `coverageNdc` is Rendering::LodProjection::Coverage with no bias;
// `wasCulled` is its state of the previous frame. A drawn instance culls below floorNdc; a culled one stays culled
// until it reaches CoverageFloorAdmitNdc. floorNdc <= 0 never culls. The scatter's size cull scales the coverage by
// the LOD bias, keeps no per-instance state and does not apply this rule.
inline bool CoverageFloorCulls(float coverageNdc, float floorNdc, float hysteresis,
                               bool wasCulled)
{
    if (floorNdc <= 0.0f)
        return false;
    const float effectiveFloor =
        wasCulled ? CoverageFloorAdmitNdc(floorNdc, hysteresis) : floorNdc;
    return coverageNdc < effectiveFloor;
}

} // namespace Rendering
} // namespace GameEngine
