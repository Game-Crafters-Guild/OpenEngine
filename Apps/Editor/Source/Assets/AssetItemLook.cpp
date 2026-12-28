#include "Assets/AssetItemLook.h"

#include "AssetCore/AssetTypes.h"
#include "Types/PathUtils.h"
#include "UI/UIElement.h"

#include <string>
#include <utility>

namespace GameEngine
{

AssetItemLook DescribeAssetItem(const std::filesystem::path& path, bool isFolder, bool isMissing)
{
    if (isMissing)
        return {.IsMissing = true};
    if (isFolder)
        return {.IsFolder = true};
    AssetItemLook look;
    const std::string extension = LowerCaseExtension(path);
    look.IsScene = extension == ".scene";
    look.IsScript = extension == ".cs" || GetAssetTypeFromExtension(extension) == AssetType::NativeSource;
    look.IsVideo = extension == ".mp4" || extension == ".mov" || extension == ".avi" || extension == ".mkv" ||
                   extension == ".m4v" || extension == ".webm" || extension == ".wmv";
    return look;
}

void ApplyAssetItemLook(UIElement& item, const AssetItemLook& look)
{
    const std::pair<const char*, bool> classes[] = {{"folder", look.IsFolder},
                                                    {"scene", look.IsScene},
                                                    {"script", look.IsScript},
                                                    {"video", look.IsVideo},
                                                    {"missing-asset", look.IsMissing}};
    for (const auto& [name, isSet] : classes)
    {
        if (isSet)
            item.AddClass(name);
        else
            item.RemoveClass(name);
    }
}

} // namespace GameEngine
