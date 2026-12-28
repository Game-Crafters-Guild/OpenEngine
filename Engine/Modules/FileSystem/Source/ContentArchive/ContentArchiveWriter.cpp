#include "FileSystem/Content/ContentArchiveWriter.h"

#include "ContentArchiveFormat.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/LittleEndianWriter.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <memory>
#include <span>
#include <system_error>
#include <utility>

#include <zstd.h>

namespace GameEngine::FileSystem
{
static_assert(ContentArchiveWriter::kMaxWholeReadBytes == ContentArchiveFormat::kMaxReadBytes);

namespace
{

using Bytes = std::vector<std::uint8_t>;

// One part of an added file: a run of bytes the writer holds, or a run of a source file, and the file's wish that
// its parts are stored as is.
struct PartSource
{
    const Bytes* Held = nullptr;
    const std::filesystem::path* Source = nullptr;
    std::uint64_t Offset = 0;
    std::uint64_t Size = 0;
    bool StoreAsIs = false;
};

// Appends `given` to `parts` cut into parts of ContentArchiveFormat::kPartBytes, the last one shorter. A part of no
// bytes stays one part.
void AppendCut(const PartSource& given, std::vector<PartSource>& parts)
{
    std::uint64_t done = 0;
    do
    {
        const std::uint64_t size = std::min<std::uint64_t>(ContentArchiveFormat::kPartBytes, given.Size - done);
        parts.push_back({given.Held, given.Source, given.Offset + done, size, given.StoreAsIs});
        done += size;
    } while (done < given.Size);
}

// Gives the bytes of one part in order, in blocks of at most ContentArchiveFormat::kPartBytes: the writer's memory
// per part. A block of a source file is read into `buffer`; a block of held bytes points into them.
class PartReader
{
public:
    PartReader(const PartSource& part, Bytes& buffer) : m_Part(part), m_Buffer(buffer)
    {
        if (part.Source && m_File.Open(*part.Source) && !m_File.SeekTo(part.Offset))
            m_File.Close();
    }

    bool AtEnd() const { return m_Done == m_Part.Size; }

    // False when the part comes from a source file that did not open or seek.
    bool Readable() const { return m_Part.Held || m_File.IsOpen(); }

    // The next block. False when the source file is missing or ends before the part does.
    bool Next(std::span<const std::uint8_t>& block)
    {
        const auto size = static_cast<std::size_t>(
            std::min<std::uint64_t>(ContentArchiveFormat::kPartBytes, m_Part.Size - m_Done));
        if (m_Part.Held)
        {
            block = std::span<const std::uint8_t>(*m_Part.Held)
                        .subspan(static_cast<std::size_t>(m_Part.Offset + m_Done), size);
        }
        else
        {
            if (m_File.Read(m_Buffer.data(), size) != static_cast<int64>(size))
                return false;
            block = std::span<const std::uint8_t>(m_Buffer.data(), size);
        }
        m_Done += size;
        return true;
    }

private:
    const PartSource& m_Part;
    Bytes& m_Buffer;
    SharedFileReader m_File;
    std::uint64_t m_Done = 0;
};

bool HashPart(const PartSource& part, Bytes& buffer, std::uint64_t& hash)
{
    PartReader reader(part, buffer);
    hash = Hashing::kFnv1a64OffsetBasis;
    std::span<const std::uint8_t> block;
    while (!reader.AtEnd())
    {
        if (!reader.Next(block))
            return false;
        hash = Hashing::Fnv1a64(block.data(), block.size(), hash);
    }
    return reader.Readable();
}

// True when both parts give the same bytes. A part that cannot be read counts as different; the
// copy pass then refuses it.
bool SameBytes(const PartSource& a, const PartSource& b, Bytes& bufferA, Bytes& bufferB)
{
    if (a.Size != b.Size)
        return false;
    PartReader readerA(a, bufferA);
    PartReader readerB(b, bufferB);
    std::span<const std::uint8_t> blockA;
    std::span<const std::uint8_t> blockB;
    while (!readerA.AtEnd())
    {
        if (!readerA.Next(blockA) || !readerB.Next(blockB) || !std::ranges::equal(blockA, blockB))
            return false;
    }
    return true;
}

// Gives each distinct part one number, in first-use order. A hash match counts only when the
// bytes and the storage wish are equal too, so two parts with one hash never share a stored copy, and a part added
// to be stored as is never shares the copy of a part the writer may store another way.
class PartTable
{
public:
    // False when the part's bytes cannot be read.
    bool Number(const PartSource& part, std::uint32_t& number)
    {
        std::uint64_t hash = 0;
        if (!HashPart(part, m_Buffer, hash))
            return false;
        std::vector<std::uint32_t>& sameHash = m_ByHash.GetOrInsert(hash);
        for (const std::uint32_t candidate : sameHash)
        {
            if (m_Parts[candidate].StoreAsIs == part.StoreAsIs &&
                SameBytes(m_Parts[candidate], part, m_Buffer, m_OtherBuffer))
            {
                number = candidate;
                return true;
            }
        }
        number = static_cast<std::uint32_t>(m_Parts.size());
        m_Parts.push_back(part);
        sameHash.push_back(number);
        return true;
    }

    const std::vector<PartSource>& Parts() const { return m_Parts; }
    Bytes& Buffer() { return m_Buffer; }

private:
    std::vector<PartSource> m_Parts;
    FlatMap<std::uint64_t, std::vector<std::uint32_t>> m_ByHash;
    Bytes m_Buffer = Bytes(ContentArchiveFormat::kPartBytes);
    Bytes m_OtherBuffer = Bytes(ContentArchiveFormat::kPartBytes);
};

std::string UnreadableSource(const std::string& path, const PartSource& part)
{
    return "the file '" + path + "' takes " + std::to_string(part.Size) + " bytes at offset " +
           std::to_string(part.Offset) + " of '" + PathToUtf8(*part.Source) +
           "', which is missing or ends before them; write that file again";
}

using CompressionContext = std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)>;

// The zstd library's default level, the level of its command line.
constexpr int kCompressionLevel = ZSTD_CLEVEL_DEFAULT;

// A compression context at kCompressionLevel that ends each frame with its content checksum, which the reader requires.
// Null when the library cannot make or set it. No worker threads: one build of the library gives one frame for a part.
CompressionContext MakeCompressionContext()
{
    CompressionContext context(ZSTD_createCCtx(), &ZSTD_freeCCtx);
    if (context && (ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_compressionLevel, kCompressionLevel)) ||
                    ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_checksumFlag, 1))))
        context.reset();
    return context;
}

// Writes each part after the header, and its record (offset, stored and decoded bytes, storage) to `records`. A
// part is one zstd frame when its file is not stored as is and FrameIsKept holds, else as is; `end` is then the
// offset after the last part. False, with `reason` set, when a source file changed or went, or when zstd fails.
bool CopyParts(PartTable& parts, std::ofstream& out, LittleEndianWriter& records, std::uint64_t& end,
               std::string& reason)
{
    // One context and one frame buffer for the whole write.
    const CompressionContext context = MakeCompressionContext();
    if (!context)
    {
        reason = "zstd could not make a compression context; write the archive again";
        return false;
    }
    Bytes frame(ZSTD_compressBound(ContentArchiveFormat::kPartBytes));
    end = ContentArchiveFormat::kHeaderBytes;
    for (const PartSource& part : parts.Parts())
    {
        // A part holds at most kPartBytes (AppendCut), so the reader gives the whole part in one block.
        PartReader reader(part, parts.Buffer());
        std::span<const std::uint8_t> bytes;
        if (!reader.AtEnd() && !reader.Next(bytes))
        {
            reason = "the source file '" + PathToUtf8(*part.Source) +
                     "' changed or went while the archive was written; write the archive again";
            return false;
        }
        std::span<const std::uint8_t> stored = bytes;
        std::uint8_t storage = ContentArchiveFormat::kStoredAsIs;
        if (!part.StoreAsIs)
        {
            const std::size_t frameBytes =
                ZSTD_compress2(context.get(), frame.data(), frame.size(), bytes.data(), bytes.size());
            if (ZSTD_isError(frameBytes))
            {
                reason = std::string("zstd could not compress a part (") + ZSTD_getErrorName(frameBytes) +
                         "); write the archive again";
                return false;
            }
            if (ContentArchiveFormat::FrameIsKept(bytes.size(), frameBytes))
            {
                stored = std::span<const std::uint8_t>(frame.data(), frameBytes);
                storage = ContentArchiveFormat::kStoredAsZstdFrame;
            }
        }
        out.write(reinterpret_cast<const char*>(stored.data()), static_cast<std::streamsize>(stored.size()));
        records.Write<std::uint64_t>(end);
        records.Write<std::uint64_t>(stored.size()); // Stored bytes.
        records.Write<std::uint64_t>(part.Size);     // Decoded bytes.
        records.Write<std::uint8_t>(storage);
        end += stored.size();
    }
    return true;
}

// The header of an archive of `fileCount` files and `partCount` parts whose index `index` starts at `indexOffset`.
// Write checked that both counts fit 32 bits.
Bytes Header(std::size_t fileCount, std::size_t partCount, std::uint64_t indexOffset, const Bytes& index)
{
    Bytes header(std::begin(ContentArchiveFormat::kMagic), std::end(ContentArchiveFormat::kMagic));
    LittleEndianWriter writer(header);
    writer.Write<std::uint32_t>(ContentArchiveFormat::kVersion);
    writer.Write<std::uint32_t>(static_cast<std::uint32_t>(fileCount));
    writer.Write<std::uint32_t>(static_cast<std::uint32_t>(partCount));
    writer.Write<std::uint64_t>(indexOffset);
    writer.Write<std::uint64_t>(index.size());
    writer.Write<std::uint64_t>(Hashing::Fnv1a64(index.data(), index.size()));
    header.resize(ContentArchiveFormat::kHeaderBytes, 0); // The archive and base identities: reserved, zero.
    return header;
}

std::string Refusal(const std::filesystem::path& file, const std::string& reason)
{
    return "cannot write the content archive '" + PathToUtf8(file) + "': " + reason;
}

} // namespace

void ContentArchiveWriter::Add(std::string path, std::vector<std::vector<std::uint8_t>> parts)
{
    m_Files.push_back({std::move(path), std::move(parts), {}, {}, AddStorage::WriterDecides});
}

void ContentArchiveWriter::AddFromSource(std::string path,
                                         std::filesystem::path source,
                                         std::vector<ByteRun> runs,
                                         AddStorage storage)
{
    m_Files.push_back({std::move(path), {}, std::move(source), std::move(runs), storage});
}

bool ContentArchiveWriter::AddFilesUnder(const std::filesystem::path& root,
                                         std::span<const std::string> paths,
                                         std::string& error,
                                         AddStorage storage)
{
    for (const std::string& path : paths)
    {
        if (!IsContainedRelativePath(path))
        {
            AddFromSource(path, {}, {}, storage);
            continue;
        }
        const std::filesystem::path source = root / PathFromUtf8(path);
        std::error_code failure;
        std::filesystem::path extendedSource;
        const std::uint64_t bytes = std::filesystem::file_size(SystemPathOf(source, extendedSource), failure);
        if (failure)
        {
            error = "cannot add '" + PathToUtf8(source) + "' to the content archive: " + SystemReason(failure) +
                    "; list only files that exist under '" + PathToUtf8(root) + "'";
            return false;
        }
        AddFromSource(path, source, {{0, bytes}}, storage);
    }
    return true;
}

bool ContentArchiveWriter::Write(const std::filesystem::path& file, std::string& error) const
{
    std::vector<std::pair<std::string, const PendingFile*>> sorted;
    sorted.reserve(m_Files.size());
    for (const PendingFile& pending : m_Files)
    {
        if (!IsContainedRelativePath(pending.Path))
        {
            error = Refusal(file, "the path '" + pending.Path +
                                      "' is not a relative path inside the archive, or a part of it is a Windows "
                                      "device name (such as CON or nul.txt) or ends in a dot or a space; rename it");
            return false;
        }
        sorted.emplace_back(ToLowerAscii(pending.Path), &pending);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const auto clash = std::adjacent_find(sorted.begin(), sorted.end(),
                                          [](const auto& a, const auto& b) { return a.first == b.first; });
    if (clash != sorted.end())
    {
        error = Refusal(file, "the paths '" + clash->second->Path + "' and '" + (clash + 1)->second->Path +
                                  "' differ only in letter case; rename one of them");
        return false;
    }

    PartTable parts;
    Bytes fileRecords;
    LittleEndianWriter records(fileRecords);
    std::vector<PartSource> givenParts;
    std::vector<PartSource> fileParts;
    for (const auto& [key, pending] : sorted)
    {
        givenParts.clear();
        const bool storeAsIs = pending->Storage == AddStorage::AsIs;
        for (const Bytes& held : pending->Held)
            givenParts.push_back({&held, nullptr, 0, held.size(), storeAsIs});
        for (const ByteRun& run : pending->Runs)
            givenParts.push_back({nullptr, &pending->Source, run.Offset, run.Bytes, storeAsIs});
        if (!std::in_range<std::uint32_t>(pending->Path.size()))
        {
            error = Refusal(file, "the path that starts '" + pending->Path.substr(0, 64) +
                                      "' is longer than 4 GiB; give the file a shorter path");
            return false;
        }
        // The byte limit comes before the cut, so the cut adds at most kMaxFileBytes / kPartBytes parts. A file the
        // writer may compress is read whole, so it is bound by the most bytes one read gives.
        const std::uint64_t maxBytes =
            storeAsIs ? ContentArchiveFormat::kMaxFileBytes : ContentArchiveFormat::kMaxReadBytes;
        const std::string fix = storeAsIs ? "split it into smaller files"
                                          : "split it into smaller files, or add it stored as is when the game reads "
                                            "it by ranges";
        std::uint64_t bytes = 0;
        for (const PartSource& part : givenParts)
        {
            if (part.Size > maxBytes - bytes)
            {
                error = Refusal(file, "the file '" + pending->Path + "' holds more than " +
                                          std::to_string(maxBytes) + " bytes; " + fix);
                return false;
            }
            bytes += part.Size;
        }
        fileParts.clear();
        for (const PartSource& part : givenParts)
            AppendCut(part, fileParts);
        if (fileParts.size() > ContentArchiveFormat::kMaxFileParts)
        {
            error = Refusal(file, "the file '" + pending->Path + "' has more than " +
                                      std::to_string(ContentArchiveFormat::kMaxFileParts) +
                                      " parts; split it into smaller files");
            return false;
        }
        records.Write<std::uint32_t>(static_cast<std::uint32_t>(pending->Path.size()));
        fileRecords.insert(fileRecords.end(), pending->Path.begin(), pending->Path.end());
        records.Write<std::uint32_t>(0); // Flags: reserved, zero.
        records.Write<std::uint64_t>(bytes);
        records.Write<std::uint32_t>(static_cast<std::uint32_t>(fileParts.size()));
        for (const PartSource& part : fileParts)
        {
            std::uint32_t number = 0;
            if (!parts.Number(part, number))
            {
                error = Refusal(file, UnreadableSource(pending->Path, part));
                return false;
            }
            records.Write<std::uint32_t>(number);
        }
    }
    if (!std::in_range<std::uint32_t>(sorted.size()) || !std::in_range<std::uint32_t>(parts.Parts().size()))
    {
        error = Refusal(file, "it holds more than 4,294,967,295 files or parts; split it into several archives");
        return false;
    }
    if (std::uint64_t{parts.Parts().size()} * ContentArchiveFormat::kPartRecordBytes + fileRecords.size() >
        ContentArchiveFormat::kMaxIndexBytes)
    {
        error = Refusal(file, "its index would hold more than the " +
                                  std::to_string(ContentArchiveFormat::kMaxIndexBytes) +
                                  " bytes an index may hold; split it into several archives");
        return false;
    }

    const std::filesystem::path temp = MakeTemporarySiblingPath(file);
    std::filesystem::path extendedTemp;
    const std::filesystem::path& systemTemp = SystemPathOf(temp, extendedTemp);
    {
        // The stream gives no error code; the C runtime sets errno when the open or a write fails.
        errno = 0;
        std::ofstream out(systemTemp, std::ios::binary | std::ios::trunc);
        // A source that changed sets `reason`; a failed open or write leaves it empty and fails the stream.
        std::string reason;
        // An exception (such as a failed allocation of the frame buffer) removes the temporary file, as a failure does.
        try
        {
            if (out.is_open())
            {
                // A part's offset is known only when the parts before it are written, so the index follows the parts
                // and the header, which holds the index's offset, is written last over a zero placeholder.
                const Bytes placeholder(ContentArchiveFormat::kHeaderBytes, 0);
                out.write(reinterpret_cast<const char*>(placeholder.data()),
                          static_cast<std::streamsize>(placeholder.size()));
                Bytes index;
                LittleEndianWriter indexWriter(index);
                std::uint64_t indexOffset = 0;
                if (CopyParts(parts, out, indexWriter, indexOffset, reason))
                {
                    index.insert(index.end(), fileRecords.begin(), fileRecords.end());
                    out.write(reinterpret_cast<const char*>(index.data()),
                              static_cast<std::streamsize>(index.size()));
                    const Bytes header = Header(sorted.size(), parts.Parts().size(), indexOffset, index);
                    out.seekp(0);
                    out.write(reinterpret_cast<const char*>(header.data()),
                              static_cast<std::streamsize>(header.size()));
                }
            }
        }
        catch (...)
        {
            out.close();
            std::error_code ignored;
            std::filesystem::remove(systemTemp, ignored);
            throw;
        }
        if (!reason.empty() || !out.flush())
        {
            if (reason.empty())
                reason = ContentArchiveFormat::WriteFailure(temp, StreamFailureReason("the write failed"),
                                                            "the path of its temporary file", "write it again");
            out.close();
            std::error_code ignored;
            std::filesystem::remove(systemTemp, ignored);
            error = Refusal(file, reason);
            return false;
        }
    }
    if (!PublishFile(temp, file))
    {
        error = Refusal(file, "the finished file could not replace the target; close any program that holds it");
        return false;
    }
    return true;
}

} // namespace GameEngine::FileSystem
