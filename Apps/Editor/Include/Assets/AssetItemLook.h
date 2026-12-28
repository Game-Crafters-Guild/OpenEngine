#pragma once

#include <filesystem>

namespace GameEngine
{
class UIElement;

// What an item of the Assets panel shows, a grid tile or a list row. Each part is a style class of the item, and
// theme/views.css gives the class its icon.
struct AssetItemLook
{
    bool IsFolder = false;
    bool IsScene = false;
    bool IsScript = false;
    bool IsVideo = false;
    bool IsMissing = false; // the scene uses the asset, and its file is gone

    // The icon always comes from the theme, so the item asks for no thumbnail.
    bool HasThemeIcon() const { return IsFolder || IsScript || IsMissing; }
};

// A missing asset looks missing, and not like the type that its path has.
AssetItemLook DescribeAssetItem(const std::filesystem::path& path, bool isFolder, bool isMissing);

// Gives `item` the classes of `look` and takes the others off: the views reuse an item for another asset.
void ApplyAssetItemLook(UIElement& item, const AssetItemLook& look);

} // namespace GameEngine
