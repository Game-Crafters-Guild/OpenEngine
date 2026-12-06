// Interleaved gradient noise (Jimenez 2014): a value in [0, 1) for a pixel, spread evenly with no lattice structure at
// screen-door scales. A surface that tests its coverage against it keeps, over a region, that share of the pixels.
// Static: the same pixel gives the same value in every pass and frame. CPU twin: Noise::InterleavedGradientNoise.
#ifndef GE_INTERLEAVED_GRADIENT_NOISE_GLSL
#define GE_INTERLEAVED_GRADIENT_NOISE_GLSL

float GE_InterleavedGradientNoise(vec2 pixel)
{
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

// The per-pixel coverage threshold: a surface keeps a pixel where its coverage is above it. `phase` is the view's
// jitter phase (ViewParams ge_mipBiasParams.y), or 0. Each phase adds the golden ratio's fraction, so every frame keeps
// an even spread. At phase 0 the threshold is the noise, bit for bit.
float GE_CoverageThreshold(vec2 pixel, float phase)
{
    return fract(GE_InterleavedGradientNoise(pixel) + phase * 0.618034);
}

#endif // GE_INTERLEAVED_GRADIENT_NOISE_GLSL
