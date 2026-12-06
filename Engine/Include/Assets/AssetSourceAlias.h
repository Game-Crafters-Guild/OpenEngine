#pragma once

#include "Types/StringUtils.h"

#include <string>
#include <string_view>

// The spelling rule for asset source aliases (AssetSourceDesc::Alias): the form
// a mounted source is registered under and an "alias:path" reference names.
namespace GameEngine::AssetPathSyntax
{
/// The spelling a registered source keeps: surrounding whitespace trimmed,
/// lower-cased (AssetManager::RegisterSource stores this form).
inline std::string NormalizeAssetSourceAlias(std::string_view alias)
{
    return ToLowerAscii(TrimWhitespaceView(alias));
}

/// True for a normalized alias that is non-empty and uses only ASCII letters,
/// ASCII digits, '-' and '_'; AssetManager::RegisterSource refuses any other.
inline bool IsValidAssetSourceAlias(std::string_view alias)
{
    if (alias.empty())
        return false;
    for (char c : alias)
    {
        if (!(IsAsciiAlphanumeric(c) || c == '_' || c == '-'))
            return false;
    }
    return true;
}
} // namespace GameEngine::AssetPathSyntax
