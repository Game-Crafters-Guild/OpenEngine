#include <gtest/gtest.h>

#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentFileReader.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"
#include "CompressedPartCount.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace
{

using Bytes = std::vector<std::uint8_t>;
using GameEngine::ByteBuffer;
using GameEngine::FileSystem::ContentArchiveWriter;
using GameEngine::FileSystem::FileRead;
using GameEngine::FileSystem::ContentSources;
using GameEngine::FileSystem::FileFacts;

std::filesystem::path MakeTempDir()
{
    const auto dir = std::filesystem::temp_directory_path() /
                     ("ge_content_sources_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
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

// A few kilobytes of one line of text again and again: a file that a compressed storage makes much smaller, so a
// test of a read over the packed form also reads a file stored compressed when the packed file compresses.
Bytes RepeatedText()
{
    const std::string line = "A line of text that repeats, so its file compresses well.\n";
    Bytes bytes;
    for (int i = 0; i < 64; ++i)
        bytes.insert(bytes.end(), line.begin(), line.end());
    return bytes;
}

void WriteAll(const std::filesystem::path& file, const Bytes& bytes)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// An archive at `archiveFile` that holds `entry` with `bytes`.
void WriteArchive(const std::filesystem::path& archiveFile, const std::string& entry, const Bytes& bytes)
{
    ContentArchiveWriter writer;
    writer.Add(entry, {bytes});
    std::string error;
    ASSERT_TRUE(writer.Write(archiveFile, error)) << error;
}

// `bytes` bytes of `file` from byte `offset` through ReadRange, as a vector, with the facts the read gave.
ContentSources::Read ReadBytes(const ContentSources& sources, const std::filesystem::path& file, Bytes& out,
                               std::string& error, std::uint64_t offset = 0,
                               std::uint64_t bytes = FileRead::kToEnd, FileFacts* facts = nullptr)
{
    ByteBuffer buffer;
    FileFacts read;
    const ContentSources::Read outcome = sources.ReadRange(file, offset, bytes, buffer, read, error);
    out.assign(buffer.Data(), buffer.Data() + buffer.Size());
    if (facts != nullptr)
        *facts = read;
    return outcome;
}

// One content in two forms over the same files: loose in a folder, and packed in an archive mounted at a folder
// that holds no file. A test of a read runs over both, so a later storage of the packed form reruns it unchanged.
// The files hold one that compresses, so the packed form holds a compressed part.
struct ContentForm
{
    const char* Name = "";
    ContentSources Sources;
    std::filesystem::path Root;
};

std::vector<ContentForm> LooseAndPacked(const std::filesystem::path& root,
                                        const std::vector<std::pair<std::string, Bytes>>& files)
{
    std::vector<ContentForm> forms(2);
    forms[0].Name = "loose";
    forms[0].Root = root / "Loose";
    forms[1].Name = "packed";
    forms[1].Root = root / "Packed";
    ContentArchiveWriter writer;
    for (const auto& [entry, bytes] : files)
    {
        WriteAll(forms[0].Root / entry, bytes);
        writer.Add(entry, {bytes});
    }
    std::string error;
    EXPECT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    // The packed form reruns a read over a compressed storage only when it holds a compressed part.
    EXPECT_GE(FileSystemTests::CompressedPartCount(root / "Content.gepak"), 1u)
        << "no file of the packed form is stored compressed";
    forms[0].Sources.AddFolder(forms[0].Root);
    EXPECT_TRUE(forms[1].Sources.AddArchive(root / "Content.gepak", forms[1].Root, error)) << error;
    return forms;
}

// `sources` are the content of this process (MountContent) until the scope ends.
class ScopedMount
{
  public:
    explicit ScopedMount(ContentSources sources) { GameEngine::FileSystem::MountContent(std::move(sources)); }
    ~ScopedMount() { GameEngine::FileSystem::MountContent({}); }
    ScopedMount(const ScopedMount&) = delete;
    ScopedMount& operator=(const ScopedMount&) = delete;
};

// `file` through the two shared whole-file readers (SharedFileRead.h) reads as `expected`.
void ExpectSharedReadsGive(const std::filesystem::path& file, const Bytes& expected)
{
    ByteBuffer bytes;
    EXPECT_TRUE(GameEngine::ReadFileBytesShared(file, bytes)) << file;
    EXPECT_EQ(Bytes(bytes.Data(), bytes.Data() + bytes.Size()), expected) << file;
    std::string text;
    EXPECT_TRUE(GameEngine::ReadFileTextShared(file, text)) << file;
    EXPECT_EQ(Bytes(text.begin(), text.end()), expected) << file;
}

// The packed asset at `file` is found in the archive and reads as `expected`.
void ExpectLoads(const ContentSources& sources, const std::filesystem::path& file, const Bytes& expected)
{
    Bytes read;
    std::string error;
    EXPECT_EQ(sources.Find(file), ContentSources::Found::Archive) << file;
    EXPECT_EQ(ReadBytes(sources, file, read, error), ContentSources::Read::Done) << file << ": " << error;
    EXPECT_EQ(read, expected) << file;
}

} // namespace

// The first source that has the file serves it: a loose file listed before the archive wins, and the archive
// serves a file the folder lacks.
TEST(ContentSources, ALookupFallsThroughItsSourcesInOrder)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "Assets/.lod/a.gelod", Bytes{1, 2, 3});
    std::string error;
    ContentSources sources;
    sources.AddFolder(game);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    const auto file = game / "Assets" / ".lod" / "a.gelod";
    Bytes read;
    EXPECT_EQ(sources.Find(file), ContentSources::Found::Archive);
    EXPECT_EQ(ReadBytes(sources, file, read, error), ContentSources::Read::Done) << error;
    EXPECT_EQ(read, (Bytes{1, 2, 3}));
    EXPECT_FALSE(sources.ReadsArchivesOnly());

    WriteAll(file, Bytes{9});
    EXPECT_EQ(sources.Find(file), ContentSources::Found::Folder);
    EXPECT_EQ(ReadBytes(sources, file, read, error), ContentSources::Read::Done) << error;
    EXPECT_EQ(read, (Bytes{9}));

    ContentSources archiveFirst;
    ASSERT_TRUE(archiveFirst.AddArchive(root / "Content.gepak", game, error)) << error;
    archiveFirst.AddFolder(game);
    EXPECT_EQ(ReadBytes(archiveFirst, file, read, error), ContentSources::Read::Done) << error;
    EXPECT_EQ(read, (Bytes{1, 2, 3}));
    std::filesystem::remove_all(root);
}

// A path that no source holds under its folder is one error that names the path; a path under a source that no
// source has is a miss that names it too.
TEST(ContentSources, APathOutsideEverySourceIsOneClearError)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "a.bin", Bytes{1});
    std::string error;
    ContentSources sources;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    EXPECT_TRUE(sources.ReadsArchivesOnly());
    const auto outside = root / "Elsewhere" / "a.bin";
    WriteAll(outside, Bytes{7});
    Bytes read;
    EXPECT_EQ(sources.Find(outside), ContentSources::Found::Outside);
    EXPECT_EQ(ReadBytes(sources, outside, read, error), ContentSources::Read::Outside);
    EXPECT_TRUE(error.empty()) << error;
    error = sources.MessageFor(ContentSources::Read::Outside, outside);
    EXPECT_NE(error.find(GameEngine::PathToUtf8(outside)), std::string::npos) << error;
    EXPECT_NE(error.find("outside the game's content"), std::string::npos) << error;
    EXPECT_NE(error.find(GameEngine::PathToUtf8(game)), std::string::npos) << error;

    error.clear();
    const auto missing = game / "b.bin";
    EXPECT_EQ(sources.Find(missing), ContentSources::Found::Nowhere);
    EXPECT_EQ(ReadBytes(sources, missing, read, error), ContentSources::Read::Missing);
    EXPECT_TRUE(error.empty()) << error;
    error = sources.MessageFor(ContentSources::Read::Missing, missing);
    EXPECT_NE(error.find(GameEngine::PathToUtf8(missing)), std::string::npos) << error;
    EXPECT_NE(error.find("export the game again"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

// A path that walks out of a source's folder through ".." is not under it, also when its spelling starts there.
TEST(ContentSources, APathThatWalksOutOfItsSourceIsOutside)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "a.bin", Bytes{1});
    WriteAll(root / "a.bin", Bytes{5});
    std::string error;
    ContentSources sources;
    sources.AddFolder(game);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    const auto walksOut = game / ".." / "a.bin";
    Bytes read;
    EXPECT_EQ(sources.Find(walksOut), ContentSources::Found::Outside);
    EXPECT_EQ(ReadBytes(sources, walksOut, read, error), ContentSources::Read::Outside);
    EXPECT_TRUE(read.empty());
    std::filesystem::remove_all(root);
}

// A whole-file read gives the file's bytes and its size, the same from the loose tree and from its packed form.
TEST(ContentSources, AWholeFileReadOfAPackedAssetGivesTheLooseBytes)
{
    const auto root = MakeTempDir();
    const std::vector<std::pair<std::string, Bytes>> files = {
        {"Assets/Models/a.glb", Filled(300, 1)},
        {"Assets/b.scene", Filled(50, 9)},
        {"Assets/empty.bin", {}},
        {"Assets/notes.txt", RepeatedText()}};
    for (const ContentForm& form : LooseAndPacked(root, files))
    {
        SCOPED_TRACE(form.Name);
        for (const auto& [entry, bytes] : files)
        {
            Bytes read;
            std::string error;
            FileFacts facts;
            EXPECT_EQ(ReadBytes(form.Sources, form.Root / entry, read, error, 0, FileRead::kToEnd, &facts),
                      ContentSources::Read::Done)
                << entry << ": " << error;
            EXPECT_EQ(read, bytes) << entry;
            EXPECT_EQ(facts.Size, static_cast<std::int64_t>(bytes.size())) << entry;
        }
        // The shared readers that most asset loads call read the mounted content: the packed form's folder holds
        // no file, so each read comes from the packed file.
        const ScopedMount mounted(form.Sources);
        for (const auto& [entry, bytes] : files)
            ExpectSharedReadsGive(form.Root / entry, bytes);
    }
    std::filesystem::remove_all(root);
}

// A range is that range of the file, from the loose tree and from its packed form; a range that ends past the end
// of the file fails and names the file, also when another file's bytes follow it in the packed file.
TEST(ContentSources, ARangeOfAPackedFileIsThatRangeAndARangePastItsEndFails)
{
    const auto root = MakeTempDir();
    const std::vector<std::pair<std::string, Bytes>> files = {
        {"Assets/a.bin", Filled(120, 3)},
        {"Assets/b.bin", Filled(80, 5)},
        {"Assets/c.bin", Filled(60, 11)},
        {"Assets/notes.txt", RepeatedText()}};
    for (const ContentForm& form : LooseAndPacked(root, files))
    {
        SCOPED_TRACE(form.Name);
        for (const auto& [entry, bytes] : files)
        {
            const auto file = form.Root / entry;
            Bytes read;
            std::string error;
            FileFacts facts;
            EXPECT_EQ(ReadBytes(form.Sources, file, read, error, 7, 20, &facts), ContentSources::Read::Done) << error;
            EXPECT_EQ(read, Bytes(bytes.begin() + 7, bytes.begin() + 27)) << entry;
            EXPECT_EQ(facts.Size, static_cast<std::int64_t>(bytes.size())) << entry;
            EXPECT_EQ(ReadBytes(form.Sources, file, read, error, 40), ContentSources::Read::Done) << error;
            EXPECT_EQ(read, Bytes(bytes.begin() + 40, bytes.end())) << entry;

            error.clear();
            EXPECT_EQ(ReadBytes(form.Sources, file, read, error, bytes.size() - 10, 20), ContentSources::Read::Failed)
                << entry;
            EXPECT_NE(error.find(entry), std::string::npos) << error;
            EXPECT_EQ(ReadBytes(form.Sources, file, read, error, bytes.size() + 1), ContentSources::Read::Failed)
                << entry;
        }
    }
    std::filesystem::remove_all(root);
}

// A reader opened on a file of the packed file shares the packed file with the content: mounting the content again
// does not free it, and the reader still reads the file's bytes.
TEST(ContentSources, AReaderReadsItsPackedFileAfterTheContentIsMountedAgain)
{
    const std::filesystem::path root = MakeTempDir();
    const Bytes bytes = Filled(3000, 5);
    WriteArchive(root / "Content.gepak", "Assets/a.bin", bytes);
    ContentSources sources;
    std::string error;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", root, error)) << error;
    const std::filesystem::path file = root / "Assets" / "a.bin";
    GameEngine::FileSystem::MountContent(std::move(sources));
    ContentSources::PackedFile packed;
    ASSERT_EQ(GameEngine::FileSystem::MountedContent().Find(file, packed), ContentSources::Found::Archive);
    GameEngine::FileSystem::ContentFileReader kept(file);
    GameEngine::FileSystem::MountContent({});
    // The test's PackedFile and the reader's own hold the archive; the content holds it no more.
    ASSERT_EQ(packed.Archive.use_count(), 2) << "the packed file was freed with the content";
    Bytes read(bytes.size());
    EXPECT_EQ(kept.ReadAt(0, read.data(), read.size()), static_cast<std::int64_t>(read.size()));
    EXPECT_EQ(read, bytes);
    std::filesystem::remove_all(root);
}

// With nothing mounted (every web run, every Editor run) a lookup and a read answer Outside at once: no path text,
// no message, no memory.
TEST(ContentSources, WithNothingMountedNoSeamAsksForMemory)
{
    const ContentSources nothing;
    const std::filesystem::path file = std::filesystem::temp_directory_path() / "Game" / "Assets" / "a.bin";
    ByteBuffer out;
    FileFacts facts;
    std::string error;
    ContentSources::Read read = ContentSources::Read::Done;
    ContentSources::Found found = ContentSources::Found::Archive;
    std::uint64_t allocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        read = nothing.ReadRange(file, 0, FileRead::kToEnd, out, facts, error);
        found = nothing.Find(file);
        allocations = scope.Count();
    }
    EXPECT_EQ(read, ContentSources::Read::Outside);
    EXPECT_EQ(found, ContentSources::Found::Outside);
    EXPECT_TRUE(error.empty()) << error;
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(allocations, 0u);
}

namespace
{
// The heap allocations of this thread in the second of two calls of `call`: the first makes what a process makes once.
template <typename Call>
std::uint64_t AllocationsOfSecondCall(const Call& call)
{
    call();
    const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    call();
    return scope.Count();
}
} // namespace

// A file under the mounted packed file that it does not hold (a kind that stays loose) is read from the disk, and the
// lookup before that read builds no message: the read asks the heap for no more than one lookup and the disk read.
TEST(ContentSources, ALooseFileUnderThePackedFileAsksForNoMessageBeforeItsDiskRead)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    const auto font = game / "Fonts" / "a-font-whose-name-is-longer-than-a-short-string.ttf";
    WriteAll(font, Filled(64, 5));
    WriteArchive(root / "Content.gepak", "Assets/a.bin", Bytes{1});
    ContentSources sources;
    std::string error;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    ByteBuffer bytes;
    const std::uint64_t diskRead =
        AllocationsOfSecondCall([&] { EXPECT_TRUE(GameEngine::ReadFileBytesShared(font, bytes)); });
    std::uint64_t lookup = 0;
    std::uint64_t mountedRead = 0;
    {
        const ScopedMount mount(std::move(sources));
        lookup = AllocationsOfSecondCall(
            [&] { EXPECT_EQ(GameEngine::FileSystem::MountedContent().Find(font), ContentSources::Found::Nowhere); });
        mountedRead = AllocationsOfSecondCall([&] { EXPECT_TRUE(GameEngine::ReadFileBytesShared(font, bytes)); });
    }
    EXPECT_EQ(Bytes(bytes.Data(), bytes.Data() + bytes.Size()), Filled(64, 5));
    std::filesystem::remove_all(root);
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_LE(mountedRead, lookup + diskRead) << "lookup " << lookup << ", disk read " << diskRead;
}

// A file under the mounted packed file that neither it nor the disk holds fails at each shared reader and logs no
// line, as a failed read outside the content or with nothing mounted does: callers probe with these readers (a source
// image that the export removed), so a miss is the caller's to report.
TEST(ContentSources, AFileMissingEverywhereFailsAtTheSharedReadersAndLogsNothing)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "Assets/a.bin", Bytes{1});
    ContentSources sources;
    std::string error;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    const auto missing = game / "Assets" / "missing.bin";
    const auto outside = root / "UserData" / "settings.json";

    // The logger is the process's: the test puts back the level it found and removes its sink at the end, as
    // LogCapture.h's scoped capture does (that header is not on this target's include path). A line queued before the
    // count starts is flushed first, so it is not counted.
    const Logger::LogLevel levelOnEntry = Logger::Log::GetLogLevel();
    Logger::Log::Initialize({Logger::LogLevel::Trace, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* const callbacks = sink.get();
    Logger::Log::AddSink(std::move(sink));
    Logger::Log::Flush();
    std::atomic<int> lines{0};
    const auto callbackId = callbacks->RegisterCallback([&](const Logger::LogMessage&) { ++lines; });
    ByteBuffer bytes;
    std::string text;
    {
        const ScopedMount mount(std::move(sources));
        EXPECT_FALSE(GameEngine::ReadFileBytesShared(missing, bytes));
        EXPECT_FALSE(GameEngine::ReadFileTextShared(missing, text));
        EXPECT_FALSE(GameEngine::ReadFileBytesShared(outside, bytes));
        EXPECT_FALSE(GameEngine::ReadFileTextShared(outside, text));
    }
    EXPECT_FALSE(GameEngine::ReadFileBytesShared(missing, bytes));
    Logger::Log::Flush();
    callbacks->UnregisterCallback(callbackId);
    Logger::Log::ClearSinks();
    if (levelOnEntry == Logger::LogLevel::Off)
        Logger::Log::Shutdown();
    else
        Logger::Log::Initialize({levelOnEntry, false});
    EXPECT_EQ(lines.load(), 0) << "a miss logs no line at any level, under the content, outside it or unmounted";
    EXPECT_EQ(bytes.Size(), 0u);
    EXPECT_TRUE(text.empty());
    std::filesystem::remove_all(root);
}

// A shipped run mounts its packed file alone: a loose file placed at a packed asset's path is not read.
TEST(ContentSources, AFileBesideThePackedFileDoesNotReplaceAPackedAsset)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    WriteArchive(root / "Content.gepak", "Assets/a.bin", Bytes{1, 2, 3});
    std::string error;
    ContentSources shipped;
    ASSERT_TRUE(shipped.AddArchive(root / "Content.gepak", game, error)) << error;
    WriteAll(game / "Assets" / "a.bin", Bytes{9, 9});
    ExpectLoads(shipped, game / "Assets" / "a.bin", Bytes{1, 2, 3});

    // The same at the shared readers. A file the packed file does not hold, under the folder or outside it, reads
    // from the disk.
    WriteAll(game / "Fonts" / "loose.ttf", Bytes{4, 5});
    WriteAll(root / "Elsewhere" / "c.bin", Bytes{6});
    {
        const ScopedMount mounted(shipped);
        ExpectSharedReadsGive(game / "Assets" / "a.bin", Bytes{1, 2, 3});
        ExpectSharedReadsGive(game / "Fonts" / "loose.ttf", Bytes{4, 5});
        ExpectSharedReadsGive(root / "Elsewhere" / "c.bin", Bytes{6});
    }
    std::filesystem::remove_all(root);
}

#ifdef _WIN32
// A path in the extended-length UNC form names the share of its plain form. Text only: no share is opened.
TEST(ContentSources, AnExtendedLengthUncPathNamesItsPlainShare)
{
    EXPECT_EQ(GameEngine::FileSystem::WithoutExtendedPrefix("//?/UNC/host/share/Game"), "//host/share/Game");
}
#endif

// A packed asset loads through each spelling of its path that names the mounted folder by text: with "." and "..",
// relative to the mount's current folder, in another letter case where the volume ignores it, as given or on disk.
// No read resolves a link: a link removed after the mount changes nothing; a path through a new link is Outside.
TEST(ContentSources, APackedAssetLoadsThroughAnotherSpellingOfItsPath)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    std::filesystem::create_directories(game);
    const Bytes bytes = Filled(64, 3);
    WriteArchive(root / "Content.gepak", "Assets/a.bin", bytes);
    const auto archive = root / "Content.gepak";
    std::string error;
    {
        SCOPED_TRACE("case 1: a '.' and a '..' segment");
        ContentSources sources;
        ASSERT_TRUE(sources.AddArchive(archive, game, error)) << error;
        ExpectLoads(sources, game / "Assets" / "." / "Models" / ".." / "a.bin", bytes);
    }
    {
        SCOPED_TRACE("case 2: a relative path against the current folder of the mount");
        const auto start = std::filesystem::current_path();
        std::filesystem::current_path(root);
        ContentSources sources;
        const bool added = sources.AddArchive(archive, "Game", error);
        std::filesystem::current_path(std::filesystem::temp_directory_path());
        EXPECT_TRUE(added) << error;
        ExpectLoads(sources, std::filesystem::path("Game") / "Assets" / "a.bin", bytes);
        std::filesystem::current_path(start);
    }
    {
        SCOPED_TRACE("case 3: the folder in another letter case");
        ContentSources sources;
        ASSERT_TRUE(sources.AddArchive(archive, game, error)) << error;
        const auto otherCase = root / "GAME" / "Assets" / "a.bin";
        if constexpr (GameEngine::kDefaultVolumeLetterCase == GameEngine::PathLetterCase::Ignored)
            ExpectLoads(sources, otherCase, bytes);
        else
            EXPECT_EQ(sources.Find(otherCase), ContentSources::Found::Outside);
#ifdef _WIN32
        std::wstring drive = (game / "Assets" / "a.bin").native();
        drive[0] = static_cast<wchar_t>(std::iswupper(drive[0]) ? std::towlower(drive[0]) : std::towupper(drive[0]));
        ExpectLoads(sources, drive, bytes);
#endif
    }
    const auto link = root / "Link";
    const auto second = root / "Second";
    std::error_code linkError;
    std::filesystem::create_directory_symlink(game, link, linkError);
    if (linkError)
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "this volume makes no symbolic link (" << linkError.message() << "): cases 4 and 5 not run";
    }
    {
        SCOPED_TRACE("case 4: the folder mounted through a link");
        ContentSources sources;
        ASSERT_TRUE(sources.AddArchive(archive, link, error)) << error;
        const auto onDisk = GameEngine::FileSystem::PathAsOnDisk(game) / "Assets" / "a.bin";
        ExpectLoads(sources, link / "Assets" / "a.bin", bytes);
        ExpectLoads(sources, onDisk, bytes);

        SCOPED_TRACE("case 5: a second link that the mount never saw");
        std::filesystem::create_directory_symlink(game, second, linkError);
        ASSERT_FALSE(linkError) << linkError.message();
        const auto throughSecond = second / "Assets" / "a.bin";
        Bytes read;
        error.clear();
        EXPECT_EQ(sources.Find(throughSecond), ContentSources::Found::Outside);
        EXPECT_EQ(ReadBytes(sources, throughSecond, read, error), ContentSources::Read::Outside);
        error = sources.MessageFor(ContentSources::Read::Outside, throughSecond);
        EXPECT_NE(error.find(GameEngine::PathToUtf8(throughSecond)), std::string::npos) << error;
        EXPECT_NE(error.find(GameEngine::PathToUtf8(link) + "'"), std::string::npos) << error;
        const std::string gameOnDisk = GameEngine::PathToUtf8(GameEngine::FileSystem::PathAsOnDisk(game));
        EXPECT_NE(error.find(gameOnDisk + "'"), std::string::npos) << error;

        SCOPED_TRACE("case 4: after the link is removed");
        std::filesystem::remove(link);
        ExpectLoads(sources, onDisk, bytes);
        ExpectLoads(sources, link / "Assets" / "a.bin", bytes);
    }
    std::filesystem::remove_all(root);
}

// The files under a folder of the packed file are listed from its index, with no loose file on disk: at any depth, in
// the caller's spelling, and none of a neighbor folder. A folder the packed file lacks, or outside it, lists nothing.
TEST(ContentSources, TheFilesUnderAFolderOfThePackedFileAreListedWithNoDiskCall)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    std::filesystem::create_directories(game);
    WriteAll(root / "Elsewhere" / "e.bin", Bytes{1});
    ContentArchiveWriter writer;
    for (const char* entry : {"Assets/Shaders/a.spv", "Assets/Shaders/Graph/Nodes/n.glsl", "Assets/Shaders.bak/x.spv",
                              "Assets/Shaders-old/x.spv", "Assets/Shaders0/y.spv", "Assets/ShadersExtra/y.spv",
                              "Assets/Other/z.bin"})
        writer.Add(entry, {Bytes{1}});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    ContentSources sources;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;

    const auto shaders = game / "Assets" / "Shaders";
    ASSERT_FALSE(std::filesystem::exists(shaders));
    using Paths = std::vector<std::filesystem::path>;
    const GameEngine::FileSystem::NoFileIoScope noDiskCall;
    // In the archive's key order: letter case ignored, so "a.spv" sorts before "Graph".
    EXPECT_EQ(sources.ArchiveFilesUnder(shaders), (Paths{shaders / "a.spv", shaders / "Graph" / "Nodes" / "n.glsl"}));
    EXPECT_EQ(sources.ArchiveFilesUnder(game / "Assets" / "Shaders" / "Graph" / ""),
              (Paths{shaders / "Graph" / "Nodes" / "n.glsl"}));
    EXPECT_EQ(sources.ArchiveFilesUnder(game).size(), 7u);
    EXPECT_TRUE(sources.ArchiveFilesUnder(game / "Assets" / "Missing").empty());
    EXPECT_TRUE(sources.ArchiveFilesUnder(root / "Elsewhere").empty());
    EXPECT_TRUE(ContentSources().ArchiveFilesUnder(shaders).empty());

    const auto otherCase = game / "assets" / "SHADERS";
    EXPECT_EQ(sources.ArchiveFilesUnder(otherCase),
              (Paths{otherCase / "a.spv", otherCase / "Graph" / "Nodes" / "n.glsl"}));
    std::filesystem::remove_all(root);
}

// A path that two packed files hold is listed once, as Find finds it once. A loose file under a folder source is not
// listed: the listing reads the packed files only.
TEST(ContentSources, APathThatTwoPackedFilesHoldIsListedOnceAndALooseFileIsNot)
{
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    const auto shaders = game / "Assets" / "Shaders";
    WriteAll(shaders / "Includes" / "loose.glsl", Bytes{3});
    WriteArchive(root / "First.gepak", "Assets/Shaders/a.spv", Bytes{1});
    WriteArchive(root / "Second.gepak", "Assets/Shaders/a.spv", Bytes{2});
    std::string error;
    ContentSources sources;
    sources.AddFolder(game);
    ASSERT_TRUE(sources.AddArchive(root / "First.gepak", game, error)) << error;
    ASSERT_TRUE(sources.AddArchive(root / "Second.gepak", game, error)) << error;
    EXPECT_EQ(sources.Find(shaders / "a.spv"), ContentSources::Found::Archive);
    EXPECT_EQ(sources.ArchiveFilesUnder(shaders), (std::vector<std::filesystem::path>{shaders / "a.spv"}));
    // A third packed file, mounted after the first, holds the path in other letters: one path on every volume, as Find
    // finds one (a packed file's keys ignore ASCII letter case), in the first source's spelling.
    WriteArchive(root / "Third.gepak", "Assets/Shaders/A.SPV", Bytes{4});
    ContentSources third;
    ASSERT_TRUE(third.AddArchive(root / "First.gepak", game, error)) << error;
    ASSERT_TRUE(third.AddArchive(root / "Third.gepak", game, error)) << error;
    EXPECT_EQ(third.ArchiveFilesUnder(shaders), (std::vector<std::filesystem::path>{shaders / "a.spv"}));
    std::filesystem::remove_all(root);
}

// The file form finds a packed file with no loose file, a loose file under a folder source, a loose file under an
// archive source's folder that the packed file does not hold, and a file on disk outside every source; a directory is
// not a file.
TEST(ContentSources, AFileIsFoundInThePackedFileUnderAFolderSourceOrOnDiskAndADirectoryIsNot)
{
    using GameEngine::FileSystem::ContentOrDiskHasFile;
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    const auto loose = root / "Loose";
    const auto elsewhere = root / "Elsewhere";
    WriteAll(loose / "Assets" / "loose.txt", Bytes{2});
    std::filesystem::create_directories(loose / "Assets" / "Folder");
    WriteAll(elsewhere / "outside.txt", Bytes{3});
    std::filesystem::create_directories(elsewhere / "Folder");
    WriteAll(game / "Assets" / "beside.txt", Bytes{4});
    WriteArchive(root / "Content.gepak", "Assets/packed.txt", Bytes{1});
    std::string error;
    ContentSources sources;
    sources.AddFolder(loose);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    {
        const ScopedMount mount(std::move(sources));
        EXPECT_TRUE(ContentOrDiskHasFile(game / "Assets" / "packed.txt"));
        EXPECT_TRUE(ContentOrDiskHasFile(loose / "Assets" / "loose.txt"));
        EXPECT_TRUE(ContentOrDiskHasFile(game / "Assets" / "beside.txt"));
        EXPECT_TRUE(ContentOrDiskHasFile(elsewhere / "outside.txt"));
        EXPECT_FALSE(ContentOrDiskHasFile(elsewhere / "Folder"));
        EXPECT_FALSE(ContentOrDiskHasFile(loose / "Assets" / "Folder"));
        EXPECT_FALSE(ContentOrDiskHasFile(game / "Assets" / "missing.txt"));
        EXPECT_FALSE(ContentOrDiskHasFile(elsewhere / "missing.txt"));
    }
    std::filesystem::remove_all(root);
}

// The folder form finds a folder that the packed file has a file under, at any depth, also when neighbors such as
// "Shaders.bak" sort before it, and a directory on disk. A folder with no file under it is not found, nor one whose
// name only begins another folder's name.
TEST(ContentSources, AFolderIsFoundWhenThePackedFileHasAFileUnderItOrTheDiskHasIt)
{
    using GameEngine::FileSystem::ContentOrDiskHasFolder;
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    const auto elsewhere = root / "Elsewhere";
    std::filesystem::create_directories(elsewhere / "Folder");
    ContentArchiveWriter writer;
    for (const char* entry : {"Assets/Shaders.bak/x.spv", "Assets/Shaders-old/y.spv", "Assets/Shaders/Graph/n.glsl",
                              "Assets/Shaders0/x.spv", "Assets/ShadersExtra/y.spv", "Assets/MaterialsExtra/m.bin",
                              "Assets/Other/z.bin"})
        writer.Add(entry, {Bytes{1}});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    // A second packed file at the same folder alone holds a folder.
    WriteArchive(root / "Second.gepak", "Assets/Second/s.bin", Bytes{2});
    ContentSources sources;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    ASSERT_TRUE(sources.AddArchive(root / "Second.gepak", game, error)) << error;
    {
        const ScopedMount mount(std::move(sources));
        EXPECT_TRUE(ContentOrDiskHasFolder(game / "Assets" / "Second"));
        EXPECT_TRUE(ContentOrDiskHasFolder(game / "Assets" / "Shaders"));
        EXPECT_TRUE(ContentOrDiskHasFolder(game / "Assets" / "Shaders" / "Graph" / ""));
        EXPECT_TRUE(ContentOrDiskHasFolder(game));
        EXPECT_FALSE(ContentOrDiskHasFolder(game / "Assets" / "Materials"));
        EXPECT_FALSE(ContentOrDiskHasFolder(game / "Assets" / "Missing"));
        EXPECT_FALSE(ContentOrDiskHasFolder(game / "Assets" / "Shaders" / "Graph" / "n.glsl"));
        EXPECT_TRUE(ContentOrDiskHasFolder(elsewhere / "Folder"));
        EXPECT_FALSE(ContentOrDiskHasFolder(elsewhere / "Missing"));
    }
    std::filesystem::remove_all(root);
}

// The entry form answers for a path that may name a file or a folder: a packed file, a folder that only the packed
// file holds, a loose file and a loose folder (under a folder source or outside every source) are found; a folder
// whose name only begins another's, and a path with nothing there, are not.
TEST(ContentSources, AnEntryIsAFileOrAFolderInThePackedFileOrOnDisk)
{
    using GameEngine::FileSystem::ContentOrDiskHasEntry;
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    const auto loose = root / "Loose";
    const auto elsewhere = root / "Elsewhere";
    WriteAll(loose / "Assets" / "loose.txt", Bytes{2});
    std::filesystem::create_directories(loose / "Assets" / "Folder");
    WriteAll(elsewhere / "outside.txt", Bytes{3});
    std::filesystem::create_directories(elsewhere / "Folder");
    ContentArchiveWriter writer;
    for (const char* entry : {"Assets/packed.txt", "Assets/Shaders/Adapters/a.glsl", "Assets/MaterialsExtra/b.glsl"})
        writer.Add(entry, {Bytes{1}});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    ContentSources sources;
    sources.AddFolder(loose);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    {
        const ScopedMount mount(std::move(sources));
        EXPECT_TRUE(ContentOrDiskHasEntry(game / "Assets" / "packed.txt"));
        EXPECT_TRUE(ContentOrDiskHasEntry(game / "Assets" / "Shaders"));
        EXPECT_TRUE(ContentOrDiskHasEntry(loose / "Assets" / "loose.txt"));
        EXPECT_TRUE(ContentOrDiskHasEntry(elsewhere / "outside.txt"));
        EXPECT_TRUE(ContentOrDiskHasEntry(loose / "Assets" / "Folder"));
        EXPECT_TRUE(ContentOrDiskHasEntry(elsewhere / "Folder"));
        EXPECT_FALSE(ContentOrDiskHasEntry(game / "Assets" / "Shader"));
        EXPECT_FALSE(ContentOrDiskHasEntry(game / "Assets" / "Materials"));
        EXPECT_FALSE(ContentOrDiskHasEntry(game / "Assets" / "Missing"));
        EXPECT_FALSE(ContentOrDiskHasEntry(elsewhere / "missing.txt"));
    }
    std::filesystem::remove_all(root);
}

// A folder's listing merges the disk and the packed file: each list in name order, ASCII letter case ignored; a name
// that both give is listed once, as the disk spells it; a folder only the packed file holds is listed; a folder that
// neither has lists nothing.
TEST(ContentSources, AFolderListsItsFilesAndFoldersFromTheDiskAndThePackedFileOnce)
{
    using GameEngine::FileSystem::ListContentOrDiskFolder;
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    const auto textures = game / "Assets" / "Textures";
    WriteAll(textures / "b.png", Bytes{1});
    WriteAll(textures / "Shared.png", Bytes{1});
    WriteAll(textures / "Sub" / "x.png", Bytes{1});
    ContentArchiveWriter writer;
    for (const char* entry : {"Assets/Textures/a.png", "Assets/Textures/SHARED.png", "Assets/Textures/c.png",
                              "Assets/Textures/Sub/y.png", "Assets/Textures/Deep/z/w.png", "Assets/Other/o.png"})
        writer.Add(entry, {Bytes{2}});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    ContentSources sources;
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    {
        const ScopedMount mount(std::move(sources));
        using Paths = std::vector<std::filesystem::path>;
        const auto listing = ListContentOrDiskFolder(textures);
        EXPECT_EQ(listing.Files, (Paths{textures / "a.png", textures / "b.png", textures / "c.png", textures / "Shared.png"}));
        EXPECT_EQ(listing.Folders, (Paths{textures / "Deep", textures / "Sub"}));
        const auto missing = ListContentOrDiskFolder(textures / "Missing");
        EXPECT_TRUE(missing.Files.empty());
        EXPECT_TRUE(missing.Folders.empty());
    }
    std::filesystem::remove_all(root);
}

// Two packed files at one folder: a name that both give is listed once, as the first spells it.
TEST(ContentSources, AFolderListsANameThatTwoPackedFilesGiveOnce)
{
    using GameEngine::FileSystem::ListContentOrDiskFolder;
    const auto root = MakeTempDir();
    const auto game = root / "Game";
    const auto textures = game / "Assets" / "Textures";
    const std::vector<std::vector<const char*>> packs = {
        {"Assets/Textures/Moss.png", "Assets/Textures/Sub/a.png"},
        {"Assets/Textures/MOSS.png", "Assets/Textures/sub/b.png", "Assets/Textures/z.png"}};
    ContentSources sources;
    for (std::size_t index = 0; index < packs.size(); ++index)
    {
        ContentArchiveWriter writer;
        for (const char* entry : packs[index])
            writer.Add(entry, {Bytes{1}});
        const auto file = root / ("Pack" + std::to_string(index) + ".gepak");
        std::string error;
        ASSERT_TRUE(writer.Write(file, error)) << error;
        ASSERT_TRUE(sources.AddArchive(file, game, error)) << error;
    }
    {
        const ScopedMount mount(std::move(sources));
        using Paths = std::vector<std::filesystem::path>;
        const auto listing = ListContentOrDiskFolder(textures);
        EXPECT_EQ(listing.Files, (Paths{textures / "Moss.png", textures / "z.png"}));
        EXPECT_EQ(listing.Folders, (Paths{textures / "Sub"}));
    }
    std::filesystem::remove_all(root);
}
