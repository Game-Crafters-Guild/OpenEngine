#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::FileSystem
{

class ContentArchive;

/// Where a game's content files are read from: an ordered list of folders on disk and content archives. A file is
/// named by its path on disk; the first source that holds the path under its folder and has the file serves it.
/// A shipped run lists its archive alone; a development run lists the content folder first, so a loose file wins.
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

    /// Reads the bytes of `file` from the first source that has it into `out`. Every outcome but Done sets `error`
    /// to one message that names the file; a folder whose file does not open passes the read to the next source.
    Read ReadFile(const std::filesystem::path& file, std::vector<std::uint8_t>& out, std::string& error) const;

    /// True when there are sources and every one is an archive: the run reads no loose file of its content.
    bool ReadsArchivesOnly() const;

    /// The folder of the first archive source, or an empty path when there is none.
    std::filesystem::path ArchiveRoot() const;

private:
    struct Source
    {
        std::string Root; // UTF-8 with '/' separators, lexically normal, no trailing '/'
        std::shared_ptr<const ContentArchive> Archive; // null for a folder
    };
    std::vector<Source> m_Sources;
};

/// Makes `sources` the content of this process; an empty list unmounts. Call it at engine start, before any read;
/// reads then come from any thread.
void MountContent(ContentSources sources);

/// The content of this process: empty until MountContent.
const ContentSources& MountedContent();

} // namespace GameEngine::FileSystem
