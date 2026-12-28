#include "TerrainECS/ChangedTexels.h"

#include "TerrainRowBands.h"

#include <algorithm>
#include <cstddef>

namespace GameEngine::TerrainECS
{

namespace
{

// The most rects a record holds before it joins them.
constexpr std::size_t kMaxChangedRects = 4096u;

} // namespace

void ChangedTexels::Add(const BakeBandRegion& rect)
{
    if (Whole)
        return;
    Rects.push_back(rect);
    if (Rects.size() < kMaxChangedRects)
        return;
    // A drag writes the same ground many times, which joins exactly. Rects that stay many become their bounds.
    MakeDisjointRects(Rects, kGroundCellSamples);
    if (Rects.size() < kMaxChangedRects / 2u)
        return;
    BakeBandRegion bounds = Rects.front();
    for (const BakeBandRegion& changed : Rects)
        bounds = UnionOf(bounds, changed);
    Rects.assign(1u, bounds);
}

void ChangedTexels::MarkWhole()
{
    Whole = true;
    Rects.clear();
}

void ChangedTexels::Clear()
{
    Whole = false;
    Rects.clear();
}

} // namespace GameEngine::TerrainECS
