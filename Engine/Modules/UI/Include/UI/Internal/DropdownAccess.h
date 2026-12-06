#pragma once

#include "UI/Controls/Dropdown.h"

#include <vector>

namespace GameEngine
{

// A Dropdown's popup parts, for tests and tooling. Not part of the control's public API.
struct DropdownAccess
{
    static ScrollView* ItemsScrollView(const Dropdown& dropdown) { return dropdown.m_ItemsScroll; }
    static const std::vector<Label*>& ItemRows(const Dropdown& dropdown) { return dropdown.m_ItemRows; }
    static int HighlightedIndex(const Dropdown& dropdown) { return dropdown.m_HighlightedIndex; }
};

} // namespace GameEngine
