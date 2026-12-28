// A search shared by the lanes of a pixel quad (2 x 2 invocations, quad index = subgroup id & 3): the members turn
// their disks by one rotation, each runs every k-th tap of its own disk, and the members add what they found. The
// soft shadow filter's blocker search (shadow_sampling.glsl) and shadow_pcss_probe.comp use it.
#ifndef GE_SHADOW_QUAD_SEARCH_GLSL
#define GE_SHADOW_QUAD_SEARCH_GLSL

#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_ballot : require
#extension GL_KHR_shader_subgroup_quad : require

#include "shadow_filter.glsl"
#include "shadow_pcss_decisions.glsl"

// The quad's lanes that the subgroup's ballot holds, as a mask by quad index.
uint GE_QuadActiveLanes()
{
    uint quadIndex = gl_SubgroupInvocationID & 3u;
    uint quadBase = gl_SubgroupInvocationID - quadIndex;
    uvec4 ballot = subgroupBallot(true);
    return (ballot[quadBase >> 5u] >> (quadBase & 31u)) & 15u;
}

// The lanes among activeLanes that call this together with the same map (searchKey). The mask always holds this
// lane: a device can leave a helper lane out of its own ballot, and a lane with an empty mask has a tap step of 0.
uint GE_QuadSearchLanesAmong(uint searchKey, uint activeLanes)
{
    uint quadIndex = gl_SubgroupInvocationID & 3u;
    uint lanes = 1u << quadIndex;
    lanes |= (subgroupQuadSwapHorizontal(searchKey) == searchKey) ? (1u << (quadIndex ^ 1u)) : 0u;
    lanes |= (subgroupQuadSwapVertical(searchKey) == searchKey) ? (1u << (quadIndex ^ 2u)) : 0u;
    lanes |= (subgroupQuadSwapDiagonal(searchKey) == searchKey) ? (1u << (quadIndex ^ 3u)) : 0u;
    return lanes & (activeLanes | (1u << quadIndex));
}

// The quad's lanes that share this lane's search, as a mask by quad index. Only the lanes that need a search call
// it. A swap from an inactive lane is undefined, so the ballot decides which lanes count.
uint GE_QuadSearchLanes(uint searchKey)
{
    return GE_QuadSearchLanesAmong(searchKey, GE_QuadActiveLanes());
}

// This lane's first tap: its rank among the lanes that share the search.
int GE_QuadSearchFirstTap(uint lanes)
{
    return bitCount(lanes & ((1u << (gl_SubgroupInvocationID & 3u)) - 1u));
}

// The step between this lane's taps: the number of lanes that share the search.
int GE_QuadSearchTapStep(uint lanes)
{
    return bitCount(lanes);
}

// The value of the first lane (lowest quad index) that shares the search. With its rotation for every lane, the
// lanes' taps interleave into one spiral. The lanes that called GE_QuadSearchLanes call it together.
vec2 GE_QuadSearchFirstLaneValue(vec2 value, uint lanes)
{
    vec2 fromH = subgroupQuadSwapHorizontal(value);
    vec2 fromV = subgroupQuadSwapVertical(value);
    vec2 fromD = subgroupQuadSwapDiagonal(value);
    uint toFirst = uint(findLSB(lanes)) ^ (gl_SubgroupInvocationID & 3u);
    return (toFirst == 1u) ? fromH : (toFirst == 2u) ? fromV : (toFirst == 3u) ? fromD : value;
}

// The sum of `found` over the lanes that share the search. The lanes that called GE_QuadSearchLanes call it together.
vec2 GE_QuadSearchSum(vec2 found, uint lanes)
{
    uint quadIndex = gl_SubgroupInvocationID & 3u;
    vec2 fromH = subgroupQuadSwapHorizontal(found);
    vec2 fromV = subgroupQuadSwapVertical(found);
    vec2 fromD = subgroupQuadSwapDiagonal(found);
    vec2 sum = found;
    if ((lanes & (1u << (quadIndex ^ 1u))) != 0u)
        sum += fromH;
    if ((lanes & (1u << (quadIndex ^ 2u))) != 0u)
        sum += fromV;
    if ((lanes & (1u << (quadIndex ^ 3u))) != 0u)
        sum += fromD;
    return sum;
}

// Every participating lane supplies (minimum, negative maximum). Ignore swaps from outside this set.
vec2 GE_QuadDepthBounds(uint lanes, vec2 bounds)
{
    uint quadIndex = gl_SubgroupInvocationID & 3u;
    vec2 fromH = subgroupQuadSwapHorizontal(bounds);
    vec2 fromV = subgroupQuadSwapVertical(bounds);
    vec2 fromD = subgroupQuadSwapDiagonal(bounds);
    if ((lanes & (1u << (quadIndex ^ 1u))) != 0u)
        bounds = min(bounds, fromH);
    if ((lanes & (1u << (quadIndex ^ 2u))) != 0u)
        bounds = min(bounds, fromV);
    if ((lanes & (1u << (quadIndex ^ 3u))) != 0u)
        bounds = min(bounds, fromD);
    return vec2(bounds.x, -bounds.y);
}

// Float rounding in 64 unit-depth additions and one division changes the mean by less than 4e-6.
// Pad the depth difference and leave another 0.01% below one texel for the conversion to world units.
const float kPcssMinimumFilterDepthPad = 2.0e-5;
const float kPcssMinimumFilterTexelShare = 0.9999;

// True when the shared search can only yield a one-texel filter. The average cannot exceed the
// largest covered depth apart from rounding. The smallest reference gives the same decision to
// every lane. The span, angle, texel size and disk coverage belong to their common cascade.
bool GE_QuadSearchAtMinimum(uint lanes, bool covered, float maxDepth, float refDepth, float depthSpanWorld,
                            float tanHalfAngle, float worldPerTexel, float capWorld)
{
    if (capWorld <= worldPerTexel)
        return true;
    if (!covered)
        return false;

    vec2 bounds = GE_QuadDepthBounds(lanes, vec2(refDepth, -maxDepth));
    float delta = max(0.0, bounds.y - bounds.x + kPcssMinimumFilterDepthPad);
    return bounds.y <= 1.0 && delta * depthSpanWorld * tanHalfAngle < kPcssMinimumFilterTexelShare * worldPerTexel;
}

// The raw depth at a texel of the searched map. Each file that includes this one defines it: the soft shadow filter
// reads its cascade's map (depthSource), shadow_pcss_probe.comp its depth field.
float GE_QuadSearchDepth(int depthSource, ivec2 texel);

// The average blocker depth that the lanes in `lanes` find together over a map of mapSize texels, -1 when they find
// none. Each lane turns its disk by the first lane's rotation and runs every k-th of the tapCount taps.
float GE_QuadSearchAverageBlocker(uint lanes, vec2 rotation, int depthSource, ivec2 mapSize, vec2 shadowUV,
                                  float refDepth, vec2 rpBias, float searchRadiusTexels, int tapCount)
{
    vec2 sc = GE_QuadSearchFirstLaneValue(rotation, lanes);
    vec2 found = vec2(0.0); // x = blocker depth sum, y = blocker count
    int tapStep = GE_QuadSearchTapStep(lanes);
    for (int i = GE_QuadSearchFirstTap(lanes); i < kPcssMaxTaps; i += tapStep)
    {
        if (i >= tapCount) break;
        vec2 offset = GE_VogelDisk(i, tapCount, sc) * searchRadiusTexels;
        vec2 sampleUV = shadowUV + offset / vec2(mapSize);
        if (!GE_ShadowUVInBounds(sampleUV))
            continue;
        ivec2 coord = ivec2(sampleUV * vec2(mapSize));
        coord = clamp(coord, ivec2(0), mapSize - ivec2(1));
        float d = GE_QuadSearchDepth(depthSource, coord);
        if (GE_PcssIsBlocker(d, refDepth, offset / vec2(mapSize), rpBias))
            found += vec2(d, 1.0);
    }
    found = GE_QuadSearchSum(found, lanes);
    return (found.y > 0.5) ? found.x / found.y : -1.0;
}

#endif // GE_SHADOW_QUAD_SEARCH_GLSL
