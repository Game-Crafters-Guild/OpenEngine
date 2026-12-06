#pragma once

#include "Mathematics/Interpolation.h"
#include "Mathematics/Rect.h"

#include <array>
#include <cstdint>

namespace GameEngine::CBTTerrain
{

/// The height-change grid: kHeightChangeCellSide cells a side over terrain UV [0,1]^2, with an OR pyramid of
/// kHeightChangeLevels levels (256, 128, ..., 1 cells a side), a bit a cell. The words are CBTFrameSlot.heightCells.
inline constexpr uint32_t kHeightChangeCellSide = 256u;
inline constexpr uint32_t kHeightChangeLevels = 9u;
inline constexpr uint32_t kHeightChangeBits = (kHeightChangeCellSide * kHeightChangeCellSide * 4u - 1u) / 3u;
inline constexpr uint32_t kHeightChangeWords = (kHeightChangeBits + 127u) / 128u * 4u; // whole uvec4s

/// Where a planar terrain's height changed: the bounds of the marked rects with area (terrain UV) and the cells
/// every marked rect touches. Classify re-evaluates a bisector whose UV box meets both, so scattered changes cost
/// only their own cells.
class HeightChangeCells
{
public:
    /// Marks every cell that `rect` (terrain UV, clamped to [0,1]) touches and grows the bounds by it when it has area
    /// (Rect::Union). A rect with an inverted or NaN edge marks nothing.
    void Mark(const Mathematics::Rect& rect)
    {
        if (!(rect.Right() >= rect.X && rect.Bottom() >= rect.Y))
            return;
        const float minU = Math::Clamp01(rect.X);
        const float minV = Math::Clamp01(rect.Y);
        const float maxU = Math::Clamp01(rect.Right());
        const float maxV = Math::Clamp01(rect.Bottom());
        m_Bounds = m_Bounds.Union(Mathematics::Rect::FromEdges(minU, minV, maxU, maxV));
        // CBT_HeightCellsMeet mirrors this cell rule on the GPU.
        const Mathematics::RectInt cells = rect.UnitGridCells(kHeightChangeCellSide);
        const uint32_t x0 = static_cast<uint32_t>(cells.X), x1 = static_cast<uint32_t>(cells.Right() - 1);
        const uint32_t z0 = static_cast<uint32_t>(cells.Y), z1 = static_cast<uint32_t>(cells.Bottom() - 1);
        for (uint32_t level = 0; level < kHeightChangeLevels; ++level)
        {
            const uint32_t side = kHeightChangeCellSide >> level;
            for (uint32_t z = z0 >> level; z <= (z1 >> level); ++z)
            {
                const uint32_t row = LevelOffset(level) + z * side;
                SetBits(row + (x0 >> level), row + (x1 >> level));
            }
        }
    }

    /// Marks the whole terrain.
    void MarkAll() { Mark(Mathematics::Rect{0.0f, 0.0f, 1.0f, 1.0f}); }

    /// Adds `other`'s rects: the bounds grow to hold both and the cells are ORed.
    void Unite(const HeightChangeCells& other)
    {
        if (!other.AnyCellMarked())
            return;
        m_Bounds = m_Bounds.Union(other.m_Bounds);
        for (uint32_t i = 0; i < kHeightChangeWords; ++i)
            m_Words[i] |= other.m_Words[i];
    }

    /// Clears the bounds and every cell.
    void Clear() { *this = HeightChangeCells{}; }

    /// True once a rect was marked. A zero-area rect counts: it marks the cell under it.
    bool AnyCellMarked() const
    {
        const uint32_t root = LevelOffset(kHeightChangeLevels - 1u); // the 1 x 1 level's bit, which every mark sets
        return ((m_Words[root >> 5u] >> (root & 31u)) & 1u) != 0u;
    }
    /// True when a marked rect had area. Classify reads the cells only then: zero-area marks alone re-evaluate nothing.
    bool HasArea() const { return !m_Bounds.IsEmpty(); }

    /// The smallest rect that holds every marked rect with area, in terrain UV. Empty (Rect{}) while none had area.
    const Mathematics::Rect& Bounds() const { return m_Bounds; }
    /// The cell bits, level 0 first, each level row by row in V: the words the GPU reads as CBTFrameSlot.heightCells.
    const std::array<uint32_t, kHeightChangeWords>& Words() const { return m_Words; }

private:
    // The first bit of pyramid level `level`, whose side is kHeightChangeCellSide >> level cells.
    static constexpr uint32_t LevelOffset(uint32_t level)
    {
        const uint32_t side = kHeightChangeCellSide >> level;
        return (kHeightChangeCellSide * kHeightChangeCellSide - side * side) * 4u / 3u;
    }

    // Sets bits first to last, inclusive.
    void SetBits(uint32_t first, uint32_t last)
    {
        static_assert(LevelOffset(kHeightChangeLevels) == kHeightChangeBits, "the levels fill the bits");
        for (uint32_t word = first >> 5u; word <= (last >> 5u); ++word)
        {
            const uint32_t low = word == (first >> 5u) ? (first & 31u) : 0u;
            const uint32_t high = word == (last >> 5u) ? (last & 31u) : 31u;
            m_Words[word] |= (0xFFFFFFFFu >> (31u - high)) & (0xFFFFFFFFu << low);
        }
    }

    Mathematics::Rect m_Bounds{};
    std::array<uint32_t, kHeightChangeWords> m_Words{};
};

static_assert(kHeightChangeBits == 87381u && kHeightChangeWords == 2732u, "nine levels from 256 x 256 cells");

} // namespace GameEngine::CBTTerrain
