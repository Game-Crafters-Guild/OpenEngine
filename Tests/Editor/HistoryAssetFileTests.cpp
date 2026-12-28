#include "UndoRedo/History/HistoryAssetFile.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetRename.h"
#include "Assets/MaterialAsset.h"
#include "FileSystem/SharedFileRead.h"
#include "ScopedNewFilesDenied.h"
#include "TestTempDir.h"
#include "UndoRedo/CreateAssetFileCommand.h"
#include "UndoRedo/DeleteAssetPathsCommand.h"
#include "UndoRedo/RenameAssetCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using Editor::UndoRedoService;

namespace
{
constexpr std::string_view kDoesNotLoad = "broken";

// An asset that holds the text of its file. A text that starts with kDoesNotLoad does not load.
class TextAsset final : public Asset
{
  public:
    explicit TextAsset(const std::filesystem::path& path, const GUID& guid = GUID::Generate())
        : Asset(guid, AssetType::Unknown, path)
    {
    }

    bool Load() override
    {
        String text;
        return ReadFileTextShared(GetPath(), text) && Take(text);
    }
    bool LoadFromData(std::span<const uint8> data) override
    {
        return Take({reinterpret_cast<const char*>(data.data()), data.size()});
    }
    void Unload() override
    {
        Text.clear();
        SetState(AssetState::Unloaded);
    }

    std::string Text;

  private:
    bool Take(std::string_view text)
    {
        const bool loads = !text.starts_with(kDoesNotLoad);
        Text = loads ? std::string(text) : std::string();
        SetState(loads ? AssetState::Loaded : AssetState::Failed);
        return loads;
    }
};

// One step that changed the file of an asset from "one" to "two".
class HistoryAssetFileTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        WriteOutside("one");
        ASSERT_TRUE(m_Asset.Load());
        Edit("two");
        ASSERT_EQ(m_History.GetUndoCount(), 1u);
    }

    // As another program or version control writes the file.
    void WriteOutside(std::string_view text) const { std::ofstream(m_File, std::ios::binary) << text; }

    // As an Inspector does: the write is one step.
    void Edit(std::string_view text)
    {
        auto edit = m_History.BeginInteractiveEdit("Text", Editor::MakeAssetFileTarget(m_Asset, nullptr));
        ASSERT_TRUE(edit);
        Save(edit, m_Asset, text);
    }

    // The end of an edit of `asset` that gives its file `text`.
    void Save(UndoRedoService::InteractiveEdit& edit, TextAsset& asset, std::string_view text)
    {
        EXPECT_TRUE(edit.CommitSave(
            [this, &asset, text]
            {
                WriteOutside(text);
                (void)asset.Reload();
                return true;
            }));
    }

    std::string TextOfFile() const
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(m_File, text));
        return std::string(text);
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_history_asset_file")};
    const std::filesystem::path m_File = m_Folder.Path() / "Some.text";
    TextAsset m_Asset{m_File};
    UndoRedoService m_History;
};

// Two materials of a project, which the user edits, deletes and renames. Each action is one step.
class HistoryMaterialFilesTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        std::filesystem::create_directories(m_First.parent_path());
        Write(m_First, 0.1f);
        Write(m_Second, 0.2f);
        ASSERT_TRUE(m_Assets.Initialize(m_First.parent_path()));
        m_Assets.WaitForStartupScan(kAssetSourceAliasProject);
        ASSERT_TRUE(m_Assets.GetRegistry().RegisterAsset(m_First));
        ASSERT_TRUE(m_Assets.GetRegistry().RegisterAsset(m_Second));
    }

    void TearDown() override
    {
        m_History.Clear();
        m_Assets.Shutdown();
    }

    static void Write(const std::filesystem::path& file, float roughness)
    {
        std::ofstream(file, std::ios::binary)
            << std::format(R"({{ "schemaVersion": 3, "properties": {{ "roughness": {} }} }})", roughness);
    }

    // As the Inspector does.
    void Edit(const std::filesystem::path& file, float roughness)
    {
        const GUID guid = m_Assets.GetRegistry().GetAssetGUID(file);
        const auto material = MakeShared<MaterialAsset>(guid, file);
        ASSERT_TRUE(material->Load());
        m_Assets.RegisterLoadedAsset(guid, material);
        auto edit = m_History.BeginInteractiveEdit("Roughness", Editor::MakeAssetFileTarget(*material, &m_Assets));
        ASSERT_TRUE(edit);
        EXPECT_TRUE(edit.CommitSave(
            [&]
            {
                Write(file, roughness);
                return material->Reload() == ReloadOutcome::Reloaded;
            }));
    }

    std::unique_ptr<Editor::IEditorCommand> MakeDelete(const std::filesystem::path& file)
    {
        return std::make_unique<Editor::DeleteAssetPathsCommand>(std::vector{file}, &m_Assets, m_Folder.Path() / "Staging",
                                                                 std::function<void(Editor::ReplayResult)>{});
    }

    // The text of a file, or that it is gone.
    static std::string TextOf(const std::filesystem::path& file)
    {
        String text;
        return ReadFileTextShared(file, text) ? std::string(text) : "gone";
    }
    std::string TextOfBoth() const { return TextOf(m_First) + "\n" + TextOf(m_Second); }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_history_material_files")};
    const std::filesystem::path m_First = m_Folder.Path() / "Assets" / "First.material";
    const std::filesystem::path m_Second = m_Folder.Path() / "Assets" / "Second.material";
    AssetManager m_Assets;
    UndoRedoService m_History;
};
} // namespace

TEST_F(HistoryAssetFileTests, UndoAndRedoPutTheFileAndTheAssetBack)
{
    EXPECT_TRUE(m_History.Undo());
    EXPECT_EQ(TextOfFile(), "one");
    EXPECT_EQ(m_Asset.Text, "one");

    EXPECT_TRUE(m_History.Redo());
    EXPECT_EQ(TextOfFile(), "two");
    EXPECT_EQ(m_Asset.Text, "two");
}

// A pull changed the file after the step. Undo Anyway takes the pulled text away, and Redo brings that text back.
TEST_F(HistoryAssetFileTests, AChangeFromOutsideStopsTheUndoUntilTheUserGivesItUp)
{
    WriteOutside("pulled");

    EXPECT_FALSE(m_History.Undo());
    EXPECT_EQ(TextOfFile(), "pulled");
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
    const std::optional<UndoRedoService::ReplayRefusal> refusal = m_History.GetRefusal();
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->Text, "'Some.text' changed since this step. Undo would take that change away.");
    EXPECT_EQ(refusal->AnywayLabel, "Undo Anyway");
    EXPECT_EQ(refusal->AnywayTooltip, "Takes that change away. Redo brings it back.");

    EXPECT_TRUE(m_History.ReplayAnyway(*refusal));
    EXPECT_EQ(TextOfFile(), "one");
    EXPECT_EQ(m_Asset.Text, "one");
    EXPECT_TRUE(m_History.Redo());
    EXPECT_EQ(TextOfFile(), "pulled") << "the redo lost the text that Undo Anyway took away";
}

// Version control writes a file with other line ends on another machine. That is no change of the text.
TEST_F(HistoryAssetFileTests, OtherLineEndsStopNoUndo)
{
    Edit("first\nsecond\n");
    WriteOutside("first\r\nsecond\r\n");

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "two");
}

// A pull took the edit out again, and nobody loaded the file since. The undo then writes nothing, the asset shows the
// text of the file, and the edit stays in the step for the redo.
TEST_F(HistoryAssetFileTests, AnUndoToTheTextThatAPullBroughtKeepsTheEditForTheRedo)
{
    WriteOutside("one");
    const auto pulled = std::filesystem::last_write_time(m_File) - std::chrono::hours(1);
    std::filesystem::last_write_time(m_File, pulled);

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(std::filesystem::last_write_time(m_File), pulled) << "the undo wrote the text that the file had";
    EXPECT_EQ(m_Asset.Text, "one");
    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "two");
    EXPECT_EQ(m_Asset.Text, "two");
}

// A pull took the edit out again, and the editor has not read the file yet. The asset and its Inspector show what the
// file holds after the undo.
TEST_F(HistoryAssetFileTests, AnUndoThatFindsItsTextLoadsTheAsset)
{
    WriteOutside("one");

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "one");
    EXPECT_EQ(m_Asset.Text, "one") << "the asset still has the text of the edit";
    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
    EXPECT_EQ(m_Asset.Text, "two");
}

// Neither side of the conflict is chosen, so no button may take the file away.
TEST_F(HistoryAssetFileTests, TheMarksOfAMergeStopTheUndoWithoutAChoice)
{
    const std::string merged = "<<<<<<< HEAD\ntwo\n=======\nthree\n>>>>>>> theirs\n";
    WriteOutside(merged);

    EXPECT_FALSE(m_History.Undo());
    const std::optional<UndoRedoService::ReplayRefusal> refusal = m_History.GetRefusal();
    ASSERT_TRUE(refusal);
    EXPECT_NE(refusal->Text.find("Resolve the merge conflict"), std::string::npos) << refusal->Text;
    EXPECT_TRUE(refusal->AnywayLabel.empty());

    EXPECT_FALSE(m_History.ReplayAnyway(*refusal));
    EXPECT_EQ(TextOfFile(), merged);

    WriteOutside("two");
    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "one");
}

TEST_F(HistoryAssetFileTests, AChangeThatDoesNotLoadStopsTheUndoWithoutAChoice)
{
    const std::string broken = std::string(kDoesNotLoad) + " by another program";
    WriteOutside(broken);
    ASSERT_EQ(m_Asset.Reload(), ReloadOutcome::Failed);

    EXPECT_FALSE(m_History.Undo());
    EXPECT_EQ(TextOfFile(), broken);
    const std::optional<UndoRedoService::ReplayRefusal> refusal = m_History.GetRefusal();
    ASSERT_TRUE(refusal);
    EXPECT_NE(refusal->Text.find("does not load now. Repair the file"), std::string::npos) << refusal->Text;
    EXPECT_TRUE(refusal->AnywayLabel.empty());
}

// The step itself left the text that does not load, so the undo is the repair.
TEST_F(HistoryAssetFileTests, AnUndoTakesBackAnEditThatDoesNotLoad)
{
    Edit(kDoesNotLoad);
    ASSERT_TRUE(m_Asset.HasFailed());

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "two");
    EXPECT_TRUE(m_Asset.IsLoaded());
    EXPECT_EQ(m_Asset.Text, "two");
}

// A copy or a tool can write the same text again. The time of the write is no change.
TEST_F(HistoryAssetFileTests, AnotherWriteTimeStopsNoUndo)
{
    WriteOutside("two");
    std::filesystem::last_write_time(m_File, std::filesystem::last_write_time(m_File) + std::chrono::hours(1));

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "one");
}

// Another program deleted the file after the step. Undo Anyway makes it again, and the redo then works as ever.
TEST_F(HistoryAssetFileTests, AnUndoAsksBeforeItMakesAFileAgain)
{
    ASSERT_TRUE(std::filesystem::remove(m_File));

    EXPECT_FALSE(m_History.Undo());
    EXPECT_FALSE(std::filesystem::exists(m_File));
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
    const std::optional<UndoRedoService::ReplayRefusal> refusal = m_History.GetRefusal();
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->Text, "'Some.text' is gone. Undo would make it again.");
    EXPECT_EQ(refusal->AnywayLabel, "Undo Anyway");
    EXPECT_EQ(refusal->AnywayTooltip, "Makes the file again, with its text of that step.");

    EXPECT_TRUE(m_History.ReplayAnyway(*refusal)) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "one");
    EXPECT_EQ(m_Asset.Text, "one");
    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "two");
}

// Another program deleted the folder. No undo can write there, so the user hears it and goes on with the step before.
TEST_F(HistoryAssetFileTests, AnUndoMovesPastAFileWhoseFolderIsGone)
{
    std::vector<std::string> told;
    m_History.SetSkippedStepNotice([&told](const std::string& text) { told.push_back(text); });
    ASSERT_GT(std::filesystem::remove_all(m_Folder.Path()), 0u);

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    EXPECT_EQ(told, std::vector<std::string>{"Undo skipped \"Text\" in Some.text: the folder of the file is gone."});
    EXPECT_FALSE(std::filesystem::exists(m_Folder.Path()));
}

// An edit ends with a save that another program's change stops. The edit is no step.
TEST_F(HistoryAssetFileTests, AnEditThatSavesNothingIsNoStep)
{
    auto edit = m_History.BeginInteractiveEdit("Text", Editor::MakeAssetFileTarget(m_Asset, nullptr));
    m_Asset.Text = "dragged";
    WriteOutside("pulled");

    EXPECT_FALSE(edit.CommitSave([] { return false; }));
    EXPECT_EQ(TextOfFile(), "pulled");
    EXPECT_EQ(m_Asset.Text, "pulled");
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
}

// A color window keeps an asset that the asset manager does not hold any more, and the edits of the window are steps.
// The asset goes with the window, and an undo after that writes only the file.
TEST_F(HistoryAssetFileTests, AnUndoReachesNoAssetThatIsGone)
{
    std::optional<TextAsset> kept(std::in_place, m_File);
    ASSERT_TRUE(kept->Load());
    auto edit = m_History.BeginInteractiveEdit("Text", Editor::MakeAssetFileTarget(*kept, nullptr));
    Save(edit, *kept, "three");
    EXPECT_TRUE(m_History.Undo());
    EXPECT_EQ(kept->Text, "two") << "control: the step reaches the asset for as long as the window has it";
    EXPECT_TRUE(m_History.Redo());

    kept.reset();
    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "two");
}

// The asset manager lets the asset of a step go, the user moves the file, and the asset is loaded again. A step writes
// the file where it is now and reaches only the object that the manager holds.
TEST_F(HistoryAssetFileTests, AStepFollowsItsFileAndTheAssetThatIsLoadedNow)
{
    AssetManager assets;
    const auto first = MakeShared<TextAsset>(m_File);
    ASSERT_TRUE(first->Load());
    assets.RegisterLoadedAsset(first->GetGUID(), first);
    auto edit = m_History.BeginInteractiveEdit("Text", Editor::MakeAssetFileTarget(*first, &assets));
    Save(edit, *first, "three");
    assets.UnregisterLoadedAsset(first->GetGUID());
    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOfFile(), "two");
    EXPECT_EQ(first->Text, "") << "the step loaded an object that the manager let go";
    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();

    const std::filesystem::path moved = m_Folder.Path() / "Moved.text";
    std::filesystem::rename(m_File, moved);
    const std::vector<AssetRename> moves{{first->GetGUID(), m_File, moved}};
    assets.AssetsRenamed.Invoke(moves);
    const auto second = MakeShared<TextAsset>(moved, first->GetGUID());
    ASSERT_TRUE(second->Load());
    assets.RegisterLoadedAsset(second->GetGUID(), second);
    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(second->Text, "two");
    EXPECT_FALSE(std::filesystem::exists(m_File));
    m_History.Clear();
}

// A pull comes while the user drags. The cancel takes the drag back, and the file keeps what the pull brought.
TEST_F(HistoryAssetFileTests, TheCancelOfAnEditKeepsAChangeFromOutside)
{
    auto edit = m_History.BeginInteractiveEdit("Text", Editor::MakeAssetFileTarget(m_Asset, nullptr));
    m_Asset.Text = "dragged";
    WriteOutside("pulled");
    std::filesystem::last_write_time(m_File, std::filesystem::last_write_time(m_File) + std::chrono::seconds(2));

    edit.Cancel();

    EXPECT_EQ(TextOfFile(), "pulled");
    EXPECT_EQ(m_Asset.Text, "pulled");
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
}

// A write without a change makes the file newer, and version control and the file watcher then look at it again.
TEST_F(HistoryAssetFileTests, TheCancelOfAnEditThatWroteNothingWritesNothing)
{
    const auto before = std::filesystem::last_write_time(m_File) - std::chrono::hours(1);
    std::filesystem::last_write_time(m_File, before);

    auto edit = m_History.BeginInteractiveEdit("Text", Editor::MakeAssetFileTarget(m_Asset, nullptr));
    edit.Cancel();

    EXPECT_EQ(std::filesystem::last_write_time(m_File), before);
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
}

// The user edits a material, deletes it, gives another one its name, and makes a new file with the name of that one. A
// step names the file that it changed and not the name, so each undo and each redo writes only its own file.
TEST_F(HistoryMaterialFilesTests, StepsOverADeleteAndARenameFindTheirOwnFiles)
{
    std::vector<std::string> states{TextOfBoth()};
    Edit(m_First, 0.3f);
    states.push_back(TextOfBoth());
    m_History.Execute(MakeDelete(m_First));
    states.push_back(TextOfBoth());
    m_History.Execute(std::make_unique<Editor::RenameAssetCommand>(
        Editor::PlanAssetRename(m_Second, "First"), &m_Assets, std::function<void(const std::filesystem::path&)>{}));
    states.push_back(TextOfBoth());
    Write(m_Second, 0.4f);
    m_History.CommitAlreadyApplied(
        std::make_unique<Editor::CreateAssetFileCommand>("Create Material", m_Second, &m_Assets));
    (void)m_Assets.RegisterCreatedFile(m_Second);
    states.push_back(TextOfBoth());
    ASSERT_EQ(m_History.GetUndoCount(), 4u);

    for (std::size_t step = 4; step-- > 0;)
    {
        SCOPED_TRACE(step);
        EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
        EXPECT_EQ(TextOfBoth(), states[step]);
        EXPECT_EQ(m_History.GetLastError(), "");
    }
    for (std::size_t step = 1; step <= 4; ++step)
    {
        SCOPED_TRACE(step);
        EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
        EXPECT_EQ(TextOfBoth(), states[step]);
        EXPECT_EQ(m_History.GetLastError(), "");
    }
}

// The user deletes a material without a way back, and another program writes a new file with its name. The undo of the
// edit leaves that file alone and tells the user.
TEST_F(HistoryMaterialFilesTests, AnUndoLeavesAnotherFileWithTheNameOfItsOwnAndSaysSo)
{
    Edit(m_First, 0.3f);
    MakeDelete(m_First)->Do();
    ASSERT_EQ(TextOf(m_First), "gone");
    Write(m_First, 0.4f);
    ASSERT_TRUE(m_Assets.GetRegistry().RegisterAsset(m_First));
    const std::string other = TextOf(m_First);
    std::vector<std::string> told;
    m_History.SetSkippedStepNotice([&told](const std::string& text) { told.push_back(text); });

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOf(m_First), other);
    EXPECT_FALSE(m_History.GetRefusal());
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told.front(), "Undo skipped \"Roughness\" in First.material: the file of this step was deleted, and "
                            "another file has its name now.");
    EXPECT_TRUE(m_History.GetHistoryNodes().back().PassedOver);

    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
    EXPECT_EQ(TextOf(m_First), other);
    EXPECT_EQ(told.size(), 2u);
}

// The user deletes a material without a way back and then wants the older steps undone. Undo Anyway makes the file again,
// and it is the file of each of these steps from then on.
TEST_F(HistoryMaterialFilesTests, AFileThatAnUndoMadeAgainIsTheFileOfItsStep)
{
    const std::string authored = TextOf(m_First);
    Edit(m_First, 0.3f);
    const std::string before = TextOf(m_First);
    Edit(m_First, 0.4f);
    const std::string edited = TextOf(m_First);
    MakeDelete(m_First)->Do();

    EXPECT_FALSE(m_History.Undo());
    EXPECT_EQ(TextOf(m_First), "gone");
    const std::optional<UndoRedoService::ReplayRefusal> refusal = m_History.GetRefusal();
    ASSERT_TRUE(refusal);
    EXPECT_TRUE(m_History.ReplayAnyway(*refusal)) << m_History.GetLastError();
    EXPECT_EQ(TextOf(m_First), before);
    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(TextOf(m_First), authored) << "the older step took the file for another one";
    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
    EXPECT_EQ(TextOf(m_First), edited);
}

// Undo Anyway cannot write the deleted file again, and another material then gets its name. The step still knows that
// this is another file and leaves it alone.
TEST_F(HistoryMaterialFilesTests, AnUndoAnywayThatCannotWriteMakesNoOtherFileItsOwn)
{
    Edit(m_First, 0.3f);
    MakeDelete(m_First)->Do();
    EXPECT_FALSE(m_History.Undo());
    const std::optional<UndoRedoService::ReplayRefusal> refusal = m_History.GetRefusal();
    ASSERT_TRUE(refusal);
    {
        const ScopedNewFilesDenied denied(m_First.parent_path());
        ASSERT_TRUE(denied.IsDenied());
        EXPECT_FALSE(m_History.ReplayAnyway(*refusal));
    }
    ASSERT_EQ(TextOf(m_First), "gone");
    std::filesystem::rename(m_Second, m_First);
    ASSERT_TRUE(m_Assets.RenameAssetPath(m_Second, m_First));
    const std::string other = TextOf(m_First);

    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_FALSE(m_History.GetRefusal()) << "the step takes the other material for its own file";
    EXPECT_EQ(TextOf(m_First), other);
}

// Another program deletes a material after an edit, or the user does. The question names the file as the user wrote
// it, and the file that Undo Anyway makes has that name too: another letter case is another file to version control.
TEST_F(HistoryMaterialFilesTests, AFileThatAnUndoMakesAgainHasTheLettersOfItsName)
{
    for (const bool isDeletedOutside : {true, false})
    {
        SCOPED_TRACE(isDeletedOutside);
        Edit(m_First, 0.3f);
        if (isDeletedOutside)
        {
            ASSERT_TRUE(std::filesystem::remove(m_First));
        }
        else
        {
            MakeDelete(m_First)->Do();
        }

        EXPECT_FALSE(m_History.Undo());
        const std::optional<UndoRedoService::ReplayRefusal> refusal = m_History.GetRefusal();
        ASSERT_TRUE(refusal);
        EXPECT_EQ(refusal->Text, "'First.material' is gone. Undo would make it again.");
        EXPECT_TRUE(m_History.ReplayAnyway(*refusal)) << m_History.GetLastError();
        std::vector<std::string> names;
        for (const auto& entry : std::filesystem::directory_iterator(m_First.parent_path()))
            names.push_back(entry.path().filename().string());
        EXPECT_NE(std::ranges::find(names, "First.material"), names.end()) << names.front();
    }
}
