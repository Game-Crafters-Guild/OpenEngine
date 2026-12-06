#include <gtest/gtest.h>

#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "../Source/ContentArchive/ContentArchiveFormat.h"
#include "FileSystem/FileSystem.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using Bytes = std::vector<std::uint8_t>;
using GameEngine::FileSystem::ContentArchive;
using GameEngine::FileSystem::ContentArchiveWriter;

std::filesystem::path MakeTempDir()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("ge_content_archive_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

Bytes Filled(std::size_t count, std::uint8_t seed)
{
    Bytes bytes(count);
    for (std::size_t i = 0; i < count; ++i)
        bytes[i] = static_cast<std::uint8_t>(seed + i * 7);
    return bytes;
}

Bytes Joined(const std::vector<Bytes>& parts)
{
    Bytes joined;
    for (const Bytes& part : parts)
        joined.insert(joined.end(), part.begin(), part.end());
    return joined;
}

Bytes ReadAll(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteAll(const std::filesystem::path& path, const Bytes& bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// Writes one file "a.bin" of `parts`. Each call holds its parts alone, so the 2 GiB cases do not overlap.
bool WriteOneFile(const std::filesystem::path& file, std::vector<Bytes> parts, std::string& error)
{
    ContentArchiveWriter writer;
    writer.Add("a.bin", std::move(parts));
    return writer.Write(file, error);
}

// Two programs that share their vertex stage and differ in their header and pixel stage.
struct TwoPrograms
{
    Bytes SharedStage = Filled(8192, 3);
    std::vector<Bytes> First = {Filled(64, 11), SharedStage, Filled(1000, 17)};
    std::vector<Bytes> Second = {Filled(64, 23), SharedStage, Filled(1000, 29)};
};

std::filesystem::path WriteTwoPrograms(const std::filesystem::path& root, const TwoPrograms& programs)
{
    ContentArchiveWriter writer;
    writer.Add(".Cache/Shaders/b/program.shaderpkg", programs.Second);
    writer.Add(".Cache/Shaders/a/program.shaderpkg", programs.First);
    const auto file = root / "Content.gepak";
    std::string error;
    EXPECT_TRUE(writer.Write(file, error)) << error;
    return file;
}

} // namespace

TEST(ContentArchive, AnArchiveRoundTripsEveryFile)
{
    const auto root = MakeTempDir();
    const std::vector<Bytes> texture = {Filled(5000, 1)};
    const std::vector<Bytes> material = {Filled(10, 2), Filled(20, 3)};
    ContentArchiveWriter writer;
    writer.Add("Tex/Rock.ktx2", texture);
    writer.Add("Assets/Materials/Rock.material", material);
    writer.Add("Assets/Empty.txt", {});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;

    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    EXPECT_EQ(archive->Paths(),
              (std::vector<std::string>{"Assets/Empty.txt", "Assets/Materials/Rock.material", "Tex/Rock.ktx2"}));
    Bytes read;
    ASSERT_TRUE(archive->ReadFile("Tex/Rock.ktx2", read, error)) << error;
    EXPECT_EQ(read, Joined(texture));
    ASSERT_TRUE(archive->ReadFile("assets/materials/ROCK.material", read, error)) << error;
    EXPECT_EQ(read, Joined(material));
    ASSERT_TRUE(archive->ReadFile("Assets/Empty.txt", read, error)) << error;
    EXPECT_TRUE(read.empty());
    EXPECT_FALSE(archive->Contains("Tex/Missing.ktx2"));
    EXPECT_FALSE(archive->ReadFile("Tex/Missing.ktx2", read, error));
    EXPECT_NE(error.find("Tex/Missing.ktx2"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

// A lookup in any letter case allocates nothing, and a read into a buffer that holds the file allocates nothing.
TEST(ContentArchive, ALookupAndAReadIntoAReservedBufferAllocateNothing)
{
    const auto root = MakeTempDir();
    const std::vector<Bytes> program = {Filled(64, 5), Filled(4096, 6)};
    const std::string path = ".Cache/Shaders/0123456789abcdef/Program-\xC3\xA9.shaderpkg";
    ContentArchiveWriter writer;
    writer.Add(".Cache/Shaders/0123456789abcdef/index.bin", {Filled(16, 4)});
    writer.Add(path, program);
    writer.Add(".Cache/Shaders/fedcba9876543210/program.shaderpkg", {Filled(32, 7)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const std::string otherCase = ".CACHE/shaders/0123456789ABCDEF/pROGRAM-\xC3\xA9.SHADERPKG";
    const Bytes expected = Joined(program);
    Bytes read;
    read.reserve(expected.size());
    EXPECT_EQ(archive->Paths().size(), 3u);
    bool found = false;
    bool readBack = false;
    std::uint64_t allocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        found = archive->Contains(otherCase) && !archive->Contains(".Cache/Shaders/0123456789abcdef/Program-e.shaderpkg");
        readBack = archive->ReadFile(otherCase, read, error);
        allocations = scope.Count();
    }
    EXPECT_TRUE(found);
    EXPECT_TRUE(readBack) << error;
    EXPECT_EQ(read, expected);
    std::filesystem::remove_all(root);
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(allocations, 0u);
}

TEST(ContentArchive, AStageSharedByTwoProgramsIsStoredOnce)
{
    const auto root = MakeTempDir();
    const TwoPrograms programs;
    const auto file = WriteTwoPrograms(root, programs);

    const std::size_t programBytes = Joined(programs.First).size() + Joined(programs.Second).size();
    EXPECT_LT(std::filesystem::file_size(file), programBytes - programs.SharedStage.size() / 2);
    std::string error;
    const auto archive = ContentArchive::Open(file, error);
    ASSERT_TRUE(archive.has_value()) << error;
    Bytes read;
    ASSERT_TRUE(archive->ReadFile(".Cache/Shaders/a/program.shaderpkg", read, error)) << error;
    EXPECT_EQ(read, Joined(programs.First));
    ASSERT_TRUE(archive->ReadFile(".Cache/Shaders/b/program.shaderpkg", read, error)) << error;
    EXPECT_EQ(read, Joined(programs.Second));
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, ATruncatedArchiveIsRefusedWithItsNameAndTheFix)
{
    const auto root = MakeTempDir();
    const auto file = WriteTwoPrograms(root, TwoPrograms{});
    std::string error;
    ASSERT_TRUE(ContentArchive::Open(file, error).has_value()) << error;

    Bytes image = ReadAll(file);
    image.resize(image.size() - 10);
    const auto truncated = root / "Truncated.gepak";
    WriteAll(truncated, image);
    EXPECT_FALSE(ContentArchive::Open(truncated, error).has_value());
    EXPECT_NE(error.find("Truncated.gepak"), std::string::npos) << error;
    EXPECT_NE(error.find("export the game again"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, ACorruptIndexIsRefusedWithItsNameAndTheFix)
{
    const auto root = MakeTempDir();
    const auto file = WriteTwoPrograms(root, TwoPrograms{});
    std::string error;
    ASSERT_TRUE(ContentArchive::Open(file, error).has_value()) << error;

    // Change one letter of a stored path: the index still parses, so only its hash can tell.
    Bytes image = ReadAll(file);
    const std::string path = ".Cache/Shaders/b/program.shaderpkg";
    const auto found = std::search(image.begin(), image.end(), path.begin(), path.end());
    ASSERT_NE(found, image.end());
    *(found + path.find("program")) = 'q';
    const auto corrupt = root / "Corrupt.gepak";
    WriteAll(corrupt, image);
    EXPECT_FALSE(ContentArchive::Open(corrupt, error).has_value());
    EXPECT_NE(error.find("Corrupt.gepak"), std::string::npos) << error;
    EXPECT_NE(error.find("export the game again"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, TwoPathsThatDifferOnlyInLetterCaseAreRefused)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("Tex/Rock.ktx2", {Filled(4, 1)});
    writer.Add("tex/rock.KTX2", {Filled(4, 2)});
    std::string error;
    EXPECT_FALSE(writer.Write(root / "Content.gepak", error));
    EXPECT_NE(error.find("tex/rock.KTX2"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(root / "Content.gepak"));
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, APathThatLeavesTheRootIsRefused)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("Assets/../../secret.txt", {Filled(4, 1)});
    std::string error;
    EXPECT_FALSE(writer.Write(root / "Content.gepak", error));
    EXPECT_NE(error.find("Assets/../../secret.txt"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

namespace
{

// Byte places in the format (ContentArchiveFormat.h), for tests that edit an archive image.
constexpr std::size_t kVersionAt = 8;
constexpr std::size_t kFileCountAt = 12;
constexpr std::size_t kPartCountAt = 16;
constexpr std::size_t kIndexOffsetAt = 20;
constexpr std::size_t kIndexHashAt = 36;
constexpr std::size_t kArchiveIdentityAt = 44;
constexpr std::size_t kBaseIdentityAt = 60;
constexpr std::size_t kIndexBytesAt = 28;
using GameEngine::FileSystem::ContentArchiveFormat::kHeaderBytes;
using GameEngine::FileSystem::ContentArchiveFormat::kIdentityBytes;
using GameEngine::FileSystem::ContentArchiveFormat::kMaxIndexBytes;
using GameEngine::FileSystem::ContentArchiveFormat::kPartRecordBytes;
static_assert(kBaseIdentityAt + kIdentityBytes == kHeaderBytes);
constexpr std::size_t kPartDecodedAt = 16; // Inside a part record.
constexpr std::size_t kPartStorageAt = 24; // Inside a part record.

std::uint64_t LittleEndianAt(const Bytes& image, std::size_t at, std::size_t bytes)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < bytes; ++i)
        value |= std::uint64_t{image[at + i]} << (8 * i);
    return value;
}

void PutLittleEndian(Bytes& image, std::size_t at, std::uint64_t value, std::size_t bytes)
{
    for (std::size_t i = 0; i < bytes; ++i)
        image[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
}

// Store the hash of the image's index in its header, so the hash check passes after an edit.
void Reseal(Bytes& image)
{
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    PutLittleEndian(image, kIndexHashAt, GameEngine::Hashing::Fnv1a64(image.data() + index, image.size() - index), 8);
}

std::string OpenError(const std::filesystem::path& file, const Bytes& image)
{
    WriteAll(file, image);
    std::string error;
    EXPECT_FALSE(ContentArchive::Open(file, error).has_value());
    EXPECT_NE(error.find(GameEngine::PathToUtf8(file.filename())), std::string::npos) << error;
    EXPECT_NE(error.find("export the game again"), std::string::npos) << error;
    return error;
}

void ExpectFile(const ContentArchive& archive, std::string_view path, const Bytes& expected)
{
    Bytes read;
    std::string error;
    ASSERT_TRUE(archive.ReadFile(path, read, error)) << error;
    EXPECT_EQ(read, expected) << path;
}

} // namespace

TEST(ContentArchive, EveryPartIsStoredAsIsAndAnUnknownStorageIsRefused)
{
    const auto root = MakeTempDir();
    Bytes image = ReadAll(WriteTwoPrograms(root, TwoPrograms{}));
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    const auto partCount = static_cast<std::size_t>(LittleEndianAt(image, kPartCountAt, 4));
    ASSERT_GE(partCount, 2u);
    for (std::size_t part = 0; part < partCount; ++part)
    {
        const std::size_t record = index + part * kPartRecordBytes;
        EXPECT_EQ(image[record + kPartStorageAt], 0) << part;
        EXPECT_EQ(LittleEndianAt(image, record + kPartDecodedAt, 8), LittleEndianAt(image, record + 8, 8)) << part;
    }

    Bytes storage = image;
    storage[index + kPartRecordBytes + kPartStorageAt] = 1;
    Reseal(storage);
    std::string error = OpenError(root / "Stored.gepak", storage);
    EXPECT_NE(error.find("storage 1"), std::string::npos) << error;

    // Stored as is, a part decodes to its stored bytes; a record that says otherwise is refused.
    Bytes decoded = image;
    const std::size_t second = index + kPartRecordBytes + kPartDecodedAt;
    PutLittleEndian(decoded, second, LittleEndianAt(image, second, 8) + 1, 8);
    Reseal(decoded);
    error = OpenError(root / "Decoded.gepak", decoded);
    EXPECT_NE(error.find("decoded size"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

namespace
{

// The archive of one file "a.bin" that names two parts, the first being part 0, edited to name part 0
// more times first, `names` parts in all, and to record `bytes` as its size. The file record is last.
Bytes NamingPartZero(const Bytes& image, std::uint32_t names, std::uint64_t bytes)
{
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    const auto parts = static_cast<std::size_t>(LittleEndianAt(image, kPartCountAt, 4));
    const std::size_t fileBytes = index + parts * kPartRecordBytes + 4 + 5 + 4;
    Bytes edited = image;
    edited.insert(edited.begin() + static_cast<std::ptrdiff_t>(fileBytes + 12), std::size_t{names - 2} * 4, 0);
    PutLittleEndian(edited, fileBytes, bytes, 8);
    PutLittleEndian(edited, fileBytes + 8, names, 4);
    PutLittleEndian(edited, kIndexBytesAt, edited.size() - index, 8);
    Reseal(edited);
    return edited;
}

} // namespace

// A file may name one part many times, so the sum of its parts must not size ReadFile past the
// format's limits. Open takes a file at each limit and refuses one more; none is read.
TEST(ContentArchive, AFileThatAsksForMoreThanTheFormatAllowsIsRefusedAtOpen)
{
    const auto root = MakeTempDir();
    constexpr std::uint64_t kMiB = 1 << 20;
    const Bytes part = Filled(kMiB, 3);
    const auto archive = root / "Content.gepak";
    std::string error;
    ASSERT_TRUE(WriteOneFile(archive, {part, part}, error)) << error;
    const Bytes image = ReadAll(archive);
    ASSERT_EQ(LittleEndianAt(image, kPartCountAt, 4), 1u);
    // The byte limit, 2^31 - 1, is 2047 MiB and one part one byte short of a MiB.
    ASSERT_TRUE(WriteOneFile(archive, {part, Filled(kMiB - 1, 5)}, error)) << error;
    const Bytes twoParts = ReadAll(archive);
    ASSERT_EQ(LittleEndianAt(twoParts, kPartCountAt, 4), 2u);
    ASSERT_TRUE(WriteOneFile(archive, {Bytes{1}, Bytes{1}}, error)) << error;
    const Bytes onePartOfOneByte = ReadAll(archive);

    const std::vector<Bytes> atTheLimits = {NamingPartZero(twoParts, 2048, 2048 * kMiB - 1),
                                            NamingPartZero(onePartOfOneByte, 65536, 65536)};
    for (const Bytes& edited : atTheLimits)
    {
        WriteAll(root / "Many.gepak", edited);
        EXPECT_TRUE(ContentArchive::Open(root / "Many.gepak", error).has_value()) << error;
    }

    const std::vector<std::pair<Bytes, std::string>> hostile = {
        // Its record says 2 MiB, its parts hold 4 MiB.
        {NamingPartZero(image, 4, 2 * kMiB), "hold 4194304 bytes, but its record says 2097152"},
        // 2048 MiB, one byte past the most a file may hold, and the record agrees.
        {NamingPartZero(image, 2048, 2048 * kMiB), "holds more than the 2147483647 bytes"},
        {NamingPartZero(onePartOfOneByte, 65537, 65537), "names 65537 parts, more than the 65536"},
    };
    for (const auto& [edited, reason] : hostile)
    {
        const std::string refusal = OpenError(root / "Many.gepak", edited);
        EXPECT_NE(refusal.find("'a.bin'"), std::string::npos) << refusal;
        EXPECT_NE(refusal.find(reason), std::string::npos) << refusal;
    }
    std::filesystem::remove_all(root);
}

// The writer takes a file at each of the format's limits and refuses one more, before any output.
TEST(ContentArchive, TheWriterTakesAFileAtTheFormatsLimitsAndRefusesOneMore)
{
    const auto root = MakeTempDir();
    constexpr std::size_t kMiB = 1 << 20;
    std::string error;
    EXPECT_TRUE(WriteOneFile(root / "Parts.gepak", std::vector<Bytes>(65536, Bytes{1}), error)) << error;
    EXPECT_FALSE(WriteOneFile(root / "MoreParts.gepak", std::vector<Bytes>(65537, Bytes{1}), error));
    EXPECT_NE(error.find("'a.bin' has more than 65536 parts"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(root / "MoreParts.gepak"));

    // 2^31 - 1 bytes: 2047 MiB and one part one byte short of a MiB.
    std::vector<Bytes> atTheLimit(2047, Filled(kMiB, 3));
    atTheLimit.push_back(Filled(kMiB - 1, 5));
    EXPECT_TRUE(WriteOneFile(root / "Bytes.gepak", std::move(atTheLimit), error)) << error;
    EXPECT_FALSE(WriteOneFile(root / "MoreBytes.gepak", std::vector<Bytes>(2048, Filled(kMiB, 3)), error));
    EXPECT_NE(error.find("'a.bin' holds more than 2147483647 bytes"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(root / "MoreBytes.gepak"));
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, AReservedFieldThatIsNotZeroIsRefused)
{
    const auto root = MakeTempDir();
    const Bytes image = ReadAll(WriteTwoPrograms(root, TwoPrograms{}));
    for (const std::size_t at : {kArchiveIdentityAt, kBaseIdentityAt + 15})
    {
        Bytes header = image;
        header[at] = 1;
        const std::string error = OpenError(root / "Identity.gepak", header);
        EXPECT_NE(error.find("identity"), std::string::npos) << error;
    }

    // The first file record: u32 path bytes, the path, then its u32 flags.
    Bytes flags = image;
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    const auto partCount = static_cast<std::size_t>(LittleEndianAt(image, kPartCountAt, 4));
    const std::size_t record = index + partCount * kPartRecordBytes;
    flags[record + 4 + LittleEndianAt(image, record, 4)] = 1;
    Reseal(flags);
    const std::string error = OpenError(root / "Flags.gepak", flags);
    EXPECT_NE(error.find("flags"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

// Updates keep old parts in place, so the reader must take parts in any order with gaps between them.
TEST(ContentArchive, PartsOutOfOrderWithGapsBetweenThemReadBack)
{
    const auto root = MakeTempDir();
    const Bytes first = Filled(100, 5);
    const Bytes second = Filled(300, 6);
    ContentArchiveWriter writer;
    writer.Add("a.bin", {first});
    writer.Add("b.bin", {second});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const Bytes written = ReadAll(root / "Content.gepak");
    const auto index = static_cast<std::size_t>(LittleEndianAt(written, kIndexOffsetAt, 8));
    ASSERT_EQ(index, kHeaderBytes + first.size() + second.size());

    // Header, a gap, the second part, a gap, the first part, then the index.
    Bytes image(written.begin(), written.begin() + kHeaderBytes);
    image.resize(image.size() + 7, 0xEE);
    const std::size_t secondAt = image.size();
    image.insert(image.end(), second.begin(), second.end());
    image.resize(image.size() + 5, 0xEE);
    const std::size_t firstAt = image.size();
    image.insert(image.end(), first.begin(), first.end());
    const std::size_t newIndex = image.size();
    image.insert(image.end(), written.begin() + static_cast<std::ptrdiff_t>(index), written.end());
    PutLittleEndian(image, kIndexOffsetAt, newIndex, 8);
    PutLittleEndian(image, newIndex, firstAt, 8);
    PutLittleEndian(image, newIndex + kPartRecordBytes, secondAt, 8);
    Reseal(image);
    WriteAll(root / "Moved.gepak", image);

    const auto archive = ContentArchive::Open(root / "Moved.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    ExpectFile(*archive, "a.bin", first);
    ExpectFile(*archive, "b.bin", second);
    std::filesystem::remove_all(root);
}

namespace
{

Bytes WithValue(const Bytes& image, std::size_t at, std::uint64_t value, std::size_t bytes)
{
    Bytes edited = image;
    PutLittleEndian(edited, at, value, bytes);
    Reseal(edited);
    return edited;
}

Bytes WithText(const Bytes& image, std::size_t at, std::string_view text)
{
    Bytes edited = image;
    std::copy(text.begin(), text.end(), edited.begin() + static_cast<std::ptrdiff_t>(at));
    Reseal(edited);
    return edited;
}

} // namespace

// Every field is untrusted: each hostile index below is refused at open, before it can size an allocation.
TEST(ContentArchive, AHostileIndexIsRefusedAtOpen)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("a.bin", {Filled(10, 1)});
    writer.Add("b.bin", {Filled(10, 2)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const Bytes image = ReadAll(root / "Content.gepak");
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    // Two part records, then {u32 5, "a.bin", u32 flags, u64 bytes, u32 1, u32 part} for a.bin, then b.bin.
    const std::size_t aPath = index + 2 * kPartRecordBytes + 4;
    const std::size_t aPartCount = aPath + 5 + 4 + 8;
    const std::size_t bPath = aPartCount + 4 + 4 + 4;
    Bytes longer = image;
    longer.push_back(0);
    // An index offset past the end of the file, with an index size that wraps to agree with it. Not resealed: the
    // hash is never read.
    Bytes pastTheEnd = image;
    PutLittleEndian(pastTheEnd, kIndexBytesAt, image.size() + 1, 8);
    PutLittleEndian(pastTheEnd, kIndexOffsetAt, UINT64_MAX, 8);
    const std::vector<std::pair<Bytes, std::string>> hostile = {
        {pastTheEnd, "is truncated or has extra bytes after its index"},
        {WithText(image, 0, "GEPAX"), "is not a .gepak file"},
        {WithValue(image, kVersionAt, 3, 4), "has format version 3, but this engine reads version 2"},
        {WithValue(longer, kIndexBytesAt, longer.size() - index, 8), "its index is longer than its records"},
        {WithValue(image, index, index + 1, 8), "outside the stored bytes"},
        // The part still ends before the index: only the lower bound sees that it starts in the header.
        {WithValue(image, index, kHeaderBytes - 1, 8), "outside the stored bytes"},
        {WithValue(WithValue(image, index, kHeaderBytes, 8), index + 8, UINT64_MAX, 8), "outside the stored bytes"},
        {WithValue(image, kPartCountAt, UINT32_MAX, 4), "counts do not fit"},
        {WithValue(image, kFileCountAt, UINT32_MAX, 4), "counts do not fit"},
        {WithValue(image, aPartCount, UINT32_MAX, 4), "ends inside a file record"},
        {WithValue(image, aPartCount + 4, 2, 4), "names a part it does not have"},
        {WithText(image, aPath, "../ab"), "not legal"},
        {WithText(image, aPath, "/a.bi"), "not legal"},
        {WithText(image, aPath, "a:bin"), "not legal"},
        {WithText(image, aPath, std::string_view("a\0bin", 5)), "not legal"},
        {WithText(image, aPath, "nul.b"), "not legal"},
        {WithText(image, aPath, "a.bi."), "not legal"},
        {WithText(image, bPath, "A.BIN"), "the path 'A.BIN' is not in order"},
    };
    for (const auto& [edited, reason] : hostile)
    {
        const std::string refusal = OpenError(root / "Hostile.gepak", edited);
        EXPECT_NE(refusal.find(reason), std::string::npos) << refusal;
    }
    std::filesystem::remove_all(root);
}

// The index must not start inside the header. Here the header's last byte, a zero, can stand in for the first
// byte of the index, so the index offset's lower bound is the only check that refuses the archive.
TEST(ContentArchive, AnIndexThatStartsInsideTheHeaderIsRefused)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add(std::string(252, 'a') + ".bin", {});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    Bytes image = ReadAll(root / "Content.gepak");
    // No parts: the index starts at the header's end with the path length 256, whose first byte is zero.
    ASSERT_EQ(LittleEndianAt(image, kIndexOffsetAt, 8), kHeaderBytes);
    ASSERT_EQ(LittleEndianAt(image, kHeaderBytes, 4), 256u);
    ASSERT_EQ(image[kHeaderBytes - 1], 0);
    image.erase(image.begin() + static_cast<std::ptrdiff_t>(kHeaderBytes));
    const std::string refusal = OpenError(root / "Hostile.gepak", WithValue(image, kIndexOffsetAt, kHeaderBytes - 1, 8));
    EXPECT_NE(refusal.find("is truncated or has extra bytes after its index"), std::string::npos) << refusal;
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, AMissingOrShortFileIsRefusedAtOpen)
{
    const auto root = MakeTempDir();
    std::string error;
    EXPECT_FALSE(ContentArchive::Open(root / "Missing.gepak", error).has_value());
    EXPECT_NE(error.find("Missing.gepak' cannot be opened"), std::string::npos) << error;
    const std::string refusal = OpenError(root / "Short.gepak", Filled(kHeaderBytes - 1, 1));
    EXPECT_NE(refusal.find("is shorter than its header"), std::string::npos) << refusal;
    std::filesystem::remove_all(root);
}

// ReadFile opens the archive file on each call, so a file that shrank or went after Open is refused, not read short.
TEST(ContentArchive, AReadAfterTheArchiveFileShrankOrWentIsRefused)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("a.bin", {Filled(10, 1)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;

    Bytes image = ReadAll(root / "Content.gepak");
    image.resize(kHeaderBytes + 5);
    WriteAll(root / "Content.gepak", image);
    Bytes read;
    EXPECT_FALSE(archive->ReadFile("a.bin", read, error));
    EXPECT_NE(error.find("cannot be read at the file 'a.bin'"), std::string::npos) << error;
    std::filesystem::remove(root / "Content.gepak");
    EXPECT_FALSE(archive->ReadFile("a.bin", read, error));
    EXPECT_NE(error.find("Content.gepak' cannot be opened"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, APathLengthPastTheEndOfTheIndexIsRefused)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("a.bin", {Filled(10, 1)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const Bytes image = ReadAll(root / "Content.gepak");
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    // Only the reader's bounds check stands between this path length and a read past the index.
    const std::string refusal = OpenError(root / "Hostile.gepak", WithValue(image, index + kPartRecordBytes, UINT32_MAX, 4));
    EXPECT_NE(refusal.find("ends inside a file record"), std::string::npos) << refusal;
    std::filesystem::remove_all(root);
}

// The reader checks the header's index size before it allocates the index, and the writer refuses the same limit.
TEST(ContentArchive, AnIndexPastTheFormatsLimitIsRefusedByTheReaderAndTheWriter)
{
    const auto root = MakeTempDir();
    const auto archive = root / "Content.gepak";
    std::string error;
    // One file with no parts: its path and its record fill the whole index. The header and the file size show the
    // index's size, so the test does not read the index back.
    const std::size_t longestPath = kMaxIndexBytes - GameEngine::FileSystem::ContentArchiveFormat::kMinFileRecordBytes;
    {
        ContentArchiveWriter writer;
        writer.Add(std::string(longestPath, 'a'), {});
        ASSERT_TRUE(writer.Write(archive, error)) << error;
    }
    Bytes header(kHeaderBytes);
    std::ifstream(archive, std::ios::binary)
        .read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
    EXPECT_EQ(LittleEndianAt(header, kIndexBytesAt, 8), kMaxIndexBytes);
    EXPECT_EQ(std::filesystem::file_size(archive), LittleEndianAt(header, kIndexOffsetAt, 8) + kMaxIndexBytes);

    ContentArchiveWriter writer;
    writer.Add(std::string(longestPath + 1, 'a'), {});
    EXPECT_FALSE(writer.Write(root / "Larger.gepak", error));
    EXPECT_NE(error.find("more than the " + std::to_string(kMaxIndexBytes) + " bytes an index may hold"),
              std::string::npos)
        << error;

    // The reader, on a small archive: a header that claims an index of exactly the limit passes the limit check and
    // fails the file size check; one byte more fails the limit check.
    ASSERT_TRUE(WriteOneFile(archive, {Filled(4, 1)}, error)) << error;
    const Bytes small = ReadAll(archive);
    const std::string atTheLimit =
        OpenError(root / "AtTheLimit.gepak", WithValue(small, kIndexBytesAt, kMaxIndexBytes, 8));
    EXPECT_NE(atTheLimit.find("is truncated or has extra bytes after its index"), std::string::npos) << atTheLimit;
    const std::string refusal =
        OpenError(root / "Hostile.gepak", WithValue(small, kIndexBytesAt, kMaxIndexBytes + 1, 8));
    EXPECT_NE(refusal.find("its index of " + std::to_string(kMaxIndexBytes + 1) + " bytes is more than the " +
                           std::to_string(kMaxIndexBytes)),
              std::string::npos)
        << refusal;
    std::filesystem::remove_all(root);
}

namespace
{

// Writes two source files: a 64-byte head of its own each, then the same body of `bodyBytes`.
void WriteTwoSources(const std::filesystem::path& folder, std::size_t bodyBytes)
{
    std::filesystem::create_directories(folder);
    const Bytes body = Filled(bodyBytes, 9);
    for (const std::uint8_t seed : {std::uint8_t{1}, std::uint8_t{2}})
        WriteAll(folder / ("s" + std::to_string(seed) + ".bin"), Joined({Filled(64, seed), body}));
}

// Packs the two sources of WriteTwoSources as "a.bin" and "b.bin", each a head part and a body
// part. Returns the allocations that the writer made on this thread.
std::uint64_t PackTwoSources(const std::filesystem::path& folder, std::size_t bodyBytes)
{
    auto first = folder / "s1.bin";
    auto second = folder / "s2.bin";
    const auto archive = folder / "Content.gepak";
    std::vector<GameEngine::ByteRun> firstRuns = {{0, 64}, {64, bodyBytes}};
    std::vector<GameEngine::ByteRun> secondRuns = firstRuns;
    std::string error;
    bool written = false;
    std::uint64_t allocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        ContentArchiveWriter writer;
        writer.AddFromSource("a.bin", std::move(first), std::move(firstRuns));
        writer.AddFromSource("b.bin", std::move(second), std::move(secondRuns));
        written = writer.Write(archive, error);
        allocations = scope.Count();
    }
    EXPECT_TRUE(written) << error;
    return allocations;
}

} // namespace

TEST(ContentArchive, TheWriterReadsPartsFromTheirFilesInBlocksThatDoNotGrowWithThePart)
{
    // Bodies of odd sizes, the large one above the writer's block: a read of a whole body
    // allocates exactly its size, which the fault below denies.
    constexpr std::size_t kSmallBody = 4096 + 17;
    constexpr std::size_t kLargeBody = (std::size_t{3} << 20) + 17;
    const auto root = MakeTempDir();
    WriteTwoSources(root / "small", kSmallBody);
    WriteTwoSources(root / "large", kLargeBody);

    const std::uint64_t smallAllocations = PackTwoSources(root / "small", kSmallBody);
    std::uint64_t largeAllocations = 0;
    bool denied = false;
    {
        GameEngine::Memory::Testing::ScopedAllocationFault fault(
            kLargeBody, 1, GameEngine::Memory::Testing::FaultRepeat::Every);
        EXPECT_NO_THROW(largeAllocations = PackTwoSources(root / "large", kLargeBody));
        denied = fault.Fired();
    }

    // Two heads and one body; each file reads back as its source.
    const Bytes image = ReadAll(root / "large" / "Content.gepak");
    ASSERT_GE(image.size(), kHeaderBytes);
    EXPECT_EQ(LittleEndianAt(image, kPartCountAt, 4), 3u);
    std::string error;
    const auto archive = ContentArchive::Open(root / "large" / "Content.gepak", error);
    ASSERT_TRUE(archive) << error;
    for (const std::string name : {"a.bin", "b.bin"})
    {
        Bytes read;
        ASSERT_TRUE(archive->ReadFile(name, read, error)) << error;
        EXPECT_EQ(read, ReadAll(root / "large" / (name == "a.bin" ? "s1.bin" : "s2.bin"))) << name;
    }
    std::filesystem::remove_all(root);
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_FALSE(denied) << "the writer allocated a buffer the size of a part";
    EXPECT_EQ(largeAllocations, smallAllocations);
}

namespace
{

// Packs `runs` of `source` as "a.bin" and expects Write to refuse: the error names the file and
// its source and ends with the fix, and no archive is left at the target.
void ExpectSourceRefused(const std::filesystem::path& root, const std::filesystem::path& source,
                         std::vector<GameEngine::ByteRun> runs)
{
    const auto archive = root / "Content.gepak";
    ContentArchiveWriter writer;
    writer.AddFromSource("a.bin", source, std::move(runs));
    std::string error;
    EXPECT_FALSE(writer.Write(archive, error));
    EXPECT_NE(error.find("'a.bin'"), std::string::npos) << error;
    EXPECT_NE(error.find(GameEngine::PathToUtf8(source)), std::string::npos) << error;
    EXPECT_TRUE(error.ends_with("write that file again")) << error;
    EXPECT_FALSE(std::filesystem::exists(archive));
}

} // namespace

TEST(ContentArchive, TheWriterRefusesASourceFileThatEndsBeforeItsRuns)
{
    const auto root = MakeTempDir();
    WriteAll(root / "s.bin", Filled(100, 3));
    ExpectSourceRefused(root, root / "s.bin", {{0, 64}, {64, 64}});
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, TheWriterRefusesASourceFileThatDoesNotExist)
{
    const auto root = MakeTempDir();
    ExpectSourceRefused(root, root / "missing.bin", {{0, 64}});
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, FilesAddedFromAFolderReadBackAndUnpackToTheirPaths)
{
    const auto root = MakeTempDir();
    const std::vector<std::pair<std::string, Bytes>> files = {
        {"a.txt", Filled(10, 1)}, {"Empty.bin", {}}, {"sub/b.bin", Filled(5000, 2)}, {"sub/deeper/C.bin", Filled(70, 3)}};
    std::vector<std::string> paths;
    for (const auto& [path, bytes] : files)
    {
        std::filesystem::create_directories((root / "in" / path).parent_path());
        WriteAll(root / "in" / path, bytes);
        paths.push_back(path);
    }
    ContentArchiveWriter writer;
    std::string error;
    ASSERT_TRUE(writer.AddFilesUnder(root / "in", paths, error)) << error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    EXPECT_EQ(archive->Paths().size(), files.size());
    ASSERT_TRUE(archive->UnpackTo(root / "out", error)) << error;
    for (const auto& [path, bytes] : files)
    {
        Bytes read;
        EXPECT_TRUE(archive->ReadFile(path, read, error)) << error;
        EXPECT_EQ(read, bytes) << path;
        EXPECT_EQ(ReadAll(root / "out" / path), bytes) << path;
    }
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, AFolderPathTheArchiveRefusesFailsTheWriteWithTheFix)
{
    const auto root = MakeTempDir();
    for (const std::string path : {"../outside.bin", "a/./b.bin", "/absolute.bin", "back\\slash.bin", "drive:name.bin",
                                   "CON.txt", "name.", "a/aux"})
    {
        ContentArchiveWriter writer;
        std::string error;
        const std::vector<std::string> paths = {path};
        ASSERT_TRUE(writer.AddFilesUnder(root, paths, error)) << path << ": " << error;
        EXPECT_FALSE(writer.Write(root / "Content.gepak", error)) << path;
        EXPECT_NE(error.find("'" + path + "'"), std::string::npos) << error;
        EXPECT_TRUE(error.ends_with("rename it")) << error;
        EXPECT_FALSE(std::filesystem::exists(root / "Content.gepak")) << path;
    }
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, AFolderFileThatDoesNotExistIsRefusedWithItsName)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    std::string error;
    const std::vector<std::string> paths = {"missing.bin"};
    EXPECT_FALSE(writer.AddFilesUnder(root, paths, error));
    EXPECT_NE(error.find(GameEngine::PathToUtf8(root / "missing.bin")), std::string::npos) << error;
    EXPECT_NE(error.find("list only files that exist"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, AnArchiveHeldInMemoryUnpacksAndItsFileIsRemoved)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("game.config", {Filled(12, 4)});
    writer.Add("Assets/a.bin", {Filled(3000, 5), Filled(10, 6)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Written.gepak", error)) << error;
    Bytes image = ReadAll(root / "Written.gepak");

    // The image is released once it is written and before any file is unpacked.
    bool releasedBeforeTheUnpack = false;
    const auto release = [&] {
        releasedBeforeTheUnpack = std::filesystem::file_size(root / "Fetched.gepak") == image.size() &&
                                  !std::filesystem::exists(root / "out");
    };
    const auto files = ContentArchive::UnpackImage(image, release, root / "Fetched.gepak", root / "out", error);
    ASSERT_TRUE(files.has_value()) << error;
    EXPECT_TRUE(releasedBeforeTheUnpack);
    EXPECT_EQ(*files, 2u);
    EXPECT_EQ(ReadAll(root / "out" / "game.config"), Filled(12, 4));
    EXPECT_EQ(ReadAll(root / "out" / "Assets" / "a.bin"), Joined({Filled(3000, 5), Filled(10, 6)}));
    EXPECT_FALSE(std::filesystem::exists(root / "Fetched.gepak"));

    image.back() ^= 0xFF; // The index's last byte: its hash no longer matches.
    EXPECT_FALSE(
        ContentArchive::UnpackImage(image, [] {}, root / "Fetched.gepak", root / "refused", error).has_value());
    EXPECT_NE(error.find("Fetched.gepak' is corrupt"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(root / "Fetched.gepak"));
    EXPECT_FALSE(std::filesystem::exists(root / "refused"));
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, AFileAtTheArchivesOwnPathIsRefusedAndTheArchiveKeepsItsBytes)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("Content.gepak", {Filled(10, 1)});
    writer.Add("later.bin", {Filled(20, 2)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const Bytes written = ReadAll(root / "Content.gepak");
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    EXPECT_FALSE(archive->UnpackTo(root, error));
    EXPECT_NE(error.find("would overwrite the archive itself"), std::string::npos) << error;
    EXPECT_EQ(ReadAll(root / "Content.gepak"), written);
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, AnArchivePacksFromAndUnpacksIntoAFolderWhosePathIsLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const auto root = MakeTempDir();
    const auto folder = GameEngine::TestUtils::FolderOfLength(root, 300);
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(folder / "in" / "Assets")));
    WriteAll(ExtendedLengthPath(folder / "in" / "game.config"), Filled(12, 4));
    WriteAll(ExtendedLengthPath(folder / "in" / "Assets" / "a.bin"), Filled(3000, 5));
    ContentArchiveWriter writer;
    std::string error;
    const std::vector<std::string> paths = {"game.config", "Assets/a.bin"};
    ASSERT_TRUE(writer.AddFilesUnder(folder / "in", paths, error)) << error;
    ASSERT_TRUE(writer.Write(folder / "Content.gepak", error)) << error;

    const auto archive = ContentArchive::Open(folder / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    ASSERT_TRUE(archive->UnpackTo(folder / "out", error)) << error;
    EXPECT_EQ(ReadAll(ExtendedLengthPath(folder / "out" / "Assets" / "a.bin")), Filled(3000, 5));
    const Bytes image = ReadAll(ExtendedLengthPath(folder / "Content.gepak"));
    const auto files = ContentArchive::UnpackImage(image, [] {}, folder / "Fetched.gepak", folder / "fetched", error);
    ASSERT_TRUE(files.has_value()) << error;
    EXPECT_EQ(*files, 2u);
    EXPECT_EQ(ReadAll(ExtendedLengthPath(folder / "fetched" / "game.config")), Filled(12, 4));
    EXPECT_FALSE(std::filesystem::exists(ExtendedLengthPath(folder / "Fetched.gepak")));

    std::error_code ignored;
    std::filesystem::remove_all(ExtendedLengthPath(root), ignored);
}

TEST(ContentArchive, AFailedWriteStatesTheSystemsReasonAndAPathPastTheLimit)
{
#ifdef _WIN32
    constexpr std::size_t kPastTheLimit = 33000; // More than the 32766 characters that the system opens.
#else
    constexpr std::size_t kPastTheLimit = PATH_MAX + 100;
#endif
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("Assets/a.bin", {Filled(10, 1)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;

    // A file stands where the unpack needs a folder: the text gives the reason the system gives for that folder.
    WriteAll(root / "blocked", Filled(1, 0));
    std::error_code expected;
    std::filesystem::create_directories(root / "blocked" / "Assets", expected);
    ASSERT_TRUE(expected);
    EXPECT_FALSE(archive->UnpackTo(root / "blocked", error));
    EXPECT_NE(error.find(GameEngine::FileSystem::SystemReason(expected)), std::string::npos) << error;

    // A folder past the limit: the text states the length. The folder's path fills most of the text, so a failure
    // prints only its tail.
    constexpr std::size_t kTailCharacters = 300;
    const auto longFolder = GameEngine::TestUtils::FolderOfLength(root, kPastTheLimit);
    const Bytes image = ReadAll(root / "Content.gepak");
    EXPECT_FALSE(
        ContentArchive::UnpackImage(image, [] {}, longFolder / "Fetched.gepak", root / "out", error).has_value());
    const std::string pastLimit = GameEngine::FileSystem::LengthPastTheSystemLimit(longFolder / "Fetched.gepak");
    ASSERT_FALSE(pastLimit.empty());
    EXPECT_NE(error.find("its path is " + pastLimit), std::string::npos)
        << error.substr(error.size() > kTailCharacters ? error.size() - kTailCharacters : 0);

    EXPECT_FALSE(writer.Write(longFolder / "Content.gepak", error));
    EXPECT_NE(error.find("the path of its temporary file is "), std::string::npos)
        << error.substr(error.size() > kTailCharacters ? error.size() - kTailCharacters : 0);
    std::filesystem::remove_all(root);
}
