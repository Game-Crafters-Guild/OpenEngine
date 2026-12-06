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

// True for an extension of either list above. Case-insensitive.
bool IsWatchedNativeSourceExtension(const std::filesystem::path& path);

// Every header under `root` whose root-relative path ends with the segments of `includePath`
// (an #include path), skipping what the source walk of the module at `root` in `packageRoot` skips.
std::vector<std::filesystem::path> FindHeadersUnder(const std::filesystem::path& root,
                                                    const std::filesystem::path& packageRoot,
                                                    const std::filesystem::path& includePath);

/// The sources of one native module: all sources under SourceDir and the headers under the
/// SourceDir of each dependency. A folder skips what its own ignore rules and its package's
/// top-level Tests folder skip. SDK headers are no sources: the ABI digest covers the engine.
class NativeSourceTree
{
public:
    explicit NativeSourceTree(const NativeBuildConfig& config);
    ~NativeSourceTree();
    NativeSourceTree(NativeSourceTree&& other) noexcept;
    NativeSourceTree& operator=(NativeSourceTree&& other) noexcept;

    /// The folders that hold the sources: the source root first, then the include folders.
    std::vector<std::filesystem::path> Roots() const;

    /// True when `file` is a source of the module: inside one of its folders, with an
    /// extension that folder takes, and in no directory the folder's rules skip. The file may
    /// be gone; only a folder with a tool output name is read, for its marker file. Case-insensitive on Windows.
    bool Contains(const std::filesystem::path& file) const;

    /// Continues `seed` over the sorted {root-relative path}:{mtime}:{size} of every
    /// source, folder by folder, so the result changes on any source edit, add or
    /// remove and on nothing else.
    std::uint64_t Hash(std::uint64_t seed) const;

private:
    struct Folder;
    std::vector<Folder> m_Folders;
};

} // namespace NativeScripting
} // namespace GameEngine
