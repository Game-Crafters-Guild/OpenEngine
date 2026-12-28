#pragma once

#include <chrono>

namespace GameEngine::TestUtils
{

// A clock on which no time passes: work with a time budget ends on its count alone, on any machine.
inline std::chrono::steady_clock::time_point StoppedClock()
{
    return std::chrono::steady_clock::time_point{};
}

} // namespace GameEngine::TestUtils
