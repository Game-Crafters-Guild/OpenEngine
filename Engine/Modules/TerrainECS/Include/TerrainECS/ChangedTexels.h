#pragma once

#include "TerrainECS/BakeBandRegion.h"

#include <vector>

namespace GameEngine::TerrainECS
{

// The texels of one field that changed since the field's one reader took them.
struct ChangedTexels
{
    std::vector<BakeBandRegion> Rects; // they can overlap; empty while Whole is set
    bool Whole = false;

    // Adds the texels of `rect`. A long record joins its rects, so it stays bounded while its reader waits.
    void Add(const BakeBandRegion& rect);
    void MarkWhole();
    void Clear();
};

} // namespace GameEngine::TerrainECS
