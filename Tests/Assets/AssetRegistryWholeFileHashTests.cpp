// AssetRegistry::TryGetWholeFileHash: a project file's whole-file hash comes from the registry's memo
// while its size, write time and file id stay the same, also in the next session.

#include <gtest/gtest.h>

#include "Assets/AssetRegistry.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "InPlaceFileRewrite.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "ScopedFileRangeHold.h"
#include "ScopedShippedContent.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

void WriteText(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

std::span<const uint8_t> BytesOf(const std::string& text)
{
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

std::optional<uint64_t> HashOf(const std::string& text)
{
    return Hashing::Fnv1a64(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

class AssetRegistryWholeFileHash : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_whole_file_hash");
        std::filesystem::create_directories(m_Root);
        m_File = m_Root / "leaf.txt";
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    // Opens the project, scans it, returns the whole-file hash of m_File and shuts down, which writes
    // the snapshot.
    std::optional<uint64_t> HashInSession()
    {
        AssetRegistry registry;
        EXPECT_TRUE(registry.Initialize(m_Root, &m_Pool));
        // Registration refreshes a known file's fingerprint row, so only the first session registers.
        if (registry.GetAssetGUID(m_File).IsNull())
        {
            EXPECT_TRUE(registry.RegisterAsset(m_File));
        }
        (void)registry.ScanDirectoryAsync(m_Root, true).get();
        const std::optional<uint64_t> hash = registry.TryGetWholeFileHash(m_File);
        registry.Shutdown();
        return hash;
    }

    JobSystem::WorkStealingThreadPool m_Pool{2};
    std::filesystem::path m_Root;
    std::filesystem::path m_File;
};

} // namespace

TEST_F(AssetRegistryWholeFileHash, AChangedFileIsHashedOnceAndKeptForTheNextSession)
{
    WriteText(m_File, "first bytes");
    EXPECT_EQ(HashInSession(), HashOf("first bytes"));

    // The same size and file id: only the write time shows the change.
    WriteText(m_File, "other bytes");
    std::filesystem::last_write_time(m_File, std::filesystem::last_write_time(m_File) + std::chrono::seconds(2));
    {
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
        (void)registry.ScanDirectoryAsync(m_Root, true).get();
        EXPECT_EQ(registry.TryGetWholeFileHash(m_File), HashOf("other bytes"));
        TestUtils::RewriteKeepingSizeTimeAndId(m_File, BytesOf("unread byte"));
        EXPECT_EQ(registry.TryGetWholeFileHash(m_File), HashOf("other bytes")) << "the file was read again";
        registry.Shutdown();
    }
    EXPECT_EQ(HashInSession(), HashOf("other bytes")) << "the next session did not keep the hash";
}

// A file that replaced it keeps its size and write time but not its file id (an APFS clone of a project does
// the same, with the same bytes). The scan skips such a file, so the hash reads it and refreshes the fingerprint.
TEST_F(AssetRegistryWholeFileHash, AFileWithANewIdentityIsHashedOnceAcrossSessions)
{
    WriteText(m_File, "same bytes");
    EXPECT_EQ(HashInSession(), HashOf("same bytes"));

    const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(m_File);
    const std::filesystem::path copy = m_Root / "leaf.copy";
    WriteText(copy, "diff bytes");
    std::filesystem::remove(m_File);
    std::filesystem::rename(copy, m_File);
    std::filesystem::last_write_time(m_File, writeTime);
    EXPECT_EQ(HashInSession(), HashOf("diff bytes")) << "a new file id was not read";

    TestUtils::RewriteKeepingSizeTimeAndId(m_File, BytesOf("unread mut"));
    EXPECT_EQ(HashInSession(), HashOf("diff bytes")) << "the new file id was not recorded";
}

TEST_F(AssetRegistryWholeFileHash, AFileOutsideTheProjectIsHashedOnEveryCall)
{
    const std::filesystem::path outside = TestUtils::MakeUniqueTempDirectory("ge_whole_file_hash_outside");
    std::filesystem::create_directories(outside);
    const std::filesystem::path file = outside / "leaf.txt";
    WriteText(file, "first bytes");
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
    EXPECT_EQ(registry.TryGetWholeFileHash(file), HashOf("first bytes"));
    TestUtils::RewriteKeepingSizeTimeAndId(file, BytesOf("other bytes"));
    EXPECT_EQ(registry.TryGetWholeFileHash(file), HashOf("other bytes"));
    registry.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(outside, ec);
}

// A file that only the packed file holds, in the project and outside it, hashes to the hash of its bytes read loose.
// The bytes span more than one disk chunk.
TEST_F(AssetRegistryWholeFileHash, AFileThatOnlyThePackedFileHoldsIsHashedFromIt)
{
    std::string text;
    for (int i = 0; i < 150000; ++i)
        text.push_back(static_cast<char>('a' + i % 23));
    const std::vector<uint8_t> bytes(text.begin(), text.end());
    WriteText(m_File, text);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
    ASSERT_EQ(registry.TryGetWholeFileHash(m_File), HashOf(text)) << "the loose file";
    std::filesystem::remove(m_File);
    const std::filesystem::path pack = TestUtils::MakeUniqueTempDirectory("ge_whole_file_hash_pack");
    std::filesystem::create_directories(pack);
    {
        const FileSystem::ScopedShippedContent content(pack / "Project.gepak", m_Root, {{"leaf.txt", bytes}});
        EXPECT_EQ(registry.TryGetWholeFileHash(m_File), HashOf(text)) << "a project file";
    }
    {
        const FileSystem::ScopedShippedContent content(pack / "Outside.gepak", pack / "Game", {{"leaf.txt", bytes}});
        EXPECT_EQ(registry.TryGetWholeFileHash(pack / "Game" / "leaf.txt"), HashOf(text)) << "a file outside the project";
    }
    registry.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(pack, ec);
}

// A file replaced after its hash was taken: the scan records the new fingerprint, so Shutdown drops the old
// hash and the next session reads the file.
TEST_F(AssetRegistryWholeFileHash, AFileReplacedAfterItsHashIsReadInTheNextSession)
{
    WriteText(m_File, "first bytes");
    EXPECT_EQ(HashInSession(), HashOf("first bytes"));
    {
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
        EXPECT_EQ(registry.TryGetWholeFileHash(m_File), HashOf("first bytes"));
        WriteText(m_Root / "leaf.new", "second, longer bytes");
        std::filesystem::rename(m_Root / "leaf.new", m_File);
        (void)registry.ScanDirectoryAsync(m_Root, true).get();
        registry.Shutdown();
    }
    EXPECT_EQ(HashInSession(), HashOf("second, longer bytes")) << "Shutdown kept the hash of the old bytes";
}

namespace
{

// Bytes that differ at each place where a fingerprint samples.
void WriteCountingBytes(const std::filesystem::path& path, size_t size)
{
    std::vector<char> bytes(size);
    for (size_t i = 0; i < size; ++i)
        bytes[i] = static_cast<char>((i * 31 + i / 4096) & 0xFF);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// Reads the ranges of HashSamples as a load step gets them, and folds them.
std::string StepFingerprint(const std::filesystem::path& path, int64_t prefixFormMaxFileBytes)
{
    using AssetCore::SnapshotFingerprint;
    const int64_t size = static_cast<int64_t>(std::filesystem::file_size(path));
    std::ifstream in(path, std::ios::binary);
    std::vector<std::vector<uint8_t>> bytes;
    for (const SnapshotFingerprint::Sample& sample : SnapshotFingerprint::HashSamples(size, prefixFormMaxFileBytes))
    {
        std::vector<uint8_t>& read = bytes.emplace_back(sample.Bytes);
        in.seekg(static_cast<std::streamoff>(sample.Offset));
        in.read(reinterpret_cast<char*>(read.data()), static_cast<std::streamsize>(read.size()));
    }
    const std::vector<std::span<const uint8_t>> samples(bytes.begin(), bytes.end());
    return SnapshotFingerprint::FoldHash(size, prefixFormMaxFileBytes, samples);
}

} // namespace

// The scan saves the fingerprint in the cache, so its value is a saved format. A load step folds the samples that it
// read; when its fingerprint is not the scan's, the next scan hashes the file again. Each form and the boundary: the
// prefix (100 KiB), the last file of the prefix form (256 KiB) and the five samples (1 MiB).
TEST_F(AssetRegistryWholeFileHash, TheSavedFingerprintKeepsItsValueAndEqualsTheStepFingerprint)
{
    struct KnownFingerprint
    {
        size_t Size;
        std::string Fingerprint;
    };
    // Known answers for the bytes of WriteCountingBytes. A change of the sample plan or of the fold changes them.
    const KnownFingerprint known[] = {{size_t{100} * 1024, "D2EF2D069CEC785C"},
                                      {size_t{256} * 1024, "9449D3CA7C9C60E1"},
                                      {size_t{1024} * 1024, "4761DCB4F910BC12"}};
    for (const KnownFingerprint& file : known)
    {
        m_File = m_Root / ("sample-" + std::to_string(file.Size) + ".txt");
        WriteCountingBytes(m_File, file.Size);
        (void)HashInSession();
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
        const std::optional<AssetRegistry::WholeFileRecord> record = registry.FindWholeFileRecord(m_File);
        registry.Shutdown();
        ASSERT_TRUE(record) << "no record for " << file.Size << " bytes";
        EXPECT_EQ(record->Fingerprint, file.Fingerprint) << file.Size << " bytes";
        EXPECT_EQ(record->Fingerprint,
                  StepFingerprint(m_File, AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes))
            << file.Size << " bytes";
    }
}

#if defined(_WIN32)
// Another program denies the reads of the second half. The first of the five samples reads, the last ones do not.
TEST_F(AssetRegistryWholeFileHash, AFileThatRefusesAReadHasNoFingerprint)
{
    using AssetCore::SnapshotFingerprint;
    constexpr size_t kBytes = size_t{2} * 1024 * 1024;
    WriteCountingBytes(m_File, kBytes);
    const TestUtils::ScopedFileRangeHold hold(m_File, kBytes / 2, TestUtils::HeldAccess::ReadAndWrite);
    ASSERT_TRUE(hold.IsHeld());
    EXPECT_EQ(SnapshotFingerprint::ReadHash(m_File, static_cast<int64_t>(kBytes),
                                            SnapshotFingerprint::kScanPrefixFormMaxFileBytes),
              "");
}
#endif

// Two hashes of a file that was replaced twice in one session queue two rows. Shutdown writes them in order, so the
// next session loads the facts of the file on the disk.
TEST_F(AssetRegistryWholeFileHash, TheNewestQueuedRowIsWrittenAtShutdown)
{
    WriteText(m_File, "same bytes");
    (void)HashInSession();
    const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(m_File);
    AssetRegistry first;
    ASSERT_TRUE(first.Initialize(m_Root, &m_Pool));
    (void)first.ScanDirectoryAsync(m_Root, true).get();
    for (const std::string& text : {std::string("diff bytes"), std::string("last bytes")})
    {
        // A new file of the same size and write time: only its file id differs.
        WriteText(m_Root / "leaf.copy", text);
        std::filesystem::remove(m_File);
        std::filesystem::rename(m_Root / "leaf.copy", m_File);
        std::filesystem::last_write_time(m_File, writeTime);
        EXPECT_EQ(first.TryGetWholeFileHash(m_File), HashOf(text));
    }
    first.Shutdown();

    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
    const std::optional<AssetRegistry::WholeFileRecord> record = registry.FindWholeFileRecord(m_File);
    registry.Shutdown();
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(m_File);
    ASSERT_TRUE(record && facts);
    EXPECT_TRUE(record->Facts == *facts) << "Shutdown wrote an older queued row last: recorded file id "
                                         << record->Facts.Id << ", file id on the disk " << facts->Id;
    EXPECT_EQ(record->Fingerprint, StepFingerprint(m_File, AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes));
}

// The hash of a file with a new file id queues a refreshed row for Shutdown. A scan that then sees a longer file
// writes its own row, and Shutdown keeps it: the next session loads the facts of the file on the disk.
TEST_F(AssetRegistryWholeFileHash, AQueuedRowDoesNotReplaceANewerScanRow)
{
    WriteText(m_File, "same bytes");
    (void)HashInSession();
    const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(m_File);
    WriteText(m_Root / "leaf.copy", "diff bytes");
    std::filesystem::remove(m_File);
    std::filesystem::rename(m_Root / "leaf.copy", m_File);
    std::filesystem::last_write_time(m_File, writeTime);
    {
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
        (void)registry.ScanDirectoryAsync(m_Root, true).get();
        EXPECT_EQ(registry.TryGetWholeFileHash(m_File), HashOf("diff bytes"));
        WriteText(m_Root / "leaf.new", "third, longer bytes");
        std::filesystem::rename(m_Root / "leaf.new", m_File);
        (void)registry.ScanDirectoryAsync(m_Root, true).get();
        registry.Shutdown();
    }
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &m_Pool));
    const std::optional<AssetRegistry::WholeFileRecord> record = registry.FindWholeFileRecord(m_File);
    registry.Shutdown();
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(m_File);
    ASSERT_TRUE(record && facts);
    EXPECT_TRUE(record->Facts == *facts) << "Shutdown wrote the queued row over the scan's row: recorded size "
                                         << record->Facts.Size << ", size on the disk " << facts->Size;
    EXPECT_EQ(record->Fingerprint, StepFingerprint(m_File, AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes));
}

// A path spelled through a link to the project from outside every source root: GetAssetGUID walks the link on the
// disk and finds the asset, FindRegisteredGuid reads only the path map and does not.
TEST_F(AssetRegistryWholeFileHash, FindRegisteredGuidTouchesNoDisk)
{
    const std::filesystem::path root = std::filesystem::canonical(m_Root);
    const std::filesystem::path file = root / "leaf.txt";
    WriteText(file, "linked bytes");
    const std::filesystem::path elsewhere = TestUtils::MakeUniqueTempDirectory("ge_registered_guid_link");
    std::filesystem::create_directories(elsewhere);
    const std::filesystem::path link = elsewhere / "link";
    std::error_code linkError;
    std::filesystem::create_directory_symlink(root, link, linkError);
    std::error_code ec;
    if (linkError)
    {
        std::filesystem::remove_all(elsewhere, ec);
        GTEST_SKIP() << "directory symlink not supported: " << linkError.message();
    }

    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(root, &m_Pool));
    ASSERT_TRUE(registry.RegisterAsset(file));
    const GUID guid = registry.FindRegisteredGuid(file);
    EXPECT_FALSE(guid.IsNull());
    const std::filesystem::path linked = link / "leaf.txt";
    EXPECT_EQ(registry.GetAssetGUID(linked), guid) << "the link does not reach the project";
    EXPECT_TRUE(registry.FindRegisteredGuid(linked).IsNull()) << "FindRegisteredGuid resolved the link on the disk";
    registry.Shutdown();
    std::filesystem::remove_all(elsewhere, ec);
}

// A lookup of a registered asset by the path it was registered at (absolute, lexically normal) asks for no memory:
// a per-frame caller that looks an asset up by path pays no allocation for the key.
TEST_F(AssetRegistryWholeFileHash, LookupOfARegisteredPathAsksNoMemory)
{
    const std::filesystem::path root = std::filesystem::canonical(m_Root);
    const std::filesystem::path file = root / "Materials" / "Red_Brick.material";
    std::filesystem::create_directories(file.parent_path());
    WriteText(file, "material bytes");

    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(root, &m_Pool));
    ASSERT_TRUE(registry.RegisterAsset(file));
    const GUID expected = registry.FindRegisteredGuid(file);
    ASSERT_FALSE(expected.IsNull());

    GUID found;
    GUID foundByGetAssetGuid;
    bool registered = false;
    size_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        found = registry.FindRegisteredGuid(file);
        foundByGetAssetGuid = registry.GetAssetGUID(file);
        registered = registry.IsAssetRegistered(file);
        requests = scope.Count();
    }
    EXPECT_EQ(found, expected);
    EXPECT_EQ(foundByGetAssetGuid, expected);
    EXPECT_TRUE(registered);
    registry.Shutdown();
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u) << "three lookups of a registered path";
}

// Every other spelling of a registered path still finds the same asset, and an unknown path finds none.
TEST_F(AssetRegistryWholeFileHash, LookupOfAnotherSpellingFindsTheSameAsset)
{
    const std::filesystem::path root = std::filesystem::canonical(m_Root);
    const std::filesystem::path file = root / "Materials" / "Red_Brick.material";
    std::filesystem::create_directories(file.parent_path());
    WriteText(file, "material bytes");

    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(root, &m_Pool));
    ASSERT_TRUE(registry.RegisterAsset(file));
    const GUID expected = registry.FindRegisteredGuid(file);
    ASSERT_FALSE(expected.IsNull());

    std::vector<std::filesystem::path> spellings = {
        std::filesystem::path("Materials/Red_Brick.material"),
        root / "Materials" / "." / "Red_Brick.material",
        root / "Other" / ".." / "Materials" / "Red_Brick.material",
        std::filesystem::path(root.generic_string() + "//Materials//Red_Brick.material"),
    };
    if (!FileSystem::IsCaseSensitive())
    {
        spellings.push_back(root / "MATERIALS" / "red_brick.MATERIAL");
        spellings.push_back(std::filesystem::path(root.generic_string() + "\\Materials\\Red_Brick.material"));
    }
    for (const std::filesystem::path& spelling : spellings)
    {
        EXPECT_EQ(registry.FindRegisteredGuid(spelling), expected) << spelling.string();
        EXPECT_TRUE(registry.IsAssetRegistered(spelling)) << spelling.string();
    }

    const std::filesystem::path unknown = root / "Materials" / "Missing.material";
    EXPECT_TRUE(registry.FindRegisteredGuid(unknown).IsNull());
    EXPECT_FALSE(registry.IsAssetRegistered(unknown));
    registry.Shutdown();
}

// The stack key holds a path of up to 1024 units: a lookup of a path of exactly that length asks for no memory, and a
// path one unit longer builds its key on the heap. Neither path is registered, so neither touches the disk.
TEST_F(AssetRegistryWholeFileHash, LookupOfAPathAtTheStackKeyLengthAsksNoMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr size_t kStackKeyLength = 1024;
    const std::filesystem::path root = std::filesystem::canonical(m_Root);
    std::string atLimit = root.generic_string();
    ASSERT_LT(atLimit.size(), kStackKeyLength);
    while (atLimit.size() < kStackKeyLength)
        atLimit.push_back((atLimit.size() % 64 == 0 && atLimit.back() != '/') ? '/' : 'a');
    const std::filesystem::path atLimitPath(atLimit);
    const std::filesystem::path overLimitPath(atLimit + "a");
    ASSERT_EQ(atLimitPath.native().size(), kStackKeyLength);

    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(root, &m_Pool));
    GUID atLimitGuid;
    GUID overLimitGuid;
    size_t atLimitRequests = 0;
    size_t overLimitRequests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        atLimitGuid = registry.FindRegisteredGuid(atLimitPath);
        atLimitRequests = scope.Count();
    }
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        overLimitGuid = registry.FindRegisteredGuid(overLimitPath);
        overLimitRequests = scope.Count();
    }
    EXPECT_EQ(atLimitRequests, 0u) << "a lookup of a 1024-unit path";
    EXPECT_GT(overLimitRequests, 0u) << "a lookup of a 1025-unit path";
    EXPECT_TRUE(atLimitGuid.IsNull());
    EXPECT_TRUE(overLimitGuid.IsNull());
    registry.Shutdown();
}

// A name with dots that is still lexically normal is keyed on the stack and found with no request. A name with a
// non-ASCII byte, and a path with a trailing separator, build their key on the heap and get the same answer as before.
TEST_F(AssetRegistryWholeFileHash, LookupOfDottedAndNonAsciiNamesFindsTheAsset)
{
    const std::filesystem::path root = std::filesystem::canonical(m_Root);
    const std::filesystem::path dotted = root / "Materials" / "v1..2" / "Outline.v1..2.material";
    const std::filesystem::path nonAscii = root / "Materials" / std::filesystem::path(u8"Café") / "Glow.material";
    for (const std::filesystem::path& file : {dotted, nonAscii})
    {
        std::filesystem::create_directories(file.parent_path());
        WriteText(file, "material bytes");
    }

    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(root, &m_Pool));
    ASSERT_TRUE(registry.RegisterAsset(dotted));
    ASSERT_TRUE(registry.RegisterAsset(nonAscii));
    const GUID dottedGuid = registry.FindRegisteredGuid(dotted);
    const GUID nonAsciiGuid = registry.FindRegisteredGuid(nonAscii);
    ASSERT_FALSE(dottedGuid.IsNull());
    ASSERT_FALSE(nonAsciiGuid.IsNull());

    GUID found;
    size_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        found = registry.FindRegisteredGuid(dotted);
        requests = scope.Count();
    }
    EXPECT_EQ(found, dottedGuid);
    if (!FileSystem::IsCaseSensitive())
    {
        EXPECT_EQ(registry.FindRegisteredGuid(root / "MATERIALS" / "V1..2" / "OUTLINE.V1..2.material"), dottedGuid);
        EXPECT_EQ(registry.FindRegisteredGuid(root / "MATERIALS" / std::filesystem::path(u8"CAFÉ") / "glow.MATERIAL"),
                  nonAsciiGuid);
    }
    EXPECT_TRUE(registry.FindRegisteredGuid(std::filesystem::path(dotted.generic_string() + "/")).IsNull());
    registry.Shutdown();
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u) << "a lookup of a dotted, lexically normal path";
}
