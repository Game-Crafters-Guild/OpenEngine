// A folder that comes or goes in the folder that the Assets panel shows. The file watcher can report only the files in
// it, so the panel has to conclude from a file that its folder is new or gone.

#include "Assets/AssetsDataProviders.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
class AssetsPanelFolderTests : public ::testing::Test
{
  protected:
    AssetsPanelFolderTests() { Write(m_Assets / "Rocks" / "Rock.material"); }

    static void Write(const std::filesystem::path& file)
    {
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file) << "{}";
    }

    static bool IsStaleAfter(AssetsGridDataProvider& grid, const std::filesystem::path& changed)
    {
        grid.NoteChange(changed);
        return grid.ConsumeStaleListing();
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("assets_panel_folder")};
    const std::filesystem::path m_Assets = m_Folder.Path() / "Assets";
};

TEST_F(AssetsPanelFolderTests, TheGridHearsOfAFolderFromTheFilesInIt)
{
    AssetsGridDataProvider grid;
    grid.LoadDirectory(m_Assets);
    const std::filesystem::path copy = m_Assets / "DayCycles" / "2026" / "Default (Copy).daycycle.json";
    Write(copy);
    EXPECT_TRUE(IsStaleAfter(grid, copy)) << "the new folder is not shown";
    grid.LoadDirectory(m_Assets);
    EXPECT_FALSE(IsStaleAfter(grid, copy)) << "each file in a known folder reads the folder again";
    // The registry gives the folder in another letter case than the disk.
    EXPECT_FALSE(IsStaleAfter(grid, m_Folder.Path() / "assets" / "daycycles" / "2026" / "Default.daycycle.json"));
    grid.SetSearchQuery("rock");
    EXPECT_FALSE(IsStaleAfter(grid, copy)) << "a search hides the folder, but the listing has it";

    std::filesystem::remove_all(m_Assets / "DayCycles");
    EXPECT_TRUE(IsStaleAfter(grid, copy)) << "the deleted folder stays";
}

TEST_F(AssetsPanelFolderTests, TheGridTakesNoNoticeOfHiddenAndOtherFolders)
{
    AssetsGridDataProvider grid;
    grid.LoadDirectory(m_Assets);
    const std::filesystem::path hidden = m_Assets / ".cache" / "Thumb.png";
    const std::filesystem::path outside = m_Folder.Path() / "Elsewhere" / "Rock.material";
    Write(hidden);
    Write(outside);
    EXPECT_FALSE(IsStaleAfter(grid, hidden));
    EXPECT_FALSE(IsStaleAfter(grid, outside));
}

TEST_F(AssetsPanelFolderTests, AChangeDuringAScanWaitsUntilTheScanLands)
{
    AssetsGridDataProvider grid;
    grid.LoadDirectory(m_Assets);
    // The scan reads a folder that is not on the screen yet.
    const std::filesystem::path rocks = m_Assets / "Rocks";
    auto request = grid.BeginDirectoryScan(rocks);
    AssetsGridDataProvider::DirectoryScan scan = AssetsGridDataProvider::ScanDirectory(rocks, {});
    const std::filesystem::path added = rocks / "Small" / "Pebble.material";
    Write(added);
    EXPECT_FALSE(IsStaleAfter(grid, added)) << "a second scan drops the one that runs";
    ASSERT_TRUE(grid.ApplyDirectoryScan(std::move(scan), request->Generation));
    EXPECT_TRUE(grid.ConsumeStaleListing()) << "the folder that came during the scan is not shown";

    request = grid.BeginDirectoryScan(rocks);
    scan = AssetsGridDataProvider::ScanDirectory(rocks, {});
    EXPECT_FALSE(IsStaleAfter(grid, added));
    ASSERT_TRUE(grid.ApplyDirectoryScan(std::move(scan), request->Generation));
    EXPECT_FALSE(grid.ConsumeStaleListing()) << "the scan has the folder";

    request = grid.BeginDirectoryScan(rocks);
    request.reset();
    EXPECT_TRUE(IsStaleAfter(grid, rocks / "Rock.material")) << "a scan that never lands stops all later ones";
}

TEST_F(AssetsPanelFolderTests, DuringANavigationOnlyTheFolderThatLoadsCounts)
{
    AssetsGridDataProvider grid;
    grid.LoadDirectory(m_Assets);
    const std::filesystem::path rocks = m_Assets / "Rocks";
    const auto request = grid.BeginDirectoryScan(rocks);
    AssetsGridDataProvider::DirectoryScan scan = AssetsGridDataProvider::ScanDirectory(rocks, {});
    const std::filesystem::path beside = m_Assets / "DayCycles" / "Default.daycycle.json";
    Write(beside);
    grid.NoteChange(beside);
    ASSERT_TRUE(grid.ApplyDirectoryScan(std::move(scan), request->Generation));
    EXPECT_FALSE(grid.ConsumeStaleListing()) << "a new folder beside the one that loads reads it again";
}

TEST_F(AssetsPanelFolderTests, TheTreeHearsOfAFolderFromTheFilesInIt)
{
    AssetsTreeDataProvider tree;
    tree.SetRootsFromDirectory(m_Assets);
    const TreeId root = tree.FindIdForPath(m_Assets);
    ASSERT_NE(root, 0u);
    ASSERT_EQ(tree.GetChildCount(root), 1);

    const std::filesystem::path added = m_Assets / "DayCycles" / "2026";
    Write(added / "Default (Copy).daycycle.json");
    EXPECT_TRUE(tree.OnDirectoryChanged(added));
    EXPECT_EQ(tree.GetChildCount(root), 2) << "the new folder is not shown";
    EXPECT_NE(tree.FindIdForPath(m_Assets / "DayCycles"), 0u);

    std::filesystem::remove_all(m_Assets / "DayCycles");
    EXPECT_TRUE(tree.OnDirectoryChanged(added));
    EXPECT_EQ(tree.GetChildCount(root), 1) << "the deleted folder stays";

    Write(added / "Default (Copy).daycycle.json");
    EXPECT_TRUE(tree.OnDirectoryChanged(added));
    EXPECT_EQ(tree.GetChildCount(root), 2) << "the folder that is made again is not shown";

    EXPECT_FALSE(tree.OnDirectoryChanged(m_Folder.Path() / "Elsewhere"));
}
} // namespace
