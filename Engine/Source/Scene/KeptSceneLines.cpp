#include "Scene/KeptSceneLines.h"

#include "SceneDoc.h"
#include "SceneSectionHeader.h"

#include "AssetCore/GUID.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneSubsceneInstance.h"
#include "ECS/ECS.h"
#include "ECS/Query.h"
#include "FileSystem/FileSystem.h"
#include "Scene/SceneIO.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{

// The header line of an [embed] section with the identity that a load of `file` gives the section. The rest of the line
// stays as it was written.
static std::string WithIdentity(std::string_view headerLine, const SectionAttributes& attributes,
                                const std::filesystem::path& file, ISceneAssetResolver* resolver)
{
    std::string line(headerLine);
    const std::string_view id = FindAttribute(attributes, "id").value_or(std::string_view{});
    if (!resolver || id.empty() || !FindAttribute(attributes, "guid").value_or(std::string_view{}).empty())
        return line;
    return line.insert(line.size() - 1, " guid=\"" + DeriveEmbedGuid(resolver, file, id).ToString() + "\"");
}

std::optional<KeptSceneLines> ReadKeptSceneLines(const std::filesystem::path& file, ISceneAssetResolver* resolver)
{
    std::string text;
    if (!ReadTextFile(file, text))
        return std::nullopt;

    const std::string_view view = text;
    KeptSceneLines kept{file, {}};
    bool hasHeader = false;
    bool isInKeptSection = false; // in a section that stays with its body
    // The run of blank and comment lines before the present line. It belongs to that line.
    std::size_t runStart = 0;
    bool runHasComment = false;
    for (std::size_t lineStart = 0; lineStart < view.size();)
    {
        const std::size_t lineEnd = std::min(view.find('\n', lineStart), view.size());
        const std::string_view line = TrimLineSpace(view.substr(lineStart, lineEnd - lineStart));
        const std::string_view run = view.substr(runStart, lineStart - runStart);
        const std::string_view lineWithItsRun = view.substr(runStart, lineEnd - runStart);
        lineStart = lineEnd + 1;
        if (line.empty() || line.front() == ';')
        {
            runHasComment |= !line.empty();
            continue;
        }
        // A save with such a line in the body of a kept section would write a file that no load reads.
        if (LacksSectionHeaderEnd(line))
            return std::nullopt;
        runStart = std::min(lineStart, view.size());
        const bool hasComment = std::exchange(runHasComment, false);
        if (!IsSectionHeaderLine(line))
        {
            if (!hasHeader)
                return std::nullopt;
            if (isInKeptSection)
                kept.Text.append(lineWithItsRun).append(1, '\n');
            continue;
        }

        std::string type;
        SectionAttributes attributes;
        if (!ParseSectionHeader(line, type, attributes))
            type.clear();
        const bool isFileHeader = !std::exchange(hasHeader, true);
        if (isFileHeader && type != "scene" && type != "prefab")
            return std::nullopt;
        const bool isUnknown = !type.empty() && !IsKnownSectionType(type);
        isInKeptSection = type == "embed" || isUnknown;
        if (type == "embed")
            kept.Text.append(run).append(WithIdentity(line, attributes, file, resolver)).append(1, '\n');
        else if (isFileHeader || hasComment || isUnknown || type == "include" || type == "resource")
            kept.Text.append(lineWithItsRun).append(1, '\n');
    }
    if (!hasHeader)
        return std::nullopt;
    if (runHasComment)
        kept.Text.append(view.substr(runStart));
    return kept;
}

namespace
{

bool IsAmong(const std::vector<std::filesystem::path>& files, const std::filesystem::path& target)
{
    return std::ranges::any_of(files, [&target](const std::filesystem::path& file)
                               { return IsSameIncludeFile(file, target); });
}

bool LinesInclude(const KeptSceneLines& kept, const std::filesystem::path& target, const SceneReadOptions& options)
{
    SceneDoc doc;
    if (!ParseDocument(kept.File, kept.Text, doc, nullptr))
        return false;
    // The expansion stops at an include that it cannot read, so the includes of the lines themselves come first.
    if (std::ranges::any_of(doc.includes, [&target](const SceneDoc::Include& include)
                            { return IsSameIncludeFile(include.path, target); }))
        return true;
    ExpandDocumentIncludes(kept.File, options, doc, nullptr, nullptr, nullptr);
    return IsAmong(doc.includedFiles, target);
}

// The files of the subscenes in `world`, also of one inside another.
std::vector<std::filesystem::path> CollectSubsceneFiles(ECS::World& world, const SceneReadContext& context,
                                                        const std::filesystem::path& sceneFile)
{
    std::vector<std::filesystem::path> files;
    world.Query<ECS::Read<Components::SceneSubsceneInstance>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle, const Components::SceneSubsceneInstance& instance)
        {
            const SceneDoc::Resource resource{
                {}, std::string(instance.SourcePath()), std::string(instance.SourceGuid())};
            files.push_back(ResolveResourcePath(context, sceneFile, resource));
        });
    return files;
}

std::vector<std::filesystem::path> CollectPrefabFiles(ECS::World& world, const SceneReadContext& context,
                                                      const std::filesystem::path& sceneFile)
{
    FlatSet<GUID> prefabs;
    world.Query<ECS::Read<Components::PrefabInstance>>().IncludeDisabled().Each(
        [&prefabs](ECS::EntityHandle, const Components::PrefabInstance& instance) { prefabs.Insert(instance.Source); });
    std::vector<std::filesystem::path> files;
    files.reserve(prefabs.Size());
    for (const GUID& prefab : prefabs)
        files.push_back(ResolveResourcePath(context, sceneFile, SceneDoc::Resource{{}, {}, prefab.ToString()}));
    return files;
}

bool Reads(const SceneDocumentFiles& files, const std::filesystem::path& target)
{
    return IsAmong(files.Scene.includedFiles, target) ||
           std::ranges::any_of(files.Sources, [&target](const auto& source)
                               {
                                   return IsSameIncludeFile(PathFromUtf8(source.first), target) ||
                                          IsAmong(source.second->includedFiles, target);
                               });
}

// How the scene uses `target`, for "uses this file ...", or an empty text when it does not.
std::string DescribeUse(ECS::World& world, const KeptSceneLines& kept, const std::filesystem::path& target,
                        ISceneAssetResolver* resolver)
{
    SceneReadOptions options;
    options.AssetResolver = resolver;
    if (LinesInclude(kept, target, options))
        return "as an include";

    SceneReadContext context{};
    context.Resolver = resolver;
    std::vector<std::filesystem::path> sources = CollectSubsceneFiles(world, context, kept.File);
    if (IsAmong(sources, target))
        return "as a subscene";

    // No source reads a file that is not on the disk. A file that the system cannot look at counts as there.
    std::filesystem::path extended;
    std::error_code error;
    if (!std::filesystem::exists(FileSystem::SystemPathOf(target, extended), error) && !error)
        return {};
    std::ranges::move(CollectPrefabFiles(world, context, kept.File), std::back_inserter(sources));
    FlatSet<std::string> read;
    for (const std::filesystem::path& source : sources)
    {
        if (source.empty() || !read.Insert(PathToUtf8(source.lexically_normal())))
            continue;
        const SceneReadResult result = ReadSceneDocument(source, options);
        if (!result)
            continue;
        if (Reads(*result.Document.Files, target))
            return "through '" + PathToUtf8(source.filename()) + "'";
        for (const auto& [path, document] : result.Document.Files->Sources)
            read.Insert(path);
    }
    return {};
}

// The first include path that the file `target` cannot hold, or an empty text.
std::string FindIncludePathThatDoesNotFit(const KeptSceneLines& kept, const std::filesystem::path& target)
{
    for (const std::string_view line : Split(kept.Text, '\n'))
    {
        const std::optional<std::string> path = MovedIncludePath(target, line, kept.File);
        if (path && !FitsQuotedValue(*path))
            return *path;
    }
    return {};
}

} // namespace

std::string DescribeSaveAsRefusal(ECS::World& world, const KeptSceneLines& kept, const std::filesystem::path& target,
                                  ISceneAssetResolver* resolver)
{
    if (const std::string use = DescribeUse(world, kept, target, resolver); !use.empty())
        return "the open scene uses this file " + use +
               ", and the save would replace it. Save the scene under another name";
    if (const std::string path = FindIncludePathThatDoesNotFit(kept, target); !path.empty())
        return "from there, the path to a file that the scene includes has a quotation mark or a control character, "
               "and a scene file cannot hold it: '" +
               path + "'. Save the scene in its present folder, or rename the folder that has the character";
    return {};
}

} // namespace GameEngine::Scene
