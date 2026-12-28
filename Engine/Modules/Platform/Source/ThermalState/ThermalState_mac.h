#pragma once

#include "Platform/ThermalState.h"

namespace GameEngine::Platform::Detail
{

/// Maps a raw NSProcessInfoThermalState value to ThermalState.
ThermalState MapAppleThermalState(long rawState);

} // namespace GameEngine::Platform::Detail
