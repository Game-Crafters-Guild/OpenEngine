#pragma once

#include "Types/ByteRun.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::FileSystem
{

/// How the writer stores the parts of a file given to AddFromSource or AddFilesUnder. Add's files take WriterDecides.
enum class AddStorage : std::uint8_t
{
    WriterDecides, ///< a part is one zstd frame when the frame saves at least one eighth of its bytes, else as is
    AsIs,          ///< every part is stored as is
};

/// The one writer of the content archive (ContentArchive.h). A file is a list of parts; a part with the bytes and the
/// AddStorage of an earlier part is stored once. A part is one zstd frame when the frame saves at least one eighth of
/// its bytes and its file is not added AddStorage::AsIs, else it is stored as is.
class ContentArchiveWriter
{
public:
    /// The most bytes of a file added AddStorage::WriterDecides, 2^31 - 1: a game reads such a file whole, in one
    /// read. Write refuses a larger file.
    static constexpr std::uint64_t kMaxWholeReadBytes = (std::uint64_t{1} << 31) - 1;

    /// Add the file at `path` (relative, '/' separators, no '.' or '..' part). Its bytes are
    /// `parts` in order. The writer holds the parts until it is destroyed.
    void Add(std::string path, std::vector<std::vector<std::uint8_t>> parts);

    /// Add the file at `path` whose bytes are `runs` of the file `source`, in order. The writer
    /// keeps only the source path and the runs; Write reads the bytes in blocks of a fixed size,
    /// so its memory does not grow with the parts. `source` must not change until Write returns.
    void AddFromSource(std::string path,
                       std::filesystem::path source,
                       std::vector<ByteRun> runs,
                       AddStorage storage = AddStorage::WriterDecides);

    /// Add the files at `paths` (relative to `root`, '/' separators), read from `root` at Write and cut into parts of
    /// at most 1 MiB. Returns false with `error` set for a missing file; Write refuses an illegal path with its fix.
    bool AddFilesUnder(const std::filesystem::path& root,
                       std::span<const std::string> paths,
                       std::string& error,
                       AddStorage storage = AddStorage::WriterDecides);

    /// Write every added file to `file`, sorted by path; one build of zstd gives the same bytes for the same files.
    /// False with `error` set for an illegal path, two paths that differ only in letter case, a file past the format's
    /// limits, a missing or short source file, a failed compression, or a failed write.
    bool Write(const std::filesystem::path& file, std::string& error) const;

private:
    struct PendingFile
    {
        std::string Path;
        std::vector<std::vector<std::uint8_t>> Held; // The parts given to Add.
        std::filesystem::path Source;                // Empty for a file given to Add.
        std::vector<ByteRun> Runs;                   // The parts in Source.
        AddStorage Storage = AddStorage::WriterDecides;
    };
    std::vector<PendingFile> m_Files;
};

} // namespace GameEngine::FileSystem
