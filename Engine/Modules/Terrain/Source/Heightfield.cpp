#include "Terrain/Heightfield.h"

#include "Terrain/TerrainNoiseFrame.h"
#include "Terrain/TerrainNoiseStack.h"
#include "Types/PathUtils.h"

#include "Noise/Gradient/GradientNoise2D.h"

#include "Image/Decode.h"
#include "Image/ImageHeader.h"

#include <algorithm>
#include <cassert>
#include <climits>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace GameEngine::Terrain
{

HeightfieldData::HeightfieldData(uint32 width, uint32 height, float32 defaultValue)
    : m_Width(width)
    , m_Height(height)
    , m_Samples(static_cast<std::size_t>(width) * height, defaultValue)
{
}

float32 HeightfieldData::GetSample(uint32 x, uint32 z) const
{
    assert(x < m_Width && z < m_Height);
    return m_Samples[static_cast<std::size_t>(z) * m_Width + x];
}

void HeightfieldData::SetSample(uint32 x, uint32 z, float32 value)
{
    assert(x < m_Width && z < m_Height);
    m_Samples[static_cast<std::size_t>(z) * m_Width + x] = value;
}

float32 HeightfieldData::SampleBilinear(float32 u, float32 v) const
{
    if (m_Samples.empty())
        return 0.0f;

    const float32 fx = u * static_cast<float32>(m_Width - 1);
    const float32 fz = v * static_cast<float32>(m_Height - 1);

    const int32 x0 = static_cast<int32>(std::floor(fx));
    const int32 z0 = static_cast<int32>(std::floor(fz));
    return SampleBilinearTexel(x0, fx - static_cast<float32>(x0), z0, fz - static_cast<float32>(z0));
}

float32 HeightfieldData::SampleBilinearTexel(int32 texelX, float32 fractionX, int32 texelZ, float32 fractionZ) const
{
    if (m_Samples.empty())
        return 0.0f;

    // Each tap clamps to [0, last]. The far tap clamps its texel to [-1, last - 1] before it adds 1, so no
    // texel overflows.
    const int32 lastX = static_cast<int32>(m_Width - 1);
    const int32 lastZ = static_cast<int32>(m_Height - 1);
    const uint32 ux0 = static_cast<uint32>(std::clamp(texelX, 0, lastX));
    const uint32 uz0 = static_cast<uint32>(std::clamp(texelZ, 0, lastZ));
    const uint32 ux1 = static_cast<uint32>(std::clamp(texelX, -1, lastX - 1) + 1);
    const uint32 uz1 = static_cast<uint32>(std::clamp(texelZ, -1, lastZ - 1) + 1);

    const float32 h00 = GetSample(ux0, uz0);
    const float32 h10 = GetSample(ux1, uz0);
    const float32 h01 = GetSample(ux0, uz1);
    const float32 h11 = GetSample(ux1, uz1);

    const float32 h0 = h00 + fractionX * (h10 - h00);
    const float32 h1 = h01 + fractionX * (h11 - h01);

    return h0 + fractionZ * (h1 - h0);
}

Mathematics::Vector3 HeightfieldData::ComputeNormal(int32 x, int32 z,
                                                     float32 spacingX, float32 spacingZ) const
{
    const int32 w = static_cast<int32>(m_Width);
    const int32 h = static_cast<int32>(m_Height);

    const int32 xm = std::max(x - 1, 0);
    const int32 xp = std::min(x + 1, w - 1);
    const int32 zm = std::max(z - 1, 0);
    const int32 zp = std::min(z + 1, h - 1);

    const float32 hL = GetSample(static_cast<uint32>(xm), static_cast<uint32>(z));
    const float32 hR = GetSample(static_cast<uint32>(xp), static_cast<uint32>(z));
    const float32 hD = GetSample(static_cast<uint32>(x), static_cast<uint32>(zm));
    const float32 hU = GetSample(static_cast<uint32>(x), static_cast<uint32>(zp));

    // Central differences
    const float32 dx = (hR - hL) / (spacingX * static_cast<float32>(xp - xm));
    const float32 dz = (hU - hD) / (spacingZ * static_cast<float32>(zp - zm));

    // Normal = normalize(-dh/dx, 1, -dh/dz) -- Y-up convention
    Mathematics::Vector3 normal(-dx, 1.0f, -dz);
    const float32 len = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
    if (len > 0.0f)
    {
        normal.x /= len;
        normal.y /= len;
        normal.z /= len;
    }
    return normal;
}

Mathematics::Vector2 HeightfieldData::ComputeSlopeWithNeighbor(
    int32 x, int32 z, float32 spacingX, float32 spacingZ,
    const HeightfieldData* neighborLeft,
    const HeightfieldData* neighborRight,
    const HeightfieldData* neighborUp,
    const HeightfieldData* neighborDown) const
{
    const int32 w = static_cast<int32>(m_Width);
    const int32 h = static_cast<int32>(m_Height);

    // Each side's sample, and how many spacings the difference spans: two, or one where a side clamps to this sample.
    float32 stepsX = 2.0f;
    float32 stepsZ = 2.0f;

    // Left sample (X-1)
    float32 hL;
    if (x > 0)
        hL = GetSample(static_cast<uint32>(x - 1), static_cast<uint32>(z));
    else if (neighborLeft && z < static_cast<int32>(neighborLeft->GetHeight()))
        hL = neighborLeft->GetSample(neighborLeft->GetWidth() - 2, static_cast<uint32>(z));
    else
    {
        hL = GetSample(0, static_cast<uint32>(z));
        stepsX -= 1.0f;
    }

    // Right sample (X+1)
    float32 hR;
    if (x < w - 1)
        hR = GetSample(static_cast<uint32>(x + 1), static_cast<uint32>(z));
    else if (neighborRight && z < static_cast<int32>(neighborRight->GetHeight()))
        hR = neighborRight->GetSample(1, static_cast<uint32>(z));
    else
    {
        hR = GetSample(static_cast<uint32>(w - 1), static_cast<uint32>(z));
        stepsX -= 1.0f;
    }

    // Down sample (Z-1)
    float32 hD;
    if (z > 0)
        hD = GetSample(static_cast<uint32>(x), static_cast<uint32>(z - 1));
    else if (neighborUp && x < static_cast<int32>(neighborUp->GetWidth()))
        hD = neighborUp->GetSample(static_cast<uint32>(x), neighborUp->GetHeight() - 2);
    else
    {
        hD = GetSample(static_cast<uint32>(x), 0);
        stepsZ -= 1.0f;
    }

    // Up sample (Z+1)
    float32 hU;
    if (z < h - 1)
        hU = GetSample(static_cast<uint32>(x), static_cast<uint32>(z + 1));
    else if (neighborDown && x < static_cast<int32>(neighborDown->GetWidth()))
        hU = neighborDown->GetSample(static_cast<uint32>(x), 1);
    else
    {
        hU = GetSample(static_cast<uint32>(x), static_cast<uint32>(h - 1));
        stepsZ -= 1.0f;
    }

    const float32 slopeX = stepsX > 0.0f ? (hR - hL) / (spacingX * stepsX) : 0.0f;
    const float32 slopeZ = stepsZ > 0.0f ? (hU - hD) / (spacingZ * stepsZ) : 0.0f;
    return Mathematics::Vector2(slopeX, slopeZ);
}

Mathematics::Vector3 HeightfieldData::ComputeNormalWithNeighbor(
    int32 x, int32 z, float32 spacingX, float32 spacingZ,
    const HeightfieldData* neighborLeft,
    const HeightfieldData* neighborRight,
    const HeightfieldData* neighborUp,
    const HeightfieldData* neighborDown) const
{
    const Mathematics::Vector2 slope =
        ComputeSlopeWithNeighbor(x, z, spacingX, spacingZ, neighborLeft, neighborRight, neighborUp, neighborDown);
    Mathematics::Vector3 normal(-slope.x, 1.0f, -slope.y);
    const float32 len = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
    if (len > 0.0f)
    {
        normal.x /= len;
        normal.y /= len;
        normal.z /= len;
    }
    return normal;
}

void HeightfieldData::GetMinMax(int32 x0, int32 z0, int32 sizeX, int32 sizeZ,
                                 float32& outMin, float32& outMax) const
{
    outMin = std::numeric_limits<float32>::max();
    outMax = std::numeric_limits<float32>::lowest();

    const int32 endX = std::min(x0 + sizeX, static_cast<int32>(m_Width));
    const int32 endZ = std::min(z0 + sizeZ, static_cast<int32>(m_Height));
    const int32 startX = std::max(x0, 0);
    const int32 startZ = std::max(z0, 0);

    for (int32 z = startZ; z < endZ; ++z)
    {
        for (int32 x = startX; x < endX; ++x)
        {
            const float32 val = GetSample(static_cast<uint32>(x), static_cast<uint32>(z));
            outMin = std::min(outMin, val);
            outMax = std::max(outMax, val);
        }
    }

    if (outMin > outMax)
    {
        outMin = 0.0f;
        outMax = 0.0f;
    }
}

namespace
{

// The reason a PNG heightmap of `header` cannot decode, empty when it can; `file` names it.
std::string PngHeightmapSizeReason(const Image::ImageHeader& header, const std::filesystem::path& file,
                                   PngHeightmapSize& out)
{
    if (!header.Valid)
        return "the PNG " + PathToNativeUtf8(file.filename()) + " could not be read";
    // LoadFromPNG16 decodes to one 16-bit sample per pixel, held in one int-sized block, whatever
    // the file stores: an 8-bit PNG the decoder reads can still be too large for that result.
    const uint64 heightBytes = static_cast<uint64>(header.Width) * header.Height * sizeof(uint16);
    if (!header.WithinDecoderLimits || heightBytes > INT_MAX)
        return "the PNG " + PathToNativeUtf8(file.filename()) + " is " + std::to_string(header.Width) + " x " +
               std::to_string(header.Height) +
               " samples, more than a PNG heightmap can hold (a PNG decodes whole to 16 bits: up to 32768 x "
               "32766 samples for a 16-bit PNG, 32768 x 32767 for an 8-bit one); export the heightmap as .r32, "
               "which has no size limit";
    out = PngHeightmapSize{header.Width, header.Height};
    return {};
}

} // namespace

std::string ResolvePngHeightmapSize(const std::filesystem::path& file, PngHeightmapSize& out)
{
    return PngHeightmapSizeReason(Image::ReadImageHeader(file), file, out);
}

std::string ResolvePngHeightmapSize(std::span<const uint8_t> fileBytes, const std::filesystem::path& file,
                                    PngHeightmapSize& out)
{
    return PngHeightmapSizeReason(Image::ReadImageHeader(fileBytes), file, out);
}

bool HeightfieldData::LoadFromPNG16(std::span<const uint8_t> fileBytes, const std::filesystem::path& path)
{
    const Image::Image16 decoded = Image::Decode16(fileBytes, PathToNativeUtf8(path), Image::DecodeChannels::Gray);
    if (!decoded.Valid)
        return false;

    m_Width = decoded.Width;
    m_Height = decoded.Height;
    m_Samples.resize(static_cast<std::size_t>(m_Width) * m_Height);

    // Normalize 16-bit [0, 65535] to [0, 1]
    constexpr float32 kInv65535 = 1.0f / 65535.0f;
    const auto totalSamples = static_cast<std::size_t>(m_Width) * m_Height;
    for (std::size_t i = 0; i < totalSamples; ++i)
    {
        m_Samples[i] = static_cast<float32>(decoded.Pixels[i]) * kInv65535;
    }
    return true;
}

bool HeightfieldData::LoadFromRawFloat(std::span<const uint8> bytes, uint32 width, uint32 height)
{
    const auto sampleCount = static_cast<std::size_t>(width) * height;
    if (sampleCount == 0 || bytes.size() != sampleCount * sizeof(float32))
        return false;

    m_Width = width;
    m_Height = height;
    m_Samples.resize(sampleCount);
    std::memcpy(m_Samples.data(), bytes.data(), bytes.size());
    return true;
}

bool HeightfieldData::LoadFromRawUInt16(std::span<const uint8> bytes, uint32 width, uint32 height)
{
    const auto sampleCount = static_cast<std::size_t>(width) * height;
    if (sampleCount == 0 || bytes.size() != sampleCount * sizeof(uint16))
        return false;

    m_Width = width;
    m_Height = height;
    m_Samples.resize(sampleCount);

    constexpr float32 kInv65535 = 1.0f / 65535.0f;
    for (std::size_t i = 0; i < sampleCount; ++i)
    {
        // The bytes have no alignment guarantee: each sample is copied out.
        uint16 sample = 0;
        std::memcpy(&sample, bytes.data() + i * sizeof(uint16), sizeof(uint16));
        m_Samples[i] = static_cast<float32>(sample) * kInv65535;
    }
    return true;
}

void HeightfieldData::Fill(float32 value)
{
    std::fill(m_Samples.begin(), m_Samples.end(), value);
}

// Hash-based value noise with smoothstep interpolation, at a lattice coordinate of the Noise module.
// terrain_height_bake.comp mirrors it (BaseSmoothNoise).
namespace
{
static float32 NoiseHash(int32 x, int32 z, uint32 seed)
{
    uint32 h = static_cast<uint32>(x) * 374761393u +
               static_cast<uint32>(z) * 668265263u +
               seed * 1274126177u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h = h ^ (h >> 16);
    return static_cast<float32>(h & 0x7FFFFFFF) / static_cast<float32>(0x7FFFFFFF);
}

struct NoiseCorners
{
    float32 N00;
    float32 N10;
    float32 N01;
    float32 N11;
};

NoiseCorners CellCorners(int32 x, int32 z, uint32 seed)
{
    const int32 x1 = Noise::WrappedLatticeCell(x, 1);
    const int32 z1 = Noise::WrappedLatticeCell(z, 1);
    return {NoiseHash(x, z, seed), NoiseHash(x1, z, seed), NoiseHash(x, z1, seed), NoiseHash(x1, z1, seed)};
}

float32 InterpolateNoise(const NoiseCorners& corners, float32 fx, float32 fz)
{
    const float32 sx = fx * fx * (3.0f - 2.0f * fx);
    const float32 sz = fz * fz * (3.0f - 2.0f * fz);
    const float32 nx0 = corners.N00 + sx * (corners.N10 - corners.N00);
    const float32 nx1 = corners.N01 + sx * (corners.N11 - corners.N01);
    return nx0 + sz * (nx1 - nx0);
}

float32 SmoothNoise(const Noise::NoiseLatticeCoordinate2D& coordinate, uint32 seed)
{
    const Noise::NoiseLatticeAxis x = Noise::LocateLatticeAxis(coordinate.BaseCellX, coordinate.OffsetX);
    const Noise::NoiseLatticeAxis z = Noise::LocateLatticeAxis(coordinate.BaseCellZ, coordinate.OffsetZ);
    return InterpolateNoise(CellCorners(x.Cell, z.Cell, seed), x.Fraction, z.Fraction);
}

Noise::NoiseLatticeAxis LocateNoiseAxis(const Noise::NoiseLatticeAxis& anchor, float32 position, float32 frequency)
{
    return Noise::LocateLatticeAxis(anchor.Cell, Math::MulAdd(position, frequency, anchor.Fraction));
}

template <typename WorldX>
void FillNoiseRow(const TerrainNoiseFrame& frame, WorldX worldX, float32 worldZ, float32 minResolvedCellMeters,
                  std::span<float32> out)
{
    const TerrainNoiseStack& stack = frame.Stack();
    constexpr float32 kValueNoiseMean = 0.5f;
    const uint32 largeOctaves = stack.LargeOctaves();
    float32 amp = 1.0f;
    for (uint32 o = 0; o < largeOctaves; ++o)
        amp *= TerrainNoiseStack::kLargeOctaveGrowth;
    std::ranges::fill(out, 0.0f);
    float32 freq = stack.TopFrequency;
    float32 detailTotal = 0.0f;

    for (uint32 o = 0; o < stack.Octaves; ++o)
    {
        // The detail band starts at amplitude 1 exactly: a stack under 2 km is the plain 5-octave sum.
        if (o == largeOctaves)
            amp = 1.0f;
        if (freq * minResolvedCellMeters > 1.0f)
        {
            for (float32& value : out)
                value += kValueNoiseMean * amp;
        }
        else
        {
            const Noise::NoiseAnchorCells2D& anchor = frame.OctaveAnchor(o);
            const Noise::NoiseLatticeAxis z = LocateNoiseAxis(anchor.Z, worldZ, freq);
            // Adjacent samples in this octave often share a cell. Only their X fractions differ.
            int32 cellX = 0;
            NoiseCorners corners{};
            for (std::size_t i = 0; i < out.size(); ++i)
            {
                const Noise::NoiseLatticeAxis x = LocateNoiseAxis(anchor.X, worldX(i), freq);
                if (i == 0 || x.Cell != cellX)
                {
                    cellX = x.Cell;
                    corners = CellCorners(cellX, z.Cell, stack.TopSeed + o);
                }
                out[i] += InterpolateNoise(corners, x.Fraction, z.Fraction) * amp;
            }
        }
        freq *= 2.0f;
        if (o < largeOctaves)
        {
            amp /= TerrainNoiseStack::kLargeOctaveGrowth;
            continue;
        }
        detailTotal += amp;
        amp *= stack.Gain;
    }

    for (float32& value : out)
        value = value / detailTotal * stack.Amplitude;
}
} // namespace

void HeightfieldData::FillWithNoise(float32 frequency, float32 amplitude,
                                     uint32 octaves, uint32 seed)
{
    FillRegionWithNoise(frequency, amplitude,
                        0, 0,
                        static_cast<int32>(m_Width) - 1, static_cast<int32>(m_Height) - 1,
                        octaves, seed);
}

void HeightfieldData::FillRegionWithNoise(float32 frequency, float32 amplitude,
                                           int32 minX, int32 minZ, int32 maxX, int32 maxZ,
                                           uint32 octaves, uint32 seed)
{
    if (m_Samples.empty() || maxX < 0 || maxZ < 0)
        return;

    const uint32 x0 = static_cast<uint32>(std::max(minX, 0));
    const uint32 z0 = static_cast<uint32>(std::max(minZ, 0));
    const uint32 x1 = static_cast<uint32>(std::min(maxX, static_cast<int32>(m_Width) - 1));
    const uint32 z1 = static_cast<uint32>(std::min(maxZ, static_cast<int32>(m_Height) - 1));
    if (x0 > x1 || z0 > z1)
        return;

    for (uint32 z = z0; z <= z1; ++z)
    {
        for (uint32 x = x0; x <= x1; ++x)
        {
            float32 value = 0.0f;
            float32 freq = frequency;
            float32 amp = 1.0f;
            float32 totalAmp = 0.0f;

            for (uint32 o = 0; o < octaves; ++o)
            {
                const float32 nx = static_cast<float32>(x) / static_cast<float32>(m_Width) * freq;
                const float32 nz = static_cast<float32>(z) / static_cast<float32>(m_Height) * freq;
                value += SmoothNoise(Noise::NoiseLatticeCoordinate2D{0, 0, nx, nz}, seed + o) * amp;
                totalAmp += amp;
                freq *= 2.0f;
                amp *= 0.5f;
            }

            value = (value / totalAmp) * amplitude;
            SetSample(x, z, value);
        }
    }
}

void HeightfieldData::FillWithNoiseWorldSpace(const TerrainNoiseStack& stack,
                                              float32 worldOriginX, float32 worldOriginZ,
                                              float32 worldSizeX, float32 worldSizeZ)
{
    FillRegionWithNoiseWorldSpace(stack, 0.0f, 0.0f, worldOriginX, worldOriginZ, worldSizeX, worldSizeZ, 0, 0,
                                  static_cast<int32>(m_Width) - 1, static_cast<int32>(m_Height) - 1, 0.0f);
}

void HeightfieldData::FillRegionWithNoiseWorldSpace(const TerrainNoiseStack& stack, float32 anchorX, float32 anchorZ,
                                                    float32 worldOriginX, float32 worldOriginZ,
                                                    float32 worldSizeX, float32 worldSizeZ,
                                                    int32 minX, int32 minZ, int32 maxX, int32 maxZ,
                                                    float32 minResolvedCellMeters)
{
    if (m_Samples.empty() || maxX < 0 || maxZ < 0)
        return;

    const uint32 x0 = static_cast<uint32>(std::max(minX, 0));
    const uint32 z0 = static_cast<uint32>(std::max(minZ, 0));
    const uint32 x1 = static_cast<uint32>(std::min(maxX, static_cast<int32>(m_Width) - 1));
    const uint32 z1 = static_cast<uint32>(std::min(maxZ, static_cast<int32>(m_Height) - 1));
    if (x0 > x1 || z0 > z1)
        return;

    const float32 spacingX = worldSizeX / static_cast<float32>(m_Width - 1);
    const float32 spacingZ = worldSizeZ / static_cast<float32>(m_Height - 1);
    const TerrainNoiseFrame frame(stack, {anchorX, anchorZ});

    const auto worldX = [worldOriginX, x0, spacingX](std::size_t i) { return worldOriginX + static_cast<float32>(x0 + i) * spacingX; };
    for (uint32 z = z0; z <= z1; ++z)
    {
        const float32 worldZ = worldOriginZ + static_cast<float32>(z) * spacingZ;
        const std::size_t start = static_cast<std::size_t>(z) * m_Width + x0;
        FillNoiseRow(frame, worldX, worldZ, minResolvedCellMeters, std::span(m_Samples).subspan(start, x1 - x0 + 1u));
    }
}

float32 SampleWorldSpaceNoise(const TerrainNoiseFrame& frame, Mathematics::Vector2 point,
                              float32 minResolvedCellMeters)
{
    float32 value;
    FillNoiseRow(frame, [point](std::size_t) { return point.x; }, point.y, minResolvedCellMeters, {&value, 1u});
    return value;
}

bool SampleWorldSpaceNoiseRow(const TerrainNoiseFrame& frame, std::span<const float32> worldX, float32 worldZ,
                              float32 minResolvedCellMeters, std::span<float32> out)
{
    if (worldX.size() != out.size())
        return false;
    FillNoiseRow(frame, [worldX](std::size_t i) { return worldX[i]; }, worldZ, minResolvedCellMeters, out);
    return true;
}

void HeightfieldData::Resize(uint32 width, uint32 height, float32 defaultValue)
{
    m_Width = width;
    m_Height = height;
    m_Samples.assign(static_cast<std::size_t>(width) * height, defaultValue);
}

} // namespace GameEngine::Terrain
