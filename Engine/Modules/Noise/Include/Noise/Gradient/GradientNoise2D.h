#pragma once

#include "Mathematics/MulAdd.h"
#include "Mathematics/Vector2.h"
#include "Types/Types.h"

#include <algorithm>
#include <bit>
#include <cmath>

// ---- The shared CPU noise module --------------------------------------------
//
// The engine's reusable noise primitives, in one place so that no feature grows
// a private copy. What lives here is generic: a sample is a pure function of its
// coordinates and seed, with no world, asset or component types in the surface.
//
// Present: the gradient-noise lattice below (hash, gradient table, the lattice
// coordinate of a point in a far frame, value and analytic derivatives), the 3D gradient noise on an exact lattice in
// Gradient/GradientNoise3D.h, the curl of 3D gradient noise in
// Gradient/GradientCurl3D.h, the 2D simplex noise in Gradient/SimplexNoise2D.h
// (mirrored by the wind's gust shader), the 2D and 3D fractal sums in
// FractalNoise.h, and the interleaved gradient noise of a pixel in
// InterleavedGradientNoise.h (the twin of interleaved_gradient_noise.glsl).
// Gradient/GradientCurl3DRow.h samples the curl of 3D gradient noise at eight points at a time.
//
// Deliberately NOT here, because each is pinned bit-for-bit to its own GPU
// mirror and folding it in would change what that mirror is compared against:
//   - the planet relief fBM and its gradient (CBTTerrain/CBTPlanetShading.h,
//     mirror of cbt_domain.glsl)
//   - the albedo variation value noise (same header, mirror of
//     terrain_material_albedo.glsl)
//   - the heightfield base-fill value noise (Terrain/Source/Heightfield.cpp
//     NoiseHash/SmoothNoise, mirror of terrain_height_bake.comp BaseSmoothNoise)
// Also not here, for other reasons: the ocean caustics texture generator
// (Modules/Ocean/Source/OceanCaustics.cpp) is a tileable Worley edge field and
// belongs here once the module has cellular noise; the ocean extraction
// placement hash is a scalar sin hash, not a lattice.
//
// A second implementation of anything in this module is a defect. Adding a new
// noise kind here is welcome; moving one of the mirrored fields above is not,
// unless its mirror moves with it.

namespace GameEngine::Noise
{

/// @brief One lattice corner's gradient direction, as the signs of a diagonal.
///
/// The four gradients are the diagonals (±1, ±1). Holding them as signs rather
/// than a computed value lets the value and derivative paths share one table:
/// a corner's contribution is SignX * dx + SignZ * dz, and the signs are also
/// that contribution's partial derivatives.
struct GradientDirection
{
    float32 SignX;
    float32 SignZ;
};

/// @brief A noise sample with its analytic gradient.
///
/// The derivatives are per unit of the x/z the caller passed, in the same units
/// as Value.
struct NoiseSample
{
    float32 Value = 0.0f;
    float32 DValueDX = 0.0f;
    float32 DValueDZ = 0.0f;
};

/// @brief Hashes an integer lattice cell to a well-mixed 32-bit value.
///
/// Expression order is part of the contract: GPU mirrors of this lattice
/// reproduce it term for term, so reassociating it changes what they have to
/// say.
inline uint32 LatticeHash(int32 ix, int32 iz, uint32 seed)
{
    uint32 h = static_cast<uint32>(ix) * 374761393u +
               static_cast<uint32>(iz) * 668265263u + seed;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

/// @brief Selects one of the four diagonal gradients from a lattice hash.
inline GradientDirection CornerGradient(uint32 h)
{
    switch (h & 3u)
    {
    case 0u: return { 1.0f,  1.0f};
    case 1u: return {-1.0f,  1.0f};
    case 2u: return { 1.0f, -1.0f};
    default: return {-1.0f, -1.0f};
    }
}

/// @brief A planar point in meters: the 32-bit origin of its frame plus the 32-bit point in that frame.
/// The noise reads the sum without rounding it to 32 bits. An anchor of 0 is a point in world 32 bits.
struct NoiseFramePoint2D
{
    Mathematics::Vector2 Anchor; ///< The frame's origin: x is world X, y is world Z.
    Mathematics::Vector2 Point;  ///< The point in the frame: x is world X, y is world Z.
};

/// @brief One axis of a lattice coordinate: the integer cell and the fraction in it.
struct NoiseLatticeAxis
{
    int32 Cell = 0;
    float32 Fraction = 0.0f;
};

namespace GradientNoise2DDetail
{
/// `anchor * cellsPerMeter` split exactly: the floor modulo 2^32 and the fraction cut to 24 bits.
/// A zero, subnormal, infinite or NaN factor gives {0, 0}. GE_NoiseAnchorCells (terrain_surface_rules.glsl)
/// mirrors it bit for bit.
inline NoiseLatticeAxis SplitAnchorCells(float32 anchor, float32 cellsPerMeter)
{
    // IEEE 754 binary32: a normal value is its 24-bit significand times 2^(exponent - kExponentBias - kStoredBits).
    constexpr int32 kStoredBits = 23;
    constexpr int32 kExponentBias = 127;
    constexpr uint32 kExponentMask = 0xFFu;
    constexpr uint32 kStoredMask = 0x7FFFFFu;
    constexpr uint32 kHiddenBit = 0x800000u;
    // The fraction keeps 24 bits; the product is counted in units of 2^-kFractionBits cells.
    constexpr int32 kFractionBits = 24;
    constexpr float32 kFractionUnit = 0x1p-24f; // 2^-kFractionBits
    constexpr int32 kMaxShift = 63;

    const uint32 anchorBits = std::bit_cast<uint32>(anchor);
    const uint32 frequencyBits = std::bit_cast<uint32>(cellsPerMeter);
    const int32 anchorExponent = static_cast<int32>((anchorBits >> kStoredBits) & kExponentMask);
    const int32 frequencyExponent = static_cast<int32>((frequencyBits >> kStoredBits) & kExponentMask);
    // Exponent field 0 is a zero or a subnormal, the full field an infinity or a NaN.
    constexpr int32 kInfiniteExponent = 0xFF;
    if (anchorExponent == 0 || anchorExponent == kInfiniteExponent || frequencyExponent == 0 ||
        frequencyExponent == kInfiniteExponent)
        return {};
    const int64 anchorSignificand = static_cast<int64>((anchorBits & kStoredMask) | kHiddenBit);
    const int64 frequencySignificand = static_cast<int64>((frequencyBits & kStoredMask) | kHiddenBit);
    const bool negative = ((anchorBits ^ frequencyBits) >> 31) != 0u;
    const int64 product = (negative ? -anchorSignificand : anchorSignificand) * frequencySignificand;
    // The product in units of 2^-kFractionBits cells is product * 2^shift. The arithmetic right shift floors a
    // negative product too.
    const int32 shift = anchorExponent + frequencyExponent - 2 * (kExponentBias + kStoredBits) + kFractionBits;
    const int64 scaled = shift >= 0 ? product << std::min(shift, kMaxShift) : product >> std::min(-shift, kMaxShift);
    const int64 fractionMask = (int64{1} << kFractionBits) - 1;
    return {static_cast<int32>(scaled >> kFractionBits),
            static_cast<float32>(scaled & fractionMask) * kFractionUnit};
}
} // namespace GradientNoise2DDetail

/// @brief A frame anchor's cells at one frequency, on both axes. A caller that samples many points of one frame
/// splits it once for each octave. A value-initialized one is the split of the anchor 0.
struct NoiseAnchorCells2D
{
    NoiseLatticeAxis X;
    NoiseLatticeAxis Z;

    /// The exact split of `anchor * cellsPerMeter` on each axis (x is world X, y is world Z).
    static NoiseAnchorCells2D Split(Mathematics::Vector2 anchor, float32 cellsPerMeter)
    {
        return {GradientNoise2DDetail::SplitAnchorCells(anchor.x, cellsPerMeter),
                GradientNoise2DDetail::SplitAnchorCells(anchor.y, cellsPerMeter)};
    }
};

/// @brief A point on the 2D noise lattice, in cells: an integer base cell plus a 32-bit offset on each axis.
/// The base cell holds the far part of a coordinate exactly and wraps modulo 2^32; the offset holds the near part.
struct NoiseLatticeCoordinate2D
{
    int32 BaseCellX = 0;
    int32 BaseCellZ = 0;
    float32 OffsetX = 0.0f;
    float32 OffsetZ = 0.0f;

    /// The coordinate of `point` in a frame whose anchor `cells` holds at `cellsPerMeter`: the base cells, and
    /// the offset `point * cellsPerMeter + fraction`, rounded once. With the anchor 0 the offset is
    /// `point * cellsPerMeter`: the coordinate of the point in world 32 bits, bit for bit.
    static NoiseLatticeCoordinate2D FromAnchorCells(const NoiseAnchorCells2D& cells, Mathematics::Vector2 point,
                                                    float32 cellsPerMeter)
    {
        return {cells.X.Cell, cells.Z.Cell, Math::MulAdd(point.x, cellsPerMeter, cells.X.Fraction),
                Math::MulAdd(point.y, cellsPerMeter, cells.Z.Fraction)};
    }

    /// The coordinate `(anchor + point) * cellsPerMeter` of a frame point: FromAnchorCells of the anchor's split.
    static NoiseLatticeCoordinate2D FromFramePoint(const NoiseFramePoint2D& point, float32 cellsPerMeter)
    {
        return FromAnchorCells(NoiseAnchorCells2D::Split(point.Anchor, cellsPerMeter), point.Point, cellsPerMeter);
    }
};

/// @brief The lattice cell `base + step` modulo 2^32, the form that a lattice hash reads.
inline int32 WrappedLatticeCell(int32 base, int32 step)
{
    return static_cast<int32>(static_cast<uint32>(base) + static_cast<uint32>(step));
}

/// @brief The lattice cell of `offset` cells past `base`, and the fraction in it. With `base` 0 it is the cell
/// `int32(floor(offset))` and the fraction `offset - floor(offset)`, bit for bit.
inline NoiseLatticeAxis LocateLatticeAxis(int32 base, float32 offset)
{
    const float32 whole = std::floor(offset);
    return {WrappedLatticeCell(base, static_cast<int32>(whole)), offset - whole};
}

/// @brief Perlin-like gradient noise over a hashed integer lattice, at a lattice coordinate.
///
/// Four diagonal gradients, smoothstep-interpolated. Output is roughly in
/// [-1, 1]. Expression order is part of the contract — the GPU mirrors
/// reproduce it term for term.
inline float32 GradientNoise2D(const NoiseLatticeCoordinate2D& coordinate, uint32 seed)
{
    const NoiseLatticeAxis axisX = LocateLatticeAxis(coordinate.BaseCellX, coordinate.OffsetX);
    const NoiseLatticeAxis axisZ = LocateLatticeAxis(coordinate.BaseCellZ, coordinate.OffsetZ);
    const int32 ix = axisX.Cell;
    const int32 iz = axisZ.Cell;
    const float32 fx = axisX.Fraction;
    const float32 fz = axisZ.Fraction;

    const int32 ix1 = WrappedLatticeCell(ix, 1);
    const int32 iz1 = WrappedLatticeCell(iz, 1);

    const float32 u = fx * fx * Math::MulAdd(-2.0f, fx, 3.0f);
    const float32 v = fz * fz * Math::MulAdd(-2.0f, fz, 3.0f);

    const GradientDirection g00 = CornerGradient(LatticeHash(ix, iz, seed));
    const GradientDirection g10 = CornerGradient(LatticeHash(ix1, iz, seed));
    const GradientDirection g01 = CornerGradient(LatticeHash(ix, iz1, seed));
    const GradientDirection g11 = CornerGradient(LatticeHash(ix1, iz1, seed));

    const float32 n00 = Math::MulAdd(g00.SignX, fx,          g00.SignZ * fz);
    const float32 n10 = Math::MulAdd(g10.SignX, fx - 1.0f,   g10.SignZ * fz);
    const float32 n01 = Math::MulAdd(g01.SignX, fx,          g01.SignZ * (fz - 1.0f));
    const float32 n11 = Math::MulAdd(g11.SignX, fx - 1.0f,   g11.SignZ * (fz - 1.0f));

    const float32 nx0 = Math::MulAdd(u, n10 - n00, n00);
    const float32 nx1 = Math::MulAdd(u, n11 - n01, n01);
    return Math::MulAdd(v, nx1 - nx0, nx0);
}

/// @brief GradientNoise2D with its analytic gradient.
///
/// The value path is written in the same expression order as GradientNoise2D so
/// the two agree bit for bit; the derivatives differentiate that same smoothstep
/// interpolation, so no finite differencing and no neighbouring sample is needed.
inline NoiseSample GradientNoise2DWithDerivatives(const NoiseLatticeCoordinate2D& coordinate, uint32 seed)
{
    const NoiseLatticeAxis axisX = LocateLatticeAxis(coordinate.BaseCellX, coordinate.OffsetX);
    const NoiseLatticeAxis axisZ = LocateLatticeAxis(coordinate.BaseCellZ, coordinate.OffsetZ);
    const int32 ix = axisX.Cell;
    const int32 iz = axisZ.Cell;
    const float32 fx = axisX.Fraction;
    const float32 fz = axisZ.Fraction;
    const int32 ix1 = WrappedLatticeCell(ix, 1);
    const int32 iz1 = WrappedLatticeCell(iz, 1);

    const GradientDirection g00 = CornerGradient(LatticeHash(ix, iz, seed));
    const GradientDirection g10 = CornerGradient(LatticeHash(ix1, iz, seed));
    const GradientDirection g01 = CornerGradient(LatticeHash(ix, iz1, seed));
    const GradientDirection g11 = CornerGradient(LatticeHash(ix1, iz1, seed));

    const float32 n00 = Math::MulAdd(g00.SignX, fx,          g00.SignZ * fz);
    const float32 n10 = Math::MulAdd(g10.SignX, fx - 1.0f,   g10.SignZ * fz);
    const float32 n01 = Math::MulAdd(g01.SignX, fx,          g01.SignZ * (fz - 1.0f));
    const float32 n11 = Math::MulAdd(g11.SignX, fx - 1.0f,   g11.SignZ * (fz - 1.0f));

    const float32 u = fx * fx * Math::MulAdd(-2.0f, fx, 3.0f);
    const float32 v = fz * fz * Math::MulAdd(-2.0f, fz, 3.0f);
    const float32 du = 6.0f * fx * (1.0f - fx);
    const float32 dv = 6.0f * fz * (1.0f - fz);

    const float32 nx0 = Math::MulAdd(u, n10 - n00, n00);
    const float32 nx1 = Math::MulAdd(u, n11 - n01, n01);

    // d/dx of each row, then across: the interpolation weight moves too, so the
    // chain rule contributes du * (row difference).
    const float32 dx0 = Math::MulAdd(du, n10 - n00, Math::MulAdd(u, g10.SignX - g00.SignX, g00.SignX));
    const float32 dx1 = Math::MulAdd(du, n11 - n01, Math::MulAdd(u, g11.SignX - g01.SignX, g01.SignX));
    const float32 dz0 = Math::MulAdd(u, g10.SignZ - g00.SignZ, g00.SignZ);
    const float32 dz1 = Math::MulAdd(u, g11.SignZ - g01.SignZ, g01.SignZ);

    NoiseSample out{};
    out.Value = Math::MulAdd(v, nx1 - nx0, nx0);
    out.DValueDX = Math::MulAdd(v, dx1 - dx0, dx0);
    out.DValueDZ = Math::MulAdd(dv, nx1 - nx0, Math::MulAdd(v, dz1 - dz0, dz0));
    return out;
}

} // namespace GameEngine::Noise
