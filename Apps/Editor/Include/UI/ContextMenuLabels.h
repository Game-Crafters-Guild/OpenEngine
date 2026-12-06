#pragma once

#include "Platform/ContextMenu.h"
#include "Types/FormatNumber.h"

#include <cmath>
#include <cstdint>
#include <string>

// Small formatting pieces shared by the editor's preset menus: a submenu of float
// presets with the current one checked.
namespace GameEngine::Editor::ContextMenuLabels
{

// A preset's row label: the shortest text that reads back as the value.
inline std::string FloatLabel(float v)
{
    return FormatFloat(v);
}

constexpr uint32_t CheckedFlag(bool v)
{
    return v ? MenuItemFlag_Checked : MenuItemFlag_None;
}

// Whether a preset is the current value, within the menus' display precision.
inline bool NearlyEqual(float a, float b)
{
    return std::fabs(a - b) < 1e-4f;
}

} // namespace GameEngine::Editor::ContextMenuLabels
