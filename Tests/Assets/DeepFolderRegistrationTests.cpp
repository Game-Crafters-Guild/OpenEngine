// The registry in a project whose files lie in folders deeper than the 260 characters of a plain Windows path. A file
// there registers and keeps its GUID at the next start, so a reference that a save sets is there at the next load.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ExpectedAssetWrite.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "ScopedDeepTempDir.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

// In characters: a plain Windows file path of this length or more does not open.
constexpr std::size_t kPlainPathLimit = 260;

// Writes `text` to `path` through its extended-length form, with the folders above it.
void WriteDeepFile(const fs::path& path, const std::string& text)
{
    std::error_code ec;
    fs::create_directories(FileSystem::ExtendedLengthPath(path.parent_path()), ec);
    std::ofstream out(FileSystem::ExtendedLengthPath(path), std::ios::binary);
    out << text;
}

// A project whose root has GetParam() characters, and a file in it whose path passes kPlainPathLimit.
class DeepFolderRegistration : public ::testing::TestWithParam<std::size_t>
{
  protected:
    const TestUtils::ScopedDeepTempDir m_Temp{"ge_deep_registry"};
    const fs::path m_Root = TestUtils::FolderOfLength(m_Temp.Path(), GetParam());
    const fs::path m_File = m_Root / TestUtils::LongRelativeFolder(80) / "Layer.json";

    void SetUp() override
    {
        ASSERT_GE(m_File.native().size(), kPlainPathLimit) << PathToUtf8(m_File);
        WriteDeepFile(m_File, "{}");
    }
};

} // namespace

TEST_P(DeepFolderRegistration, AFileInADeepFolderRegistersWithItsSize)
{
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &pool));

    ASSERT_TRUE(registry.RegisterAsset(m_File)) << PathToUtf8(m_File);
    const GUID guid = registry.GetAssetGUID(m_File);
    ASSERT_FALSE(guid.IsNull());
    AssetMetadata metadata;
    ASSERT_TRUE(registry.TryGetAssetMetadata(guid, metadata));
    EXPECT_EQ(metadata.FileSize, 2u);
    registry.Shutdown();
}

TEST_P(DeepFolderRegistration, TheScanRegistersAFileInADeepFolderThatNoSaveRegistered)
{
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &pool));
    (void)registry.ScanDirectoryAsync(m_Root, true).get();
    EXPECT_FALSE(registry.GetAssetGUID(m_File).IsNull()) << "the scan does not find " << PathToUtf8(m_File);
    registry.Shutdown();
}

TEST_P(DeepFolderRegistration, TheScanAtTheNextStartFindsTheSameGuid)
{
    GUID registered;
    {
        JobSystem::WorkStealingThreadPool pool(2);
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(m_Root, &pool));
        ASSERT_TRUE(registry.RegisterAsset(m_File)) << PathToUtf8(m_File);
        registered = registry.GetAssetGUID(m_File);
        ASSERT_FALSE(registered.IsNull());
        registry.Shutdown();
    }

    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &pool));
    (void)registry.ScanDirectoryAsync(m_Root, true).get();
    EXPECT_EQ(registry.GetAssetGUID(m_File), registered) << "the scan at the next start does not find the file";
    registry.Shutdown();
}

TEST_P(DeepFolderRegistration, TheStatsOfAChangedDeepFileTakeItsNewSizeAndTime)
{
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &pool));
    ASSERT_TRUE(registry.RegisterAsset(m_File)) << PathToUtf8(m_File);
    WriteDeepFile(m_File, "{ \"a\": 1 }");
    // An hour back differs from the time of the registration at any clock resolution.
    const fs::file_time_type stamped = fs::file_time_type::clock::now() - std::chrono::hours(1);
    fs::last_write_time(FileSystem::ExtendedLengthPath(m_File), stamped);
    EXPECT_TRUE(registry.TryUpdateFilesystemMetadata(m_File)) << "the registry does not find the changed file";
    AssetMetadata metadata;
    ASSERT_TRUE(registry.TryGetAssetMetadata(registry.GetAssetGUID(m_File), metadata));
    EXPECT_EQ(metadata.FileSize, 10u) << "the registry keeps the size of the file before its change";
    EXPECT_EQ(metadata.LastModified, stamped) << "the registry keeps the time of the file before its change";
    registry.Shutdown();
}

TEST_P(DeepFolderRegistration, TheReportOfASaveOfAChangedDeepFileGivesItsNewSize)
{
    AssetManager manager;
    ASSERT_TRUE(manager.Initialize(m_Root));
    ASSERT_TRUE(manager.GetRegistry().RegisterAsset(m_File)) << PathToUtf8(m_File);
    WriteDeepFile(m_File, "{ \"a\": 1 }");
    manager.ExpectWrite(m_File).Report(m_File);
    AssetMetadata metadata;
    ASSERT_TRUE(manager.GetRegistry().TryGetAssetMetadata(manager.GetRegistry().GetAssetGUID(m_File), metadata));
    EXPECT_EQ(metadata.FileSize, 10u) << "the manager keeps the size of the file before the save";
    manager.Shutdown();
}

// A new file beside the deep file makes its folder change between two starts, so the start-up reconciliation checks
// that the deep record's file exists.
TEST_P(DeepFolderRegistration, ADeepRecordInAFolderThatChangedBetweenTwoStartsKeepsItsGuid)
{
    GUID registered;
    std::size_t countBefore = 0;
    {
        JobSystem::WorkStealingThreadPool pool(2);
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(m_Root, &pool));
        ASSERT_TRUE(registry.RegisterAsset(m_File)) << PathToUtf8(m_File);
        registered = registry.GetAssetGUID(m_File);
        ASSERT_FALSE(registered.IsNull());
        countBefore = registry.GetAssetCount();
        registry.Shutdown();
    }
    WriteDeepFile(m_File.parent_path() / "Other.json", "{}");

    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root, &pool));
    EXPECT_EQ(registry.GetAssetGUID(m_File), registered) << "the start-up reconciliation lost the deep record";
    (void)registry.ScanDirectoryAsync(m_Root, true).get();
    EXPECT_EQ(registry.GetAssetGUID(m_File), registered) << "the scan at the next start gave a new GUID";
    EXPECT_EQ(registry.GetAssetCount(), countBefore + 1) << "one record for each file";
    registry.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(RootLengths, DeepFolderRegistration, ::testing::Values(190u, 240u, 300u));
