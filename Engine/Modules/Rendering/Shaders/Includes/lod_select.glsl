#ifndef GE_LOD_SELECT_GLSL
#define GE_LOD_SELECT_GLSL

// One instance's level policy in one slice; ViewLodPolicy fills the inputs (C++ side).
// The host includes LodSelectConstants.h first and defines ge_LodSlotThreshold, one switch point
// of its mesh row, and ge_LodIndexCount, the indices one level of its mesh row draws (a triangle
// list); the staged include tree holds no C++ header.

#ifndef GE_LOD_SELECT_CONSTANTS_H
#error "Include Rendering/Core/LodSelectConstants.h before Includes/lod_select.glsl"
#endif

const uint kMaxMeshLODs = GE_LOD_MAX_LEVELS;
const float kLodMinClipW = GE_LOD_MIN_CLIP_W;
const uint kLodFarQuadBit = GE_LOD_FAR_QUAD_BIT;
const uint kLodHistoryNear = GE_LOD_HISTORY_NEAR;
const uint kLodHistoryFar = GE_LOD_HISTORY_FAR;

// GE_SHARED_LEVEL_SCAN_BEGIN
// The level scan and the coverage it compares. The engine compiles this block as C++ too
// (ViewLodPolicy::LevelAtRadius), so float literals take the f suffix and C++ computes in float.
const uint kLodTightClassBit = GE_LOD_TIGHT_CLASS_BIT;
const uint kLodErrorOnlyShift = GE_LOD_ERROR_ONLY_SHIFT;
const uint kLodErrorOnlyMask = GE_LOD_ERROR_ONLY_MASK;
const float kLodThresholdCeil = float(GE_LOD_THRESHOLD_CEIL);
const float kLodThresholdDescendFactor = float(GE_LOD_THRESHOLD_DESCEND_FACTOR);

float ge_LodSlotThreshold(uint meshIndex, uint level);
uint ge_LodIndexCount(uint meshIndex, uint level);

// sqrt(triangles / pi) of one level: the radius, in units of 1 / sqrt(budget), at which the
// level's triangles fill its bounding disc at the density budget. Three indices per triangle.
const float kLodTrianglesOverPiPerIndex = 1.0f / (3.0f * 3.14159265f);

float ge_LodSqrtTrianglesOverPi(uint meshIndex, uint level)
{
    return sqrt(float(ge_LodIndexCount(meshIndex, level)) * kLodTrianglesOverPiPerIndex);
}

// The coverage the level scan compares. lodCoverageScale maps a culling sphere that encloses
// every level back to LOD0's metric.
float ge_LodCoverage(float sliceCoverage, float lodCoverageScale, float biasLog2)
{
    float coverage = sliceCoverage * lodCoverageScale;
    return coverage * exp2(biasLog2);
}

// The finest level that clears both its error switch point and its density need: the coarser of the two
// picks when no level draws more indices than the one before. The descend clamp runs on the error points
// only, so a density need is never halved. A flagged slot is screen-space error, converted and capped.
// The density need applies only before the error-only levels, so only an error switch point reaches one.
uint ge_ScanLOD(uint meshIndex, uint lodCount, uint lodFlags, float sseScaleCeil, float coverage,
                float sseToCoverage, float sseToCoverageTight, float densityToCoverage)
{
    float sseScale = ((lodFlags & kLodTightClassBit) != 0u) ? sseToCoverageTight : sseToCoverage;
    if (sseScaleCeil > 0.0f && sseScaleCeil < sseScale)
        sseScale = sseScaleCeil;

    uint lod = lodCount - 1u;
    uint errorOnly = (lodFlags >> kLodErrorOnlyShift) & kLodErrorOnlyMask;
    uint densityReach = lod - min(errorOnly, lod);
    float prevErrorEff = 3.402823e38f; // FLT_MAX: no predecessor
    for (uint level = 0u; level < lodCount; ++level) {
        float errorEff = ge_LodSlotThreshold(meshIndex, level);
        if ((lodFlags & (1u << level)) != 0u)
            errorEff = min(errorEff * sseScale, kLodThresholdCeil);
        if (errorEff >= prevErrorEff)
            errorEff = prevErrorEff * kLodThresholdDescendFactor;
        prevErrorEff = errorEff;
        float eff = errorEff;
        if (densityToCoverage > 0.0f && level < densityReach)
            eff = max(eff, ge_LodSqrtTrianglesOverPi(meshIndex, level) * densityToCoverage);
        if (coverage >= eff) { lod = level; break; }
    }
    return lod;
}
// GE_SHARED_LEVEL_SCAN_END

// The coverage every rule below compares: worldRadius * projScaleY / clip w, where clip w is the distance
// in a perspective slice and 1 in an orthographic slice. `eye` and `center` share one frame. The caller
// computes it only when projScaleY > 0. C++: Rendering::LodProjection::Coverage.
float ge_SliceCoverage(vec3 eye, vec3 center, float worldRadius, float projScaleY, float clipWPerDistance,
                       float clipWConstant)
{
    float clipW = max(distance(eye, center) * clipWPerDistance + clipWConstant, kLodMinClipW);
    return worldRadius * projScaleY / clipW;
}

// True when the instance is too small to draw. The bias (log2, the instance's plus the
// slice's) scales the size, so a keep-detail bias also resists the cull. 0 turns the cull off.
bool ge_SizeCulled(float sliceCoverage, float biasLog2, float cullCoverage)
{
    return cullCoverage > 0.0 && sliceCoverage * exp2(biasLog2) < cullCoverage;
}

// The coverage one sqrt(triangles / pi) of a level needs: the pixel need, or in a far cascade the
// coarser of the pixel and texel needs. 0 turns the budget off. sliceCoverage / worldRadius is
// projScaleY / clip w, so the texel need stays a coverage.
float ge_DensityToCoverage(float sliceCoverage, float worldRadius, float densityToCoverage,
                           float densityToRadius)
{
    if (densityToRadius <= 0.0 || worldRadius <= 0.0)
        return densityToCoverage;
    return max(densityToCoverage, densityToRadius * sliceCoverage / worldRadius);
}

// GE_SHARED_FAR_DECISION_BEGIN
// True when a model draws as its far form in this slice; every row of the model passes the same sphere, bias and
// far terms. The bias moves the budget edge only, so a model never goes far above its match. No far terms (0, 0) or
// a 2D view (projScaleY <= 0) is never far; the dwell band grows both edges by (1 + band) for a model that was far.
bool ge_FarDecision(float projScaleY, float sliceCoverage, float biasLog2, float densityCoverage,
                    float farDensityTerm, float pixelsToCoverage, float farMatchRadiusPx, bool prevFar, float band)
{
    if (projScaleY <= 0.0f)
        return false;
    float grow = prevFar ? 1.0f + band : 1.0f;
    float budgetEdge = farDensityTerm * densityCoverage * grow;
    float matchEdge = farMatchRadiusPx * pixelsToCoverage * grow;
    return sliceCoverage * exp2(biasLog2) < budgetEdge && sliceCoverage < matchEdge;
}

// The coverage of one match unit, the pixelsToCoverage that ge_FarDecision reads. A camera slice counts the match in
// its pixels. A directional cascade counts it in its texels (texelWorldSize > 0): a texel is texelWorldSize x
// sliceCoverage / worldRadius, so the match edge is worldRadius < farMatchRadiusPx x texelWorldSize at any eye.
float ge_FarMatchUnitToCoverage(float sliceCoverage, float worldRadius, float pixelsToCoverage, float texelWorldSize)
{
    if (texelWorldSize <= 0.0f || worldRadius <= 0.0f)
        return pixelsToCoverage;
    return texelWorldSize * sliceCoverage / worldRadius;
}
// GE_SHARED_FAR_DECISION_END

#endif
