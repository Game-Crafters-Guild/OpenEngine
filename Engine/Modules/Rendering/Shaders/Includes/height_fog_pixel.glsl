// The height fog in front of a screen pixel, from its depth, for the passes that work on the resolved scene (cloud
// composites, fog glow), so they agree with the term each surface evaluated. Declare first the whole ViewParams block
// as ViewParams (the relative frame is past the core prefix) and what height_fog_term.glsl asks for.
#ifndef GE_HEIGHT_FOG_PIXEL_GLSL
#define GE_HEIGHT_FOG_PIXEL_GLSL

#include "height_fog_term.glsl"
#include "reverse_z.glsl"

/// The height fog in front of the pixel at uv in [0, 1] whose view depth is rawDepth (reverse-Z, 0 is
/// the cleared far plane). scattering is absolute scene-linear; the fogged radiance is
/// radiance * transmittance + scattering.
void GE_HeightFogAtPixel(vec2 uv, float rawDepth, out vec3 scattering, out float transmittance)
{
    bool sky = IsBackgroundDepth(rawDepth);
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0);
    vec4 pV = ViewParams.ge_invProj * vec4(ndc, rawDepth, 1.0);
    pV.xyz /= max(pV.w, 1e-6);
    vec3 viewDirWS = normalize(transpose(mat3(ViewParams.ge_viewRel)) * normalize(pV.xyz));
    vec3 eyeRel = ViewParams.ge_cameraPosRel.xyz;
    if (sky)
        GE_HeightFogSky(eyeRel, viewDirWS, ViewParams.ge_viewRanges.y, uv, scattering, transmittance);
    else
        GE_HeightFogSurface(eyeRel, viewDirWS, length(pV.xyz), uv, scattering, transmittance);
}

#endif // GE_HEIGHT_FOG_PIXEL_GLSL
