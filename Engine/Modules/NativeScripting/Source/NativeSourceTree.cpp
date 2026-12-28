#include "NativeSourceTree.h"

#include "AssetCore/AssetIgnoreRules.h"
#include "FileSystem/FileSystem.h"       // ReplaceFileContents
#include "FileSystem/SharedFileRead.h" // ReadFileTextShared
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeSourceTree.h" // HasWatchedNativeSource
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h" // Split

#include <algorithm>
#include <optional>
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

// The time and the size of a file. A failed read gives the error values that std::filesystem returns.
struct FileStamp
{
    std::filesystem::file_time_type Written;
    std::uintmax_t Size = 0;
};

// One status read: a directory_entry keeps the time and the size that its refresh read (on Windows).
FileStamp ReadFileStamp(const std::filesystem::path& path)
{
    std::error_code ec;
    const std::filesystem::directory_entry entry(path, ec);
    std::error_code timeEc;
    std::error_code sizeEc;
    return FileStamp{entry.last_write_time(timeEc), entry.file_size(sizeEc)};
}

// The digest entry of one source: "{name}:{mtime}:{size}", where the name is the root-relative path.
std::string SourceDigestEntry(const std::filesystem::path& name, const FileStamp& stamp)
{
    std::ostringstream text;
    text << PathToUtf8(name) << ':' << static_cast<long long>(stamp.Written.time_since_epoch().count()) << ':'
         << stamp.Size;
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

bool HasIncludedFileList(const std::filesystem::path& buildDir)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(buildDir / kIncludedFilesFileName, ec);
}

bool RemoveIncludedFileList(const std::filesystem::path& buildDir)
{
    std::error_code ec;
    std::filesystem::remove(buildDir / kIncludedFilesFileName, ec);
    return !ec;
}

std::vector<std::filesystem::path> ReadIncludedFileList(const std::filesystem::path& buildDir)
{
    std::vector<std::filesystem::path> files;
    std::string text;
    if (!ReadFileTextShared(buildDir / kIncludedFilesFileName, text))
        return files;
    for (const std::string_view line : Split(text, '\n'))
    {
        if (const std::optional<std::filesystem::path> file = PathFromUtf8IfValid(TrimAnyOfView(line, "\r"));
            file && !file->empty())
            files.push_back(*file);
    }
    return files;
}

bool WriteIncludedFileList(const std::filesystem::path& buildDir, const std::vector<std::filesystem::path>& files)
{
    std::string text;
    for (const std::filesystem::path& file : files)
        text += PathToUtf8(file) + '\n';
    std::error_code ec;
    std::filesystem::create_directories(buildDir, ec);
    return FileSystem::ReplaceFileContents(buildDir / kIncludedFilesFileName, text);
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

std::uint64_t HashEngineInputs(const NativeBuildConfig& config)
{
    std::uint64_t hash = Hashing::Fnv1a64(config.Config);
    hash = Hashing::Fnv1a64Value(hash, config.Interface.Engine);
    if (!config.EditorImportLib.empty())
        hash = Hashing::Fnv1a64Value(hash, config.Interface.Editor);
    hash = Hashing::Fnv1a64Value(hash, config.Interface.ComponentScanner);
    for (const std::string& definition : config.CompileDefinitions)
        hash = Hashing::Fnv1a64(definition, hash);
    return hash;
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
    if (!config.BuildDir.empty())
        m_IncludedFiles = ReadIncludedFileList(config.BuildDir);
    for (const std::filesystem::path& file : m_IncludedFiles)
        m_FoldedIncludedFiles.push_back(FoldPathCaseForCompare(file.lexically_normal()));
    std::sort(m_FoldedIncludedFiles.begin(), m_FoldedIncludedFiles.end());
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
    return std::binary_search(m_FoldedIncludedFiles.begin(), m_FoldedIncludedFiles.end(),
                              FoldPathCaseForCompare(file.lexically_normal())) ||
           InFolders(file);
}

bool NativeSourceTree::InFolders(const std::filesystem::path& file) const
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

std::uint64_t NativeSourceTree::HashFolders(std::uint64_t seed) const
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
                    entries.push_back(SourceDigestEntry(relative, ReadFileStamp(path)));
                return true;
            });

        std::sort(entries.begin(), entries.end());
        for (const std::string& entry : entries)
            hash = Hashing::Fnv1a64(entry, hash);
    }
    return hash;
}

std::uint64_t NativeSourceTree::HashIncludedFiles(std::uint64_t seed, std::filesystem::file_time_type editedSince) const
{
    // The heading is hashed for every module, also with no included file. A string_view: a character array
    // would take the overload Fnv1a64(const void*, size, seed) and read `seed` bytes.
    constexpr std::string_view kIncludedFilesHeading = "included files";
    std::uint64_t hash = Hashing::Fnv1a64(kIncludedFilesHeading, seed);
    for (const std::filesystem::path& file : m_IncludedFiles)
    {
        const FileStamp stamp = ReadFileStamp(file);
        // Now is read after the stamp: a time after it is a clock that differs (a share, an archive), and a
        // write during this hash is earlier than it, so it counts as an edit.
        const std::filesystem::file_time_type now = std::filesystem::file_time_type::clock::now();
        const bool editedDuringBuild = stamp.Written >= editedSince && stamp.Written <= now;
        hash = Hashing::Fnv1a64(editedDuringBuild ? PathToUtf8(file) + ":edited during the build"
                                                  : SourceDigestEntry(file, stamp),
                                hash);
    }
    return hash;
}

std::vector<std::filesystem::path> NativeSourceTree::IncludedFilesOf(const NativeBuildConfig& config,
                                                                     const std::vector<std::filesystem::path>& readFiles)
{
    // The engine version stands for the SDK folders; the build folder holds what the build itself wrote.
    std::vector<std::filesystem::path> skippedFolders{config.SdkRoot, config.BuildDir};
    skippedFolders.insert(skippedFolders.end(), config.IncludeDirs.begin(), config.IncludeDirs.end());
    skippedFolders.insert(skippedFolders.end(), config.EditorIncludeDirs.begin(), config.EditorIncludeDirs.end());
    std::vector<std::filesystem::path> foldedSkipped;
    for (const std::filesystem::path& folder : skippedFolders)
    {
        if (!folder.empty())
            foldedSkipped.push_back(FoldPathCaseForCompare(folder.lexically_normal()));
    }

    NativeBuildConfig foldersOnly = config;
    foldersOnly.BuildDir.clear(); // the folders alone: the list of the last build is replaced, not filtered
    const NativeSourceTree tree(foldersOnly);
    std::vector<std::filesystem::path> included;
    for (const std::filesystem::path& file : readFiles)
    {
        const std::filesystem::path folded = FoldPathCaseForCompare(file.lexically_normal());
        const bool skipped = std::any_of(foldedSkipped.begin(), foldedSkipped.end(), [&folded](const auto& folder) {
            return !RelativePathUnderRoot(folded, folder).empty();
        });
        if (!skipped && !tree.InFolders(file))
            included.push_back(file);
    }
    return included;
}

} // namespace NativeScripting
} // namespace GameEngine
