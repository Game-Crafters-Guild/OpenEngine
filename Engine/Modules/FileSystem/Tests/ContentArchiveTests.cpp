#include <gtest/gtest.h>

#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "../Source/ContentArchive/ContentArchiveFormat.h"
#include "FileSystem/FileOpenRecorder.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "OpenDescriptors.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <zstd.h>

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

// Adds the file `path` of `parts` to `writer`, stored as is, from the file `source`: each distinct part is written
// there once, and the file's runs name it at each place, so equal parts take their bytes once on the disk.
void AddStoredAsIs(ContentArchiveWriter& writer, const std::string& path, const std::vector<Bytes>& parts,
                   const std::filesystem::path& source)
{
    Bytes distinct;
    std::vector<GameEngine::ByteRun> runs;
    for (std::size_t part = 0; part < parts.size(); ++part)
    {
        std::size_t same = 0;
        while (same < part && parts[same] != parts[part])
            ++same;
        if (same < part)
        {
            runs.push_back(runs[same]);
            continue;
        }
        runs.push_back({distinct.size(), parts[part].size()});
        distinct.insert(distinct.end(), parts[part].begin(), parts[part].end());
    }
    WriteAll(source, distinct);
    writer.AddFromSource(path, source, std::move(runs), GameEngine::FileSystem::AddStorage::AsIs);
}

// Writes one file "a.bin" of `parts`, stored as is, so its tests read and edit the parts' bytes at their sizes. Each
// call holds its parts alone, so the 2 GiB cases do not overlap.
bool WriteOneFile(const std::filesystem::path& file, std::vector<Bytes> parts, std::string& error)
{
    ContentArchiveWriter writer;
    AddStoredAsIs(writer, "a.bin", parts, std::filesystem::path(file) += ".parts");
    return writer.Write(file, error);
}

// Two programs that share their vertex stage and differ in their header and pixel stage.
struct TwoPrograms
{
    Bytes SharedStage = Filled(8192, 3);
    std::vector<Bytes> First = {Filled(64, 11), SharedStage, Filled(1000, 17)};
    std::vector<Bytes> Second = {Filled(64, 23), SharedStage, Filled(1000, 29)};
};

// Writes the two programs stored as is, so the image holds their parts at the sizes given.
std::filesystem::path WriteTwoPrograms(const std::filesystem::path& root, const TwoPrograms& programs)
{
    ContentArchiveWriter writer;
    AddStoredAsIs(writer, ".Cache/Shaders/b/program.shaderpkg", programs.Second, root / "b.parts");
    AddStoredAsIs(writer, ".Cache/Shaders/a/program.shaderpkg", programs.First, root / "a.parts");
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

// A lookup in any letter case allocates nothing, and a read of a file stored as is into a buffer that holds the file
// allocates nothing. AWarmThreadReadsACompressedFileWithNoAllocationOfItsOwn pins the read of a compressed part.
TEST(ContentArchive, ALookupAndAReadIntoAReservedBufferAllocateNothing)
{
    const auto root = MakeTempDir();
    const std::vector<Bytes> program = {Filled(64, 5), Filled(4096, 6)};
    const std::string path = ".Cache/Shaders/0123456789abcdef/Program-\xC3\xA9.shaderpkg";
    ContentArchiveWriter writer;
    writer.Add(".Cache/Shaders/0123456789abcdef/index.bin", {Filled(16, 4)});
    AddStoredAsIs(writer, path, program, root / "program.parts");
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

// The paths under a folder are one run of the sorted index, in any letter case: the neighbors that sort before it
// ("Shaders.bak", "Shaders-old") and after it ("Shaders0", "ShadersExtra") are not under it, and a folder that only
// neighbors surround has nothing under it.
TEST(ContentArchive, ThePathsUnderAFolderAreOneRunBetweenItsNeighbors)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    for (const char* path : {"Assets/Shaders.bak/x", "Assets/Shaders-old/x", "Assets/Shaders/a.spv",
                             "Assets/Shaders/Graph/n.glsl", "Assets/Shaders0/x", "Assets/ShadersExtra/x",
                             "Assets/Textures.bak/x", "Assets/Textures0/x"})
        writer.Add(path, {Filled(4, 1)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    using Paths = std::vector<std::string>;
    const Paths shaders = {"Assets/Shaders/a.spv", "Assets/Shaders/Graph/n.glsl"};
    EXPECT_EQ(archive->PathsUnder("Assets/Shaders"), shaders);
    EXPECT_EQ(archive->PathsUnder("assets/SHADERS"), shaders);
    EXPECT_EQ(archive->PathsUnder("Assets/Shaders/Graph"), (Paths{"Assets/Shaders/Graph/n.glsl"}));
    EXPECT_EQ(archive->PathsUnder("Assets").size(), 8u);
    EXPECT_TRUE(archive->PathsUnder("Assets/Textures").empty());
    EXPECT_TRUE(archive->HasPathsUnder("Assets/Shaders"));
    EXPECT_TRUE(archive->HasPathsUnder("ASSETS/shaders/graph"));
    EXPECT_FALSE(archive->HasPathsUnder("Assets/Textures"));
    EXPECT_FALSE(archive->HasPathsUnder("Assets/Shader"));
    EXPECT_FALSE(archive->HasPathsUnder("Assets/Shaders/a.spv"));
    std::filesystem::remove_all(root);
}

// A folder's files and folders come from its run of the sorted index, in any letter case. The listing reads each file
// in the folder and one binary search over each subfolder's run, so its cost stays far below the 4,000 paths under
// the subfolders.
TEST(ContentArchive, AFoldersChildrenAreListedWithoutReadingThePathsBelowThem)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    constexpr int kFilesPerFolder = 1000;
    const std::vector<std::string> folders = {"Deep", "Moss", "rock", "Sand"};
    for (const std::string& folder : folders)
        for (int index = 0; index < kFilesPerFolder; ++index)
            writer.Add("Assets/Textures/" + folder + "/Sub/T" + std::to_string(index) + ".png", {Filled(1, 1)});
    const std::vector<std::string> others = {"Assets/Textures/a.png",  "Assets/Textures/B.png", "Assets/Textures/c.tga",
                                             "Assets/Textures.bak/x", "Assets/Textures0/x",    "Assets/Other/y"};
    for (const std::string& path : others)
        writer.Add(path, {Filled(1, 1)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    using Names = std::vector<std::string>;
    const ContentArchive::Children textures = archive->ChildrenOf("assets/TEXTURES");
    EXPECT_EQ(textures.Files, (Names{"a.png", "B.png", "c.tga"}));
    EXPECT_EQ(textures.Folders, folders);
    // One binary search over n entries reads at most bit_width(n) of them.
    const std::size_t search = std::bit_width(folders.size() * kFilesPerFolder + others.size());
    EXPECT_LE(textures.EntriesRead, textures.Files.size() + folders.size() * (1 + search) + 2 * search);
    const ContentArchive::Children moss = archive->ChildrenOf("Assets/Textures/Moss");
    EXPECT_TRUE(moss.Files.empty());
    EXPECT_EQ(moss.Folders, (Names{"Sub"}));
    EXPECT_EQ(archive->ChildrenOf("Assets/Textures/Moss/Sub").Files.size(), static_cast<std::size_t>(kFilesPerFolder));
    const ContentArchive::Children top = archive->ChildrenOf("");
    EXPECT_TRUE(top.Files.empty());
    EXPECT_EQ(top.Folders, (Names{"Assets"}));
    const ContentArchive::Children missing = archive->ChildrenOf("Assets/Texture");
    EXPECT_TRUE(missing.Files.empty());
    EXPECT_TRUE(missing.Folders.empty());
    std::filesystem::remove_all(root);
}

namespace
{
// An archive at `file` that holds each of `paths`.
std::optional<ContentArchive> ArchiveOf(const std::filesystem::path& file, std::initializer_list<const char*> paths)
{
    ContentArchiveWriter writer;
    for (const char* path : paths)
        writer.Add(path, {Filled(4, 1)});
    std::string error;
    EXPECT_TRUE(writer.Write(file, error)) << error;
    auto archive = ContentArchive::Open(file, error);
    EXPECT_TRUE(archive.has_value()) << error;
    return archive;
}
} // namespace

// A folder's run is found among several neighbors that sort before it ('-' and '.' sort before '/'), and among
// neighbors whose next byte is above 127 (the bytes compare unsigned, as the index's order does).
TEST(ContentArchive, AFolderIsFoundAmongSeveralNeighborsThatSortBeforeOrAfterIt)
{
    const auto root = MakeTempDir();
    using Paths = std::vector<std::string>;
    const auto dots = ArchiveOf(root / "Dots.gepak", {"Assets/Shaders.a/x", "Assets/Shaders.b/x", "Assets/Shaders.c/x",
                                                     "Assets/Shaders/y"});
    ASSERT_TRUE(dots.has_value());
    EXPECT_TRUE(dots->HasPathsUnder("Assets/Shaders"));
    EXPECT_EQ(dots->PathsUnder("Assets/Shaders"), (Paths{"Assets/Shaders/y"}));

    const auto marks = ArchiveOf(root / "Marks.gepak", {"S-1/x", "S-2/x", "S.1/x", "S.2/x", "S/x"});
    ASSERT_TRUE(marks.has_value());
    EXPECT_TRUE(marks->HasPathsUnder("S"));
    EXPECT_EQ(marks->PathsUnder("S"), (Paths{"S/x"}));

    const auto wide = ArchiveOf(root / "Wide.gepak", {"Assets/Shaders/a.spv", "Assets/Shaders\xC3\xA8/x",
                                                      "Assets/Shaders\xC3\xA9/x", "Assets/Shaders\xC3\xA9\xC3\xA9/x"});
    ASSERT_TRUE(wide.has_value());
    EXPECT_TRUE(wide->HasPathsUnder("Assets/Shaders"));
    EXPECT_EQ(wide->PathsUnder("Assets/Shaders"), (Paths{"Assets/Shaders/a.spv"}));
    std::filesystem::remove_all(root);
}

// A folder probe compares the index's keys with the folder in place, so it asks the heap for nothing, found or not,
// also for a folder too long for a short string. The content's folder and entry probes run one on every miss.
TEST(ContentArchive, AFolderProbeAllocatesNothing)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add(".Cache/Shaders/0123456789abcdef/index.bin", {Filled(16, 4)});
    writer.Add(".Cache/Shaders/0123456789abcdef0/index.bin", {Filled(16, 5)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    bool found = false;
    bool missed = true;
    bool listedNone = false;
    std::uint64_t allocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        found = archive->HasPathsUnder(".CACHE/shaders/0123456789ABCDEF");
        missed = archive->HasPathsUnder(".Cache/Shaders/0123456789abcdef/index.bin");
        listedNone = archive->PathsUnder(".Cache/Shaders/0123456789abcdef1").empty();
        allocations = scope.Count();
    }
    EXPECT_TRUE(found);
    EXPECT_FALSE(missed);
    EXPECT_TRUE(listedNone);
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
using GameEngine::FileSystem::ContentArchiveFormat::kVersion;
static_assert(kBaseIdentityAt + kIdentityBytes == kHeaderBytes);
constexpr std::size_t kPartDecodedAt = 16; // Inside a part record.
constexpr std::size_t kPartStorageAt = 24; // Inside a part record.

std::uint64_t LittleEndianAt(const Bytes& image, std::size_t at, std::size_t bytes)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < bytes; ++i)
        value |= std::uint64_t{image.at(at + i)} << (8 * i);
    return value;
}

// Throws when `bytes` bytes from `at` pass the end of `image`, as `LittleEndianAt` does, so an offset that a broken
// writer moved fails the test and not the whole run.
void CheckRange(const Bytes& image, std::size_t at, std::size_t bytes)
{
    if (at > image.size() || bytes > image.size() - at)
        throw std::out_of_range("a range past the image's end");
}

Bytes Slice(const Bytes& image, std::size_t at, std::size_t bytes)
{
    CheckRange(image, at, bytes);
    return Bytes(image.begin() + static_cast<std::ptrdiff_t>(at),
                 image.begin() + static_cast<std::ptrdiff_t>(at + bytes));
}

Bytes SliceToEnd(const Bytes& image, std::size_t at)
{
    CheckRange(image, at, 0);
    return Slice(image, at, image.size() - at);
}

void PutLittleEndian(Bytes& image, std::size_t at, std::uint64_t value, std::size_t bytes)
{
    for (std::size_t i = 0; i < bytes; ++i)
        image.at(at + i) = static_cast<std::uint8_t>(value >> (8 * i));
}

// Store the hash of the image's index in its header, so the hash check passes after an edit.
void Reseal(Bytes& image)
{
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    CheckRange(image, index, 0);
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

TEST(ContentArchive, AnUnknownStorageIsRefused)
{
    const auto root = MakeTempDir();
    Bytes image = ReadAll(WriteTwoPrograms(root, TwoPrograms{}));
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    ASSERT_GE(LittleEndianAt(image, kPartCountAt, 4), 2u);
    const std::size_t second = index + kPartRecordBytes;
    ASSERT_EQ(image.at(second + kPartStorageAt), 0);

    for (const std::uint8_t unknown : {std::uint8_t{2}, std::uint8_t{255}})
    {
        Bytes storage = image;
        storage[second + kPartStorageAt] = unknown;
        Reseal(storage);
        const std::string error = OpenError(root / ("Storage" + std::to_string(unknown) + ".gepak"), storage);
        EXPECT_NE(error.find("(storage " + std::to_string(unknown) + ")"), std::string::npos) << error;
    }

    // Stored as is, a part decodes to its stored bytes; a record that says otherwise is refused.
    Bytes decoded = image;
    PutLittleEndian(decoded, second + kPartDecodedAt, LittleEndianAt(image, second + kPartDecodedAt, 8) + 1, 8);
    Reseal(decoded);
    const std::string error = OpenError(root / "Decoded.gepak", decoded);
    EXPECT_NE(error.find("decoded size"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

namespace
{

// How a test adds a file: its AddStorage, and whether it comes from a file under the test's folder through
// AddFilesUnder, or else through Add (WriterDecides) or AddStoredAsIs (AsIs, through AddFromSource).
struct EqualFileAdd
{
    GameEngine::FileSystem::AddStorage Storage = GameEngine::FileSystem::AddStorage::WriterDecides;
    bool FromFolder = false;
};

// The part count of an archive of "a.bin" and "b.bin", both of `bytes`, added as `a` and `b` say. Both read back.
std::uint64_t PartCountOfTwoEqualFiles(const std::filesystem::path& root, const Bytes& bytes, EqualFileAdd a,
                                       EqualFileAdd b)
{
    ContentArchiveWriter writer;
    std::string error;
    const std::vector<std::pair<std::string, EqualFileAdd>> files = {{"a.bin", a}, {"b.bin", b}};
    for (const auto& [path, add] : files)
    {
        if (add.FromFolder)
        {
            WriteAll(root / path, bytes);
            EXPECT_TRUE(writer.AddFilesUnder(root, std::span(&path, 1), error, add.Storage)) << error;
        }
        else if (add.Storage == GameEngine::FileSystem::AddStorage::AsIs)
        {
            AddStoredAsIs(writer, path, {bytes}, root / (path + ".parts"));
        }
        else
        {
            writer.Add(path, {bytes});
        }
    }
    const auto file = root / "Equal.gepak";
    EXPECT_TRUE(writer.Write(file, error)) << error;
    const auto archive = ContentArchive::Open(file, error);
    EXPECT_TRUE(archive.has_value()) << error;
    if (archive)
    {
        ExpectFile(*archive, "a.bin", bytes);
        ExpectFile(*archive, "b.bin", bytes);
    }
    return LittleEndianAt(ReadAll(file), kPartCountAt, 4);
}

} // namespace

// The storage wish is part of a part's match: two files of equal bytes share one stored part only when both were
// added with the same wish, through AddFromSource and through AddFilesUnder. A file added stored keeps parts of its
// own. The bytes compress, so the part that two plain adds share is a zstd frame.
TEST(ContentArchive, TwoFilesOfEqualBytesShareOnePartOnlyWhenAddedWithTheSameStorageWish)
{
    using GameEngine::FileSystem::AddStorage;
    const auto root = MakeTempDir();
    const Bytes bytes = Filled(1000, 31);
    const EqualFileAdd plain;
    const EqualFileAdd stored{.Storage = AddStorage::AsIs};
    const EqualFileAdd storedFromFolder{.Storage = AddStorage::AsIs, .FromFolder = true};
    const auto storageOfTheFirstPart = [&root] {
        const Bytes image = ReadAll(root / "Equal.gepak");
        return image.at(static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8)) + kPartStorageAt);
    };
    EXPECT_EQ(PartCountOfTwoEqualFiles(root, bytes, plain, plain), 1u);
    EXPECT_EQ(storageOfTheFirstPart(), 1);
    EXPECT_EQ(PartCountOfTwoEqualFiles(root, bytes, stored, stored), 1u);
    EXPECT_EQ(storageOfTheFirstPart(), 0);
    EXPECT_EQ(PartCountOfTwoEqualFiles(root, bytes, plain, stored), 2u);
    EXPECT_EQ(PartCountOfTwoEqualFiles(root, bytes, storedFromFolder, plain), 2u);
    EXPECT_EQ(PartCountOfTwoEqualFiles(root, bytes, storedFromFolder, storedFromFolder), 1u);
    std::filesystem::remove_all(root);
}

namespace
{

// The line "A line that repeats, so its part compresses.\n" four times: 180 bytes.
Bytes RepeatedLine()
{
    const std::string_view line = "A line that repeats, so its part compresses.\n";
    Bytes bytes;
    for (int copy = 0; copy < 4; ++copy)
        bytes.insert(bytes.end(), line.begin(), line.end());
    return bytes;
}

// RepeatedLine() as one zstd frame with its content checksum, made by the zstd command line v1.5.7 with
// `zstd -q --check -3 in.bin -o in.zst` from a file of those 180 bytes. Byte 4 (0x24) sets the checksum flag, byte 5
// is the content size (180), bytes 11 to 55 are the line as raw literals, and the last 4 bytes are the checksum.
Bytes RepeatedLineFrame()
{
    return {0x28, 0xB5, 0x2F, 0xFD, 0x24, 0xB4, 0xB5, 0x01, 0x00, 0xD4, 0x02, 0x41, 0x20, 0x6C, 0x69, 0x6E, 0x65,
            0x20, 0x74, 0x68, 0x61, 0x74, 0x20, 0x72, 0x65, 0x70, 0x65, 0x61, 0x74, 0x73, 0x2C, 0x20, 0x73, 0x6F,
            0x20, 0x69, 0x74, 0x73, 0x20, 0x70, 0x61, 0x72, 0x74, 0x20, 0x63, 0x6F, 0x6D, 0x70, 0x72, 0x65, 0x73,
            0x73, 0x65, 0x73, 0x2E, 0x0A, 0x01, 0x00, 0x25, 0x40, 0x4A, 0x95, 0x01, 0xED, 0xB3, 0x67, 0x01};
}

// The 'l' of "line" in RepeatedLineFrame(): a literal, so a change to it still decodes and fails only the checksum.
constexpr std::size_t kFrameLiteralAt = 13;

// The image of an archive with the one file "a.bin" of `parts`, which differ, so that each is its own part: the
// writer's image of the file, where each part that `frames` gives a frame for (not empty) is that zstd frame
// (storage 1) in place of the part's bytes, and the other parts are stored as is.
Bytes MixedImage(const std::filesystem::path& root, const std::vector<Bytes>& parts, const std::vector<Bytes>& frames)
{
    std::string error;
    EXPECT_TRUE(WriteOneFile(root / "AsIs.gepak", parts, error)) << error;
    const Bytes written = ReadAll(root / "AsIs.gepak");
    const auto index = static_cast<std::size_t>(LittleEndianAt(written, kIndexOffsetAt, 8));
    const auto partCount = static_cast<std::size_t>(LittleEndianAt(written, kPartCountAt, 4));
    EXPECT_EQ(partCount, parts.size());
    Bytes image = Slice(written, 0, kHeaderBytes);
    Bytes records = SliceToEnd(written, index);
    for (std::size_t part = 0; part < partCount; ++part)
    {
        const std::size_t record = part * kPartRecordBytes;
        const auto storedAt = static_cast<std::size_t>(LittleEndianAt(records, record, 8));
        const auto storedBytes = static_cast<std::size_t>(LittleEndianAt(records, record + 8, 8));
        PutLittleEndian(records, record, image.size(), 8);
        if (part < frames.size() && !frames[part].empty())
        {
            image.insert(image.end(), frames[part].begin(), frames[part].end());
            PutLittleEndian(records, record + 8, frames[part].size(), 8);
            records.at(record + kPartStorageAt) = 1;
        }
        else
        {
            const Bytes stored = Slice(written, storedAt, storedBytes);
            image.insert(image.end(), stored.begin(), stored.end());
        }
    }
    PutLittleEndian(image, kIndexOffsetAt, image.size(), 8);
    image.insert(image.end(), records.begin(), records.end());
    Reseal(image);
    return image;
}

// The image of an archive with the one file "a.bin" of RepeatedLine(), whose one part is `frame` (storage 1).
Bytes CompressedImage(const std::filesystem::path& root, const Bytes& frame)
{
    return MixedImage(root, {RepeatedLine()}, {frame});
}

// Opens `image`, written to `file`; the test fails when it does not open.
std::optional<ContentArchive> OpenImage(const std::filesystem::path& file, const Bytes& image)
{
    WriteAll(file, image);
    std::string error;
    std::optional<ContentArchive> archive = ContentArchive::Open(file, error);
    EXPECT_TRUE(archive.has_value()) << error;
    return archive;
}

// Expects the reads of "a.bin" in `archive`, whole and as a range, to fail with an error that names the file.
void ExpectReadsOfAFail(const ContentArchive& archive)
{
    Bytes read;
    std::string error;
    EXPECT_FALSE(archive.ReadFile("a.bin", read, error));
    EXPECT_NE(error.find("'a.bin'"), std::string::npos) << error;
    EXPECT_NE(error.find("export the game again"), std::string::npos) << error;
    GameEngine::ByteBuffer range;
    GameEngine::FileSystem::FileFacts facts;
    error.clear();
    EXPECT_FALSE(archive.ReadRange(archive.IndexOf("a.bin").value(), 0, GameEngine::FileSystem::FileRead::kToEnd, range,
                                   facts, error));
    EXPECT_NE(error.find("'a.bin'"), std::string::npos) << error;
}

} // namespace

TEST(ContentArchive, ACompressedPartReadsBackAsTheBytesGivenToTheWriter)
{
    const auto root = MakeTempDir();
    const Bytes image = CompressedImage(root, RepeatedLineFrame());
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    ASSERT_EQ(image.at(index + kPartStorageAt), 1);
    ASSERT_EQ(LittleEndianAt(image, index + 8, 8), RepeatedLineFrame().size());
    ASSERT_EQ(LittleEndianAt(image, index + kPartDecodedAt, 8), RepeatedLine().size());

    const auto archive = OpenImage(root / "Compressed.gepak", image);
    ASSERT_TRUE(archive.has_value());
    ExpectFile(*archive, "a.bin", RepeatedLine());
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, ARangeOfACompressedFileIsThatRangeOfItsBytes)
{
    const auto root = MakeTempDir();
    const auto archive = OpenImage(root / "Compressed.gepak", CompressedImage(root, RepeatedLineFrame()));
    ASSERT_TRUE(archive.has_value());
    const Bytes whole = RepeatedLine();
    const std::uint32_t place = archive->IndexOf("a.bin").value();
    GameEngine::ByteBuffer read;
    GameEngine::FileSystem::FileFacts facts;
    std::string error;
    ASSERT_TRUE(archive->ReadRange(place, 50, 60, read, facts, error)) << error;
    EXPECT_EQ(Bytes(read.Data(), read.Data() + read.Size()), Bytes(whole.begin() + 50, whole.begin() + 110));
    EXPECT_EQ(facts.Size, static_cast<std::int64_t>(whole.size()));
    ASSERT_TRUE(archive->ReadRange(place, 0, GameEngine::FileSystem::FileRead::kToEnd, read, facts, error)) << error;
    EXPECT_EQ(Bytes(read.Data(), read.Data() + read.Size()), whole);
    EXPECT_FALSE(archive->ReadRange(place, 170, 11, read, facts, error));
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, ADamagedCompressedPartFailsItsReadWithTheFilesName)
{
    const auto root = MakeTempDir();
    Bytes frame = RepeatedLineFrame();
    ASSERT_EQ(frame[kFrameLiteralAt], 'l');
    frame[kFrameLiteralAt] = 'L';
    const auto archive = OpenImage(root / "Damaged.gepak", CompressedImage(root, frame));
    ASSERT_TRUE(archive.has_value());
    ExpectReadsOfAFail(*archive);
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, ARangeOfNoBytesReadsNoPartAndGivesTheFilesFacts)
{
    const auto root = MakeTempDir();
    Bytes frame = RepeatedLineFrame();
    frame[kFrameLiteralAt] = 'L';
    // The damaged part alone, then first of three parts (180, 100 and 120 bytes). Probes at the file's start, at each
    // boundary between parts and at its end; the last offset is the file's size.
    const std::vector<std::pair<Bytes, std::vector<std::uint64_t>>> images = {
        {CompressedImage(root, frame), {0, 180}},
        {MixedImage(root, {RepeatedLine(), Filled(100, 1), Filled(120, 2)}, {frame}), {0, 180, 280, 400}},
    };
    for (std::size_t image = 0; image < images.size(); ++image)
    {
        const auto& [bytes, offsets] = images[image];
        const auto archive = OpenImage(root / ("Damaged" + std::to_string(image) + ".gepak"), bytes);
        ASSERT_TRUE(archive.has_value()) << image;
        const std::uint32_t place = archive->IndexOf("a.bin").value();
        for (const std::uint64_t offset : offsets)
        {
            GameEngine::ByteBuffer read;
            GameEngine::FileSystem::FileFacts facts;
            std::string error;
            ASSERT_TRUE(archive->ReadRange(place, offset, 0, read, facts, error))
                << image << " at " << offset << ": " << error;
            EXPECT_EQ(read.Size(), 0u) << image << " at " << offset;
            EXPECT_EQ(facts.Size, static_cast<std::int64_t>(offsets.back())) << image << " at " << offset;
        }
    }
    std::filesystem::remove_all(root);
}

TEST(ContentArchive, ACompressedPartWhoseFrameIsNotItsRecordedSizeFailsItsRead)
{
    const auto root = MakeTempDir();
    const Bytes image = CompressedImage(root, RepeatedLineFrame());
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    // The file record of "a.bin" after the one part record: path bytes, the path, flags, then its bytes.
    const std::size_t fileBytesAt = index + kPartRecordBytes + 4 + std::string_view("a.bin").size() + 4;
    ASSERT_EQ(LittleEndianAt(image, fileBytesAt, 8), RepeatedLine().size());
    for (const std::uint64_t recorded : {RepeatedLine().size() - 1, RepeatedLine().size() + 1})
    {
        Bytes resized = image;
        PutLittleEndian(resized, index + kPartDecodedAt, recorded, 8);
        PutLittleEndian(resized, fileBytesAt, recorded, 8);
        Reseal(resized);
        const auto archive = OpenImage(root / ("Recorded" + std::to_string(recorded) + ".gepak"), resized);
        ASSERT_TRUE(archive.has_value()) << recorded;
        ExpectReadsOfAFail(*archive);
    }
    std::filesystem::remove_all(root);
}

namespace
{

void AppendLittleEndian(Bytes& bytes, std::uint64_t value, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i)
        bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

// Appends the file record of `path`, whose parts are `program` with the part numbers `numbers`.
void AppendFileRecord(Bytes& index, std::string_view path, const std::vector<Bytes>& program,
                      const std::vector<std::uint32_t>& numbers)
{
    AppendLittleEndian(index, path.size(), 4);
    index.insert(index.end(), path.begin(), path.end());
    AppendLittleEndian(index, 0, 4); // Flags.
    AppendLittleEndian(index, Joined(program).size(), 8);
    AppendLittleEndian(index, numbers.size(), 4);
    for (const std::uint32_t number : numbers)
        AppendLittleEndian(index, number, 4);
}

} // namespace

// The layout of ContentArchiveFormat.h written out by hand for two programs that share a stage, all stored as is:
// the header, the parts in first-use order over the sorted paths with the shared stage once, then the index.
TEST(ContentArchive, AStoredArchiveHasTheBytesTheWriterGaveBeforeItsHeaderWentLast)
{
    const auto root = MakeTempDir();
    const TwoPrograms programs;
    const Bytes written = ReadAll(WriteTwoPrograms(root, programs));

    const std::vector<Bytes> parts = {programs.First[0], programs.SharedStage, programs.First[2], programs.Second[0],
                                      programs.Second[2]};
    Bytes index;
    std::uint64_t offset = kHeaderBytes;
    for (const Bytes& part : parts)
    {
        AppendLittleEndian(index, offset, 8);
        AppendLittleEndian(index, part.size(), 8); // Stored bytes.
        AppendLittleEndian(index, part.size(), 8); // Decoded bytes.
        AppendLittleEndian(index, 0, 1);           // Stored as is.
        offset += part.size();
    }
    AppendFileRecord(index, ".Cache/Shaders/a/program.shaderpkg", programs.First, {0, 1, 2});
    AppendFileRecord(index, ".Cache/Shaders/b/program.shaderpkg", programs.Second, {3, 1, 4});

    Bytes expected = {'G', 'E', 'P', 'A', 'K', 0, 0, 0};
    AppendLittleEndian(expected, kVersion, 4); // Format version.
    AppendLittleEndian(expected, 2, 4);        // Files.
    AppendLittleEndian(expected, parts.size(), 4);
    AppendLittleEndian(expected, offset, 8);
    AppendLittleEndian(expected, index.size(), 8);
    AppendLittleEndian(expected, GameEngine::Hashing::Fnv1a64(index.data(), index.size()), 8);
    expected.resize(kHeaderBytes, 0); // The archive and base identities.
    for (const Bytes& part : parts)
        expected.insert(expected.end(), part.begin(), part.end());
    expected.insert(expected.end(), index.begin(), index.end());

    ASSERT_EQ(written.size(), expected.size());
    const auto differs = std::mismatch(written.begin(), written.end(), expected.begin()).first;
    EXPECT_EQ(differs, written.end()) << "first different byte: " << (differs - written.begin());
    std::filesystem::remove_all(root);
}

namespace
{

using GameEngine::FileSystem::ContentArchiveFormat::kPartBytes;

// RepeatedLine() as one zstd frame without a content checksum, made by the zstd command line v1.5.7 with
// `zstd -q --no-check -3 in.bin -o in.zst` from a file of those 180 bytes. It is RepeatedLineFrame() with the checksum
// flag (bit 2) of byte 4 clear (0x20) and without the last 4 bytes, so it decodes to RepeatedLine().
Bytes RepeatedLineFrameWithoutChecksum()
{
    return {0x28, 0xB5, 0x2F, 0xFD, 0x20, 0xB4, 0xB5, 0x01, 0x00, 0xD4, 0x02, 0x41, 0x20, 0x6C, 0x69, 0x6E, 0x65,
            0x20, 0x74, 0x68, 0x61, 0x74, 0x20, 0x72, 0x65, 0x70, 0x65, 0x61, 0x74, 0x73, 0x2C, 0x20, 0x73, 0x6F,
            0x20, 0x69, 0x74, 0x73, 0x20, 0x70, 0x61, 0x72, 0x74, 0x20, 0x63, 0x6F, 0x6D, 0x70, 0x72, 0x65, 0x73,
            0x73, 0x65, 0x73, 0x2E, 0x0A, 0x01, 0x00, 0x25, 0x40, 0x4A, 0x95, 0x01};
}

// The archive of the one file "a.bin" stored as is in one part of `bytes`, laid out by hand: the writer cuts a part
// longer than kPartBytes, so it cannot make this archive for such `bytes`.
Bytes OneStoredPartImage(const Bytes& bytes)
{
    Bytes index;
    AppendLittleEndian(index, kHeaderBytes, 8);
    AppendLittleEndian(index, bytes.size(), 8); // Stored bytes.
    AppendLittleEndian(index, bytes.size(), 8); // Decoded bytes.
    AppendLittleEndian(index, 0, 1);            // Stored as is.
    AppendFileRecord(index, "a.bin", {bytes}, {0});
    Bytes image = {'G', 'E', 'P', 'A', 'K', 0, 0, 0};
    AppendLittleEndian(image, kVersion, 4); // Format version.
    AppendLittleEndian(image, 1, 4);        // Files.
    AppendLittleEndian(image, 1, 4);        // Parts.
    AppendLittleEndian(image, kHeaderBytes + bytes.size(), 8);
    AppendLittleEndian(image, index.size(), 8);
    AppendLittleEndian(image, GameEngine::Hashing::Fnv1a64(index.data(), index.size()), 8);
    image.resize(kHeaderBytes, 0); // The archive and base identities.
    image.insert(image.end(), bytes.begin(), bytes.end());
    image.insert(image.end(), index.begin(), index.end());
    return image;
}

} // namespace

// A compressed part carries its frame's content checksum: a frame without one fails its read with the file's name,
// whole and as a range, also though its bytes decode.
TEST(ContentArchive, ACompressedPartWhoseFrameHasNoContentChecksumFailsItsRead)
{
    const auto root = MakeTempDir();
    const Bytes frame = RepeatedLineFrameWithoutChecksum();
    ASSERT_EQ(frame[4], 0x20);
    const auto archive = OpenImage(root / "NoChecksum.gepak", CompressedImage(root, frame));
    ASSERT_TRUE(archive.has_value());
    ExpectReadsOfAFail(*archive);
    Bytes read;
    std::string error;
    EXPECT_FALSE(archive->ReadFile("a.bin", read, error));
    EXPECT_NE(error.find("has no content checksum"), std::string::npos) << error;
    GameEngine::ByteBuffer range;
    GameEngine::FileSystem::FileFacts facts;
    error.clear();
    EXPECT_FALSE(archive->ReadRange(archive->IndexOf("a.bin").value(), 50, 60, range, facts, error));
    EXPECT_NE(error.find("has no content checksum"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

// A compressed part is a frame of the current zstd format: a v0.5 frame (no checksum; the library decodes it) and a
// lone skippable frame fail their reads with the file's name. Both are laid out by hand, because the zstd 1.5.7 tool
// writes only the current format; the tool decodes the v0.5 frame to RepeatedLine().
TEST(ContentArchive, ACompressedPartThatIsNotAFrameOfTheCurrentFormatFailsItsRead)
{
    const auto root = MakeTempDir();
    const Bytes line = RepeatedLine();
    // Magic 0xFD2FB525, header byte 0x04, a raw block header of 180 bytes, the bytes, then an end block.
    Bytes legacy = {0x25, 0xB5, 0x2F, 0xFD, 0x04, 0x40, 0x00, 0xB4};
    legacy.insert(legacy.end(), line.begin(), line.end());
    legacy.insert(legacy.end(), {0xC0, 0x00, 0x00});
    ASSERT_EQ(legacy.size(), 191u);
    // Magic 0x184D2A50, a payload size of 4, then the payload.
    const Bytes skippable = {0x50, 0x2A, 0x4D, 0x18, 0x04, 0x00, 0x00, 0x00, 's', 'k', 'i', 'p'};
    const std::vector<std::pair<std::string, Bytes>> frames = {{"Legacy", legacy}, {"Skippable", skippable}};
    for (const auto& [name, frame] : frames)
    {
        // Byte 4 sets the bit of a current frame's checksum flag, so only the magic number tells the frame apart.
        ASSERT_NE(frame[4] & 0x04, 0) << name;
        const Bytes image = CompressedImage(root, frame);
        const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
        ASSERT_EQ(LittleEndianAt(image, index + 8, 8), frame.size()) << name;
        ASSERT_EQ(LittleEndianAt(image, index + kPartDecodedAt, 8), line.size()) << name;
        const auto archive = OpenImage(root / (name + ".gepak"), image);
        ASSERT_TRUE(archive.has_value()) << name;
        ExpectReadsOfAFail(*archive);
        Bytes read;
        std::string error;
        EXPECT_FALSE(archive->ReadFile("a.bin", read, error)) << name;
        EXPECT_NE(error.find("is not a zstd frame"), std::string::npos) << name << ": " << error;
        GameEngine::ByteBuffer range;
        GameEngine::FileSystem::FileFacts facts;
        error.clear();
        EXPECT_FALSE(archive->ReadRange(archive->IndexOf("a.bin").value(), 50, 60, range, facts, error)) << name;
        EXPECT_NE(error.find("is not a zstd frame"), std::string::npos) << name << ": " << error;
    }
    std::filesystem::remove_all(root);
}

// A compressed part is one zstd frame: a part of two frames end to end (two checked frames; a checked frame then an
// unchecked one) fails its read with the file's name, whole and as a range. The frames are the zstd 1.5.7 tool's
// `cat check.zst check.zst` and `cat check.zst in.zst` (RepeatedLineFrame, RepeatedLineFrameWithoutChecksum).
TEST(ContentArchive, ACompressedPartOfTwoFramesFailsItsRead)
{
    const auto root = MakeTempDir();
    const Bytes line = RepeatedLine();
    Bytes twice = line;
    twice.insert(twice.end(), line.begin(), line.end());
    const std::vector<std::pair<std::string, Bytes>> seconds = {
        {"TwoCheckedFrames", RepeatedLineFrame()}, {"CheckedThenUnchecked", RepeatedLineFrameWithoutChecksum()}};
    for (const auto& [name, second] : seconds)
    {
        Bytes frames = RepeatedLineFrame();
        frames.insert(frames.end(), second.begin(), second.end());
        const Bytes image = MixedImage(root, {twice}, {frames});
        const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
        ASSERT_EQ(LittleEndianAt(image, index + 8, 8), frames.size()) << name;
        ASSERT_EQ(LittleEndianAt(image, index + kPartDecodedAt, 8), twice.size()) << name;
        ASSERT_EQ(frames[4], 0x24) << name;
        const auto archive = OpenImage(root / (name + ".gepak"), image);
        ASSERT_TRUE(archive.has_value()) << name;
        ExpectReadsOfAFail(*archive);
        Bytes read;
        std::string error;
        EXPECT_FALSE(archive->ReadFile("a.bin", read, error)) << name;
        EXPECT_NE(error.find("is not one zstd frame"), std::string::npos) << name << ": " << error;
        GameEngine::ByteBuffer range;
        GameEngine::FileSystem::FileFacts facts;
        error.clear();
        EXPECT_FALSE(archive->ReadRange(archive->IndexOf("a.bin").value(), 50, 60, range, facts, error)) << name;
        EXPECT_NE(error.find("is not one zstd frame"), std::string::npos) << name << ": " << error;
    }
    std::filesystem::remove_all(root);
}

// A compressed part decodes to at least one byte and at most kPartBytes and is stored in at most kPartBytes: Open
// refuses a record that says otherwise, so a read holds at most one part in each buffer. A part stored as is may be
// longer (the writer never writes one); it opens and reads.
TEST(ContentArchive, ACompressedPartOverThePartSizeIsRefusedAtOpenAndALongerStoredPartOpens)
{
    const auto root = MakeTempDir();
    const Bytes image = CompressedImage(root, RepeatedLineFrame());
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    // The file record of "a.bin" after the one part record: path bytes, the path, flags, then its bytes.
    const std::size_t fileBytesAt = index + kPartRecordBytes + 4 + std::string_view("a.bin").size() + 4;
    ASSERT_EQ(LittleEndianAt(image, fileBytesAt, 8), RepeatedLine().size());
    // The part and its file both record 0 bytes, so only the part's lower bound refuses it.
    Bytes empty = image;
    PutLittleEndian(empty, index + kPartDecodedAt, 0, 8);
    PutLittleEndian(empty, fileBytesAt, 0, 8);
    Reseal(empty);
    const std::string emptyError = OpenError(root / "Decodes0.gepak", empty);
    EXPECT_NE(emptyError.find("is corrupt (a compressed part decodes to 0 bytes)"), std::string::npos) << emptyError;
    for (const std::uint64_t recorded : {std::uint64_t{kPartBytes}, std::uint64_t{kPartBytes} + 1})
    {
        Bytes resized = image;
        PutLittleEndian(resized, index + kPartDecodedAt, recorded, 8);
        PutLittleEndian(resized, fileBytesAt, recorded, 8);
        Reseal(resized);
        const auto file = root / ("Decodes" + std::to_string(recorded) + ".gepak");
        if (recorded == kPartBytes)
        {
            EXPECT_TRUE(OpenImage(file, resized).has_value());
            continue;
        }
        const std::string error = OpenError(file, resized);
        EXPECT_NE(error.find("decodes to " + std::to_string(recorded) + " bytes, more than the part size of " +
                             std::to_string(kPartBytes)),
                  std::string::npos)
            << error;
    }
    // The stored bytes are in the image, so the record's stored size lies inside the archive; Open reads no frame.
    for (const std::size_t stored : {std::size_t{kPartBytes}, std::size_t{kPartBytes} + 1})
    {
        const Bytes stores = CompressedImage(root, Filled(stored, 43));
        const auto file = root / ("Stores" + std::to_string(stored) + ".gepak");
        if (stored == kPartBytes)
        {
            EXPECT_TRUE(OpenImage(file, stores).has_value());
            continue;
        }
        const std::string error = OpenError(file, stores);
        EXPECT_NE(error.find("is stored in " + std::to_string(stored) + " bytes, more than the part size of " +
                             std::to_string(kPartBytes)),
                  std::string::npos)
            << error;
    }

    // Its last byte differs from its first, so a second block that read the part's start again would differ.
    const Bytes bytes = Joined({Filled(kPartBytes, 41), Filled(1, 42)});
    const auto archive = OpenImage(root / "LongStoredPart.gepak", OneStoredPartImage(bytes));
    ASSERT_TRUE(archive.has_value());
    ExpectFile(*archive, "a.bin", bytes);
    GameEngine::ByteBuffer range;
    GameEngine::FileSystem::FileFacts facts;
    std::string error;
    ASSERT_TRUE(archive->ReadRange(archive->IndexOf("a.bin").value(), kPartBytes - 10, 11, range, facts, error))
        << error;
    EXPECT_EQ(Bytes(range.Data(), range.Data() + range.Size()), Bytes(bytes.end() - 11, bytes.end()));
    // The part holds more than kPartBytes, so the byte past kPartBytes is still in it.
    std::uint8_t last = 0;
    ASSERT_TRUE(archive->ReadRangeInto(archive->IndexOf("a.bin").value(), kPartBytes, {&last, 1}, error)) << error;
    EXPECT_EQ(last, bytes.back());
    // ReadInBlocks gives the one long part in two blocks: one of kPartBytes, then the last byte.
    std::vector<std::size_t> blocks;
    Bytes inBlocks;
    const auto take = [&](std::span<const std::uint8_t> block, std::string&)
    {
        blocks.push_back(block.size());
        inBlocks.insert(inBlocks.end(), block.begin(), block.end());
        return true;
    };
    EXPECT_TRUE(archive->ReadInBlocks(archive->IndexOf("a.bin").value(), take, error)) << error;
    EXPECT_EQ(blocks, (std::vector<std::size_t>{kPartBytes, 1}));
    EXPECT_EQ(inBlocks, bytes);
    std::filesystem::remove_all(root);
}

// The ranges of a file whose parts are all full but the last, and of a file of uneven parts, read their own bytes into
// the caller's memory and into a buffer of their own: on a part's first byte, across a part's end, inside the last part,
// at the last byte and whole.
TEST(ContentArchive, ARangeReadsItsOwnBytesInAFileOfFullOrUnevenParts)
{
    const auto root = MakeTempDir();
    const std::vector<Bytes> full = {Filled(kPartBytes, 1), Filled(kPartBytes, 2), Filled(kPartBytes, 3), Filled(300, 4)};
    const std::vector<Bytes> uneven = {Filled(100, 5), Filled(kPartBytes, 6), Filled(5000, 7), Filled(300, 8)};
    ContentArchiveWriter writer;
    writer.Add("full.bin", full);
    writer.Add("uneven.bin", uneven);
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    for (const auto& [path, parts] : {std::pair{"full.bin", full}, std::pair{"uneven.bin", uneven}})
    {
        const Bytes bytes = Joined(parts);
        std::vector<std::pair<std::size_t, std::size_t>> ranges; // offset, bytes
        std::size_t partStart = 0;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i)
        {
            partStart += parts[i].size();
            ranges.emplace_back(partStart, 10);
            ranges.emplace_back(partStart - 5, 10);
        }
        ranges.emplace_back(partStart + 100, 50);
        ranges.emplace_back(bytes.size() - 1, 1);
        ranges.emplace_back(0, bytes.size());
        const std::uint32_t index = archive->IndexOf(path).value();
        for (const auto& [offset, count] : ranges)
        {
            const Bytes expected(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                 bytes.begin() + static_cast<std::ptrdiff_t>(offset + count));
            Bytes into(count);
            EXPECT_TRUE(archive->ReadRangeInto(index, offset, into, error)) << error;
            EXPECT_EQ(into, expected) << path << " from " << offset;
            GameEngine::ByteBuffer range;
            EXPECT_TRUE(archive->ReadRange(index, offset, count, range, error)) << error;
            EXPECT_EQ(Bytes(range.Data(), range.Data() + range.Size()), expected) << path << " from " << offset;
        }
    }
    std::filesystem::remove_all(root);
}

namespace
{

// The archive of one file "a.bin" that names `named` parts, the first being part 0, edited to name part 0
// more times first, `names` parts in all, and to record `bytes` as its size. The file record is last.
Bytes NamingPartZero(const Bytes& image, std::uint32_t names, std::uint64_t bytes, std::uint32_t named = 2)
{
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    const auto parts = static_cast<std::size_t>(LittleEndianAt(image, kPartCountAt, 4));
    const std::size_t fileBytes = index + parts * kPartRecordBytes + 4 + 5 + 4;
    Bytes edited = image;
    CheckRange(edited, fileBytes + 12, 0);
    edited.insert(edited.begin() + static_cast<std::ptrdiff_t>(fileBytes + 12), std::size_t{names - named} * 4, 0);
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
    // 2^31 - 1 bytes, the most one read gives, is 2047 MiB and one part one byte short of a MiB.
    ASSERT_TRUE(WriteOneFile(archive, {part, Filled(kMiB - 1, 5)}, error)) << error;
    const Bytes twoParts = ReadAll(archive);
    ASSERT_EQ(LittleEndianAt(twoParts, kPartCountAt, 4), 2u);
    ASSERT_TRUE(WriteOneFile(archive, {Bytes{1}, Bytes{1}}, error)) << error;
    const Bytes onePartOfOneByte = ReadAll(archive);

    // A part stored as is may be longer than a MiB: 32,768 parts of 2 MiB are the 64 GiB a file may hold.
    const Bytes twoMiBPart = OneStoredPartImage(Filled(2 * kMiB, 3));
    const std::vector<Bytes> atTheLimits = {NamingPartZero(twoParts, 2048, 2048 * kMiB - 1),
                                            NamingPartZero(image, 2048, 2048 * kMiB),
                                            NamingPartZero(twoMiBPart, 32768, 32768 * 2 * kMiB, 1),
                                            NamingPartZero(onePartOfOneByte, 65536, 65536)};
    for (const Bytes& edited : atTheLimits)
    {
        WriteAll(root / "Many.gepak", edited);
        EXPECT_TRUE(ContentArchive::Open(root / "Many.gepak", error).has_value()) << error;
    }

    const std::vector<std::pair<Bytes, std::string>> hostile = {
        // Its record says 2 MiB, its parts hold 4 MiB.
        {NamingPartZero(image, 4, 2 * kMiB), "hold 4194304 bytes, but its record says 2097152"},
        // 64 GiB and 2 MiB, past the most a file may hold, and the record agrees.
        {NamingPartZero(twoMiBPart, 32769, 32769 * 2 * kMiB, 1), "holds more than the 68719476736 bytes"},
        // 64 GiB and one byte: 7,361 parts of 9,335,617 bytes.
        {NamingPartZero(OneStoredPartImage(Filled(9335617, 3)), 7361, 7361 * std::uint64_t{9335617}, 1),
         "holds more than the 68719476736 bytes"},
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

    // A file the writer may compress holds at most 2^31 - 1 bytes, 2047 MiB and one part one byte short of a MiB:
    // runs of one source part, so the test holds no 2 GiB. A file stored as is is bound in the tests below.
    WriteAll(root / "part.bin", Filled(kMiB, 3));
    std::vector<GameEngine::ByteRun> atTheLimit(2047, GameEngine::ByteRun{0, kMiB});
    atTheLimit.push_back({0, kMiB - 1});
    ContentArchiveWriter writer;
    writer.AddFromSource("a.bin", root / "part.bin", std::move(atTheLimit));
    EXPECT_TRUE(writer.Write(root / "Bytes.gepak", error)) << error;
    ContentArchiveWriter moreBytes;
    moreBytes.AddFromSource("a.bin", root / "part.bin", std::vector<GameEngine::ByteRun>(2048, {0, kMiB}));
    EXPECT_FALSE(moreBytes.Write(root / "MoreBytes.gepak", error));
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
        header.at(at) = 1;
        const std::string error = OpenError(root / "Identity.gepak", header);
        EXPECT_NE(error.find("identity"), std::string::npos) << error;
    }

    // The first file record: u32 path bytes, the path, then its u32 flags.
    Bytes flags = image;
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    const auto partCount = static_cast<std::size_t>(LittleEndianAt(image, kPartCountAt, 4));
    const std::size_t record = index + partCount * kPartRecordBytes;
    flags.at(record + 4 + LittleEndianAt(image, record, 4)) = 1;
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
    // Stored as is: the test moves the parts' bytes by hand.
    ContentArchiveWriter writer;
    AddStoredAsIs(writer, "a.bin", {first}, root / "a.parts");
    AddStoredAsIs(writer, "b.bin", {second}, root / "b.parts");
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const Bytes written = ReadAll(root / "Content.gepak");
    const auto index = static_cast<std::size_t>(LittleEndianAt(written, kIndexOffsetAt, 8));
    ASSERT_EQ(index, kHeaderBytes + first.size() + second.size());

    // Header, a gap, the second part, a gap, the first part, then the index.
    Bytes image = Slice(written, 0, kHeaderBytes);
    image.resize(image.size() + 7, 0xEE);
    const std::size_t secondAt = image.size();
    image.insert(image.end(), second.begin(), second.end());
    image.resize(image.size() + 5, 0xEE);
    const std::size_t firstAt = image.size();
    image.insert(image.end(), first.begin(), first.end());
    const std::size_t newIndex = image.size();
    const Bytes records = SliceToEnd(written, index);
    image.insert(image.end(), records.begin(), records.end());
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
    CheckRange(edited, at, text.size());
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
    const std::string readsVersion = ", but this engine reads version " + std::to_string(kVersion);
    const std::vector<std::pair<Bytes, std::string>> hostile = {
        {pastTheEnd, "is truncated or has extra bytes after its index"},
        {WithText(image, 0, "GEPAX"), "is not a .gepak file"},
        {WithValue(image, kVersionAt, kVersion + 1, 4),
         "has format version " + std::to_string(kVersion + 1) + readsVersion},
        {WithValue(image, kVersionAt, kVersion - 1, 4),
         "has format version " + std::to_string(kVersion - 1) + readsVersion + "; export the game again"},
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

// ReadFile reads through the handle Open kept: a file that shrank after Open is refused, not read short, and a
// file removed after Open still reads its bytes from that handle, as SharedFileReader serves a replaced file.
TEST(ContentArchive, AReadAfterTheArchiveFileShrankIsRefusedAndAfterItWentReadsTheKeptFile)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("a.bin", {Filled(10, 1)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    ASSERT_TRUE(writer.Write(root / "Removed.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const auto removed = ContentArchive::Open(root / "Removed.gepak", error);
    ASSERT_TRUE(removed.has_value()) << error;

    Bytes image = ReadAll(root / "Content.gepak");
    image.resize(kHeaderBytes + 5);
    WriteAll(root / "Content.gepak", image);
    Bytes read;
    EXPECT_FALSE(archive->ReadFile("a.bin", read, error));
    EXPECT_NE(error.find("Content.gepak' cannot be read at the file 'a.bin'"), std::string::npos) << error;
    EXPECT_FALSE(archive->UnpackTo(root / "out", error));
    EXPECT_NE(error.find("Content.gepak' cannot be read at the file 'a.bin'"), std::string::npos) << error;

    std::filesystem::remove(root / "Removed.gepak");
    EXPECT_TRUE(removed->ReadFile("a.bin", read, error)) << error;
    EXPECT_EQ(read, Filled(10, 1));
    std::filesystem::remove_all(root);
}

// The handle goes with the archive, and an Open that fails after the file opened keeps none. Off Windows the count
// of open descriptors is the check. On Windows a MoveFileEx replace refuses a target that any handle holds.
TEST(ContentArchive, ItsHandleIsReleasedWhenTheArchiveIsDestroyedAndAfterAFailedOpen)
{
    const auto root = MakeTempDir();
    const auto file = WriteTwoPrograms(root, TwoPrograms{});
    Bytes image = ReadAll(file);
    image.resize(image.size() - 10);
    const auto truncated = root / "Truncated.gepak";
    WriteAll(truncated, image);
#ifndef _WIN32
    const int before = GameEngine::Testing::OpenDescriptorCount();
#endif
    std::string error;
    ASSERT_TRUE(ContentArchive::Open(file, error).has_value()) << error;
    EXPECT_FALSE(ContentArchive::Open(truncated, error).has_value());
#ifndef _WIN32
    EXPECT_EQ(GameEngine::Testing::OpenDescriptorCount(), before);
#endif
    for (const std::filesystem::path& held : {file, truncated})
    {
        std::filesystem::path replacement = held;
        replacement += ".new";
        WriteAll(replacement, Filled(4, 1));
        std::error_code renameError;
        std::filesystem::rename(replacement, held, renameError);
        EXPECT_FALSE(renameError) << GameEngine::PathToUtf8(held) << ": " << renameError.message();
    }
    std::filesystem::remove_all(root);
}

// A moved-from archive holds no files: a read of it is refused, not made on the handle that moved.
TEST(ContentArchive, AMovedFromArchiveRefusesARead)
{
    const auto root = MakeTempDir();
    std::string error;
    ASSERT_TRUE(WriteOneFile(root / "Content.gepak", {Filled(10, 1)}, error)) << error;
    auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const ContentArchive moved = std::move(*archive);
    Bytes read;
    error.clear();
    EXPECT_FALSE(archive->ReadFile("a.bin", read, error)); // NOLINT(bugprone-use-after-move)
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(moved.ReadFile("a.bin", read, error)) << error;
    EXPECT_EQ(read, Filled(10, 1));
    std::filesystem::remove_all(root);
}

// Bytes with no period, so a read from any other offset of the archive differs from them.
Bytes Noise(std::size_t count, std::uint32_t seed)
{
    Bytes bytes(count);
    std::uint32_t state = seed * 2654435761u + 1u;
    for (std::uint8_t& byte : bytes)
    {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(state >> 24);
    }
    return bytes;
}

// The bytes of the parts that WriteTwoPartFiles writes.
enum class PartBytes : std::uint8_t
{
    Noise,     // No period: the writer stores each part as is.
    Repeating, // Filled: the bytes repeat every 256, so the writer stores each part as a zstd frame.
};

// Writes `count` files "f<n>.bin" of two parts each, of distinct sizes and bytes of `kind`, and returns each file's
// bytes.
std::vector<Bytes> WriteTwoPartFiles(const std::filesystem::path& file, std::size_t count, PartBytes kind,
                                     std::string& error)
{
    const auto make = [kind](std::size_t bytes, std::size_t seed)
    {
        return kind == PartBytes::Noise ? Noise(bytes, static_cast<std::uint32_t>(seed))
                                        : Filled(bytes, static_cast<std::uint8_t>(seed));
    };
    ContentArchiveWriter writer;
    std::vector<Bytes> files;
    for (std::size_t n = 0; n < count; ++n)
    {
        std::vector<Bytes> parts = {make(1500 + n * 211, 2 * n + 1), make(700 + n * 97, 2 * n + 2)};
        files.push_back(Joined(parts));
        writer.Add("f" + std::to_string(n) + ".bin", std::move(parts));
    }
    return writer.Write(file, error) ? files : std::vector<Bytes>();
}

// The archive keeps the handle Open made, so its reads open no file.
TEST(ContentArchive, AThousandReadsOfThePackedFileOpenItOnce)
{
    const auto root = MakeTempDir();
    std::string error;
    const std::vector<Bytes> files = WriteTwoPartFiles(root / "Content.gepak", 4, PartBytes::Noise, error);
    ASSERT_EQ(files.size(), 4u) << error;

    GameEngine::FileOpenRecorder::Start();
    std::size_t readsThatMatched = 0;
    if (const auto archive = ContentArchive::Open(root / "Content.gepak", error))
    {
        Bytes read;
        for (std::size_t i = 0; i < 1000; ++i)
        {
            if (archive->ReadFile("f" + std::to_string(i % files.size()) + ".bin", read, error) &&
                read == files[i % files.size()])
                ++readsThatMatched;
        }
    }
    const std::vector<GameEngine::RecordedFileOpen> opened = GameEngine::FileOpenRecorder::Stop();

    EXPECT_EQ(readsThatMatched, 1000u) << error;
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_EQ(opened[0].Path, GameEngine::PathToUtf8(root / "Content.gepak"));
    EXPECT_EQ(opened[0].Opens, 1u);
    std::filesystem::remove_all(root);
}

// One job of ExpectReadsFromManyThreads: waits for `start`, then reads the files in an order of its own, each whole
// and one range of it, and adds each read that fails or differs from the file's bytes to `wrongReads`.
void ReadFilesInTheOrderOfThread(const ContentArchive& archive, const std::vector<Bytes>& files, std::size_t thread,
                                 const std::atomic<bool>& start, std::atomic<std::size_t>& wrongReads)
{
    constexpr std::size_t kReadsPerThread = 2000;
    constexpr std::size_t kRangeBytes = 300;
    while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
    Bytes read;
    GameEngine::ByteBuffer range;
    GameEngine::FileSystem::FileFacts facts;
    std::string error;
    for (std::size_t i = 0; i < kReadsPerThread; ++i)
    {
        const std::size_t n = (thread * 5 + i * (2 * thread + 1)) % files.size();
        const std::string path = "f" + std::to_string(n) + ".bin";
        if (!archive.ReadFile(path, read, error) || read != files[n])
            wrongReads.fetch_add(1, std::memory_order_relaxed);
        const std::size_t offset = (thread * 131 + i * 37) % files[n].size();
        const std::size_t bytes = std::min(files[n].size() - offset, kRangeBytes);
        const auto first = files[n].begin() + static_cast<std::ptrdiff_t>(offset);
        if (!archive.ReadRange(archive.IndexOf(path).value(), offset, bytes, range, facts, error) ||
            !std::equal(range.Data(), range.Data() + range.Size(), first, first + static_cast<std::ptrdiff_t>(bytes)))
            wrongReads.fetch_add(1, std::memory_order_relaxed);
    }
}

// Jobs on several workers read the files of `file`, whose bytes are `files`, at once. Each read names its own offset
// on the one handle, so no read moves where another reads, and the archive file opens once.
void ExpectReadsFromManyThreads(const std::filesystem::path& file, const std::vector<Bytes>& files)
{
    constexpr std::size_t kThreads = 8;
    std::string error;
    std::atomic<std::size_t> wrongReads{0};
    ::JobSystem::WorkStealingThreadPool pool(kThreads);
    GameEngine::FileOpenRecorder::Start();
    if (const auto archive = ContentArchive::Open(file, error))
    {
        std::atomic<bool> start{false};
        ::JobSystem::JobCounter counter;
        for (std::size_t t = 0; t < kThreads; ++t)
            pool.Run([&archive, &files, t, &start, &wrongReads]
                     { ReadFilesInTheOrderOfThread(*archive, files, t, start, wrongReads); },
                     counter);
        start.store(true, std::memory_order_release);
        pool.Wait(counter);
    }
    const std::vector<GameEngine::RecordedFileOpen> opened = GameEngine::FileOpenRecorder::Stop();

    EXPECT_EQ(wrongReads.load(), 0u);
    ASSERT_EQ(opened.size(), 1u) << error;
    EXPECT_EQ(opened[0].Opens, 1u);
}

// Jobs on several workers read different files of one archive at once, whose parts are stored as is.
TEST(ContentArchive, ReadsFromManyThreadsShareTheOneHandle)
{
    const auto root = MakeTempDir();
    std::string error;
    constexpr std::size_t kFiles = 16;
    const std::vector<Bytes> files = WriteTwoPartFiles(root / "Content.gepak", kFiles, PartBytes::Noise, error);
    ASSERT_EQ(files.size(), kFiles) << error;
    ExpectReadsFromManyThreads(root / "Content.gepak", files);
    std::filesystem::remove_all(root);
}

// A position read that crosses the end of the file returns the bytes before the end, and one at the end returns 0,
// not an error. On Windows the end of the file comes back as ERROR_HANDLE_EOF, which ReadAt maps to these counts.
TEST(SharedFileReader, AReadAtThatCrossesTheEndReturnsTheBytesLeftAndAReadAtTheEndReturnsZero)
{
    const auto root = MakeTempDir();
    const Bytes file = Filled(100, 5);
    WriteAll(root / "Hundred.bin", file);
    GameEngine::SharedFileReader reader(root / "Hundred.bin");
    ASSERT_TRUE(reader.IsOpen());

    Bytes read(10, 0);
    EXPECT_EQ(reader.ReadAt(95, read.data(), read.size()), 5);
    EXPECT_TRUE(std::equal(read.begin(), read.begin() + 5, file.begin() + 95));
    EXPECT_EQ(reader.ReadAt(100, read.data(), read.size()), 0);
    reader.Close();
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
    // Bodies of odd sizes above the part size, cut into three whole parts and a last part of 17 bytes or of 17 bytes
    // short of a whole part, so both write the same count of parts. A read of a whole body allocates exactly its
    // size, which the fault below denies.
    constexpr std::size_t kSmallBody = (std::size_t{3} << 20) + 17;
    constexpr std::size_t kLargeBody = (std::size_t{4} << 20) - 17;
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

    // Two heads, one whole part of the body (its whole parts hold equal bytes: Filled repeats every 256 bytes), and
    // its last part; each file reads back as its source.
    const Bytes image = ReadAll(root / "large" / "Content.gepak");
    ASSERT_GE(image.size(), kHeaderBytes);
    EXPECT_EQ(LittleEndianAt(image, kPartCountAt, 4), 4u);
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
    EXPECT_FALSE(denied) << "the writer allocated a buffer the size of a whole body";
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
        {"a.txt", Filled(10, 1)},
        {"Empty.bin", {}},
        {"sub/b.bin", Filled(5000, 2)},
        {"sub/deeper/C.bin", Filled(70, 3)},
        {"sub/long.bin", Noise(2 * kPartBytes + 17, 9)}};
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

// A range of a file of many parts (a shader program) is cut from the whole file, also across a part's end.
// The writer's parts of one program, all stored as is: a range across three of them reads in place.
TEST(ContentArchive, ARangeOfAFileOfManyStoredPartsIsThoseBytesAndARangePastItsEndFails)
{
    const auto root = MakeTempDir();
    const std::vector<Bytes> parts = {Filled(40, 1), Filled(30, 2), Filled(20, 3)};
    ContentArchiveWriter writer;
    writer.Add("program.shaderpkg", parts);
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const Bytes whole = Joined(parts);
    GameEngine::ByteBuffer read;
    GameEngine::FileSystem::FileFacts facts;
    ASSERT_TRUE(archive->ReadRange(archive->IndexOf("program.shaderpkg").value(), 35, 40, read, facts, error)) << error;
    EXPECT_EQ(Bytes(read.Data(), read.Data() + read.Size()), Bytes(whole.begin() + 35, whole.begin() + 75));
    EXPECT_EQ(facts.Size, static_cast<std::int64_t>(whole.size()));
    EXPECT_FALSE(archive->ReadRange(archive->IndexOf("program.shaderpkg").value(), 80, 11, read, facts, error));
    std::filesystem::remove_all(root);
}

// Two packed files of one size in one packed file have different facts, also when they hold the same bytes and so
// share their part: the identity holds each file's place in the index, so a read that skips on equal facts does not
// take one file for the other. Two reads of one file give equal facts.
TEST(ContentArchive, TwoPackedFilesOfOneSizeHaveDifferentFacts)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("a.bin", {Filled(16, 1)});
    writer.Add("b.bin", {Filled(16, 2)});
    writer.Add("c.bin", {Filled(16, 1)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const auto factsOf = [&archive](std::string_view path) {
        GameEngine::ByteBuffer read;
        GameEngine::FileSystem::FileFacts facts;
        std::string readError;
        EXPECT_TRUE(archive->ReadRange(archive->IndexOf(path).value(), 0, GameEngine::FileSystem::FileRead::kToEnd, read,
                                       facts, readError))
            << path << ": " << readError;
        return facts;
    };
    const GameEngine::FileSystem::FileFacts first = factsOf("a.bin");
    const GameEngine::FileSystem::FileFacts second = factsOf("b.bin");
    const GameEngine::FileSystem::FileFacts sameBytes = factsOf("c.bin");
    EXPECT_EQ(first.Size, second.Size);
    EXPECT_EQ(first.WriteTime, second.WriteTime);
    EXPECT_NE(first.Id, second.Id);
    EXPECT_NE(first, second);
    EXPECT_NE(first.Id, sameBytes.Id) << "a.bin and c.bin hold the same bytes";
    EXPECT_NE(second.Id, sameBytes.Id);
    EXPECT_EQ(factsOf("a.bin"), first) << "two reads of one file";
    EXPECT_EQ(factsOf("c.bin"), sameBytes) << "two reads of one file";
    std::filesystem::remove_all(root);
}

// A file longer than one part is written as parts of kPartBytes, the last one shorter, from bytes the writer holds
// and from a run of a source file. A file whose first whole parts hold the bytes of another's shares those parts.
TEST(ContentArchive, AFileLongerThanOnePartIsWrittenAsPartsOfOneSize)
{
    using GameEngine::FileSystem::ContentArchiveFormat::kPartBytes;
    const auto root = MakeTempDir();
    const Bytes held = Noise(3 * kPartBytes + 1000, 1);
    // Two whole parts of `held`, then 500 bytes of its own.
    const Bytes source =
        Joined({Bytes(held.begin(), held.begin() + static_cast<std::ptrdiff_t>(2 * kPartBytes)), Noise(500, 2)});
    WriteAll(root / "s.bin", source);
    ContentArchiveWriter writer;
    writer.Add("a.bin", {held});
    writer.AddFromSource("b.bin", root / "s.bin", {{0, source.size()}});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;

    // Parts 0 to 3 are a.bin's; b.bin names parts 0 and 1, then its own part 4.
    const Bytes image = ReadAll(root / "Content.gepak");
    ASSERT_EQ(LittleEndianAt(image, kPartCountAt, 4), 5u);
    const auto index = static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8));
    const std::vector<std::uint64_t> decoded = {kPartBytes, kPartBytes, kPartBytes, 1000, 500};
    for (std::size_t part = 0; part < decoded.size(); ++part)
        EXPECT_EQ(LittleEndianAt(image, index + part * kPartRecordBytes + kPartDecodedAt, 8), decoded[part]) << part;
    // A file record: path bytes, the path, flags and bytes, then the part count and a number for each part.
    std::size_t at = index + decoded.size() * kPartRecordBytes;
    const std::vector<std::pair<std::string_view, std::vector<std::uint32_t>>> files = {{"a.bin", {0, 1, 2, 3}},
                                                                                        {"b.bin", {0, 1, 4}}};
    for (const auto& [path, numbers] : files)
    {
        at += 4 + path.size() + 4 + 8;
        ASSERT_EQ(LittleEndianAt(image, at, 4), numbers.size()) << path;
        at += 4;
        for (const std::uint32_t number : numbers)
        {
            EXPECT_EQ(LittleEndianAt(image, at, 4), number) << path;
            at += 4;
        }
    }

    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    ExpectFile(*archive, "a.bin", held);
    ExpectFile(*archive, "b.bin", source);
    std::filesystem::remove_all(root);
}

namespace
{

// The parts of "a.bin" in a mixed image: 100 bytes, RepeatedLine() (180 bytes, the part a frame replaces), 120 bytes
// and 30 bytes. The file holds 430 bytes; its parts start at bytes 0, 100, 280 and 400.
std::vector<Bytes> MixedParts()
{
    return {Filled(100, 1), RepeatedLine(), Filled(120, 2), Filled(30, 3)};
}

// The `bytes` bytes of "a.bin" from byte `offset` as ReadRange gives them, or none with `error` set. The facts give
// the size of MixedParts().
std::optional<Bytes> RangeOfA(const ContentArchive& archive, std::uint64_t offset, std::uint64_t bytes,
                              std::string& error)
{
    GameEngine::ByteBuffer read;
    GameEngine::FileSystem::FileFacts facts;
    if (!archive.ReadRange(archive.IndexOf("a.bin").value(), offset, bytes, read, facts, error))
        return std::nullopt;
    EXPECT_EQ(facts.Size, static_cast<std::int64_t>(Joined(MixedParts()).size()));
    return Bytes(read.Data(), read.Data() + read.Size());
}

} // namespace

// A damaged compressed part fails only the reads that meet it: a range that ends where the part starts, or starts
// where it ends, reads the other parts; a range that meets one byte of it fails with the file's name.
TEST(ContentArchive, ARangeReadDecodesOnlyThePartsItMeets)
{
    const auto root = MakeTempDir();
    Bytes frame = RepeatedLineFrame();
    frame[kFrameLiteralAt] = 'L';
    const auto archive = OpenImage(root / "Damaged.gepak", MixedImage(root, MixedParts(), {Bytes{}, frame}));
    ASSERT_TRUE(archive.has_value());
    const Bytes whole = Joined(MixedParts());
    std::string error;
    const std::vector<std::pair<std::size_t, std::size_t>> ranges = {{0, 100}, {280, 150}, {400, 30}};
    for (const auto& [offset, bytes] : ranges)
    {
        const std::optional<Bytes> read = RangeOfA(*archive, offset, bytes, error);
        ASSERT_TRUE(read.has_value()) << offset << ": " << error;
        EXPECT_EQ(*read, Slice(whole, offset, bytes)) << offset;
    }
    for (const auto& [offset, bytes] : std::vector<std::pair<std::size_t, std::size_t>>{{99, 2}, {279, 1}, {150, 10}})
    {
        error.clear();
        EXPECT_FALSE(RangeOfA(*archive, offset, bytes, error).has_value()) << offset;
        EXPECT_NE(error.find("'a.bin'"), std::string::npos) << offset << ": " << error;
    }
    ExpectReadsOfAFail(*archive);
    std::filesystem::remove_all(root);
}

// Ranges that start and end on the boundaries between parts and inside parts, across three parts, the last byte and
// no bytes at the end, over a file of parts stored as is and a part stored as a zstd frame.
TEST(ContentArchive, ARangeAcrossPartBoundariesIsThoseBytes)
{
    const auto root = MakeTempDir();
    const auto archive =
        OpenImage(root / "Mixed.gepak", MixedImage(root, MixedParts(), {Bytes{}, RepeatedLineFrame()}));
    ASSERT_TRUE(archive.has_value());
    const Bytes whole = Joined(MixedParts());
    const std::vector<std::pair<std::size_t, std::size_t>> ranges = {
        {0, 100},   // The first part.
        {100, 180}, // The compressed part, whole.
        {280, 150}, // The last two parts.
        {50, 300},  // From inside the first part, across the compressed part, into the third.
        {150, 60},  // Inside the compressed part.
        {250, 100}, // From inside the compressed part into the third.
        {0, 430},   // The whole file.
        {429, 1},   // The last byte.
        {430, 0},   // No bytes, at the end.
    };
    std::string error;
    for (const auto& [offset, bytes] : ranges)
    {
        const std::optional<Bytes> read = RangeOfA(*archive, offset, bytes, error);
        ASSERT_TRUE(read.has_value()) << offset << " + " << bytes << ": " << error;
        EXPECT_EQ(*read, Slice(whole, offset, bytes)) << offset << " + " << bytes;
    }
    EXPECT_FALSE(RangeOfA(*archive, 430, 1, error).has_value());
    std::filesystem::remove_all(root);
}

// The writer keeps a part's zstd frame when the frame saves at least one eighth of the part: exactly one eighth is
// kept and one byte less is not, also for a part whose size is not a multiple of eight. A frame that is not smaller
// than its part is not kept, and a part of no bytes is stored as is.
TEST(ContentArchive, AFrameIsKeptOnlyWhenItSavesOneEighthOfThePart)
{
    using GameEngine::FileSystem::ContentArchiveFormat::FrameIsKept;
    EXPECT_TRUE(FrameIsKept(800, 700));
    EXPECT_FALSE(FrameIsKept(800, 701));
    EXPECT_TRUE(FrameIsKept(801, 700));  // Saves 101 bytes: 101 * 8 >= 801.
    EXPECT_FALSE(FrameIsKept(801, 701)); // Saves 100 bytes: 100 * 8 < 801.
    EXPECT_TRUE(FrameIsKept(kPartBytes, kPartBytes / 8 * 7));
    EXPECT_FALSE(FrameIsKept(kPartBytes, kPartBytes / 8 * 7 + 1));
    EXPECT_FALSE(FrameIsKept(100, 100));
    EXPECT_FALSE(FrameIsKept(100, 200));
    EXPECT_FALSE(FrameIsKept(0, 0));
}

namespace
{

// The fields of one part record of an archive image.
struct WrittenPart
{
    std::uint64_t Offset = 0;
    std::uint64_t StoredBytes = 0;
    std::uint64_t DecodedBytes = 0;
    std::uint8_t Storage = 0;
};

// The record of part `part` in `image`.
WrittenPart PartOf(const Bytes& image, std::size_t part)
{
    const std::size_t record =
        static_cast<std::size_t>(LittleEndianAt(image, kIndexOffsetAt, 8)) + part * kPartRecordBytes;
    return {LittleEndianAt(image, record, 8), LittleEndianAt(image, record + 8, 8),
            LittleEndianAt(image, record + kPartDecodedAt, 8), image.at(record + kPartStorageAt)};
}

} // namespace

// An unpack that fails at a file removes that file, so it leaves no short file; the files before it stay. Here the
// second part of the second file is damaged after Open.
TEST(ContentArchive, AnUnpackThatFailsRemovesTheFileItWasWriting)
{
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("a.bin", {Bytes(300, 1)});
    writer.Add("b.bin", {Bytes(300, 2), Bytes(300, 3)});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;

    Bytes image = ReadAll(root / "Content.gepak");
    ASSERT_EQ(LittleEndianAt(image, kPartCountAt, 4), 3u);
    const WrittenPart damaged = PartOf(image, 2);
    // A zstd frame carries a checksum, so a changed byte fails the read of its part.
    ASSERT_EQ(damaged.Storage, 1);
    ASSERT_EQ(damaged.DecodedBytes, 300u);
    image.at(static_cast<std::size_t>(damaged.Offset + damaged.StoredBytes / 2)) ^= 0xFF;
    WriteAll(root / "Content.gepak", image);
    EXPECT_FALSE(archive->UnpackTo(root / "out", error));
    EXPECT_NE(error.find("'b.bin'"), std::string::npos) << error;
    EXPECT_EQ(ReadAll(root / "out" / "a.bin"), Bytes(300, 1));
    EXPECT_FALSE(std::filesystem::exists(root / "out" / "b.bin"));
    // A folder at a file's path cannot be opened as the file, so the unpack fails there and the folder stays.
    std::filesystem::create_directories(root / "kept" / "a.bin");
    EXPECT_FALSE(archive->UnpackTo(root / "kept", error));
    EXPECT_TRUE(std::filesystem::is_directory(root / "kept" / "a.bin"));
    std::filesystem::remove_all(root);
}

// A part that its zstd frame does not make one eighth smaller is stored as is, and a part that it does is stored as
// the frame, right after the part before it. Both read back as the bytes given.
TEST(ContentArchive, APartThatDoesNotShrinkByOneEighthIsStoredAsIs)
{
    const auto root = MakeTempDir();
    const Bytes noise = Noise(4096, 7);
    const Bytes text = Filled(4096, 9);
    ContentArchiveWriter writer;
    writer.Add("noise.bin", {noise});
    writer.Add("text.bin", {text});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;

    // The parts are in the order of the sorted paths.
    const Bytes image = ReadAll(root / "Content.gepak");
    const WrittenPart asIs = PartOf(image, 0);
    EXPECT_EQ(asIs.Storage, 0);
    EXPECT_EQ(asIs.StoredBytes, noise.size());
    const WrittenPart compressed = PartOf(image, 1);
    EXPECT_EQ(compressed.Storage, 1);
    EXPECT_EQ(compressed.DecodedBytes, text.size());
    EXPECT_LE(compressed.StoredBytes, text.size() / 8 * 7);
    EXPECT_EQ(compressed.Offset, asIs.Offset + asIs.StoredBytes);
    EXPECT_EQ(LittleEndianAt(image, kIndexOffsetAt, 8), compressed.Offset + compressed.StoredBytes);

    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    ExpectFile(*archive, "noise.bin", noise);
    ExpectFile(*archive, "text.bin", text);
    std::filesystem::remove_all(root);
}

// The writer's compressed part is one zstd frame with its content checksum: the frame header sets the checksum flag,
// and the reader's checks of both pass, so the file reads back whole and as a range inside the part.
TEST(ContentArchive, AWrittenCompressedPartIsOneFrameWithItsContentChecksumAndReadsBack)
{
    const auto root = MakeTempDir();
    const Bytes text = Filled(8192, 3);
    ContentArchiveWriter writer;
    writer.Add("a.bin", {text});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;

    const Bytes image = ReadAll(root / "Content.gepak");
    const WrittenPart part = PartOf(image, 0);
    ASSERT_EQ(part.Storage, 1);
    ASSERT_EQ(part.DecodedBytes, text.size());
    const auto at = static_cast<std::size_t>(part.Offset);
    EXPECT_EQ(Slice(image, at, 4), (Bytes{0x28, 0xB5, 0x2F, 0xFD})) << "the zstd frame's magic number";
    EXPECT_NE(image.at(at + 4) & 0x04, 0) << "the content checksum flag of the frame header descriptor";

    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    ExpectFile(*archive, "a.bin", text);
    GameEngine::ByteBuffer range;
    GameEngine::FileSystem::FileFacts facts;
    ASSERT_TRUE(archive->ReadRange(archive->IndexOf("a.bin").value(), 1000, 3000, range, facts, error)) << error;
    EXPECT_EQ(Bytes(range.Data(), range.Data() + range.Size()), Slice(text, 1000, 3000));
    std::filesystem::remove_all(root);
}

// A file added to be stored as is is stored as is though its zstd frame would be smaller: the same bytes added
// without the wish are stored as the frame.
TEST(ContentArchive, AFileAddedAsStoredIsStoredAsIsThoughItWouldShrink)
{
    const auto root = MakeTempDir();
    const Bytes text = Filled(8192, 3);
    ContentArchiveWriter writer;
    AddStoredAsIs(writer, "a.bin", {text}, root / "a.parts");
    writer.Add("b.bin", {text});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;

    const Bytes image = ReadAll(root / "Content.gepak");
    ASSERT_EQ(LittleEndianAt(image, kPartCountAt, 4), 2u);
    const WrittenPart asIs = PartOf(image, 0);
    EXPECT_EQ(asIs.Storage, 0);
    EXPECT_EQ(asIs.StoredBytes, text.size());
    EXPECT_EQ(PartOf(image, 1).Storage, 1);

    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    ExpectFile(*archive, "a.bin", text);
    ExpectFile(*archive, "b.bin", text);
    std::filesystem::remove_all(root);
}

// A thread that has read a compressed part reads one again with no allocation of the read's own: the frame and a part
// that a range reads in part go into buffers the thread keeps. A whole read into a reserved buffer allocates nothing,
// and a range read allocates what the same range of a stored file allocates (the buffer and the facts it returns).
TEST(ContentArchive, AWarmThreadReadsACompressedFileWithNoAllocationOfItsOwn)
{
    const auto root = MakeTempDir();
    const Bytes text = Filled(4096, 6);
    const Bytes storedText = Filled(4096, 7);
    ContentArchiveWriter writer;
    writer.Add("compressed.bin", {text});
    AddStoredAsIs(writer, "stored.bin", {storedText}, root / "stored.parts");
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const Bytes image = ReadAll(root / "Content.gepak");
    ASSERT_EQ(LittleEndianAt(image, kPartCountAt, 4), 2u);
    ASSERT_EQ(PartOf(image, 0).Storage, 1);
    ASSERT_EQ(PartOf(image, 1).Storage, 0);
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const std::uint32_t compressed = archive->IndexOf("compressed.bin").value();
    const std::uint32_t stored = archive->IndexOf("stored.bin").value();
    GameEngine::FileSystem::FileFacts facts;

    // The warm read makes the thread's decode context, its frame buffer and its part buffer.
    GameEngine::ByteBuffer warm;
    ASSERT_TRUE(archive->ReadRange(compressed, 100, 1000, warm, facts, error)) << error;

    Bytes whole;
    whole.reserve(text.size());
    GameEngine::ByteBuffer compressedRange;
    GameEngine::ByteBuffer storedRange;
    bool read = false;
    std::uint64_t wholeAllocations = 0;
    std::uint64_t compressedRangeAllocations = 0;
    std::uint64_t storedRangeAllocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        read = archive->ReadFile("compressed.bin", whole, error);
        wholeAllocations = scope.Count();
    }
    ASSERT_TRUE(read) << error;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        read = archive->ReadRange(compressed, 2000, 1000, compressedRange, facts, error);
        compressedRangeAllocations = scope.Count();
    }
    ASSERT_TRUE(read) << error;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        read = archive->ReadRange(stored, 2000, 1000, storedRange, facts, error);
        storedRangeAllocations = scope.Count();
    }
    ASSERT_TRUE(read) << error;
    EXPECT_EQ(whole, text);
    EXPECT_EQ(Bytes(compressedRange.Data(), compressedRange.Data() + compressedRange.Size()),
              Bytes(text.begin() + 2000, text.begin() + 3000));
    EXPECT_EQ(Bytes(storedRange.Data(), storedRange.Data() + storedRange.Size()),
              Bytes(storedText.begin() + 2000, storedText.begin() + 3000));
    std::filesystem::remove_all(root);
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_GT(storedRangeAllocations, 0u) << "the count scope saw no allocation of the returned buffer";
    EXPECT_EQ(wholeAllocations, 0u);
    EXPECT_EQ(compressedRangeAllocations, storedRangeAllocations);
}

namespace
{

// The size that `operator new` gets for a std::vector of `bytes` bytes. On x86 and x64, the MSVC library aligns a
// block of 4096 bytes or more itself and asks for more bytes to do that.
constexpr std::size_t VectorRequestBytes(std::size_t bytes)
{
#if defined(_MSVC_STL_VERSION) && (defined(_M_IX86) || defined(_M_X64))
    return bytes >= std::_Big_allocation_threshold ? bytes + std::_Non_user_size : bytes;
#else
    return bytes;
#endif
}

// Writes `writer` to `file` while the `match`-th allocation of `bytes` on this thread is denied. True when the fault
// denied one; the denial ends the write.
bool WriteDenyingAllocation(const ContentArchiveWriter& writer, const std::filesystem::path& file, std::size_t bytes,
                            std::uint32_t match)
{
    GameEngine::Memory::Testing::ScopedAllocationFault fault(bytes, match,
                                                             GameEngine::Memory::Testing::FaultRepeat::Once);
    std::string error;
    try
    {
        if (!writer.Write(file, error) && !fault.Fired())
            ADD_FAILURE() << error;
    }
    catch (const std::bad_alloc&)
    {
    }
    return fault.Fired();
}

} // namespace

// The writer compresses the parts of a write through one frame buffer of the zstd bound of a part. Three different
// parts of kPartBytes go through it: a buffer made for each part is a second allocation of that size, which the fault
// denies. A fault on the first allocation of that size shows that the size is the buffer's.
TEST(ContentArchive, TheWriterCompressesThePartsOfAWriteThroughOneFrameBuffer)
{
    const std::size_t frameBufferBytes = VectorRequestBytes(ZSTD_compressBound(kPartBytes));
    const auto root = MakeTempDir();
    ContentArchiveWriter writer;
    writer.Add("noise.bin", {Noise(kPartBytes, 1), Noise(kPartBytes, 2), Noise(kPartBytes, 3)});

    const bool secondDenied = WriteDenyingAllocation(writer, root / "Content.gepak", frameBufferBytes, 2);
    const Bytes image = ReadAll(root / "Content.gepak");
    ASSERT_GE(image.size(), kHeaderBytes);
    EXPECT_EQ(LittleEndianAt(image, kPartCountAt, 4), 3u);
    const bool firstDenied = WriteDenyingAllocation(writer, root / "Control.gepak", frameBufferBytes, 1);
    const auto entries =
        std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator());
    std::filesystem::remove_all(root);
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_TRUE(firstDenied) << "the write made no allocation of the zstd bound of a part";
    EXPECT_FALSE(secondDenied) << "the write made a frame buffer for more than one part";
    EXPECT_EQ(entries, 1) << "the denied write left its temporary file beside Content.gepak";
}

// A part of no bytes between two parts is stored as is in no bytes, at the offset of the part after it. The reads walk
// over it: the whole file, a range across it, and a range of no bytes at its place.
TEST(ContentArchive, AnEmptyPartBetweenTwoPartsIsStoredInNoBytesAndTheReadsWalkOverIt)
{
    const auto root = MakeTempDir();
    const Bytes first = Filled(300, 1);
    const Bytes second = Filled(300, 2);
    ContentArchiveWriter writer;
    writer.Add("a.bin", {first, {}, second});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const Bytes image = ReadAll(root / "Content.gepak");
    ASSERT_EQ(LittleEndianAt(image, kPartCountAt, 4), 3u);
    const WrittenPart before = PartOf(image, 0);
    const WrittenPart empty = PartOf(image, 1);
    const WrittenPart after = PartOf(image, 2);
    ASSERT_EQ(before.DecodedBytes, first.size());
    ASSERT_EQ(empty.DecodedBytes, 0u);
    ASSERT_EQ(after.DecodedBytes, second.size());
    EXPECT_EQ(empty.Storage, 0);
    EXPECT_EQ(empty.StoredBytes, 0u);
    EXPECT_EQ(empty.Offset, before.Offset + before.StoredBytes);
    EXPECT_EQ(after.Offset, empty.Offset);

    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const Bytes whole = Joined({first, second});
    ExpectFile(*archive, "a.bin", whole);
    const std::uint32_t place = archive->IndexOf("a.bin").value();
    GameEngine::ByteBuffer read;
    GameEngine::FileSystem::FileFacts facts;
    ASSERT_TRUE(archive->ReadRange(place, 299, 2, read, facts, error)) << error;
    EXPECT_EQ(Bytes(read.Data(), read.Data() + read.Size()), Bytes(whole.begin() + 299, whole.begin() + 301));
    ASSERT_TRUE(archive->ReadRange(place, 300, 0, read, facts, error)) << error;
    EXPECT_EQ(read.Size(), 0u);
    std::filesystem::remove_all(root);
}

// The reads from many threads over files whose parts are zstd frames: each thread decodes with its own context and
// buffers, so no decode writes where another reads.
TEST(ContentArchive, ReadsFromManyThreadsOfCompressedFilesGiveTheirBytes)
{
    const auto root = MakeTempDir();
    std::string error;
    constexpr std::size_t kFiles = 16;
    const std::vector<Bytes> files = WriteTwoPartFiles(root / "Content.gepak", kFiles, PartBytes::Repeating, error);
    ASSERT_EQ(files.size(), kFiles) << error;
    const Bytes image = ReadAll(root / "Content.gepak");
    ASSERT_EQ(LittleEndianAt(image, kPartCountAt, 4), 2 * kFiles);
    std::size_t compressedParts = 0;
    for (std::size_t part = 0; part < 2 * kFiles; ++part)
        compressedParts += PartOf(image, part).Storage == 1 ? 1 : 0;
    ASSERT_EQ(compressedParts, 2 * kFiles);
    ExpectReadsFromManyThreads(root / "Content.gepak", files);
    std::filesystem::remove_all(root);
}

namespace
{

// What a whole read on a new thread did while the thread's `match`-th allocation of `faultBytes` was denied.
struct DeniedRead
{
    bool Read = false;
    bool Denied = false;
};

// One thread of ReadWholeOnANewThread: reads `path` into a buffer reserved for `fileBytes` with the fault armed.
void ReadWholeDenyingAllocation(const ContentArchive& archive, std::string_view path, std::size_t fileBytes,
                                std::size_t faultBytes, std::uint32_t match, DeniedRead& result)
{
    Bytes out;
    out.reserve(fileBytes);
    std::string error;
    GameEngine::Memory::Testing::ScopedAllocationFault fault(faultBytes, match,
                                                             GameEngine::Memory::Testing::FaultRepeat::Once);
    try
    {
        result.Read = archive.ReadFile(path, out, error);
    }
    catch (const std::bad_alloc&)
    {
    }
    result.Denied = fault.Fired();
}

// The first whole read of `path` on a new thread, which has no decode context and no buffers yet.
DeniedRead ReadWholeOnANewThread(const ContentArchive& archive, std::string_view path, std::size_t fileBytes,
                                 std::size_t faultBytes, std::uint32_t match)
{
    DeniedRead result;
    std::thread reader(ReadWholeDenyingAllocation, std::cref(archive), path, fileBytes, faultBytes, match,
                       std::ref(result));
    reader.join();
    return result;
}

} // namespace

// A new thread's first whole read of a compressed file decodes into the caller's buffer: it allocates the frame's
// stored size once and never the decoded size. Both sizes are under 4 KiB, where an allocation is of its exact size.
TEST(ContentArchive, AFirstWholeReadOfACompressedFileAllocatesItsFrameOnceAndNotItsDecodedBytes)
{
    const auto root = MakeTempDir();
    const Bytes text = Filled(3000, 6);
    ContentArchiveWriter writer;
    writer.Add("a.bin", {text});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    const WrittenPart part = PartOf(ReadAll(root / "Content.gepak"), 0);
    ASSERT_EQ(part.Storage, 1);
    ASSERT_LT(part.StoredBytes, text.size());
    const auto archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    const auto frameBytes = static_cast<std::size_t>(part.StoredBytes);

    const DeniedRead decoded = ReadWholeOnANewThread(*archive, "a.bin", text.size(), text.size(), 1);
    const DeniedRead firstFrame = ReadWholeOnANewThread(*archive, "a.bin", text.size(), frameBytes, 1);
    const DeniedRead secondFrame = ReadWholeOnANewThread(*archive, "a.bin", text.size(), frameBytes, 2);
    std::filesystem::remove_all(root);
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_TRUE(decoded.Read);
    EXPECT_FALSE(decoded.Denied) << "the read allocated the file's decoded size";
    EXPECT_TRUE(firstFrame.Denied) << "the read made no allocation of the frame's size";
    EXPECT_TRUE(secondFrame.Read);
    EXPECT_FALSE(secondFrame.Denied) << "the read allocated the frame's size twice";
}

namespace
{

constexpr std::uint64_t kRunMiB = std::uint64_t{1} << 20;
constexpr std::uint64_t kTwoGiB = std::uint64_t{1} << 31;
constexpr std::uint64_t kFourGiB = std::uint64_t{1} << 32;

// A file of 4 GiB and 1 MiB made of runs of a 3 MiB source, so no test writes gigabytes: zeros to 1 MiB before 2^31,
// 2 MiB of noise across 2^31, 7 bytes, zeros across 2^32, then 3 bytes. Equal parts share one stored part.
struct PastTheReadLimitFile
{
    Bytes Source;
    std::vector<GameEngine::ByteRun> Runs;
    std::uint64_t Size = 0;
};

PastTheReadLimitFile MakePastTheReadLimitFile()
{
    PastTheReadLimitFile file;
    file.Source = Bytes(kRunMiB, 0);
    const Bytes noise = Noise(2 * kRunMiB, 7);
    file.Source.insert(file.Source.end(), noise.begin(), noise.end());
    file.Runs.assign(2047, GameEngine::ByteRun{0, kRunMiB});
    file.Runs.push_back({kRunMiB, 2 * kRunMiB});
    file.Runs.push_back({kRunMiB + 5, 7});
    file.Runs.insert(file.Runs.end(), 2048, GameEngine::ByteRun{0, kRunMiB});
    file.Runs.push_back({kRunMiB + 100, 3});
    for (const GameEngine::ByteRun& run : file.Runs)
        file.Size += run.Bytes;
    return file;
}

// True when `bytes` are the bytes of `file` from byte `offset`.
bool RunsHold(const PastTheReadLimitFile& file, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    std::uint64_t runStart = 0;
    std::size_t done = 0;
    for (const GameEngine::ByteRun& run : file.Runs)
    {
        const std::uint64_t at = offset + done;
        const std::uint64_t runEnd = runStart + run.Bytes;
        if (done < bytes.size() && at < runEnd)
        {
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(runEnd - at, bytes.size() - done));
            const auto first = file.Source.begin() + static_cast<std::ptrdiff_t>(run.Offset + (at - runStart));
            const auto given = bytes.begin() + static_cast<std::ptrdiff_t>(done);
            if (!std::equal(first, first + static_cast<std::ptrdiff_t>(take), given))
                return false;
            done += take;
        }
        runStart = runEnd;
    }
    return done == bytes.size();
}

using ByteRange = std::pair<std::uint64_t, std::uint64_t>; // offset, bytes

// Reads each of `ranges` of file `index` 20 times, from `first` on, and counts the reads that fail or differ.
std::size_t WrongRangeReads(const ContentArchive& archive, const PastTheReadLimitFile& file, std::uint32_t index,
                            const std::vector<ByteRange>& ranges, std::size_t first)
{
    GameEngine::ByteBuffer read;
    GameEngine::FileSystem::FileFacts facts;
    std::string error;
    std::size_t wrong = 0;
    for (std::size_t i = 0; i < 20 * ranges.size(); ++i)
    {
        const auto& [offset, bytes] = ranges[(first + i) % ranges.size()];
        if (!archive.ReadRange(index, offset, bytes, read, facts, error) ||
            read.Size() != std::min(bytes, file.Size - offset) || !RunsHold(file, offset, {read.Data(), read.Size()}))
            ++wrong;
    }
    return wrong;
}

// The file above added stored as is as "terrain.bin", written and opened once for the tests below.
struct PastTheReadLimitArchive
{
    PastTheReadLimitFile File = MakePastTheReadLimitFile();
    std::filesystem::path Root = MakeTempDir();
    std::optional<ContentArchive> Archive;
    std::string Error;
};

class ContentArchivePastTheReadLimit : public ::testing::Test
{
public:
    static void SetUpTestSuite()
    {
        s_Shared = std::make_unique<PastTheReadLimitArchive>();
        PastTheReadLimitArchive& shared = *s_Shared;
        WriteAll(shared.Root / "source.bin", shared.File.Source);
        ContentArchiveWriter writer;
        writer.AddFromSource("terrain.bin", shared.Root / "source.bin", shared.File.Runs,
                             GameEngine::FileSystem::AddStorage::AsIs);
        if (writer.Write(shared.Root / "Content.gepak", shared.Error))
            shared.Archive = ContentArchive::Open(shared.Root / "Content.gepak", shared.Error);
    }

    static void TearDownTestSuite()
    {
        s_Shared->Archive.reset();
        std::filesystem::remove_all(s_Shared->Root);
        s_Shared.reset();
    }

protected:
    void SetUp() override { ASSERT_TRUE(s_Shared->Archive.has_value()) << s_Shared->Error; }

    static inline std::unique_ptr<PastTheReadLimitArchive> s_Shared;
};

} // namespace

// The writer takes a file stored as is up to 64 GiB. A file it may compress is read whole, so it stays within the
// most one read gives; the size never makes the writer store a file as is.
TEST_F(ContentArchivePastTheReadLimit, TheWriterBoundsAFileByItsStorageWish)
{
    EXPECT_LT(std::filesystem::file_size(s_Shared->Root / "Content.gepak"), 4 * kRunMiB);
    ContentArchiveWriter decides;
    decides.AddFromSource("terrain.bin", s_Shared->Root / "source.bin", s_Shared->File.Runs);
    std::string error;
    EXPECT_FALSE(decides.Write(s_Shared->Root / "Decides.gepak", error));
    EXPECT_NE(error.find("'terrain.bin' holds more than 2147483647 bytes; split it into smaller files, or add it "
                         "stored as is"),
              std::string::npos)
        << error;
    EXPECT_FALSE(std::filesystem::exists(s_Shared->Root / "Decides.gepak"));

    std::vector<GameEngine::ByteRun> pastTheFileLimit(65536, GameEngine::ByteRun{0, kRunMiB});
    pastTheFileLimit.push_back({0, 1});
    ContentArchiveWriter stored;
    stored.AddFromSource("terrain.bin", s_Shared->Root / "source.bin", std::move(pastTheFileLimit),
                         GameEngine::FileSystem::AddStorage::AsIs);
    EXPECT_FALSE(stored.Write(s_Shared->Root / "Stored.gepak", error));
    EXPECT_TRUE(error.ends_with("'terrain.bin' holds more than 68719476736 bytes; split it into smaller files"))
        << error;
    EXPECT_FALSE(std::filesystem::exists(s_Shared->Root / "Stored.gepak"));
}

// Ranges across every border of the file read its bytes: zeros to noise, the part at 2^31, noise to 7 bytes to zeros,
// 2^32 and the end; on this thread and on eight workers at once.
TEST_F(ContentArchivePastTheReadLimit, ItsRangesReadRightOnEveryThread)
{
    const ContentArchive& archive = *s_Shared->Archive;
    const PastTheReadLimitFile& file = s_Shared->File;
    const std::uint32_t index = archive.IndexOf("terrain.bin").value();
    const std::vector<ByteRange> ranges = {{0, 16},
                                           {kTwoGiB - kRunMiB - 3, 10},
                                           {kTwoGiB - 5, 10},
                                           {kTwoGiB + kRunMiB - 2, 12},
                                           {kTwoGiB + kRunMiB + 3, 3 * kRunMiB},
                                           {kFourGiB - 4, 8},
                                           {file.Size - 8, 8},
                                           {file.Size - 3, GameEngine::FileSystem::FileRead::kToEnd}};
    EXPECT_EQ(WrongRangeReads(archive, file, index, ranges, 0), 0u);

    constexpr std::size_t kThreads = 8;
    std::atomic<std::size_t> wrongReads{0};
    ::JobSystem::WorkStealingThreadPool pool(kThreads);
    ::JobSystem::JobCounter counter;
    for (std::size_t t = 0; t < kThreads; ++t)
        pool.Run([&archive, &file, index, &ranges, t, &wrongReads]
                 { wrongReads.fetch_add(WrongRangeReads(archive, file, index, ranges, t)); },
                 counter);
    pool.Wait(counter);
    EXPECT_EQ(wrongReads.load(), 0u);
}

// A whole read fails with the file's name and the range, before any allocation of its size: ReadFile, ReadRange to the
// end or over more than one read gives, and the game's shared reader through the mounted content.
TEST_F(ContentArchivePastTheReadLimit, AWholeReadFailsWithItsNameOnEveryRoad)
{
    const ContentArchive& archive = *s_Shared->Archive;
    const std::uint64_t size = s_Shared->File.Size;
    std::string error;
    Bytes out = {1, 2, 3};
    bool read = true;
    bool denied = false;
    {
        GameEngine::Memory::Testing::ScopedAllocationFault fault(VectorRequestBytes(static_cast<std::size_t>(size)), 1,
                                                                 GameEngine::Memory::Testing::FaultRepeat::Once);
        try
        {
            read = archive.ReadFile("terrain.bin", out, error);
        }
        catch (const std::bad_alloc&)
        {
        }
        denied = fault.Fired();
    }
    EXPECT_FALSE(read);
    EXPECT_FALSE(denied);
    EXPECT_EQ(out, (Bytes{1, 2, 3}));
    EXPECT_NE(error.find("cannot read " + std::to_string(size) + " bytes from byte 0 of the file 'terrain.bin'"),
              std::string::npos)
        << error;

    const std::uint32_t index = archive.IndexOf("terrain.bin").value();
    const std::uint64_t maxRead = GameEngine::FileSystem::ContentArchiveFormat::kMaxReadBytes;
    const std::vector<ByteRange> wholeReads = {
        {0, GameEngine::FileSystem::FileRead::kToEnd}, {0, size}, {1, maxRead + 1}};
    for (const auto& [offset, bytes] : wholeReads)
    {
        GameEngine::ByteBuffer range(3);
        GameEngine::FileSystem::FileFacts facts;
        error.clear();
        const std::uint64_t asked = bytes == GameEngine::FileSystem::FileRead::kToEnd ? size - offset : bytes;
        // A ByteBuffer asks `operator new[]` for exactly its size.
        bool rangeDenied = false;
        {
            GameEngine::Memory::Testing::ScopedAllocationFault fault(static_cast<std::size_t>(asked), 1,
                                                                     GameEngine::Memory::Testing::FaultRepeat::Once);
            try
            {
                EXPECT_FALSE(archive.ReadRange(index, offset, bytes, range, facts, error));
            }
            catch (const std::bad_alloc&)
            {
            }
            rangeDenied = fault.Fired();
        }
        EXPECT_FALSE(rangeDenied);
        EXPECT_EQ(range.Size(), 3u);
        EXPECT_EQ(facts, GameEngine::FileSystem::FileFacts{});
        EXPECT_NE(error.find("cannot read " + std::to_string(asked) + " bytes from byte " + std::to_string(offset) +
                             " of the file 'terrain.bin'"),
                  std::string::npos)
            << error;
    }

    GameEngine::FileSystem::ContentSources sources;
    ASSERT_TRUE(sources.AddArchive(s_Shared->Root / "Content.gepak", s_Shared->Root / "game", error)) << error;
    GameEngine::FileSystem::MountContent(std::move(sources));
    GameEngine::ByteBuffer shared;
    const bool sharedRead = GameEngine::ReadFileBytesShared(s_Shared->Root / "game" / "terrain.bin", shared);
    GameEngine::FileSystem::MountContent({});
    EXPECT_FALSE(sharedRead);
    EXPECT_EQ(shared.Size(), 0u);
}

// ReadInBlocks gives the whole file in order, in blocks of at most one part, through one buffer it allocates once.
TEST_F(ContentArchivePastTheReadLimit, ItReadsWholeInBlocksOfOnePartThroughOneBuffer)
{
    const ContentArchive& archive = *s_Shared->Archive;
    const PastTheReadLimitFile& file = s_Shared->File;
    std::uint64_t at = 0;
    std::size_t largest = 0;
    std::size_t wrongBlocks = 0;
    const auto take = [&](std::span<const std::uint8_t> block, std::string&)
    {
        wrongBlocks += RunsHold(file, at, block) ? 0 : 1;
        largest = std::max(largest, block.size());
        at += block.size();
        return true;
    };
    std::string error;
    bool read = false;
    std::uint64_t allocations = 0;
    bool wholeDenied = false;
    {
        // A buffer of the file's size is denied, so the read cannot pass with one.
        GameEngine::Memory::Testing::ScopedAllocationFault fault(
            VectorRequestBytes(static_cast<std::size_t>(file.Size)), 1, GameEngine::Memory::Testing::FaultRepeat::Once);
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        try
        {
            read = archive.ReadInBlocks(archive.IndexOf("terrain.bin").value(), take, error);
        }
        catch (const std::bad_alloc&)
        {
        }
        allocations = scope.Count();
        wholeDenied = fault.Fired();
    }
    EXPECT_FALSE(wholeDenied);
    EXPECT_TRUE(read) << error;
    EXPECT_EQ(at, file.Size);
    EXPECT_EQ(wrongBlocks, 0u);
    EXPECT_EQ(largest, kPartBytes);
    std::size_t calls = 0;
    // A `take` that returns false stops the read at its first block, with the error it wrote.
    const auto refuse = [&calls](std::span<const std::uint8_t>, std::string& why)
    {
        why = std::to_string(++calls);
        return false;
    };
    EXPECT_FALSE(archive.ReadInBlocks(archive.IndexOf("terrain.bin").value(), refuse, error));
    EXPECT_EQ(error, "1");
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_LE(allocations, 1u);
}
