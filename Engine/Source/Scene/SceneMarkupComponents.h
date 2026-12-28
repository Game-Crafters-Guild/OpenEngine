#pragma once

// The components that a mark-up owns: its title (Name) and its path or region outline (Spline).
// A game drops them on an entity that carries Markup and keeps them on any other entity. Private
// to the scene sources: the scene reader and the scene asset parser share this rule.

#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace GameEngine::Scene
{

inline constexpr std::string_view kMarkupComponent = "Markup";
inline constexpr std::array<std::string_view, 2> kMarkupOwnedComponents = {"Name", "Spline"};

// True when `component` names the mark-up component ("Markup", ignoring case).
inline bool IsMarkupComponent(std::string_view component)
{
    return EqualsIgnoreCase(component, kMarkupComponent);
}

// True when `component` is a component a mark-up owns ("Name" or "Spline", ignoring case):
// stripped on export and skipped on a game read only where Markup is carried.
inline bool IsMarkupOwnedComponent(std::string_view component)
{
    return std::any_of(kMarkupOwnedComponents.begin(), kMarkupOwnedComponents.end(),
                       [component](std::string_view owned) { return EqualsIgnoreCase(component, owned); });
}

} // namespace GameEngine::Scene
