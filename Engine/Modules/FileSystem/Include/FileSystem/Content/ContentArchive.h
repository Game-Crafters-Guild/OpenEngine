#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The content archive (.gepak, format version 2): one read-only file that holds the files of a
// shipped game. ContentArchiveFormat.h holds the layout; ContentArchiveWriter is its one writer.
namespace GameEngine::FileSystem
{

/// The packed game file, at the root of an export's content.
inline constexpr std::string_view kContentArchiveFileName = "Content.gepak";

/// Reads a content archive. Open reads and checks the header and the index once; ReadFile
/// reads the bytes of one file. Lookups ignore ASCII letter case on every platform.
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

    /// Read the bytes of the file at `path` ('/' separators) into `out`. Returns false with `error` set when the
    /// archive has no such file or the read fails. Each call opens the archive file.
    bool ReadFile(std::string_view path, std::vector<std::uint8_t>& out, std::string& error) const;

    /// The paths of every file, in the letter case the archive stores, sorted by their lower-case form.
    std::vector<std::string> Paths() const;

    /// Write every file under `root` at its path, creating folders as needed. Returns false with `error` set at
    /// the first file that cannot be read or written, or whose path is the archive file itself. `root` is meant to
    /// be an empty folder: a file already at a path is replaced, and a link already under `root` is followed.
    bool UnpackTo(const std::filesystem::path& root, std::string& error) const;

private:
    struct Part
    {
        std::uint64_t Offset = 0;
        std::uint64_t StoredBytes = 0;
        std::uint64_t DecodedBytes = 0;
    };
    struct Entry
    {
        std::string Path;
        std::string Key; // Path with ASCII letters folded to lower case.
        std::uint64_t Bytes = 0; // The sum of the decoded bytes of its parts, checked at open.
        std::vector<std::uint32_t> Parts;
    };

    const Entry* Find(std::string_view path) const;

    std::filesystem::path m_File;
    std::vector<Part> m_Parts;
    std::vector<Entry> m_Entries; // Sorted by Key.
};

} // namespace GameEngine::FileSystem
