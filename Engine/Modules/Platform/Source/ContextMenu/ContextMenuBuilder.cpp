#include "Platform/ContextMenu.h"

#include <algorithm>
#include <unordered_map>

namespace GameEngine {

namespace {

// The ids of rows that only say something. A menu gives an icon and a tooltip to the row of an id, and 0 is no row.
// No command has an id from here up.
constexpr uint32_t kFirstLabelRowId = 0xFFFF0000u;

// Whether the path of another row continues `path`.
bool HasRowBelow(const std::vector<ContextMenuItemDesc>& items, const std::string& path)
{
    const auto continues = [&path](const ContextMenuItemDesc& item)
    {
        return item.Path.size() > path.size() && item.Path[path.size()] == '/' && item.Path.starts_with(path);
    };
    return std::ranges::any_of(items, continues);
}

struct PathParts {
    std::vector<std::string> segments;
};

static PathParts SplitPath(const std::string& path) {
    PathParts result;
    std::string current;
    for (char c : path) {
        if (c == '/') {
            if (!current.empty()) {
                result.segments.push_back(current);
                current.clear();
            }
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        result.segments.push_back(current);
    }
    return result;
}

} // namespace

void BuildContextMenuFromPaths(
    INativeContextMenu* menu,
    const std::vector<ContextMenuItemDesc>& items,
    bool SortByPriorityThenPath)
{
    if (!menu) return;

    std::vector<ContextMenuItemDesc> sorted = items;
    if (SortByPriorityThenPath) {
        std::sort(sorted.begin(), sorted.end(), [](const ContextMenuItemDesc& a, const ContextMenuItemDesc& b) {
            if (a.Priority != b.Priority) return a.Priority < b.Priority;
            return a.Path < b.Path;
        });
    }

    std::unordered_map<std::string, uint32_t> prefixToMenuId;
    uint32_t nextLabelRowId = kFirstLabelRowId;

    for (const ContextMenuItemDesc& desc : sorted) {
        if (desc.Path.empty()) {
            continue;
        }

        PathParts parts = SplitPath(desc.Path);
        if (parts.segments.empty()) continue;

        std::string prefix;
        uint32_t parentId = 0;

        for (size_t i = 0; i < parts.segments.size(); ++i) {
            const std::string& segment = parts.segments[i];
            if (segment.empty()) continue;

            if (!prefix.empty()) prefix += '/';
            prefix += segment;
            const bool isLeaf = (i + 1 == parts.segments.size());

            auto it = prefixToMenuId.find(prefix);
            if (!isLeaf) {
                uint32_t menuId = 0;
                if (it == prefixToMenuId.end()) {
                    menuId = menu->AddSubMenu(parentId, segment);
                    prefixToMenuId.emplace(prefix, menuId);
                } else {
                    menuId = it->second;
                }
                parentId = menuId;
            } else {
                // Special leaf: separators can be injected by using a segment of "-" or "---*".
                // This keeps path-based menus simple while allowing callers to add dividers
                // within a submenu.
                if (segment == "-" || segment.starts_with("---"))
                {
                    menu->AddSeparator(parentId);
                    continue;
                }
                // Leaf: a command, a row that only says something, or the submenu that other paths continue.
                const bool isLabel = desc.CommandId == 0 && !HasRowBelow(sorted, prefix);
                if (desc.CommandId != 0 || isLabel) {
                    const uint32_t rowId = isLabel ? nextLabelRowId++ : desc.CommandId;
                    menu->AddItem(parentId, segment, rowId, isLabel ? desc.Flags | MenuItemFlag_Disabled : desc.Flags);
                    if (!desc.IconPath.empty()) {
                        menu->SetItemIcon(rowId, desc.IconPath);
                    }
                    if (!desc.Shortcut.empty()) {
                        menu->SetItemShortcut(rowId, desc.Shortcut);
                    }
                    if (!desc.Tooltip.empty()) {
                        menu->SetItemTooltip(rowId, desc.Tooltip);
                    }
                } else {
                    uint32_t menuId = 0;
                    if (it == prefixToMenuId.end()) {
                        menuId = menu->AddSubMenu(parentId, segment);
                        prefixToMenuId.emplace(prefix, menuId);
                    }
                    else {
                        menuId = it->second;
                    }
                    if (!desc.IconPath.empty()) {
                        menu->SetSubMenuIcon(menuId, desc.IconPath);
                    }
                }
            }
        }
    }
}

} // namespace GameEngine
