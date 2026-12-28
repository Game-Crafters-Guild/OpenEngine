#include "Assets/Parsers/SceneAssetParser.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "../../Scene/QuoteScan.h"
#include "../../Scene/SceneMarkupComponents.h"
#include "../../Scene/SceneSectionHeader.h"

#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/InlineVector.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{

namespace
{

constexpr std::string_view kNullGuid = "00000000-0000-0000-0000-000000000000";

// Strip surrounding double-quotes, if any.
std::string_view UnquoteIfPresent(std::string_view s) noexcept
{
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        return s.substr(1, s.size() - 2);
    return s;
}

// The part of a value that can name an asset. A text with escapes has a line break, so it names none.
std::string_view ReferenceTextOf(std::string_view value) noexcept
{
    return value.starts_with(Scene::kEscapedTextStart) ? std::string_view() : UnquoteIfPresent(value);
}

// The text that a load reads from `value`: a text in quotes, or a name without them.
std::string TextOf(std::string_view value)
{
    std::string text;
    return Scene::ParseQuotedString(value, text) ? text : std::string(value);
}

// Attribute lookup inside a bracketed AssetRef body: `key="value"`. Returns an
// empty view when the key is absent or its value is not double-quoted.
std::string_view FindBracketAttr(std::string_view body, std::string_view key)
{
    size_t i = 0;
    while ((i = body.find(key, i)) != std::string_view::npos)
    {
        const bool tokenStart = i == 0 || body[i - 1] == ' ' || body[i - 1] == '\t';
        size_t j = i + key.size();
        if (!tokenStart || j >= body.size() || body[j] != '=')
        {
            i = j;
            continue;
        }
        ++j;
        if (j >= body.size() || body[j] != '"')
        {
            i = j;
            continue;
        }
        const size_t start = j + 1;
        const size_t end = body.find('"', start);
        if (end == std::string_view::npos)
            return {};
        return body.substr(start, end - start);
    }
    return {};
}

// The value of `key` in a section header that the scene reader read, empty when the header has no such key.
std::string_view HeaderValue(const Scene::SectionAttributes& attributes, std::string_view key)
{
    return Scene::FindAttribute(attributes, key).value_or(std::string_view{});
}

// A [resource] path as an edge target: empty when it is not valid UTF-8 text.
std::string_view ResourcePathTarget(std::string_view path)
{
    return IsValidUtf8(path) ? path : std::string_view{};
}

void WarnInvalidUtf8ResourcePath(const std::filesystem::path& filePath,
                                 size_t lineNumber,
                                 std::string_view resourceId)
{
    const std::string file = PathToUtf8(filePath);
    if (!resourceId.empty() && IsValidUtf8(resourceId) && !ContainsControlCharacter(resourceId))
    {
        Logger::Log::Warning(
            "'{}' line {}: the path of [resource id=\"{}\"] is not UTF-8 text, so the scene does not use the "
            "file it names and an export does not ship it. Save the file as UTF-8 text.",
            file, lineNumber, resourceId);
        return;
    }
    Logger::Log::Warning(
        "'{}' line {}: the path of [resource] is not UTF-8 text, so the scene does not use the file it names "
        "and an export does not ship it. Save the file as UTF-8 text.",
        file, lineNumber);
}

// The edges of one asset reference that carries a GUID, a path, or both, resolved as the
// runtime resolves it (ResolveResourcePath and TryResolveAssetReference in SceneIO.cpp):
// the GUID first, the path when the GUID is absent, null, or one the registry does not
// know. The parser cannot see the registry, and the registry caches the edges past this
// call, so a reference that carries both becomes two edges, the GUID's first. A live
// GUID and its path name one asset, which the walk visits once; a path no file is at
// resolves to no dependency. Neither, as in an empty `[]`, is no edge.
void EmitAssetRefEdges(const DepEdge& base, std::string_view guidStr, std::string_view pathStr,
                       uint32_t& ordinal, DepEdgeSink& sink)
{
    if (ParserExtraction::LooksLikeGuid(guidStr) && guidStr != kNullGuid)
    {
        DepEdge edge = base;
        edge.Target = GUID(std::string(guidStr).c_str());
        edge.Ordinal = ordinal++;
        if (IsValidDepEdge(edge))
            sink.Emit(std::move(edge));
    }
    if (!pathStr.empty())
    {
        DepEdge edge = base;
        edge.TargetPath = ParserExtraction::NormalizeAuthoredPath(pathStr);
        edge.Ordinal = ordinal++;
        if (IsValidDepEdge(edge))
            sink.Emit(std::move(edge));
    }
}

// The section a body line belongs to, for its field locator, from the line's header as the scene reader read
// it: "entities[<id>]" under an [entity] with an id, "prefabs[<id>]" under a [prefab] instance with an id and a
// source. Any other trimmed line in brackets ends the section with an empty locator. False for a body line.
bool ReadSectionLocator(std::string_view line, bool sectionHeader, std::string_view headerType,
                        const Scene::SectionAttributes& headerAttributes, std::string& outLocator)
{
    const std::string_view trimmed = Scene::TrimLineSpace(line);
    if (trimmed.size() < 2 || trimmed.front() != '[' || trimmed.back() != ']')
        return false;
    outLocator.clear();
    if (!sectionHeader)
        return true;
    const std::optional<std::string_view> id = Scene::FindAttribute(headerAttributes, "id");
    if (id && headerType == "entity")
        outLocator = "entities[" + std::string(*id) + "]";
    else if (id && headerType == "prefab" && Scene::FindAttribute(headerAttributes, "source"))
        outLocator = "prefabs[" + std::string(*id) + "]";
    return true;
}

// ReadSectionLocator for a line that the caller has not read as a header yet.
bool TryParseSectionLocator(std::string_view line, std::string& outLocator)
{
    std::string headerType;
    Scene::SectionAttributes headerAttributes;
    const bool sectionHeader = Scene::ParseSectionHeader(line, headerType, headerAttributes);
    return ReadSectionLocator(line, sectionHeader, headerType, headerAttributes, outLocator);
}

// Match `Component.field = value` (allows whitespace around `=`). Returns
// (locatorPart, valuePart) or empty pair if not a field-assignment line.
std::pair<std::string_view, std::string_view> TryParseFieldAssignment(std::string_view line)
{
    const std::string_view trimmed = Scene::TrimLineSpace(line);
    // Skip section headers, comments, empty lines.
    if (trimmed.empty() || trimmed.front() == ';' || trimmed.front() == '[')
        return {};
    const auto eq = trimmed.find('=');
    if (eq == std::string_view::npos)
        return {};
    const std::string_view lhs = Scene::TrimLineSpace(trimmed.substr(0, eq));
    std::string_view rhs = Scene::TrimLineSpace(trimmed.substr(eq + 1));

    // Strip a trailing `; ...` inline comment, but only if the `;` is OUTSIDE
    // a quoted value. INI-style comments are well-defined as starting at
    // either column 0 or after at least one whitespace; the
    // outside-quotes-only rule catches both.
    Scene::QuoteScan quotes(rhs);
    for (size_t i = 0; i < rhs.size(); ++i)
    {
        if (!quotes.IsInText(i) && rhs[i] == ';')
        {
            rhs = Scene::TrimLineSpace(rhs.substr(0, i));
            break;
        }
    }

    // LHS must look like Component.field (one dot, both sides non-empty).
    const auto dot = lhs.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot == lhs.size() - 1)
        return {};
    return {lhs, rhs};
}

// `text` split on the first '/', returning {address, remainder} (or {"", text} when absent).
// '/' never occurs in a component name or a field ("lid/MeshRenderer.material" splits into
// {"lid", "MeshRenderer.material"}).
std::pair<std::string_view, std::string_view> SplitOverrideAddress(std::string_view text)
{
    const size_t slash = text.find('/');
    if (slash == std::string_view::npos)
        return {{}, text};
    return {Scene::TrimLineSpace(text.substr(0, slash)), Scene::TrimLineSpace(text.substr(slash + 1))};
}

// `text` without a prefab override's address: the part after the first '/'.
std::string_view WithoutOverrideAddress(std::string_view text)
{
    return SplitOverrideAddress(text).second;
}

// The override address (empty on an [entity] or prefab root line) and component token of one
// section line, as the scene reader reads it. `component` is empty for headers, comments, blank
// lines, `-entity address` removals, and unrecognized lines.
struct LineComponentTarget
{
    std::string_view address;
    std::string_view component;
    bool isRemoval = false;
};

LineComponentTarget ParseLineComponentTarget(std::string_view line)
{
    const std::string_view trimmed = Scene::TrimLineSpace(line);
    if (trimmed.empty() || trimmed.front() == ';' || trimmed.front() == '[')
        return {};
    if (trimmed.front() == '-' || trimmed.front() == '+')
    {
        const std::string_view rest = Scene::TrimLineSpace(trimmed.substr(1));
        constexpr std::string_view kRemovedEntityWord = "entity";
        if (trimmed.front() == '-' && rest.size() > kRemovedEntityWord.size() &&
            rest.substr(0, kRemovedEntityWord.size()) == kRemovedEntityWord &&
            (rest[kRemovedEntityWord.size()] == ' ' || rest[kRemovedEntityWord.size()] == '\t'))
            return {};
        const auto [address, component] = SplitOverrideAddress(rest);
        return {address, component, trimmed.front() == '-'};
    }
    if (trimmed.find('=') == std::string_view::npos && trimmed.find('.') == std::string_view::npos)
        return {{}, trimmed, false};
    const std::string_view lhs = TryParseFieldAssignment(line).first;
    if (lhs.empty())
        return {};
    const auto [address, rest] = SplitOverrideAddress(lhs);
    const size_t dot = rest.find('.');
    if (dot == std::string_view::npos || dot == rest.size() - 1)
        return {};
    const std::string_view component = Scene::TrimLineSpace(rest.substr(0, dot));
    const std::string_view field = Scene::TrimLineSpace(rest.substr(dot + 1));
    if (component.empty() || field.empty())
        return {};
    return {address, component, false};
}

// Appends lines [first, last) of one section to `out` without lines a game export drops.
// Under an [entity] or [prefab] header (`componentSection`), drops editor-only components and,
// for each override address carrying Markup (empty on [entity] or root), its Name and Spline lines.
void AppendExportedSection(const std::vector<std::string_view>& lines, size_t first, size_t last,
                           bool componentSection,
                           const std::function<bool(std::string_view)>& isEditorOnly, std::string& out)
{
    InlineVector<std::string_view, 4> markupAddresses;
    if (componentSection)
    {
        for (size_t i = first; i < last; ++i)
        {
            const LineComponentTarget target = ParseLineComponentTarget(lines[i]);
            if (!target.isRemoval && Scene::IsMarkupComponent(target.component) &&
                std::find(markupAddresses.begin(), markupAddresses.end(), target.address) == markupAddresses.end())
                markupAddresses.PushBack(target.address);
        }
    }

    for (size_t i = first; i < last; ++i)
    {
        if (componentSection)
        {
            const LineComponentTarget target = ParseLineComponentTarget(lines[i]);
            if (!target.component.empty())
            {
                const bool carriesMarkup =
                    std::find(markupAddresses.begin(), markupAddresses.end(), target.address) != markupAddresses.end();
                if ((carriesMarkup && Scene::IsMarkupOwnedComponent(target.component)) ||
                    isEditorOnly(target.component))
                    continue;
            }
        }
        out.append(lines[i]);
        if (i + 1 < lines.size())
            out.push_back('\n');
    }
}

// The reference of `guid` and `path` attributes, without a null GUID, the path with '/' separators.
SceneAssetParser::AssetReferenceText MakeReference(std::string_view guid, std::string_view path)
{
    return {guid == kNullGuid ? std::string() : std::string(guid), ParserExtraction::NormalizeAuthoredPath(path)};
}

// The reference a field value names: a GUID, the canonical `[path="..." guid="..."]` form
// (FormatAssetReferenceForSave; an empty `[]` is a cleared slot), or a path with a separator. Plain identifiers
// (primitive names, enum strings, numbers, tuples) name no asset.
SceneAssetParser::AssetReferenceText ReadReferenceValue(std::string_view value)
{
    if (ParserExtraction::LooksLikeGuid(value))
        return MakeReference(value, {});
    if (value.size() >= 2 && value.front() == '[' && value.back() == ']')
    {
        const std::string_view refBody = value.substr(1, value.size() - 2);
        return MakeReference(FindBracketAttr(refBody, "guid"), FindBracketAttr(refBody, "path"));
    }
    if (value.find('/') != std::string_view::npos || value.find('\\') != std::string_view::npos)
        return MakeReference({}, value);
    return {};
}

} // namespace

bool SceneAssetParser::ExtractDependencies(const GUID& referrer,
                                           const AssetMetadata& metadata,
                                           DepEdgeSink& sink) const
{
    const std::string body = ParserExtraction::ReadFileBody(metadata.Path);
    if (body.empty())
        return false;

    std::string currentSection; // "" outside [entity ...] and [prefab ...] instance sections
    uint32_t ordinal = 0;
    uint32_t includeIndex = 0;

    std::string_view view(body);
    size_t lineStart = 0;
    size_t lineNumber = 0;
    while (lineStart <= view.size())
    {
        ++lineNumber;
        const size_t lineEnd = view.find('\n', lineStart);
        const std::string_view line = view.substr(
            lineStart,
            (lineEnd == std::string_view::npos ? view.size() : lineEnd) - lineStart);
        lineStart = (lineEnd == std::string_view::npos) ? view.size() + 1 : lineEnd + 1;

        std::string headerType;
        Scene::SectionAttributes headerAttributes;
        const bool sectionHeader = Scene::ParseSectionHeader(line, headerType, headerAttributes);

        // The load reads an included file next to the file that includes it (SceneIO's ExpandIncludes), so the
        // edge holds that file's absolute path: the registry resolves a relative one under the asset root first.
        if (sectionHeader && headerType == "include")
        {
            currentSection.clear();
            // A path that is not UTF-8 text names no file: the scene reader refuses it.
            const std::string_view authored = HeaderValue(headerAttributes, "path");
            std::filesystem::path included = PathFromUtf8IfValid(authored).value_or(std::filesystem::path{});
            if (included.is_relative() && !included.empty())
                included = metadata.Path.OnDisk().parent_path() / included;
            if (included.is_absolute())
            {
                DepEdge edge;
                edge.Referrer = referrer;
                edge.Kind = DepEdgeKind::SceneInclude;
                edge.FieldLocator = "includes[" + std::to_string(includeIndex) + "]";
                edge.TargetPath = PathToUtf8(included.lexically_normal());
                edge.Ordinal = ordinal++;
                sink.Emit(std::move(edge));
            }
            ++includeIndex;
            continue;
        }

        // Resource headers are section headers, so the field walk below never sees them.
        if (sectionHeader && headerType == "resource")
        {
            currentSection.clear();
            const std::string_view resourceId = HeaderValue(headerAttributes, "id");
            const std::string_view authoredPath = HeaderValue(headerAttributes, "path");
            const std::string_view targetPath = ResourcePathTarget(authoredPath);
            if (!authoredPath.empty() && targetPath.empty())
                WarnInvalidUtf8ResourcePath(metadata.Path, lineNumber, resourceId);
            DepEdge edge;
            edge.Referrer = referrer;
            edge.Kind = m_Type == AssetType::Prefab ? DepEdgeKind::PrefabComponent : DepEdgeKind::SceneResource;
            edge.FieldLocator = "resources[" + std::string(resourceId) + "]";
            EmitAssetRefEdges(edge, HeaderValue(headerAttributes, "guid"), targetPath, ordinal, sink);
            continue;
        }

        // Every section header ends the section before it. Field assignments only
        // matter inside [entity ...] and [prefab ...] instance sections; the
        // [scene ...] header block and the other sections are skipped.
        if (ReadSectionLocator(line, sectionHeader, headerType, headerAttributes, currentSection))
            continue;
        if (currentSection.empty())
            continue;

        const auto [lhs, rhs] = TryParseFieldAssignment(line);
        if (lhs.empty())
            continue;

        DepEdge edge;
        edge.Referrer = referrer;
        edge.Kind = m_Type == AssetType::Prefab ? DepEdgeKind::PrefabComponent : DepEdgeKind::SceneEntityComponent;
        edge.FieldLocator = currentSection + "." + std::string(lhs);
        const AssetReferenceText reference = ReadReferenceValue(ReferenceTextOf(rhs));
        EmitAssetRefEdges(edge, reference.Guid, reference.Path, ordinal, sink);
    }

    return true;
}

void SceneAssetParser::CollectComponentNames(std::string_view body, std::unordered_set<std::string>& outNames)
{
    std::string currentSection; // "" outside [entity ...] and [prefab ...] instance sections
    size_t lineStart = 0;
    while (lineStart <= body.size())
    {
        const size_t lineEnd = body.find('\n', lineStart);
        const std::string_view line = body.substr(
            lineStart, (lineEnd == std::string_view::npos ? body.size() : lineEnd) - lineStart);
        lineStart = (lineEnd == std::string_view::npos) ? body.size() + 1 : lineEnd + 1;

        if (TryParseSectionLocator(line, currentSection) || currentSection.empty())
            continue;
        const std::string_view lhs = WithoutOverrideAddress(TryParseFieldAssignment(line).first);
        if (!lhs.empty())
            outNames.emplace(lhs.substr(0, lhs.find('.')));
    }
}

namespace
{
// The [resource] headers of a scene body: each id with the reference its header names.
using ResourceHeaders = FlatMap<std::string_view, SceneAssetParser::AssetReferenceText>;

// The reference a field value names (ReadReferenceValue); a `#id` value names its [resource] header's reference.
SceneAssetParser::AssetReferenceText ReadAssetReference(std::string_view value, const ResourceHeaders& resources)
{
    value = ReferenceTextOf(value);
    if (value.size() > 1 && value.front() == '#')
    {
        if (const SceneAssetParser::AssetReferenceText* reference = resources.Find(value.substr(1)))
            return *reference;
        return {};
    }
    return ReadReferenceValue(value);
}
} // namespace

std::vector<SceneAssetParser::MeshRendererRecord> SceneAssetParser::ReadMeshRendererRecords(std::string_view body)
{
    const std::vector<std::string_view> lines = Split(body, '\n');
    // A repeated id keeps its first header.
    ResourceHeaders resources;
    for (const std::string_view line : lines)
    {
        std::string headerType;
        Scene::SectionAttributes headerAttributes;
        if (!Scene::ParseSectionHeader(line, headerType, headerAttributes) || headerType != "resource")
            continue;
        const std::string_view id = HeaderValue(headerAttributes, "id");
        if (!resources.Contains(id))
            resources.InsertOrAssign(id, MakeReference(HeaderValue(headerAttributes, "guid"),
                                                       ResourcePathTarget(HeaderValue(headerAttributes, "path"))));
    }

    constexpr std::string_view kMeshRenderer = "MeshRenderer.";
    std::vector<MeshRendererRecord> records;
    // The override address of each record; a section's records are contiguous from `sectionStart`.
    std::vector<std::string_view> recordAddresses;
    size_t sectionStart = 0;
    std::string currentSection;
    for (const std::string_view line : lines)
    {
        if (TryParseSectionLocator(line, currentSection))
        {
            sectionStart = records.size();
            continue;
        }
        if (currentSection.empty())
            continue;
        const auto [lhs, rhs] = TryParseFieldAssignment(line);
        const std::string_view field = WithoutOverrideAddress(lhs);
        if (!field.starts_with(kMeshRenderer))
            continue;
        // An override line addresses an entity of the spawned prefab: each address is a record of its own.
        const std::string_view address = lhs.substr(0, lhs.size() - field.size());
        const auto sectionAddresses = recordAddresses.begin() + static_cast<std::ptrdiff_t>(sectionStart);
        const size_t recordIndex = static_cast<size_t>(
            std::find(sectionAddresses, recordAddresses.end(), address) - recordAddresses.begin());
        if (recordIndex == recordAddresses.size())
        {
            recordAddresses.push_back(address);
            records.emplace_back();
        }
        MeshRendererRecord& record = records[recordIndex];
        const std::string_view name = field.substr(kMeshRenderer.size());
        if (name == "meshAsset")
            record.Model = ReadAssetReference(rhs, resources);
        else if (name == "material")
            record.Material = ReadAssetReference(rhs, resources);
        else if (name == "meshId")
            record.MeshId = static_cast<uint32_t>(ParseUnsigned(rhs).value_or(0));
        else if (name == "meshName")
            record.MeshName = TextOf(rhs);
        else if (name == "meshNameHash")
            record.MeshNameHash = ParseUnsigned(rhs).value_or(0);
        else if (name == "meshPrimitive")
            record.Primitive = std::string(UnquoteIfPresent(rhs));
    }
    std::erase_if(records, [](const MeshRendererRecord& record) {
        return record.Model.Guid.empty() && record.Model.Path.empty() && record.Material.Guid.empty() &&
               record.Material.Path.empty();
    });
    return records;
}

std::string SceneAssetParser::StripEditorOnlyComponents(std::string_view body,
                                                        const std::function<bool(std::string_view)>& isEditorOnly)
{
    std::vector<std::string_view> lines;
    size_t lineStart = 0;
    while (lineStart <= body.size())
    {
        const size_t lineEnd = body.find('\n', lineStart);
        lines.push_back(body.substr(lineStart, (lineEnd == std::string_view::npos ? body.size() : lineEnd) - lineStart));
        lineStart = (lineEnd == std::string_view::npos) ? body.size() + 1 : lineEnd + 1;
    }

    std::string out;
    out.reserve(body.size());
    size_t sectionStart = 0;
    bool componentSection = false;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        std::string nextSection;
        if (!TryParseSectionLocator(lines[i], nextSection))
            continue;
        AppendExportedSection(lines, sectionStart, i, componentSection, isEditorOnly, out);
        sectionStart = i;
        componentSection = !nextSection.empty();
    }
    AppendExportedSection(lines, sectionStart, lines.size(), componentSection, isEditorOnly, out);
    return out;
}

} // namespace GameEngine
