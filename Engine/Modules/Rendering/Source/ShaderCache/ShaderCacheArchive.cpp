#include "Rendering/ShaderCache/ShaderCacheArchive.h"
#include "ShaderCacheArchivePrivate.h"

#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstdint>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Rendering
{
namespace
{

std::string Refusal(const std::filesystem::path& file, const std::string& reason)
{
    return "cannot pack the shader cache file '" + PathToUtf8(file) + "': " + reason;
}

// Reads all of the opened file into `out`; false when the read gives fewer bytes than its size.
bool ReadWholeFile(SharedFileReader& reader, std::vector<std::uint8_t>& out)
{
    const int64 size = reader.Size();
    if (size < 0 || !std::in_range<std::size_t>(size))
        return false;
    out.resize(static_cast<std::size_t>(size));
    return reader.Read(out.data(), out.size()) == size;
}

// Reads the package at `file` and gives its runs, cut at its stages. The bytes are freed on return.
bool PackageRuns(const std::filesystem::path& file, std::vector<ByteRun>& runs, std::string& error)
{
    std::vector<std::uint8_t> bytes;
    SharedFileReader reader;
    if (!reader.Open(file) || !ReadWholeFile(reader, bytes))
    {
        error = Refusal(file, "the file cannot be read");
        return false;
    }
    std::string reason;
    if (!SplitShaderPackageAtStages(bytes, runs, &reason))
    {
        error = Refusal(file, reason + "; delete the file and compile the shader cache again");
        return false;
    }
    return true;
}

} // namespace

bool AddShaderCacheToArchive(const std::filesystem::path& cacheRoot,
                             std::string_view entryPrefix,
                             FileSystem::ContentArchiveWriter& writer,
                             std::string& error)
{
    // The walk gives each file under the extended-length root, so a file name is taken relative to that root.
    const std::filesystem::path walkRoot = FileSystem::ExtendedLengthPath(cacheRoot);
    std::error_code failure;
    std::filesystem::recursive_directory_iterator entry(walkRoot, failure);
    for (; !failure && entry != std::filesystem::recursive_directory_iterator(); entry.increment(failure))
    {
        if (!entry->is_regular_file(failure))
        {
            if (failure)
                break;
            continue;
        }
        // The reads open `file` in the long-path form themselves, so a refusal names it under `cacheRoot`.
        const std::filesystem::path relative = RelativePathUnderRoot(entry->path(), walkRoot);
        const std::filesystem::path file = cacheRoot / relative;
        const std::uint64_t size = entry->file_size(failure);
        if (failure)
            break;
        std::vector<ByteRun> runs;
        if (LowerCaseExtension(file) != ".shaderpkg")
            runs.push_back({0, size});
        else if (!PackageRuns(file, runs, error))
            return false;
        writer.AddFromSource(PathToUtf8(PathFromUtf8(entryPrefix) / relative), file, std::move(runs));
    }
    if (failure)
    {
        error = "cannot pack the shader cache folder '" + PathToUtf8(cacheRoot) + "': " + failure.message();
        return false;
    }
    return true;
}

namespace
{

// The shader cache folder of the mounted content's archive, or an empty path when no archive is mounted.
std::filesystem::path MountedShaderCacheRoot(const FileSystem::ContentSources& content)
{
    const std::filesystem::path root = content.ArchiveRoot();
    return root.empty() ? root : (root / PathFromUtf8(kShaderCacheEntryPrefix)).lexically_normal();
}

} // namespace

std::vector<std::filesystem::path> ShaderCacheProbeRoots(const std::vector<std::filesystem::path>& readOnlyRoots,
                                                         const std::filesystem::path& writableRoot)
{
    const FileSystem::ContentSources& content = FileSystem::MountedContent();
    const std::filesystem::path mountRoot = MountedShaderCacheRoot(content);
    std::vector<std::filesystem::path> roots;
    if (mountRoot.empty() || !content.ReadsArchivesOnly())
        roots = readOnlyRoots;
    if (!mountRoot.empty() && std::find(roots.begin(), roots.end(), mountRoot) == roots.end())
        roots.push_back(mountRoot);
    roots.push_back(writableRoot);
    return roots;
}

bool ShaderCacheArchiveServes(const std::filesystem::path& file)
{
    const FileSystem::ContentSources::Found found = FileSystem::MountedContent().Find(file);
    return found == FileSystem::ContentSources::Found::Archive || found == FileSystem::ContentSources::Found::Nowhere;
}

bool ReadShaderCacheFile(const std::filesystem::path& file, std::vector<std::uint8_t>& out)
{
    // A file outside the content (the run's writable root) is read from the disk; a missing file is a cache miss
    // and stays quiet; a file that does not read is a damaged install.
    std::string error;
    ByteBuffer bytes;
    FileSystem::FileFacts facts;
    switch (FileSystem::MountedContent().ReadRange(file, 0, FileSystem::FileRead::kToEnd, bytes, facts, error))
    {
    case FileSystem::ContentSources::Read::Done:
        out.assign(bytes.Data(), bytes.Data() + bytes.Size());
        return true;
    case FileSystem::ContentSources::Read::Missing:
        return false;
    case FileSystem::ContentSources::Read::Failed:
        Logger::Log::Error("[ShaderCache] {}", error);
        return false;
    case FileSystem::ContentSources::Read::Outside:
        break;
    }
    SharedFileReader reader;
    return reader.Open(file) && ReadWholeFile(reader, out);
}

} // namespace GameEngine::Rendering
