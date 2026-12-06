#pragma once

#include "Types/ByteRun.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::FileSystem
{

/// The one writer of the content archive (ContentArchive.h). A file is a list of parts. A part
/// with the same bytes as an earlier part is stored once, so two shader programs that use the
/// same compiled stage keep one copy of that stage.
class ContentArchiveWriter
{
public:
    /// Add the file at `path` (relative, '/' separators, no '.' or '..' part). Its bytes are
    /// `parts` in order. The writer holds the parts until it is destroyed.
    void Add(std::string path, std::vector<std::vector<std::uint8_t>> parts);

    /// Add the file at `path` whose bytes are `runs` of the file `source`, in order. The writer
    /// keeps only the source path and the runs; Write reads the bytes in blocks of a fixed size,
    /// so its memory does not grow with the parts. `source` must not change until Write returns.
    void AddFromSource(std::string path, std::filesystem::path source, std::vector<ByteRun> runs);

    /// Add the files at `paths` (relative to `root`, '/' separators), one part each, read from `root` at Write.
    /// Returns false with `error` set for a file that is missing; a path the archive refuses is left to Write,
    /// which refuses it with the fix.
    bool AddFilesUnder(const std::filesystem::path& root, std::span<const std::string> paths, std::string& error);

    /// Write every added file to `file`, sorted by path, so the same files give the same bytes. Returns false with
    /// `error` set for an illegal path, two paths that differ only in letter case, a file past the format's limits,
    /// a source file that is missing or shorter than its runs, or a failed write.
    bool Write(const std::filesystem::path& file, std::string& error) const;

private:
    struct PendingFile
    {
        std::string Path;
        std::vector<std::vector<std::uint8_t>> Held; // The parts given to Add.
        std::filesystem::path Source;                // Empty for a file given to Add.
        std::vector<ByteRun> Runs;                   // The parts in Source.
    };
    std::vector<PendingFile> m_Files;
};

} // namespace GameEngine::FileSystem
