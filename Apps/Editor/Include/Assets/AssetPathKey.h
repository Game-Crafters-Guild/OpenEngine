#pragma once

#include "AssetCore/GUID.h"
#include "AssetCore/PathNormalization.h"
#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cstddef>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace GameEngine {

// Identity key for a filesystem path, used to compare paths that reach the
// asset browser in different spellings: a mount root has the caller's letters,
// while asset paths and file-watch events have the names of the disk. Keying
// both sides through the registry's own normalizer is what makes them meet —
// an unfolded comparison silently never matches, and the browser stops
// reacting to file changes.
//
// Case folding applies on every platform: this key answers "same asset?", which
// the registry defines case-insensitively everywhere, and the result is only
// ever compared, never used to open a file.
inline std::string AssetPathKey(const std::filesystem::path& path)
{
    if (path.empty())
        return std::string();

    std::string key;
    if (path.is_absolute())
    {
        // An already-absolute path needs no current-directory resolution.
        key = AssetPaths::NormalizeForRegistryKey(path);
    }
    else
    {
        std::error_code ec;
        const std::filesystem::path abs = std::filesystem::absolute(path, ec);
        key = AssetPaths::NormalizeForRegistryKey(ec ? path : abs);
    }

    // A directory spelled with a trailing separator keys the same as the same
    // directory without one — lexically_normal keeps that separator, and the
    // two spellings otherwise compare unequal. Roots ("c:/", "/") are left
    // alone: there the separator is the path, not a spelling of one.
    while (key.size() > 1 && key.back() == '/' && key[key.size() - 2] != ':')
        key.pop_back();
    return key;
}

// The file name of `path` in UTF-8 as its folder on disk lists it, for a title; unlike the lexical functions here, this
// reads the folder. It is for a path that a person or a script gave; the path of an asset has the names of the disk.
// The name as given when the folder cannot be read or lists no name that equals it, ignoring case.
inline std::string OnDiskFileName(const std::filesystem::path& path)
{
    std::string name = PathToUtf8(path.filename());
    if (name.empty())
        return name;

    const std::filesystem::path parent = path.parent_path();
    if (parent.empty())
        return name;

    std::error_code ec;
    std::filesystem::directory_iterator it(parent, ec);
    if (ec)
        return name;

    for (const auto& entry : it)
    {
        const std::string candidate = PathToUtf8(entry.path().filename());
        if (candidate == name)
            return name; // exact match on disk; nothing to correct
        if (EqualsIgnoreCase(candidate, name))
            return candidate;
    }
    return name;
}

// `total` file names for a sentence, of which `first` holds the first ones: "a, b and c", or "a, b and 3 more".
inline std::string ListFileNames(std::span<const std::string> first, std::size_t total)
{
    if (total > first.size())
        return std::format("{} and {} more", Join(first, ", "), total - first.size());
    return Join(first, ", ", " and ");
}

// True when `item` sits directly inside `dir` — one level down, not `dir`
// itself. Purely lexical: create and rename events name paths that may not
// exist yet, so this must never consult the filesystem.
inline bool IsDirectChildOfAssetDir(const std::filesystem::path& dir,
                                    const std::filesystem::path& item)
{
    if (dir.empty() || item.empty())
        return false;
    const std::filesystem::path parent = item.parent_path();
    if (parent.empty())
        return false;
    return AssetPathKey(parent) == AssetPathKey(dir);
}

// True when `descendantKey` lies beneath `dirKey` at any depth — not `dirKey`
// itself. Whole path segments are compared, so ".../Rock" does not contain
// ".../Rocks". Takes keys so a caller testing many paths against one directory
// keys the directory once.
inline bool IsUnderAssetDirKey(std::string_view dirKey, std::string_view descendantKey)
{
    if (dirKey.empty() || descendantKey.size() <= dirKey.size())
        return false;
    if (!descendantKey.starts_with(dirKey))
        return false;
    return dirKey.back() == '/' || descendantKey[dirKey.size()] == '/';
}

// True when `descendant` lies beneath `dir` at any depth — not `dir` itself.
inline bool IsUnderAssetDir(const std::filesystem::path& dir,
                            const std::filesystem::path& descendant)
{
    if (dir.empty() || descendant.empty())
        return false;
    return IsUnderAssetDirKey(AssetPathKey(dir), AssetPathKey(descendant));
}

// `path` as the panels and the log show it: relative to the asset root when that is possible.
inline std::string AssetDisplayPath(const std::filesystem::path& path, const std::filesystem::path& assetRoot)
{
    std::error_code error;
    const std::filesystem::path relativePath = std::filesystem::relative(path, assetRoot, error);
    return PathToNativeUtf8((error || relativePath.empty()) ? path : relativePath);
}

// Follow a browsed directory through a rename of itself or one of its
// ancestors, returning where that directory now lives, or nullopt when the
// rename did not move it. Lexical for a sharper reason than the above: once
// the rename has landed `oldPath` no longer exists, so equivalent() and
// relative() report failure rather than an answer. The tail is rebuilt from
// `dir`'s own spelling, which is what the browser navigates with.
inline std::optional<std::filesystem::path> RebaseRenamedAssetDir(
    const std::filesystem::path& dir,
    const std::filesystem::path& oldPath,
    const std::filesystem::path& newPath)
{
    if (dir.empty() || oldPath.empty() || newPath.empty())
        return std::nullopt;

    const std::string oldKey = AssetPathKey(oldPath);
    if (oldKey.empty())
        return std::nullopt;

    std::filesystem::path tail;
    for (std::filesystem::path probe = dir; !probe.empty(); probe = probe.parent_path())
    {
        if (AssetPathKey(probe) == oldKey)
            return tail.empty() ? newPath : newPath / tail;
        if (probe == probe.parent_path())
            break;
        tail = tail.empty() ? probe.filename() : probe.filename() / tail;
    }
    return std::nullopt;
}

// The first free path in the folder of `file` for a document that does not go into `file`: "<stem> (Recovered)<ext>",
// then "<stem> (Recovered 2)<ext>", and a GUID when no number is free. A name that differs from another one only in
// letter case is not free, because the asset registry, and most systems, take the two for one file.
inline std::filesystem::path FreeRecoveredPath(const std::filesystem::path& file)
{
    const auto isTaken = [](const std::filesystem::path& candidate)
    {
        if (FileSystem::IsNameTaken(candidate))
            return true;
        std::error_code error;
        const std::string name = PathToUtf8(candidate.filename());
        std::filesystem::directory_iterator entry(candidate.parent_path(), error);
        for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error))
            if (EqualsIgnoreCase(PathToUtf8(entry->path().filename()), name))
                return true;
        return false;
    };
    const std::string stem = PathToUtf8(file.stem());
    const std::string extension = PathToUtf8(file.extension());
    // In a folder that the user may not search, no name is free.
    constexpr int kLastNumber = 999;
    for (int number = 1; number <= kLastNumber; ++number)
    {
        const std::string suffix = number == 1 ? std::string{} : " " + std::to_string(number);
        std::filesystem::path candidate =
            file.parent_path() / PathFromUtf8(stem + " (Recovered" + suffix + ")" + extension);
        if (!isTaken(candidate))
            return candidate;
    }
    return file.parent_path() / PathFromUtf8(stem + " (Recovered " + GUID::Generate().ToString() + ")" + extension);
}

} // namespace GameEngine
