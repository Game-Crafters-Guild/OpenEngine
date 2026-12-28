#pragma once

#include "FileSystem/SharedFileRead.h"
#include "Types/FunctionRef.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The content archive (.gepak, format version 3): one read-only file that holds the files of a
// shipped game. ContentArchiveFormat.h holds the layout; ContentArchiveWriter is its one writer.
namespace GameEngine
{
class ByteBuffer;
}

namespace GameEngine::FileSystem
{

/// The packed game file, at the root of an export's content.
inline constexpr std::string_view kContentArchiveFileName = "Content.gepak";

/// Reads a content archive. Open reads and checks the header and the index once and keeps the file open until the
/// archive is destroyed; ReadFile reads the bytes of one file at their offsets on that one handle; many threads can
/// call it at once (on Windows their reads run one at a time). Lookups ignore ASCII letter case on every platform.
class ContentArchive
{
public:
    /// Returns no archive, with `error` set to a message that names `file` and the fix, when the
    /// file is missing, truncated, of another format version or corrupt.
    static std::optional<ContentArchive> Open(const std::filesystem::path& file, std::string& error);

    /// Unpack the archive `image`, held in memory (a fetched archive), under `root`. The reader reads a file, so
    /// the image is written to `file` first and `file` is removed after. `releaseImage` is called once the write
    /// ends, before the unpack: the caller frees the image there, so the unpack does not also hold it. Returns the
    /// number of files, or none with `error` set as Open and UnpackTo set it.
    static std::optional<std::size_t> UnpackImage(std::span<const std::uint8_t> image,
                                                  const std::function<void()>& releaseImage,
                                                  const std::filesystem::path& file, const std::filesystem::path& root,
                                                  std::string& error);

    /// True when the archive holds `path`. The path uses '/' separators on every platform. ASCII letter case does
    /// not count.
    bool Contains(std::string_view path) const;

    /// Read the file at `path` ('/' separators) into `out`. False with `error` set when the archive has no such file,
    /// the file holds over 2^31 - 1 bytes (refused before any allocation) or a read fails (`out` is then partly read),
    /// also after the archive file shrank. A file removed or replaced after Open reads from the kept handle.
    bool ReadFile(std::string_view path, std::vector<std::uint8_t>& out, std::string& error) const;

    /// The place of the file at `path` ('/' separators, ASCII letter case ignored) in the index, or none. ReadRange
    /// reads the file at its place with no second search.
    std::optional<std::uint32_t> IndexOf(std::string_view path) const;

    /// Reads `bytes` bytes (FileRead::kToEnd: to the end) of file `index` from byte `offset` into `out`, with `facts`
    /// (size, write time at Open, archive identity joined to `index`); reads as ReadRangeInto into a buffer of their
    /// size. False as ReadFile, also past the end or over 2^31 - 1 bytes, with `out` and `facts` unchanged.
    bool ReadRange(std::uint32_t index, std::uint64_t offset, std::uint64_t bytes, ByteBuffer& out, FileFacts& facts,
                   std::string& error) const;

    /// As ReadRange, with no facts: it makes no text.
    bool ReadRange(std::uint32_t index, std::uint64_t offset, std::uint64_t bytes, ByteBuffer& out,
                   std::string& error) const;

    /// Reads `out.size()` bytes of file `index` from byte `offset` into `out`. It reads only the parts the range meets
    /// (none for an empty range) and allocates nothing for a part stored as is. False as ReadRange, with `out` partly
    /// written.
    bool ReadRangeInto(std::uint32_t index, std::uint64_t offset, std::span<std::uint8_t> out,
                       std::string& error) const;

    /// Gives the bytes of file `index` to `take` in order, in blocks of at most 1 MiB through one buffer, so a file
    /// past the most bytes one read gives can be read whole. False with `error` set as ReadRange sets it, or when
    /// `take` returns false: the read stops there and `error` holds what `take` wrote in it, if anything.
    bool ReadInBlocks(std::uint32_t index, FunctionRef<bool(std::span<const std::uint8_t>, std::string&)> take,
                      std::string& error) const;

    /// The number of files in the archive, read from its index.
    std::size_t FileCount() const { return m_Entries.size(); }

    /// The paths of every file, in the letter case the archive stores, sorted by their lower-case form.
    std::vector<std::string> Paths() const;

    /// The paths of the files under `folder` ('/' separators, no trailing '/', ASCII letter case ignored) at any depth,
    /// as Paths gives them and in its order; every path for an empty `folder`. Binary searches of the sorted index.
    std::vector<std::string> PathsUnder(std::string_view folder) const;

    /// True when PathsUnder(folder) would list a path. Binary searches of the sorted index; allocates nothing.
    bool HasPathsUnder(std::string_view folder) const;

    /// The names of the files and of the folders directly in a folder (ChildrenOf).
    struct Children
    {
        std::vector<std::string> Files;   // In key order, as the archive spells them.
        std::vector<std::string> Folders; // In key order, each as the first path under it spells it.
        std::size_t EntriesRead = 0;      // The index entries that the listing read: its cost.
    };

    /// The files and the folders directly in `folder` (as PathsUnder takes it); a folder is one with a file under it.
    /// It reads each file directly in `folder` and, for each folder, one binary search over the run of its paths, so
    /// it reads no path deeper than one level and copies only the names it gives.
    Children ChildrenOf(std::string_view folder) const;

    /// Write every file under `root` at its path, creating folders as needed. Returns false with `error` set at the
    /// first file that cannot be read or written (that file is removed; the files before it stay) or whose path is
    /// the archive itself. `root` is meant to be empty: a file at a path is replaced, and a link under it is followed.
    bool UnpackTo(const std::filesystem::path& root, std::string& error) const;

private:
    struct Part
    {
        std::uint64_t Offset = 0;
        std::uint64_t StoredBytes = 0;
        std::uint64_t DecodedBytes = 0;
        std::uint8_t Storage = 0; // ContentArchiveFormat::kStoredAsIs or kStoredAsZstdFrame.
    };
    struct Entry
    {
        std::string Path;
        std::string Key; // Path with ASCII letters folded to lower case.
        std::uint64_t Bytes = 0; // The sum of the decoded bytes of its parts, checked at open.
        std::vector<std::uint32_t> Parts;
        // Every part but the last decodes to kPartBytes, and the last to at most that: a range starts its read at the
        // part that holds its first byte. Else a read walks the parts from the first.
        bool FullParts = false;
    };

    const Entry* Find(std::string_view path) const;
    // The entries under `folder`, as PathsUnder takes it: one run of the sorted index (every entry for an empty
    // `folder`). Two binary searches that build no text.
    std::span<const Entry> EntriesUnder(std::string_view folder) const;
    // As above; adds to `entriesRead` each entry that the two searches read.
    std::span<const Entry> EntriesUnder(std::string_view folder, std::size_t& entriesRead) const;
    // The file at `index` and the size of its range from `offset`, `bytes` long (FileRead::kToEnd: to the end). False
    // with `error` set, as ReadRange sets it, when there is no such file or range or the range is too large to read.
    bool CheckRange(std::uint32_t index, std::uint64_t offset, std::uint64_t bytes, const Entry*& entry,
                    std::size_t& size, std::string& error) const;
    // Reads `out.size()` bytes of `entry` from its byte `offset` into `out`; CheckRange checked the range.
    bool ReadParts(const Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out, std::string& error) const;
    // Reads `bytes` decoded bytes of `part`, a part of `entry`, from its byte `from` into `out`; they lie inside its
    // DecodedBytes. False with `error` set, naming the file, when the read fails or a compressed part does not decode
    // to exactly its DecodedBytes.
    bool ReadPart(const Part& part, const Entry& entry, std::uint64_t from, std::size_t bytes, std::uint8_t* out,
                  std::string& error) const;

    std::filesystem::path m_File;
    SharedFileReader m_Reader; // Open's handle on m_File; only ReadAt reads it.
    FileFacts m_Facts;         // m_File's facts at Open, from m_Reader.
    std::vector<Part> m_Parts;
    std::vector<Entry> m_Entries; // Sorted by Key.
};

} // namespace GameEngine::FileSystem
