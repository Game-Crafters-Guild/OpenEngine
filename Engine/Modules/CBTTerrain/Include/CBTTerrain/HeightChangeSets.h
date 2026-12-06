#pragma once

#include "CBTTerrain/HeightChangeCells.h"

namespace GameEngine::CBTTerrain
{

/// A terrain's height changes by what changed. TexelCells: its height texture's texels (an upload, an edit) and the
/// atlas arm's slot uploads, residency rows and coarse field. PageCells: only the height pages that resolve the
/// texture (a page assign, a fade step). The readers of the texture take TexelCells alone.
struct HeightChangeSets
{
    HeightChangeCells TexelCells;
    HeightChangeCells PageCells;

    /// True once a rect was marked in either set (HeightChangeCells::AnyCellMarked).
    bool AnyCellMarked() const { return TexelCells.AnyCellMarked() || PageCells.AnyCellMarked(); }

    /// Clears both sets.
    void Clear()
    {
        TexelCells.Clear();
        PageCells.Clear();
    }
};

} // namespace GameEngine::CBTTerrain
