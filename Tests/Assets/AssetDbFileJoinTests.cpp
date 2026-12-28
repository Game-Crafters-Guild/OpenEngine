// Another program can write the .assetdb while a store is open: version control on a change of the branch, a second
// editor, a tool. These tests hold the join of the store with such a file: which side wins for each difference, that
// a save never writes over rows that the store did not read, and what a cut file and merge markers do.

#include <gtest/gtest.h>

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "EngineLogCapture.h"
#include "LaterFileWrite.h"
#include "NewerAssetTable.h"
#include "TestTempDir.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#include <sys/resource.h>
#endif

using namespace GameEngine;
using namespace GameEngine::AssetDatabase;

namespace
{
const GUID kRock("85dc98d2-9d86-4a50-b183-109a0b59c2f8");
const GUID kTree("17709c6e-89d6-4fca-81ba-efb6a856e81e");
const GUID kWell("3f8a1c22-5b4d-4e6f-9a01-7c2d8e5f1b39");
constexpr const char* kFormatLine = R"({"format":"assetdb","version":2})";

AssetRecord Row(const GUID& guid, const std::string& path, std::vector<std::pair<std::string, std::string>> kv = {})
{
    AssetRecord row{};
    row.guid = guid;
    row.path = path;
    row.type = AssetType::Texture;
    row.typeId = "Texture";
    for (auto& [key, value] : kv)
        row.kv[key] = value;
    return row;
}

std::string ReadText(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteText(const std::filesystem::path& file, std::string_view text)
{
    const TestUtils::LaterFileWrite later(file);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

// A store that is open on a file with two rows, and the ways of another program to change that file.
class AssetDbFileJoin : public testing::Test
{
  protected:
    std::filesystem::path m_Folder = TestUtils::MakeUniqueTempDirectory("ge_assetdb_file_join");
    std::filesystem::path m_File = m_Folder / "AssetDatabase.assetdb";
    AssetStore_TextJsonl m_Store{nullptr};

    void SetUp() override
    {
        std::filesystem::create_directories(m_Folder);
        Commit({Row(kRock, "Props/Rock.png", {{"tags", "stone"}, {"usage", "Color"}}), Row(kTree, "Props/Tree.png")});
        ASSERT_TRUE(m_Store.LoadFromFile(m_File, nullptr));
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Folder, ec);
    }

    // Writes the file as version control does: a new file with the rows of a commit.
    void Commit(const std::vector<AssetRecord>& rows, const std::vector<RedirectRecord>& redirects = {})
    {
        const TestUtils::LaterFileWrite later(m_File);
        std::error_code ec;
        std::filesystem::remove(m_File, ec);
        AssetStore_TextJsonl other(nullptr);
        for (const AssetRecord& row : rows)
            ASSERT_TRUE(other.UpsertAsset(row, nullptr));
        for (const RedirectRecord& redirect : redirects)
            ASSERT_TRUE(other.AddRedirect(redirect.from, redirect.to, nullptr));
        ASSERT_TRUE(other.SaveToFile(m_File, nullptr));
    }

    // The path of the row in the open store, or "none".
    std::string PathOf(const GUID& guid) const
    {
        AssetRecord row;
        return m_Store.TryGetAsset(guid, row) ? row.path : "none";
    }

    std::string Setting(const GUID& guid, const std::string& key) const
    {
        std::string value;
        return m_Store.TryGetKeyValue(guid, key, value) ? value : "none";
    }

    // Moves the row of the open store, with its settings.
    void Rename(const GUID& guid, const std::string& path)
    {
        AssetRecord row;
        ASSERT_TRUE(m_Store.TryGetAsset(guid, row));
        row.path = path;
        ASSERT_TRUE(m_Store.UpsertAsset(row, nullptr));
    }

    // Saves the open store and returns the rows of the file by path, each with its settings.
    std::vector<std::string> SaveAndReadRows()
    {
        std::string error;
        EXPECT_TRUE(m_Store.SaveToFile(m_File, &error)) << error;
        AssetStore_TextJsonl reread(nullptr);
        EXPECT_TRUE(reread.LoadFromFile(m_File, nullptr));
        std::vector<std::string> rows;
        for (const AssetRecord& row : reread.EnumerateAssets())
        {
            std::vector<std::string> settings;
            for (const auto& [key, value] : row.kv)
                settings.push_back(" " + key + "=" + value);
            std::ranges::sort(settings);
            std::string text = row.path;
            for (const std::string& setting : settings)
                text += setting;
            rows.push_back(text);
        }
        std::ranges::sort(rows);
        return rows;
    }
};

using Rows = std::vector<std::string>;
} // namespace

TEST_F(AssetDbFileJoin, TheRowsOfAnotherProgramReplaceTheRowsOfTheStore)
{
    // The other branch moved the rock, removed the tree and added the well.
    Commit({Row(kRock, "Moved/Rock.png", {{"tags", "stone"}, {"usage", "Color"}}), Row(kWell, "Props/Well.png")},
           {{kTree, kRock}});
    EXPECT_TRUE(m_Store.IsFileChanged(m_File));
    const StoreFileLook look = m_Store.JoinFileChanges(m_File);
    EXPECT_TRUE(look.Changed);
    EXPECT_EQ(look.State, StoreFileState::Read);
    EXPECT_FALSE(m_Store.JoinFileChanges(m_File).Changed) << "the same file was read twice";

    EXPECT_EQ(PathOf(kRock), "Moved/Rock.png");
    EXPECT_EQ(m_Store.LookupGuidByPath("Props/Rock.png"), std::nullopt);
    EXPECT_EQ(PathOf(kTree), "none");
    EXPECT_EQ(PathOf(kWell), "Props/Well.png");
    EXPECT_EQ(m_Store.ResolveRedirect(kTree), kRock);

    const StoreFileChanges changes = m_Store.TakeFileChanges();
    ASSERT_EQ(changes.Rows.size(), 3u);
    for (const StoreFileChanges::Row& row : changes.Rows)
    {
        const GUID guid = row.Before ? row.Before->guid : row.After->guid;
        EXPECT_EQ(row.Before.has_value(), guid != kWell);
        EXPECT_EQ(row.After.has_value(), guid != kTree);
    }
    ASSERT_EQ(changes.Redirects.size(), 1u);
    EXPECT_EQ(changes.Redirects[0].After, kRock);
    EXPECT_TRUE(m_Store.TakeFileChanges().Empty());

    // Nothing here differs from the file, so a save leaves it as version control wrote it.
    const std::string committed = ReadText(m_File);
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    EXPECT_EQ(ReadText(m_File), committed);
}

// The settings of the last moments are not in the file yet when version control replaces it.
TEST_F(AssetDbFileJoin, ASaveJoinsTheUnsavedSettingWithTheRowsOfAnotherProgram)
{
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));
    ASSERT_TRUE(m_Store.RemoveKeyValue(kRock, "tags", nullptr));
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "usage", "Mask", nullptr));
    Commit({Row(kRock, "Moved/Rock.png", {{"tags", "granite"}, {"usage", "Data"}, {"mips", "off"}}),
            Row(kTree, "Props/Tree.png", {{"mips", "on"}})});

    EXPECT_EQ(SaveAndReadRows(), (Rows{"Moved/Rock.png mips=off usage=Normal", "Props/Tree.png mips=on usage=Mask"}));
}

TEST_F(AssetDbFileJoin, ACompactionKeepsTheRowsOfAnotherProgram)
{
    m_Store.SetCompactionMaxAgeForTesting(std::chrono::steady_clock::duration::zero());
    Commit({Row(kRock, "Props/Rock.png"), Row(kWell, "Props/Well.png")});
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));

    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png usage=Normal", "Props/Well.png"}));
}

// The watcher sees the files before version control writes the database: it removed the row of the old path and
// registered the new path under a new GUID.
TEST_F(AssetDbFileJoin, TheRowThatAFileEventMadeGivesWayToTheRowOfTheFile)
{
    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Moved/Rock.png"), nullptr));
    Commit({Row(kRock, "Moved/Rock.png", {{"tags", "stone"}}), Row(kTree, "Props/Tree.png")});
    m_Store.JoinFileChanges(m_File);

    EXPECT_EQ(PathOf(kRock), "Moved/Rock.png");
    EXPECT_EQ(PathOf(kWell), "none");
    EXPECT_EQ(m_Store.LookupGuidByPath("Moved/Rock.png"), kRock);
    const std::string committed = ReadText(m_File);
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    EXPECT_EQ(ReadText(m_File), committed) << "nothing is left to save";
}

TEST_F(AssetDbFileJoin, AFileThatWasDeletedHereStaysDeletedUnlessItsRowChanged)
{
    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    ASSERT_TRUE(m_Store.RemoveAsset(kTree, nullptr));
    Commit({Row(kRock, "Props/Rock.png", {{"tags", "stone"}, {"usage", "Color"}}), Row(kTree, "Moved/Tree.png")});
    m_Store.JoinFileChanges(m_File);

    EXPECT_EQ(PathOf(kRock), "none");
    EXPECT_EQ(PathOf(kTree), "Moved/Tree.png");
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Moved/Tree.png"}));
}

TEST_F(AssetDbFileJoin, ARemovedRowComesBackAsItWas)
{
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "tags", "marble", nullptr));
    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    EXPECT_EQ(m_Store.RestoreRemovedAsset("Props/Tree.png"), std::nullopt);
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Tree.png"}));
    EXPECT_EQ(m_Store.RestoreRemovedAsset("props/ROCK.png"), kRock);
    EXPECT_EQ(m_Store.RestoreRemovedAsset("Props/Rock.png"), std::nullopt) << "the path has a row";
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=marble usage=Color", "Props/Tree.png"}));

    // A new file came first.
    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Rock.png"), nullptr));
    EXPECT_EQ(m_Store.RestoreRemovedAsset("Props/Rock.png"), std::nullopt);
    EXPECT_EQ(PathOf(kWell), "Props/Rock.png");
}

// Version control compares the bytes, and more lines with the same rows are a change.
TEST_F(AssetDbFileJoin, ARowThatComesBackLeavesTheBytesOfTheFile)
{
    WriteText(m_File, "# A note of a person.\n" + ReadText(m_File));
    for (const bool isRewriteDue : {false, true})
    {
        SCOPED_TRACE(isRewriteDue ? "the last rewrite was long ago" : "the last rewrite was a moment ago");
        m_Store.SetCompactionMaxAgeForTesting(
            isRewriteDue ? std::optional(std::chrono::steady_clock::duration::zero()) : std::nullopt);
        const std::string before = ReadText(m_File);
        ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
        EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Tree.png"}));
        ASSERT_TRUE(m_Store.RemoveAsset(kTree, nullptr));
        EXPECT_EQ(SaveAndReadRows(), Rows{});
        ASSERT_TRUE(m_Store.RestoreRemovedAsset("Props/Rock.png"));
        EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color"}));
        EXPECT_NE(ReadText(m_File), before);
        ASSERT_TRUE(m_Store.RestoreRemovedAsset("Props/Tree.png"));
        EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png"}));
        EXPECT_EQ(ReadText(m_File), before);
        EXPECT_FALSE(m_Store.JoinFileChanges(m_File).Changed) << "the own save is no change of another program";
    }
}

// A person changes a setting or deletes an asset, and version control takes and brings a file after that.
TEST_F(AssetDbFileJoin, ARowThatComesBackKeepsTheEarlierLinesOfTheSession)
{
    const auto removeAndRestoreRock = [this](const Rows& rowsBetween)
    {
        const std::string before = ReadText(m_File);
        ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
        EXPECT_EQ(SaveAndReadRows(), rowsBetween);
        ASSERT_TRUE(m_Store.RestoreRemovedAsset("Props/Rock.png"));
        ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
        EXPECT_EQ(ReadText(m_File), before);
    };
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "tags", "oak", nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    ASSERT_NO_FATAL_FAILURE(removeAndRestoreRock({"Props/Tree.png tags=oak"}));
    ASSERT_TRUE(m_Store.RemoveAsset(kTree, nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    ASSERT_NO_FATAL_FAILURE(removeAndRestoreRock({}));
    ASSERT_NO_FATAL_FAILURE(removeAndRestoreRock({}));
}

TEST_F(AssetDbFileJoin, AChangeBetweenTheRemovalAndTheReturnIsKept)
{
    const auto removeAndRestoreRock = [this](const auto& changeBetween, const auto& changeAfter)
    {
        ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
        ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
        changeBetween();
        ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
        ASSERT_TRUE(m_Store.RestoreRemovedAsset("Props/Rock.png"));
        changeAfter();
    };
    const auto nothing = [] {};
    removeAndRestoreRock([this] { ASSERT_TRUE(m_Store.SetKeyValue(kTree, "tags", "oak", nullptr)); }, nothing);
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png tags=oak"}));

    // With the return in one save: a change of another row, and one of the row itself.
    removeAndRestoreRock(nothing, [this] { ASSERT_TRUE(m_Store.SetKeyValue(kTree, "tags", "elm", nullptr)); });
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png tags=elm"}));
    removeAndRestoreRock(nothing, [this] { ASSERT_TRUE(m_Store.SetKeyValue(kRock, "tags", "marble", nullptr)); });
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=marble usage=Color", "Props/Tree.png tags=elm"}));

    // A new row in the meantime.
    removeAndRestoreRock([this] { ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Well.png"), nullptr)); }, nothing);
    EXPECT_EQ(SaveAndReadRows(),
              (Rows{"Props/Rock.png tags=marble usage=Color", "Props/Tree.png tags=elm", "Props/Well.png"}));
}

// A line after the removal gives the path to another row, and that row is gone too when the first one comes back.
TEST_F(AssetDbFileJoin, ARowComesBackAfterAnotherRowHadItsPath)
{
    AssetRecord rock;
    ASSERT_TRUE(m_Store.TryGetAsset(kRock, rock));
    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Rock.png"), nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    ASSERT_TRUE(m_Store.RemoveAsset(kWell, nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    ASSERT_TRUE(m_Store.UpsertAsset(rock, nullptr));
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png"}));
}

TEST_F(AssetDbFileJoin, AReturnAfterAWriteOfAnotherProgramKeepsItsRows)
{
    AssetRecord rock;
    ASSERT_TRUE(m_Store.TryGetAsset(kRock, rock));
    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    Commit({Row(kTree, "Props/Tree.png"), Row(kWell, "Props/Well.png")});
    ASSERT_TRUE(m_Store.UpsertAsset(rock, nullptr));
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png", "Props/Well.png"}));
}

TEST_F(AssetDbFileJoin, ARemovedRowThatTheFileStillHasComesBackAsTheFileHasIt)
{
    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    Commit({Row(kRock, "Props/Rock.png", {{"tags", "stone"}, {"usage", "Color"}}), Row(kWell, "Props/Well.png")});
    m_Store.JoinFileChanges(m_File);
    EXPECT_EQ(PathOf(kRock), "none");
    EXPECT_EQ(m_Store.RestoreRemovedAsset("Props/Rock.png"), kRock);
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Well.png"}));
}

// The join takes the row from the path of the file, because the row moved here.
TEST_F(AssetDbFileJoin, ARowThatMovedDoesNotComeBackAtItsEarlierPath)
{
    ASSERT_NO_FATAL_FAILURE(Rename(kRock, "Stones/Rock.png"));
    Commit({Row(kRock, "Props/Rock.png", {{"tags", "stone"}, {"usage", "Data"}})});
    m_Store.JoinFileChanges(m_File);
    ASSERT_EQ(PathOf(kRock), "Stones/Rock.png");
    EXPECT_EQ(m_Store.RestoreRemovedAsset("Props/Rock.png"), std::nullopt);
    EXPECT_EQ(PathOf(kRock), "Stones/Rock.png");

    ASSERT_TRUE(m_Store.RemoveAsset(kRock, nullptr));
    EXPECT_EQ(m_Store.RestoreRemovedAsset("Props/Rock.png"), std::nullopt) << "a new file got the GUID of another one";
    EXPECT_EQ(m_Store.RestoreRemovedAsset("Stones/Rock.png"), kRock);
}

TEST_F(AssetDbFileJoin, ANewRowOfThisStoreIsAddedToTheRowsOfAnotherProgram)
{
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Well.png", {{"usage", "Mask"}}), nullptr));
    Commit({Row(kRock, "Props/Rock.png")});

    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png", "Props/Well.png usage=Mask"}));
}

// Both sides imported the same file: the file's settings stand, and one that it lacks is added.
TEST_F(AssetDbFileJoin, ARowThatBothSidesAddedTakesTheSettingsOfTheFile)
{
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Well.png", {{"usage", "Mask"}, {"mips", "off"}}), nullptr));
    Commit({Row(kRock, "Props/Rock.png"), Row(kTree, "Props/Tree.png"),
            Row(kWell, "Props/Well.png", {{"usage", "Color"}})});

    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png", "Props/Tree.png", "Props/Well.png mips=off usage=Color"}));
}

TEST_F(AssetDbFileJoin, ARenameOfThisStoreStandsWhenTheFileKeptThePath)
{
    // The two files swapped their names here, and the rename of the rock left a redirect.
    Rename(kRock, "Props/Swap.png");
    Rename(kTree, "Props/Rock.png");
    Rename(kRock, "Props/Tree.png");
    ASSERT_TRUE(m_Store.AddRedirect(kRock, kWell, nullptr));
    Commit({Row(kRock, "Props/Rock.png", {{"tags", "granite"}}), Row(kTree, "Props/Tree.png")});
    m_Store.JoinFileChanges(m_File);

    EXPECT_EQ(PathOf(kRock), "Props/Tree.png");
    EXPECT_EQ(PathOf(kTree), "Props/Rock.png");
    EXPECT_EQ(Setting(kRock, "tags"), "granite");
    EXPECT_EQ(m_Store.ResolveRedirect(kRock), kWell);
}

TEST_F(AssetDbFileJoin, ARenameOnBothSidesTakesThePathOfTheFile)
{
    Rename(kRock, "Here/Rock.png");
    ASSERT_TRUE(m_Store.AddRedirect(kRock, kWell, nullptr));
    Commit({Row(kRock, "There/Rock.png"), Row(kTree, "Props/Tree.png")});
    m_Store.JoinFileChanges(m_File);

    EXPECT_EQ(PathOf(kRock), "There/Rock.png");
    EXPECT_EQ(m_Store.LookupGuidByPath("Here/Rock.png"), std::nullopt);
    EXPECT_EQ(m_Store.ResolveRedirect(kRock), std::nullopt) << "the redirect of the rename that did not stand";
}

// The path that a rename here took is the path of another row in the file now.
TEST_F(AssetDbFileJoin, ARenameOntoAPathOfTheFileGoesBack)
{
    Rename(kRock, "Props/Well.png");
    Commit({Row(kRock, "Props/Rock.png"), Row(kTree, "Props/Tree.png"), Row(kWell, "Props/Well.png")});
    m_Store.JoinFileChanges(m_File);

    EXPECT_EQ(PathOf(kRock), "Props/Rock.png");
    EXPECT_EQ(PathOf(kWell), "Props/Well.png");
}

TEST_F(AssetDbFileJoin, AChainOfRenamesGoesBackAsAWhole)
{
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "mips", "off", nullptr));
    Rename(kTree, "Props/Well.png");
    Rename(kRock, "Props/Tree.png");
    Commit({Row(kRock, "Props/Rock.png", {{"tags", "stone"}, {"usage", "Color"}}), Row(kTree, "Props/Tree.png"),
            Row(kWell, "Props/Well.png")});
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png mips=off tags=stone usage=Color", "Props/Tree.png", "Props/Well.png"}));
}

TEST_F(AssetDbFileJoin, ARowThatTheFileMovedIsNotMissingAtItsNewPath)
{
    ASSERT_TRUE(m_Store.MarkMissing(kTree, true, nullptr));
    Commit({Row(kRock, "Props/Rock.png"), Row(kTree, "Moved/Tree.png")});
    ASSERT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
    AssetRecord tree;
    ASSERT_TRUE(m_Store.TryGetAsset(kTree, tree));
    EXPECT_EQ(tree.path, "Moved/Tree.png");
    EXPECT_FALSE(tree.missing);
}

TEST_F(AssetDbFileJoin, TheShipRuleOfAFolderIsJoinedLikeASetting)
{
    ASSERT_TRUE(m_Store.SetFolderShipRule("Props", "never", nullptr));
    {
        AssetStore_TextJsonl other(nullptr);
        ASSERT_TRUE(other.LoadFromFile(m_File, nullptr));
        ASSERT_TRUE(other.SetFolderShipRule("Dev", "never", nullptr));
        ASSERT_TRUE(other.SetFolderShipRule("Props", "always", nullptr));
        ASSERT_TRUE(other.SaveToFile(m_File, nullptr));
    }
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));

    const std::string text = ReadText(m_File);
    EXPECT_NE(text.find(R"({"folder_rule":"Dev","ship":"never"})"), std::string::npos) << text;
    EXPECT_NE(text.find(R"({"folder_rule":"Props","ship":"never"})"), std::string::npos) << text;
}

// Two editors, or an editor and a tool, on one project.
TEST_F(AssetDbFileJoin, TwoStoresOnOneFileKeepTheRowsOfEachOther)
{
    AssetStore_TextJsonl second(nullptr);
    ASSERT_TRUE(second.LoadFromFile(m_File, nullptr));
    for (const bool compact : {false, true})
    {
        SCOPED_TRACE(compact ? "each save rewrites the file" : "each save appends");
        const std::string round = compact ? "2" : "1";
        for (AssetStore_TextJsonl* store : {&m_Store, &second})
            store->SetCompactionMaxAgeForTesting(compact ? std::optional(std::chrono::steady_clock::duration::zero())
                                                         : std::nullopt);
        ASSERT_TRUE(m_Store.SetKeyValue(kRock, "first" + round, "yes", nullptr));
        ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
        ASSERT_TRUE(second.SetKeyValue(kRock, "second" + round, "yes", nullptr));
        ASSERT_TRUE(second.SaveToFile(m_File, nullptr));
    }
    EXPECT_EQ(SaveAndReadRows(),
              (Rows{"Props/Rock.png first1=yes first2=yes second1=yes second2=yes tags=stone usage=Color",
                    "Props/Tree.png"}));
}

TEST_F(AssetDbFileJoin, TheOwnSavesAreNoChange)
{
    EXPECT_FALSE(m_Store.IsFileChanged(m_File));
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    EXPECT_FALSE(m_Store.IsFileChanged(m_File)) << "after an append";
    m_Store.SetCompactionThresholdForTesting(1u);
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Color", nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    EXPECT_FALSE(m_Store.IsFileChanged(m_File)) << "after a whole write";
    EXPECT_TRUE(m_Store.TakeFileChanges().Empty());
}

TEST_F(AssetDbFileJoin, AChangeThatIsTakenBackWritesNothing)
{
    const std::string before = ReadText(m_File);
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Well.png"), nullptr));
    ASSERT_TRUE(m_Store.AddRedirect(kWell, kRock, nullptr));
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Color", nullptr));
    ASSERT_TRUE(m_Store.RemoveAsset(kWell, nullptr));
    ASSERT_TRUE(m_Store.RemoveRedirect(kWell, nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    EXPECT_EQ(ReadText(m_File), before);
}

// A disk with a clock of whole seconds: the other file has the size and the time of the seen one.
TEST_F(AssetDbFileJoin, AFileOfTheSameSizeAndSecondIsReadByItsContent)
{
    const auto wholeSecond = std::chrono::floor<std::chrono::seconds>(std::filesystem::last_write_time(m_File));
    std::filesystem::last_write_time(m_File, wholeSecond);
    ASSERT_TRUE(m_Store.LoadFromFile(m_File, nullptr));
    ASSERT_FALSE(m_Store.IsFileChanged(m_File));

    std::string text = ReadText(m_File);
    const size_t at = text.find("stone");
    ASSERT_NE(at, std::string::npos);
    text.replace(at, 5, "slate");
    WriteText(m_File, text);
    std::filesystem::last_write_time(m_File, wholeSecond);

    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "usage", "Mask", nullptr));
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=slate usage=Color", "Props/Tree.png usage=Mask"}));
}

// Version control writes a large file in parts. The first part has fewer rows, and they are not the ones that stay.
TEST_F(AssetDbFileJoin, ACutFileRemovesNoRow)
{
    Commit({Row(kRock, "Moved/Rock.png"), Row(kTree, "Moved/Tree.png")});
    const std::string whole = ReadText(m_File);
    for (const auto& [size, state] :
         {std::pair{size_t{0}, StoreFileState::Damaged},
          std::pair{whole.find("{\"guid\"", 600) + 20, StoreFileState::BrokenLine},
          std::pair{whole.size() - 10, StoreFileState::BrokenLine}})
    {
        SCOPED_TRACE(size);
        WriteText(m_File, whole.substr(0, size));
        const StoreFileLook look = m_Store.JoinFileChanges(m_File);
        EXPECT_TRUE(look.Changed);
        EXPECT_EQ(look.State, state);
        EXPECT_EQ(PathOf(kRock), "Props/Rock.png");
        EXPECT_EQ(PathOf(kTree), "Props/Tree.png");
        EXPECT_TRUE(m_Store.TakeFileChanges().Empty());
    }
    WriteText(m_File, whole);
    EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
    EXPECT_EQ(PathOf(kRock), "Moved/Rock.png");
    EXPECT_EQ(PathOf(kTree), "Moved/Tree.png");
}

// A merge stopped at rows that both branches added. The rows of both sides are in use, and the file is not written
// until a person deletes the markers. Then the rows of both sides stay and the change that waited is saved.
TEST_F(AssetDbFileJoin, AFileWithMergeMarkersIsReadAndNotWritten)
{
    const std::string clean = ReadText(m_File);
    const std::string ours = R"({"guid":"3f8a1c22-5b4d-4e6f-9a01-7c2d8e5f1b39","path":"Ours.png","type":"Texture"})";
    const std::string theirs = R"({"guid":"5c1d9b7a-52fe-4d83-8a6b-0f3e7a9c2d10","path":"Theirs.png","type":"Texture"})";
    const std::string conflicted =
        clean + "<<<<<<< HEAD\n" + ours + "\n||||||| base\n=======\n" + theirs + "\n>>>>>>> two\n";
    WriteText(m_File, conflicted);
    EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Conflicted);
    EXPECT_EQ(m_Store.GetLoadConflicts().size(), 4u);
    EXPECT_EQ(PathOf(kWell), "Ours.png");
    EXPECT_TRUE(m_Store.LookupGuidByPath("Theirs.png").has_value());

    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr)) << "nothing waits for a save";
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "usage", "Mask", nullptr));
    std::string error;
    EXPECT_FALSE(m_Store.SaveToFile(m_File, &error));
    EXPECT_NE(error.find("merge markers"), std::string::npos) << error;
    EXPECT_EQ(ReadText(m_File), conflicted);
    EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Conflicted) << "the state stands without a change";

    WriteText(m_File, clean + ours + "\n" + theirs + "\n");
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Ours.png", "Props/Rock.png tags=stone usage=Color", "Props/Tree.png usage=Mask",
                                       "Theirs.png"}));
    EXPECT_TRUE(m_Store.GetLoadConflicts().empty());
}

// A person ends a conflict by hand and leaves no line end at the end of the file. The next save adds a row.
TEST_F(AssetDbFileJoin, ARowIsNeverAddedToALineWithoutItsEnd)
{
    const std::string clean = ReadText(m_File);
    WriteText(m_File, clean + R"({"guid":"3f8a1c22-5b4d-4e6f-9a01-7c2d8e5f1b39","path":"Theirs.png","type":"Texture"})");
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "usage", "Mask", nullptr));
    EXPECT_EQ(SaveAndReadRows(),
              (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png usage=Mask", "Theirs.png"}));
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "usage", "Data", nullptr));
    EXPECT_EQ(SaveAndReadRows(),
              (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png usage=Data", "Theirs.png"}));
    EXPECT_EQ(ReadText(m_File).find("\n\n"), std::string::npos) << "an empty line for each save";
}

// A person corrects the file by hand and makes a slip. The row of that line is not gone, so the store keeps its rows
// and writes nothing until the line is right. The same holds for a store that opens the file then.
TEST_F(AssetDbFileJoin, AFileWithALineThatIsNoRowIsNotTakenAndNotWritten)
{
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "tags", "wood", nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    const std::string right = ReadText(m_File);
    const size_t rock = right.find(R"({"guid":"85dc98d2)");
    ASSERT_NE(rock, std::string::npos);

    struct Slip
    {
        std::string Text; // in the row of the rock
        std::string Written;
        std::string Problem;
    };
    for (const Slip& slip : {Slip{R"("path":)", R"("path")", "column "}, Slip{"85dc98d2-", "85dc98d-", "no valid GUID"},
                             Slip{R"("path":)", R"("pth":)", "no valid GUID"}})
    {
        SCOPED_TRACE(slip.Written);
        std::string wrong = right;
        wrong.replace(wrong.find(slip.Text, rock), slip.Text.size(), slip.Written);
        const std::string line = "line " + std::to_string(std::count(wrong.begin(), wrong.begin() + rock, '\n') + 1) + " (";

        WriteText(m_File, wrong);
        const StoreFileLook look = m_Store.JoinFileChanges(m_File);
        EXPECT_EQ(look.State, StoreFileState::BrokenLine);
        EXPECT_TRUE(look.BrokenLine.starts_with(line)) << look.BrokenLine;
        EXPECT_NE(look.BrokenLine.find(slip.Problem), std::string::npos) << look.BrokenLine;
        EXPECT_EQ(m_Store.JoinFileChanges(m_File).BrokenLine, look.BrokenLine) << "the state stands without a change";
        EXPECT_EQ(Setting(kRock, "tags"), "stone");
        EXPECT_TRUE(m_Store.TakeFileChanges().Empty());

        AssetStore_TextJsonl opened(nullptr);
        ASSERT_TRUE(opened.LoadFromFile(m_File, nullptr));
        AssetStore_TextJsonl shared(nullptr);
        shared.SetCrossProcessWriteLockFile(m_Folder / "table.lock");
        ASSERT_TRUE(shared.LoadFromFile(m_File, nullptr));
        for (AssetStore_TextJsonl* store : {&m_Store, &opened, &shared})
        {
            EXPECT_TRUE(store->SaveToFile(m_File, nullptr)) << "nothing waits for a save";
            ASSERT_TRUE(store->SetKeyValue(kTree, "usage", store == &opened ? "Mask" : "Data", nullptr));
            std::string error;
            EXPECT_FALSE(store->SaveToFile(m_File, &error));
            EXPECT_NE(error.find(line), std::string::npos) << error;
            EXPECT_EQ(ReadText(m_File), wrong);
        }

        WriteText(m_File, right);
        EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
        EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png tags=wood usage=Data"}));
        for (AssetStore_TextJsonl* store : {&opened, &shared})
        {
            ASSERT_TRUE(store->SaveToFile(m_File, nullptr));
            std::string value;
            EXPECT_TRUE(store->TryGetKeyValue(kRock, "tags", value) && value == "stone");
        }
        WriteText(m_File, right);
        ASSERT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
        (void)m_Store.TakeFileChanges();
    }
}

// A newer version of the engine can mean something else with a row that this one can read. Here the rock and the tree
// swapped their paths. A merge can leave the format lines of two versions, and a newer row can be no row here.
TEST_F(AssetDbFileJoin, AFileOfANewerVersionIsNotTakenAndNotWritten)
{
    const std::string right = ReadText(m_File);
    std::string swapped = TestUtils::AsNewerAssetTable(right);
    const size_t rock = swapped.find("Rock.png");
    const size_t tree = swapped.find("Tree.png");
    ASSERT_TRUE(rock != std::string::npos && tree != std::string::npos);
    swapped.replace(rock, 4, "Tree");
    swapped.replace(tree, 4, "Rock");
    const std::string fix = AssetStore_TextJsonl::DescribeNewerVersion(m_File);

    for (const std::string& newer :
         {swapped, "<<<<<<< ours\n" + right + "=======\n" + swapped + ">>>>>>> theirs\n",
          "<<<<<<< ours\n" + swapped + "=======\n" + right + ">>>>>>> theirs\n", swapped + "{\"kind\":\"new\"}\n"})
    {
        SCOPED_TRACE(newer);
        AssetStore_TextJsonl shared(nullptr);
        shared.SetCrossProcessWriteLockFile(m_Folder / "table.lock");
        ASSERT_TRUE(shared.LoadFromFile(m_File, nullptr));
        WriteText(m_File, newer);
        EXPECT_TRUE(AssetStore_TextJsonl::IsFileOfNewerVersion(m_File));

        AssetStore_TextJsonl opened(nullptr);
        std::string error;
        EXPECT_FALSE(opened.LoadFromFile(m_File, &error));
        EXPECT_TRUE(error.starts_with(fix)) << error;
        EXPECT_EQ(opened.CountAssets(), 0u);

        EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::NewerVersion);
        EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::NewerVersion) << "it stands without a change";
        EXPECT_EQ(PathOf(kRock), "Props/Rock.png");
        EXPECT_TRUE(m_Store.TakeFileChanges().Empty());

        // An added line, and the whole file: a save of a folder rule never adds a line.
        for (AssetStore_TextJsonl* store : {&m_Store, &shared})
        {
            EXPECT_TRUE(store->SaveToFile(m_File, nullptr)) << "nothing waits for a save";
            ASSERT_TRUE(store->SetKeyValue(kTree, "usage", "Data", nullptr));
            EXPECT_FALSE(store->SaveToFile(m_File, &error));
            EXPECT_EQ(error, fix);
            ASSERT_TRUE(store->SetFolderShipRule("Props", "never", nullptr));
            EXPECT_FALSE(store->SaveToFile(m_File, nullptr));
            EXPECT_EQ(ReadText(m_File), newer);
        }

        WriteText(m_File, right);
        EXPECT_FALSE(AssetStore_TextJsonl::IsFileOfNewerVersion(m_File));
        m_Store.ClearFolderShipRule("Props");
        EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png usage=Data"}));
        WriteText(m_File, right);
        ASSERT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
        (void)m_Store.TakeFileChanges();
    }
}

// Some text editors write a byte order mark when a person saves the corrected file.
TEST_F(AssetDbFileJoin, AByteOrderMarkIsNoBrokenLineAndGoesWithTheNextSave)
{
    constexpr std::string_view kMark = "\xEF\xBB\xBF";
    WriteText(m_File, std::string(kMark) + ReadText(m_File));
    EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
    EXPECT_EQ(Setting(kRock, "tags"), "stone");
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "tags", "wood", nullptr));
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png tags=wood"}));
    EXPECT_FALSE(ReadText(m_File).starts_with(kMark));
}

// An editor that ended in the middle of a save left a cut line at the end. No person knows of it, so a store that
// opens the file says what it drops, and its next save writes the file whole.
TEST_F(AssetDbFileJoin, ACutLastLineAtALoadIsDroppedWithAMessage)
{
    WriteText(m_File, ReadText(m_File) + R"({"guid":"3f8a1c22-5b4d)");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(m_Store.LoadFromFile(m_File, nullptr));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, R"(without it: {"guid":"3f8a1c22-5b4d)"), 1u);
    EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "usage", "Mask", nullptr));
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png usage=Mask"}));
    EXPECT_EQ(ReadText(m_File).find("3f8a1c22"), std::string::npos);
}

#if !defined(_WIN32)
// A full disk takes a part of the rows that a save adds. The limit for the size of a file stands for the disk.
TEST_F(AssetDbFileJoin, ASaveThatStopsInTheMiddleLeavesNoCutLine)
{
    const std::string before = ReadText(m_File);
    ASSERT_TRUE(m_Store.SetKeyValue(kTree, "usage", "Mask", nullptr));
    std::string error;
    Logger::Log::Flush(); // the limit is for each file of the process, also for its log
    {
        struct rlimit whole{};
        ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &whole), 0);
        struct rlimit full = whole;
        full.rlim_cur = before.size() + 20;
        const auto previous = std::signal(SIGXFSZ, SIG_IGN);
        ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &full), 0);
        const bool isSaved = m_Store.SaveToFile(m_File, &error);
        ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &whole), 0);
        std::signal(SIGXFSZ, previous);
        ASSERT_FALSE(isSaved);
    }
    EXPECT_NE(error.find("Failed while appending"), std::string::npos) << error;
    EXPECT_EQ(ReadText(m_File), before);
    EXPECT_EQ(m_Store.JoinFileChanges(m_File).State, StoreFileState::Read);
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Color", "Props/Tree.png usage=Mask"}));
}
#endif

// The editor closes while the conflict stands. The next session joins the changes with the file as it is then.
TEST_F(AssetDbFileJoin, UnsavedChangesWaitInAnotherFileForTheNextSession)
{
    const std::filesystem::path waiting = m_Folder / ".Editor" / "waiting.assetdb";
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "wrap", "clamp", nullptr));
    ASSERT_TRUE(m_Store.RemoveKeyValue(kRock, "tags", nullptr));
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Well.png"), nullptr));
    ASSERT_TRUE(m_Store.RemoveAsset(kTree, nullptr));
    ASSERT_TRUE(m_Store.AddRedirect(kTree, kWell, nullptr));
    ASSERT_TRUE(m_Store.SetFolderShipRule("Props", "never", nullptr));
    ASSERT_TRUE(m_Store.WriteUnsavedChanges(waiting, nullptr));

    Commit({Row(kRock, "Moved/Rock.png", {{"tags", "stone"}, {"usage", "Data"}, {"mips", "off"}}),
            Row(kTree, "Props/Tree.png")});
    ASSERT_TRUE(m_Store.LoadFromFile(m_File, nullptr));
    std::string error;
    ASSERT_TRUE(m_Store.ReadUnsavedChanges(waiting, &error)) << error;
    EXPECT_EQ(m_Store.ResolveRedirect(kTree), kWell);
    ASSERT_EQ(m_Store.ListFolderShipRules().size(), 1u);
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Moved/Rock.png mips=off usage=Data wrap=clamp", "Props/Well.png"}))
        << "the usage changed in the table after the session, so its value is the newer one";
}

TEST_F(AssetDbFileJoin, UnsavedChangesOfANewerVersionWaitForIt)
{
    const std::filesystem::path waiting = m_Folder / ".Editor" / "waiting.assetdb";
    std::filesystem::create_directories(waiting.parent_path());
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));
    ASSERT_TRUE(m_Store.WriteUnsavedChanges(waiting, nullptr));
    WriteText(waiting, TestUtils::AsNewerAssetTable(ReadText(waiting)));

    ASSERT_TRUE(m_Store.LoadFromFile(m_File, nullptr));
    std::string error;
    EXPECT_FALSE(m_Store.ReadUnsavedChanges(waiting, &error));
    EXPECT_EQ(error, AssetStore_TextJsonl::DescribeNewerVersion(waiting));
    EXPECT_EQ(Setting(kRock, "usage"), "Color");
}

// While the changes of a session wait, the other side deletes two of the assets. The one that the session renamed keeps
// its GUID, because the renamed file is still there. The change to the other one goes, and so do the values that are
// older than the ones of the file. The log names each.
TEST_F(AssetDbFileJoin, AWaitingChangeThatIsOlderThanTheFileIsNamed)
{
    const std::filesystem::path waiting = m_Folder / ".Editor" / "waiting.assetdb";
    const GUID gate("5d0c7e54-3c0e-4b51-8f0e-0b9d3f6a7c11");
    const GUID lost("a41b9d02-7c35-4e8a-b6f1-2d9e0c5a7b63");
    ASSERT_TRUE(m_Store.UpsertAsset(Row(kWell, "Props/Well.png"), nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "tags", "granite", nullptr));
    ASSERT_TRUE(m_Store.AddRedirect(lost, kRock, nullptr));
    Rename(kTree, "Props/Oak.png");
    ASSERT_TRUE(m_Store.SetKeyValue(kWell, "tags", "water", nullptr));
    ASSERT_TRUE(m_Store.UpsertAsset(Row(gate, "Props/Gate.png", {{"tags", "wood"}}), nullptr));
    ASSERT_TRUE(m_Store.SetFolderShipRule("Props", "never", nullptr));
    ASSERT_TRUE(m_Store.WriteUnsavedChanges(waiting, nullptr));

    Commit({Row(kWell, "Props/Well.png", {{"tags", "deep"}}), Row(gate, "Props/Gate.png", {{"tags", "iron"}})});
    AssetStore_TextJsonl other(nullptr);
    ASSERT_TRUE(other.LoadFromFile(m_File, nullptr));
    ASSERT_TRUE(other.SetFolderShipRule("Props", "always", nullptr));
    ASSERT_TRUE(other.SaveToFile(m_File, nullptr));
    ASSERT_TRUE(m_Store.LoadFromFile(m_File, nullptr));

    std::vector<std::string> lines;
    {
        const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(m_Store.ReadUnsavedChanges(waiting, nullptr));
        Logger::Log::Flush();
    }
    EXPECT_EQ(m_Store.ListFolderShipRules().front().ship, "always");
    EXPECT_EQ(m_Store.ResolveRedirect(lost), std::nullopt) << "it leads to an asset that is gone";
    EXPECT_EQ(PathOf(kTree), "Props/Oak.png");
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Gate.png tags=iron", "Props/Oak.png", "Props/Well.png tags=deep"}));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "The asset 'Props/Rock.png' is not in the asset database"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "keeps 'deep'. The other side had 'water'."), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "keeps 'iron'. The other side had 'wood'."), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "keeps 'always'. The other side had 'never'."), 1u);
}

// A setting changed here and in the file. The own value wins while the project is open, and the log names the other
// one.
TEST_F(AssetDbFileJoin, TheValueThatLosesInAnOpenProjectIsNamed)
{
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "tags", "granite", nullptr));
    Commit({Row(kRock, "Props/Rock.png", {{"tags", "slate"}, {"usage", "Color"}}), Row(kTree, "Props/Tree.png")});
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=granite usage=Color", "Props/Tree.png"}));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "'tags' of 'Props/Rock.png'"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "keeps 'granite'. The other side had 'slate'."), 1u);
}

// The owner of a store writes into the file which version of its content the rows were compared with.
TEST_F(AssetDbFileJoin, TheContentVersionIsKeptInTheFormatLine)
{
    EXPECT_EQ(m_Store.GetContentVersion(), "");
    EXPECT_TRUE(m_Store.SetContentVersion("2.1.0"));
    EXPECT_FALSE(m_Store.SetContentVersion("2.1.0")) << "the present version is no change";
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr));
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_File, nullptr)) << "adds a line to the file";
    const std::string text = ReadText(m_File);
    EXPECT_NE(text.find("{\"format\":\"assetdb\",\"version\":2,\"content_version\":\"2.1.0\"}\n"), std::string::npos)
        << text;
    AssetStore_TextJsonl next(nullptr);
    ASSERT_TRUE(next.LoadFromFile(m_File, nullptr));
    EXPECT_EQ(next.GetContentVersion(), "2.1.0");
}

// A merge can leave the format lines of both sides, and a tool can write a version that is no text.
TEST_F(AssetDbFileJoin, AContentVersionThatIsNotClearIsUnknown)
{
    const std::string one = R"({"format":"assetdb","version":2,"content_version":"1"})" "\n";
    const std::string two = R"({"format":"assetdb","version":2,"content_version":"2"})" "\n";
    const auto versionIn = [this](const std::string& lines) {
        WriteText(m_File, lines + R"({"guid":")" + kRock.ToString() + R"(","path":"Props/Rock.png"})" + "\n");
        AssetStore_TextJsonl store(nullptr);
        EXPECT_TRUE(store.LoadFromFile(m_File, nullptr));
        EXPECT_EQ(store.CountAssets(), 1u);
        return store.GetContentVersion();
    };
    EXPECT_EQ(versionIn(one), "1");
    EXPECT_EQ(versionIn(one + one), "1");
    EXPECT_EQ(versionIn(one + two), "");
    EXPECT_EQ(versionIn("<<<<<<< ours\n" + one + "=======\n" + two + ">>>>>>> theirs\n"), "");
    EXPECT_EQ(versionIn(R"({"format":"assetdb","version":2,"content_version":1})" "\n"), "");
    EXPECT_EQ(versionIn(std::string(kFormatLine) + "\n"), "");
}

TEST_F(AssetDbFileJoin, TheContentVersionOfTheFileWinsWhenItChangedThere)
{
    ASSERT_TRUE(m_Store.SetContentVersion("2"));
    Commit({Row(kRock, "Props/Rock.png", {{"tags", "slate"}}), Row(kTree, "Props/Tree.png")});
    ASSERT_TRUE(m_Store.JoinFileChanges(m_File).Changed);
    EXPECT_EQ(m_Store.GetContentVersion(), "2") << "only the rows of the file changed";

    std::string text = ReadText(m_File);
    text.replace(text.find(kFormatLine), std::string_view(kFormatLine).size(),
                 R"({"format":"assetdb","version":2,"content_version":"3"})");
    WriteText(m_File, text);
    ASSERT_TRUE(m_Store.JoinFileChanges(m_File).Changed);
    EXPECT_EQ(m_Store.GetContentVersion(), "3");
}

// A save to another file is a copy. The changes still wait for the own file.
TEST_F(AssetDbFileJoin, ASaveToAnotherFileLeavesTheStoreOnItsOwnFile)
{
    ASSERT_TRUE(m_Store.SetKeyValue(kRock, "usage", "Normal", nullptr));
    ASSERT_TRUE(m_Store.SaveToFile(m_Folder / "Copy.assetdb", nullptr));
    EXPECT_FALSE(m_Store.IsFileChanged(m_File));
    EXPECT_EQ(SaveAndReadRows(), (Rows{"Props/Rock.png tags=stone usage=Normal", "Props/Tree.png"}));
}
