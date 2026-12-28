// Many programs save a file through a backup: they rename it, for example to "rock.png~", and put a new file at its
// name. For the project it is one asset with new content. The tests give the events of the file watcher directly, in
// the order that Windows reports them.

#include <gtest/gtest.h>

#include "AssetDatabase/IAssetDbCache.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "TestTempDir.h"
#include "WatchedFileChangeTestAccess.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <ostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

constexpr const char* kSetting = "test.setting";

class SaveWithBackupTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        fs::create_directories(m_Root);
        Write("rock.png", "rock");
        Write("moss.png", "moss");
        // A removal takes the row out only in a project that had its asset table when it opened.
        ASSERT_NO_FATAL_FAILURE(OpenProject());
        ASSERT_NO_FATAL_FAILURE(SaveAndOpenAgain());
        m_Rock = Registry().GetAssetGUID(m_Root / "rock.png");
        ASSERT_FALSE(m_Rock.IsNull());
        ASSERT_TRUE(Registry().SetMetaValue(m_Root / "rock.png", kSetting, "of the rock"));
    }

    void OpenProject()
    {
        m_Manager.reset();
        m_Manager = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Manager->Initialize(m_Root, nullptr, m_Root / "AssetDatabase.assetdb", m_Root / ".Cache"));
        m_Manager->WaitForStartupScan(kAssetSourceAliasProject);
    }
    void SaveAndOpenAgain()
    {
        ASSERT_TRUE(Registry().SaveToFile({}));
        ASSERT_NO_FATAL_FAILURE(OpenProject());
    }

    AssetRegistry& Registry() { return m_Manager->GetRegistry(); }

    void Write(const std::string& name, const std::string& text)
    {
        std::ofstream(m_Root / name, std::ios::binary | std::ios::trunc) << text;
    }

    // The steps of another program. The project hears each one at once, or all after the last one (HearLater).
    void WriteNew(const std::string& name)
    {
        Write(name, "new content");
        Report(FileChangeType::Created, name);
        Report(FileChangeType::Modified, name);
    }
    void Rename(const std::string& from, const std::string& to)
    {
        fs::rename(m_Root / from, m_Root / to);
        Report(FileChangeType::Renamed, to, from);
    }
    void Remove(const std::string& name)
    {
        ASSERT_TRUE(fs::remove(m_Root / name));
        Report(FileChangeType::Deleted, name);
    }
    void HearLater() { m_HearsLater = true; }
    void Hear()
    {
        m_HearsLater = false;
        for (const FileChangeEvent& event : std::exchange(m_Waiting, {}))
            WatchedFileChangeTestAccess::Report(*m_Manager, event);
    }

    // The project keeps the row of a deleted file while another asset refers to it.
    void ReferToTheRock()
    {
        const GUID moss = Registry().GetAssetGUID(m_Root / "moss.png");
        const auto source = Registry().ProjectSourcePinned();
        ASSERT_TRUE(source && source->Cache);
        ASSERT_TRUE(source->Cache->ReplaceDependencies(moss, std::vector<GUID>{m_Rock}, nullptr));
    }

    void ExpectFinds(const GUID& reference, const std::string& file)
    {
        AssetMetadata found{};
        ASSERT_TRUE(Registry().TryGetAssetMetadata(Registry().ResolveGuid(reference), found))
            << "the reference finds nothing";
        EXPECT_EQ(found.Path.OnDisk().filename(), file);
    }
    void ExpectFindsItself(const std::string& file) { ExpectFinds(Registry().GetAssetGUID(m_Root / file), file); }
    // A scene that names the rock finds `file`, with the import settings of the rock.
    void ExpectTheRockAt(const std::string& file)
    {
        ASSERT_NO_FATAL_FAILURE(ExpectFinds(m_Rock, file));
        EXPECT_EQ(SettingOf(file), "of the rock");
    }
    // An open document follows its file, as the scene editor does.
    EventSubscription FollowRenames(fs::path& openDocument)
    {
        return m_Manager->AssetsRenamed.Subscribe(
            [&openDocument](std::span<const AssetRename> renamed)
            {
                for (const AssetRename& rename : renamed)
                    if (rename.OldPath.filename() == openDocument.filename())
                        openDocument = rename.NewPath;
            });
    }
    std::string SettingOf(const std::string& file)
    {
        std::string setting;
        return Registry().TryGetMetaValue(m_Root / file, kSetting, setting) ? setting : "none";
    }

    TestUtils::ScopedTempDir m_Temp{TestUtils::MakeUniqueTempDirectory("ge_save_with_backup")};
    const fs::path m_Root = m_Temp.Path() / "Assets";
    std::unique_ptr<AssetManager> m_Manager;
    GUID m_Rock;

  private:
    void Report(FileChangeType type, const std::string& name, const std::string& oldName = {})
    {
        FileChangeEvent event;
        event.Type = type;
        event.Path = m_Root / name;
        if (!oldName.empty())
            event.OldPath = m_Root / oldName;
        m_Waiting.push_back(event);
        if (!m_HearsLater)
            Hear();
    }

    std::vector<FileChangeEvent> m_Waiting;
    bool m_HearsLater = false;
};

enum class Backup
{
    Goes,
    IsReplaced,       // the next save renames the file over it, and no removal is heard
    GoesAtTheNextSave // the next save removes it first
};

struct ProgramSave
{
    const char* Name;
    bool WritesInPlace; // else it writes "rock.png.new" and renames that
    Backup EarlierBackup;
    bool IsRenamedBefore = false; // the file got its name in this session, and another asset refers to it
    bool HearsAfterLastStep = false;

    friend void PrintTo(const ProgramSave& save, std::ostream* out) { *out << save.Name; }
};

class EachSaveWithBackupTest : public SaveWithBackupTest, public ::testing::WithParamInterface<ProgramSave>
{
};

} // namespace

TEST_P(EachSaveWithBackupTest, KeepsTheAssetAndItsSettings)
{
    std::string file = "rock.png";
    if (GetParam().IsRenamedBefore)
    {
        Rename(std::exchange(file, "stone.png"), "stone.png");
        ASSERT_NO_FATAL_FAILURE(ReferToTheRock());
    }
    const std::string backup = file + "~";

    if (GetParam().HearsAfterLastStep)
        HearLater();
    for (int save = 0; save < 2; ++save)
    {
        if (!GetParam().WritesInPlace)
            WriteNew(file + ".new");
        if (save > 0 && GetParam().EarlierBackup == Backup::GoesAtTheNextSave)
            ASSERT_NO_FATAL_FAILURE(Remove(backup));
        Rename(file, backup);
        if (GetParam().WritesInPlace)
            WriteNew(file);
        else
            Rename(file + ".new", file);
        if (GetParam().EarlierBackup == Backup::Goes)
            ASSERT_NO_FATAL_FAILURE(Remove(backup));
    }
    Hear();

    EXPECT_EQ(Registry().GetAssetGUID(m_Root / file), m_Rock);
    ExpectTheRockAt(file);
    ASSERT_NO_FATAL_FAILURE(SaveAndOpenAgain());
    ExpectTheRockAt(file);
}

INSTANTIATE_TEST_SUITE_P(
    Programs, EachSaveWithBackupTest,
    ::testing::Values(ProgramSave{"NewFileFirst", false, Backup::Goes},
                      ProgramSave{"NewFileFirstHeardLater", false, Backup::Goes, false, true},
                      ProgramSave{"NewFileFirstBackupIsReplaced", false, Backup::IsReplaced},
                      ProgramSave{"NewFileFirstBackupIsReplacedHeardLater", false, Backup::IsReplaced, false, true},
                      ProgramSave{"NewFileFirstBackupGoesAtTheNextSave", false, Backup::GoesAtTheNextSave},
                      ProgramSave{"InPlace", true, Backup::Goes},
                      ProgramSave{"InPlaceHeardLater", true, Backup::Goes, false, true},
                      ProgramSave{"InPlaceBackupIsReplaced", true, Backup::IsReplaced},
                      ProgramSave{"RenamedFileNewFileFirst", false, Backup::Goes, true},
                      ProgramSave{"RenamedFileInPlace", true, Backup::Goes, true},
                      ProgramSave{"RenamedFileBackupIsReplaced", false, Backup::IsReplaced, true}),
    [](const ::testing::TestParamInfo<ProgramSave>& info) { return std::string(info.param.Name); });

// A program that keeps "chest.blend1" beside "chest.blend": a scene must show the new model at once, not the backup.
TEST_F(SaveWithBackupTest, ASceneShowsTheSavedModelAndNotItsBackup)
{
    WriteNew("chest.blend");
    const GUID chest = Registry().GetAssetGUID(m_Root / "chest.blend");
    fs::path openDocument = m_Root / "chest.blend";
    const EventSubscription subscription = FollowRenames(openDocument);

    WriteNew("chest.blend@");
    Rename("chest.blend", "chest.blend1");
    Rename("chest.blend@", "chest.blend");

    AssetMetadata shown{};
    ASSERT_TRUE(Registry().TryGetAssetMetadata(Registry().ResolveGuid(chest), shown));
    EXPECT_EQ(shown.Path.OnDisk().filename(), "chest.blend");
    EXPECT_EQ(shown.Type, AssetType::Model);
    EXPECT_EQ(openDocument.filename(), "chest.blend");
}

// A person does the same steps with another picture in mind. The name decides, as after a delete.
TEST_F(SaveWithBackupTest, AnotherPictureAtTheNameOfOneThatWasPutAsideTakesItsPlaceAndSettings)
{
    Rename("rock.png", "rock.bak");
    ExpectTheRockAt("rock.bak");

    WriteNew("rock.png");
    ExpectTheRockAt("rock.png");
    EXPECT_FALSE(Registry().GetAssetGUID(m_Root / "rock.bak").IsNull());
    EXPECT_EQ(SettingOf("rock.bak"), "none");
}

TEST_F(SaveWithBackupTest, ANewFileThatIsGoneAgainLeavesTheAssetAtTheBackup)
{
    HearLater();
    Rename("rock.png", "rock.bak");
    WriteNew("rock.png");
    ASSERT_NO_FATAL_FAILURE(Remove("rock.png"));
    Hear();
    ExpectTheRockAt("rock.bak");
}

TEST_F(SaveWithBackupTest, AFileThatGetsAnAssetNameAgainKeepsItsSettings)
{
    Rename("rock.png", "rock.bak");
    Rename("rock.bak", "stone.png");
    ExpectTheRockAt("stone.png");
    WriteNew("rock.png");
    EXPECT_EQ(SettingOf("stone.png"), "of the rock");
    EXPECT_EQ(SettingOf("rock.png"), "none");
}

TEST_F(SaveWithBackupTest, TwoAssetsThatChangePlacesThroughANameOfNoAssetStayThemselves)
{
    const GUID moss = Registry().GetAssetGUID(m_Root / "moss.png");
    Rename("rock.png", "between");
    Rename("moss.png", "rock.png");
    Rename("between", "moss.png");
    ExpectTheRockAt("moss.png");
    EXPECT_EQ(Registry().GetAssetGUID(m_Root / "rock.png"), moss);
}

// "moss.bak" is the moss, not the new content of the rock. The project knows it from this session or from its table:
// by the settings of the moss, or by the reference that leads from the moss to the file.
TEST_F(SaveWithBackupTest, AnAssetThatWasPutAsideStaysItselfAtTheNameOfAnother)
{
    for (const auto& [isKnownFromTheTable, hasSettings] :
         {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}})
    {
        SCOPED_TRACE(::testing::Message() << "known from the table: " << isKnownFromTheTable
                                          << ", with settings: " << hasSettings);
        const GUID moss = Registry().GetAssetGUID(m_Root / "moss.png");
        if (hasSettings)
            ASSERT_TRUE(Registry().SetMetaValue(m_Root / "moss.png", kSetting, "of the moss"));
        Rename("moss.png", "moss.bak");
        if (isKnownFromTheTable)
            ASSERT_NO_FATAL_FAILURE(SaveAndOpenAgain());
        Rename("rock.png", "rock.bak");
        Rename("moss.bak", "rock.png");
        WriteNew("rock.png");

        ExpectFinds(moss, "rock.png");
        EXPECT_EQ(SettingOf("rock.png"), hasSettings ? "of the moss" : "none");
        ExpectTheRockAt("rock.bak");

        Rename("rock.png", "moss.png");
        Rename("rock.bak", "rock.png");
        ExpectTheRockAt("rock.png");
    }
}

// The moss has the name now, so a save of the moss does not move the rock. Otherwise an open document of the rock
// follows to the file of the moss, and its next save replaces the moss.
TEST_F(SaveWithBackupTest, ASaveOfTheAssetThatHasTheNameNowMovesNoOtherOne)
{
    const GUID moss = Registry().GetAssetGUID(m_Root / "moss.png");
    fs::path openDocument = m_Root / "rock.png";
    const EventSubscription subscription = FollowRenames(openDocument);
    Rename("rock.png", "rock.bak");
    Rename("moss.png", "rock.png");
    WriteNew("rock.png");

    EXPECT_EQ(openDocument.filename(), "rock.bak");
    ExpectTheRockAt("rock.bak");
    ExpectFinds(moss, "rock.png");
}

// A program that deletes the old file before it gives the new one its name, with the same temporary name each time.
TEST_F(SaveWithBackupTest, ANewFileAtTheNameOfTheDeletedOneKeepsTheSettings)
{
    std::string file = "rock.png";
    for (const bool isRenamedBefore : {false, true})
    {
        SCOPED_TRACE(::testing::Message() << "renamed before: " << isRenamedBefore);
        if (isRenamedBefore)
        {
            Rename(std::exchange(file, "stone.png"), "stone.png");
            ASSERT_NO_FATAL_FAILURE(ReferToTheRock());
        }
        const std::string temporary = file + ".new";
        for (int save = 0; save < 2; ++save)
        {
            WriteNew(temporary);
            ASSERT_NO_FATAL_FAILURE(Remove(file));
            Rename(temporary, file);
            ExpectTheRockAt(file);
        }

        // The next file at the temporary name is a file of its own.
        WriteNew(temporary);
        ExpectFindsItself(temporary);
        ExpectTheRockAt(file);
        ASSERT_NO_FATAL_FAILURE(SaveAndOpenAgain());
        ExpectFindsItself(temporary);
        ExpectTheRockAt(file);
        EXPECT_EQ(SettingOf(temporary), "none");
        ASSERT_NO_FATAL_FAILURE(Remove(temporary));
    }
}

// The rock was put aside before the moss got its name. The next file at the name is new content of the moss.
TEST_F(SaveWithBackupTest, OnlyTheLastAssetOfANameComesBackToIt)
{
    ASSERT_TRUE(Registry().SetMetaValue(m_Root / "moss.png", kSetting, "of the moss"));
    Rename("rock.png", "rock.bak");
    Rename("moss.png", "rock.png");
    ASSERT_NO_FATAL_FAILURE(Remove("rock.png"));
    WriteNew("rock.png");
    EXPECT_EQ(SettingOf("rock.png"), "of the moss");
    ExpectTheRockAt("rock.bak");
}

TEST_F(SaveWithBackupTest, AnAssetComesBackOnlyToItsLastName)
{
    Rename("rock.png", "rock.bak");
    Rename("rock.bak", "stone.png");
    Rename("stone.png", "stone.bak");
    WriteNew("rock.png");
    EXPECT_EQ(SettingOf("rock.png"), "none");
    WriteNew("stone.png");
    EXPECT_EQ(SettingOf("stone.png"), "of the rock");
}

// A file without an asset type can be data that code loads by its GUID. A parser reads ".dat", and none knows ".level".
TEST_F(SaveWithBackupTest, AReferenceToADataFileFollowsItsRename)
{
    for (const std::string extension : {".dat", ".level"})
    {
        SCOPED_TRACE(extension);
        WriteNew("new" + extension);
        WriteNew("old" + extension);
        const GUID reference = Registry().GetAssetGUID(m_Root / ("new" + extension));
        ASSERT_NO_FATAL_FAILURE(Remove("old" + extension));
        Rename("new" + extension, "old" + extension);
        ExpectFinds(reference, "old" + extension);
        ASSERT_NO_FATAL_FAILURE(SaveAndOpenAgain());
        ExpectFinds(reference, "old" + extension);
    }
}

// The rock was put aside. A file that no parser knows is its new content, and one that a parser reads takes its place.
TEST_F(SaveWithBackupTest, AReferenceToADataFileFindsItAtTheNameOfAnAssetThatWasPutAside)
{
    for (const auto& [file, rock] : {std::pair{"notes.level", "rock.png"}, std::pair{"notes.dat", "rock.bak"}})
    {
        SCOPED_TRACE(file);
        WriteNew(file);
        const GUID reference = Registry().GetAssetGUID(m_Root / file);
        Rename("rock.png", "rock.bak");
        Rename(file, "rock.png");
        ExpectFinds(reference, "rock.png");
        ExpectTheRockAt(rock);
        ASSERT_NO_FATAL_FAILURE(SaveAndOpenAgain());
        ExpectFinds(reference, "rock.png");
    }
}

TEST_F(SaveWithBackupTest, ABackupThatIsPutBackKeepsTheSettings)
{
    Rename("rock.png", "rock.png~");
    WriteNew("rock.png");
    ASSERT_NO_FATAL_FAILURE(Remove("rock.png"));
    Rename("rock.png~", "rock.png");
    ExpectTheRockAt("rock.png");
}
