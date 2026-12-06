#include "PageStreaming/Height/HeightmapMipChain.h"

#include "PageFieldFilter.h"

#include "Terrain/Heightfield.h"

#include <cassert>

namespace GameEngine::PageStreaming
{
namespace
{

// Row `row` of `field`, edge-clamped.
const float32* ClampedRow(const Terrain::HeightfieldData& field, int64 row)
{
    return field.GetRawSamples() + static_cast<std::size_t>(ClampIndex(row, field.GetHeight())) * field.GetWidth();
}

// The tent mip of `finer`: sample j at finer sample 2j.
Terrain::HeightfieldData HeightTentMip(const Terrain::HeightfieldData& finer)
{
    Terrain::HeightfieldData coarser(finer.GetWidth() / 2u + 1u, finer.GetHeight() / 2u + 1u);
    for (uint32 row = 0; row < coarser.GetHeight(); ++row)
    {
        const int64 center = 2 * static_cast<int64>(row);
        HeightTentRow({ClampedRow(finer, center - 1), ClampedRow(finer, center), ClampedRow(finer, center + 1)},
                      finer.GetWidth(), coarser.GetMutableSamples() + static_cast<std::size_t>(row) * coarser.GetWidth(),
                      coarser.GetWidth());
    }
    return coarser;
}

} // namespace

HeightmapMipChain::HeightmapMipChain(std::shared_ptr<const Terrain::HeightfieldData> heightmap)
    : m_Heightmap(std::move(heightmap))
{
    assert(m_Heightmap && "a mip chain is built from a decoded heightmap");
    // A mip of at most two samples on each axis is the last: a coarser one would have the same size.
    const Terrain::HeightfieldData* finer = m_Heightmap.get();
    while (!finer->IsEmpty() && (finer->GetWidth() > 2u || finer->GetHeight() > 2u))
    {
        m_Coarser.push_back(HeightTentMip(*finer));
        finer = &m_Coarser.back();
    }
}

HeightmapMipChain::~HeightmapMipChain() = default;

uint32 HeightmapMipChain::MipCount() const
{
    return static_cast<uint32>(m_Coarser.size()) + 1u;
}

const Terrain::HeightfieldData& HeightmapMipChain::Mip(uint32 mip) const
{
    assert(mip < MipCount());
    return mip == 0 ? *m_Heightmap : m_Coarser[mip - 1u];
}

} // namespace GameEngine::PageStreaming
