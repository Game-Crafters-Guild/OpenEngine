// Terrain SURFACE RULES on the GPU: the twin of TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h
// (the row evaluator) and of TerrainECS/TerrainSplatComposite.h (the splat write),
// so the GPU splat bake produces the same bytes the CPU bake would.
//
// The two arms are held together by a test, not by care: the marked blocks below are
// extracted verbatim at build time (cmake/ExtractShaderBlock.cmake) and compiled as C++
// through GlslShim.h by TerrainSurfaceRuleGpuParityTests, which sweeps them against the
// C++ headers. An edit here is an edit to what that gate measures.
//
// UNITS AND CONVENTIONS — the rule vocabulary has two units for slope and one for
// height, and reading a band in the wrong one silently moves a material:
//
//   SlopeDegrees      the true surface angle from horizontal, [0, 90], measured from the
//                     gradient with height taken back into METRES.
//   SlopeNormalized   `1 - max(N.y, 0)` off the heightfield's own normal, [0, 1]. NOT a
//                     geometric cosine and NOT SlopeDegrees rescaled: that normal comes
//                     from heights normalized to [0, 1] against metre spacing, so the
//                     quantity is squashed by the terrain's HeightScale, so a threshold in
//                     it is not a fixed angle. Prefer SlopeDegrees.
//   HeightMeters      meters above the terrain's base: the normalized height sample times
//                     HeightScale. NOT world-space Y: the terrain entity's own Y
//                     translation is not folded in, matching the other modifier effects.
//   Noise             the terrain's own gradient-noise basis at ONE octave, remapped to
//                     [0, 1].
//
// FalloffCurve defaults to CLAMPED LINEAR — a band's edge is exactly as soft as its
// authored Feather. Smoothstep is the optional member: softer corners.
//
// SPLAT CHANNELS ARE CARRIED AS BYTES IN [0, 255], as floats. The CPU bake writes uint8
// and every following row reads those bytes back, so a row's input is the previous row's
// QUANTIZED output. Mirroring that round trip is what makes the two arms comparable byte
// for byte rather than approximately.
//
// The includer sets GE_SURFACE_RULES_BIND_BUFFERS to also get the row/condition SSBOs and
// the two functions that read them; without it only the types and the pure maths appear,
// which is what the height kernel variant needs.

#ifndef GE_TERRAIN_SURFACE_RULES_DECLARED
#define GE_TERRAIN_SURFACE_RULES_DECLARED

// GE_SURFACE_RULE_TYPES_BEGIN
// Condition kinds — mirror Components::TerrainRuleConditionKind's VALUES, which the
// scene file stores; renumbering either side silently re-reads authored bands.
const uint GE_RULE_KIND_SLOPE_DEGREES     = 0u;
const uint GE_RULE_KIND_SLOPE_NORMALIZED  = 1u;
const uint GE_RULE_KIND_HEIGHT_METERS     = 2u;
const uint GE_RULE_KIND_NOISE             = 4u;

// Mirror Components::TerrainRuleFalloffCurve.
const uint GE_RULE_CURVE_CLAMPED_LINEAR = 0u;
const uint GE_RULE_CURVE_SMOOTHSTEP     = 1u;

// The volume scope a row inherits. Circle/Rectangle mirror the packer's
// Components::TerrainModifierShape ids; Global is TerrainVolumeShape::Global, which has no
// TerrainModifierShape member and so gets its own id here rather than a footprint.
const uint GE_RULE_SHAPE_CIRCLE    = 0u;
const uint GE_RULE_SHAPE_RECTANGLE = 1u;
const uint GE_RULE_SHAPE_GLOBAL    = 2u;

// Components::kMaxTerrainRuleConditions. A packed row whose count exceeds it is capped
// here exactly as the CPU evaluator caps it, so an over-cap row degrades the same way on
// both arms instead of reading a neighbour's condition.
const uint GE_MAX_RULE_CONDITIONS = 4u;

// std430 twin of Components::TerrainRuleCondition. 32 bytes, all scalars.
struct GESurfaceRuleCondition
{
    uint  Kind;
    uint  Curve;
    float Min;
    float Max;
    float Feather;
    float NoiseFrequency;
    uint  NoiseSeed;
    uint  Pad0;
};

// std430 twin of one authored row PLUS the scope it was authored inside: the CPU
// multiplies the volume's shape weight into every row, so a flattened row carries its
// volume's framing rather than pointing at a second table.
//
// Conditions live in their OWN buffer, addressed by ConditionBase, and are never an array
// member here. A dynamically indexed array inside a struct copied out of an SSBO makes
// glslang emit a whole-struct per-invocation scratch copy — the %indexable spill this
// codebase has paid for before. 80 bytes, all scalars.
struct GESurfaceRule
{
    uint  MaterialSlot;    // splat channel, already clamped by the packer
    float Strength;
    uint  Replace;         // bool: 0 accumulate + renormalize, 1 lerp toward the pure material
    uint  ConditionCount;

    uint  ConditionBase;   // first condition index in the condition buffer
    uint  Shape;           // GE_RULE_SHAPE_*
    float CenterX;
    float CenterZ;

    float Yaw;             // the entity's yaw in radians: +yaw sends +Z toward +X
    float Radius;
    float RectHalfX;
    float RectHalfZ;

    float Falloff;         // outward half of the shape ramp, metres
    float FalloffInward;   // inward half, metres
    float VolumeWeight;    // the volume's master strength
    uint  HasOwnFrame;     // 1 when the Own fields hold the volume's own frame

    float OwnCenterX;      // the center in the volume's own frame, read past the near band
    float OwnCenterZ;
    int   OwnSectorX;      // that frame's world sector
    int   OwnSectorZ;
};

// A texel's measurements — the twin of TerrainECS::TerrainRuleSample. Computed once per
// texel and reused by every row and condition that reads them.
struct GESurfaceRuleSample
{
    float SlopeNormalized;
    float SlopeDegrees;
    float HeightMeters;
    float WorldX;          // the texel in the bake frame
    float WorldZ;
    float NoiseAnchorX;    // the bake frame's anchor: the noise reads it with the texel's frame position
    float NoiseAnchorZ;
};
// GE_SURFACE_RULE_TYPES_END

// GE_SURFACE_RULE_MATH_BEGIN
// ---- Noise basis (mirror GradientNoise2D in Engine/Modules/Noise) ------------

uint GE_GradHash(int ix, int iz, uint seed)
{
    uint h = uint(ix) * 374761393u + uint(iz) * 668265263u + seed;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return h ^ (h >> 16u);
}

float GE_Grad(uint h, float dx, float dz)
{
    uint q = h & 3u;
    if (q == 0u) return  dx + dz;
    if (q == 1u) return -dx + dz;
    if (q == 2u) return  dx - dz;
    return -dx - dz;
}

// One axis of a lattice coordinate: the cell and the fraction in it (mirror NoiseLatticeAxis).
struct GENoiseLatticeAxis
{
    int   Cell;
    float Fraction;
};

// A point on the lattice in cells: a base cell plus a 32-bit offset per axis (mirror NoiseLatticeCoordinate2D).
struct GENoiseLatticeCoordinate
{
    int   BaseCellX;
    int   BaseCellZ;
    float OffsetX;
    float OffsetZ;
};

// anchor * cellsPerMeter split exactly into its cell (modulo 2^32) and its fraction cut to 24 bits (mirror
// SplitAnchorCells, bit for bit). The 64-bit product is the two's complement pair (high, low).
GENoiseLatticeAxis GE_NoiseAnchorCells(float anchor, float cellsPerMeter)
{
    GENoiseLatticeAxis axis;
    axis.Cell = 0;
    axis.Fraction = 0.0f;
    // IEEE 754 binary32: a normal value is its 24-bit significand times 2^(exponent - 127 - 23).
    const uint kStoredBits = 23u;
    const int kExponentBias = 127;
    const uint kExponentMask = 0xFFu;
    const uint kStoredMask = 0x7FFFFFu;
    const uint kHiddenBit = 0x800000u;
    const int kInfiniteExponent = 0xFF;
    const int kFractionBits = 24;
    const float kFractionUnit = 1.0f / 16777216.0f; // 2^-kFractionBits
    const int kMaxShift = 63;
    const int kWordBits = 32;
    uint anchorBits = floatBitsToUint(anchor);
    uint frequencyBits = floatBitsToUint(cellsPerMeter);
    int anchorExponent = int((anchorBits >> kStoredBits) & kExponentMask);
    int frequencyExponent = int((frequencyBits >> kStoredBits) & kExponentMask);
    if (anchorExponent == 0 || anchorExponent == kInfiniteExponent || frequencyExponent == 0 ||
        frequencyExponent == kInfiniteExponent)
        return axis;
    int anchorSignificand = int((anchorBits & kStoredMask) | kHiddenBit);
    int frequencySignificand = int((frequencyBits & kStoredMask) | kHiddenBit);
    if (((anchorBits ^ frequencyBits) >> 31u) != 0u)
        anchorSignificand = -anchorSignificand;
    int high;
    int low;
    imulExtended(anchorSignificand, frequencySignificand, high, low);
    uint lowBits = uint(low);
    // The product in units of 2^-24 cells is (high, low) * 2^shift; the arithmetic right shift floors it.
    int shift = anchorExponent + frequencyExponent - 2 * (kExponentBias + int(kStoredBits)) + kFractionBits;
    if (shift > 0)
    {
        int count = min(shift, kMaxShift);
        if (count >= kWordBits)
        {
            high = int(lowBits << uint(count - kWordBits));
            lowBits = 0u;
        }
        else
        {
            high = (high << count) | int(lowBits >> uint(kWordBits - count));
            lowBits = lowBits << uint(count);
        }
    }
    else if (shift < 0)
    {
        int count = min(-shift, kMaxShift);
        if (count >= kWordBits)
        {
            lowBits = uint(high >> (count - kWordBits));
            high = high >> (kWordBits - 1);
        }
        else
        {
            lowBits = (lowBits >> uint(count)) | (uint(high) << uint(kWordBits - count));
            high = high >> count;
        }
    }
    axis.Cell = int((lowBits >> uint(kFractionBits)) | (uint(high) << uint(kWordBits - kFractionBits)));
    axis.Fraction = float(lowBits & ((1u << uint(kFractionBits)) - 1u)) * kFractionUnit;
    return axis;
}

// The coordinate (anchor + point) * cellsPerMeter: the anchor's cells exactly, the offset rounded once
// (mirror NoiseLatticeCoordinate2D::FromFramePoint). An anchor of 0 gives the offset point * cellsPerMeter.
GENoiseLatticeCoordinate GE_NoiseLatticeCoordinate(float anchorX, float anchorZ, float x, float z, float cellsPerMeter)
{
    GENoiseLatticeAxis anchorCellsX = GE_NoiseAnchorCells(anchorX, cellsPerMeter);
    GENoiseLatticeAxis anchorCellsZ = GE_NoiseAnchorCells(anchorZ, cellsPerMeter);
    GENoiseLatticeCoordinate c;
    c.BaseCellX = anchorCellsX.Cell;
    c.BaseCellZ = anchorCellsZ.Cell;
    c.OffsetX = fma(x, cellsPerMeter, anchorCellsX.Fraction);
    c.OffsetZ = fma(z, cellsPerMeter, anchorCellsZ.Fraction);
    return c;
}

// The cell of `offset` cells past `base`, modulo 2^32, and the fraction in it (mirror LocateLatticeAxis).
GENoiseLatticeAxis GE_LocateLatticeAxis(int base, float offset)
{
    float whole = floor(offset);
    GENoiseLatticeAxis axis;
    axis.Cell = int(uint(base) + uint(int(whole)));
    axis.Fraction = offset - whole;
    return axis;
}

float GE_GradientNoise2D(GENoiseLatticeCoordinate c, uint seed)
{
    GENoiseLatticeAxis axisX = GE_LocateLatticeAxis(c.BaseCellX, c.OffsetX);
    GENoiseLatticeAxis axisZ = GE_LocateLatticeAxis(c.BaseCellZ, c.OffsetZ);
    int ix = axisX.Cell;
    int iz = axisZ.Cell;
    int ix1 = int(uint(ix) + 1u);
    int iz1 = int(uint(iz) + 1u);
    float fx = axisX.Fraction;
    float fz = axisZ.Fraction;

    float u = fx * fx * fma(-2.0f, fx, 3.0f);
    float v = fz * fz * fma(-2.0f, fz, 3.0f);

    float n00 = GE_Grad(GE_GradHash(ix,  iz,  seed), fx,        fz);
    float n10 = GE_Grad(GE_GradHash(ix1, iz,  seed), fx - 1.0f, fz);
    float n01 = GE_Grad(GE_GradHash(ix,  iz1, seed), fx,        fz - 1.0f);
    float n11 = GE_Grad(GE_GradHash(ix1, iz1, seed), fx - 1.0f, fz - 1.0f);

    float nx0 = fma(u, n10 - n00, n00);
    float nx1 = fma(u, n11 - n01, n01);
    return fma(v, nx1 - nx0, nx0);
}

// The field a Noise condition bands (mirror SurfaceRuleNoiseSample): ONE octave at unit
// amplitude, remapped from roughly [-1, 1] into [0, 1] so a band has a fixed domain. A
// second scale is a second condition, not a second octave. The point is the frame's anchor
// and the position in the frame.
float GE_SurfaceRuleNoise(float anchorX, float anchorZ, float x, float z, float frequency, uint seed)
{
    GENoiseLatticeCoordinate c = GE_NoiseLatticeCoordinate(anchorX, anchorZ, x, z, frequency);
    return clamp(fma(0.5f, GE_GradientNoise2D(c, seed), 0.5f), 0.0f, 1.0f);
}

// ---- Row maths (mirror TerrainSurfaceRuleEval.h) -----------------------------

// Build a texel's measurements from what the bake already has in hand (mirror
// MakeTerrainRuleSample).
GESurfaceRuleSample GE_MakeSurfaceRuleSample(float normalX, float normalY, float normalZ,
                                             float sampleHeight, float heightScale,
                                             float noiseAnchorX, float noiseAnchorZ,
                                             float worldX, float worldZ)
{
    GESurfaceRuleSample s;
    s.SlopeNormalized = 1.0f - max(normalY, 0.0f);
    // normalY is strictly positive (it is 1 before normalizing), so the reciprocal is safe.
    float invY = 1.0f / normalY;
    float gradX = -normalX * invY * heightScale;
    float gradZ = -normalZ * invY * heightScale;
    s.SlopeDegrees = atan(sqrt(gradX * gradX + gradZ * gradZ)) * (180.0f / 3.14159265f);
    // Terrain-local meters: the normalized sample scaled back up, with no terrain entity
    // translation folded in.
    s.HeightMeters = sampleHeight * heightScale;
    s.WorldX = worldX;
    s.WorldZ = worldZ;
    s.NoiseAnchorX = noiseAnchorX;
    s.NoiseAnchorZ = noiseAnchorZ;
    return s;
}

// The condition's own measurement, in the unit its kind names. Noise is absent: it is the
// one kind that needs a field sampled at (X, Z) rather than a value the texel carries.
float GE_SurfaceRuleConditionValue(uint kind, GESurfaceRuleSample s)
{
    if (kind == GE_RULE_KIND_SLOPE_NORMALIZED)  return s.SlopeNormalized;
    if (kind == GE_RULE_KIND_SLOPE_DEGREES)     return s.SlopeDegrees;
    if (kind == GE_RULE_KIND_HEIGHT_METERS)     return s.HeightMeters;
    return 0.0f;
}

// Ramp shape across an already-clamped [0, 1] edge parameter.
float GE_SurfaceRuleCurve(uint curve, float t)
{
    if (curve == GE_RULE_CURVE_SMOOTHSTEP)
        return t * t * (3.0f - 2.0f * t);
    return t;
}

// Weight [0, 1] for one condition given its already-measured value.
//
// 1 inside [Min, Max]; outside, a ramp of width Feather down to 0. Feather 0 is a hard
// edge. A degenerate band (Min == Max) is therefore a symmetric peak, and an inverted band
// (Min > Max) has no plateau — only the two ramps.
float GE_SurfaceRuleConditionWeight(GESurfaceRuleCondition c, float value)
{
    if (value >= c.Min && value <= c.Max)
        return 1.0f;
    if (c.Feather <= 0.0f)
        return 0.0f;

    float distance = (value < c.Min) ? (c.Min - value) : (value - c.Max);
    float t = clamp(1.0f - distance / c.Feather, 0.0f, 1.0f);
    return GE_SurfaceRuleCurve(c.Curve, t);
}

// Mirror kSurfaceRuleBorderWidthMeters.
const float GE_SURFACE_RULE_BORDER_WIDTH_METERS = 2.0f;

// Mirror kSurfaceRuleBorderRadiusBound: 2^24 keeps 2r + 1 an int32.
const float GE_SURFACE_RULE_BORDER_RADIUS_BOUND = 16777216.0f;

// Samples a row's border box reaches past its texel along an axis of `spacingMeters` (mirror
// SurfaceRuleBorderRadius): 0 where one sample is already half the border width or more.
uint GE_SurfaceRuleBorderRadius(float spacingMeters)
{
    if (!(spacingMeters > 0.0f))
        return 0u;
    float reach = floor(GE_SURFACE_RULE_BORDER_WIDTH_METERS / (2.0f * spacingMeters));
    return uint(clamp(reach, 0.0f, GE_SURFACE_RULE_BORDER_RADIUS_BOUND));
}

// Mirror kSurfaceRuleBoxWeightScale and SurfaceRuleBoxWeightBits: a weight in [0, 1] as the
// integer the border box sums, so the sum is exact in any order.
const float GE_SURFACE_RULE_BOX_WEIGHT_SCALE = 1048576.0f;

// Mirror kSurfaceRuleBoxHighWordScale: the value of the high word of a box sum, 2^32.
const float GE_SURFACE_RULE_BOX_HIGH_WORD_SCALE = 4294967296.0f;

uint GE_SurfaceRuleBoxWeightBits(float weight)
{
    return uint(clamp(weight, 0.0f, 1.0f) * GE_SURFACE_RULE_BOX_WEIGHT_SCALE + 0.5f);
}

// One condition folded into a row's running product — the AND, which is a MULTIPLY.
float GE_AccumulateSurfaceRuleCondition(float weight, GESurfaceRuleCondition c,
                                        GESurfaceRuleSample s)
{
    float value = (c.Kind == GE_RULE_KIND_NOISE)
        ? GE_SurfaceRuleNoise(s.NoiseAnchorX, s.NoiseAnchorZ, s.WorldX, s.WorldZ, c.NoiseFrequency, c.NoiseSeed)
        : GE_SurfaceRuleConditionValue(c.Kind, s);
    return weight * GE_SurfaceRuleConditionWeight(c, value);
}

// ---- Volume scope (mirror ShapeFalloffWeight + ComputeWeight) ----------------

// Shape weight [0, 1] for a sample `distFromEdge` metres from the edge, POSITIVE INSIDE.
// `falloff` and `falloffInward` are the two halves of ONE ramp, evaluated from a single
// normalized parameter so they cannot disagree at the edge they share.
//
// NOTE for anyone extending the height kernel: this is the COMPLETE ramp, unlike the
// height variant's ComputeWeight, which implements the outward half only. That asymmetry
// is load-bearing there — PackModifiersForGpuBake refuses a bake whose volume has an
// inward feather precisely because the height kernel cannot express it. Wiring this
// function into the height path without relaxing that refusal changes nothing; relaxing
// the refusal without wiring it in breaks height parity.
float GE_ShapeFalloffWeight(float distFromEdge, float falloff, float falloffInward)
{
    if (falloff > 0.0f && falloffInward > 0.0f)
    {
        float t = clamp((distFromEdge + falloff) / (falloff + falloffInward), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }
    if (distFromEdge <= 0.0f)
    {
        if (falloff <= 0.0f)
            return 0.0f;
        float t = clamp(1.0f + distFromEdge / falloff, 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }
    if (falloffInward <= 0.0f)
        return 1.0f;
    float t = clamp(distFromEdge / falloffInward, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// The scope weight a row inherits from its volume. A GLOBAL volume has no edge, so no
// ramp: it contributes its master strength at every sample, and both falloffs are ignored
// rather than applied to a boundary that does not exist.
float GE_SurfaceRuleShapeWeight(GESurfaceRule r, float worldX, float worldZ)
{
    if (r.Shape == GE_RULE_SHAPE_GLOBAL)
        return r.VolumeWeight;

    float dx = worldX - r.CenterX;
    float dz = worldZ - r.CenterZ;
    float distFromEdge;
    if (r.Shape == GE_RULE_SHAPE_CIRCLE)
    {
        float dist = sqrt(dx * dx + dz * dz);
        distFromEdge = r.Radius - dist;
    }
    else
    {
        // The sample in the entity's frame: +yaw sends +Z toward +X (YawRotation::ToLocal).
        float c = cos(r.Yaw);
        float s = sin(r.Yaw);
        float lx = abs(c * dx - s * dz);
        float lz = abs(s * dx + c * dz);
        distFromEdge = min(r.RectHalfX - lx, r.RectHalfZ - lz);
    }
    return GE_ShapeFalloffWeight(distFromEdge, r.Falloff, r.FalloffInward) * r.VolumeWeight;
}

// ---- Splat write (mirror CompositeSplatTexel) --------------------------------

// Writes one material's weight into a texel of byte channels [0, 255] held as floats. `replace` false adds the
// weight and scales a sum over 1 down, the lost bytes on the largest channel; true lerps every channel toward the
// material. The uint conversion truncates as the CPU's static_cast<uint8> does: a round is one byte off.
vec4 GE_CompositeSplatTexel(vec4 pixel, uint layerIdx, float weight, bool replace)
{
    int layer = int(layerIdx);

    if (replace)
    {
        // An all-zero texel is the implicit base: the first material at 255.
        vec4 base = pixel;
        if (weight > 0.0f && pixel[0] == 0.0f && pixel[1] == 0.0f && pixel[2] == 0.0f
            && pixel[3] == 0.0f)
            base[0] = 255.0f;

        vec4 replaced = vec4(0.0f);
        for (int i = 0; i < 4; ++i)
        {
            float target = (i == layer) ? 255.0f : 0.0f;
            replaced[i] = float(uint(clamp(base[i] * (1.0f - weight) + target * weight,
                                           0.0f, 255.0f)));
        }
        return replaced;
    }

    // Whether to scale down is decided on the bytes, so a zero weight leaves a full texel exactly as it is.
    uint bytesBefore = uint(pixel[0]) + uint(pixel[1]) + uint(pixel[2]) + uint(pixel[3]);
    bool scaleDown = float(bytesBefore) + weight * 255.0f > 255.0f;
    vec4 weights = vec4(0.0f);
    for (int i = 0; i < 4; ++i)
        weights[i] = pixel[i] / 255.0f;

    weights[layer] += weight;

    float total = 0.0f;
    for (int i = 0; i < 4; ++i)
        total += weights[i];

    float divisor = scaleDown ? max(total, 1.0f) : 1.0f;
    vec4 composited = vec4(0.0f);
    uint sum = 0u;
    int largest = 0;
    for (int i = 0; i < 4; ++i)
    {
        composited[i] = float(uint(clamp(weights[i] / divisor * 255.0f, 0.0f, 255.0f)));
        sum += uint(composited[i]);
        if (composited[i] > composited[largest])
            largest = i;
    }
    if (scaleDown && sum < 255u)
        composited[largest] += float(255u - sum);
    return composited;
}

// Give the uncovered remainder of a written splat texel to channel 0 (mirror FillSplatRemainder).
// An all-zero texel stays zero: it is the unbaked base.
vec4 GE_FillSplatRemainder(vec4 pixel)
{
    uint sum = uint(pixel[0]) + uint(pixel[1]) + uint(pixel[2]) + uint(pixel[3]);
    if (sum > 0u && sum < 255u)
        pixel[0] += float(255u - sum);
    return pixel;
}
// GE_SURFACE_RULE_MATH_END

#ifdef GE_SURFACE_RULES_BIND_BUFFERS

layout(std430, set = 0, binding = 2) readonly buffer SurfaceRuleBuffer
{
    GESurfaceRule Items[];
} gSurfaceRules;

layout(std430, set = 0, binding = 3) readonly buffer SurfaceRuleConditionBuffer
{
    GESurfaceRuleCondition Items[];
} gSurfaceRuleConditions;

// GE_SURFACE_RULE_ROWS_BEGIN
// Weight [0, 1] for one row: its conditions ANDed by multiplication, times the row's
// strength. A row with ZERO conditions is unconditional.
//
// The rows and conditions are addressed in their buffers rather than copied into locals:
// that is what keeps the dynamic index off a local array and out of per-invocation
// scratch. The parity test supplies host stand-ins with the same names.
float GE_EvaluateSurfaceRuleWeight(uint ruleIndex, GESurfaceRuleSample s)
{
    float weight = gSurfaceRules.Items[ruleIndex].Strength;
    uint base = gSurfaceRules.Items[ruleIndex].ConditionBase;
    uint count = min(gSurfaceRules.Items[ruleIndex].ConditionCount, GE_MAX_RULE_CONDITIONS);

    for (uint i = 0u; i < count && weight > 0.0f; ++i)
        weight = GE_AccumulateSurfaceRuleCondition(weight, gSurfaceRuleConditions.Items[base + i], s);

    return clamp(weight, 0.0f, 1.0f);
}

// One row applied to a texel at `weight`: the border box mean of the row's condition weight times
// its volume's shape weight, composited with the paint semantics the row selected. Rows apply in
// buffer order: modifier priority, then stack order, as ApplySplatModifiers walks them.
vec4 GE_ApplySurfaceRuleRow(vec4 pixel, uint ruleIndex, float weight)
{
    if (weight <= 0.0f)
        return pixel;

    return GE_CompositeSplatTexel(pixel, gSurfaceRules.Items[ruleIndex].MaterialSlot, weight,
                                  gSurfaceRules.Items[ruleIndex].Replace != 0u);
}
// GE_SURFACE_RULE_ROWS_END

#endif // GE_SURFACE_RULES_BIND_BUFFERS

#endif // GE_TERRAIN_SURFACE_RULES_DECLARED
