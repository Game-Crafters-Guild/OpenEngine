#pragma once

#include <cstdint>

namespace GameEngine::Platform
{

/// Host thermal pressure level, ordered by ascending severity for >= comparisons.
enum class ThermalState : std::uint8_t
{
    Unknown = 0, ///< The platform provides no thermal-pressure API.
    Nominal,     ///< System operates within normal thermal limits.
    Fair,        ///< Thermal pressure is slightly elevated; fan speed may increase.
    Serious,     ///< Thermal pressure is high; system performance may drop.
    Critical,    ///< Thermal pressure is critical; aggressive throttling is active.
};

#if defined(__APPLE__)
/// Returns the host thermal pressure level from NSProcessInfo.processInfo.thermalState.
/// Safe to call from any thread.
ThermalState GetThermalState();
#else
/// Returns Unknown on platforms without a thermal-pressure API.
inline ThermalState GetThermalState()
{
    return ThermalState::Unknown;
}
#endif

} // namespace GameEngine::Platform
