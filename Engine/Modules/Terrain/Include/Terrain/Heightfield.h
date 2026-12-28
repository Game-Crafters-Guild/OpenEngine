#pragma once

#include "Terrain/TerrainTypes.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Terrain
{

class TerrainNoiseFrame;
struct TerrainNoiseStack;

/// The world-space base noise at `point` of `frame`, in [0, frame.Stack().BandTop()]: the stack's fractal value
/// noise, which every world-space fill writes (FillRegionWithNoiseWorldSpace). Each octave reads the frame's
/// anchor cells and the point without rounding their sum to 32 bits; x is world X, y is world Z.
///
/// An octave whose lattice cell (1 / its frequency, in meters) is shorter than
/// `minResolvedCellMeters` is replaced by its mean (0.5 of its amplitude) instead of being
/// evaluated: the band limit a coarser lattice samples at (its cell at least twice the lattice
/// spacing), which keeps the mean height of every level equal. 0 evaluates every octave, the
/// full-detail value the fills write, bit for bit.
float32 SampleWorldSpaceNoise(const TerrainNoiseFrame& frame, Mathematics::Vector2 point,
                              float32 minResolvedCellMeters = 0.0f);

/// Samples one world-space noise row. The X positions may repeat or run in either direction.
/// The spans must not overlap. Returns false without writing if their lengths differ.
bool SampleWorldSpaceNoiseRow(const TerrainNoiseFrame& frame, std::span<const float32> worldX, float32 worldZ,
                              float32 minResolvedCellMeters, std::span<float32> out);

/// A PNG heightmap's grid, from its header.
struct PngHeightmapSize
{
    uint32 Width = 0;
    uint32 Height = 0;
};

/// Reads the grid of the PNG at `file` from its header and checks it against
/// HeightfieldData::LoadFromPNG16, which decodes a PNG whole to one 16-bit sample per pixel: the
/// PNG decoder's limits (Image::ImageHeader::WithinDecoderLimits) and a result of at most 2^31 - 1
/// bytes: up to 32768 x 32766 samples for a 16-bit grayscale PNG, 32768 x 32767 for an 8-bit one.
/// For .png files; other image formats have no such check. Returns an empty string and fills
/// `out`, else the reason worded as the fix (export the heightmap as .r32, which has no size limit).
std::string ResolvePngHeightmapSize(const std::filesystem::path& file, PngHeightmapSize& out);
/// As above, for the PNG `fileBytes` read from `file`; `file` names it in the reason.
std::string ResolvePngHeightmapSize(std::span<const uint8_t> fileBytes, const std::filesystem::path& file,
                                    PngHeightmapSize& out);

// CPU-side heightfield data stored as a flat float grid.
// Origin is at (0,0), extending to (Width-1, Height-1) in sample space.
// World-space mapping is handled externally via TerrainConfig.
class HeightfieldData
{
public:
    HeightfieldData() = default;
    HeightfieldData(uint32 width, uint32 height, float32 defaultValue = 0.0f);

    // ---- Dimensions ----

    uint32 GetWidth() const { return m_Width; }
    uint32 GetHeight() const { return m_Height; }
    std::size_t GetSampleCount() const { return m_Samples.size(); }
    bool IsEmpty() const { return m_Samples.empty(); }

    // ---- Direct sample access ----

    float32 GetSample(uint32 x, uint32 z) const;
    void SetSample(uint32 x, uint32 z, float32 value);

    // Raw pointer for bulk upload (row-major, Z-major order).
    const float32* GetRawSamples() const { return m_Samples.data(); }
    float32* GetMutableSamples() { return m_Samples.data(); }

    // ---- Interpolated sampling ----

    // Sample at normalized UV in [0,1]. Bilinear interpolation.
    float32 SampleBilinear(float32 u, float32 v) const;
    // The bilinear sample at sample texelX plus fractionX along X and texelZ plus fractionZ along Z. Each
    // tap clamps to the field, so a texel outside the field reads the edge sample.
    float32 SampleBilinearTexel(int32 texelX, float32 fractionX, int32 texelZ, float32 fractionZ) const;

    // ---- Normal computation ----

    // Compute surface normal at integer grid position using central differences.
    // `spacingX` and `spacingZ` are world-space distances between adjacent samples.
    Mathematics::Vector3 ComputeNormal(int32 x, int32 z,
                                       float32 spacingX, float32 spacingZ) const;

    /// The slope (dh/dx, dh/dz) at integer grid position (x, z): the central difference over one sample each side,
    /// in height units per `spacingX` and `spacingZ`. At an edge a neighbor gives the sample past it; with a null
    /// neighbor the difference is one-sided, over one spacing.
    Mathematics::Vector2 ComputeSlopeWithNeighbor(
        int32 x, int32 z, float32 spacingX, float32 spacingZ,
        const HeightfieldData* neighborLeft,
        const HeightfieldData* neighborRight,
        const HeightfieldData* neighborUp,
        const HeightfieldData* neighborDown) const;

    /// The unit normal normalize(-dh/dx, 1, -dh/dz) of ComputeSlopeWithNeighbor.
    Mathematics::Vector3 ComputeNormalWithNeighbor(
        int32 x, int32 z, float32 spacingX, float32 spacingZ,
        const HeightfieldData* neighborLeft,
        const HeightfieldData* neighborRight,
        const HeightfieldData* neighborUp,
        const HeightfieldData* neighborDown) const;

    // ---- Min/max queries (for quadtree construction) ----

    // Get min/max height in a rectangular region [x0, x0+sizeX) x [z0, z0+sizeZ).
    void GetMinMax(int32 x0, int32 z0, int32 sizeX, int32 sizeZ,
                   float32& outMin, float32& outMax) const;

    // ---- I/O ----

    /// Loads the PNG image `fileBytes`, read from `path`, as 16-bit grayscale. Heights are normalized to [0,1]; `path`
    /// names the file in a decode warning.
    bool LoadFromPNG16(std::span<const uint8_t> fileBytes, const std::filesystem::path& path);

    // Load from the bytes of a raw file (float32 per sample, row-major). False, with the field
    // empty, unless `bytes` holds exactly width x height samples.
    bool LoadFromRawFloat(std::span<const uint8> bytes, uint32 width, uint32 height);

    // Load from the bytes of a raw file (uint16 per sample, little-endian, row-major). Heights are
    // normalized [0, 65535] -> [0, 1]. False, with the field empty, unless `bytes` holds exactly
    // width x height samples.
    bool LoadFromRawUInt16(std::span<const uint8> bytes, uint32 width, uint32 height);

    // ---- Modification ----

    // Fill the entire heightfield with a constant value.
    void Fill(float32 value);

    // Fill with fractal noise. Heights output in [0, amplitude].
    void FillWithNoise(float32 frequency, float32 amplitude, uint32 octaves = 4, uint32 seed = 0);

    // Fill only the samples in [minX, maxX] x [minZ, maxZ] (inclusive, clamped)
    // with the same per-sample noise as FillWithNoise. The noise value depends
    // only on the sample coordinate and parameters, so a region fill is an
    // exact subset of a full fill — used for region-scoped modifier re-bakes.
    void FillRegionWithNoise(float32 frequency, float32 amplitude,
                             int32 minX, int32 minZ, int32 maxX, int32 maxZ,
                             uint32 octaves = 4, uint32 seed = 0);

    // World-space noise: samples are computed using world positions so adjacent
    // tiles with matching world origins produce seamless boundaries.
    void FillWithNoiseWorldSpace(const TerrainNoiseStack& stack,
                                 float32 worldOriginX, float32 worldOriginZ,
                                 float32 worldSizeX, float32 worldSizeZ);

    /// Fills only the samples in [minX, maxX] x [minZ, maxZ] (inclusive, clamped) with
    /// SampleWorldSpaceNoise at each sample's world position, so a region fill is an exact
    /// subset of a full fill.
    /// @param anchorX, anchorZ In meters: the origin of the frame that the field's origin is in. The noise
    ///        reads the anchor and the sample position without rounding their sum. 0 for a field in world 32 bits.
    /// @param minResolvedCellMeters In meters: an octave whose cell is shorter is replaced by its
    ///        mean (SampleWorldSpaceNoise). 0 for a full-detail fill; twice the sample spacing for
    ///        a coarse field that must not alias.
    void FillRegionWithNoiseWorldSpace(const TerrainNoiseStack& stack, float32 anchorX, float32 anchorZ,
                                       float32 worldOriginX, float32 worldOriginZ,
                                       float32 worldSizeX, float32 worldSizeZ,
                                       int32 minX, int32 minZ, int32 maxX, int32 maxZ,
                                       float32 minResolvedCellMeters);

    // Resize and clear to a default value.
    void Resize(uint32 width, uint32 height, float32 defaultValue = 0.0f);

private:
    uint32 m_Width = 0;
    uint32 m_Height = 0;
    std::vector<float32> m_Samples;
};

} // namespace GameEngine::Terrain
