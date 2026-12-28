#pragma once
#include "Assets/AssetSourceAlias.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>

// Shared source-private spelling of authored asset source URLs.
namespace GameEngine::AssetPathSyntax
{
/// True when `assetPath` has a ':' after its first part or two ':' in its first part, as `Assets/C:x` or `pkg:C:D:x`.
/// On Windows such a ':' starts a drive (the join leaves the root) or a file stream, so the resolver refuses the path.
inline bool HasColonAfterPrefix(const std::filesystem::path& assetPath)
{
    using Char = std::filesystem::path::value_type;
    const Char separators[] = {Char('/'), std::filesystem::path::preferred_separator, Char(0)};
    const auto& text = assetPath.native();
    const size_t colon = text.find(Char(':'));
    if (colon == text.npos)
        return false;
    return text.find_first_of(separators) < colon || text.find(Char(':'), colon + 1) != text.npos;
}

/// Logs one Warning for each distinct refused path, the first time it is refused. Any thread.
void WarnRefusedColonPath(const std::filesystem::path& assetPath);

/// HasColonAfterPrefix, and the Warning for a refused path. Ask it before an authored relative path is joined to a
/// folder: a refused path names no file, and no fallback joins it.
inline bool WarnIfColonAfterPrefix(const std::filesystem::path& assetPath)
{
    if (!HasColonAfterPrefix(assetPath))
        return false;
    WarnRefusedColonPath(assetPath);
    return true;
}

inline std::filesystem::path NormalizeRelativeAssetPath(std::filesystem::path relativeAssetPath)
{
    // On Windows a path beginning with a separator has a root-directory but no
    // root-name, so is_absolute() is false; joining it makes `source.Root /
    // relativePath` replace everything after the drive (C:/Package/Assets plus
    // /Textures/foo.png becomes C:/Textures/foo.png). Rooted spellings reach
    // this normalization from every resolution route (the inline `package:/x`
    // split and both ResolveAssetPath overloads), and genuinely absolute paths
    // early-return in the callers before getting here — so in this context any
    // root portion is source-relative noise. Strip it.
    if (relativeAssetPath.has_root_path())
        relativeAssetPath = relativeAssetPath.relative_path();
    if (relativeAssetPath.empty())
        return relativeAssetPath;

    // Accept either "Icons/Foo.png" or "Assets/Icons/Foo.png" for any Assets-root source.
    // This prevents accidentally resolving to "<...>/Assets/Assets/...".
    auto it = relativeAssetPath.begin();
    if (it == relativeAssetPath.end())
        return relativeAssetPath;

    // UTF-8 on every platform: path::string() converts through the Windows code page and throws for a
    // character that the code page does not have.
    const std::u8string first = it->u8string();
    if (!EqualsIgnoreCase(std::string_view(reinterpret_cast<const char*>(first.data()), first.size()), "assets"))
        return relativeAssetPath;

    std::filesystem::path stripped;
    ++it;
    for (; it != relativeAssetPath.end(); ++it)
    {
        stripped /= *it;
    }
    // A bare "Assets" names the root, as "Assets/x" names root/x.
    return stripped.empty() ? std::filesystem::path(".") : stripped;
}

inline bool TrySplitAssetSourcePrefix(const std::filesystem::path& assetPath,
                                      std::string& outSourceAlias,
                                      std::filesystem::path& outRelativeAssetPath)
{
    outSourceAlias.clear();
    outRelativeAssetPath.clear();
    if (assetPath.empty() || assetPath.is_absolute() || HasColonAfterPrefix(assetPath))
        return false;

    // UTF-8 on every platform, with no second copy: a game splits a constant path each frame.
    const std::u8string ref = assetPath.generic_u8string();
    if (ref.empty())
        return false;

    const size_t colon = ref.find(u8':');
    if (colon == std::u8string::npos || colon == 0 || colon + 1 >= ref.size())
        return false;

    // Ignore drive-letter forms such as "C:foo" (Windows).
    if (colon == 1 && std::isalpha(static_cast<unsigned char>(ref[0])))
        return false;

    outSourceAlias = NormalizeAssetSourceAlias(
        std::string_view(reinterpret_cast<const char*>(ref.data()), colon));
    // The remainder may be rooted (`package:/Textures/foo.png` is the canonical
    // alias URL spelling); NormalizeRelativeAssetPath strips the root portion.
    outRelativeAssetPath = NormalizeRelativeAssetPath(std::filesystem::path(ref.substr(colon + 1)));
    return IsValidAssetSourceAlias(outSourceAlias) && !outRelativeAssetPath.empty();
}
} // namespace GameEngine::AssetPathSyntax
