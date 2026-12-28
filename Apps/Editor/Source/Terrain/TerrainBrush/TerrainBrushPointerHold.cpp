#include "Terrain/TerrainBrush/TerrainBrushPointerHold.h"

#include "Mathematics/Vector3.h"

#include <algorithm>
#include <cstddef>

namespace GameEngine::Editor::SceneTools
{

void TerrainBrushPointerHold::Press(const Mathematics::WorldPosition& point, ECS::EntityHandle terrain)
{
    m_Held = true;
    m_Timed = false;
    m_OffSurface = false;
    m_Start = {point, terrain};
    m_Path.clear();
}

void TerrainBrushPointerHold::Move(const Mathematics::WorldPosition& point, ECS::EntityHandle terrain)
{
    if (!m_Held)
        return;
    if (m_OffSurface)
    {
        // The path does not cross the ground the pointer was not over.
        m_OffSurface = false;
        m_Start = {point, terrain};
        m_Path.clear();
        return;
    }
    m_Path.push_back({point, terrain});
}

void TerrainBrushPointerHold::MoveOffSurface()
{
    if (m_Held)
        m_OffSurface = true;
}

void TerrainBrushPointerHold::DabAtLatest(float seconds, std::vector<HeldDab>& outDabs)
{
    if (!m_Path.empty())
        m_Start = m_Path.back();
    m_Path.clear();
    outDabs.push_back({m_Start.Point, m_Start.Terrain, seconds});
}

void TerrainBrushPointerHold::FrameDabs(std::chrono::steady_clock::time_point now, float spacing,
                                        std::vector<HeldDab>& outDabs)
{
    outDabs.clear();
    if (!m_Held)
        return;
    if (!m_Timed)
    {
        m_LastFrame = now;
        m_Timed = true;
        return;
    }
    const float seconds = std::clamp(std::chrono::duration<float>(now - m_LastFrame).count(), 0.0f, kMaxDabSeconds);
    m_LastFrame = now;
    if (m_OffSurface)
        return;

    float length = 0.0f;
    Mathematics::WorldPosition from = m_Start.Point;
    for (const PathPoint& to : m_Path)
    {
        length += (to.Point - from).Length();
        from = to.Point;
    }
    if (m_Path.empty() || !(spacing > 0.0f) || length < spacing)
    {
        DabAtLatest(seconds, outDabs);
        return;
    }

    const float step = std::max(spacing, length / static_cast<float>(kMaxDabsPerFrame));
    float untilDab = step;
    std::size_t lastDabSegment = 0;
    from = m_Start.Point;
    for (std::size_t index = 0; index < m_Path.size(); ++index)
    {
        const PathPoint& to = m_Path[index];
        const Mathematics::Vector3 segment = to.Point - from;
        const float segmentLength = segment.Length();
        float along = 0.0f;
        while (segmentLength - along >= untilDab)
        {
            along += untilDab;
            untilDab = step;
            outDabs.push_back({from + segment * (along / segmentLength), to.Terrain, 0.0f});
            lastDabSegment = index;
        }
        untilDab -= segmentLength - along;
        from = to.Point;
    }
    if (outDabs.empty())
    {
        // Rounding left the last step short of the path's end.
        DabAtLatest(seconds, outDabs);
        return;
    }
    const float share = seconds / static_cast<float>(outDabs.size());
    for (HeldDab& dab : outDabs)
        dab.Seconds = share;
    // The next frame's path starts at the last dab and goes on through the points after it.
    m_Start = {outDabs.back().Point, outDabs.back().Terrain};
    m_Path.erase(m_Path.begin(), m_Path.begin() + static_cast<std::ptrdiff_t>(lastDabSegment));
}

} // namespace GameEngine::Editor::SceneTools
