#ifndef GE_SHADOW_CASCADE_BLEND_GLSL
#define GE_SHADOW_CASCADE_BLEND_GLSL

// Cross-cascade blend. A fragment closer than the band to its cascade's far
// split also samples the next cascade and fades into it (smoothstep over the
// band), so the change of texel size at a split is a gradient, not a seam.
//
// The band is a fraction of the cascade's own depth range, in view-space linear
// depth (world units), with no world-unit floor. The trap: a band longer than
// the cascade's range covers the whole cascade, so the finer cascade never
// wins and every fragment in it evaluates the filter twice. A fixed floor does
// exactly that wherever the cascades are shallower than the floor (a scene a
// few metres across seen from a metre or two).
//
// The cascade fit starts the next cascade's slice no later than this band, so
// its box holds every lookup in the band (a lookup outside a box reads lit).
// ShadowMapRenderFeature::CascadeBlendBand mirrors this on the CPU, and
// CascadeReceiverFit.EachCascadeBoxHoldsTheBlendBandBeforeItAlsoWhenThatBandIsLongerThanItsSlice
// pins the rule.
const float kCascadeBlendFraction = 0.175;

// Band before the far split of a cascade `cascadeRange` deep (world units).
float GE_CascadeBlendBand(float cascadeRange)
{
    return cascadeRange * kCascadeBlendFraction;
}

// The cascade that a lookup at view depth `linearDepth` (world units) reads: the first of the `count` cascades whose
// split in `splits` lies past that depth, else the last. Every reader of the sun cascades selects with it, and
// ShadowMapRenderFeature::CascadeReaderDepthRange culls each cascade's casters to the depths that it gives.
int GE_ShadowCascadeAtDepth(float linearDepth, vec4 splits, int count)
{
    int cascade = count - 1;
    for (int i = 0; i < count; ++i)
    {
        if (linearDepth < splits[i])
        {
            cascade = i;
            break;
        }
    }
    return cascade;
}

#endif // GE_SHADOW_CASCADE_BLEND_GLSL
