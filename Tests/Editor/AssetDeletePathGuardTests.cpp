#include <gtest/gtest.h>

#include "Assets/AssetDeletePathGuard.h"
#include "Assets/AssetsDataProviders.h"

#include "../TestLinks.h"
#include "../TestTempDir.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Types/PathUtils.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

using GameEngine::AssetsGridDataProvider;
using GameEngine::AssetsListDataProvider;
using GameEngine::AssetsToDelete;
using GameEngine::DescribeDeletedLinks;
using GameEngine::FindAssetsToDelete;
using GameEngine::IsAssetPathStrictlyUnder;
using GameEngine::LinkAndTarget;
using GameEngine::LinksAmong;
using GameEngine::PathToNativeUtf8;
using GameEngine::TestUtils::kCannotMakeFileLink;
using GameEngine::TestUtils::MakeFolderLink;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;

TEST(AssetDeletePathGuard, FileInsideAssetsRootIsStrictlyUnder)
{
    EXPECT_TRUE(IsAssetPathStrictlyUnder(std::filesystem::path("/proj/Assets/Mesh.fbx"),
                                         std::filesystem::path("/proj/Assets")));
}

TEST(AssetDeletePathGuard, AssetsRootItselfIsNotStrictlyUnder)
{
    const std::filesystem::path root{"/proj/Assets"};
    EXPECT_FALSE(IsAssetPathStrictlyUnder(root, root));
}

TEST(AssetDeletePathGuard, SiblingOfAssetsRootIsNotStrictlyUnder)
{
    EXPECT_FALSE(IsAssetPathStrictlyUnder(std::filesystem::path("/proj/Documents/secret.txt"),
                                          std::filesystem::path("/proj/Assets")));
}

TEST(AssetDeletePathGuard, LexicalWalkOutIsNotStrictlyUnder)
{
    EXPECT_FALSE(IsAssetPathStrictlyUnder(std::filesystem::path("/proj/Assets/../Documents/secret.txt"),
                                          std::filesystem::path("/proj/Assets")));
}

// A delete of a link takes the link, wherever it points: into the Assets folder, out of it, or at nothing.
TEST(AssetDeletePathGuard, ADeleteOfALinkTakesTheLinkAndNotItsTarget)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_asset_delete_guard"));
    const std::filesystem::path assets = temp.Path() / "Assets";
    const std::filesystem::path outside = temp.Path() / "Documents";
    std::filesystem::create_directories(assets / "Props");
    std::filesystem::create_directories(outside);
    ASSERT_TRUE(MakeFolderLink(assets / "Alias", assets / "Props"));
    ASSERT_TRUE(MakeFolderLink(assets / "Escape", outside));
    ASSERT_TRUE(MakeFolderLink(assets / "Missing", temp.Path() / "Gone"));

    const std::vector<std::filesystem::path> links{assets / "Alias", assets / "Escape", assets / "Missing"};
    EXPECT_EQ(FindAssetsToDelete(links, assets).Items, links);
}

TEST(AssetDeletePathGuard, ADeleteOfALinkToAFileTakesTheLink)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_asset_delete_guard"));
    const std::filesystem::path assets = temp.Path() / "Assets";
    std::filesystem::create_directories(assets);
    { std::ofstream(assets / "rock.png") << "rock"; }
    const std::filesystem::path link = assets / "alias.png";
    std::error_code linkError;
    std::filesystem::create_symlink(assets / "rock.png", link, linkError);
    if (linkError)
        GTEST_SKIP() << kCannotMakeFileLink << linkError.message();

    EXPECT_EQ(FindAssetsToDelete(std::vector{link}, assets).Items, std::vector{link});
}

// A file that is reached through a link out of the Assets folder is no asset of the project, so a delete that has it
// takes nothing, and the text for the user names the file and the link. A file that is reached through a link to a
// folder of the project is the file in that folder.
TEST(AssetDeletePathGuard, AFileBehindALinkOutOfTheAssetsFolderIsRefused)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_asset_delete_guard"));
    const std::filesystem::path assets = temp.Path() / "Assets";
    const std::filesystem::path outside = temp.Path() / "Documents";
    std::filesystem::create_directories(assets / "Props");
    std::filesystem::create_directories(outside);
    { std::ofstream(outside / "secret.txt") << "secret"; }
    { std::ofstream(assets / "Props" / "rock.png") << "rock"; }
    ASSERT_TRUE(MakeFolderLink(assets / "Escape", outside));
    ASSERT_TRUE(MakeFolderLink(assets / "Alias", assets / "Props"));

    const std::filesystem::path aliased = assets / "Alias" / "rock.png";
    EXPECT_EQ(FindAssetsToDelete(std::vector{aliased}, assets).Items, std::vector{assets / "Props" / "rock.png"});

    const AssetsToDelete behindLink =
        FindAssetsToDelete(std::vector{aliased, assets / "Escape" / "secret.txt"}, assets);
    EXPECT_TRUE(behindLink.Items.empty());
    EXPECT_EQ(behindLink.Refusal,
              "\"secret.txt\" lies outside the Assets folder, behind the link \"Escape\". Delete it in the file manager "
              "of your system, or delete the link \"Escape\".");
    const std::filesystem::path beside = assets / ".." / "Documents" / "secret.txt";
    EXPECT_EQ(FindAssetsToDelete(std::vector{beside}, assets).Refusal,
              "\"secret.txt\" is not an item in the Assets folder.");
    EXPECT_FALSE(FindAssetsToDelete(std::vector{assets}, assets).Refusal.empty());
}

// An item is deleted one time, also when it is selected twice or lies in a folder that is selected too.
TEST(AssetDeletePathGuard, AnItemInASelectedFolderIsLeftOut)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_asset_delete_guard"));
    const std::filesystem::path assets = temp.Path() / "Assets";
    std::filesystem::create_directories(assets / "Props" / "Old");
    std::filesystem::create_directories(assets / "Props 2");

    const std::vector<std::filesystem::path> selected{assets / "Props" / "Old", assets / "Props 2", assets / "Props",
                                                      assets / "Props"};
    EXPECT_EQ(FindAssetsToDelete(selected, assets).Items, (std::vector{assets / "Props", assets / "Props 2"}));
}

namespace
{
void PressKey(GameEngine::UIElement& view, int key, int mods)
{
    GameEngine::UIEvent press{};
    press.Id = GameEngine::kEventKeyDown;
    press.Key = key;
    press.Mods = mods;
    press.Target = &view;
    press.CurrentTarget = &view;
    view.OnEvent(press);
}

// What a delete takes after `view` got the keys for "select all", and after a Shift range up to the ".." row.
template <typename View, typename Items>
void ExpectADeleteTakesTheFilesOnly(Items& rows, const AssetsGridDataProvider& items,
                                    const std::filesystem::path& assets,
                                    const std::vector<std::filesystem::path>& files)
{
    const std::unique_ptr<GameEngine::UI::Interaction::SelectionModel> selection =
        AssetsGridDataProvider::CreateItemSelection();
    View view;
    view.SetDataProvider(&rows);
    view.SetSelectionModel(selection.get());
    const auto deleted = [&]
    {
        std::vector<std::filesystem::path> paths;
        for (const GameEngine::UI::Interaction::ItemId id : selection->GetSelection())
            paths.push_back(items.GetPath(static_cast<GameEngine::GridId>(id)));
        return FindAssetsToDelete(paths, assets).Items;
    };

    PressKey(view, GameEngine::Input::kKeyCode_A, GameEngine::Input::kModControl);
    EXPECT_EQ(deleted(), files);
    view.SetSelectedIndex(static_cast<int>(files.size()), /*scrollIntoView*/ false);
    PressKey(view, GameEngine::Input::kKeyCode_Home, GameEngine::Input::kModShift);
    EXPECT_EQ(deleted(), files);
}
} // namespace

// The path of the ".." row is the folder above, which holds the open folder and all that lies beside it.
TEST(AssetDeletePathGuard, ADeleteOfEverythingInAFolderLeavesTheFolderAbove)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_asset_delete_guard"));
    const std::filesystem::path assets = temp.Path() / "Assets";
    const std::filesystem::path trees = assets / "Models" / "Trees";
    std::filesystem::create_directories(trees);
    const std::vector<std::filesystem::path> files{trees / "Birch.txt", trees / "Oak.txt"};
    for (const std::filesystem::path& file : files)
        std::ofstream(file) << "tree";

    AssetsGridDataProvider items;
    items.SetAssetsRoot(assets);
    items.SetRootLimit(assets);
    items.LoadDirectory(trees);
    ASSERT_EQ(items.GetItemCount(), 3);
    ASSERT_EQ(items.GetPath(items.GetItemId(0)), assets / "Models") << "the first row leads up";
    AssetsListDataProvider rows(&items);
    ExpectADeleteTakesTheFilesOnly<GameEngine::GridView>(items, items, assets, files);
    ExpectADeleteTakesTheFilesOnly<GameEngine::ListView>(rows, items, assets, files);
}

// After the delete of a link the user reads which link is gone, and where what it points at stays.
TEST(AssetDeletePathGuard, TheTextAboutDeletedLinksNamesTheLinkAndItsTarget)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_asset_delete_guard"));
    const std::filesystem::path outside = temp.Path() / "Documents";
    const std::filesystem::path escape = temp.Path() / "Escape";
    const std::filesystem::path missing = temp.Path() / "Missing";
    std::filesystem::create_directories(outside);
    ASSERT_TRUE(MakeFolderLink(escape, outside));
    ASSERT_TRUE(MakeFolderLink(missing, temp.Path() / "Gone"));

    const std::vector<LinkAndTarget> links = LinksAmong(std::vector{escape, missing, outside});
    ASSERT_EQ(links.size(), 2u);
    EXPECT_EQ(DescribeDeletedLinks(links), "") << "no link is deleted yet";

    ASSERT_TRUE(std::filesystem::remove(escape));
    EXPECT_EQ(DescribeDeletedLinks(links),
              "The link \"Escape\" was deleted. What it points at stays: " + PathToNativeUtf8(outside));
    ASSERT_TRUE(std::filesystem::remove(missing));
    EXPECT_EQ(DescribeDeletedLinks(links), "2 links were deleted. What they point at stays.");
    EXPECT_EQ(DescribeDeletedLinks(std::span(links).last(1)),
              "The link \"Missing\" was deleted. What it points at was gone before: " +
                  PathToNativeUtf8(temp.Path() / "Gone"));
}
