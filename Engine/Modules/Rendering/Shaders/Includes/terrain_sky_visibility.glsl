// Terrain hemispherical sky visibility from nested horizon clipmaps.
// Includers define `uint GE_TerrainHorizonFetchWord(int tx, int tz, int layer)` before including.
// Marked block compiles in GLSL and on the host via GlslShim.h (no swizzles or samplers inside).

// GE_SHARED_TERRAIN_SKY_VIS_BEGIN
#ifndef GE_TERRAIN_HORIZON_DIRS
#define GE_TERRAIN_HORIZON_DIRS 8
#endif

const float kGE_TerrainHorizonPi = 3.14159265f;
const float kGE_TerrainHorizonTwoPi = 6.28318531f;
const float kGE_TerrainHorizonSinMax = 1023.0f;
const float kGE_TerrainHorizonInvSinMax = 1.0f / 1023.0f;
const float kGE_TerrainHorizonDistMax = 63.0f;
const float kGE_TerrainHorizonInvDistMax = 1.0f / 63.0f;
const float kGE_TerrainHorizonMinDist = 0.5f;
const float kGE_TerrainHorizonLogSpan = 15.0f;
const float kGE_TerrainHorizonBorderStart = 0.32f;
const float kGE_TerrainHorizonBorderEnd = 0.48f;
const int kGE_TerrainHorizonSubSteps = 4;

struct GE_TerrainHorizonLevel
{
    float OriginX;
    float OriginZ;
    float TexelSize;
    float InvTexelSize;
    int StorageOriginX;
    int StorageOriginZ;
    int Resolution;
    uint ValidDirectionMask;
};

struct GE_TerrainHorizonGrid
{
    int LevelCount;
    GE_TerrainHorizonLevel Level0;
    GE_TerrainHorizonLevel Level1;
    GE_TerrainHorizonLevel Level2;
};

// Packs horizon elevation sine in [0, 1] (10 bits) and log2 occluder distance (6 bits) into 16 bits.
uint GE_TerrainHorizonPack16(float sinTheta, float distMeters)
{
    float s = clamp(sinTheta, 0.0f, 1.0f);
    uint sinCode = uint(floor(s * kGE_TerrainHorizonSinMax + 0.5f));
    float d = clamp(distMeters, kGE_TerrainHorizonMinDist, 16384.0f);
    float normLog = clamp(log2(d / kGE_TerrainHorizonMinDist) / kGE_TerrainHorizonLogSpan, 0.0f, 1.0f);
    uint distCode = uint(floor(normLog * kGE_TerrainHorizonDistMax + 0.5f));
    return (sinCode & 0x3FFu) | ((distCode & 0x3Fu) << 10u);
}

// Unpacks a 16-bit payload into vec2(sin(theta_h), distanceMeters).
vec2 GE_TerrainHorizonUnpack16(uint packed16)
{
    uint sinCode = packed16 & 0x3FFu;
    uint distCode = (packed16 >> 10u) & 0x3Fu;
    float sinTheta = float(sinCode) * kGE_TerrainHorizonInvSinMax;
    float normLog = float(distCode) * kGE_TerrainHorizonInvDistMax;
    float distMeters = kGE_TerrainHorizonMinDist * exp2(normLog * kGE_TerrainHorizonLogSpan);
    return vec2(sinTheta, distMeters);
}

// Extracts the 16-bit payload for `dirIndex` from its paired R32_UINT word.
uint GE_TerrainHorizonExtract16(uint word, uint dirIndex)
{
    return (dirIndex & 1u) != 0u ? ((word >> 16u) & 0xFFFFu) : (word & 0xFFFFu);
}

// Replaces `dirIndex`'s 16 bits in `prevWord` while preserving its partner direction untouched.
uint GE_TerrainHorizonUpdateWord(uint prevWord, uint dirIndex, uint packed16)
{
    uint masked = packed16 & 0xFFFFu;
    if ((dirIndex & 1u) != 0u)
        return (prevWord & 0x0000FFFFu) | (masked << 16u);
    return (prevWord & 0xFFFF0000u) | masked;
}

// Adjusts stored ground horizon sine for a receiver standing `heightAboveGround` meters above terrain.
float GE_TerrainHorizonEffectiveSin(float sinTheta, float distMeters, float heightAboveGround)
{
    float s = clamp(sinTheta, 0.0f, 1.0f);
    if (heightAboveGround <= 0.0f || s <= 0.0f)
        return s;
    float sClamped = min(s, 0.9999f);
    float cosTheta = sqrt(max(1.0f - sClamped * sClamped, 1.0e-6f));
    float tanTheta = sClamped / cosTheta;
    float tanEff = max(0.0f, tanTheta - heightAboveGround / max(distMeters, 1.0e-3f));
    return tanEff / sqrt(1.0f + tanEff * tanEff);
}

// Exact analytical cosine-weighted elevation integral for one azimuth slice above `sinHorizon`.
float GE_TerrainHorizonSliceIntegral(float sinHorizon, float ny, float nh)
{
    float sh = clamp(sinHorizon, 0.0f, 1.0f);
    if (ny >= 0.0f)
    {
        float sinSurf = 0.0f;
        if (nh < 0.0f)
        {
            float len = sqrt(nh * nh + ny * ny);
            sinSurf = len > 1.0e-6f ? (-nh / len) : 1.0f;
        }
        float s0 = max(sh, sinSurf);
        float c0 = sqrt(max(1.0f - s0 * s0, 0.0f));
        float term = ny * (c0 * c0) + nh * (acos(s0) - s0 * c0);
        return max(0.0f, 0.5f * term);
    }
    if (nh <= 0.0f)
        return 0.0f;
    float len = sqrt(nh * nh + ny * ny);
    float s1 = len > 1.0e-6f ? (nh / len) : 0.0f;
    if (sh >= s1)
        return 0.0f;
    float c1 = sqrt(max(1.0f - s1 * s1, 0.0f));
    float c0 = sqrt(max(1.0f - sh * sh, 0.0f));
    float term = ny * (s1 * s1 - sh * sh) + nh * (acos(sh) - acos(s1) + s1 * c1 - sh * c0);
    return max(0.0f, 0.5f * term);
}

// Bilinearly samples a packed direction pair (2*pairIdx, 2*pairIdx + 1) with height correction.
vec2 GE_TerrainHorizonSamplePair(GE_TerrainHorizonLevel lv, int levelIdx, int pairIdx, float x, float z,
                                 float heightAboveGround)
{
    float maxCoord = float(lv.Resolution - 1);
    float gx = clamp((x - lv.OriginX) * lv.InvTexelSize - 0.5f, 0.0f, maxCoord);
    float gz = clamp((z - lv.OriginZ) * lv.InvTexelSize - 0.5f, 0.0f, maxCoord);
    int ix0 = int(floor(gx));
    int iz0 = int(floor(gz));
    int ix1 = min(ix0 + 1, lv.Resolution - 1);
    int iz1 = min(iz0 + 1, lv.Resolution - 1);
    float fx = gx - float(ix0);
    float fz = gz - float(iz0);

    int mask = lv.Resolution - 1;
    int sx0 = (lv.StorageOriginX + ix0) & mask;
    int sx1 = (lv.StorageOriginX + ix1) & mask;
    int sz0 = (lv.StorageOriginZ + iz0) & mask;
    int sz1 = (lv.StorageOriginZ + iz1) & mask;
    int layer = levelIdx * (GE_TERRAIN_HORIZON_DIRS / 2) + pairIdx;

    uint w00 = GE_TerrainHorizonFetchWord(sx0, sz0, layer);
    uint w10 = GE_TerrainHorizonFetchWord(sx1, sz0, layer);
    uint w01 = GE_TerrainHorizonFetchWord(sx0, sz1, layer);
    uint w11 = GE_TerrainHorizonFetchWord(sx1, sz1, layer);

    vec2 e00 = GE_TerrainHorizonUnpack16(w00 & 65535u);
    vec2 e10 = GE_TerrainHorizonUnpack16(w10 & 65535u);
    vec2 e01 = GE_TerrainHorizonUnpack16(w01 & 65535u);
    vec2 e11 = GE_TerrainHorizonUnpack16(w11 & 65535u);
    float se00 = GE_TerrainHorizonEffectiveSin(e00.x, e00.y, heightAboveGround);
    float se10 = GE_TerrainHorizonEffectiveSin(e10.x, e10.y, heightAboveGround);
    float se01 = GE_TerrainHorizonEffectiveSin(e01.x, e01.y, heightAboveGround);
    float se11 = GE_TerrainHorizonEffectiveSin(e11.x, e11.y, heightAboveGround);
    float sinEven = mix(mix(se00, se10, fx), mix(se01, se11, fx), fz);

    vec2 o00 = GE_TerrainHorizonUnpack16((w00 >> 16u) & 65535u);
    vec2 o10 = GE_TerrainHorizonUnpack16((w10 >> 16u) & 65535u);
    vec2 o01 = GE_TerrainHorizonUnpack16((w01 >> 16u) & 65535u);
    vec2 o11 = GE_TerrainHorizonUnpack16((w11 >> 16u) & 65535u);
    float so00 = GE_TerrainHorizonEffectiveSin(o00.x, o00.y, heightAboveGround);
    float so10 = GE_TerrainHorizonEffectiveSin(o10.x, o10.y, heightAboveGround);
    float so01 = GE_TerrainHorizonEffectiveSin(o01.x, o01.y, heightAboveGround);
    float so11 = GE_TerrainHorizonEffectiveSin(o11.x, o11.y, heightAboveGround);
    float sinOdd = mix(mix(so00, so10, fx), mix(so01, so11, fx), fz);

    return vec2(sinEven, sinOdd);
}

// Smoothly integrates one compass sector [phi0, phi0 + dPhi] via linear horizon interpolation.
float GE_TerrainHorizonIntegrateSector(float sA, float sB, float phi0, float dPhi, vec3 n)
{
    float invSub = 1.0f / float(kGE_TerrainHorizonSubSteps);
    float sum = 0.0f;
    for (int sub = 0; sub < kGE_TerrainHorizonSubSteps; ++sub)
    {
        float t = (float(sub) + 0.5f) * invSub;
        float phi = phi0 + t * dPhi;
        float s = mix(sA, sB, t);
        float nh = n.x * cos(phi) + n.z * sin(phi);
        sum += GE_TerrainHorizonSliceIntegral(s, n.y, nh);
    }
    return sum;
}

// Evaluates smooth cosine-weighted sky visibility for one clipmap level across valid compass directions.
float GE_TerrainHorizonEvaluateLevel(GE_TerrainHorizonLevel lv, int levelIdx, float x, float z,
                                     float heightAboveGround, vec3 normal)
{
    uint allMask = (1u << uint(GE_TERRAIN_HORIZON_DIRS)) - 1u;
    uint validMask = lv.ValidDirectionMask & allMask;
    if (validMask == 0u)
        return clamp(0.5f * (1.0f + normal.y), 0.0f, 1.0f);

    float dPhi = kGE_TerrainHorizonTwoPi / float(GE_TERRAIN_HORIZON_DIRS);
    int pairCount = GE_TERRAIN_HORIZON_DIRS / 2;
    float sum = 0.0f;

    if (validMask == allMask)
    {
        float sFirst = 0.0f;
        float sPrev = 0.0f;
        for (int p = 0; p < pairCount; ++p)
        {
            vec2 pairSin = GE_TerrainHorizonSamplePair(lv, levelIdx, p, x, z, heightAboveGround);
            float phiEven = float(2 * p) * dPhi;
            if (p == 0)
            {
                sFirst = pairSin.x;
            }
            else
            {
                float phiPrev = float(2 * p - 1) * dPhi;
                sum += GE_TerrainHorizonIntegrateSector(sPrev, pairSin.x, phiPrev, dPhi, normal);
            }
            sum += GE_TerrainHorizonIntegrateSector(pairSin.x, pairSin.y, phiEven, dPhi, normal);
            sPrev = pairSin.y;
        }

        float phiLast = float(GE_TERRAIN_HORIZON_DIRS - 1) * dPhi;
        sum += GE_TerrainHorizonIntegrateSector(sPrev, sFirst, phiLast, dPhi, normal);
    }
    else
    {
        float dirSin[GE_TERRAIN_HORIZON_DIRS];
        for (int p = 0; p < pairCount; ++p)
        {
            int evenDir = 2 * p;
            int oddDir = evenDir + 1;
            if (((validMask >> uint(evenDir)) & 3u) != 0u)
            {
                vec2 pairSin = GE_TerrainHorizonSamplePair(lv, levelIdx, p, x, z, heightAboveGround);
                dirSin[evenDir] = pairSin.x;
                dirSin[oddDir] = pairSin.y;
            }
            else
            {
                dirSin[evenDir] = 0.0f;
                dirSin[oddDir] = 0.0f;
            }
        }

        int dirMask = GE_TERRAIN_HORIZON_DIRS - 1;
        float filledSin[GE_TERRAIN_HORIZON_DIRS];
        for (int d = 0; d < GE_TERRAIN_HORIZON_DIRS; ++d)
        {
            if ((validMask & (1u << uint(d))) != 0u)
            {
                filledSin[d] = dirSin[d];
            }
            else
            {
                int prevDir = d;
                int distPrev = 0;
                for (int step = 1; step < GE_TERRAIN_HORIZON_DIRS; ++step)
                {
                    int cand = (d + GE_TERRAIN_HORIZON_DIRS - step) & dirMask;
                    if ((validMask & (1u << uint(cand))) != 0u)
                    {
                        prevDir = cand;
                        distPrev = step;
                        break;
                    }
                }
                int nextDir = d;
                int distNext = 0;
                for (int step = 1; step < GE_TERRAIN_HORIZON_DIRS; ++step)
                {
                    int cand = (d + step) & dirMask;
                    if ((validMask & (1u << uint(cand))) != 0u)
                    {
                        nextDir = cand;
                        distNext = step;
                        break;
                    }
                }
                float t = float(distPrev) / float(max(distPrev + distNext, 1));
                filledSin[d] = mix(dirSin[prevDir], dirSin[nextDir], t);
            }
        }

        for (int d = 0; d < GE_TERRAIN_HORIZON_DIRS; ++d)
        {
            int nextD = (d + 1) & dirMask;
            float phi0 = float(d) * dPhi;
            sum += GE_TerrainHorizonIntegrateSector(filledSin[d], filledSin[nextD], phi0, dPhi, normal);
        }
    }

    float totalSamples = float(GE_TERRAIN_HORIZON_DIRS * kGE_TerrainHorizonSubSteps);
    return clamp(2.0f * sum / totalSamples, 0.0f, 1.0f);
}

// Normalized Chebyshev distance from a level's center in [0, 0.5] inside the level.
float GE_TerrainHorizonEdgeDist(GE_TerrainHorizonLevel lv, float x, float z)
{
    float invSpan = lv.InvTexelSize / float(lv.Resolution);
    float u = (x - lv.OriginX) * invSpan;
    float v = (z - lv.OriginZ) * invSpan;
    return max(abs(u - 0.5f), abs(v - 0.5f));
}

// Returns the clipmap level descriptor by compile-time-unrolled index.
GE_TerrainHorizonLevel GE_TerrainHorizonGetLevel(GE_TerrainHorizonGrid grid, int idx)
{
    if (idx == 0)
        return grid.Level0;
    if (idx == 1)
        return grid.Level1;
    return grid.Level2;
}

// Evaluates nested clipmap sky visibility at (x, z) with smooth 16% border blending to the next valid coarser level.
float GE_TerrainSkyVisibility(GE_TerrainHorizonGrid grid, float x, float z, float heightAboveGround, vec3 normal)
{
    float openVis = clamp(0.5f * (1.0f + normal.y), 0.0f, 1.0f);
    uint allMask = (1u << uint(GE_TERRAIN_HORIZON_DIRS)) - 1u;
    for (int level = 0; level < grid.LevelCount; ++level)
    {
        GE_TerrainHorizonLevel lv = GE_TerrainHorizonGetLevel(grid, level);
        if ((lv.ValidDirectionMask & allMask) == 0u)
            continue;
        float edgeDist = GE_TerrainHorizonEdgeDist(lv, x, z);
        if (edgeDist >= kGE_TerrainHorizonBorderEnd)
            continue;
        float vis = GE_TerrainHorizonEvaluateLevel(lv, level, x, z, heightAboveGround, normal);
        float blend = smoothstep(kGE_TerrainHorizonBorderStart, kGE_TerrainHorizonBorderEnd, edgeDist);
        if (blend <= 0.0f)
            return vis;
        float nextVis = openVis;
        for (int nextLevel = level + 1; nextLevel < grid.LevelCount; ++nextLevel)
        {
            GE_TerrainHorizonLevel nextLv = GE_TerrainHorizonGetLevel(grid, nextLevel);
            if ((nextLv.ValidDirectionMask & allMask) == 0u)
                continue;
            if (GE_TerrainHorizonEdgeDist(nextLv, x, z) >= kGE_TerrainHorizonBorderEnd)
                continue;
            nextVis = GE_TerrainHorizonEvaluateLevel(nextLv, nextLevel, x, z, heightAboveGround, normal);
            break;
        }
        return mix(vis, nextVis, blend);
    }
    return openVis;
}
// GE_SHARED_TERRAIN_SKY_VIS_END
