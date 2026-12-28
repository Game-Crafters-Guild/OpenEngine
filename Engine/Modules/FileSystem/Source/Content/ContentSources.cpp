#include "FileSystem/Content/ContentSources.h"

#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>
#include <iterator>
#include <optional>
#include <system_error>
#include <utility>

namespace GameEngine::FileSystem
{
namespace
{

std::string FolderText(const std::filesystem::path& folder)
{
    return WithoutExtendedPrefix(PathToUtf8(NormalizeDirectory(folder)));
}

// True when the folder texts `a` and `b` name one folder by the letter case rule of the default volume.
bool SameFolderText(std::string_view a, std::string_view b)
{
    if constexpr (kDefaultVolumeLetterCase == PathLetterCase::Ignored)
        return EqualsIgnoreCase(a, b);
    else
        return a == b;
}

// The entry of the file whose text is `file` in the folder whose text is `root`, or an empty view when the file is
// not under it. A view into `file`.
std::string_view EntryUnderFolder(std::string_view file, std::string_view root)
{
    if (root.empty() || file.size() <= root.size() + 1 || file[root.size()] != '/' ||
        !SameFolderText(file.substr(0, root.size()), root))
        return {};
    const std::string_view entry = file.substr(root.size() + 1);
    return IsContainedRelativePath(entry) ? entry : std::string_view();
}

// Reads `bytes` bytes (FileRead::kToEnd: to the end) of the file at `file` from byte `offset` into `out`, with
// its facts. Missing when it does not open; Failed when the range is past its end or its bytes do not read.
ContentSources::Read ReadLooseRange(const std::filesystem::path& file, std::uint64_t offset, std::uint64_t bytes,
                                    ByteBuffer& out, FileFacts& facts, std::string& error)
{
    SharedFileReader reader;
    if (!reader.Open(file))
        return ContentSources::Read::Missing;
    std::optional<FileFacts> found = reader.Facts();
    const int64 size = reader.Size();
    if (found && size >= 0)
    {
        const std::uint64_t fileBytes = static_cast<std::uint64_t>(size);
        if (bytes == FileRead::kToEnd && offset <= fileBytes)
            bytes = fileBytes - offset;
        if (offset > fileBytes || bytes > fileBytes - offset)
        {
            error = "the content file '" + PathToUtf8(file) + "' has no " + std::to_string(bytes) +
                    " bytes from byte " + std::to_string(offset);
            return ContentSources::Read::Failed;
        }
        if (std::in_range<std::size_t>(bytes))
        {
            ByteBuffer read(static_cast<std::size_t>(bytes));
            if (bytes == 0 || reader.ReadAt(offset, read.Data(), bytes) == static_cast<int64>(bytes))
            {
                out = std::move(read);
                facts = std::move(*found);
                return ContentSources::Read::Done;
            }
        }
    }
    error = "the content file '" + PathToUtf8(file) + "' does not read; export the game again";
    return ContentSources::Read::Failed;
}

// Written at engine start before any reader; readers take it by reference, with no lock and no copy.
ContentSources s_Mounted;

} // namespace

void ContentSources::AddFolder(const std::filesystem::path& root)
{
    Add(root, nullptr);
}

bool ContentSources::AddArchive(const std::filesystem::path& archiveFile,
                                const std::filesystem::path& root,
                                std::string& error)
{
    std::optional<ContentArchive> archive = ContentArchive::Open(archiveFile, error);
    if (!archive)
        return false;
    Add(root, std::make_shared<const ContentArchive>(std::move(*archive)));
    return true;
}

void ContentSources::Add(const std::filesystem::path& root, std::shared_ptr<const ContentArchive> archive)
{
    if (m_Base.empty())
    {
        std::error_code ec;
        m_Base = std::filesystem::current_path(ec);
    }
    const std::filesystem::path given = root.is_absolute() ? root : m_Base / root;
    Source source{FolderText(given), FolderText(PathAsOnDisk(given)), std::move(archive)};
    if (source.RootOnDisk == source.Root)
        source.RootOnDisk.clear();
    m_Sources.push_back(std::move(source));
}

std::string_view ContentSources::EntryUnder(std::string_view text, const Source& source)
{
    const std::string_view entry = EntryUnderFolder(text, source.Root);
    return entry.empty() ? EntryUnderFolder(text, source.RootOnDisk) : entry;
}

std::optional<std::string_view> ContentSources::FolderEntryUnder(std::string_view text, const Source& source)
{
    if (SameFolderText(text, source.Root) || (!source.RootOnDisk.empty() && SameFolderText(text, source.RootOnDisk)))
        return std::string_view();
    const std::string_view entry = EntryUnder(text, source);
    return entry.empty() ? std::nullopt : std::optional<std::string_view>(entry);
}

std::string ContentSources::PathText(const std::filesystem::path& file) const
{
    return WithoutExtendedPrefix(PathToUtf8((file.is_absolute() ? file : m_Base / file).lexically_normal()));
}

std::string ContentSources::FolderPathText(const std::filesystem::path& folder) const
{
    std::string text = PathText(folder);
    while (text.size() > 1 && text.back() == '/')
        text.pop_back();
    return text;
}

std::string ContentSources::OutsideMessage(const std::filesystem::path& file) const
{
    std::string message = "'" + PathToUtf8(file) + "' is outside the game's content, which is under";
    for (const Source& source : m_Sources)
    {
        message += " '" + source.Root + "'";
        if (!source.RootOnDisk.empty())
            message += " (on disk '" + source.RootOnDisk + "')";
    }
    return message + "; a path through a link that the game did not start from is outside it";
}

ContentSources::Found ContentSources::Find(const std::filesystem::path& file) const
{
    PackedFile packed;
    return Find(file, packed);
}

ContentSources::Found ContentSources::Find(const std::filesystem::path& file, PackedFile& packed) const
{
    bool askedDisk = false;
    return Lookup(file, packed, askedDisk);
}

ContentSources::Found ContentSources::Lookup(const std::filesystem::path& file, PackedFile& packed,
                                             bool& askedDisk) const
{
    askedDisk = false;
    if (m_Sources.empty())
        return Found::Outside;
    const std::string text = PathText(file);
    bool under = false;
    for (const Source& source : m_Sources)
    {
        const std::string_view entry = EntryUnder(text, source);
        if (entry.empty())
            continue;
        under = true;
        if (!source.Archive)
        {
            // Every folder source asks the disk for the same path text, so a second one gets the same answer.
            if (askedDisk)
                continue;
            askedDisk = true;
            assert(!NoFileIoScope::IsOn() && "ContentSources::Find stats a file inside a NoFileIoScope mark");
            std::error_code ec;
            const std::filesystem::path looseFile = PathFromUtf8(text);
            std::filesystem::path extendedFile;
            if (std::filesystem::is_regular_file(SystemPathOf(looseFile, extendedFile), ec))
                return Found::Folder;
            continue;
        }
        if (const std::optional<std::uint32_t> index = source.Archive->IndexOf(entry))
        {
            packed = {source.Archive, *index};
            return Found::Archive;
        }
    }
    return under ? Found::Nowhere : Found::Outside;
}

void ContentSources::ArchiveChildrenOf(const std::filesystem::path& folder, std::vector<std::string>& files,
                                       std::vector<std::string>& folders) const
{
    if (m_Sources.empty())
        return;
    const std::string text = FolderPathText(folder);
    std::size_t listingSources = 0;
    for (const Source& source : m_Sources)
    {
        const std::optional<std::string_view> entry = source.Archive ? FolderEntryUnder(text, source) : std::nullopt;
        if (!entry)
            continue;
        ContentArchive::Children children = source.Archive->ChildrenOf(*entry);
        listingSources += children.Files.empty() && children.Folders.empty() ? 0 : 1;
        std::ranges::move(children.Files, std::back_inserter(files));
        std::ranges::move(children.Folders, std::back_inserter(folders));
    }
    // As ArchiveFilesUnder: a name repeats only when two archive sources list in `folder`; the first spelling stays.
    if (listingSources > 1)
    {
        for (std::vector<std::string>* names : {&files, &folders})
        {
            std::ranges::stable_sort(*names, LessIgnoreCase);
            const auto [repeatsBegin, repeatsEnd] = std::ranges::unique(*names, EqualsIgnoreCase);
            names->erase(repeatsBegin, repeatsEnd);
        }
    }
}

std::vector<std::filesystem::path> ContentSources::ArchiveFilesUnder(const std::filesystem::path& folder) const
{
    std::vector<std::filesystem::path> files;
    if (m_Sources.empty())
        return files;
    const std::string text = FolderPathText(folder);
    const std::filesystem::path base = PathFromUtf8(text);
    // Each file's path under `folder` as its archive spells it, in the archive's key order.
    std::vector<std::string> names;
    std::size_t listingSources = 0;
    for (const Source& source : m_Sources)
    {
        const std::optional<std::string_view> entry = source.Archive ? FolderEntryUnder(text, source) : std::nullopt;
        if (!entry)
            continue;
        const std::vector<std::string> paths = source.Archive->PathsUnder(*entry);
        listingSources += paths.empty() ? 0 : 1;
        const std::size_t prefix = entry->empty() ? 0 : entry->size() + 1;
        for (const std::string& path : paths)
            names.push_back(path.substr(prefix));
    }
    // An archive holds each key once, and its keys ignore ASCII letter case on every volume, as Find does. A path can
    // repeat only when two archive sources list under `folder`: the lists then merge by key, and the first spelling stays.
    if (listingSources > 1)
    {
        std::ranges::stable_sort(names, LessIgnoreCase);
        const auto [repeatsBegin, repeatsEnd] = std::ranges::unique(names, EqualsIgnoreCase);
        names.erase(repeatsBegin, repeatsEnd);
    }
    files.reserve(names.size());
    for (const std::string& name : names)
        files.push_back(base / PathFromUtf8(name));
    return files;
}

ContentSources::Read ContentSources::ReadRange(const std::filesystem::path& file,
                                               std::uint64_t offset,
                                               std::uint64_t bytes,
                                               ByteBuffer& out,
                                               FileFacts& facts,
                                               std::string& error) const
{
    if (m_Sources.empty())
        return Read::Outside;
    const std::string text = PathText(file);
    bool under = false;
    for (const Source& source : m_Sources)
    {
        const std::string_view entry = EntryUnder(text, source);
        if (entry.empty())
            continue;
        under = true;
        if (!source.Archive)
        {
            if (const Read read = ReadLooseRange(PathFromUtf8(text), offset, bytes, out, facts, error);
                read != Read::Missing)
                return read;
            continue;
        }
        const std::optional<std::uint32_t> index = source.Archive->IndexOf(entry);
        if (!index)
            continue;
        return source.Archive->ReadRange(*index, offset, bytes, out, facts, error) ? Read::Done : Read::Failed;
    }
    return under ? Read::Missing : Read::Outside;
}

std::string ContentSources::MessageFor(Read outcome, const std::filesystem::path& file) const
{
    if (outcome == Read::Outside)
        return OutsideMessage(file);
    if (outcome == Read::Missing)
        return "the game's content has no file '" + PathToUtf8(file) + "'; export the game again";
    return {};
}

std::size_t ContentSources::ArchiveFileCount() const
{
    std::size_t files = 0;
    for (const Source& source : m_Sources)
    {
        if (source.Archive)
            files += source.Archive->FileCount();
    }
    return files;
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

bool ContentSources::ArchiveHas(const std::filesystem::path& path, ArchiveMatch match) const
{
    if (m_Sources.empty())
        return false;
    const std::string text = FolderPathText(path);
    for (const Source& source : m_Sources)
    {
        if (!source.Archive)
            continue;
        const std::optional<std::string_view> entry = FolderEntryUnder(text, source);
        if (!entry)
            continue;
        if (match == ArchiveMatch::FileOrFilesUnder && !entry->empty() && source.Archive->IndexOf(*entry))
            return true;
        if (source.Archive->HasPathsUnder(*entry))
            return true;
    }
    return false;
}

bool ContentOrDiskHasFile(const std::filesystem::path& file)
{
    using Found = ContentSources::Found;
    ContentSources::PackedFile packed;
    bool askedDisk = false;
    const Found found = s_Mounted.Lookup(file, packed, askedDisk);
    if (found == Found::Archive || found == Found::Folder)
        return true;
    if (askedDisk)
        return false;
    assert(!NoFileIoScope::IsOn() && "ContentOrDiskHasFile stats a file inside a NoFileIoScope mark");
    std::error_code ec;
    std::filesystem::path extended;
    return std::filesystem::is_regular_file(SystemPathOf(file, extended), ec);
}

bool ContentOrDiskHasFolder(const std::filesystem::path& folder)
{
    if (s_Mounted.ArchiveHas(folder, ContentSources::ArchiveMatch::FilesUnder))
        return true;
    assert(!NoFileIoScope::IsOn() && "ContentOrDiskHasFolder stats a folder inside a NoFileIoScope mark");
    std::error_code ec;
    std::filesystem::path extended;
    return std::filesystem::is_directory(SystemPathOf(folder, extended), ec);
}

bool ContentOrDiskHasEntry(const std::filesystem::path& path)
{
    if (s_Mounted.ArchiveHas(path, ContentSources::ArchiveMatch::FileOrFilesUnder))
        return true;
    assert(!NoFileIoScope::IsOn() && "ContentOrDiskHasEntry stats a path inside a NoFileIoScope mark");
    std::error_code ec;
    std::filesystem::path extended;
    const std::filesystem::file_status status = std::filesystem::status(SystemPathOf(path, extended), ec);
    return std::filesystem::is_regular_file(status) || std::filesystem::is_directory(status);
}

namespace
{
// Adds to `names`, sorted by LessIgnoreCase, each of `more` that it does not hold, ASCII letter case ignored.
void AddNamesNotListed(const std::vector<std::string>& more, std::vector<std::string>& names)
{
    // An add can move the elements, so the end of the names listed before is taken again for each name.
    const auto listed = static_cast<std::ptrdiff_t>(names.size());
    for (const std::string& name : more)
    {
        if (!std::ranges::binary_search(names.begin(), names.begin() + listed, name, LessIgnoreCase))
            names.push_back(name);
    }
}

#if GE_DEBUG_INSTRUMENTATION
// SetFolderListingRecordForTest's record for this thread; null outside a counting test.
thread_local std::vector<std::filesystem::path>* t_ListedFolders = nullptr;
#endif
} // namespace

#if GE_DEBUG_INSTRUMENTATION
void SetFolderListingRecordForTest(std::vector<std::filesystem::path>* folders)
{
    t_ListedFolders = folders;
}
#endif

FolderListing ListContentOrDiskFolder(const std::filesystem::path& folder)
{
    assert(!NoFileIoScope::IsOn() && "ListContentOrDiskFolder lists a folder inside a NoFileIoScope mark");
#if GE_DEBUG_INSTRUMENTATION
    if (t_ListedFolders)
        t_ListedFolders->push_back(folder);
#endif
    std::vector<std::string> files;
    std::vector<std::string> folders;
    std::error_code ec;
    std::filesystem::path extended;
    for (std::filesystem::directory_iterator entry(SystemPathOf(folder, extended), ec), end; !ec && entry != end;
         entry.increment(ec))
    {
        std::error_code typeEc;
        if (entry->is_regular_file(typeEc))
            files.push_back(PathToUtf8(entry->path().filename()));
        else if (entry->is_directory(typeEc))
            folders.push_back(PathToUtf8(entry->path().filename()));
    }
    std::ranges::stable_sort(files, LessIgnoreCase);
    std::ranges::stable_sort(folders, LessIgnoreCase);

    std::vector<std::string> packedFiles;
    std::vector<std::string> packedFolders;
    s_Mounted.ArchiveChildrenOf(folder, packedFiles, packedFolders);
    AddNamesNotListed(packedFiles, files);
    AddNamesNotListed(packedFolders, folders);
    std::ranges::sort(files, LessIgnoreCase);
    std::ranges::sort(folders, LessIgnoreCase);

    FolderListing listing;
    listing.Files.reserve(files.size());
    listing.Folders.reserve(folders.size());
    for (const std::string& name : files)
        listing.Files.push_back(folder / PathFromUtf8(name));
    for (const std::string& name : folders)
        listing.Folders.push_back(folder / PathFromUtf8(name));
    return listing;
}

} // namespace GameEngine::FileSystem
