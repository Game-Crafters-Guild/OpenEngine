#pragma once

#include "Mathematics/WorldPosition.h"

#include <chrono>

namespace GameEngine::Editor::SceneTools
{

/// A pointer stroke's hold of the Terrain Brush: the exact surface point under the pointer and the time the
/// brush rests there. The brush dabs once a frame at the latest point, for the time since the frame
/// before and at most kMaxDabSeconds, so the height follows the time held, whatever the pointer's event
/// rate, and a stalled frame does not land as one tall dab.
class TerrainBrushPointerHold
{
public:
    static constexpr float kMaxDabSeconds = 0.25f;

    /// The press at `point`: the hold's time starts at the next frame.
    void Press(const Mathematics::WorldPosition& point);
    /// The pointer moved to `point` while the brush is held.
    void Move(const Mathematics::WorldPosition& point);
    /// The release, or a press the editor cancelled: no frame dabs after it.
    void Release() { m_Held = false; }
    bool IsHeld() const { return m_Held; }

    /// The dab of the frame at `now`: the latest point, and the seconds since the frame before. False while
    /// the brush is not held, and at the first frame after the press, where the hold's time starts.
    bool FrameDab(std::chrono::steady_clock::time_point now, Mathematics::WorldPosition& outPoint, float& outSeconds);

private:
    bool m_Held = false;
    bool m_Timed = false; // a frame after the press set m_LastFrame
    Mathematics::WorldPosition m_Point{};
    std::chrono::steady_clock::time_point m_LastFrame{};
};

} // namespace GameEngine::Editor::SceneTools
