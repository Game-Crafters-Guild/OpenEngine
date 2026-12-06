#include "FileSystem/Content/ContentSources.h"

#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/PathUtils.h"

#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine::FileSystem
{
namespace
{

// Reads all of the file at `file` into `out`. Missing when it does not open, Failed when it gives fewer bytes than
// its size.
ContentSources::Read ReadLooseFile(const std::filesystem::path& file, std::vector<std::uint8_t>& out,
                                   std::string& error)
{
    SharedFileReader reader;
    if (!reader.Open(file))
        return ContentSources::Read::Missing;
    const int64 size = reader.Size();
    if (size >= 0 && std::in_range<std::size_t>(size))
    {
        out.resize(static_cast<std::size_t>(size));
        if (reader.Read(out.data(), out.size()) == size)
            return ContentSources::Read::Done;
    }
    error = "the content file '" + PathToUtf8(file) + "' does not read; export the game again";
    return ContentSources::Read::Failed;
}

// The entry of the file whose UTF-8 text is `file` in the folder whose text is `root`, or an empty view when the file
// is not under it. A view into `file`, so a lookup makes one string: the file's text.
std::string_view EntryUnder(std::string_view file, std::string_view root)
{
    if (file.size() <= root.size() + 1 || !file.starts_with(root) || file[root.size()] != '/')
        return {};
    const std::string_view entry = file.substr(root.size() + 1);
    return IsContainedRelativePath(entry) ? entry : std::string_view();
}

// Written at engine start before any reader; readers take it by reference, with no lock and no copy.
ContentSources s_Mounted;

} // namespace

void ContentSources::AddFolder(const std::filesystem::path& root)
{
    m_Sources.push_back({PathToUtf8(NormalizeDirectory(root)), nullptr});
}

bool ContentSources::AddArchive(const std::filesystem::path& archiveFile,
                                const std::filesystem::path& root,
                                std::string& error)
{
    std::optional<ContentArchive> archive = ContentArchive::Open(archiveFile, error);
    if (!archive)
        return false;
    m_Sources.push_back({PathToUtf8(NormalizeDirectory(root)), std::make_shared<const ContentArchive>(std::move(*archive))});
    return true;
}

ContentSources::Found ContentSources::Find(const std::filesystem::path& file) const
{
    const std::string text = PathToUtf8(file);
    bool under = false;
    for (const Source& source : m_Sources)
    {
        const std::string_view entry = EntryUnder(text, source.Root);
        if (entry.empty())
            continue;
        under = true;
        std::error_code ec;
        std::filesystem::path extendedFile;
        if (!source.Archive && std::filesystem::is_regular_file(SystemPathOf(file, extendedFile), ec))
            return Found::Folder;
        if (source.Archive && source.Archive->Contains(entry))
            return Found::Archive;
    }
    return under ? Found::Nowhere : Found::Outside;
}

ContentSources::Read ContentSources::ReadFile(const std::filesystem::path& file,
                                              std::vector<std::uint8_t>& out,
                                              std::string& error) const
{
    const std::string text = PathToUtf8(file);
    bool under = false;
    for (const Source& source : m_Sources)
    {
        const std::string_view entry = EntryUnder(text, source.Root);
        if (entry.empty())
            continue;
        under = true;
        if (!source.Archive)
        {
            if (const Read read = ReadLooseFile(file, out, error); read != Read::Missing)
                return read;
            continue;
        }
        if (!source.Archive->Contains(entry))
            continue;
        return source.Archive->ReadFile(entry, out, error) ? Read::Done : Read::Failed;
    }
    if (!under)
    {
        error = "'" + text + "' is outside the game's content";
        return Read::Outside;
    }
    error = "the game's content has no file '" + text + "'; export the game again";
    return Read::Missing;
}

bool ContentSources::ReadsArchivesOnly() const
{
    for (const Source& source : m_Sources)
    {
        if (!source.Archive)
            return false;
    }
    return !m_Sources.empty();
}

std::filesystem::path ContentSources::ArchiveRoot() const
{
    for (const Source& source : m_Sources)
    {
        if (source.Archive)
            return PathFromUtf8(source.Root);
    }
    return {};
}

void MountContent(ContentSources sources)
{
    s_Mounted = std::move(sources);
}

const ContentSources& MountedContent()
{
    return s_Mounted;
}

} // namespace GameEngine::FileSystem
