#pragma once

// Test-only seam onto the names of a KeptViewNames table. Friended by KeptViewNames.

#include "Engine/Rendering/KeptViewNames.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{
struct KeptViewNamesTestAccess
{
    // True when the table keeps a name of `view`.
    static bool KeepsNamesOf(const KeptViewNames& names, Rendering::ViewId view)
    {
        return std::ranges::any_of(names.m_Names, [view](const auto& entry) { return entry.first.View == view; });
    }
};
} // namespace GameEngine::Engine::Renderer
