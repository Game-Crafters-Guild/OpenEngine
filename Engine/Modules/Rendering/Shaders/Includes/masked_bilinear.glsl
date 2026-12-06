// A bilinear lookup that can drop some of its four texels, for a reduced-resolution target read across a depth
// or coverage edge.

#ifndef GE_MASKED_BILINEAR_GLSL
#define GE_MASKED_BILINEAR_GLSL

// The weights of the texels (x0 y0, x1 y0, x0 y1, x1 y1) around a sample with fractional position `blend`. Each
// texel takes its bilinear weight times `keep` (1 keeps it, 0 drops it), and the weights sum to 1. When the kept
// texels all have bilinear weight 0, they share the weight equally. All zero when no texel is kept.
vec4 GE_MaskedBilinearWeights(vec2 blend, vec4 keep)
{
    vec4 weights = vec4((1.0 - blend.x) * (1.0 - blend.y), blend.x * (1.0 - blend.y), (1.0 - blend.x) * blend.y,
                        blend.x * blend.y) * keep;
    float total = dot(weights, vec4(1.0));
    if (total > 0.0)
        return weights / total;
    float kept = dot(keep, vec4(1.0));
    return kept > 0.0 ? keep / kept : vec4(0.0);
}

#endif // GE_MASKED_BILINEAR_GLSL
