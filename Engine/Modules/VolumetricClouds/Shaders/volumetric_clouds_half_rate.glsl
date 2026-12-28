#ifndef GE_VOLUMETRIC_CLOUDS_HALF_RATE_GLSL
#define GE_VOLUMETRIC_CLOUDS_HALF_RATE_GLSL

// The march draws one pixel of each 2x2 block of the view and takes the next one each frame; the resolve puts them
// together. Both find the marched pixel here.

/// The pixel of its block that a frame marches, (0,0) to (1,1); four phases in a row visit all four.
ivec2 GE_CloudMarchOffset(int phase)
{
    return ivec2(((phase + 1) >> 1) & 1, phase & 1);
}

/// The pixel of the view that a march texel stands for.
ivec2 GE_CloudMarchedPixel(ivec2 texel, int phase, ivec2 viewSize)
{
    return min(texel * 2 + GE_CloudMarchOffset(phase), viewSize - 1);
}

/// Whether two pixels end at about the same distance, so that the clouds in front of one are those in front of the
/// other. Takes device depths, reversed (0 = the sky).
bool GE_CloudDepthsMatch(float a, float b)
{
    const float kSky = 1e-7;
    return max(min(a, b), kSky) > 0.5 * max(max(a, b), kSky);
}

#endif // GE_VOLUMETRIC_CLOUDS_HALF_RATE_GLSL
