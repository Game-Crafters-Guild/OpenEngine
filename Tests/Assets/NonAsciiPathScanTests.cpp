// The asset scan under a name that has characters outside the active code page on Windows.
// The registry and its snapshot hold such a path as UTF-8, so the scan tracks the file and a
// lookup by its path finds it, at the first scan and at a warm start.

#include "AssetCore/PathNormalization.h"
#include "AssetDatabase/AssetSourceSnapshot.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ParserRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

// U+6728 U+6750, a space and U+03A9 in UTF-8: code page 1252 has no character for any letter.
constexpr std::string_view kFolderUtf8 = "\xE6\x9C\xA8\xE6\x9D\x90 \xCE\xA9";
// U+03A9 U+03BC U+03AD U+03B3 U+03B1 ("Omega" in Greek letters) in UTF-8.
constexpr std::string_view kStemUtf8 = "\xCE\xA9\xCE\xBC\xCE\xAD\xCE\xB3\xCE\xB1";

void WriteTextFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
}

void Scan(AssetRegistry& registry, const fs::path& root)
{
    auto scan = registry.ScanDirectoryAsync(root, true);
    (void)scan.get();
}

class NonAsciiPathScan : public ::testing::Test
{
  protected:
    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_nonascii_scan")};
    const fs::path m_File = m_Root.Path() / PathFromUtf8(kFolderUtf8) / PathFromUtf8(std::string(kStemUtf8) + ".json");
    const std::string m_RelativeUtf8 = std::string(kFolderUtf8) + "/" + std::string(kStemUtf8) + ".json";
};

} // namespace

TEST_F(NonAsciiPathScan, TheScanTracksAFileUnderAFolderOutsideTheCodePageAndFindsItByItsPath)
{
    WriteTextFile(m_File, "{}");
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root.Path(), &pool));
    Scan(registry, m_Root.Path());

    const GUID guid = registry.GetAssetGUID(m_File);
    ASSERT_FALSE(guid.IsNull()) << "the scan did not track " << m_RelativeUtf8;
    AssetMetadata metadata;
    ASSERT_TRUE(registry.TryGetAssetMetadata(guid, metadata));
    EXPECT_EQ(AssetPaths::NormalizeForRegistryKey(metadata.Path), AssetPaths::NormalizeForRegistryKey(m_File));
    EXPECT_EQ(metadata.Name, kStemUtf8);
    registry.Shutdown();
}

TEST_F(NonAsciiPathScan, TheSnapshotKeepsTheUtf8PathAndAWarmStartFindsTheSameAsset)
{
    WriteTextFile(m_File, "{}");
    GUID firstGuid;
    {
        JobSystem::WorkStealingThreadPool pool(2);
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(m_Root.Path(), &pool));
        Scan(registry, m_Root.Path());
        firstGuid = registry.GetAssetGUID(m_File);
        ASSERT_FALSE(firstGuid.IsNull()) << "the scan did not track " << m_RelativeUtf8;
        registry.Shutdown();
    }

    fs::path mountRoot;
    uint64_t ignoreSignature = 0;
    std::vector<AssetDatabase::AssetSourceSnapshotRecord> records;
    std::vector<AssetDatabase::AssetSourceSnapshotDirectory> directories;
    std::string error;
    ASSERT_TRUE(AssetDatabase::AssetSourceSnapshot::Load(m_Root.Path() / ".Cache" / "AssetDatabase" /
                                                             "watcher.snapshot.bin",
                                                         nullptr, mountRoot, ignoreSignature, records, directories,
                                                         &error))
        << error;
    const std::string key = AssetPaths::FoldStorePathKey(m_RelativeUtf8);
    EXPECT_TRUE(std::any_of(records.begin(), records.end(),
                            [&key](const AssetDatabase::AssetSourceSnapshotRecord& record)
                            { return AssetPaths::FoldStorePathKey(record.CanonicalPath) == key; }))
        << "the snapshot holds no record for " << m_RelativeUtf8;

    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(m_Root.Path(), &pool));
    Scan(registry, m_Root.Path());
    EXPECT_EQ(registry.GetAssetGUID(m_File), firstGuid);
    registry.Shutdown();
}

// With a parser registry set, as the editor sets one, the scan asks it for the file's parser by extension.
TEST_F(NonAsciiPathScan, TheScanWithAParserRegistryTracksAFileWhoseExtensionIsOutsideTheCodePage)
{
    const fs::path file = m_Root.Path() / PathFromUtf8(kFolderUtf8) / PathFromUtf8("Wall." + std::string(kStemUtf8));
    WriteTextFile(file, "data");
    ParserRegistry parsers;
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    registry.SetParserRegistry(&parsers);
    ASSERT_TRUE(registry.Initialize(m_Root.Path(), &pool));
    Scan(registry, m_Root.Path());

    EXPECT_FALSE(registry.GetAssetGUID(file).IsNull()) << "the scan did not track " << PathToUtf8(file);
    registry.Shutdown();
}

// A load of a tracked file that no parser handles returns the failure and names the file in UTF-8.
TEST_F(NonAsciiPathScan, AParseWithNoParserForAFileOutsideTheCodePageReturnsTheFailure)
{
    const ParserRegistry parsers;
    AssetManager assetManager;
    AssetMetadata metadata{};
    metadata.Path = m_File;

    const AssetParseResult result = parsers.ParseAsset(metadata, assetManager);
    EXPECT_FALSE(result.Success);
    EXPECT_NE(result.ErrorMessage.find(m_RelativeUtf8), std::string::npos) << result.ErrorMessage;
}
