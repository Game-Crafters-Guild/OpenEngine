// Shared rgba8 GTAO packing: rgb stores the encoded world-space bent normal in [0, 1]
// and a stores visibility. Both (0,0,0) fallback and (0.5,0.5,0.5) sentinel decode to zero.
#ifndef GE_GTAO_ENCODING_GLSL
#define GE_GTAO_ENCODING_GLSL

const vec4 kGtaoClearEncoded = vec4(0.5, 0.5, 0.5, 1.0);

vec3 GE_GtaoEncodeBentNormal(vec3 bentNormal)
{
    return clamp(bentNormal * 0.5 + 0.5, 0.0, 1.0);
}

vec3 GE_GtaoDecodeBentNormal(vec3 encoded)
{
    if (dot(encoded, encoded) <= 1e-4) return vec3(0.0);
    vec3 bent = encoded * 2.0 - 1.0;
    return dot(bent, bent) > 1e-3 ? bent : vec3(0.0);
}

vec4 GE_GtaoEncode(vec3 bentNormal, float visibility)
{
    return vec4(GE_GtaoEncodeBentNormal(bentNormal), clamp(visibility, 0.0, 1.0));
}

vec4 GE_GtaoDecode(vec4 encoded)
{
    return vec4(GE_GtaoDecodeBentNormal(encoded.rgb), encoded.a);
}

#endif // GE_GTAO_ENCODING_GLSL
