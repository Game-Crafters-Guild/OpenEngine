#pragma once

#include "Types/Types.h"

#include <chrono>

namespace GameEngine::TerrainECS
{

/// Holds teleport mode active for a configured unscaled duration after a camera cut,
/// clamping each update step so one long frame cannot end the hold early.
class TeleportHold
{
public:
    /// Maximum unscaled time subtracted per update so one slow frame cannot end the hold.
    static constexpr std::chrono::duration<float32> kMaxStepDuration = std::chrono::milliseconds(100);

    /// Starts or restarts the hold for `holdDuration`.
    void Restart(std::chrono::duration<float32> holdDuration);

    /// Subtracts at most kMaxStepDuration of positive `deltaSeconds`; non-positive or NaN deltas count no time.
    void Advance(float32 deltaSeconds);

    bool IsActive() const { return m_Active; }

private:
    bool m_Active = false;
    std::chrono::duration<float32> m_Remaining{0.0f};
};

} // namespace GameEngine::TerrainECS
