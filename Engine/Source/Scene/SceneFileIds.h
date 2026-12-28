#pragma once

// The ids that mean something in one file only: `#id`, a [resource] or an [embed] of the file, and `$id`, an object of
// it. A load refuses a whole file for one id that the file does not have (ValidateDocument). Private to the scene IO
// sources.

#include <filesystem>
#include <string>
#include <string_view>

namespace GameEngine::Scene
{
struct SceneReadContext;
struct SceneReadOptions;

// Whether `value`, the text of a property, has such an id. The text of a string has none.
bool HasFileId(std::string_view value);

// `value` with the asset reference of a save in the place of each id of a [resource] of the file of `context`: a kept
// line can go into another file, and its module can load after the file closed. The id of an [embed] stays, because only
// a load that reads the id makes the asset of the embed.
std::string WithAssetReferences(const SceneReadContext& context, std::string_view value);

// Puts each id that `text`, the text of the scene or prefab file `file`, does not have in quotes, with one Warning for
// the line. The [include] lines of `text` are of the file `includesFrom`.
void QuoteUnknownFileIds(const std::filesystem::path& file, const std::filesystem::path& includesFrom,
                         const SceneReadOptions& options, std::string& text);
} // namespace GameEngine::Scene
