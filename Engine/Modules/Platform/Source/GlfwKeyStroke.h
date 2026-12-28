#pragma once

#include "Platform/KeyStroke.h"

namespace GameEngine::Platform
{

/// The key of a GLFW key callback: the place that GLFW reports, with what the current layout prints there.
KeyStroke ReadKeyStroke(int key);

} // namespace GameEngine::Platform
