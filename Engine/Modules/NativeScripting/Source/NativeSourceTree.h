#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

struct NativeBuildConfig;

// The sources of a native module. The digest, the watcher and the generated project's source glob
// must skip the same paths (AssetIgnoreRules of each root): a package builds into a .Cache inside its
// root, and a reader that takes that output as a source leaves the module stale against its own build.

/// The translation-unit extensions the generated project compiles: .c as C, the others as C++.
inline constexpr std::array<std::string_view, 4> kNativeTranslationUnitExtensions{".cpp", ".cc", ".cxx", ".c"};

/// The header extensions a module includes and the ComponentScanner reflects from.
inline constexpr std::array<std::string_view, 4> kNativeHeaderExtensions{".h", ".hpp", ".hxx", ".hh"};

/// <BuildDir>/included_files.txt, beside the build record: the files outside a module's folders that its last
/// build read, one UTF-8 path a line.
inline constexpr const char* kIncludedFilesFileName = "included_files.txt";

/// The file in which the configure of a generated project writes the compiler's own include folders, as a
/// CMake list: the headers under them are no sources of the module (CMakeInvoker::ReadCompilerInputs).
inline constexpr const char* kCompilerIncludeFoldersFileName = "compiler_include_folders.txt";

// False when no build listed its included files (the last one ran without Ninja): they are unknown, not none.
bool HasIncludedFileList(const std::filesystem::path& buildDir);

// The paths of <buildDir>/included_files.txt; empty when the file is absent. A line that is not UTF-8 is skipped.
std::vector<std::filesystem::path> ReadIncludedFileList(const std::filesystem::path& buildDir);

// Makes `files` the whole of <buildDir>/included_files.txt: a reader sees the old list or the new one. False
// on an I/O failure.
bool WriteIncludedFileList(const std::filesystem::path& buildDir, const std::vector<std::filesystem::path>& files);

// Removes the list of an earlier build, so HasIncludedFileList is false. False on an I/O failure.
bool RemoveIncludedFileList(const std::filesystem::path& buildDir);

// True for an extension of either list above. Case-insensitive.
bool IsWatchedNativeSourceExtension(const std::filesystem::path& path);

// Every header under `root` whose root-relative path ends with the segments of `includePath`
// (an #include path), skipping what the source walk of the module at `root` in `packageRoot` skips.
std::vector<std::filesystem::path> FindHeadersUnder(const std::filesystem::path& root,
                                                    const std::filesystem::path& packageRoot,
                                                    const std::filesystem::path& includePath);

/// The part of a module's digest that is no source of it: the configuration, the numbers of the SDK and the definitions.
/// The component scanner counts too, because it writes a source of the module.
std::uint64_t HashEngineInputs(const NativeBuildConfig& config);

/// The sources of a native module: all sources under SourceDir, the headers under each dependency's SourceDir
/// (each folder skips what its ignore rules and its package's Tests folder skip), and the included files that
/// the last build listed (ReadIncludedFileList). SDK headers are no sources: the engine version stands for them.
class NativeSourceTree
{
public:
    explicit NativeSourceTree(const NativeBuildConfig& config);
    ~NativeSourceTree();
    NativeSourceTree(NativeSourceTree&& other) noexcept;
    NativeSourceTree& operator=(NativeSourceTree&& other) noexcept;

    /// The folders that hold the sources, watched with their subfolders: the source root first,
    /// then the include folders.
    std::vector<std::filesystem::path> Roots() const;

    /// The included files, in the order of the list.
    const std::vector<std::filesystem::path>& IncludedFiles() const { return m_IncludedFiles; }

    /// True when `file` is an included file, or is inside a folder with an extension it takes and in no directory
    /// its rules skip. The file may be gone; only a folder with a tool output name is read, for its marker file.
    /// Case-insensitive on Windows.
    bool Contains(const std::filesystem::path& file) const;

    /// Continues `seed` over the sorted {root-relative path}:{mtime}:{size} of every source
    /// of the folders, folder by folder, so the result changes on any edit, add or remove in them.
    std::uint64_t HashFolders(std::uint64_t seed) const;

    /// Continues `seed` over {path}:{mtime}:{size} of each included file. A file written between `editedSince`
    /// (the start of a build, which may have read it before) and now gets an entry that no check repeats.
    /// The check passes file_time_type::max().
    std::uint64_t HashIncludedFiles(std::uint64_t seed, std::filesystem::file_time_type editedSince) const;

    /// The files of `readFiles` (the files that a build of `config` read, CMakeInvoker::ReadCompilerInputs)
    /// that are included files: none in the module's folders, under an SDK folder or under BuildDir.
    static std::vector<std::filesystem::path> IncludedFilesOf(const NativeBuildConfig& config,
                                                              const std::vector<std::filesystem::path>& readFiles);

private:
    struct Folder;
    bool InFolders(const std::filesystem::path& file) const;

    std::vector<Folder> m_Folders;
    std::vector<std::filesystem::path> m_IncludedFiles;
    // FoldPathCaseForCompare of each included file, sorted, for Contains.
    std::vector<std::filesystem::path> m_FoldedIncludedFiles;
};

} // namespace NativeScripting
} // namespace GameEngine
