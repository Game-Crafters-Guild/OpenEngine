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
#include <span>
#include <system_error>
#include <utility>

namespace GameEngine::FileSystem
{
namespace
{

using Bytes = std::vector<std::uint8_t>;

// The most bytes one read, hash, compare or copy step takes: the writer's memory per part.
constexpr std::size_t kBlockBytes = std::size_t{1} << 20;

// One part of an added file: bytes the writer holds, or a run of a source file.
struct PartSource
{
    const Bytes* Held = nullptr;
    const std::filesystem::path* Source = nullptr;
    std::uint64_t Offset = 0;
    std::uint64_t Size = 0;
};

// Gives the bytes of one part in order, in blocks of at most kBlockBytes. A block of a source
// file is read into `buffer`; a block of held bytes points into them.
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
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(kBlockBytes, m_Part.Size - m_Done));
        if (m_Part.Held)
        {
            block = std::span<const std::uint8_t>(*m_Part.Held).subspan(static_cast<std::size_t>(m_Done), size);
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
// bytes are equal too, so two parts with one hash never share a stored copy.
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
            if (SameBytes(m_Parts[candidate], part, m_Buffer, m_OtherBuffer))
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
    Bytes m_Buffer = Bytes(kBlockBytes);
    Bytes m_OtherBuffer = Bytes(kBlockBytes);
};

std::string UnreadableSource(const std::string& path, const PartSource& part)
{
    return "the file '" + path + "' takes " + std::to_string(part.Size) + " bytes at offset " +
           std::to_string(part.Offset) + " of '" + PathToUtf8(*part.Source) +
           "', which is missing or ends before them; write that file again";
}

// Copies every part to `out` in blocks. False, with `reason` set, when a source file changed or went.
bool CopyParts(PartTable& parts, std::ofstream& out, std::string& reason)
{
    std::span<const std::uint8_t> block;
    for (const PartSource& part : parts.Parts())
    {
        PartReader reader(part, parts.Buffer());
        while (!reader.AtEnd())
        {
            if (!reader.Next(block))
            {
                reason = "the source file '" + PathToUtf8(*part.Source) +
                         "' changed or went while the archive was written; write the archive again";
                return false;
            }
            out.write(reinterpret_cast<const char*>(block.data()), static_cast<std::streamsize>(block.size()));
        }
    }
    return true;
}

std::string Refusal(const std::filesystem::path& file, const std::string& reason)
{
    return "cannot write the content archive '" + PathToUtf8(file) + "': " + reason;
}

} // namespace

void ContentArchiveWriter::Add(std::string path, std::vector<std::vector<std::uint8_t>> parts)
{
    m_Files.push_back({std::move(path), std::move(parts), {}, {}});
}

void ContentArchiveWriter::AddFromSource(std::string path,
                                         std::filesystem::path source,
                                         std::vector<ByteRun> runs)
{
    m_Files.push_back({std::move(path), {}, std::move(source), std::move(runs)});
}

bool ContentArchiveWriter::AddFilesUnder(const std::filesystem::path& root,
                                         std::span<const std::string> paths,
                                         std::string& error)
{
    for (const std::string& path : paths)
    {
        if (!IsContainedRelativePath(path))
        {
            AddFromSource(path, {}, {});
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
        AddFromSource(path, source, {{0, bytes}});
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
    std::vector<PartSource> fileParts;
    for (const auto& [key, pending] : sorted)
    {
        fileParts.clear();
        for (const Bytes& held : pending->Held)
            fileParts.push_back({&held, nullptr, 0, held.size()});
        for (const ByteRun& run : pending->Runs)
            fileParts.push_back({nullptr, &pending->Source, run.Offset, run.Bytes});
        if (!std::in_range<std::uint32_t>(pending->Path.size()))
        {
            error = Refusal(file, "the path that starts '" + pending->Path.substr(0, 64) +
                                      "' is longer than 4 GiB; give the file a shorter path");
            return false;
        }
        if (fileParts.size() > ContentArchiveFormat::kMaxFileParts)
        {
            error = Refusal(file, "the file '" + pending->Path + "' has more than " +
                                      std::to_string(ContentArchiveFormat::kMaxFileParts) +
                                      " parts; split it into smaller files");
            return false;
        }
        std::uint64_t bytes = 0;
        for (const PartSource& part : fileParts)
        {
            if (part.Size > ContentArchiveFormat::kMaxFileBytes - bytes)
            {
                error = Refusal(file, "the file '" + pending->Path + "' holds more than " +
                                          std::to_string(ContentArchiveFormat::kMaxFileBytes) +
                                          " bytes; split it into smaller files");
                return false;
            }
            bytes += part.Size;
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

    Bytes index;
    LittleEndianWriter indexWriter(index);
    std::uint64_t end = ContentArchiveFormat::kHeaderBytes;
    for (const PartSource& part : parts.Parts())
    {
        indexWriter.Write<std::uint64_t>(end);
        end += part.Size;
        indexWriter.Write<std::uint64_t>(part.Size); // Stored bytes.
        indexWriter.Write<std::uint64_t>(part.Size); // Decoded bytes: equal when stored as is.
        indexWriter.Write<std::uint8_t>(ContentArchiveFormat::kStoredAsIs);
    }
    index.insert(index.end(), fileRecords.begin(), fileRecords.end());

    Bytes header(std::begin(ContentArchiveFormat::kMagic), std::end(ContentArchiveFormat::kMagic));
    LittleEndianWriter headerWriter(header);
    headerWriter.Write<std::uint32_t>(ContentArchiveFormat::kVersion);
    headerWriter.Write<std::uint32_t>(static_cast<std::uint32_t>(sorted.size()));
    headerWriter.Write<std::uint32_t>(static_cast<std::uint32_t>(parts.Parts().size()));
    headerWriter.Write<std::uint64_t>(end);
    headerWriter.Write<std::uint64_t>(index.size());
    headerWriter.Write<std::uint64_t>(Hashing::Fnv1a64(index.data(), index.size()));
    header.resize(ContentArchiveFormat::kHeaderBytes, 0); // The archive and base identities: reserved, zero.

    const std::filesystem::path temp = MakeTemporarySiblingPath(file);
    std::filesystem::path extendedTemp;
    const std::filesystem::path& systemTemp = SystemPathOf(temp, extendedTemp);
    {
        // The stream gives no error code; the C runtime sets errno when the open or a write fails.
        errno = 0;
        std::ofstream out(systemTemp, std::ios::binary | std::ios::trunc);
        // A source that changed sets `reason`; a failed open or write leaves it empty and fails the stream.
        std::string reason;
        if (out.is_open())
        {
            out.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
            if (CopyParts(parts, out, reason))
                out.write(reinterpret_cast<const char*>(index.data()), static_cast<std::streamsize>(index.size()));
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
