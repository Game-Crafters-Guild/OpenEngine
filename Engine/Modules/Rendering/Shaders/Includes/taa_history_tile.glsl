#ifndef GE_TAA_HISTORY_TILE_GLSL
#define GE_TAA_HISTORY_TILE_GLSL

// Shared-memory forms of the history tests in taa_history.glsl, with the same
// order and arithmetic. Include after the local_size layout: the tile is the
// group plus a border, and the group loads each of its texels once.
#include "taa_history.glsl"

const int kTaaHistoryTileBorder = 4;
const ivec2 kTaaHistoryTileSize = ivec2(gl_WorkGroupSize.xy) + 2 * kTaaHistoryTileBorder;
const int kTaaHistoryTileTexels = kTaaHistoryTileSize.x * kTaaHistoryTileSize.y;
const int kTaaHistoryGroupInvocations = int(gl_WorkGroupSize.x * gl_WorkGroupSize.y);

shared vec4 sTaaHistoryTile[kTaaHistoryTileTexels];
shared uint sTaaHistoryTileWanted;

// The history texel at the tile's first entry.
ivec2 TaaHistoryTileOrigin()
{
    return ivec2(gl_WorkGroupID.xy * gl_WorkGroupSize.xy) - kTaaHistoryTileBorder;
}

// The tile holds texel (p clamped to the extent) for each p within the
// border around the group. Callers pass a p that they clamped already.
vec4 TaaHistoryTileTexel(ivec2 p)
{
    ivec2 t = p - TaaHistoryTileOrigin();
    return sTaaHistoryTile[t.y * kTaaHistoryTileSize.x + t.x];
}

// Every invocation of the group calls this in uniform control flow, with the
// same radius. The group loads the tile only when the radius fits the border
// and an invocation wants it. Returns true when the tile is loaded.
bool TaaLoadHistoryTile(sampler2D historyTexture, ivec2 extent, bool wanted, int radius)
{
    // The radius comes from uniforms, so a wide radius skips every barrier.
    if (radius > kTaaHistoryTileBorder)
        return false;
    if (gl_LocalInvocationIndex == 0u)
        sTaaHistoryTileWanted = 0u;
    barrier();
    // Many invocations can vote, so the vote is an atomic, not a plain store.
    if (wanted)
        atomicOr(sTaaHistoryTileWanted, 1u);
    barrier();
    bool loaded = sTaaHistoryTileWanted != 0u;
    if (loaded)
    {
        ivec2 origin = TaaHistoryTileOrigin();
        for (int i = int(gl_LocalInvocationIndex); i < kTaaHistoryTileTexels; i += kTaaHistoryGroupInvocations)
        {
            ivec2 t = ivec2(i % kTaaHistoryTileSize.x, i / kTaaHistoryTileSize.x);
            sTaaHistoryTile[i] = texelFetch(historyTexture, clamp(origin + t, ivec2(0), extent - 1), 0);
        }
    }
    barrier();
    return loaded;
}

// TaaShadingChanged, reading the tile. center must be in the group.
bool TaaShadingChangedTile(ivec2 center, ivec2 extent, vec3 currentMin, vec3 currentMax, ivec2 radius,
                           float historyScale, float preExposure)
{
    vec3 historyMin = vec3(3.402823e38);
    vec3 historyMax = vec3(0.0);
    for (int y = -radius.y; y <= radius.y; ++y)
        for (int x = -radius.x; x <= radius.x; ++x)
        {
            vec3 h = TaaHistoryTileTexel(clamp(center + ivec2(x, y), ivec2(0), extent - 1)).rgb * historyScale;
            historyMin = min(historyMin, h);
            historyMax = max(historyMax, h);
        }
    vec3 tolerance = max(historyMax, currentMax) * 0.002 + vec3(1e-5 * preExposure);
    return any(greaterThan(currentMin, historyMax + tolerance)) ||
           any(lessThan(currentMax, historyMin - tolerance));
}

// TaaHistoryNeighborhoodUniform, reading the tile. center must be in the group.
bool TaaHistoryNeighborhoodUniformTile(ivec2 center, ivec2 extent, float historyScale, float preExposure)
{
    vec3 historyMin = vec3(3.402823e38);
    vec3 historyMax = vec3(0.0);
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            vec3 h = TaaHistoryTileTexel(clamp(center + ivec2(x, y), ivec2(0), extent - 1)).rgb * historyScale;
            historyMin = min(historyMin, h);
            historyMax = max(historyMax, h);
        }
    vec3 spread = historyMax - historyMin;
    return all(lessThanEqual(spread, max(historyMax, vec3(preExposure)) * kTaaUniformHistorySpread +
                                         vec3(1e-5 * preExposure)));
}
#endif
