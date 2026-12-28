#include "Assets/AssetDeletePathGuard.h"

#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <system_error>
#include <utility>

namespace GameEngine
{

namespace
{
// The link under `root` through which `path` leaves it; empty when no link does.
std::filesystem::path FindLinkOutOf(const std::filesystem::path& root, const std::filesystem::path& path)
{
    for (std::filesystem::path folder = path.parent_path(); folder.has_relative_path(); folder = folder.parent_path())
        if (FileSystem::IsLink(folder) && IsAssetPathStrictlyUnder(FileSystem::EntryAsOnDisk(folder), root))
            return folder;
    return {};
}

std::string DescribeRefusal(const std::filesystem::path& root, const std::filesystem::path& path)
{
    const std::string name = PathToUtf8(path.filename());
    const std::filesystem::path link = FindLinkOutOf(root, path);
    if (link.empty())
        return std::format("\"{}\" is not an item in the Assets folder.", name);
    const std::string linkName = PathToUtf8(link.filename());
    return std::format("\"{}\" lies outside the Assets folder, behind the link \"{}\". Delete it in the file manager "
                       "of your system, or delete the link \"{}\".",
                       name, linkName, linkName);
}
} // namespace

AssetsToDelete FindAssetsToDelete(std::span<const std::filesystem::path> paths,
                                  const std::filesystem::path& assetsRoot)
{
    const std::filesystem::path root =
        assetsRoot.empty() ? std::filesystem::path{} : FileSystem::PathAsOnDisk(assetsRoot);
    std::vector<std::filesystem::path> items;
    items.reserve(paths.size());
    for (const std::filesystem::path& path : paths)
    {
        if (path.empty())
            continue;
        std::filesystem::path item = FileSystem::EntryAsOnDisk(path);
        if (!root.empty() && !IsAssetPathStrictlyUnder(item, root))
            return {{}, DescribeRefusal(root, path)};
        items.push_back(std::move(item));
    }
    std::ranges::sort(items);

    // A folder sorts before the items inside it, so an item is compared with the items that stay.
    std::vector<std::filesystem::path> outermost;
    outermost.reserve(items.size());
    for (std::filesystem::path& item : items)
    {
        if (std::ranges::none_of(outermost, [&item](const std::filesystem::path& kept)
                                 { return item == kept || IsAssetPathStrictlyUnder(item, kept); }))
            outermost.push_back(std::move(item));
    }
    return {std::move(outermost), {}};
}

std::vector<LinkAndTarget> LinksAmong(std::span<const std::filesystem::path> items)
{
    std::vector<LinkAndTarget> links;
    for (const std::filesystem::path& item : items)
    {
        if (!FileSystem::IsLink(item))
            continue;
        std::filesystem::path extended;
        std::error_code error;
        const std::filesystem::path written =
            std::filesystem::read_symlink(FileSystem::SystemPathOf(item, extended), error);
        if (error)
            continue;
        // A relative target reads against the folder of the link.
        const std::filesystem::path target = (item.parent_path() / written).lexically_normal();
        links.push_back({item, target, !std::filesystem::exists(FileSystem::SystemPathOf(target, extended), error)});
    }
    return links;
}

std::string DescribeDeletedLinks(std::span<const LinkAndTarget> links)
{
    const LinkAndTarget* first = nullptr;
    std::size_t deleted = 0;
    for (const LinkAndTarget& link : links)
    {
        if (FileSystem::IsEntryOnDisk(link.Link))
            continue;
        if (deleted++ == 0)
            first = &link;
    }
    if (!first)
        return {};
    if (deleted > 1)
        return std::format("{} links were deleted. What they point at stays.", deleted);
    return std::format("The link \"{}\" was deleted. {}: {}", PathToUtf8(first->Link.filename()),
                       first->IsTargetMissing ? "What it points at was gone before" : "What it points at stays",
                       PathToNativeUtf8(first->Target));
}

} // namespace GameEngine
