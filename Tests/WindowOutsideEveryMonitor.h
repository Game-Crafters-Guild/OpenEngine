#pragma once

#include "Platform/Display.h"

#include <algorithm>
#include <cstdint>

namespace GameEngine::Testing
{
/// The x of a window's client area that puts the window right of every monitor, at any y, so the
/// window shows on no monitor. macOS moves a window with a title bar back onto a monitor. The gap holds
/// the window frame left of the client area. The monitor query can start the window system
/// (Platform::EnumerateMonitors).
inline int32_t XRightOfEveryMonitor()
{
    constexpr int32_t kGapRightOfTheMonitors = 200;
    int32_t right = 0;
    for (const Platform::MonitorInfo& monitor : Platform::EnumerateMonitors())
        right = std::max(right, monitor.x + monitor.width);
    return right + kGapRightOfTheMonitors;
}
} // namespace GameEngine::Testing
