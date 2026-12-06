#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"

#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <climits>
#include <fstream>
#include <sstream>
#include <system_error>
#include <thread>

namespace GameEngine::FileSystem
{
std::filesystem::path MakeTemporarySiblingPath(const std::filesystem::path& target)
{
    static std::atomic<uint64_t> counter{0};
    std::ostringstream suffix;
    suffix << Platform::GetCurrentProcessId() << '-' << std::this_thread::get_id()
           << '-' << counter.fetch_add(1, std::memory_order_relaxed);
    auto filename = target.filename();
    filename += "." + suffix.str() + ".tmp";
    return target.parent_path() / filename;
}

bool ReplaceFileContents(const std::filesystem::path& target, std::string_view bytes)
{
    assert(!NoFileIoScope::IsOn() && "ReplaceFileContents writes a file inside a NoFileIoScope mark");
    const std::filesystem::path temporary = MakeTemporarySiblingPath(target);
    std::filesystem::path extendedTemporary;
    const std::filesystem::path& systemTemporary = SystemPathOf(temporary, extendedTemporary);
    {
        std::ofstream out(systemTemporary, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        // The close flushes the last bytes, so only the state after it tells that the system took every byte.
        out.close();
        if (out.fail())
        {
            std::error_code ignored;
            std::filesystem::remove(systemTemporary, ignored);
            return false;
        }
    }
    return PublishFile(temporary, target);
}

void RemoveSupersededSiblings(std::span<const std::filesystem::path> kept, std::string_view prefix,
                              std::string_view suffix, const std::function<bool()>& stillCurrent)
{
    if (kept.empty())
        return;
    std::error_code listError;
    for (std::filesystem::directory_iterator it(kept.front().parent_path(), listError), end; !listError && it != end;
         it.increment(listError))
    {
        const std::filesystem::path name = it->path().filename();
        const std::string text = PathToUtf8(name);
        if (!text.starts_with(prefix) || !text.ends_with(suffix) ||
            std::any_of(kept.begin(), kept.end(), [&name](const std::filesystem::path& file)
                        { return file.filename() == name; }))
            continue;
        if (stillCurrent && !stillCurrent())
            return;
        std::error_code removeError;
        std::filesystem::remove(it->path(), removeError);
    }
}

std::vector<std::filesystem::path> ListDirectories(const std::filesystem::path& root)
{
    assert(!NoFileIoScope::IsOn() && "ListDirectories lists a folder inside a NoFileIoScope mark");
    std::vector<std::filesystem::path> directories;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(root, ec))
    {
        std::error_code typeEc;
        if (entry.is_directory(typeEc))
            directories.push_back(entry.path());
    }
    if (ec)
        LOG_WARNING("FileSystem: listing '{}' failed ({})", PathToUtf8(root), ec.message());
    return directories;
}

std::vector<std::filesystem::path> ListFilesUnder(const std::filesystem::path& root)
{
    assert(!NoFileIoScope::IsOn() && "ListFilesUnder walks a folder inside a NoFileIoScope mark");
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code typeEc;
        if (it->is_regular_file(typeEc))
            files.push_back(it->path());
    }
    if (ec)
        LOG_WARNING("FileSystem: walking '{}' failed ({})", PathToUtf8(root), ec.message());
    return files;
}

std::filesystem::path PathAsOnDisk(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "PathAsOnDisk walks the disk inside a NoFileIoScope mark");
    std::error_code error;
    std::filesystem::path resolved = std::filesystem::weakly_canonical(ExtendedLengthPath(path), error);
    return error ? path : resolved;
}

std::filesystem::path ExtendedLengthPath(const std::filesystem::path& path)
{
#ifdef _WIN32
    constexpr std::wstring_view kExtendedPrefix = LR"(\\?\)";
    constexpr std::wstring_view kDevicePrefix = LR"(\\.\)";
    const std::wstring& native = path.native();
    if (native.empty() || native.starts_with(kExtendedPrefix) || native.starts_with(kDevicePrefix))
        return path;
    // GetFullPathNameW, the step that the system applies to every plain path: an extended-length path skips it, so
    // the result names the same file. A device name comes back in the `\\.\` form and stays a device.
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(path, error);
    if (error)
        return path;
    const std::wstring& full = absolute.native();
    if (full.starts_with(kExtendedPrefix) || full.starts_with(kDevicePrefix))
        return absolute;
    if (full.starts_with(LR"(\\)"))
        return std::filesystem::path(std::wstring(LR"(\\?\UNC\)") + full.substr(2));
    return std::filesystem::path(std::wstring(kExtendedPrefix) + full);
#else
    return path;
#endif
}

const std::filesystem::path& SystemPathOf(const std::filesystem::path& path,
                                          [[maybe_unused]] std::filesystem::path& extended)
{
#ifdef _WIN32
    // CreateDirectoryW refuses a path of MAX_PATH - 12 characters, the file calls one of MAX_PATH.
    constexpr std::size_t kShortestRefusedLength = 248;
    if (path.native().size() < kShortestRefusedLength && path.is_absolute())
        return path;
    extended = ExtendedLengthPath(path);
    return extended;
#else
    return path;
#endif
}

std::string SystemReason(const std::error_code& failure)
{
    std::string reason = failure.message();
    if (reason.ends_with('.'))
        reason.pop_back();
    return reason;
}

std::string LengthPastTheSystemLimit(const std::filesystem::path& path)
{
#ifdef _WIN32
    // In UTF-16 code units: CreateFileW and CreateDirectoryW open a `\\?\` path of 32766 and refuse one of 32767.
    constexpr std::size_t kLongestOpenedPath = 32766;
#else
    constexpr std::size_t kLongestOpenedPath = PATH_MAX - 1;
#endif
    const std::size_t length = ExtendedLengthPath(path).native().size();
    if (length <= kLongestOpenedPath)
        return {};
    return std::to_string(length) + " characters, more than the " + std::to_string(kLongestOpenedPath) +
           " characters that the file system opens";
}

std::string StreamFailureReason(std::string_view fallback)
{
    const int error = errno;
    return error != 0 ? std::generic_category().message(error) : std::string(fallback);
}

} // namespace GameEngine::FileSystem
