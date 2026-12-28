#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine {

// True when `child` is a descendant of `parent` — not `parent` itself, and
// with no `..` walk-out. The test reads the paths only: give both as the disk
// has them (FileSystem::EntryAsOnDisk, PathAsOnDisk).
inline bool IsAssetPathStrictlyUnder(const std::filesystem::path& child,
                                     const std::filesystem::path& parent)
{
    const auto rel = child.lexically_relative(parent);
    if (rel.empty() || rel == "." || rel == "..")
        return false;
    for (const auto& part : rel)
    {
        if (part == "..")
            return false;
    }
    return true;
}

/// What a delete of a selection takes.
struct AssetsToDelete
{
    /// Sorted, each one time and none inside another. A link is an item of its own, wherever it points.
    std::vector<std::filesystem::path> Items;
    /// Why the delete takes nothing, for the user to read. Empty when it takes Items.
    std::string Refusal;
};

/// The items that a delete of the selected `paths` takes. It takes none when one of them does not lie under
/// `assetsRoot`, such as a file behind a link that points out of it; an empty `assetsRoot` allows each item.
AssetsToDelete FindAssetsToDelete(std::span<const std::filesystem::path> paths,
                                  const std::filesystem::path& assetsRoot);

/// A link and what it points at, read while the link is there.
struct LinkAndTarget
{
    std::filesystem::path Link;
    std::filesystem::path Target;
    bool IsTargetMissing = false;
};

/// The links among `items` themselves, not the ones inside a folder.
std::vector<LinkAndTarget> LinksAmong(std::span<const std::filesystem::path> items);

/// What the user reads after a delete: which of `links` it took, and that what they pointed at stays. Empty when each
/// link is still there.
std::string DescribeDeletedLinks(std::span<const LinkAndTarget> links);

} // namespace GameEngine
