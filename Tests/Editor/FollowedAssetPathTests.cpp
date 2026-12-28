// The path of an asset file that an undo step or an open document holds: which moves it follows, which it does not
// follow while a delete holds it, what a batch of moves costs, and which letters it has. Only the tests of the letters
// have a file on the disk.

#include "Assets/FollowedAssetPath.h"

#include "AssetCore/GUID.h"
#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "TestLinks.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Editor
{
namespace
{
namespace fs = std::filesystem;

fs::path Asset(std::string_view name)
{
    return fs::temp_directory_path() / "ge_followed_asset_path" / name;
}

void Move(AssetManager& assets, const fs::path& from, const fs::path& to)
{
    const AssetRename move{GUID::Generate(), from, to};
    assets.AssetsRenamed.Invoke(std::span(&move, 1u));
}

// A document asks this when a file opens, and the dialog that gives the file can spell its path in another way.
TEST(FollowedAssetPathTests, APathIsForItsFileInEachSpellingOfTheRegistry)
{
    AssetManager assets;
    const FollowedAssetPath path(Asset("Props/Rock.material"), &assets);
    EXPECT_TRUE(path.IsFor(Asset("Props/Rock.material").generic_string()));
    EXPECT_TRUE(path.IsFor(Asset("Props/./Rock.material")));
    EXPECT_EQ(path.IsFor(Asset("props/ROCK.material")),
              kDefaultVolumeLetterCase == PathLetterCase::Ignored);
    EXPECT_FALSE(path.IsFor(Asset("Props/Rock2.material")));

    Move(assets, Asset("Props/Rock.material"), Asset("Rock2.material"));
    EXPECT_TRUE(path.IsFor(Asset("Rock2.material")));
    EXPECT_FALSE(path.IsFor(Asset("Props/Rock.material")));
}

// The delete of a folder holds the path of each file in it, but not one in a folder whose name only starts the same.
TEST(FollowedAssetPathTests, APathThatADeleteHoldsFollowsNoMoveUntilItsFileIsBack)
{
    AssetManager assets;
    const FollowedAssetPath deletedFile(Asset("Props/Rock.material"), &assets);
    const FollowedAssetPath otherFile(Asset("Props2/Rock.material"), &assets);
    FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&assets, Asset("Props"));

    Move(assets, Asset("Props/Rock.material"), Asset("Rock2.material"));
    Move(assets, Asset("Props2/Rock.material"), Asset("Rock3.material"));
    EXPECT_EQ(deletedFile.Get(), Asset("Props/Rock.material"));
    EXPECT_EQ(otherFile.Get(), Asset("Rock3.material"));

    deleted.Release();
    Move(assets, Asset("Props/Rock.material"), Asset("Rock4.material"));
    EXPECT_EQ(deletedFile.Get(), Asset("Rock4.material"));
}

// A file is deleted, a new file gets its path and is deleted too. The undo of the second delete brings only the new
// file back, so only its path follows a move.
TEST(FollowedAssetPathTests, TheUndoOfASecondDeleteReleasesOnlyThePathsOfItsOwnFile)
{
    AssetManager assets;
    const fs::path path = Asset("Rock.material");
    const FollowedAssetPath firstFile(path, &assets);
    FollowedAssetPath::DeletedPaths firstDelete;
    firstDelete.Hold(&assets, path);
    const FollowedAssetPath secondFile(path, &assets);
    FollowedAssetPath::DeletedPaths secondDelete;
    secondDelete.Hold(&assets, path);

    secondDelete.Release();
    Move(assets, path, Asset("Stone.material"));
    EXPECT_EQ(firstFile.Get(), path);
    EXPECT_EQ(secondFile.Get(), Asset("Stone.material"));

    firstDelete.Release();
    Move(assets, path, Asset("Pebble.material"));
    EXPECT_EQ(firstFile.Get(), Asset("Pebble.material"));
}

// An undo step makes a deleted file again. It is then the file of each path that this delete held there, and not of a
// path whose own file an earlier delete took.
TEST(FollowedAssetPathTests, ARestoredFileIsTheFileOfEachPathOfItsDelete)
{
    AssetManager assets;
    const fs::path path = Asset("Rock.material");
    const FollowedAssetPath firstFile(path, &assets);
    FollowedAssetPath::DeletedPaths firstDelete;
    firstDelete.Hold(&assets, path);
    FollowedAssetPath secondFile(path, &assets);
    const FollowedAssetPath secondFileInAnotherStep(path, &assets);
    FollowedAssetPath::DeletedPaths secondDelete;
    secondDelete.Hold(&assets, path);

    secondFile.MarkFileRestored();
    Move(assets, path, Asset("Stone.material"));
    EXPECT_EQ(secondFile.Get(), Asset("Stone.material"));
    EXPECT_EQ(secondFileInAnotherStep.Get(), Asset("Stone.material"));
    EXPECT_EQ(firstFile.Get(), path);
}

TEST(FollowedAssetPathTests, APathFollowsTheMovesOfALaterManagerAtTheSameAddress)
{
    std::optional<AssetManager> assets(std::in_place);
    const FollowedAssetPath ofTheFirst(Asset("Rock.material"), &*assets);
    assets.emplace();
    const FollowedAssetPath ofTheSecond(Asset("Rock.material"), &*assets);

    Move(*assets, Asset("Rock.material"), Asset("Stone.material"));
    EXPECT_EQ(ofTheFirst.Get(), Asset("Rock.material"));
    EXPECT_EQ(ofTheSecond.Get(), Asset("Stone.material"));
}

// A path that a script gives can have other letters than the disk. When the file is deleted later, the path still says
// how it was written.
TEST(FollowedAssetPathTests, APathHasTheLettersThatItsFileHadOnTheDisk)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_followed_letters")};
    const fs::path file = fs::canonical(folder.Path()) / "Props" / "Rock.material";
    fs::create_directory(file.parent_path());
    std::ofstream(file) << "{}";
    const fs::path ofTheAsset = AssetPaths::NormalizePathForMap(file);

    const FollowedAssetPath path(ofTheAsset, nullptr);
    fs::remove(file);
    EXPECT_EQ(path.Get(), file);
    EXPECT_TRUE(path.IsFor(ofTheAsset));

    const fs::path folderWithASeparator = file.parent_path() / "";
    EXPECT_EQ(FollowedAssetPath(folderWithASeparator, nullptr).Get(), folderWithASeparator);
}

// The registry knows a file in a linked folder by the path through the link, so the path stays that one.
TEST(FollowedAssetPathTests, APathThroughALinkedFolderStaysThePathThroughTheLink)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_followed_link")};
    const fs::path root = fs::canonical(folder.Path());
    fs::create_directory(root / "Real");
    std::ofstream(root / "Real" / "Rock.material") << "{}";
    ASSERT_TRUE(TestUtils::MakeFolderLink(root / "Props", root / "Real"));

    const fs::path throughTheLink = root / "Props" / "Rock.material";
    const FollowedAssetPath path(AssetPaths::NormalizePathForMap(throughTheLink), nullptr);
    EXPECT_TRUE(path.IsFor(throughTheLink)) << path.Get();
    EXPECT_EQ(path.Get().filename(), "Rock.material");
}

// The user deletes many files, undoes that, and moves a folder with many others. The delete step holds a path for each
// of its files, and a path that no move names costs no memory request.
TEST(FollowedAssetPathTests, ABatchOfMovesCostsTheSameForOnePathAndForMany)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    std::vector<AssetRename> moves;
    for (int file = 0; file < 20; ++file)
        moves.push_back({GUID::Generate(), Asset(std::format("Old/Rock{}.material", file)),
                         Asset(std::format("New/Rock{}.material", file))});
    const auto allocationsOfTheBatch = [&moves](int paths) -> std::uint64_t
    {
        AssetManager assets;
        std::vector<FollowedAssetPath> followed;
        for (int path = 0; path < paths; ++path)
            followed.emplace_back(Asset(std::format("Tree{}.material", path)), &assets);
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        assets.AssetsRenamed.Invoke(moves);
        return scope.Count();
    };

    const std::uint64_t forOne = allocationsOfTheBatch(1);
    EXPECT_GT(forOne, 0u);
    EXPECT_EQ(allocationsOfTheBatch(200), forOne);
}

} // namespace
} // namespace GameEngine::Editor
