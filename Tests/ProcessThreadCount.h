#pragma once

#include <cstddef>

namespace GameEngine::TestUtils
{

// The threads of this process, or 0 on a platform with no census.
// The platform headers stay in ProcessThreadCount.cpp: <windows.h> declares a global GUID, which makes the engine's GUID
// ambiguous in a file that says `using namespace GameEngine;`.
size_t CountProcessThreads();

} // namespace GameEngine::TestUtils
