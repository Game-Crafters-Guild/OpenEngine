#include "FileSystem/Content/ContentArchive.h"

#include "ContentArchiveFormat.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/ByteBuffer.h"
#include "Types/Fnv1a.h"
#include "Types/LittleEndianReader.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <ranges>
#include <span>
#include <system_error>
#include <utility>

#include <zstd.h>

namespace GameEngine::FileSystem
{
namespace
{

std::string Refusal(const std::filesystem::path& file, const std::string& reason)
{
    return "the content archive '" + PathToUtf8(file) + "' " + reason + "; export the game again";
}

// The refusal of a read of `bytes` bytes from byte `offset` of the file `path`, more than one read gives.
std::string PastTheReadLimit(const std::filesystem::path& file, const std::string& path, std::uint64_t offset,
                             std::uint64_t bytes)
{
    return "the content archive '" + PathToUtf8(file) + "' cannot read " + std::to_string(bytes) + " bytes from byte " +
           std::to_string(offset) + " of the file '" + path + "' at once: one read gives at most " +
           std::to_string(ContentArchiveFormat::kMaxReadBytes) + " bytes; read the file by ranges";
}

// True when all `bytes` at `offset` read; a file that ends before them fails.
bool ReadAllAt(const SharedFileReader& reader, std::uint64_t offset, std::uint8_t* out, std::uint64_t bytes)
{
    return reader.ReadAt(offset, out, bytes) == static_cast<int64>(bytes);
}

// Every 64-bit size that sizes memory goes through here: size_t has 32 bits on the web.
bool ToSize(std::uint64_t bytes, std::size_t& out)
{
    if (!std::in_range<std::size_t>(bytes))
        return false;
    out = static_cast<std::size_t>(bytes);
    return true;
}

// One zstd decode context a thread, made at the thread's first decode and freed when the thread ends.
struct ThreadDecodeContext
{
    ThreadDecodeContext() = default;
    ThreadDecodeContext(const ThreadDecodeContext&) = delete;
    ThreadDecodeContext& operator=(const ThreadDecodeContext&) = delete;
    ~ThreadDecodeContext() { ZSTD_freeDCtx(Value); }

    ZSTD_DCtx* Value = nullptr;
};

// The zstd frame format (RFC 8878, section 3.1.1): a frame starts with the 4-byte magic number ZSTD_MAGICNUMBER, then
// the frame header descriptor byte, whose bit 2 is the Content_Checksum_flag.
constexpr std::size_t kFrameDescriptorAt = 4;
constexpr std::uint8_t kFrameContentChecksumBit = 1u << 2;

// True when `frame` starts with the magic number of the current zstd format and sets the content checksum flag. The
// library also decodes the formats before 0.8, which carry no checksum, and a skippable frame, which decodes to none.
bool IsZstdFrameWithChecksum(std::span<const std::uint8_t> frame)
{
    LittleEndianReader reader(frame);
    std::uint32_t magic = 0;
    return reader.Read(magic) && magic == ZSTD_MAGICNUMBER && frame.size() > kFrameDescriptorAt &&
           (frame[kFrameDescriptorAt] & kFrameContentChecksumBit) != 0;
}

// True when `frame` is exactly one zstd frame: the library's size of its first frame is all of `frame`. A frame that
// the library cannot size is not one frame.
bool IsOneFrame(std::span<const std::uint8_t> frame)
{
    const std::size_t firstFrameBytes = ZSTD_findFrameCompressedSize(frame.data(), frame.size());
    return ZSTD_isError(firstFrameBytes) == 0 && firstFrameBytes == frame.size();
}

// The thread's zstd decode context, made at its first use; null when the library cannot make one.
ZSTD_DCtx* ThreadDecodeContextOf()
{
    thread_local ThreadDecodeContext context;
    if (context.Value == nullptr)
        context.Value = ZSTD_createDCtx();
    return context.Value;
}

// Decodes `frame`, one whole zstd frame, into exactly `bytes` bytes at `out` with `context`; the library checks the
// frame's content checksum when the frame carries one. False when the frame is damaged or decodes to another count.
bool DecodeFrame(ZSTD_DCtx* context, std::span<const std::uint8_t> frame, std::uint8_t* out, std::size_t bytes)
{
    const std::size_t decoded = ZSTD_decompressDCtx(context, out, bytes, frame.data(), frame.size());
    return ZSTD_isError(decoded) == 0 && decoded == bytes;
}

// The buffers a thread keeps for its reads of compressed parts.
enum class ThreadBuffer : std::uint8_t
{
    Frame,       // A part's frame as stored.
    DecodedPart, // A part that a range reads in part, decoded.
};

// The thread's buffer `use`, at least `bytes` long. Each buffer keeps the size of its largest use on the thread, which
// Open bounds by ContentArchiveFormat::kPartBytes, so a thread that reads compressed parts keeps up to two parts.
std::uint8_t* ThreadBufferOf(ThreadBuffer use, std::size_t bytes)
{
    thread_local std::array<std::vector<std::uint8_t>, 2> buffers;
    std::vector<std::uint8_t>& buffer = buffers[static_cast<std::size_t>(use)];
    if (buffer.size() < bytes)
        buffer.resize(bytes);
    return buffer.data();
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
    if (fileBytes < static_cast<int64>(sizeof(headerBytes)) ||
        !ReadAllAt(reader, 0, headerBytes, sizeof(headerBytes)))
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
    if (!ReadAllAt(reader, indexOffset, indexImage.data(), indexBytes))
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
        if (storage != ContentArchiveFormat::kStoredAsIs && storage != ContentArchiveFormat::kStoredAsZstdFrame)
        {
            error = Refusal(file, "stores a part in a way this engine cannot read (storage " +
                                      std::to_string(storage) + ")");
            return std::nullopt;
        }
        // A compressed part's frame is checked at its read.
        if (storage == ContentArchiveFormat::kStoredAsIs && part.DecodedBytes != part.StoredBytes)
        {
            error = Refusal(file, "is corrupt (a part stored as is has a decoded size of " +
                                      std::to_string(part.DecodedBytes) + " bytes, not its stored " +
                                      std::to_string(part.StoredBytes) + ")");
            return std::nullopt;
        }
        // The two bounds keep a compressed part's frame and its decode at one part each; a part stored as is reads in
        // place and has no bound. The writer keeps a frame only for a part it makes smaller, so a compressed part
        // decodes to at least one byte, and a frame that decodes to none (one skippable frame) is refused.
        const bool decodesToNone = part.DecodedBytes == 0;
        const bool decodedOver = part.DecodedBytes > ContentArchiveFormat::kPartBytes;
        if (storage == ContentArchiveFormat::kStoredAsZstdFrame &&
            (decodesToNone || decodedOver || part.StoredBytes > ContentArchiveFormat::kPartBytes))
        {
            const std::string partSize =
                " bytes, more than the part size of " + std::to_string(ContentArchiveFormat::kPartBytes);
            const std::string why = decodesToNone ? std::string("decodes to 0 bytes")
                                    : decodedOver ? "decodes to " + std::to_string(part.DecodedBytes) + partSize
                                                  : "is stored in " + std::to_string(part.StoredBytes) + partSize;
            error = Refusal(file, "is corrupt (a compressed part " + why + ")");
            return std::nullopt;
        }
        part.Storage = storage;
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
        // Open bounds a compressed part by kPartBytes; a part stored as is has no bound.
        entry.FullParts = true;
        for (std::size_t i = 0; i < entry.Parts.size(); ++i)
        {
            const std::uint64_t partBytes = archive.m_Parts[entry.Parts[i]].DecodedBytes;
            if (i + 1 < entry.Parts.size() ? partBytes != ContentArchiveFormat::kPartBytes
                                           : partBytes > ContentArchiveFormat::kPartBytes)
                entry.FullParts = false;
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
    archive.m_Facts = reader.Facts().value_or(FileFacts{});
    archive.m_Reader = std::move(reader);
    return archive;
}

std::optional<std::uint32_t> ContentArchive::IndexOf(std::string_view path) const
{
    const Entry* entry = Find(path);
    if (entry == nullptr)
        return std::nullopt;
    return static_cast<std::uint32_t>(entry - m_Entries.data());
}

bool ContentArchive::CheckRange(std::uint32_t index, std::uint64_t offset, std::uint64_t bytes, const Entry*& entry,
                                std::size_t& size, std::string& error) const
{
    if (index >= m_Entries.size())
    {
        error = "the content archive '" + PathToUtf8(m_File) + "' has no file at index place " + std::to_string(index);
        return false;
    }
    entry = &m_Entries[index];
    if (bytes == FileRead::kToEnd && offset <= entry->Bytes)
        bytes = entry->Bytes - offset;
    if (offset > entry->Bytes || bytes > entry->Bytes - offset)
    {
        error = "the content archive '" + PathToUtf8(m_File) + "' has no " + std::to_string(bytes) +
                " bytes from byte " + std::to_string(offset) + " of the file '" + entry->Path + "'";
        return false;
    }
    if (bytes > ContentArchiveFormat::kMaxReadBytes)
    {
        error = PastTheReadLimit(m_File, entry->Path, offset, bytes);
        return false;
    }
    if (!ToSize(bytes, size))
    {
        error = Refusal(m_File, "holds the file '" + entry->Path + "', too large for this platform's memory");
        return false;
    }
    return true;
}

bool ContentArchive::ReadParts(const Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out,
                               std::string& error) const
{
    // A part the range does not meet is skipped by its decoded size, and each part it meets gives its slice. A file
    // of full parts skips the parts before the range at once. A range of no bytes reads no part.
    std::size_t first = 0;
    std::uint64_t partStart = 0; // The file's byte where the part starts.
    if (entry.FullParts && !out.empty())
    {
        first = static_cast<std::size_t>(offset / ContentArchiveFormat::kPartBytes);
        partStart = first * ContentArchiveFormat::kPartBytes;
    }
    std::size_t written = 0;
    for (std::size_t i = first; i < entry.Parts.size() && written < out.size(); ++i)
    {
        const Part& part = m_Parts[entry.Parts[i]];
        const std::uint64_t at = offset + written; // The file's next byte to read.
        const std::uint64_t partEnd = partStart + part.DecodedBytes;
        if (partEnd > at)
        {
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(partEnd - at, out.size() - written));
            if (!ReadPart(part, entry, at - partStart, take, out.data() + written, error))
                return false;
            written += take;
        }
        partStart = partEnd;
    }
    return true;
}

bool ContentArchive::ReadRangeInto(std::uint32_t index, std::uint64_t offset, std::span<std::uint8_t> out,
                                   std::string& error) const
{
    const Entry* entry = nullptr;
    std::size_t size = 0;
    return CheckRange(index, offset, out.size(), entry, size, error) && ReadParts(*entry, offset, out, error);
}

bool ContentArchive::ReadRange(std::uint32_t index, std::uint64_t offset, std::uint64_t bytes, ByteBuffer& out,
                               std::string& error) const
{
    const Entry* entry = nullptr;
    std::size_t size = 0;
    if (!CheckRange(index, offset, bytes, entry, size, error))
        return false;
    ByteBuffer read(size);
    if (!ReadParts(*entry, offset, {read.Data(), size}, error))
        return false;
    out = std::move(read);
    return true;
}

bool ContentArchive::ReadRange(std::uint32_t index, std::uint64_t offset, std::uint64_t bytes, ByteBuffer& out,
                               FileFacts& facts, std::string& error) const
{
    if (!ReadRange(index, offset, bytes, out, error))
        return false;
    // The file's place in the index: files of equal bytes share one part, so a part's offset names no one file.
    facts = FileFacts{static_cast<std::int64_t>(m_Entries[index].Bytes), m_Facts.WriteTime,
                      m_Facts.Id + "@" + std::to_string(index)};
    return true;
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
    if (entry->Bytes > ContentArchiveFormat::kMaxReadBytes)
    {
        error = PastTheReadLimit(m_File, entry->Path, 0, entry->Bytes);
        return false;
    }
    std::size_t bytes = 0;
    if (!ToSize(entry->Bytes, bytes))
    {
        error = Refusal(m_File, "holds the file '" + entry->Path + "', too large for this platform's memory");
        return false;
    }
    out.resize(bytes);

    std::size_t written = 0;
    for (const std::uint32_t number : entry->Parts)
    {
        const Part& part = m_Parts[number];
        if (part.DecodedBytes > out.size() - written)
        {
            error = Refusal(m_File, "cannot be read at the file '" + entry->Path + "'");
            return false;
        }
        const auto partBytes = static_cast<std::size_t>(part.DecodedBytes);
        if (!ReadPart(part, *entry, 0, partBytes, out.data() + written, error))
            return false;
        written += partBytes;
    }
    return true;
}

bool ContentArchive::ReadPart(const Part& part, const Entry& entry, std::uint64_t from, std::size_t bytes,
                              std::uint8_t* out, std::string& error) const
{
    if (part.Storage == ContentArchiveFormat::kStoredAsIs)
    {
        // A part stored as is holds the file's bytes, so a slice reads in place.
        if (bytes != 0 && !ReadAllAt(m_Reader, part.Offset + from, out, bytes))
        {
            error = Refusal(m_File, "cannot be read at the file '" + entry.Path + "'");
            return false;
        }
        return true;
    }
    // Open bounds a compressed part's StoredBytes and DecodedBytes by kPartBytes, so both fit size_t on every platform.
    const auto frameBytes = static_cast<std::size_t>(part.StoredBytes);
    const std::span<std::uint8_t> frame(ThreadBufferOf(ThreadBuffer::Frame, frameBytes), frameBytes);
    if (!ReadAllAt(m_Reader, part.Offset, frame.data(), frameBytes))
    {
        error = Refusal(m_File, "cannot be read at the file '" + entry.Path + "'");
        return false;
    }
    // The format's compressed part is a frame of the current zstd format with its content checksum, so damage fails
    // the decode. Any other frame is refused, also when its bytes would decode.
    if (!IsZstdFrameWithChecksum(frame))
    {
        error = Refusal(m_File, "is corrupt (a compressed part of the file '" + entry.Path +
                                    "' is not a zstd frame or has no content checksum)");
        return false;
    }
    // The decode takes several frames end to end and the check above reads the first frame only, so a part that holds
    // more than its one frame is refused.
    if (!IsOneFrame(frame))
    {
        error = Refusal(m_File, "is corrupt (a compressed part of the file '" + entry.Path +
                                    "' is not one zstd frame)");
        return false;
    }
    // A part that the read takes whole decodes straight into `out`; else into the thread's buffer, and its slice is
    // copied.
    const auto decodedBytes = static_cast<std::size_t>(part.DecodedBytes);
    const bool whole = from == 0 && bytes == decodedBytes;
    std::uint8_t* decoded = whole ? out : ThreadBufferOf(ThreadBuffer::DecodedPart, decodedBytes);
    ZSTD_DCtx* context = ThreadDecodeContextOf();
    if (context == nullptr)
    {
        error = "the content archive '" + PathToUtf8(m_File) + "' cannot read the file '" + entry.Path +
                "': zstd could not make a decode context; read the file again";
        return false;
    }
    if (!DecodeFrame(context, frame, decoded, decodedBytes))
    {
        error = Refusal(m_File, "is corrupt (a compressed part of the file '" + entry.Path +
                                    "' does not decode to its " + std::to_string(part.DecodedBytes) + " bytes)");
        return false;
    }
    if (!whole)
        std::memcpy(out, decoded + static_cast<std::size_t>(from), bytes);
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

std::vector<std::string> ContentArchive::PathsUnder(std::string_view folder) const
{
    const std::span<const Entry> run = EntriesUnder(folder);
    std::vector<std::string> paths;
    paths.reserve(run.size());
    for (const Entry& entry : run)
        paths.push_back(entry.Path);
    return paths;
}

bool ContentArchive::HasPathsUnder(std::string_view folder) const
{
    return !EntriesUnder(folder).empty();
}

ContentArchive::Children ContentArchive::ChildrenOf(std::string_view folder) const
{
    Children children;
    const std::span<const Entry> run = EntriesUnder(folder, children.EntriesRead);
    const std::size_t prefix = folder.empty() ? 0 : folder.size() + 1;
    auto entry = run.begin();
    while (entry != run.end())
    {
        ++children.EntriesRead;
        const std::size_t slash = entry->Key.find('/', prefix);
        if (slash == std::string::npos)
        {
            children.Files.push_back(entry->Path.substr(prefix));
            ++entry;
            continue;
        }
        children.Folders.push_back(entry->Path.substr(prefix, slash - prefix));
        // The keys that start with this key's text up to its '/' after the name are one run: the folder's paths.
        const std::string_view head = std::string_view(entry->Key).substr(0, slash + 1);
        entry = std::ranges::partition_point(std::ranges::subrange(entry + 1, run.end()), [&](const Entry& next) {
            ++children.EntriesRead;
            return next.Key.starts_with(head);
        });
    }
    return children;
}

std::span<const ContentArchive::Entry> ContentArchive::EntriesUnder(std::string_view folder) const
{
    std::size_t entriesRead = 0;
    return EntriesUnder(folder, entriesRead);
}

std::span<const ContentArchive::Entry> ContentArchive::EntriesUnder(std::string_view folder,
                                                                    std::size_t& entriesRead) const
{
    if (folder.empty())
        return m_Entries;
    // A key is under the folder when it starts with the folder and '/', letter case ignored. Sorted, the keys make
    // three runs: before that text (a neighbor such as "folder.bak/"), under the folder, and after it ("folder0/").
    // Each key is compared with the folder and the '/' in place, so that a probe builds no text.
    const std::size_t size = folder.size();
    const auto first = std::ranges::partition_point(m_Entries, [folder, size, &entriesRead](const Entry& entry) {
        ++entriesRead;
        const std::string_view head = std::string_view(entry.Key).substr(0, size);
        if (!EqualsIgnoreCase(head, folder))
            return LessIgnoreCase(head, folder);
        return entry.Key.size() == size || static_cast<unsigned char>(entry.Key[size]) < '/';
    });
    const std::ranges::subrange rest(first, m_Entries.end());
    const auto last = std::ranges::partition_point(rest, [folder, size, &entriesRead](const Entry& entry) {
        ++entriesRead;
        return entry.Key.size() > size && entry.Key[size] == '/' && StartsWithIgnoreCase(entry.Key, folder);
    });
    return {first, last};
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
    std::optional<ContentArchive> archive = Open(file, error);
    const bool unpacked = archive && archive->UnpackTo(root, error);
    const std::size_t fileCount = archive ? archive->m_Entries.size() : 0;
    // The archive holds the file open: close it first, so the remove frees the file's storage at once.
    archive.reset();
    std::error_code ignored;
    std::filesystem::remove(systemFile, ignored);
    if (!unpacked)
        return std::nullopt;
    return fileCount;
}

bool ContentArchive::ReadInBlocks(std::uint32_t index,
                                  FunctionRef<bool(std::span<const std::uint8_t>, std::string&)> take,
                                  std::string& error) const
{
    if (index >= m_Entries.size())
    {
        error = "the content archive '" + PathToUtf8(m_File) + "' has no file at index place " + std::to_string(index);
        return false;
    }
    const Entry& entry = m_Entries[index];
    // A compressed part is at most one block and decodes straight into it; a part stored as is may be longer.
    std::vector<std::uint8_t> block(
        static_cast<std::size_t>(std::min<std::uint64_t>(entry.Bytes, ContentArchiveFormat::kPartBytes)));
    for (const std::uint32_t number : entry.Parts)
    {
        const Part& part = m_Parts[number];
        for (std::uint64_t from = 0; from < part.DecodedBytes;)
        {
            const auto bytes =
                static_cast<std::size_t>(std::min<std::uint64_t>(part.DecodedBytes - from, block.size()));
            if (!ReadPart(part, entry, from, bytes, block.data(), error) || !take({block.data(), bytes}, error))
                return false;
            from += bytes;
        }
    }
    return true;
}

bool ContentArchive::UnpackTo(const std::filesystem::path& root, std::string& error) const
{
    for (std::uint32_t index = 0; index < m_Entries.size(); ++index)
    {
        const Entry& entry = m_Entries[index];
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
            // The file is written block by block, so a file of any size unpacks.
            errno = 0;
            std::ofstream out(systemDestination, std::ios::binary | std::ios::trunc);
            const auto write = [&out](std::span<const std::uint8_t> block, std::string&)
            {
                out.write(reinterpret_cast<const char*>(block.data()), static_cast<std::streamsize>(block.size()));
                return static_cast<bool>(out);
            };
            std::string readError;
            const bool opened = static_cast<bool>(out);
            const bool read = opened && ReadInBlocks(index, write, readError);
            out.close();
            if (readError.empty() && (!read || !out))
                reason = StreamFailureReason("the write failed");
            // A file that fails after its open goes, so the unpack leaves no short file; the files before it stay.
            if (opened && (!readError.empty() || !reason.empty()))
            {
                std::error_code removeFailure;
                std::filesystem::remove(systemDestination, removeFailure);
            }
            if (!readError.empty())
            {
                error = std::move(readError);
                return false;
            }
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
