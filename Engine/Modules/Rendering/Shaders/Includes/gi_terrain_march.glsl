// Hierarchical min/max quadtree march over the Form 1 GI terrain clipmap (GI after-release survey, trace scene).
// Includer provides GE_GIClipmapFetchBase(level, sx, sz) and GE_GIClipmapFetchMinMax(level, mip, mx, mz).
// Shared block below compiles as both GLSL and C++ (ExtractShaderBlock.cmake + GlslShim.h).

#ifndef GE_GI_TERRAIN_MARCH_GLSL
#define GE_GI_TERRAIN_MARCH_GLSL

// GE_SHARED_GI_TERRAIN_MARCH_BEGIN
const int kGE_GIClipmapMaxLevels = 9;
const int kGE_GIClipmapRes = 256;
const uint kGE_GIClipmapResMask = 255u;
const int kGE_GIClipmapMaxCells = 255;
const int kGE_GIClipmapMaxPyramidMip = 7; // pyramid mips 0..7 => block sizes 2..256
const int kGE_GIClipmapDefaultMaxMarchSteps = 160;

struct GE_GITerrainClipmapDesc
{
    int LevelCount;
    int MaxMarchSteps;
    // Per level: x = originRelX, y = originRelZ, z = texelSize, w = 1 / texelSize.
    vec4 LevelOriginRelXZTexel[9];
    // Per level: unsigned toroidal origin (OriginX & 255, OriginZ & 255).
    uint LevelStorageOriginX[9];
    uint LevelStorageOriginZ[9];
    // Curvature: x = tanOriginRelX, y = tanOriginRelZ, z = kappa (0 planar, 1/(2*R) spherical), w = planetRadius.
    vec4 CurvatureParams;
    // Orthonormal world-space tangent basis; TangentUp.w carries tanOriginRelY.
    vec4 TangentRight;
    vec4 TangentUp;
    vec4 TangentForward;
};

// Bit-level IEEE-754 finite check safe under Metal -ffast-math.
bool GE_GIClipmapIsFinite(float v)
{
    return (floatBitsToUint(v) & 0x7F800000u) != 0x7F800000u;
}

struct GE_GITerrainBaseSample
{
    float HeightWS;
    vec3 BaseColor;
    bool Valid;
};

struct GE_GITerrainMarchHit
{
    bool Hit;
    bool StepCapHit;
    float HitT;
    vec3 NormalWS;
    vec3 BaseColor;
    int HitLevel;
    int Steps;
};

GE_GITerrainBaseSample GE_GIClipmapUnpackBase(uvec2 raw)
{
    GE_GITerrainBaseSample s;
    s.HeightWS = uintBitsToFloat(raw.x);
    vec4 cv = unpackUnorm4x8(raw.y);
    s.BaseColor = vec3(cv.x, cv.y, cv.z);
    s.Valid = cv.w >= 0.5f && GE_GIClipmapIsFinite(s.HeightWS);
    return s;
}

// Minimum effective curved ray height g(t) = y(t) + kappa * ((x(t) - cx)^2 + (z(t) - cz)^2) over [t0, t1].
// With kappa >= 0, g(t) is a convex parabola opening upward with interior minimum at dtStar in [0, t1 - t0].
float GE_GIClipmapMinCurvedRayHeight(GE_GITerrainClipmapDesc desc, vec3 rayOrigin, vec3 rayDir, float t0, float t1)
{
    float y0 = rayOrigin.y + rayDir.y * t0;
    float y1 = rayOrigin.y + rayDir.y * t1;
    float kappa = desc.CurvatureParams.z;
    if (kappa <= 0.0f)
        return min(y0, y1);

    float cx = desc.CurvatureParams.x;
    float cz = desc.CurvatureParams.y;
    float dtMax = max(t1 - t0, 0.0f);
    float px = rayOrigin.x + rayDir.x * t0 - cx;
    float pz = rayOrigin.z + rayDir.z * t0 - cz;
    float qx = px + rayDir.x * dtMax;
    float qz = pz + rayDir.z * dtMax;

    float g0 = y0 + kappa * (px * px + pz * pz);
    float g1 = y1 + kappa * (qx * qx + qz * qz);
    float gMin = min(g0, g1);

    float aParab = kappa * (rayDir.x * rayDir.x + rayDir.z * rayDir.z);
    if (aParab > 1e-20f)
    {
        float bParab = rayDir.y + 2.0f * kappa * (px * rayDir.x + pz * rayDir.z);
        float dtStar = clamp(-bParab / (2.0f * aParab), 0.0f, dtMax);
        float sx = px + rayDir.x * dtStar;
        float sz = pz + rayDir.z * dtStar;
        float gStar = (y0 + rayDir.y * dtStar) + kappa * (sx * sx + sz * sz);
        gMin = min(gMin, gStar);
    }
    return gMin;
}

// Intersects a ray in XZ with [minX, maxX] x [minZ, maxZ] clamped to [tMin, tMax].
// Returns vec2(tEnter, tExit); tEnter > tExit means miss.
vec2 GE_GIClipmapIntersectBoxXZ(vec3 rayOrigin, vec3 rayDir, float minX, float minZ, float maxX, float maxZ,
                                float tMin, float tMax)
{
    float t0 = tMin;
    float t1 = tMax;

    if (abs(rayDir.x) > 1e-8f)
    {
        float invX = 1.0f / rayDir.x;
        float tx0 = (minX - rayOrigin.x) * invX;
        float tx1 = (maxX - rayOrigin.x) * invX;
        float loX = min(tx0, tx1);
        float hiX = max(tx0, tx1);
        t0 = max(t0, loX);
        t1 = min(t1, hiX);
    }
    else if (rayOrigin.x < minX || rayOrigin.x > maxX)
    {
        return vec2(1.0f, -1.0f);
    }

    if (abs(rayDir.z) > 1e-8f)
    {
        float invZ = 1.0f / rayDir.z;
        float tz0 = (minZ - rayOrigin.z) * invZ;
        float tz1 = (maxZ - rayOrigin.z) * invZ;
        float loZ = min(tz0, tz1);
        float hiZ = max(tz0, tz1);
        t0 = max(t0, loZ);
        t1 = min(t1, hiZ);
    }
    else if (rayOrigin.z < minZ || rayOrigin.z > maxZ)
    {
        return vec2(1.0f, -1.0f);
    }

    return vec2(t0, t1);
}

// Analytic bilinear surface intersection inside leaf cell (ix, iz) of level `level` over [tStart, tEnd].
GE_GITerrainMarchHit GE_GIClipmapIntersectLeafCell(GE_GITerrainClipmapDesc desc, int level, int ix, int iz,
                                                   vec3 rayOrigin, vec3 rayDir, float tStart, float tEnd)
{
    GE_GITerrainMarchHit miss;
    miss.Hit = false;
    miss.StepCapHit = false;
    miss.HitT = tEnd;
    miss.NormalWS = vec3(0.0f, 1.0f, 0.0f);
    miss.BaseColor = vec3(0.0f, 0.0f, 0.0f);
    miss.HitLevel = level;
    miss.Steps = 0;

    uint orgX = desc.LevelStorageOriginX[level];
    uint orgZ = desc.LevelStorageOriginZ[level];
    int sx0 = int((orgX + uint(ix)) & kGE_GIClipmapResMask);
    int sx1 = int((orgX + uint(ix + 1)) & kGE_GIClipmapResMask);
    int sz0 = int((orgZ + uint(iz)) & kGE_GIClipmapResMask);
    int sz1 = int((orgZ + uint(iz + 1)) & kGE_GIClipmapResMask);

    GE_GITerrainBaseSample s00 = GE_GIClipmapUnpackBase(GE_GIClipmapFetchBase(level, sx0, sz0));
    GE_GITerrainBaseSample s10 = GE_GIClipmapUnpackBase(GE_GIClipmapFetchBase(level, sx1, sz0));
    GE_GITerrainBaseSample s01 = GE_GIClipmapUnpackBase(GE_GIClipmapFetchBase(level, sx0, sz1));
    GE_GITerrainBaseSample s11 = GE_GIClipmapUnpackBase(GE_GIClipmapFetchBase(level, sx1, sz1));

    if (!s00.Valid || !s10.Valid || !s01.Valid || !s11.Valid)
        return miss;

    float cellMaxH = max(max(s00.HeightWS, s10.HeightWS), max(s01.HeightWS, s11.HeightWS));
    if (GE_GIClipmapMinCurvedRayHeight(desc, rayOrigin, rayDir, tStart, tEnd) > cellMaxH)
        return miss;

    float y0 = rayOrigin.y + rayDir.y * tStart;
    vec4 lv = desc.LevelOriginRelXZTexel[level];
    float invS = lv.w;

    float u0 = clamp((rayOrigin.x + rayDir.x * tStart - lv.x) * invS - float(ix), 0.0f, 1.0f);
    float v0 = clamp((rayOrigin.z + rayDir.z * tStart - lv.y) * invS - float(iz), 0.0f, 1.0f);
    float du = rayDir.x * invS;
    float dv = rayDir.z * invS;
    float dtMax = max(tEnd - tStart, 0.0f);

    float h00 = s00.HeightWS;
    float h10 = s10.HeightWS;
    float h01 = s01.HeightWS;
    float h11 = s11.HeightWS;
    float k10 = h10 - h00;
    float k01 = h01 - h00;
    float k11 = h00 - h10 - h01 + h11;

    float kappa = desc.CurvatureParams.z;
    float px = 0.0f;
    float pz = 0.0f;

    // f(dt) = h(u0 + du*dt, v0 + dv*dt) - (y0 + dy*dt) [= A*dt^2 + B*dt + C], with paraboloid drop when kappa > 0.
    float A = k11 * du * dv;
    float B = k10 * du + k01 * dv + k11 * (u0 * dv + v0 * du) - rayDir.y;
    float C = h00 + k10 * u0 + k01 * v0 + k11 * u0 * v0 - y0;
    if (kappa > 0.0f)
    {
        px = rayOrigin.x + rayDir.x * tStart - desc.CurvatureParams.x;
        pz = rayOrigin.z + rayDir.z * tStart - desc.CurvatureParams.y;
        float dirHorizSq = rayDir.x * rayDir.x + rayDir.z * rayDir.z;
        A = A - kappa * dirHorizSq;
        B = B - 2.0f * kappa * (px * rayDir.x + pz * rayDir.z);
        C = C - kappa * (px * px + pz * pz);
    }

    float linearAEps = kappa > 0.0f ? 1e-12f : 1e-7f;
    float linearBEps = kappa > 0.0f ? 1e-12f : 1e-8f;
    float quadQEps = kappa > 0.0f ? 1e-20f : 1e-12f;

    float hitDt = -1.0f;
    if (C >= 0.0f)
    {
        hitDt = 0.0f;
    }
    else if (abs(A) <= linearAEps)
    {
        if (B > linearBEps)
        {
            float root = -C / B;
            if (GE_GIClipmapIsFinite(root) && root >= 0.0f && root <= dtMax)
                hitDt = root;
        }
    }
    else
    {
        float disc = B * B - 4.0f * A * C;
        if (GE_GIClipmapIsFinite(disc) && disc >= 0.0f)
        {
            // Numerically stable Citardauq form avoids cancellation when |4*A*C| << B^2 (Earth-scale curvature).
            float sDisc = sqrt(disc);
            float q = -0.5f * (B + (B >= 0.0f ? sDisc : -sDisc));
            if (GE_GIClipmapIsFinite(q) && abs(q) > quadQEps)
            {
                float r0 = q / A;
                float r1 = C / q;
                if (GE_GIClipmapIsFinite(r0) && r0 >= 0.0f && r0 <= dtMax)
                    hitDt = r0;
                if (GE_GIClipmapIsFinite(r1) && r1 >= 0.0f && r1 <= dtMax && (hitDt < 0.0f || r1 < hitDt))
                    hitDt = r1;
            }
        }
    }

    // Catch boundary sign flips where floating-point rounding places the root just past dtMax.
    if (hitDt < 0.0f)
    {
        float fEnd = (A * dtMax + B) * dtMax + C;
        if (GE_GIClipmapIsFinite(fEnd) && fEnd >= 0.0f)
            hitDt = dtMax;
    }

    if (hitDt < 0.0f)
        return miss;

    float uHit = clamp(u0 + du * hitDt, 0.0f, 1.0f);
    float vHit = clamp(v0 + dv * hitDt, 0.0f, 1.0f);
    float dhDx = (k10 * (1.0f - vHit) + (h11 - h01) * vHit) * invS;
    float dhDz = (k01 * (1.0f - uHit) + (h11 - h10) * uHit) * invS;

    vec3 normalWS = normalize(vec3(-dhDx, 1.0f, -dhDz));
    if (kappa > 0.0f)
    {
        float hitXRel = px + rayDir.x * hitDt;
        float hitZRel = pz + rayDir.z * hitDt;
        vec3 normalTan = normalize(vec3(-dhDx + 2.0f * kappa * hitXRel, 1.0f, -dhDz + 2.0f * kappa * hitZRel));
        vec3 tanRight = vec3(desc.TangentRight.x, desc.TangentRight.y, desc.TangentRight.z);
        vec3 tanUp = vec3(desc.TangentUp.x, desc.TangentUp.y, desc.TangentUp.z);
        vec3 tanForward = vec3(desc.TangentForward.x, desc.TangentForward.y, desc.TangentForward.z);
        normalWS = normalize(tanRight * normalTan.x + tanUp * normalTan.y + tanForward * normalTan.z);
    }

    vec3 col0 = mix(s00.BaseColor, s10.BaseColor, uHit);
    vec3 col1 = mix(s01.BaseColor, s11.BaseColor, uHit);

    GE_GITerrainMarchHit outHit;
    outHit.Hit = true;
    outHit.StepCapHit = false;
    outHit.HitT = tStart + hitDt;
    outHit.NormalWS = normalWS;
    outHit.BaseColor = mix(col0, col1, vHit);
    outHit.HitLevel = level;
    outHit.Steps = 0;
    return outHit;
}

// Hierarchical min/max quadtree march across nested clipmap levels L0..L(LevelCount-1).
// Exhausting MaxMarchSteps returns a conservative dark hit so grazing cliffs never leak light.
GE_GITerrainMarchHit GE_GITerrainMarch(GE_GITerrainClipmapDesc desc, vec3 rayOrigin, vec3 rayDir, float tMin,
                                       float tMax)
{
    GE_GITerrainMarchHit result;
    result.Hit = false;
    result.StepCapHit = false;
    result.HitT = tMax;
    result.NormalWS = vec3(0.0f, 1.0f, 0.0f);
    result.BaseColor = vec3(0.0f, 0.0f, 0.0f);
    result.HitLevel = -1;
    result.Steps = 0;

    int levelCount = clamp(desc.LevelCount, 0, kGE_GIClipmapMaxLevels);
    if (levelCount <= 0 || !GE_GIClipmapIsFinite(tMin) || !GE_GIClipmapIsFinite(tMax) || tMax <= tMin)
        return result;
    if (!GE_GIClipmapIsFinite(rayOrigin.x) || !GE_GIClipmapIsFinite(rayOrigin.y) || !GE_GIClipmapIsFinite(rayOrigin.z) ||
        !GE_GIClipmapIsFinite(rayDir.x) || !GE_GIClipmapIsFinite(rayDir.y) || !GE_GIClipmapIsFinite(rayDir.z))
        return result;

    float kappa = desc.CurvatureParams.z;
    if (!GE_GIClipmapIsFinite(kappa) || kappa < 0.0f)
        return result;

    bool isCurved = kappa > 0.0f;
    vec3 marchOrigin = rayOrigin;
    vec3 marchDir = rayDir;
    if (isCurved)
    {
        if (!GE_GIClipmapIsFinite(desc.CurvatureParams.x) || !GE_GIClipmapIsFinite(desc.CurvatureParams.y) ||
            !GE_GIClipmapIsFinite(desc.TangentUp.w))
            return result;
        vec3 tanRight = vec3(desc.TangentRight.x, desc.TangentRight.y, desc.TangentRight.z);
        vec3 tanUp = vec3(desc.TangentUp.x, desc.TangentUp.y, desc.TangentUp.z);
        vec3 tanForward = vec3(desc.TangentForward.x, desc.TangentForward.y, desc.TangentForward.z);
        marchOrigin = vec3(dot(rayOrigin, tanRight), dot(rayOrigin, tanUp) - desc.TangentUp.w,
                           dot(rayOrigin, tanForward));
        marchDir = vec3(dot(rayDir, tanRight), dot(rayDir, tanUp), dot(rayDir, tanForward));
        if (!GE_GIClipmapIsFinite(marchOrigin.x) || !GE_GIClipmapIsFinite(marchOrigin.y) ||
            !GE_GIClipmapIsFinite(marchOrigin.z) || !GE_GIClipmapIsFinite(marchDir.x) ||
            !GE_GIClipmapIsFinite(marchDir.y) || !GE_GIClipmapIsFinite(marchDir.z))
            return result;
    }

    // Clip ray to outermost level's valid cell footprint.
    vec4 outerLv = desc.LevelOriginRelXZTexel[levelCount - 1];
    float outerSpan = float(kGE_GIClipmapMaxCells) * outerLv.z;
    vec2 outerHit = GE_GIClipmapIntersectBoxXZ(marchOrigin, marchDir, outerLv.x, outerLv.y, outerLv.x + outerSpan,
                                              outerLv.y + outerSpan, tMin, tMax);
    if (outerHit.x > outerHit.y)
        return result;

    float t = outerHit.x;
    float tEndAll = outerHit.y;
    int maxSteps = desc.MaxMarchSteps > 0 ? desc.MaxMarchSteps : kGE_GIClipmapDefaultMaxMarchSteps;
    int steps = 0;

    // A ray can cross at most 2 * LevelCount level boundaries (descending inward then ascending outward).
    for (int transition = 0; transition < 24 && t < tEndAll - max(1e-4f, 1e-5f * abs(t)); ++transition)
    {
        int activeLevel = -1;
        float tLevelLimit = tEndAll;
        for (int lvIdx = 0; lvIdx < levelCount; ++lvIdx)
        {
            vec4 lv = desc.LevelOriginRelXZTexel[lvIdx];
            float span = float(kGE_GIClipmapMaxCells) * lv.z;
            float levelEps = max(1e-4f * lv.z, 1e-5f * abs(t));
            vec2 boxT = GE_GIClipmapIntersectBoxXZ(marchOrigin, marchDir, lv.x, lv.y, lv.x + span, lv.y + span, t, tEndAll);
            if (boxT.x <= t + levelEps && boxT.y > t + levelEps)
            {
                activeLevel = lvIdx;
                tLevelLimit = boxT.y;
                break;
            }
        }
        if (activeLevel < 0)
            break;

        // If heading inward toward a finer level, stop at its exact entry so we switch down to finer detail.
        if (activeLevel > 0)
        {
            vec4 innerLv = desc.LevelOriginRelXZTexel[activeLevel - 1];
            float innerSpan = float(kGE_GIClipmapMaxCells) * innerLv.z;
            float innerEps = max(1e-4f * innerLv.z, 1e-5f * abs(t));
            vec2 innerT = GE_GIClipmapIntersectBoxXZ(marchOrigin, marchDir, innerLv.x, innerLv.y, innerLv.x + innerSpan,
                                                     innerLv.y + innerSpan, t, tLevelLimit);
            if (innerT.x > t + innerEps && innerT.x < innerT.y)
                tLevelLimit = min(tLevelLimit, innerT.x);
        }

        vec4 lv = desc.LevelOriginRelXZTexel[activeLevel];
        float s = lv.z;
        float invS = lv.w;
        uint orgX = desc.LevelStorageOriginX[activeLevel];
        uint orgZ = desc.LevelStorageOriginZ[activeLevel];
        int mipLevel = 4; // start at 16x16 cell block (pyramid mip 3)

        while (t < tLevelLimit - max(1e-4f * s, 1e-5f * abs(t)))
        {
            if (steps >= maxSteps)
            {
                result.Hit = true;
                result.StepCapHit = true;
                result.HitT = t;
                result.NormalWS = isCurved
                                      ? normalize(vec3(desc.TangentUp.x, desc.TangentUp.y, desc.TangentUp.z))
                                      : vec3(0.0f, 1.0f, 0.0f);
                result.BaseColor = vec3(0.0f, 0.0f, 0.0f);
                result.HitLevel = activeLevel;
                result.Steps = steps;
                return result;
            }
            steps = steps + 1;

            // Sample slightly forward into the next cell; clamp inward boundary faces so grazing rays never leak.
            float stepEps = max(1e-4f * s, 1e-5f * abs(t));
            float tProbe = min(t + stepEps, tLevelLimit);
            float gx = (marchOrigin.x + marchDir.x * tProbe - lv.x) * invS;
            float gz = (marchOrigin.z + marchDir.z * tProbe - lv.y) * invS;
            int ix = int(floor(gx));
            int iz = int(floor(gz));
            if (ix >= kGE_GIClipmapMaxCells && marchDir.x <= 0.0f)
                ix = kGE_GIClipmapMaxCells - 1;
            else if (ix < 0 && marchDir.x >= 0.0f)
                ix = 0;
            if (iz >= kGE_GIClipmapMaxCells && marchDir.z <= 0.0f)
                iz = kGE_GIClipmapMaxCells - 1;
            else if (iz < 0 && marchDir.z >= 0.0f)
                iz = 0;
            if (ix < 0 || ix >= kGE_GIClipmapMaxCells || iz < 0 || iz >= kGE_GIClipmapMaxCells)
                break;

            float minGx = float(ix);
            float maxGx = float(ix + 1);
            float minGz = float(iz);
            float maxGz = float(iz + 1);
            int mx = 0;
            int mz = 0;
            if (mipLevel > 0)
            {
                uint sx = (orgX + uint(ix)) & kGE_GIClipmapResMask;
                uint sz = (orgZ + uint(iz)) & kGE_GIClipmapResMask;
                uint shift = uint(mipLevel);
                uint blockSize = 1u << shift;
                uint blockMask = blockSize - 1u;
                int offX = int(sx & blockMask);
                int offZ = int(sz & blockMask);
                minGx = max(0.0f, float(ix - offX));
                maxGx = min(float(kGE_GIClipmapMaxCells), float(ix - offX) + float(blockSize));
                minGz = max(0.0f, float(iz - offZ));
                maxGz = min(float(kGE_GIClipmapMaxCells), float(iz - offZ) + float(blockSize));
                mx = int(sx >> shift);
                mz = int(sz >> shift);
            }

            float tCellExit = tLevelLimit;
            if (abs(marchDir.x) > 1e-8f)
            {
                float bx = marchDir.x > 0.0f ? maxGx : minGx;
                float tx = (lv.x + bx * s - marchOrigin.x) / marchDir.x;
                if (tx > t)
                    tCellExit = min(tCellExit, tx);
            }
            if (abs(marchDir.z) > 1e-8f)
            {
                float bz = marchDir.z > 0.0f ? maxGz : minGz;
                float tz = (lv.y + bz * s - marchOrigin.z) / marchDir.z;
                if (tz > t)
                    tCellExit = min(tCellExit, tz);
            }

            float tNext = tCellExit > t ? tCellExit : min(t + stepEps, tLevelLimit);

            if (mipLevel > 0)
            {
                vec2 minMax = GE_GIClipmapFetchMinMax(activeLevel, mipLevel - 1, mx, mz);
                bool emptyBlock =
                    minMax.x > minMax.y || !GE_GIClipmapIsFinite(minMax.x) || !GE_GIClipmapIsFinite(minMax.y);
                bool aboveBlock = GE_GIClipmapMinCurvedRayHeight(desc, marchOrigin, marchDir, t, tNext) > minMax.y;
                if (emptyBlock || aboveBlock)
                {
                    t = tNext;
                    mipLevel = min(mipLevel + 1, kGE_GIClipmapMaxPyramidMip + 1);
                }
                else
                {
                    mipLevel = mipLevel - 1;
                }
            }
            else
            {
                GE_GITerrainMarchHit cellHit =
                    GE_GIClipmapIntersectLeafCell(desc, activeLevel, ix, iz, marchOrigin, marchDir, t, tNext);
                if (cellHit.Hit)
                {
                    cellHit.Steps = steps;
                    return cellHit;
                }
                t = tNext;
                mipLevel = 1;
            }
        }

        t = tLevelLimit;
    }

    result.Steps = steps;
    return result;
}
// GE_SHARED_GI_TERRAIN_MARCH_END

#endif // GE_GI_TERRAIN_MARCH_GLSL
