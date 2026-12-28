#pragma once

#include "FileSystem/FileFacts.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class ByteBuffer;
}

namespace GameEngine::FileSystem
{

class ContentArchive;
struct FolderListing;

/// Where a game's content files are read from: an ordered list of folders on disk and content archives. A file is
/// named by its path on disk; the first source that holds the path under its folder and has the file serves it.
/// A shipped run lists its archive alone; a development run lists the content folder first, so a loose file wins.
///
/// The path rule: a path is under a source when its text, made absolute against the first mount's current folder and
/// normal, starts with the source's folder as given or as on disk (one disk call at the mount). Letter case follows
/// kDefaultVolumeLetterCase; no lookup resolves a link.
class ContentSources
{
public:
    /// What a lookup of a path found.
    enum class Found : std::uint8_t
    {
        Outside, ///< No source holds the path under its folder.
        Nowhere, ///< A source holds the path under its folder, and no source has the file.
        Folder,  ///< The file is on disk.
        Archive, ///< The file is an entry of an archive.
    };

    /// The outcome of a read.
    enum class Read : std::uint8_t
    {
        Done,    ///< The bytes are read.
        Outside, ///< No source holds the path under its folder.
        Missing, ///< A source holds the path under its folder, and no source has the file.
        Failed,  ///< A source has the file and its bytes do not read.
    };

    /// Serve the files under `root` from the disk.
    void AddFolder(const std::filesystem::path& root);

    /// Serve the files under `root` from the archive `archiveFile`, whose entry for a file is its path under `root`.
    /// False, with `error` naming the file and the fix, when the archive does not open.
    bool AddArchive(const std::filesystem::path& archiveFile, const std::filesystem::path& root, std::string& error);

    /// The first source that has `file`. A path is under a folder when its text after the folder's is a contained
    /// relative path (IsContainedRelativePath): one that walks out through ".." is not.
    Found Find(const std::filesystem::path& file) const;

    /// A file of an archive source, as Find gives it: ContentArchive::ReadRange reads it with no second lookup. It
    /// shares the archive with the sources, so it reads after a MountContent frees them.
    struct PackedFile
    {
        std::shared_ptr<const ContentArchive> Archive;
        std::uint32_t Index = 0; // the file's place in Archive's index
    };

    /// As Find; for Archive it also sets `packed`.
    Found Find(const std::filesystem::path& file, PackedFile& packed) const;

    /// The files that the archive sources hold under `folder` at any depth, in the archives' key order (ASCII letter
    /// case ignored), spelled with `folder` made absolute and normal; a path that two sources hold is listed once.
    /// No disk call: a folder source is not listed.
    std::vector<std::filesystem::path> ArchiveFilesUnder(const std::filesystem::path& folder) const;

    /// Reads `bytes` bytes (FileRead::kToEnd: to the end) of `file` from byte `offset` into `out`, with its facts (a packed
    /// file's hold the packed file's write time and its place in it). A range past the end is Failed. Failed sets
    /// `error`, which names the file; Outside and Missing build no text (MessageFor). No source: Outside, no memory.
    Read ReadRange(const std::filesystem::path& file, std::uint64_t offset, std::uint64_t bytes, ByteBuffer& out,
                   FileFacts& facts, std::string& error) const;

    /// The error of a read of `file` that ended `outcome`: Outside names each source's folders, Missing says to
    /// export the game again (the read queue's failed result for a file no source has; the shared readers log no text
    /// for a miss). Empty for Done and Failed.
    std::string MessageFor(Read outcome, const std::filesystem::path& file) const;

    /// The number of files in the archive sources, a path that two hold counted twice. No disk call.
    std::size_t ArchiveFileCount() const;

    /// True when there are sources and every one is an archive: the run reads no loose file of its content.
    bool ReadsArchivesOnly() const;

    /// The folder of the first archive source, or an empty path when there is none.
    std::filesystem::path ArchiveRoot() const;

private:
    struct Source
    {
        std::string Root;       // As given, absolute: UTF-8 with '/' separators, lexically normal, no trailing '/'
        std::string RootOnDisk; // Root as on disk in the same form, or empty when its text is Root's
        std::shared_ptr<const ContentArchive> Archive; // null for a folder
    };

    friend bool ContentOrDiskHasFile(const std::filesystem::path& file);
    friend bool ContentOrDiskHasFolder(const std::filesystem::path& folder);
    friend bool ContentOrDiskHasEntry(const std::filesystem::path& path);
    friend FolderListing ListContentOrDiskFolder(const std::filesystem::path& folder);

    void Add(const std::filesystem::path& root, std::shared_ptr<const ContentArchive> archive);
    // As Find; `askedDisk` is set when a folder source asked the disk for `file`. The disk is asked once at most.
    Found Lookup(const std::filesystem::path& file, PackedFile& packed, bool& askedDisk) const;
    enum class ArchiveMatch
    {
        FilesUnder,       // a file under the path at any depth
        FileOrFilesUnder, // the path as a file, or a file under it at any depth
    };
    // The names of the files and of the folders directly in `folder` that the archive sources hold, each list in key
    // order; a name that two sources give is listed once, as the first spells it. No disk call.
    void ArchiveChildrenOf(const std::filesystem::path& folder, std::vector<std::string>& files,
                           std::vector<std::string>& folders) const;
    // True when an archive source has `path` as `match` asks. No disk call.
    bool ArchiveHas(const std::filesystem::path& path, ArchiveMatch match) const;
    // The entry of `text` (PathText) under `source`'s folder, or an empty view.
    static std::string_view EntryUnder(std::string_view text, const Source& source);
    // The entry of the folder `text` (FolderPathText) under `source`'s folder: empty for the source's folder itself,
    // none when the folder is not under it.
    static std::optional<std::string_view> FolderEntryUnder(std::string_view text, const Source& source);
    // `file` in the form a lookup compares: absolute against m_Base, normal, '/' separators. No disk call.
    std::string PathText(const std::filesystem::path& file) const;
    // PathText of `folder` with no trailing '/'.
    std::string FolderPathText(const std::filesystem::path& folder) const;
    std::string OutsideMessage(const std::filesystem::path& file) const;

    std::vector<Source> m_Sources;
    std::filesystem::path m_Base; // the current folder at the first mount: the base of a relative path
};

/// Makes `sources` the content of this process; an empty list unmounts. Call it at engine start, before any read;
/// reads then come from any thread.
void MountContent(ContentSources sources);

/// The content of this process: empty until MountContent.
const ContentSources& MountedContent();

/// True when the mounted content has `file` (an entry of an archive source, or a regular file under a folder source),
/// else when the disk has a regular file at `file`. Asks the disk once at most: a folder source that holds the path
/// has asked it already. A directory is not a file.
bool ContentOrDiskHasFile(const std::filesystem::path& file);

/// True when an archive source of the mounted content has a file under `folder` at any depth (one search of its sorted
/// index; no list is built), else when the disk has a directory at `folder` (one disk call).
bool ContentOrDiskHasFolder(const std::filesystem::path& folder);

/// For a path that may name a file or a folder: true when an archive source of the mounted content has `path` as a
/// file or has a file under it at any depth (no list is built), else when the disk has a regular file or a directory
/// at `path` (one disk call; a folder source's files are the disk's).
bool ContentOrDiskHasEntry(const std::filesystem::path& path);

/// The files and the folders directly in one folder (ListContentOrDiskFolder).
struct FolderListing
{
    std::vector<std::filesystem::path> Files;
    std::vector<std::filesystem::path> Folders;
};

/// The regular files and the directories directly in `folder`, each spelled `folder` / its name: those on the disk and
/// those that an archive source of the mounted content holds (a folder there is one with a file under it). Each list
/// is in name order, ASCII letter case ignored; a name that the disk and an archive both give is listed once, as the
/// disk spells it. A folder that neither has gives empty lists.
FolderListing ListContentOrDiskFolder(const std::filesystem::path& folder);

#if GE_DEBUG_INSTRUMENTATION
/// Adds to `folders` each folder that ListContentOrDiskFolder lists on the calling thread; null stops it. For tests
/// that pin how often a search lists a folder.
void SetFolderListingRecordForTest(std::vector<std::filesystem::path>* folders);
#endif

} // namespace GameEngine::FileSystem
