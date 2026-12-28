// The volumetric fog, then the height fog, in front of a forward-shaded surface at its own distance; the blend keywords
// set how the fog joins the colour. Include view_params.glsl and view_exposure.glsl first. Positions are relative to
// the view's render origin (vPosRel), distances are in meters, radiance is absolute scene-linear.
#ifndef GE_FORWARD_FOG_GLSL
#define GE_FORWARD_FOG_GLSL

#ifdef GE_HEIGHT_FOG
layout(set = 0, binding = 52, std140) uniform HeightFogParamsBlock
{
#include "height_fog_params_fields.glsl"
} HeightFogParams;
// What the sky pass draws its backdrop from (the sky-view LUT or the HDRI); read only when the
// fog's colour comes from the sky.
layout(set = 0, binding = 53) uniform sampler2D ge_skyBackdrop;
#define GE_HEIGHT_FOG_BACKDROP ge_skyBackdrop
#include "height_fog_term.glsl"

/// Where the height fog starts on the ray from eyeRel to positionRel: the eye, or, for an eye behind
/// HeightFogParams.startPlane, the point where the ray crosses to its front side (positionRel when it does not).
vec3 GE_HeightFogRayStart(vec3 eyeRel, vec3 positionRel)
{
    vec4 plane = HeightFogParams.startPlane;
    float eyeSide = dot(plane.xyz, eyeRel) + plane.w;
    if (eyeSide >= 0.0)
        return eyeRel;
    float surfaceSide = dot(plane.xyz, positionRel) + plane.w;
    if (surfaceSide <= 0.0)
        return positionRel;
    return mix(eyeRel, positionRel, eyeSide / (eyeSide - surfaceSide));
}
#endif

#ifdef GE_VOLUMETRIC_FOG_FORWARD
#include "volumetric_fog_forward.glsl"
#endif

#ifdef GE_CLOUDS_IN_FRONT
// The view's resolved volumetric clouds (R light energy, G transmittance, B the transmittance-weighted
// mean cloud distance in meters), composited over the scene before the blended surfaces that read it
// are drawn.
layout(set = 0, binding = 57) uniform sampler2D ge_volumetricClouds;

/// A blended surface beyond the clouds' mean distance at its pixel stands behind the clouds, which
/// were composited over the scene before it was drawn: its contribution takes the clouds'
/// transmittance, as its blend composites it. A nearer surface is drawn over the clouds unchanged.
void GE_ApplyCloudsInFront(vec3 positionRel, vec2 uv, inout vec3 color, inout float alpha)
{
    vec4 clouds = textureLod(ge_volumetricClouds, uv, 0.0);
    if (length(positionRel - ge_cameraPosRel.xyz) <= clouds.b)
        return;
    float cloudTransmittance = clamp(clouds.g, 0.0, 1.0);
  #if defined(GE_BLEND_UNFOGGED)
    return;
  #elif defined(GE_BLEND_MULTIPLY)
    color = mix(vec3(1.0 / GE_PreExposure()), color, cloudTransmittance);
  #elif defined(GE_BLEND_ADDITIVE)
    color *= cloudTransmittance;
  #elif defined(GE_BLEND_PREMULTIPLIED)
    color *= cloudTransmittance;
    alpha *= cloudTransmittance;
  #else
    alpha *= cloudTransmittance;
  #endif
}

/// Glass writes its pixel whole and does not blend. Beyond the clouds' mean distance at its pixel it
/// stands behind the clouds, which were composited before it was drawn: the pixel keeps the color
/// it was loaded with by the share that the clouds hide. Nearer glass is drawn over the clouds unchanged.
vec3 GE_GlassBehindClouds(vec3 positionRel, vec2 uv, vec3 color, vec3 loaded)
{
    vec4 clouds = textureLod(ge_volumetricClouds, uv, 0.0);
    if (length(positionRel - ge_cameraPosRel.xyz) <= clouds.b)
        return color;
    return mix(loaded, color, clamp(clouds.g, 0.0, 1.0));
}
#endif

/// The fog between the camera and a surface: the in-scattered radiance S (absolute scene-linear)
/// and the transmittance T, so the fogged radiance of an opaque surface is radiance * T + S.
struct GE_ForwardFog
{
    vec3 Scattering;
    float Transmittance;
};

/// The fog in front of the surface at positionRel (relative to the view's render origin), seen at
/// the screen position uv in [0, 1].
GE_ForwardFog GE_EvaluateForwardFog(vec3 positionRel, vec2 uv)
{
    GE_ForwardFog fog;
    fog.Scattering = vec3(0.0);
    fog.Transmittance = 1.0;
#ifdef GE_VOLUMETRIC_FOG_FORWARD
    vec4 volumetric = GE_VolumetricFogForward(uv, positionRel);
    fog.Scattering = volumetric.rgb;
    fog.Transmittance = volumetric.a;
#endif
#ifdef GE_HEIGHT_FOG
    vec3 fogStart = GE_HeightFogRayStart(ge_cameraPosRel.xyz, positionRel);
    vec3 toSurface = positionRel - fogStart;
    float surfaceDistance = length(toSurface);
    if (surfaceDistance > 0.0)
    {
        vec3 heightScattering;
        float heightTransmittance;
        GE_HeightFogSurface(fogStart, toSurface / surfaceDistance, surfaceDistance, uv,
                            heightScattering, heightTransmittance);
        fog.Scattering = fog.Scattering * heightTransmittance + heightScattering;
        fog.Transmittance *= heightTransmittance;
    }
#endif
    return fog;
}

/// The surface's colour seen through `fog`, as its blend composites it.
/// @param color          the surface's radiance, absolute scene-linear (a multiply tint for a
///                       multiply blend).
/// @param alpha          the surface's output alpha.
/// @param scatterWeight  how much of the fog's light the surface takes per channel, in [0, 1]: 1
///                       for a surface that hides what is behind it; glass passes 1 minus what it
///                       lets through of a background that already carries the fog.
vec3 GE_ApplyForwardFog(vec3 color, float alpha, vec3 scatterWeight, GE_ForwardFog fog)
{
#if defined(GE_BLEND_UNFOGGED)
    return color;
#elif defined(GE_BLEND_MULTIPLY)
    // Toward the tint that leaves what is behind it unchanged: 1 once stored at the pre-exposure.
    return mix(vec3(1.0 / GE_PreExposure()), color, fog.Transmittance);
#elif defined(GE_BLEND_ADDITIVE)
    return color * fog.Transmittance;
#elif defined(GE_BLEND_PREMULTIPLIED)
    return color * fog.Transmittance + fog.Scattering * scatterWeight * alpha;
#else
    return color * fog.Transmittance + fog.Scattering * scatterWeight;
#endif
}

/// The radiance an opaque surface at positionRel had before it took the fog in its own shader, from
/// what the scene colour holds for it (its radiance * T + S, absolute scene-linear). A surface that
/// shows the scene through itself and takes the fog by its own distance afterwards (the ocean over
/// its seabed) uses it, so what it shows is fogged once, by the nearer surface's distance. It is the
/// exact inverse only of the fog the forward adapter gives an opaque fragment (GE_ApplyForwardFog of
/// GE_EvaluateForwardFog at the fragment, adapter_forward.glsl); a surface fogged any other way (per
/// vertex, or by a pass) comes back wrong.
/// The fog's transmittance never drops below 1 - Max Opacity, so the floor on it matters only with Max
/// Opacity within a thousandth of 1. There the surface's own light is nearly gone: the floor keeps the
/// rounding of the scene colour from coming back amplified by more than 1024, and the surface reads as
/// the fog in front of it. Radiance below zero, from a scene colour darker than the fog's light, is
/// clamped to zero.
/// @param foggedColor the scene colour at the surface, absolute scene-linear.
/// @param positionRel the surface's position, relative to the view's render origin.
/// @param uv          the surface's screen position in [0, 1].
vec3 GE_RemoveForwardFog(vec3 foggedColor, vec3 positionRel, vec2 uv)
{
    const float kMinTransmittance = 1.0 / 1024.0;
    GE_ForwardFog fog = GE_EvaluateForwardFog(positionRel, uv);
    return max((foggedColor - fog.Scattering) / max(fog.Transmittance, kMinTransmittance), vec3(0.0));
}

#endif // GE_FORWARD_FOG_GLSL
