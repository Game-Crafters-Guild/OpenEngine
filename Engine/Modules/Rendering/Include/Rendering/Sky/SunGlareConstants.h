#pragma once

// The sun glare's sampling constants (Shaders/Includes/sun_glare_constants.glsl, which sun_glare.glsl includes too),
// so that C++ and the shader read one definition.
#include "../../../Shaders/Includes/sun_glare_constants.glsl"

namespace GameEngine::Rendering
{

/// How far to the side of the eye (world units) the glare's cascade term reads: the last bin's column, at twice the
/// bin's near edge along the beam, for a disc of the probe radius around a sun of `sunAngularRadiusRad` radians.
constexpr float SunGlareColumnReachWorld(float sunAngularRadiusRad)
{
    double nearEdge = GE_SUN_GLARE_CASCADE_FIRST_EDGE;
    for (int bin = 1; bin < GE_SUN_GLARE_CASCADE_BINS - 1; ++bin)
        nearEdge *= GE_SUN_GLARE_CASCADE_BIN_RATIO;
    return static_cast<float>(2.0 * nearEdge * GE_SUN_GLARE_PROBE_RADIUS_IN_SUN_RADII * sunAngularRadiusRad);
}

} // namespace GameEngine::Rendering
