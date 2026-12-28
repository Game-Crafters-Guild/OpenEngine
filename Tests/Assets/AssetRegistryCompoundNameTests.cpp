// The registry names an asset by its file name without the whole registered extension: a scanned
// `Marsh.daycycle.json` is "Marsh", a dot of the name's own stays (`Hero.v2.profile.json` is
// "Hero.v2"), and the name follows a registration by path and a rename. The extension is the whole
// registered one, so the name and the extension spell the file once.

#include <gtest/gtest.h>

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/AssetRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>

using namespace GameEngine;

namespace
{

void WriteFile(const std::filesystem::path& path, const std::string& content)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << path.string();
    out << content;
}

class AssetRegistryCompoundName : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_registry_compound_name");
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
        m_Project = m_Root / "Assets";
        WriteFile(m_Project / "DayCycles" / "Marsh.daycycle.json", "{}");
        WriteFile(m_Project / "Rigs" / "Hero.v2.profile.json", "{}");
        WriteFile(m_Project / "Textures" / "Rock.v2.png", "DUMMY");

        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        ASSERT_TRUE(m_Registry.Initialize(m_Project, m_Pool.get()));
        (void)m_Registry.ScanDirectoryAsync(m_Project, true).get();
    }

    void TearDown() override
    {
        m_Registry.Shutdown();
        m_Pool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    AssetMetadata Registered(const std::filesystem::path& relativePath)
    {
        AssetMetadata meta{};
        EXPECT_TRUE(m_Registry.TryGetAssetMetadata(m_Project / relativePath, meta)) << relativePath.string();
        return meta;
    }

    std::filesystem::path m_Root;
    std::filesystem::path m_Project;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    AssetRegistry m_Registry;
};

} // namespace

TEST_F(AssetRegistryCompoundName, AScannedAssetIsNamedWithoutItsWholeExtension)
{
    const AssetMetadata marsh = Registered("DayCycles/Marsh.daycycle.json");
    EXPECT_EQ(marsh.Name, "Marsh");
    EXPECT_EQ(marsh.Extension, ".daycycle.json");
    EXPECT_EQ(Registered("Rigs/Hero.v2.profile.json").Name, "Hero.v2");
    EXPECT_EQ(Registered("Textures/Rock.v2.png").Name, "Rock.v2");
}

TEST_F(AssetRegistryCompoundName, AnAssetRegisteredByPathIsNamedWithoutItsWholeExtension)
{
    const std::filesystem::path path = m_Project / "Rigs" / "Biped.humanoidrig.json";
    WriteFile(path, "{}");
    ASSERT_TRUE(m_Registry.RegisterAssetByPath(path).IsOk());
    EXPECT_EQ(Registered("Rigs/Biped.humanoidrig.json").Name, "Biped");
}

TEST_F(AssetRegistryCompoundName, ARenamedAssetIsNamedWithoutItsWholeExtension)
{
    const std::filesystem::path oldPath = m_Project / "DayCycles" / "Marsh.daycycle.json";
    const std::filesystem::path newPath = m_Project / "DayCycles" / "Fen.v2.daycycle.json";
    std::error_code ec;
    std::filesystem::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(m_Registry.TryRenameAssetPath(oldPath, newPath));
    EXPECT_EQ(Registered("DayCycles/Fen.v2.daycycle.json").Name, "Fen.v2");
}

// A project opened again reads its assets back from its saved store (a warm open) and names them by
// the same rule.
TEST(AssetRegistryCompoundNameWarmOpen, AReopenedProjectNamesTheAssetWithoutItsWholeExtension)
{
    const std::filesystem::path root = TestUtils::MakeUniqueTempDirectory("ge_registry_compound_name_warm");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    WriteFile(root / "DayCycles" / "Marsh.daycycle.json", "{}");
    const AssetDatabase::AssetDatabasePaths dbPaths = AssetDatabase::GetDefaultPathsForAssetRoot(root, {}, {});

    for (int session = 0; session < 2; ++session)
    {
        SCOPED_TRACE(session == 0 ? "the first open" : "the warm open");
        JobSystem::WorkStealingThreadPool pool(2);
        AssetRegistry registry;
        ASSERT_TRUE(registry.Initialize(root, &pool, dbPaths.authoritativeFile, dbPaths.cacheRoot));
        registry.WaitForStartupScan();
        AssetMetadata meta{};
        ASSERT_TRUE(registry.TryGetAssetMetadata(root / "DayCycles" / "Marsh.daycycle.json", meta));
        EXPECT_EQ(meta.Name, "Marsh");
        ASSERT_TRUE(registry.SaveToFile({}));
        registry.Shutdown();
    }
    std::filesystem::remove_all(root, ec);
}
