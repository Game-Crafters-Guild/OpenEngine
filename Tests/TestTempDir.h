#pragma once

#include "Types/ParseNumber.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <process.h> // _getpid
#else
#include <unistd.h>
#endif

namespace GameEngine::TestUtils
{

inline std::uint64_t GetProcessIdForTests()
{
#if defined(_WIN32)
    return static_cast<std::uint64_t>(::_getpid());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

/// The start of the name of a test program's temp root (Tests/TestTempRoot.cpp).
inline constexpr std::string_view kTempRootPrefix = "ge-test-";

/// The digits of the process id in a temp root's name: as many as the largest process id of the platform has
/// (macOS 99999, Linux 4194304, Windows 4294967295), so all root names of a platform have one length.
#if defined(_WIN32)
inline constexpr std::size_t kTempRootIdDigits = 10;
#elif defined(__APPLE__)
inline constexpr std::size_t kTempRootIdDigits = 5;
#else
inline constexpr std::size_t kTempRootIdDigits = 7;
#endif

/// The name of the temp root of the process `processId`: kTempRootPrefix, then the id with leading zeros.
inline std::string TempRootName(std::uint64_t processId)
{
    const std::string digits = std::to_string(processId);
    std::string name(kTempRootPrefix);
    if (digits.size() < kTempRootIdDigits)
        name.append(kTempRootIdDigits - digits.size(), '0');
    name += digits;
    return name;
}

/// The process id in the temp root name `name`, or nullopt when `name` is not the name of a temp root.
inline std::optional<std::uint64_t> ProcessIdOfTempRoot(std::string_view name)
{
    if (name.size() != kTempRootPrefix.size() + kTempRootIdDigits || !name.starts_with(kTempRootPrefix))
        return std::nullopt;
    return ParseUnsigned(name.substr(kTempRootPrefix.size()));
}

/// Creates a new directory under the temp root and returns its canonical spelling (no
/// symlink, no 8.3 short name), which equals the path the engine resolves through
/// weakly_canonical as a plain string. The caller removes it, or hands it to ScopedTempDir.
/// Throws std::filesystem::filesystem_error, which names the path, when the create fails or
/// the directory exists already.
inline std::filesystem::path MakeUniqueTempDirectory(std::string_view prefix)
{
    namespace fs = std::filesystem;
    const std::uint64_t pid = GetProcessIdForTests();
    const std::uint64_t stamp = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());

    std::string name;
    name.reserve(prefix.size() + 64);
    name.append(prefix.begin(), prefix.end());
    name.push_back('_');
    name += std::to_string(pid);
    name.push_back('_');
    name += std::to_string(stamp);

    std::error_code ec;
    fs::path base = fs::temp_directory_path(ec);
    if (ec)
        base = fs::path("/tmp");

    // canonical() needs an existing path: resolve the temp root, then add the leaf by its full name.
    ec.clear();
    if (fs::path resolved = fs::canonical(base, ec); !ec && !resolved.empty())
        base = std::move(resolved);

    // The process id and the clock count make the name unique, except for two calls in one
    // process in one clock tick: that case throws, so two tests never share a directory.
    fs::path directory = base / name;
    if (!fs::create_directory(directory))
        throw fs::filesystem_error("MakeUniqueTempDirectory: the directory exists already", directory,
                                   std::make_error_code(std::errc::file_exists));
    return directory;
}

/// A directory that exists for the lifetime of the object: created (with its parents) on
/// construction, removed recursively on destruction. Pair with MakeUniqueTempDirectory() for
/// a per-process scratch tree.
class ScopedTempDir
{
  public:
    explicit ScopedTempDir(std::filesystem::path path)
        : m_Path(std::move(path))
    {
        std::error_code ec;
        std::filesystem::create_directories(m_Path, ec);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Path, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const std::filesystem::path& Path() const { return m_Path; }

  private:
    std::filesystem::path m_Path;
};

/// Relative folder names of exactly `length` characters: folders of at most 41 characters, joined by '/'.
inline std::string LongRelativeFolder(std::size_t length)
{
    constexpr std::size_t kFolderCharacters = 40;
    std::string folders;
    while (length - folders.size() > kFolderCharacters + 1)
        folders += std::string(kFolderCharacters, 'f') + '/';
    folders += std::string(length - folders.size(), 'f');
    return folders;
}

/// A folder under `root` whose path is exactly `length` characters. `root` is shorter than `length - 1`.
inline std::filesystem::path FolderOfLength(const std::filesystem::path& root, std::size_t length)
{
    return root / LongRelativeFolder(length - root.native().size() - 1);
}

} // namespace GameEngine::TestUtils
