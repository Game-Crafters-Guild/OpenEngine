#include "Rendering/ShaderGraph/SgNodeReflector.h"

#include "Rendering/ShaderGraph/SgPseudoNodes.h"
#include "Rendering/ShaderGraph/SgTagParser.h"

#include "FileSystem/Content/ContentSources.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <nlohmann/json.hpp>

namespace GameEngine::ShaderGraph
{
namespace
{

void ReflectHelperFile(const std::filesystem::path& path, SgNodeLibraryIndex& index)
{
    const SgParsedFile parsed = ParseShaderGraphFile(path);
    if (parsed.TagBlock.empty() && parsed.Body.empty())
        return;

    std::string source = parsed.TagBlock;
    if (!parsed.Body.empty())
    {
        if (!source.empty())
            source.push_back('\n');
        source += parsed.Body;
    }

    std::istringstream tagStream(parsed.TagBlock);
    std::string line;
    std::vector<std::pair<std::string, std::string>> fileTags;
    while (std::getline(tagStream, line))
    {
        const auto attrs = ParseTagAttributes(line);
        if (attrs.empty())
            continue;
        const std::string kind = attrs[0].first == "kind" ? attrs[0].second : "";
        if (kind == "sgnode")
            break;
        if (kind == "category")
        {
            std::string category = FindTagAttribute(attrs, "category").value_or("");
            if (category.empty())
                category = FindTagAttribute(attrs, "arg0").value_or("");
            if (!category.empty())
                fileTags.emplace_back("category", category);
            continue;
        }
        for (const auto& [tagKey, tagValue] : attrs)
            fileTags.emplace_back(tagKey, tagValue);
    }

    std::istringstream lineStream(source);
    while (std::getline(lineStream, line))
    {
        const auto attrs = ParseTagAttributes(line);
        if (attrs.empty())
            continue;
        const std::string kind = attrs[0].first == "kind" ? attrs[0].second : "";
        if (kind != "sgnode")
            continue;

        std::string typeId = FindTagAttribute(attrs, "sgnode").value_or("");
        if (typeId.empty())
            typeId = FindTagAttribute(attrs, "arg0").value_or("");

        auto def = ParseHelperNodeFromSource(path, source, typeId, fileTags);
        if (def.TypeId.empty() || def.Overloads.empty())
            continue;

        auto existing = index.NodesByType.find(def.TypeId);
        if (existing != index.NodesByType.end())
        {
            for (SgNodeOverload& overload : def.Overloads)
                existing->second.Overloads.push_back(std::move(overload));
        }
        else
        {
            index.NodesByType.emplace(def.TypeId, std::move(def));
        }
    }
}

// Folders the walk does not enter: caches, generated output and tool folders.
bool IsSkippedFolderName(const std::filesystem::path& name)
{
    return name == ".Cache" || name == ".cache" || name == "Generated" || name == "Library" || name == "Temp" ||
           name == "node_modules";
}

// True when a folder of `relativeFile` (its file name not counted) is one the walk does not enter.
bool IsInSkippedFolder(const std::filesystem::path& relativeFile)
{
    for (const std::filesystem::path& folder : relativeFile.parent_path())
    {
        if (IsSkippedFolderName(folder))
            return true;
    }
    return false;
}

// The normal path of `file` under `root`, as UTF-8 text.
std::string TextUnderRoot(const std::filesystem::path& file, const std::filesystem::path& root)
{
    return PathToUtf8(RelativePathUnderRoot(file, root));
}

// Reflects the node files that the game's packed files list under `root` and the disk walk did not reflect, with the
// walk's rules. `onDisk` holds the disk walk's files as TextUnderRoot gives them, sorted by LessIgnoreCase: a path is
// one file by the packed file's key rule (ASCII letter case ignored). No disk call.
void ReflectPackedFiles(const std::filesystem::path& root, const std::vector<std::string>& onDisk,
                        SgNodeLibraryIndex& index)
{
    const std::vector<std::filesystem::path> files = FileSystem::MountedContent().ArchiveFilesUnder(root);
    if (files.empty())
        return;
    const std::filesystem::path normalRoot = std::filesystem::absolute(root).lexically_normal();
    for (const std::filesystem::path& file : files)
    {
        if (file.extension() != ".glsl" || IsInSkippedFolder(file.lexically_relative(normalRoot)) ||
            std::ranges::binary_search(onDisk, TextUnderRoot(file, normalRoot), LessIgnoreCase))
            continue;
        ReflectHelperFile(file, index);
    }
}

// Reflects the node files that the pruned disk walk finds under `root`, and adds each to `onDisk` (TextUnderRoot).
void ReflectDiskFiles(const std::filesystem::path& root, std::vector<std::string>& onDisk, SgNodeLibraryIndex& index)
{
    if (!std::filesystem::exists(root))
        return;

    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        const auto& entry = *it;
        if (entry.is_directory(ec))
        {
            if (IsSkippedFolderName(entry.path().filename()))
                it.disable_recursion_pending();
            continue;
        }

        if (!entry.is_regular_file(ec) || entry.path().extension() != ".glsl")
            continue;
        ReflectHelperFile(entry.path(), index);
        onDisk.push_back(TextUnderRoot(entry.path(), root));
    }
}

// Reflects the node files of the pruned disk walk under `root`, then the node files that only the game's packed
// files hold there: a development run over a packed tree finds the same library as a shipped run.
void GlobReflect(const std::filesystem::path& root, SgNodeLibraryIndex& index)
{
    if (root.empty())
        return;
    std::vector<std::string> onDisk;
    ReflectDiskFiles(root, onDisk, index);
    std::ranges::sort(onDisk, LessIgnoreCase);
    ReflectPackedFiles(root, onDisk, index);
}

} // namespace

SgNodeLibraryIndex SgNodeReflector::BuildIndex(const std::filesystem::path& engineNodesRoot,
                                                const std::filesystem::path& projectNodesRoot)
{
    SgNodeLibraryIndex index;
    RegisterPseudoNodes(index);
    GlobReflect(engineNodesRoot, index);
    GlobReflect(projectNodesRoot, index);
    return index;
}

bool SgNodeReflector::WriteCache(const std::filesystem::path& cachePath, const SgNodeLibraryIndex& index)
{
    try
    {
        std::filesystem::create_directories(cachePath.parent_path());
        nlohmann::json j;
        j["version"] = 1;
        nlohmann::json nodes = nlohmann::json::array();
        for (const auto& [typeId, def] : index.NodesByType)
        {
            nlohmann::json n;
            n["typeId"] = typeId;
            n["displayName"] = def.DisplayName;
            n["category"] = def.Category;
            n["sourceFile"] = def.SourceFile;
            nodes.push_back(std::move(n));
        }
        j["nodes"] = std::move(nodes);
        std::ofstream out(cachePath);
        out << j.dump(2);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool SgNodeReflector::TryLoadCache(const std::filesystem::path& cachePath,
                                    const std::filesystem::path& engineNodesRoot,
                                    const std::filesystem::path& projectNodesRoot,
                                    SgNodeLibraryIndex& outIndex)
{
    if (!std::filesystem::exists(cachePath))
    {
        outIndex = BuildIndex(engineNodesRoot, projectNodesRoot);
        WriteCache(cachePath, outIndex);
        return true;
    }

    try
    {
        std::ifstream in(cachePath);
        nlohmann::json j;
        in >> j;
        (void)j;
    }
    catch (...)
    {
    }

    outIndex = BuildIndex(engineNodesRoot, projectNodesRoot);
    return true;
}

} // namespace GameEngine::ShaderGraph
