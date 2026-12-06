#include "NativeSourceTree.h"

#include "AssetCore/AssetIgnoreRules.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeSourceTree.h" // HasWatchedNativeSource
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{

template <std::size_t Count>
bool HasExtensionIn(const std::filesystem::path& path, const std::array<std::string_view, Count>& extensions)
{
    const std::string extension = LowerCaseExtension(path);
    return std::find(extensions.begin(), extensions.end(), extension) != extensions.end();
}

bool IsNativeHeaderExtension(const std::filesystem::path& path)
{
    return HasExtensionIn(path, kNativeHeaderExtensions);
}

// The Player template sources (Source/main.* and Source/PlayerApplication.* directly under the
// source root, any case) compile into the Player, never into the module. The generated project
// drops the same files (UserProjectGenerator.cpp, the "/source/(main|playerapplication)" rule).
bool IsPlayerTemplateSource(const std::filesystem::path& relative)
{
    constexpr std::string_view kTemplateFolder = "source/";
    const std::string text = ToLowerAscii(PathToUtf8(relative));
    if (!text.starts_with(kTemplateFolder))
        return false;
    const std::string_view name = std::string_view(text).substr(kTemplateFolder.size());
    if (name.find('/') != std::string_view::npos)
        return false;
    const std::string_view stem = name.substr(0, name.rfind('.'));
    return stem == "main" || stem == "playerapplication";
}

// Calls `visit(absolutePath, rootRelativePath)` for every file under `root` whose
// extension `acceptsExtension` takes, skipping the directories `ignoreRules` skip
// whole. `visit` returns false to end the walk.
template <typename ExtensionTest, typename Visitor>
void ForEachSourceUnder(const std::filesystem::path& root, const AssetIgnoreRules& ignoreRules,
                        ExtensionTest&& acceptsExtension, Visitor&& visit)
{
    std::error_code rootEc;
    if (root.empty() || !std::filesystem::is_directory(root, rootEc))
        return;

    std::error_code walkEc;
    const std::filesystem::recursive_directory_iterator end;
    for (auto it = std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, walkEc);
         !walkEc && it != end; it.increment(walkEc))
    {
        const std::filesystem::path& path = it->path();

        std::error_code entryEc;
        if (it->is_directory(entryEc))
        {
            if (ignoreRules.ShouldIgnoreDirectory(path, root))
                it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(entryEc) || !acceptsExtension(path))
            continue;

        // Lexical: the iterator built `path` by appending to `root`, so the
        // remainder is exact and the file-level rules cost no filesystem call.
        const std::filesystem::path relative = path.lexically_relative(root);
        if (ignoreRules.ShouldIgnoreCanonicalRelativePath(PathToUtf8(relative)))
            continue;

        if (!visit(path, relative))
            return;
    }
}

// The digest entry of one source: "{root-relative path}:{mtime}:{size}". A failed stat does
// not end the walk: its field takes the error value that std::filesystem returns.
std::string SourceDigestEntry(const std::filesystem::path& path, const std::filesystem::path& relative)
{
    std::error_code ec;
    const auto mtime =
        static_cast<long long>(std::filesystem::last_write_time(path, ec).time_since_epoch().count());
    const auto size = static_cast<std::uintmax_t>(std::filesystem::file_size(path, ec));
    std::ostringstream text;
    text << PathToUtf8(relative) << ':' << mtime << ':' << size;
    return text.str();
}

AssetIgnoreRules LoadSourceIgnoreRules(const std::filesystem::path& root, const std::filesystem::path& packageRoot)
{
    AssetIgnoreRules ignoreRules = AssetIgnoreRules::LoadForAssetRoot(root);
    ignoreRules.IgnorePackageTestsFolder(root, packageRoot);
    return ignoreRules;
}

} // namespace

struct NativeSourceTree::Folder
{
    std::filesystem::path Root;
    std::filesystem::path FoldedRoot; // FoldPathCaseForCompare(Root), for Contains
    AssetIgnoreRules IgnoreRules;
    // True for the source root, whose translation units compile; an include folder gives headers only.
    bool HoldsTranslationUnits = false;
    // The folders of a dependency on the include path, relative to its package root and joined.
    std::string IncludeDirs;

    bool AcceptsExtension(const std::filesystem::path& path) const
    {
        return HoldsTranslationUnits ? IsWatchedNativeSourceExtension(path) : IsNativeHeaderExtension(path);
    }

    // True for a Player template source at the source root: a file of the folder that is no source.
    bool IsPlayerFile(const std::filesystem::path& relative) const
    {
        return HoldsTranslationUnits && IsPlayerTemplateSource(relative);
    }
};

bool IsWatchedNativeSourceExtension(const std::filesystem::path& path)
{
    return HasExtensionIn(path, kNativeTranslationUnitExtensions) || IsNativeHeaderExtension(path);
}

bool HasWatchedNativeSource(const std::filesystem::path& sourceRoot)
{
    bool found = false;
    ForEachSourceUnder(sourceRoot, LoadSourceIgnoreRules(sourceRoot, {}), IsWatchedNativeSourceExtension,
                       [&found](const std::filesystem::path&, const std::filesystem::path& relative) {
                           if (IsPlayerTemplateSource(relative))
                               return true;
                           found = true;
                           return false;
                       });
    return found;
}

std::filesystem::path ProjectNativeSourceRoot(const std::filesystem::path& projectRoot)
{
    return projectRoot / "Assets";
}

std::vector<std::filesystem::path> FindHeadersUnder(const std::filesystem::path& root,
                                                    const std::filesystem::path& packageRoot,
                                                    const std::filesystem::path& includePath)
{
    const std::string wanted = PathToUtf8(FoldPathCaseForCompare(includePath.lexically_normal()));
    std::vector<std::filesystem::path> found;
    ForEachSourceUnder(root, LoadSourceIgnoreRules(root, packageRoot), IsNativeHeaderExtension,
                       [&wanted, &found](const std::filesystem::path& path, const std::filesystem::path& relative) {
                           if (EndsWithPathSegments(PathToUtf8(FoldPathCaseForCompare(relative)), wanted))
                               found.push_back(path);
                           return true;
                       });
    return found;
}

NativeSourceTree::NativeSourceTree(const NativeBuildConfig& config)
{
    if (!config.SourceDir.empty())
    {
        m_Folders.push_back(Folder{config.SourceDir, FoldPathCaseForCompare(config.SourceDir),
                                   LoadSourceIgnoreRules(config.SourceDir, config.PackageRootDir), true});
    }
    for (const NativeModuleDependency& dependency : config.Dependencies)
    {
        if (dependency.SourceDir.empty())
            continue;
        std::vector<std::string> includeDirs;
        for (const std::filesystem::path& dir : dependency.IncludeDirs)
            includeDirs.push_back(PathToUtf8(dir.lexically_relative(dependency.PackageRootDir)));
        m_Folders.push_back(Folder{dependency.SourceDir, FoldPathCaseForCompare(dependency.SourceDir),
                                   LoadSourceIgnoreRules(dependency.SourceDir, dependency.PackageRootDir), false,
                                   Join(includeDirs, ";")});
    }
}

NativeSourceTree::~NativeSourceTree() = default;
NativeSourceTree::NativeSourceTree(NativeSourceTree&& other) noexcept = default;
NativeSourceTree& NativeSourceTree::operator=(NativeSourceTree&& other) noexcept = default;

std::vector<std::filesystem::path> NativeSourceTree::Roots() const
{
    std::vector<std::filesystem::path> roots;
    roots.reserve(m_Folders.size());
    for (const Folder& folder : m_Folders)
        roots.push_back(folder.Root);
    return roots;
}

bool NativeSourceTree::Contains(const std::filesystem::path& file) const
{
    const std::filesystem::path foldedFile = FoldPathCaseForCompare(file);
    for (const Folder& folder : m_Folders)
    {
        const std::filesystem::path relative = RelativePathUnderRoot(foldedFile, folder.FoldedRoot);
        if (relative.empty() || !folder.AcceptsExtension(file) || folder.IsPlayerFile(relative))
            continue;

        // The directory decisions of the walk, made one directory at a time from the root.
        bool ignored = false;
        std::filesystem::path directory = folder.Root;
        for (const std::filesystem::path& segment : relative.parent_path())
        {
            directory /= segment;
            if (folder.IgnoreRules.ShouldIgnoreDirectory(directory, folder.Root))
            {
                ignored = true;
                break;
            }
        }
        if (!ignored && !folder.IgnoreRules.ShouldIgnoreCanonicalRelativePath(PathToUtf8(relative)))
            return true;
    }
    return false;
}

std::uint64_t NativeSourceTree::Hash(std::uint64_t seed) const
{
    std::uint64_t hash = seed;
    for (std::size_t folderIndex = 0; folderIndex < m_Folders.size(); ++folderIndex)
    {
        const Folder& folder = m_Folders[folderIndex];
        // An include folder opens with its place in the list and its package-relative include path,
        // not its absolute path: a file move or a "publicInclude" change alters the hash, a project move does not.
        if (!folder.HoldsTranslationUnits)
            hash = Hashing::Fnv1a64("include folder " + std::to_string(folderIndex) + " " + folder.IncludeDirs, hash);

        std::vector<std::string> entries;
        ForEachSourceUnder(
            folder.Root, folder.IgnoreRules,
            [&folder](const std::filesystem::path& path) { return folder.AcceptsExtension(path); },
            [&folder, &entries](const std::filesystem::path& path, const std::filesystem::path& relative) {
                if (!folder.IsPlayerFile(relative))
                    entries.push_back(SourceDigestEntry(path, relative));
                return true;
            });

        std::sort(entries.begin(), entries.end());
        for (const std::string& entry : entries)
            hash = Hashing::Fnv1a64(entry, hash);
    }
    return hash;
}

} // namespace NativeScripting
} // namespace GameEngine
