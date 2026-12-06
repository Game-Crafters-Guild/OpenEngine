#include "TeleportHold.h"

#include <algorithm>

namespace GameEngine::TerrainECS
{

namespace
{
// Ends the hold at or below this residue so float32 frame-delta sums do not cost an extra update.
constexpr std::chrono::duration<float32> kHoldEndTolerance = std::chrono::microseconds(1);
} // namespace

void TeleportHold::Restart(std::chrono::duration<float32> holdDuration)
{
    m_Active = true;
    m_Remaining =
        holdDuration > std::chrono::duration<float32>{0.0f} ? holdDuration : std::chrono::duration<float32>{0.0f};
}

void TeleportHold::Advance(float32 deltaSeconds)
{
    if (!m_Active || !(deltaSeconds > 0.0f))
        return;
    m_Remaining -= std::min(std::chrono::duration<float32>(deltaSeconds), kMaxStepDuration);
    if (m_Remaining <= kHoldEndTolerance)
    {
        m_Active = false;
        m_Remaining = std::chrono::duration<float32>{0.0f};
    }
}

} // namespace GameEngine::TerrainECS
