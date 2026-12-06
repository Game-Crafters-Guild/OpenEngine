#pragma once

#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"
#include "Types/Types.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::TerrainECS
{

/// The box mean (SurfaceRuleBoxMean) of one rule's weights over a plane, one row at a time from the top, for the
/// columns and rows of an output rect only. It holds 2 r + 2 rows of integer column sums: a band stays in the
/// cache, and the means have the same bits in any order of rows or columns.
class SurfaceRuleBoxRows
{
  public:
    /// Starts a plane of `width` x `height` samples. Each radius is clamped to the plane, and the box
    /// shrinks at the plane's edge (SurfaceRuleBoxRadiusAt). The means are made for the columns
    /// [firstX, lastX] of the rows [firstZ, lastZ].
    void Begin(uint32 width, uint32 height, uint32 radiusX, uint32 radiusZ, uint32 firstX, uint32 lastX,
               uint32 firstZ, uint32 lastZ)
    {
        assert(firstX <= lastX && lastX < width && firstZ <= lastZ && lastZ < height);
        m_Width = width;
        m_Height = height;
        m_BoxX = static_cast<int32>(std::min(radiusX, width));
        m_BoxZ = static_cast<int32>(std::min(radiusZ, height));
        m_FirstX = firstX;
        m_OutWidth = lastX - firstX + 1u;
        m_LastZ = lastZ;
        m_RingRows = 2u * static_cast<uint32>(m_BoxZ) + 2u;
        m_Fed = 0;
        m_NextZ = firstZ;
        // Only a box of one sample reads a weight itself: at a corner of the plane, or with a radius of 0.
        m_KeepLastRow = (m_BoxX == 0 || firstX == 0u || lastX + 1u == width) &&
                        (m_BoxZ == 0 || firstZ == 0u || lastZ + 1u == height);
        // The scratch only grows: every value a row reads is written first.
        GrowTo(m_RowPrefix, std::size_t{width} + 1u);
        GrowTo(m_ColumnSums, static_cast<std::size_t>(m_RingRows) * m_OutWidth);
        GrowTo(m_PositiveRows, m_RingRows);
        GrowTo(m_LastRow, width);
    }

    /// True when every output row has its means.
    bool Done() const { return m_NextZ > m_LastZ; }

    /// True when the next output row has all the rows of its box.
    bool RowReady() const
    {
        if (Done())
            return false;
        const int32 z = static_cast<int32>(m_NextZ);
        return m_Fed > static_cast<uint32>(z + ReachZ(z));
    }

    /// The plane row of the next output row.
    uint32 ReadyRow() const { return m_NextZ; }

    /// Adds the next row of the plane: `weights` holds `width` values. Take or skip every ready row first.
    void AddRow(std::span<const float32> weights)
    {
        assert(!RowReady() && m_Fed < m_Height && weights.size() >= m_Width);
        bool positive = false;
        for (uint32 x = 0; x < m_Width; ++x)
            positive |= weights[x] > 0.0f;
        // A box of one sample is the sample itself (TakeRow reads the last row added), so it keeps no sums.
        if (m_BoxX > 0 || m_BoxZ > 0)
        {
            const std::size_t slot = static_cast<std::size_t>(m_Fed % m_RingRows) * m_OutWidth;
            const std::size_t previous =
                static_cast<std::size_t>((m_Fed + m_RingRows - 1u) % m_RingRows) * m_OutWidth;
            const std::span<uint64> sums(m_ColumnSums.data() + slot, m_OutWidth);
            if (m_Fed == 0u)
                std::fill(sums.begin(), sums.end(), uint64{0});
            else
                std::copy_n(m_ColumnSums.begin() + static_cast<std::ptrdiff_t>(previous), m_OutWidth, sums.begin());
            // A row with no weight above 0 has a bit count of 0 at every sample, so it adds nothing to the sums.
            if (positive)
                AddRowSums(weights, sums);
        }
        m_PositiveRows[m_Fed % m_RingRows] =
            (m_Fed > 0u ? m_PositiveRows[(m_Fed + m_RingRows - 1u) % m_RingRows] : 0u) + (positive ? 1u : 0u);
        if (m_KeepLastRow)
            std::copy_n(weights.begin(), m_Width, m_LastRow.begin());
        ++m_Fed;
    }

    /// True when no weight in the rows of the ready row's box is above 0, so that each mean of the row is
    /// 0 or a weight at or under 0.
    bool ReadyRowIsZero() const
    {
        assert(RowReady());
        const int32 z = static_cast<int32>(m_NextZ);
        const int32 reachZ = ReachZ(z);
        const uint32 upTo = m_PositiveRows[static_cast<uint32>(z + reachZ) % m_RingRows];
        const uint32 before = z - reachZ > 0 ? m_PositiveRows[static_cast<uint32>(z - reachZ - 1) % m_RingRows] : 0u;
        return upTo == before;
    }

    /// Writes the means of the ready row's columns to `out` (one a column from firstX) and moves to the
    /// next output row.
    void TakeRow(std::span<float32> out)
    {
        assert(RowReady() && out.size() >= m_OutWidth);
        const int32 z = static_cast<int32>(m_NextZ);
        const int32 reachZ = ReachZ(z);
        const uint64* upTo =
            m_ColumnSums.data() + static_cast<std::size_t>(static_cast<uint32>(z + reachZ) % m_RingRows) * m_OutWidth;
        // The sums before the box's first row: none when the box starts at row 0.
        const uint64* before = z - reachZ > 0 ? m_ColumnSums.data() +
                                                    static_cast<std::size_t>(static_cast<uint32>(z - reachZ - 1) % m_RingRows) *
                                                        m_OutWidth
                                              : nullptr;
        const uint32 first = InteriorFirst();
        const uint32 end = std::max(first, InteriorEnd());
        for (uint32 column = 0; column < first; ++column)
            out[column] = EdgeMean(column, reachZ, upTo, before);
        if (m_BoxX == 0 && reachZ == 0)
        {
            // A box of one sample is the sample itself, unquantized: only the last row added has one.
            assert(m_NextZ + 1u == m_Fed);
            for (uint32 column = first; column < end; ++column)
                out[column] = m_LastRow[m_FirstX + column];
        }
        else if (MeanFitsInt32(m_BoxX, reachZ))
        {
            // Every interior box has the full width, so one divisor serves the row. A sum under 2^31 has
            // a high word of 0, and 0 * 2^32 + low is low: the bits of SurfaceRuleBoxMean.
            const float32 count = static_cast<float32>(2 * m_BoxX + 1) * static_cast<float32>(2 * reachZ + 1);
            const float32 divisor = count * kSurfaceRuleBoxWeightScale;
            for (uint32 column = first; column < end; ++column)
            {
                const uint64 sum = upTo[column] - (before ? before[column] : 0u);
                out[column] = static_cast<float32>(static_cast<int32>(sum)) / divisor;
            }
        }
        else
        {
            for (uint32 column = first; column < end; ++column)
                out[column] = SurfaceRuleBoxMean(upTo[column] - (before ? before[column] : 0u), m_BoxX, reachZ);
        }
        for (uint32 column = end; column < m_OutWidth; ++column)
            out[column] = EdgeMean(column, reachZ, upTo, before);
        ++m_NextZ;
    }

    /// The box mean of `plane` (`width` x `height`, row-major) at every sample, written to `out`. The
    /// object is the scratch, which the next call may reuse.
    void MeanOfPlane(std::span<const float32> plane, uint32 width, uint32 height, uint32 radiusX, uint32 radiusZ,
                     std::span<float32> out)
    {
        if (width == 0u || height == 0u)
            return;
        Begin(width, height, radiusX, radiusZ, 0u, width - 1u, 0u, height - 1u);
        for (uint32 z = 0; z < height; ++z)
        {
            AddRow(plane.subspan(static_cast<std::size_t>(z) * width, width));
            while (RowReady())
                TakeRow(out.subspan(static_cast<std::size_t>(ReadyRow()) * width, width));
        }
    }

    /// Moves to the next output row without making its means.
    void SkipRow()
    {
        assert(RowReady());
        ++m_NextZ;
    }

  private:
    // The first output column whose box has the full radius on both sides.
    uint32 InteriorFirst() const
    {
        const uint32 boxX = static_cast<uint32>(m_BoxX);
        return boxX > m_FirstX ? std::min(boxX - m_FirstX, m_OutWidth) : 0u;
    }

    // One past the last output column whose box has the full radius on both sides.
    uint32 InteriorEnd() const
    {
        const uint32 boxX = static_cast<uint32>(m_BoxX);
        if (m_Width < boxX + 1u || m_Width - 1u - boxX < m_FirstX)
            return 0u;
        return std::min(m_Width - boxX - m_FirstX, m_OutWidth);
    }

    // True when a box of the full width and `reachZ` rows sums to under 2^31.
    static bool MeanFitsInt32(int32 boxX, int32 reachZ)
    {
        const uint64 samples = static_cast<uint64>(2 * boxX + 1) * static_cast<uint64>(2 * reachZ + 1);
        return samples * static_cast<uint64>(kSurfaceRuleBoxWeightScale) < (uint64{1} << 31u);
    }

    // SurfaceRuleBoxMean at an output column, with the box shrunk at the plane's edge.
    float32 EdgeMean(uint32 column, int32 reachZ, const uint64* upTo, const uint64* before) const
    {
        const int32 x = static_cast<int32>(m_FirstX + column);
        const int32 reachX = SurfaceRuleBoxRadiusAt(x, static_cast<int32>(m_Width) - 1, m_BoxX);
        // A box of one sample is the sample itself, unquantized: only the last row added has one.
        if (reachX == 0 && reachZ == 0)
        {
            assert(m_NextZ + 1u == m_Fed);
            return m_LastRow[static_cast<std::size_t>(x)];
        }
        return SurfaceRuleBoxMean(upTo[column] - (before ? before[column] : 0u), reachX, reachZ);
    }

    // Adds the bit sum of `weights` across each output column's box to `sums`.
    void AddRowSums(std::span<const float32> weights, std::span<uint64> sums)
    {
        m_RowPrefix[0] = 0u;
        for (uint32 x = 0; x < m_Width; ++x)
            m_RowPrefix[x + 1u] = m_RowPrefix[x] + SurfaceRuleBoxWeightBits(weights[x]);
        const uint32 first = InteriorFirst();
        const uint32 end = std::max(first, InteriorEnd());
        for (uint32 column = 0; column < first; ++column)
            sums[column] += EdgeRowSum(column);
        const std::size_t boxX = static_cast<std::size_t>(m_BoxX);
        for (uint32 column = first; column < end; ++column)
        {
            const std::size_t x = static_cast<std::size_t>(m_FirstX) + column;
            sums[column] += m_RowPrefix[x + boxX + 1u] - m_RowPrefix[x - boxX];
        }
        for (uint32 column = end; column < m_OutWidth; ++column)
            sums[column] += EdgeRowSum(column);
    }

    // The bit sum of the last row's prefix across an output column's box, shrunk at the plane's edge.
    uint64 EdgeRowSum(uint32 column) const
    {
        const int32 x = static_cast<int32>(m_FirstX + column);
        const int32 reachX = SurfaceRuleBoxRadiusAt(x, static_cast<int32>(m_Width) - 1, m_BoxX);
        return m_RowPrefix[static_cast<std::size_t>(x + reachX + 1)] - m_RowPrefix[static_cast<std::size_t>(x - reachX)];
    }

    template <typename T>
    static void GrowTo(std::vector<T>& values, std::size_t count)
    {
        if (values.size() < count)
            values.resize(count);
    }

    int32 ReachZ(int32 z) const { return SurfaceRuleBoxRadiusAt(z, static_cast<int32>(m_Height) - 1, m_BoxZ); }

    uint32 m_Width = 0;
    uint32 m_Height = 0;
    int32 m_BoxX = 0;
    int32 m_BoxZ = 0;
    uint32 m_FirstX = 0;
    uint32 m_OutWidth = 0;
    uint32 m_LastZ = 0;
    uint32 m_RingRows = 0;
    uint32 m_Fed = 0;   // the rows added
    uint32 m_NextZ = 0; // the next output row
    bool m_KeepLastRow = false; // a box of one sample reads the last row added
    std::vector<uint64> m_RowPrefix;    // the SurfaceRuleBoxWeightBits of the last row added, summed from x = 0
    std::vector<uint64> m_ColumnSums;   // a ring of rows: row j holds the row sums of rows 0 to j, per output column
    std::vector<uint32> m_PositiveRows; // a ring of rows: row j holds how many of rows 0 to j have a weight above 0
    std::vector<float32> m_LastRow;     // the weights of the last row added
};

} // namespace GameEngine::TerrainECS
