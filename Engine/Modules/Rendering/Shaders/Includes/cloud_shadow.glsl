#ifndef GE_CLOUD_SHADOW_GLSL
#define GE_CLOUD_SHADOW_GLSL

// How a point, relative to the view's render origin, reads the clouds' shadow map (volumetric_clouds_shadow.comp).
//   plane: xy = horizontal meters of the sun ray per meter of height, z = the layer's floor, w = 1 / thickness
//   map:   xy = the map's center on the floor, z = 1 / its span, w = strength (0: the clouds cast no shadow)

// Where the sun ray through the point meets the layer's floor, in the map.
vec2 GE_CloudShadowUV(vec3 posRel, vec4 plane, vec4 map)
{
    vec2 floorXZ = posRel.xz + plane.xy * (plane.z - posRel.y);
    return (floorXZ - map.xy) * map.z + 0.5;
}

// The share of the shadow's reach over which it fades out, so it does not end on a line.
const float kCloudShadowFadeShare = 0.2;

// The strength of the shadow at `uv`: full around the center, 0 from the circle inside the map's edge on.
float GE_CloudShadowWeight(vec2 uv, vec4 map)
{
    float reach = 2.0 * length(uv - 0.5);
    return map.w * (1.0 - smoothstep(1.0 - kCloudShadowFadeShare, 1.0, reach));
}

// The sun's light that arrives at height `y`, from the share that passes through the whole layer. Within the layer only
// the part overhead counts, taken as even over its height; above the layer nothing does.
float GE_CloudShadowFactor(float transmittance, float y, float weight, vec4 plane)
{
    float overhead = clamp(1.0 - (y - plane.z) * plane.w, 0.0, 1.0);
    return mix(1.0, pow(clamp(transmittance, 1e-4, 1.0), overhead), weight);
}

// Four bilinear taps that together are the cubic B-spline of the 4x4 texels around a point: without it a map of wide
// texels shows its grid in the shadow's edge. xy = the first uv and zw = the last, with the weights of the last.
vec4 GE_CloudShadowSplineTaps(vec2 uv, vec2 size, out vec2 lastWeight)
{
    vec2 at = uv * size - 0.5;
    vec2 base = floor(at);
    vec2 f = at - base;
    vec2 f2 = f * f;
    vec2 f3 = f2 * f;
    vec2 w0 = (1.0 - f) * (1.0 - f) * (1.0 - f) / 6.0;
    vec2 w1 = (3.0 * f3 - 6.0 * f2 + 4.0) / 6.0;
    vec2 w3 = f3 / 6.0;
    vec2 w2 = 1.0 - w0 - w1 - w3;
    lastWeight = w2 + w3;
    vec2 first = base - 0.5 + w1 / (w0 + w1);
    vec2 last = base + 1.5 + w3 / lastWeight;
    return vec4(first, last) / size.xyxy;
}

// The place of read `index` of the four: the first, then the last tap along x, for the first and then the last along y.
vec2 GE_CloudShadowTap(vec4 taps, int index)
{
    return vec2((index & 1) == 0 ? taps.x : taps.z, index < 2 ? taps.y : taps.w);
}

// The filter's value from the four reads, in the order of GE_CloudShadowTap.
float GE_CloudShadowBlend(vec4 read, vec2 lastWeight)
{
    return mix(mix(read.x, read.y, lastWeight.x), mix(read.z, read.w, lastWeight.x), lastWeight.y);
}

#endif // GE_CLOUD_SHADOW_GLSL
