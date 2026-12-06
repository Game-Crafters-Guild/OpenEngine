#pragma once

#include "TerrainSurface/TerrainRuleRowWeights/SurfaceRuleBoxRows.h"
#include "Types/Types.h"

#include <cassert>
#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::TerrainECS
{

/// The box means (SurfaceRuleBoxRows) of each rule of a set over a plane, one row at a time: write each
/// rule's weights of the next row to WeightsToAdd, then call AddRow. A row is ready for all rules at once.
/// The scratch only grows: keep the object for the next plane of the same thread.
class SurfaceRuleBoxRowSet
{
  public:
    /// Starts `ruleCount` boxes (at least one) over a plane of `width` x `height` samples, with the
    /// radii and the output rect [firstX, lastX] x [firstZ, lastZ] of SurfaceRuleBoxRows::Begin.
    void Begin(std::size_t ruleCount, uint32 width, uint32 height, uint32 radiusX, uint32 radiusZ, uint32 firstX,
               uint32 lastX, uint32 firstZ, uint32 lastZ)
    {
        assert(ruleCount > 0u);
        m_RuleCount = ruleCount;
        m_Width = width;
        m_OutWidth = lastX - firstX + 1u;
        if (m_Boxes.size() < ruleCount)
            m_Boxes.resize(ruleCount);
        for (std::size_t r = 0; r < ruleCount; ++r)
            m_Boxes[r].Begin(width, height, radiusX, radiusZ, firstX, lastX, firstZ, lastZ);
        // The scratch only grows: a row writes every value it reads.
        if (m_Weights.size() < static_cast<std::size_t>(width) * ruleCount)
            m_Weights.resize(static_cast<std::size_t>(width) * ruleCount);
        if (m_Rows.size() < static_cast<std::size_t>(m_OutWidth) * ruleCount)
            m_Rows.resize(static_cast<std::size_t>(m_OutWidth) * ruleCount);
        if (m_RowIsZero.size() < ruleCount)
            m_RowIsZero.resize(ruleCount);
    }

    /// The `width` condition weights of rule `rule` on the next plane row, for the caller to write.
    std::span<float32> WeightsToAdd(std::size_t rule)
    {
        return std::span<float32>(m_Weights).subspan(rule * m_Width, m_Width);
    }

    /// Adds the next plane row of every rule from WeightsToAdd. Take every ready row first.
    void AddRow()
    {
        for (std::size_t r = 0; r < m_RuleCount; ++r)
            m_Boxes[r].AddRow(std::span<const float32>(m_Weights).subspan(r * m_Width, m_Width));
    }

    /// True when every output row has its means.
    bool Done() const { return m_Boxes[0].Done(); }

    /// True when the next output row has all the rows of its box.
    bool RowReady() const { return m_Boxes[0].RowReady(); }

    /// The plane row of the next output row.
    uint32 ReadyRow() const { return m_Boxes[0].ReadyRow(); }

    /// Makes the means of every rule on the ready row and moves to the next output row. A rule with
    /// no weight above 0 in the row's box makes none: its Row is empty.
    void TakeRow()
    {
        assert(RowReady());
        for (std::size_t r = 0; r < m_RuleCount; ++r)
        {
            SurfaceRuleBoxRows& box = m_Boxes[r];
            m_RowIsZero[r] = box.ReadyRowIsZero() ? 1u : 0u;
            if (m_RowIsZero[r] != 0u)
                box.SkipRow();
            else
                box.TakeRow(std::span<float32>(m_Rows).subspan(r * m_OutWidth, m_OutWidth));
        }
    }

    /// The means of rule `rule` on the row TakeRow made, one a column of the output rect from firstX,
    /// or an empty span when each mean of the row is 0 or a weight at or under 0.
    std::span<const float32> Row(std::size_t rule) const
    {
        if (m_RowIsZero[rule] != 0u)
            return {};
        return std::span<const float32>(m_Rows).subspan(rule * m_OutWidth, m_OutWidth);
    }

  private:
    std::size_t m_RuleCount = 0;
    uint32 m_Width = 0;
    uint32 m_OutWidth = 0;
    std::vector<SurfaceRuleBoxRows> m_Boxes; // one a rule
    std::vector<float32> m_Weights;          // one plane row of condition weights a rule, row after row
    std::vector<float32> m_Rows;             // one output row of means a rule
    std::vector<uint8> m_RowIsZero;          // one a rule: the rule's Row is empty
};

} // namespace GameEngine::TerrainECS
