#pragma once

#include "Types/Types.h"

#include <algorithm>
#include <vector>

namespace GameEngine::Pathfinding
{

// The surface may rise above the lower side of a step by the height of that step within a square
// of the given reach. Spread along Z only where a step exists, then check X only where a triangle
// rises above the ground tolerance. A flat patch never needs the grid.
class NavStepHeights
{
public:
    void BeginPatch(int32 width, int32 depth, int32 reach)
    {
        m_Width = width;
        m_Depth = depth;
        m_Reach = reach;
        m_Columns.clear();
    }

    void Mark(int32 x, int32 z, float32 height)
    {
        if (m_Columns.empty())
            m_Columns.resize(static_cast<size_t>(m_Width) * m_Depth);
        const int32 last = std::min(z + m_Reach, m_Depth - 1);
        for (int32 row = std::max(z - m_Reach, 0); row <= last; ++row)
        {
            float32& current = m_Columns[static_cast<size_t>(row) * m_Width + x];
            current = std::max(current, height);
        }
    }

    // The largest step in the square reaches this height if any of its columns does.
    bool Reaches(int32 x, int32 z, float32 height) const
    {
        if (m_Columns.empty())
            return false;
        const size_t row = static_cast<size_t>(z) * m_Width;
        const int32 last = std::min(x + m_Reach, m_Width - 1);
        for (int32 column = std::max(x - m_Reach, 0); column <= last; ++column)
            if (m_Columns[row + column] >= height)
                return true;
        return false;
    }

private:
    int32 m_Width = 0;
    int32 m_Depth = 0;
    int32 m_Reach = 0;
    std::vector<float32> m_Columns;
};

} // namespace GameEngine::Pathfinding
