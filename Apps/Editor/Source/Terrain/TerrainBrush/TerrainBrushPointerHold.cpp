#include "Terrain/TerrainBrush/TerrainBrushPointerHold.h"

#include <algorithm>

namespace GameEngine::Editor::SceneTools
{

void TerrainBrushPointerHold::Press(const Mathematics::WorldPosition& point)
{
    m_Held = true;
    m_Timed = false;
    m_Point = point;
}

void TerrainBrushPointerHold::Move(const Mathematics::WorldPosition& point)
{
    if (m_Held)
        m_Point = point;
}

bool TerrainBrushPointerHold::FrameDab(std::chrono::steady_clock::time_point now, Mathematics::WorldPosition& outPoint,
                                       float& outSeconds)
{
    if (!m_Held)
        return false;
    if (!m_Timed)
    {
        m_LastFrame = now;
        m_Timed = true;
        return false;
    }
    const float elapsed = std::chrono::duration<float>(now - m_LastFrame).count();
    outSeconds = std::clamp(elapsed, 0.0f, kMaxDabSeconds);
    m_LastFrame = now;
    outPoint = m_Point;
    return true;
}

} // namespace GameEngine::Editor::SceneTools
