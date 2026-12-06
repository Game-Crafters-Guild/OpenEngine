#include "Noise/FractalNoise.h"
#include "Noise/Gradient/GradientNoise2D.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

using namespace GameEngine::Noise;

namespace
{

// The contribution of lattice corner (cellX, cellZ) at the offset (dx, dz) from it.
double ReferenceCorner(int32_t cellX, int32_t cellZ, double dx, double dz, uint32_t seed)
{
    const GradientDirection g = CornerGradient(LatticeHash(cellX, cellZ, seed));
    return g.SignX * dx + g.SignZ * dz;
}

// One octave of 2D gradient noise in double, written from its definition: the cell and the fraction of the exact
// lattice coordinate, the same corner hashes and diagonals, a cubic fade.
double ReferenceGradientNoise2D(double x, double z, uint32_t seed)
{
    const double cellX = std::floor(x);
    const double cellZ = std::floor(z);
    // The lattice hash reads the cell modulo 2^32.
    const int32_t ix = static_cast<int32_t>(static_cast<int64_t>(cellX));
    const int32_t iz = static_cast<int32_t>(static_cast<int64_t>(cellZ));
    const double fx = x - cellX;
    const double fz = z - cellZ;
    const double n00 = ReferenceCorner(ix, iz, fx, fz, seed);
    const double n10 = ReferenceCorner(ix + 1, iz, fx - 1.0, fz, seed);
    const double n01 = ReferenceCorner(ix, iz + 1, fx, fz - 1.0, seed);
    const double n11 = ReferenceCorner(ix + 1, iz + 1, fx - 1.0, fz - 1.0, seed);
    const double u = fx * fx * (3.0 - 2.0 * fx);
    const double v = fz * fz * (3.0 - 2.0 * fz);
    const double nx0 = n00 + u * (n10 - n00);
    const double nx1 = n01 + u * (n11 - n01);
    return nx0 + v * (nx1 - nx0);
}

// FBMNoise2D in double at the exact point (x, z) meters, with the same 32-bit frequency and amplitude sequence.
double ReferenceFBMNoise2D(double x, double z, float frequency, uint32_t octaves, uint32_t seed)
{
    double value = 0.0;
    float freq = frequency;
    float amp = 1.0f;
    for (uint32_t i = 0; i < octaves; ++i)
    {
        value += ReferenceGradientNoise2D(x * freq, z * freq, seed + i * kOctaveSeedStride) * amp;
        freq *= 2.0f;
        amp *= 0.5f;
    }
    return value;
}

} // namespace

// The fBM that a terrain's noise effect reads, at the anchor of its bake frame plus the position in the frame, is
// the noise of the exact point: near the origin and at frames near 100 km, 1,000 km and the Earth's radius.
// A 32-bit world argument is off by up to half a step of the world value there: 3.9 mm, 31 mm and 0.25 m.
TEST(FractalNoise2D, AnAnchoredPointReadsTheNoiseOfTheExactPoint)
{
    constexpr uint32_t kOctaves = 3;
    constexpr uint32_t kSeed = 4242;
    constexpr double kTolerance = 1e-4;
    const float anchors[] = {0.0f, 98.0f * 1024.0f, 977.0f * 1024.0f, 6222.0f * 1024.0f};
    const float positions[] = {-17.3f, -2.25f, -0.004f, 0.0f, 0.31f, 5.5f, 19.7f};
    // Features of 12 m, 1 m and 0.25 m.
    const float frequencies[] = {1.0f / 12.0f, 1.0f, 4.0f};
    double worst = 0.0;
    for (const float anchor : anchors)
        for (const float x : positions)
            for (const float z : positions)
                for (const float frequency : frequencies)
                {
                    const float value = FBMNoise2D(NoiseFramePoint2D{{anchor, anchor}, {x, z}}, frequency, 1.0f,
                                                   kOctaves, kSeed, 2.0f, 0.5f);
                    const double exact = ReferenceFBMNoise2D(static_cast<double>(anchor) + x,
                                                             static_cast<double>(anchor) + z, frequency, kOctaves, kSeed);
                    const double error = std::abs(static_cast<double>(value) - exact);
                    worst = std::max(worst, error);
                    EXPECT_LE(error, kTolerance) << "anchor " << anchor << " m, point (" << x << ", " << z
                                                 << "), frequency " << frequency;
                }
    RecordProperty("worst", std::to_string(worst));
}

// The anchor's cells are the floor of the exact product and its fraction is cut, not rounded, to 2^-24: both signs,
// products that are whole numbers, products under one cell and past 2^31 cells (the cell wraps as the hash reads it).
TEST(FractalNoise2D, AnAnchorsCellsAreTheExactProductSplit)
{
    const float anchors[] = {1024.0f, -1024.0f, 299008.0f, -299008.0f, 6371328.0f, 17179869184.0f, 1.5f, -0.75f,
                             3.0e-3f};
    const float frequencies[] = {0.004f, 0.064f, 1.0f / 12.0f, 1.0f, 4.0f, 1.0e-6f, 3.0e5f, -0.25f};
    for (const float anchor : anchors)
        for (const float frequency : frequencies)
        {
            // Two floats multiply exactly in double: 48 significant bits.
            const double product = static_cast<double>(anchor) * static_cast<double>(frequency);
            const double whole = std::floor(product);
            const double cut = std::floor((product - whole) * 0x1p24) * 0x1p-24;
            const NoiseLatticeAxis split = GradientNoise2DDetail::SplitAnchorCells(anchor, frequency);
            const int32_t expectedCell = static_cast<int32_t>(static_cast<int64_t>(whole));
            EXPECT_EQ(split.Cell, expectedCell) << anchor << " * " << frequency;
            EXPECT_EQ(static_cast<double>(split.Fraction), cut) << anchor << " * " << frequency;
        }
    EXPECT_EQ(GradientNoise2DDetail::SplitAnchorCells(0.0f, 4.0f).Cell, 0);
    EXPECT_EQ(GradientNoise2DDetail::SplitAnchorCells(0.0f, 4.0f).Fraction, 0.0f);
}
