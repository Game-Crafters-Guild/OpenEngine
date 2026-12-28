#include <gtest/gtest.h>

#include "Assets/AssetsDropDestination.h"
#include "Editor/DragDropPayloads.h"

#include "../TestLinks.h"
#include "../TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

using GameEngine::Editor::AssetPathsDragPayload;
using GameEngine::Editor::AssetsDropDestination;
using GameEngine::Editor::AssetsTreeDropRow;
using GameEngine::Editor::CanPlaceAssetPathsIn;
using GameEngine::Editor::FolderTreeDropDestination;
using GameEngine::Editor::LinksInDrop;
using GameEngine::FileSystem::ExistingFiles;
using GameEngine::TestUtils::MakeUniqueTempDirectory;

namespace
{

// An Assets folder on disk that holds the folders Props and Scenes and the file Rock.png.
class AssetsDropDestinationTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = MakeUniqueTempDirectory("ge_assets_drop_destination");
        m_Assets = m_Root / "Assets";
        std::filesystem::create_directories(m_Assets / "Props");
        std::filesystem::create_directories(m_Assets / "Scenes");
        std::ofstream(m_Assets / "Rock.png") << "png";
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    static AssetPathsDragPayload DragOf(const std::filesystem::path& path)
    {
        AssetPathsDragPayload payload;
        payload.paths.push_back(path);
        return payload;
    }

    std::filesystem::path m_Root;
    std::filesystem::path m_Assets;
};

} // namespace

// A drop on a folder row lands in that folder; smart folders, Online Assets and the space under the rows
// take no drop, and each refusal is a sentence.
TEST_F(AssetsDropDestinationTest, AFolderTreeDropLandsInTheFolderUnderThePointerOnly)
{
    const AssetsDropDestination onScenes = FolderTreeDropDestination(AssetsTreeDropRow::Folder, m_Assets / "Scenes");
    EXPECT_EQ(onScenes.Path, m_Assets / "Scenes");
    EXPECT_EQ(onScenes.Refusal, nullptr);

    for (const AssetsTreeDropRow row : {AssetsTreeDropRow::None, AssetsTreeDropRow::SmartFolder, AssetsTreeDropRow::OnlineAssets})
    {
        const AssetsDropDestination refused = FolderTreeDropDestination(row, m_Assets / "Scenes");
        EXPECT_TRUE(refused.Path.empty()) << "a row that takes no drop gives a folder";
        ASSERT_NE(refused.Refusal, nullptr);
        EXPECT_TRUE(std::string_view(refused.Refusal).ends_with('.')) << refused.Refusal << " is not a sentence";
    }
    EXPECT_STREQ(FolderTreeDropDestination(AssetsTreeDropRow::None, {}).Refusal, "Drop onto a folder.");
}

// The refusal of a folder or a file that is in the folder already names that folder, so it is not read
// against another row.
TEST_F(AssetsDropDestinationTest, TheRefusalOfAnItemAlreadyInTheFolderNamesTheFolder)
{
    const auto folderAgain = CanPlaceAssetPathsIn(DragOf(m_Assets / "Props"), m_Assets, /*copy=*/false);
    EXPECT_FALSE(folderAgain.Allowed);
    EXPECT_EQ(folderAgain.Reason, "This folder is already in Assets.");

    const auto fileAgain = CanPlaceAssetPathsIn(DragOf(m_Assets / "Rock.png"), m_Assets, /*copy=*/false);
    EXPECT_FALSE(fileAgain.Allowed);
    EXPECT_EQ(fileAgain.Reason, "This file is already in Assets.");

    const auto intoScenes = CanPlaceAssetPathsIn(DragOf(m_Assets / "Props"), m_Assets / "Scenes", /*copy=*/false);
    EXPECT_TRUE(intoScenes.Allowed) << intoScenes.Reason;
}

// A folder dropped onto itself and a folder copy are refused with a sentence that says what is wrong.
TEST_F(AssetsDropDestinationTest, TheRefusalOfAFolderOntoItselfOrOfAFolderCopyIsASentence)
{
    const auto ontoItself = CanPlaceAssetPathsIn(DragOf(m_Assets / "Props"), m_Assets / "Props", /*copy=*/false);
    EXPECT_FALSE(ontoItself.Allowed);
    EXPECT_EQ(ontoItself.Reason, "A folder cannot be dropped into itself.");

    const auto folderCopy = CanPlaceAssetPathsIn(DragOf(m_Assets / "Props"), m_Assets / "Scenes", /*copy=*/true);
    EXPECT_FALSE(folderCopy.Allowed);
    EXPECT_EQ(folderCopy.Reason, "A folder can be moved but not copied.");
}

// A copy takes what the link points at, so an edit of the copy does not reach the original. A move takes the link.
TEST_F(AssetsDropDestinationTest, ACopyFollowsALinkAndAMoveKeepsIt)
{
    const std::filesystem::path link = m_Assets / "Link";
    std::ofstream(m_Assets / "Props" / "Rock.png") << "png";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, m_Assets / "Props"));

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(link, m_Assets / "Copied", ExistingFiles::Replace,
                                                 LinksInDrop(/*copy=*/true)));
    EXPECT_FALSE(GameEngine::FileSystem::IsLink(m_Assets / "Copied"));
    EXPECT_TRUE(std::filesystem::exists(m_Assets / "Copied" / "Rock.png"));

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(link, m_Assets / "Moved", ExistingFiles::Replace,
                                                 LinksInDrop(/*copy=*/false)));
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(m_Assets / "Moved"), m_Assets / "Props");
}
