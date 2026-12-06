#pragma once

#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Terrain/TerrainNoiseFrame.h"
#include "Terrain/TerrainNoiseStack.h"

#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace GameEngine::Terrain
{
class HeightfieldData;
}

namespace GameEngine::PageStreaming
{

class HeightmapMipChain;

/// What a generated height field holds.
enum class GeneratedHeightSource : uint8
{
    Noise = 0,     ///< the terrain's base noise (Terrain/Heightfield.h, SampleWorldSpaceNoise)
    Flat = 1,      ///< zero everywhere
    Heightmap = 2, ///< a decoded heightmap (Terrain/Heightfield.h, SampleBilinear)
    Function = 3,  ///< a height function the game registers (GeneratedHeightLattice::FunctionRow)
};

/// The lattice of a tiled terrain whose base is evaluated rather than cooked: its tile grid, whose
/// tiles share their edge samples, and the source. Level 0 is the tiles' own samples.
struct GeneratedHeightLattice
{
    GeneratedHeightSource Source = GeneratedHeightSource::Flat;
    float32 TerrainOriginX = 0.0f; ///< tile (0, 0)'s corner in the terrain's bake frame
    float32 TerrainOriginZ = 0.0f;
    float32 NoiseAnchorX = 0.0f; ///< the bake frame's anchor in 32 bits: the Noise source reads anchor + frame position
    float32 NoiseAnchorZ = 0.0f;
    float32 TileWorldSize = 0.0f;  ///< meters per tile side
    uint32 TileSamples = 0;        ///< samples per tile side, shared edge included
    uint32 TilesX = 0;
    uint32 TilesZ = 0;
    Terrain::TerrainNoiseStack Noise; ///< the Noise source's stack, as the terrain's tile fill uses it
    /// The Heightmap source's samples (mip 0) and their tent mips, spread over AuthoredSizeX x AuthoredSizeZ
    /// meters from the terrain's corner and clamped past them. Null or empty: zero everywhere. One chain for
    /// each decoded heightmap (TerrainService::ResolveHeightmapMips), shared by every lattice on it.
    std::shared_ptr<const HeightmapMipChain> Heightmap;
    float32 AuthoredSizeX = 0.0f;
    float32 AuthoredSizeZ = 0.0f;
    /// The Function source's row: normalized heights at (localX[i], localZ) meters from the terrain's corner,
    /// relief under `minResolvedWavelength` meters replaced by its mean. False when the row has no heights
    /// (the function is gone or returned a non-finite height): the page is then not filled. Thread-safe.
    std::function<bool(float32 localZ, std::span<const float32> localX, float32 minResolvedWavelength,
                       std::span<float32> outNormalized)>
        FunctionRow;
    /// Changes when the Function source's function, seed or band changes.
    uint64 FunctionIdentity = 0;
};

/// The lowest and highest height over a region, in meters.
struct PageHeightRange
{
    float32 Min = 0.0f;
    float32 Max = 0.0f;
};

/// The lattice of a planet whose base is generated: six EqualAngleCube faces of FaceSamples a
/// side around the reference radius, and the height of the relief at a direction.
struct GeneratedPlanetLattice
{
    float64 ReferenceRadius = 0.0; ///< R, in meters
    /// Level-0 samples along a face's side: m x 2^k + 1 with m at most 128, as PlanetCookRequest.
    uint32 FaceSamples = 0;
    /// h = r - R in meters at each unit direction of a row, into `outHeights` (the same size). Relief
    /// whose wavelength on the unit sphere is under `minResolvedArc` radians is replaced by its mean;
    /// 0 keeps all of it. Thread-safe.
    std::function<void(std::span<const Mathematics::Vector3> directions, float32 minResolvedArc,
                       std::span<float32> outHeights)>
        HeightRow;
    /// The range of HeightRow at every direction within `chord` (a straight-line distance) of a unit
    /// direction, at `minResolvedArc` and at 0. Conservative. Thread-safe.
    std::function<PageHeightRange(const Mathematics::Vector3& direction, float32 chord, float32 minResolvedArc)>
        HeightRange;
};

/// The page provider of a terrain whose base is noise, flat, a decoded heightmap or a function: a page is evaluated
/// on demand, with no store and no cook, the same in the editor and the Player.
///
/// Level 0 is byte-identical to the terrain's tile fill (TerrainECS FillTiledBaseRegion): a sample
/// is evaluated at the world position its owning tile computes for it (a tile owns its samples
/// but its last row and column, which the next tile owns; the grid's last tile owns its own). A
/// coarser level is evaluated at its own spacing with the octaves finer than twice that spacing
/// band-limited away, never filtered from level 0. Samples past the lattice's edge repeat the edge
/// position.
///
/// A heightmap's coarser level reads the lattice's HeightmapMipChain, which the provider shares and does
/// not build. Along the heightmap's finer axis, a level blends mip m, the coarsest mip with no fewer
/// intervals per meter than the level, toward mip m + 1 by the level's place between them in log2 of their
/// interval counts. A level on a mip's interval count reads that mip alone. On the heightmap's own grid, a
/// level is the store's level before quantization.
///
/// A planet's page holds h = r - R at each sample's direction (EqualAngleSampleDirection), band-limited
/// as on the plane. An apron sample past a face's side is the neighbor face's (PageFaceNeighbor), past
/// a cube corner the corner sample. Thread-safe: FillPage is a pure function of the lattice and address.
class GeneratedHeightPageProvider
{
public:
    explicit GeneratedHeightPageProvider(const GeneratedHeightLattice& lattice);
    /// A planet's provider; empty (every FillPage false) when the lattice is not valid.
    explicit GeneratedHeightPageProvider(GeneratedPlanetLattice planet);

    const GeneratedHeightLattice& Lattice() const { return m_Lattice; }
    /// Faces of the pyramid: six on a planet, else one.
    uint32 FaceCount() const { return m_Planet.HeightRow ? kPageStoreMaxFaces : 1u; }
    /// The pyramid of the lattice, as a store of its level-0 size would have it.
    const std::vector<PageStoreLevel>& Levels() const { return m_Levels; }

    /// Fills a page's kPageSampleCount samples (row-major, apron included): normalized heights on
    /// the plane, meters above R on a planet.
    /// False when the address is outside the pyramid or the lattice is empty.
    bool FillPage(const PageAddress& address, std::span<float32> outSamples) const;

    /// Fills a planet page's owned samples and `margin` samples past each side, row-major; past a face's
    /// side the neighbor face's sample, past a cube corner the corner sample. `outDirections`, when not
    /// empty, receives each sample's unit direction, the one its height is evaluated at. False for a planar
    /// provider, an address outside the pyramid, a margin above kPageSurfaceWindowMarginSamples or a wrong
    /// span size.
    bool FillPlanetWindow(const PageAddress& address, uint32 margin, std::span<float32> outSamples,
                          std::span<Mathematics::Vector3> outDirections) const;

    /// A planet page's height range: every sample FillPage writes to it, apron included, and the
    /// relief at every level under it. Conservative. The address must be inside the pyramid.
    PageHeightRange PlanetPageHeightRange(const PageAddress& address) const;

private:
    // A bilinear read of one mip of the heightmap at the heightmap's UV.
    struct HeightmapMipRead
    {
        HeightmapMipRead() = default;
        HeightmapMipRead(const HeightmapMipChain& chain, uint32 mip);
        float32 Sample(float32 u, float32 v) const;

        const Terrain::HeightfieldData* Mip = nullptr;
        float32 ScaleU = 1.0f; // the factors from the heightmap's UV to the mip's
        float32 ScaleV = 1.0f;
    };
    // What a level reads: its finer mip, blended toward the next coarser mip by CoarserWeight (0: one read).
    struct HeightmapLevelRead
    {
        HeightmapMipRead Finer;
        HeightmapMipRead Coarser;
        float32 CoarserWeight = 0.0f;
    };

    float32 WorldX(uint32 level0Index) const;
    float32 WorldZ(uint32 level0Index) const;
    float64 PlanetLevel0Arc() const;
    float32 PlanetMinResolvedArc(uint32 level) const;
    void BuildHeightmapReads();

    GeneratedHeightLattice m_Lattice;
    // The Noise source's stack in the lattice's frame, split once for every page.
    Terrain::TerrainNoiseFrame m_NoiseFrame;
    GeneratedPlanetLattice m_Planet;
    std::vector<PageStoreLevel> m_Levels;
    float32 m_Level0Spacing = 0.0f;
    std::vector<HeightmapLevelRead> m_HeightmapReads; // one for each level; empty when the source is not a heightmap
};

} // namespace GameEngine::PageStreaming
