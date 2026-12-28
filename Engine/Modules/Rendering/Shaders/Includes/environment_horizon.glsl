// The environment read of a reflection ray near a surface's horizon plane (SurfaceOutput.environmentHorizonUp):
// the read of a ray under the plane is mirrored above it, and the read near the plane stays clear of the ground
// that the prefiltered cube's lobe holds under the horizon.

#ifndef GE_ENVIRONMENT_HORIZON_GLSL
#define GE_ENVIRONMENT_HORIZON_GLSL

// The largest half-width the join below takes: its span (twice the half-width) then ends at the zenith.
const float kEnvironmentHorizonMaxHalfWidth = 0.5;

// The sine of the half-width of the prefiltered environment lobe at `roughness`: the half vector of the median GGX
// sample (tangent alpha, alpha = roughness^2, the prefilter's convention) turns the reflected ray by twice its angle.
float GE_EnvironmentLobeHalfWidth(float roughness)
{
    float alpha = roughness * roughness;
    return min(2.0 * alpha / (1.0 + alpha * alpha), kEnvironmentHorizonMaxHalfWidth);
}

// The up component at which the environment reads a reflection ray whose up component is `reflectedUp`. Outside
// twice `halfWidth` it is the mirror |reflectedUp|; inside, a parabola that joins both sides with the same value and
// slope, so the read has no crease at the horizon and stays at least `halfWidth` above it.
float GE_HorizonJoinedUp(float reflectedUp, float halfWidth)
{
    float span = 2.0 * halfWidth;
    if (abs(reflectedUp) >= span)
        return abs(reflectedUp);
    return (reflectedUp * reflectedUp + span * span) / (2.0 * span);
}

// The direction the environment reads for reflection ray `R` over the plane of unit `up`: `R` with its up component
// joined (GE_HorizonJoinedUp), not normalized. An `up` of zero returns `R` exactly.
vec3 GE_HorizonJoinedDirection(vec3 R, vec3 up, float halfWidth)
{
    float reflectedUp = dot(R, up);
    return R + (GE_HorizonJoinedUp(reflectedUp, halfWidth) - reflectedUp) * up;
}

#endif // GE_ENVIRONMENT_HORIZON_GLSL
