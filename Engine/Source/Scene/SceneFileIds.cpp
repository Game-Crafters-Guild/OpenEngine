#include "Scene/SceneFileIds.h"

#include "AssetCore/AssetRegistry.h"
#include "Logger/Logger.h"
#include "QuoteScan.h"
#include "Scene/SavedAssetPathTexts.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSectionHeader.h"
#include "Scene/SceneValue.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>

namespace GameEngine::Scene
{
namespace
{
bool IsOrHoldsFileId(const SceneValue& value)
{
    return value.Kind == SceneValueKind::EntityRef || value.Kind == SceneValueKind::ResourceRef ||
           std::ranges::any_of(value.Items, IsOrHoldsFileId);
}

// `value` with the text of `replacement` in the place of each id. `replacement` gets '#' or '$', and the id. An id for
// which it gives nothing stays.
template <class Replacement>
std::string ReplaceFileIds(std::string_view value, const Replacement& replacement)
{
    if (!HasFileId(value))
        return std::string(value);
    std::string replaced;
    QuoteScan quotes(value);
    for (std::size_t at = 0; at < value.size();)
    {
        const char c = value[at];
        if (quotes.IsInText(at) || (c != '#' && c != '$'))
        {
            replaced += c;
            ++at;
            continue;
        }
        // The value reads, so an id ends with its element of the list or the tuple.
        const std::size_t end = std::min(value.find_first_of(",])", at), value.size());
        const std::string_view id = TrimSceneWhitespace(value.substr(at + 1, end - at - 1));
        const std::optional<std::string> text = IsIdentifier(id) ? replacement(c, id) : std::nullopt;
        replaced += text ? std::string_view(*text) : value.substr(at, end - at);
        at = end;
    }
    return replaced;
}

// Whether ValidateDocument finds the id in `document`.
bool HasId(const SceneDoc& document, char kind, std::string_view id)
{
    if (kind == '#')
        return HasResourceOrEmbedId(document, id);
    const auto isNamed = [id](const auto& section) { return section.id == id; };
    return std::ranges::any_of(document.entities, isNamed) || std::ranges::any_of(document.prefabInstances, isNamed);
}

// The asset reference that a save writes for the [resource] `id`. Nothing for an [embed], for a file of no known asset,
// and for a load without a project, which does not know the ids of the assets.
std::optional<std::string> ResourceReferenceText(const SceneReadContext& context, std::string_view id)
{
    AssetReference asset;
    if (!context.Resolver || context.EmbedsById.contains(std::string(id)) ||
        !TryResolveResourceIdToAssetReference(context, id, asset, nullptr))
        return std::nullopt;
    SceneWriteContext save = SceneWriteContext::WithoutWorld();
    save.SceneFile = context.SceneFile;
    save.AssetRoot = context.AssetRoot;
    save.Resolver = context.Resolver;
    return FormatAssetReferenceForSave(
        save, asset.guid, SavedAssetPathTexts(context.AssetRoot).RelativeText(PathFromUtf8(asset.path)));
}

// The value of a property `line`. Empty for a header, a comment, and a line without a value.
std::string_view ValueOf(std::string_view line)
{
    const std::string_view content = TrimSceneWhitespace(line);
    const std::size_t equals = line.find('=');
    if (content.starts_with('[') || content.starts_with(';') || equals == std::string_view::npos)
        return {};
    return line.substr(equals + 1);
}

// Reads `text`, whose [include] lines are of `file`, into `document`. False for a text that does not read.
bool ReadWithIncludes(const std::filesystem::path& file, const std::string& text, const SceneReadOptions& options,
                      SceneDoc& document)
{
    std::string error;
    return ParseDocument(file, text, document, &error) &&
           ExpandDocumentIncludes(file, options, document, &error, nullptr, nullptr);
}
} // namespace

bool HasFileId(std::string_view value)
{
    SceneValue parsed;
    return value.find_first_of("#$") != std::string_view::npos && ParseValue(value, parsed) && IsOrHoldsFileId(parsed);
}

std::string WithAssetReferences(const SceneReadContext& context, std::string_view value)
{
    return ReplaceFileIds(value, [&context](char kind, std::string_view id)
                          { return kind == '#' ? ResourceReferenceText(context, id) : std::nullopt; });
}

// True for the header line of a section that no load reads, so a '#' or '$' in it need not be an id.
static bool IsOfUnknownType(std::string_view headerLine)
{
    std::string type;
    SectionAttributes attributes;
    return ParseSectionHeader(headerLine, type, attributes) && !IsKnownSectionType(type);
}

void QuoteUnknownFileIds(const std::filesystem::path& file, const std::filesystem::path& includesFrom,
                         const SceneReadOptions& options, std::string& text)
{
    if (text.find('#') == std::string::npos && text.find('$') == std::string::npos)
        return;

    std::optional<SceneDoc> document; // read for the first line that has an id
    const auto quoteUnknown = [&document](char kind, std::string_view id) -> std::optional<std::string>
    {
        if (HasId(*document, kind, id))
            return std::nullopt;
        return FormatQuoted(std::string(1, kind).append(id));
    };

    std::string checked;
    std::string_view header;
    for (const std::string_view line : Split(text, '\n'))
    {
        if (const std::string_view trimmed = TrimLineSpace(line); !trimmed.empty() && IsSectionHeaderLine(trimmed))
            header = line;
        std::string checkedLine(line);
        if (const std::string_view value = ValueOf(line); HasFileId(value) && !IsOfUnknownType(header))
        {
            // A file that a load refuses for another reason stays as it is.
            if (!document && !ReadWithIncludes(includesFrom, text, options, document.emplace()))
                return;
            checkedLine.replace(line.size() - value.size(), value.size(), ReplaceFileIds(value, quoteUnknown));
        }
        if (checkedLine != line)
            Logger::Log::Warning("Scene: the save of '{}' writes a value of {} in quotes, because its id is of no "
                                 "object, resource or embed of the file, and the file would not open with it: {}. Set "
                                 "the field in the Inspector, or correct the line in the file",
                                 PathToNativeUtf8(file), header, checkedLine);
        checked.append(checkedLine).append(1, '\n');
    }
    checked.pop_back(); // the last line of Split has no line end
    text = std::move(checked);
}
} // namespace GameEngine::Scene
