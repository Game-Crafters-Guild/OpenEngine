#pragma once

#include "Types/Types.h"

#include <memory>
#include <vector>

namespace GameEngine::Terrain
{
class HeightfieldData;
}

namespace GameEngine::PageStreaming
{

/// The tent pyramid of a decoded heightmap: mip m + 1 is mip m under a cooked store's HeightTent filter,
/// (n / 2 + 1) samples on each axis, sample j at mip m's sample 2j. Mip 0 is the heightmap. The last mip
/// has at most two samples on each axis. It does not change after construction: any thread reads it.
class HeightmapMipChain
{
public:
    /// Builds every mip on the calling thread: it reads each heightmap sample about three times and
    /// writes about a third as many samples as the heightmap holds.
    explicit HeightmapMipChain(std::shared_ptr<const Terrain::HeightfieldData> heightmap);
    ~HeightmapMipChain();

    /// The mips of the chain, the heightmap included.
    uint32 MipCount() const;
    /// Mip `mip`, below MipCount. Mip 0 is the heightmap.
    const Terrain::HeightfieldData& Mip(uint32 mip) const;

private:
    std::shared_ptr<const Terrain::HeightfieldData> m_Heightmap;
    std::vector<Terrain::HeightfieldData> m_Coarser; // mip m + 1 at index m
};

} // namespace GameEngine::PageStreaming
