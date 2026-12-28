#pragma once

#include "ECS/ECS.h"
#include "Mathematics/WorldPosition.h"

#include <chrono>
#include <cstddef>
#include <vector>

namespace GameEngine::Editor::SceneTools
{

/// One dab of a held Terrain Brush: the exact surface point, the terrain under it, and the seconds the brush rested
/// there.
struct HeldDab
{
    Mathematics::WorldPosition Point{};
    ECS::EntityHandle Terrain{};
    float Seconds = 0.0f;
};

/// A pointer stroke's hold of the Terrain Brush: the path of surface points under the pointer and the time the brush
/// rests on it. Each frame lays dabs along the path since the last dab, a spacing apart, for the time since the frame
/// before and at most kMaxDabSeconds, shared among them. So the height follows the time held, whatever the pointer's
/// event rate, a fast drag leaves no gaps, and a stalled frame does not land as one tall dab.
class TerrainBrushPointerHold
{
public:
    static constexpr float kMaxDabSeconds = 0.25f;

    /// The press at `point` on `terrain`: the hold's time starts at the next frame.
    void Press(const Mathematics::WorldPosition& point, ECS::EntityHandle terrain);
    /// The pointer moved to `point` on `terrain` while the brush is held.
    void Move(const Mathematics::WorldPosition& point, ECS::EntityHandle terrain);
    /// The pointer moved off every surface while the brush is held: no frame dabs until a Move, and the path starts
    /// again at that Move's point.
    void MoveOffSurface();
    /// The release, or a press the editor cancelled: no frame dabs after it.
    void Release() { m_Held = false; }
    bool IsHeld() const { return m_Held; }

    /// Fills `outDabs` with the dabs of the frame at `now`: points `spacing` meters apart along the path from the last
    /// dab, or one dab at the latest point when the path is shorter than `spacing` (a brush held still). The rest of
    /// the path waits for the next frame. Empty while the brush is not held or is off every surface, and at the first
    /// frame after the press, where the hold's time starts.
    void FrameDabs(std::chrono::steady_clock::time_point now, float spacing, std::vector<HeldDab>& outDabs);

private:
    // A frame lays at most this many dabs: on a longer path the dabs lie farther apart than the spacing.
    static constexpr std::size_t kMaxDabsPerFrame = 64;

    struct PathPoint
    {
        Mathematics::WorldPosition Point{};
        ECS::EntityHandle Terrain{};
    };

    // One dab of `seconds` at the latest point (a brush held still, or moved less than the spacing); the path then
    // starts there.
    void DabAtLatest(float seconds, std::vector<HeldDab>& outDabs);

    bool m_Held = false;
    bool m_Timed = false;      // a frame after the press set m_LastFrame
    bool m_OffSurface = false; // the pointer left every surface; the next Move starts the path again
    PathPoint m_Start{};       // the last dab, or the press: where the path starts
    std::vector<PathPoint> m_Path; // the pointer's points after m_Start, in order
    std::chrono::steady_clock::time_point m_LastFrame{};
};

} // namespace GameEngine::Editor::SceneTools
