// Screen-space GTAO consumer. Combines rgba8 AO (encoded bent normal in rgb,
// visibility in a) into the surface before ambient and IBL evaluation.

// ge_gtao is bound on every world pass: the AO result, else the (0,0,0,1) black texture.
// Black and the (0.5,0.5,0.5,1) sky sentinel both decode to no bent normal and full visibility.

#ifndef GE_GTAO_CONSUME_GLSL
#define GE_GTAO_CONSUME_GLSL

#include "gtao_encoding.glsl"
#include "surface_io.glsl"

#if defined(GE_COMPAT_PROFILE)
// Save a sampler on devices with WebGPU's per-stage limit of 16. The AO
// result is full-resolution, so the fragment can fetch its own texel.
#extension GL_EXT_samplerless_texture_functions : require
layout(set = 0, binding = 27) uniform texture2D ge_gtao;
#else
layout(set = 0, binding = 27) uniform sampler2D ge_gtao;
#endif

void GE_ApplyGTAO(inout SurfaceOutput so, vec2 screenUV)
{
#if defined(GE_COMPAT_PROFILE)
    const ivec2 texel = ivec2(screenUV * vec2(textureSize(ge_gtao, 0)));
    vec4 g = GE_GtaoDecode(texelFetch(ge_gtao, texel, 0));
#else
    vec4 g = GE_GtaoDecode(texture(ge_gtao, screenUV));
#endif
    // Combine with any material (ORM) AO the surface already wrote.
    so.ao = min(so.ao, g.a);
    // Fade in the bent normal as occlusion appears so unoccluded pixels retain their
    // shading normal instead of a coarse depth-derived normal, and reject any bent
    // vector pointing behind the shading hemisphere.
    if (dot(g.rgb, g.rgb) > 0.0 && g.a < 1.0)
    {
        vec3 bent = normalize(g.rgb);
        if (dot(bent, so.normalWS) > 0.0)
        {
            float bendWeight = smoothstep(0.0, 0.05, 1.0 - g.a);
            so.bentNormalWS = normalize(mix(so.normalWS, bent, bendWeight));
        }
    }
}

#endif // GE_GTAO_CONSUME_GLSL
