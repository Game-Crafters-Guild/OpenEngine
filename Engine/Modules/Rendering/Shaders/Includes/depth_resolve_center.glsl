// The depth of an MSAA pixel at the pixel center, from its samples at the Vulkan standard sample
// locations. A fragment shades at the pixel center. Sample 0 sits up to 0.39 px off the center, and at
// a planet's range one pixel spans kilometers of depth.

#ifndef GE_DEPTH_RESOLVE_CENTER_GLSL
#define GE_DEPTH_RESOLVE_CENTER_GLSL

const int kDepthResolveMaxSamples = 8;
// One surface spans at most this fraction of its nearest raw depth across a pixel. Reverse-Z raw depth
// is near / distance, so this bounds the distance ratio at 1.067: a ground plane down to about 1 degree
// of grazing at 1600x900. Two surfaces within that ratio, split two to two, resolve to their mean.
const float kDepthResolveMaxRelativeSpread = 0.0625;
// A depth edge leaves a plane-fit residual of at least a quarter of the samples' spread (one of four
// samples on another surface); a smooth surface leaves much less.
const float kDepthResolvePlaneTolerance = 0.125;

// Sample offsets from the pixel center at the standard 4x and 8x locations.
const vec2 kDepthResolveOffsets4[4] =
    vec2[4](vec2(-0.125, -0.375), vec2(0.375, -0.125), vec2(-0.375, 0.125), vec2(0.125, 0.375));
const vec2 kDepthResolveOffsets8[8] =
    vec2[8](vec2(0.0625, -0.1875), vec2(-0.0625, 0.1875), vec2(0.3125, 0.0625), vec2(-0.1875, -0.3125),
            vec2(-0.3125, 0.3125), vec2(-0.4375, -0.0625), vec2(0.1875, 0.4375), vec2(0.4375, -0.4375));

vec2 GE_DepthResolveSampleOffset(int sampleIndex, int sampleCount)
{
    return sampleCount == 8 ? kDepthResolveOffsets8[sampleIndex] : kDepthResolveOffsets4[min(sampleIndex, 3)];
}

// The depth at the pixel center when the samples lie on one surface, else sample 0. One surface: the
// spread is within the bound and, for 4 and 8 samples, a least-squares plane fits within the tolerance.
// The loops run to the constant bound, so every array index is a constant (no scratch spill).
float GE_DepthAtPixelCenter(float depths[kDepthResolveMaxSamples], int sampleCount)
{
    if (sampleCount != 2 && sampleCount != 4 && sampleCount != 8)
        return depths[0];
    // The standard 2x, 4x and 8x locations are centered, so a plane's value at the center is the mean.
    float mean = 0.0;
    float nearest = depths[0];
    float farthest = depths[0];
    for (int i = 0; i < kDepthResolveMaxSamples; ++i)
    {
        if (i >= sampleCount)
            continue;
        mean += depths[i];
        nearest = max(nearest, depths[i]);
        farthest = min(farthest, depths[i]);
    }
    mean /= float(sampleCount);
    float spread = nearest - farthest;
    if (spread > kDepthResolveMaxRelativeSpread * nearest)
        return depths[0];
    if (sampleCount == 2)
        return mean;
    float sxx = 0.0;
    float syy = 0.0;
    float sxy = 0.0;
    float sxz = 0.0;
    float syz = 0.0;
    for (int i = 0; i < kDepthResolveMaxSamples; ++i)
    {
        if (i >= sampleCount)
            continue;
        vec2 offset = GE_DepthResolveSampleOffset(i, sampleCount);
        float dz = depths[i] - mean;
        sxx += offset.x * offset.x;
        syy += offset.y * offset.y;
        sxy += offset.x * offset.y;
        sxz += offset.x * dz;
        syz += offset.y * dz;
    }
    float determinant = sxx * syy - sxy * sxy;
    float slopeX = (sxz * syy - syz * sxy) / determinant;
    float slopeY = (syz * sxx - sxz * sxy) / determinant;
    float residual = 0.0;
    for (int i = 0; i < kDepthResolveMaxSamples; ++i)
    {
        if (i >= sampleCount)
            continue;
        vec2 offset = GE_DepthResolveSampleOffset(i, sampleCount);
        residual = max(residual, abs(depths[i] - mean - slopeX * offset.x - slopeY * offset.y));
    }
    return residual <= kDepthResolvePlaneTolerance * spread ? mean : depths[0];
}

#endif // GE_DEPTH_RESOLVE_CENTER_GLSL
