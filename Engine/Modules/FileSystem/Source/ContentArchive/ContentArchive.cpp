#include "FileSystem/Content/ContentArchive.h"

#include "ContentArchiveFormat.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/Fnv1a.h"
#include "Types/LittleEndianReader.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <system_error>
#include <utility>

namespace GameEngine::FileSystem
{
namespace
{

std::string Refusal(const std::filesystem::path& file, const std::string& reason)
{
    return "the content archive '" + PathToUtf8(file) + "' " + reason + "; export the game again";
}

bool ReadAt(SharedFileReader& reader, std::uint64_t offset, std::uint8_t* out, std::uint64_t bytes)
{
    return reader.SeekTo(offset) && reader.Read(out, bytes) == static_cast<int64>(bytes);
}

// Every 64-bit size that sizes memory goes through here: size_t has 32 bits on the web.
bool ToSize(std::uint64_t bytes, std::size_t& out)
{
    if (!std::in_range<std::size_t>(bytes))
        return false;
    out = static_cast<std::size_t>(bytes);
    return true;
}

} // namespace

std::optional<ContentArchive> ContentArchive::Open(const std::filesystem::path& file, std::string& error)
{
    SharedFileReader reader;
    if (!reader.Open(file))
    {
        error = Refusal(file, "cannot be opened");
        return std::nullopt;
    }
    const int64 fileBytes = reader.Size();
    std::uint8_t headerBytes[ContentArchiveFormat::kHeaderBytes] = {};
    if (fileBytes < static_cast<int64>(sizeof(headerBytes)) || !ReadAt(reader, 0, headerBytes, sizeof(headerBytes)))
    {
        error = Refusal(file, "is shorter than its header");
        return std::nullopt;
    }

    LittleEndianReader header(headerBytes);
    const std::uint8_t* magic = nullptr;
    std::uint32_t version = 0;
    std::uint32_t fileCount = 0;
    std::uint32_t partCount = 0;
    std::uint64_t indexOffset = 0;
    std::uint64_t indexBytes = 0;
    std::uint64_t indexHash = 0;
    const std::uint8_t* identities = nullptr;
    // The fields fill the header exactly. A mismatch is a format constant out of step: refuse, never read on.
    if (!header.Take(sizeof(ContentArchiveFormat::kMagic), magic) || !header.Read(version) ||
        !header.Read(fileCount) || !header.Read(partCount) || !header.Read(indexOffset) ||
        !header.Read(indexBytes) || !header.Read(indexHash) ||
        !header.Take(2 * ContentArchiveFormat::kIdentityBytes, identities) || !header.AtEnd())
    {
        error = Refusal(file, "has a header whose fields do not fill kHeaderBytes (a format constant is wrong)");
        return std::nullopt;
    }
    if (std::memcmp(magic, ContentArchiveFormat::kMagic, sizeof(ContentArchiveFormat::kMagic)) != 0)
    {
        error = Refusal(file, "is not a .gepak file");
        return std::nullopt;
    }
    if (version != ContentArchiveFormat::kVersion)
    {
        error = Refusal(file, "has format version " + std::to_string(version) + ", but this engine reads version " +
                                  std::to_string(ContentArchiveFormat::kVersion));
        return std::nullopt;
    }
    // The identities are reserved for patch archives; the index hash does not cover them.
    if (std::any_of(identities, identities + 2 * ContentArchiveFormat::kIdentityBytes,
                    [](std::uint8_t byte) { return byte != 0; }))
    {
        error = Refusal(file, "sets an archive or base identity, which this engine does not read");
        return std::nullopt;
    }
    if (indexBytes > ContentArchiveFormat::kMaxIndexBytes)
    {
        error = Refusal(file, "is corrupt (its index of " + std::to_string(indexBytes) + " bytes is more than the " +
                                  std::to_string(ContentArchiveFormat::kMaxIndexBytes) + " bytes an index may hold)");
        return std::nullopt;
    }
    // The index is the last thing in the file, so a truncated file always fails this check.
    if (indexOffset < ContentArchiveFormat::kHeaderBytes || indexOffset > static_cast<std::uint64_t>(fileBytes) ||
        indexBytes != static_cast<std::uint64_t>(fileBytes) - indexOffset)
    {
        error = Refusal(file, "is truncated or has extra bytes after its index");
        return std::nullopt;
    }

    static_assert(ContentArchiveFormat::kMaxIndexBytes <= SIZE_MAX, "an index must fit in memory on every platform");
    std::vector<std::uint8_t> indexImage(static_cast<std::size_t>(indexBytes));
    if (!ReadAt(reader, indexOffset, indexImage.data(), indexBytes))
    {
        error = Refusal(file, "cannot be read");
        return std::nullopt;
    }
    if (Hashing::Fnv1a64(indexImage.data(), indexImage.size()) != indexHash)
    {
        error = Refusal(file, "is corrupt (its index does not match its hash)");
        return std::nullopt;
    }

    if (std::uint64_t{partCount} * ContentArchiveFormat::kPartRecordBytes +
            std::uint64_t{fileCount} * ContentArchiveFormat::kMinFileRecordBytes >
        indexBytes)
    {
        error = Refusal(file, "is corrupt (its counts do not fit its index)");
        return std::nullopt;
    }

    ContentArchive archive;
    archive.m_File = file;
    LittleEndianReader index(indexImage);
    archive.m_Parts.resize(partCount);
    for (Part& part : archive.m_Parts)
    {
        std::uint8_t storage = 0;
        if (!index.Read(part.Offset) || !index.Read(part.StoredBytes) || !index.Read(part.DecodedBytes) ||
            !index.Read(storage) || part.Offset < ContentArchiveFormat::kHeaderBytes || part.Offset > indexOffset ||
            part.StoredBytes > indexOffset - part.Offset)
        {
            error = Refusal(file, "is corrupt (a part lies outside the stored bytes)");
            return std::nullopt;
        }
        if (storage != ContentArchiveFormat::kStoredAsIs)
        {
            error = Refusal(file, "stores a part in a way this engine cannot read (storage " +
                                      std::to_string(storage) + ")");
            return std::nullopt;
        }
        if (part.DecodedBytes != part.StoredBytes)
        {
            error = Refusal(file, "is corrupt (a part stored as is has a decoded size of " +
                                      std::to_string(part.DecodedBytes) + " bytes, not its stored " +
                                      std::to_string(part.StoredBytes) + ")");
            return std::nullopt;
        }
    }
    archive.m_Entries.resize(fileCount);
    for (Entry& entry : archive.m_Entries)
    {
        std::uint32_t pathBytes = 0, flags = 0, entryPartCount = 0;
        const std::uint8_t* path = nullptr;
        if (!index.Read(pathBytes) || !index.Take(pathBytes, path) || !index.Read(flags) || !index.Read(entry.Bytes) ||
            !index.Read(entryPartCount) || entryPartCount > indexBytes / sizeof(std::uint32_t))
        {
            error = Refusal(file, "is corrupt (its index ends inside a file record)");
            return std::nullopt;
        }
        entry.Path.assign(reinterpret_cast<const char*>(path), pathBytes);
        // Checked before any refusal quotes the path.
        if (!IsContainedRelativePath(entry.Path))
        {
            error = Refusal(file, "is corrupt (a file path is not legal)");
            return std::nullopt;
        }
        // Reserved for patch archives, for example to mark a base file deleted.
        if (flags != 0)
        {
            error = Refusal(file, "sets file flags this engine does not read, on the file '" + entry.Path + "'");
            return std::nullopt;
        }
        if (entryPartCount > ContentArchiveFormat::kMaxFileParts)
        {
            error = Refusal(file, "is corrupt (the file '" + entry.Path + "' names " + std::to_string(entryPartCount) +
                                      " parts, more than the " + std::to_string(ContentArchiveFormat::kMaxFileParts) +
                                      " a file may name)");
            return std::nullopt;
        }
        entry.Key = ToLowerAscii(entry.Path);
        entry.Parts.resize(entryPartCount);
        std::uint64_t decodedBytes = 0;
        for (std::uint32_t& number : entry.Parts)
        {
            if (!index.Read(number) || number >= partCount)
            {
                error = Refusal(file, "is corrupt (the file '" + entry.Path + "' names a part it does not have)");
                return std::nullopt;
            }
            // Compared before the add, so the sum cannot wrap.
            const std::uint64_t partBytes = archive.m_Parts[number].DecodedBytes;
            if (partBytes > ContentArchiveFormat::kMaxFileBytes - decodedBytes)
            {
                error = Refusal(file, "is corrupt (the file '" + entry.Path + "' holds more than the " +
                                          std::to_string(ContentArchiveFormat::kMaxFileBytes) +
                                          " bytes a file may hold)");
                return std::nullopt;
            }
            decodedBytes += partBytes;
        }
        if (decodedBytes != entry.Bytes)
        {
            error = Refusal(file, "is corrupt (the parts of the file '" + entry.Path + "' hold " +
                                      std::to_string(decodedBytes) + " bytes, but its record says " +
                                      std::to_string(entry.Bytes) + ")");
            return std::nullopt;
        }
        if (&entry != archive.m_Entries.data() && (&entry - 1)->Key >= entry.Key)
        {
            error = Refusal(file, "is corrupt (the path '" + entry.Path + "' is not in order)");
            return std::nullopt;
        }
    }
    if (!index.AtEnd())
    {
        error = Refusal(file, "is corrupt (its index is longer than its records)");
        return std::nullopt;
    }
    return archive;
}

bool ContentArchive::Contains(std::string_view path) const
{
    return Find(path) != nullptr;
}

bool ContentArchive::ReadFile(std::string_view path, std::vector<std::uint8_t>& out, std::string& error) const
{
    const Entry* entry = Find(path);
    if (entry == nullptr)
    {
        error = "the content archive '" + PathToUtf8(m_File) + "' has no file '" + std::string(path) + "'";
        return false;
    }
    // Open checked that the parts sum to entry->Bytes, at most kMaxFileBytes.
    std::size_t bytes = 0;
    if (!ToSize(entry->Bytes, bytes))
    {
        error = Refusal(m_File, "holds the file '" + entry->Path + "', too large for this platform's memory");
        return false;
    }
    out.resize(bytes);

    SharedFileReader reader;
    if (!reader.Open(m_File))
    {
        error = Refusal(m_File, "cannot be opened");
        return false;
    }
    std::size_t written = 0;
    for (const std::uint32_t number : entry->Parts)
    {
        const Part& part = m_Parts[number];
        if (part.StoredBytes > out.size() - written ||
            (part.StoredBytes != 0 && !ReadAt(reader, part.Offset, out.data() + written, part.StoredBytes)))
        {
            error = Refusal(m_File, "cannot be read at the file '" + entry->Path + "'");
            return false;
        }
        written += static_cast<std::size_t>(part.StoredBytes);
    }
    return true;
}

std::vector<std::string> ContentArchive::Paths() const
{
    std::vector<std::string> paths;
    paths.reserve(m_Entries.size());
    for (const Entry& entry : m_Entries)
        paths.push_back(entry.Path);
    return paths;
}

std::optional<std::size_t> ContentArchive::UnpackImage(std::span<const std::uint8_t> image,
                                                       const std::function<void()>& releaseImage,
                                                       const std::filesystem::path& file,
                                                       const std::filesystem::path& root,
                                                       std::string& error)
{
    std::filesystem::path extendedFile;
    const std::filesystem::path& systemFile = SystemPathOf(file, extendedFile);
    {
        // The stream gives no error code; the C runtime sets errno when the open or the write fails.
        errno = 0;
        std::ofstream out(systemFile, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
        out.close();
        const std::string reason = out ? std::string() : StreamFailureReason("the write failed");
        releaseImage();
        if (!out)
        {
            std::error_code ignored;
            std::filesystem::remove(systemFile, ignored);
            error = "cannot write the content archive '" + PathToUtf8(file) +
                    "' to unpack it: " + ContentArchiveFormat::WriteFailure(file, reason, "its path", "load again");
            return std::nullopt;
        }
    }
    const std::optional<ContentArchive> archive = Open(file, error);
    const bool unpacked = archive && archive->UnpackTo(root, error);
    std::error_code ignored;
    std::filesystem::remove(systemFile, ignored);
    if (!unpacked)
        return std::nullopt;
    return archive->m_Entries.size();
}

bool ContentArchive::UnpackTo(const std::filesystem::path& root, std::string& error) const
{
    std::vector<std::uint8_t> bytes;
    for (const Entry& entry : m_Entries)
    {
        if (!ReadFile(entry.Path, bytes, error))
            return false;
        // Open refused every path that leaves the archive's root, so the destination stays under `root`.
        const std::filesystem::path destination = root / PathFromUtf8(entry.Path);
        std::filesystem::path extendedDestination;
        const std::filesystem::path& systemDestination = SystemPathOf(destination, extendedDestination);
        std::filesystem::path extendedArchive;
        std::error_code missing;
        if (std::filesystem::equivalent(systemDestination, SystemPathOf(m_File, extendedArchive), missing))
        {
            error = "the content archive '" + PathToUtf8(m_File) + "' holds the file '" + entry.Path +
                    "', which would overwrite the archive itself; unpack it into another folder";
            return false;
        }
        std::error_code failure;
        std::filesystem::create_directories(ExtendedLengthPath(destination.parent_path()), failure);
        std::string reason = failure ? SystemReason(failure) : std::string();
        if (!failure)
        {
            // The stream gives no error code; the C runtime sets errno when the open or the write fails.
            errno = 0;
            std::ofstream out(systemDestination, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            out.close();
            if (!out)
                reason = StreamFailureReason("the write failed");
        }
        if (!reason.empty())
        {
            error = "cannot write '" + PathToUtf8(destination) + "' from the content archive '" + PathToUtf8(m_File) +
                    "': " + ContentArchiveFormat::WriteFailure(destination, reason, "its path", "try again");
            return false;
        }
    }
    return true;
}

const ContentArchive::Entry* ContentArchive::Find(std::string_view path) const
{
    // The keys are ToLowerAscii of the paths, and the compare folds `path` the same way, so a lookup builds no string.
    const auto found = std::ranges::lower_bound(m_Entries, path, LessIgnoreCase, &Entry::Key);
    return found != m_Entries.end() && EqualsIgnoreCase(found->Key, path) ? &*found : nullptr;
}

} // namespace GameEngine::FileSystem
