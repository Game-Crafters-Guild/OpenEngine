// The Day Cycle window: the working copy it shares with the profile's inspector, and its scrub of the
// scene's time of day through the world's preview hour on the production sky system.

#include "DayCycleEditorTestFixture.h"

#include "Assets/AssetFileLook.h"
#include "Assets/FollowedAssetPath.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Transform.h"
#include "DayCycle/DayCycleAxis.h"
#include "DayCycle/DayCycleProfile/DayCycleProfileControls.h"
#include "DayCycle/DayCycleScrub.h"
#include "DayCycle/DayCycleWindow/DayCycleWindow.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Panels/SaveSceneChangesModal.h"
#include "UI/Controls/CurveField.h"
#include "UI/UIManager.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include "SceneViewNoticeRecorder.h"
#include "ScopedReadOnlyFile.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Editor;
using namespace GameEngine::DayCycleEditorTesting;

namespace
{
// The Marsh profile of another person, in which the second key of the first track has this value.
std::string PulledMarsh(float value)
{
    DayCycleProfileData profile;
    std::string error;
    EXPECT_TRUE(ParseDayCycleProfile(kMarshProfile, profile, error)) << error;
    profile.Tracks.front().Keys.Keys[1].Value = value;
    return WriteDayCycleProfile(profile);
}
} // namespace

// The window opens the shipped Default by its place in the editor source; the asset browser hands the
// inspector the same file under the path the registry stores. Both are one profile, so one copy.
TEST_F(DayCycleEditorTests, TheWindowAndTheInspectorOpenTheShippedDefaultAsOneCopy)
{
    DayCycleWindow window(Services());
    ASSERT_NE(window.GetProfile(), nullptr);
    DayCycleProfile asset = RegisteredAsset(ShippedDefault());
    UIElement inspector;
    BuildInspector(inspector, asset);
    EXPECT_EQ(DayCycleWorkingCopy::MostRecent().get(), window.GetProfile().get())
        << "the inspector opened a second copy of " << asset.GetPath().Shown() << " beside "
        << window.GetProfile()->GetPath();
}

// An edit on either surface is the other's: one undo step, one unsaved mark, one profile. The window's
// layout binds only under a UI manager, so the window is read through the copy it shows.
TEST_F(DayCycleEditorTests, TheInspectorAndTheWindowShareOneWorkingCopy)
{
    DayCycleProfile asset = RegisteredAsset(WriteProjectProfile(kMarshProfile));
    UIElement inspector;
    BuildInspector(inspector, asset);
    DayCycleWindow window(Services());
    ASSERT_NE(window.GetProfile(), nullptr);
    EXPECT_EQ(window.GetProfile().get(), DayCycleWorkingCopy::MostRecent().get())
        << "the window shows the profile the inspector opened";

    CurveField* inspectorGraph = All<CurveField>(inspector).front();
    inspectorGraph->DeleteKey(1);
    window.Refresh();
    EXPECT_EQ(window.GetProfile()->GetData().Tracks.front().Keys.KeyCount, 2u)
        << "the window's profile did not take the inspector's edit";
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_TRUE(window.GetProfile()->IsDirty());
    EXPECT_TRUE(HasText(inspector, "Unsaved changes"));

    Undo.Undo();
    EXPECT_EQ(window.GetProfile()->GetData().Tracks.front().Keys.KeyCount, 3u);
    EXPECT_EQ(inspectorGraph->GetKeys().size(), 3u);
    EXPECT_FALSE(window.GetProfile()->IsDirty());
    EXPECT_FALSE(HasText(inspector, "Unsaved changes"));

    // One Save, from either surface, clears the mark on both.
    Undo.Redo();
    std::string error;
    ASSERT_EQ(window.GetProfile()->Save(error), DocumentSave::Saved) << error;
    EXPECT_FALSE(HasText(inspector, "Unsaved changes"));
    DayCycleProfileData saved;
    ASSERT_TRUE(ParseDayCycleProfile(ReadText(Root / "Project" / "DayCycles" / "Marsh.daycycle.json"), saved, error))
        << error;
    EXPECT_EQ(saved.Tracks.front().Keys.KeyCount, 2u);
}

// Save a copy moves the edits into the copy: the shipped profile goes back to its file and shows no
// unsaved mark, and the copy is the one the window shows.
TEST_F(DayCycleEditorTests, SaveACopyMovesTheEditsIntoTheCopy)
{
    std::string error;
    const std::shared_ptr<DayCycleWorkingCopy> shipped = DayCycleWorkingCopy::Open(Assets, ShippedDefault(), error);
    ASSERT_NE(shipped, nullptr) << error;
    DayCycleProfileData edited = shipped->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    shipped->Commit(edited, "Edit", &Undo);
    const std::shared_ptr<DayCycleWorkingCopy> copy = shipped->SaveCopy(error);
    ASSERT_NE(copy, nullptr) << error;
    EXPECT_FALSE(shipped->IsDirty());
    EXPECT_FLOAT_EQ(shipped->GetData().Tracks.front().Keys.Keys[1].Value, -1.5f);
    EXPECT_FALSE(copy->IsDirty());
    EXPECT_FLOAT_EQ(copy->GetData().Tracks.front().Keys.Keys[1].Value, -2.0f);
    EXPECT_EQ(copy->GetData().Name, "Default copy") << "the copy reads like the shipped profile";
    EXPECT_EQ(copy->GetPath().filename(), "Default copy.daycycle.json");
    EXPECT_EQ(DayCycleWorkingCopy::MostRecent().get(), copy.get());
}

// The question before a quit names each unsaved profile. Its Save writes the project's profile in place and the edits
// of a shipped one into a copy, as the question says, and gives the reason for each that is not saved. Another project
// without a save drops the edits.
TEST_F(DayCycleEditorTests, TheQuestionBeforeAQuitIsForTheProfilesToo)
{
    std::string error;
    const std::filesystem::path marshFile = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, marshFile, error);
    ASSERT_NE(marsh, nullptr) << error;
    const std::shared_ptr<DayCycleWorkingCopy> shipped = DayCycleWorkingCopy::Open(Assets, ShippedDefault(), error);
    ASSERT_NE(shipped, nullptr) << error;
    const auto edit = [this](DayCycleWorkingCopy& profile, float value)
    {
        DayCycleProfileData edited = profile.GetData();
        edited.Tracks.front().Keys.Keys[1].Value = value;
        profile.Commit(edited, "Edit", &Undo);
    };
    EXPECT_TRUE(NamesOfAllUnsavedDocuments().empty());
    edit(*marsh, -2.0f);
    edit(*shipped, -2.0f);
    EXPECT_EQ(NamesOfAllUnsavedDocuments(),
              (std::vector<std::string>{"Marsh.daycycle.json", "Default.daycycle.json (as a copy in the project)"}));

    UIElement root;
    std::vector<std::string> notSaved;
    const auto save = [&](UIElement* questionRoot)
    { SaveAllUnsavedDocuments(questionRoot, [&](std::vector<std::string> texts) { notSaved = std::move(texts); }); };
    {
        const TestUtils::ScopedReadOnlyFile readOnly(marshFile);
        save(&root);
    }
    ASSERT_EQ(notSaved.size(), 1u);
    EXPECT_NE(notSaved.front().find("'Marsh.daycycle.json' was not saved"), std::string::npos) << notSaved.front();
    EXPECT_EQ(NamesOfAllUnsavedDocuments(), std::vector<std::string>{"Marsh.daycycle.json"});
    EXPECT_TRUE(std::filesystem::exists(marshFile.parent_path() / "Default copy.daycycle.json"));

    save(&root);
    EXPECT_TRUE(notSaved.empty());
    DayCycleProfileData saved;
    ASSERT_TRUE(ParseDayCycleProfile(ReadText(marshFile), saved, error)) << error;
    EXPECT_FLOAT_EQ(saved.Tracks.front().Keys.Keys[1].Value, -2.0f);

    // Nobody read a question, so the text says where the edits of the shipped profile are.
    edit(*shipped, -2.0f);
    save(nullptr);
    ASSERT_EQ(notSaved.size(), 1u);
    EXPECT_NE(notSaved.front().find("Default copy1.daycycle.json"), std::string::npos) << notSaved.front();

    edit(*marsh, -3.0f);
    DiscardAllUnsavedDocuments();
    EXPECT_TRUE(NamesOfAllUnsavedDocuments().empty());
    EXPECT_EQ(DayCycleWorkingCopy::MostRecent(), nullptr);
}

// The user renames the file of a profile that has unsaved edits. The save writes them under the new name.
TEST_F(DayCycleEditorTests, TheSaveFollowsAProfileThatTheUserRenamed)
{
    std::string error;
    const std::filesystem::path marshFile = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, marshFile, error);
    ASSERT_NE(marsh, nullptr) << error;
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);

    const std::filesystem::path fenFile = marshFile.parent_path() / "Fen.daycycle.json";
    std::filesystem::rename(marshFile, fenFile);
    const AssetRename move{Assets.ResolveAssetGuid(marshFile), marshFile, fenFile};
    Assets.AssetsRenamed.Invoke(std::span(&move, 1u));
    EXPECT_EQ(NamesOfAllUnsavedDocuments(), std::vector<std::string>{"Fen.daycycle.json"});
    EXPECT_EQ(marsh->Save(error), DocumentSave::Saved) << error;
    EXPECT_FALSE(std::filesystem::exists(marshFile)) << "the profile is back under its old name";
    DayCycleProfileData saved;
    ASSERT_TRUE(ParseDayCycleProfile(ReadText(fenFile), saved, error)) << error;
    EXPECT_FLOAT_EQ(saved.Tracks.front().Keys.Keys[1].Value, -2.0f);
}

// A pull changed the file of a profile with an unsaved edit. Each save asks first: Save, and the save before a quit.
// Without a screen the edit goes into a new profile, and the profile shows its file again.
TEST_F(DayCycleEditorTests, ASaveDoesNotReplaceAProfileThatChangedOnDisk)
{
    std::string error;
    const std::filesystem::path file = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, file, error);
    ASSERT_NE(marsh, nullptr) << error;
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);
    const std::string pulled = PulledMarsh(-3.0f);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << pulled;

    EXPECT_EQ(marsh->Save(error), DocumentSave::ChangedOnDisk);
    UIElement window;
    int ends = 0;
    SaveAllUnsavedDocuments(&window, [&ends](std::vector<std::string>) { ++ends; });
    auto* question = dynamic_cast<SaveSceneChangesModal*>(window.FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_NE(question, nullptr);
    question->ChooseCancel();
    EXPECT_EQ(ends, 0);
    EXPECT_EQ(ReadText(file), pulled);

    std::vector<std::string> texts;
    SaveAllUnsavedDocuments(nullptr, [&](std::vector<std::string> given) { ++ends; texts = std::move(given); });
    EXPECT_EQ(ends, 1);
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_NE(texts.front().find("in the new profile"), std::string::npos) << texts.front();
    EXPECT_EQ(ReadText(file), pulled);
    EXPECT_FLOAT_EQ(marsh->GetData().Tracks.front().Keys.Keys[1].Value, -3.0f);
    EXPECT_FLOAT_EQ(DayCycleWorkingCopy::MostRecent()->GetData().Tracks.front().Keys.Keys[1].Value, -2.0f);
    EXPECT_TRUE(NamesOfAllUnsavedDocuments().empty());
}

TEST_F(DayCycleEditorTests, ReplaceWritesTheEditsOverTheProfileThatChangedOnDisk)
{
    std::string error;
    const std::filesystem::path file = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, file, error);
    ASSERT_NE(marsh, nullptr) << error;
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << PulledMarsh(-3.0f);

    UIElement window;
    int ends = 0;
    SaveAllUnsavedDocuments(&window, [&ends](std::vector<std::string>) { ++ends; });
    auto* question = dynamic_cast<SaveSceneChangesModal*>(window.FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_NE(question, nullptr);
    question->ChooseDontSave();
    EXPECT_EQ(ends, 1);
    DayCycleProfileData saved;
    ASSERT_TRUE(ParseDayCycleProfile(ReadText(file), saved, error)) << error;
    EXPECT_FLOAT_EQ(saved.Tracks.front().Keys.Keys[1].Value, -2.0f);
}

// A profile without unsaved edits takes the text of its file. An undo of the edit from before does not put the old
// profile back, so a save changes no value of the pull.
TEST_F(DayCycleEditorTests, AnUndoKeepsTheProfileThatCameFromOutsideUntilTheUserGivesItUp)
{
    std::string error;
    const std::filesystem::path file = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, file, error);
    ASSERT_NE(marsh, nullptr) << error;
    const auto value = [&marsh] { return marsh->GetData().Tracks.front().Keys.Keys[1].Value; };
    const float before = value();
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);
    ASSERT_EQ(marsh->Save(error), DocumentSave::Saved) << error;

    std::ofstream(file, std::ios::binary | std::ios::trunc) << PulledMarsh(-3.0f);
    const GUID guid = Assets.ResolveAssetGuid(file);
    Assets.FilesChanged.Invoke(std::span(&guid, 1u));
    for (int read = 0; read < 2; ++read)
    {
        EXPECT_FLOAT_EQ(value(), -2.0f);
        std::this_thread::sleep_for(AssetFileLook::kInterval);
        TakeNewTextsOfAllDocuments(&Undo);
    }
    EXPECT_FLOAT_EQ(value(), -3.0f);
    EXPECT_FALSE(marsh->IsDirty());

    EXPECT_FALSE(Undo.Undo());
    EXPECT_FLOAT_EQ(value(), -3.0f);
    EXPECT_FALSE(marsh->IsDirty());
    ASSERT_TRUE(Undo.GetRefusal().has_value());
    EXPECT_TRUE(Undo.ReplayAnyway(*Undo.GetRefusal()));
    EXPECT_FLOAT_EQ(value(), before);
    EXPECT_TRUE(Undo.Redo());
    EXPECT_FLOAT_EQ(value(), -3.0f);
}

// The user drags a key against the limit of its track, so the profile shows the data of its file. A pull waits for the
// end of the drag, because the next step of the drag would write the keys from before over it.
TEST_F(DayCycleEditorTests, AProfileThatTheUserDragsTakesTheNewTextAfterTheDrag)
{
    std::string error;
    const std::filesystem::path file = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, file, error);
    ASSERT_NE(marsh, nullptr) << error;
    const auto value = [&marsh] { return marsh->GetData().Tracks.front().Keys.Keys[1].Value; };
    const DayCycleProfileData atLimit = marsh->GetData();
    marsh->Preview(atLimit);
    ASSERT_FALSE(marsh->IsDirty());

    std::ofstream(file, std::ios::binary | std::ios::trunc) << PulledMarsh(-3.0f);
    const GUID guid = Assets.ResolveAssetGuid(file);
    Assets.FilesChanged.Invoke(std::span(&guid, 1u));
    const auto takeNewTexts = []
    {
        for (int read = 0; read < 2; ++read)
        {
            std::this_thread::sleep_for(AssetFileLook::kInterval);
            TakeNewTextsOfAllDocuments(nullptr);
        }
    };
    takeNewTexts();
    EXPECT_FLOAT_EQ(value(), -1.5f) << "the pull came into the drag";

    marsh->Commit(atLimit, "Edit", &Undo);
    takeNewTexts();
    EXPECT_FLOAT_EQ(value(), -3.0f);
}

// The Save button of the Day Cycle window. A second pull comes while the question about the first one is open, and the
// user did not see it, so Replace asks again.
TEST_F(DayCycleEditorTests, TheSaveButtonAsksAgainWhenASecondPullComesBeforeTheAnswer)
{
    std::string error;
    const std::filesystem::path file = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, file, error);
    ASSERT_NE(marsh, nullptr) << error;
    UIManager manager{nullptr};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement& window = *manager.GetRootElement();
    AddDayCycleSaveButton(window, marsh, {});
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);

    std::ofstream(file, std::ios::binary | std::ios::trunc) << PulledMarsh(-3.0f);
    All<Button>(window).front()->TriggerClick();
    auto* question = dynamic_cast<SaveSceneChangesModal*>(window.FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_TRUE(question && question->IsVisible());
    const std::string secondPull = PulledMarsh(-4.0f);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << secondPull;

    question->ChooseDontSave();
    EXPECT_EQ(ReadText(file), secondPull) << "the answer was about another text";
    EXPECT_TRUE(question->IsVisible());
    EXPECT_TRUE(marsh->IsDirty());

    question->ChooseDontSave();
    EXPECT_FALSE(question->IsVisible());
    EXPECT_FALSE(marsh->IsDirty());
    DayCycleProfileData saved;
    ASSERT_TRUE(ParseDayCycleProfile(ReadText(file), saved, error)) << error;
    EXPECT_FLOAT_EQ(saved.Tracks.front().Keys.Keys[1].Value, -2.0f);
}

// The Inspector builds its rows again while the question about the file waits. Reload from Disk still only reloads, and a
// file that is gone by then gets a notice, because the caption beside Save is gone too.
TEST_F(DayCycleEditorTests, ReloadSavesNothingAfterTheInspectorBuiltItsRowsAgain)
{
    std::string error;
    const std::filesystem::path file = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, file, error);
    ASSERT_NE(marsh, nullptr) << error;
    UIManager manager{nullptr};
    manager.SetRoot(std::make_unique<UIElement>());
    UIElement& window = *manager.GetRootElement();
    auto inspectorRows = std::make_unique<UIElement>();
    UIElement& rows = *inspectorRows;
    window.AddChild(std::move(inspectorRows));
    AddDayCycleSaveButton(rows, marsh, {});
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);

    std::ofstream(file, std::ios::binary | std::ios::trunc) << PulledMarsh(-3.0f);
    All<Button>(rows).front()->TriggerClick();
    auto* question = dynamic_cast<SaveSceneChangesModal*>(window.FindById(HashStringId("ChangedFileQuestion")));
    ASSERT_TRUE(question && question->IsVisible());
    rows.RemoveAllChildren();
    std::filesystem::remove(file);
    TestStubs::LastSceneViewNotice().clear();

    question->ChooseSave();
    EXPECT_FALSE(std::filesystem::exists(file)) << "the reload wrote the edits into a new file";
    EXPECT_TRUE(marsh->IsDirty());
    EXPECT_NE(TestStubs::LastSceneViewNotice().find("Could not read"), std::string::npos)
        << TestStubs::LastSceneViewNotice();
}

// A pull reports the file of a profile with unsaved edits. The look at the file waits for the next save, and each frame
// until then costs no write of the profile as text.
TEST_F(DayCycleEditorTests, AProfileWithEditsWaitsForTheSaveWithoutWorkInEachFrame)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << "this build does not count allocations";
    std::string error;
    const std::filesystem::path file = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, file, error);
    ASSERT_NE(marsh, nullptr) << error;
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);
    const GUID guid = Assets.ResolveAssetGuid(file);
    Assets.FilesChanged.Invoke(std::span(&guid, 1u));

    {
        const Memory::AllocationCountScope control(Memory::CountWindow::ThisThread);
        (void)WriteDayCycleProfile(edited);
        ASSERT_GT(control.Count(), 0u);
    }
    const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    marsh->TakeNewText();
    EXPECT_TRUE(marsh->IsDirty());
    EXPECT_EQ(scope.Count(), 0u);
}

// A delete takes the file of an open profile, and the save of the profile writes it again. The profile then follows a
// rename as before.
TEST_F(DayCycleEditorTests, AProfileWhoseDeletedFileIsWrittenAgainFollowsARename)
{
    std::string error;
    const std::filesystem::path marshFile = WriteProjectProfile(kMarshProfile);
    const std::filesystem::path fenFile = marshFile.parent_path() / "Fen.daycycle.json";
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, marshFile, error);
    ASSERT_NE(marsh, nullptr) << error;
    FollowedAssetPath::DeletedPaths deleted;
    std::filesystem::remove(marshFile);
    deleted.Hold(&Assets, marshFile);
    ASSERT_EQ(DayCycleWorkingCopy::Open(Assets, marshFile, error), marsh) << error;

    ASSERT_EQ(marsh->Save(error), DocumentSave::Saved) << error;
    std::filesystem::rename(marshFile, fenFile);
    const AssetRename move{GUID::Generate(), marshFile, fenFile};
    Assets.AssetsRenamed.Invoke(std::span(&move, 1u));
    EXPECT_EQ(marsh->GetPath(), fenFile);
}

// A delete takes the file of a profile with unsaved edits, and the user gives its name to another profile. The window
// opens that one with its own content, and the save of the first one leaves it. When the name is free again, the save
// writes the edits.
TEST_F(DayCycleEditorTests, AProfileIsNotSavedOverTheOneThatTookItsDeletedName)
{
    std::string error;
    const std::filesystem::path marshFile = WriteProjectProfile(kMarshProfile);
    const std::shared_ptr<DayCycleWorkingCopy> marsh = DayCycleWorkingCopy::Open(Assets, marshFile, error);
    ASSERT_NE(marsh, nullptr) << error;
    DayCycleProfileData edited = marsh->GetData();
    edited.Tracks.front().Keys.Keys[1].Value = -2.0f;
    marsh->Commit(edited, "Edit", &Undo);

    const std::filesystem::path bogFile = marshFile.parent_path() / "Bog.daycycle.json";
    std::string bogText = kMarshProfile;
    bogText.replace(bogText.find("Marsh"), 5, "Bog");
    std::ofstream(bogFile, std::ios::binary) << bogText;
    ASSERT_FALSE(Assets.ResolveAssetGuid(bogFile).IsNull());
    std::filesystem::remove(marshFile);
    Assets.UnregisterAssetPath(marshFile);
    FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&Assets, marshFile);
    std::filesystem::rename(bogFile, marshFile);
    ASSERT_TRUE(Assets.RenameAssetPath(bogFile, marshFile));

    const std::shared_ptr<DayCycleWorkingCopy> bog = DayCycleWorkingCopy::Open(Assets, marshFile, error);
    ASSERT_NE(bog, nullptr) << error;
    EXPECT_EQ(bog->GetData().Name, "Bog");
    EXPECT_EQ(marsh->Save(error), DocumentSave::Failed);
    EXPECT_NE(error.find("Another file has the name 'Marsh.daycycle.json' now"), std::string::npos) << error;
    EXPECT_EQ(ReadText(marshFile), bogText);

    std::filesystem::rename(marshFile, bogFile);
    ASSERT_TRUE(Assets.RenameAssetPath(marshFile, bogFile));
    EXPECT_EQ(bog->GetPath(), bogFile);
    EXPECT_EQ(marsh->Save(error), DocumentSave::Saved) << error;
    DayCycleProfileData saved;
    ASSERT_TRUE(ParseDayCycleProfile(ReadText(marshFile), saved, error)) << error;
    EXPECT_FLOAT_EQ(saved.Tracks.front().Keys.Keys[1].Value, -2.0f);
}

namespace
{
float SecondKeyOf(const DayCycleProfileData& profile)
{
    return profile.Tracks.front().Keys.Keys[1].Value;
}

// Gives the second key of `profile` the value and saves the profile as a copy.
std::shared_ptr<DayCycleWorkingCopy> SaveACopyWith(DayCycleWorkingCopy& profile, float value, UndoRedoService& undo)
{
    DayCycleProfileData edited = profile.GetData();
    edited.Tracks.front().Keys.Keys[1].Value = value;
    profile.Commit(edited, "Edit", &undo);
    std::string error;
    std::shared_ptr<DayCycleWorkingCopy> copy = profile.SaveCopy(error);
    EXPECT_NE(copy, nullptr) << error;
    return copy;
}

// The second key in the file of `profile` after an edit of the description and a save.
float SecondKeyInTheFileAfterASave(DayCycleWorkingCopy& profile, UndoRedoService& undo)
{
    DayCycleProfileData edited = profile.GetData();
    edited.Description = "The next edit";
    profile.Commit(edited, "Edit", &undo);
    std::string error;
    (void)profile.Save(error);
    EXPECT_EQ(error, "");
    DayCycleProfileData saved;
    EXPECT_TRUE(ParseDayCycleProfile(ReadText(profile.GetPath()), saved, error)) << error;
    EXPECT_EQ(saved.Description, "The next edit") << "the save wrote nothing";
    return saved.Tracks.empty() ? 0.0f : SecondKeyOf(saved);
}
} // namespace

// The user renames a copy of the shipped profile and makes a new copy, which gets the old name. Each file has its own
// profile in the editor.
TEST_F(DayCycleEditorTests, ANewProfileWithTheOldNameOfARenamedOneIsAnotherProfile)
{
    std::string error;
    const std::shared_ptr<DayCycleWorkingCopy> shipped = DayCycleWorkingCopy::Open(Assets, ShippedDefault(), error);
    ASSERT_NE(shipped, nullptr) << error;
    const std::shared_ptr<DayCycleWorkingCopy> first = SaveACopyWith(*shipped, -2.0f, Undo);
    ASSERT_NE(first, nullptr);
    const std::filesystem::path oldFile = first->GetPath();
    const std::filesystem::path fenFile = oldFile.parent_path() / "Fen.daycycle.json";
    std::filesystem::rename(oldFile, fenFile);
    ASSERT_TRUE(Assets.RenameAssetPath(oldFile, fenFile));

    const std::shared_ptr<DayCycleWorkingCopy> second = SaveACopyWith(*shipped, -3.0f, Undo);
    ASSERT_NE(second, nullptr);
    EXPECT_NE(second, first) << "the window shows the renamed profile";
    EXPECT_EQ(second->GetPath().filename(), oldFile.filename());
    EXPECT_FLOAT_EQ(SecondKeyOf(second->GetData()), -3.0f);
    EXPECT_EQ(DayCycleWorkingCopy::Open(Assets, fenFile, error), first) << "one file has two profiles";
    EXPECT_FLOAT_EQ(SecondKeyOf(first->GetData()), -2.0f);
}

// The user saves a copy of the shipped profile, uses it in a scene and deletes its file. The next copy gets the name
// again. The window shows what is in the new file, and an edit and a save keep it. The scene's profile has it too.
TEST_F(DayCycleEditorTests, ACopyWithTheNameOfADeletedOneIsReadFromItsOwnFile)
{
    std::string error;
    const std::shared_ptr<DayCycleWorkingCopy> shipped = DayCycleWorkingCopy::Open(Assets, ShippedDefault(), error);
    ASSERT_NE(shipped, nullptr) << error;
    const std::shared_ptr<DayCycleWorkingCopy> first = SaveACopyWith(*shipped, -2.0f, Undo);
    ASSERT_NE(first, nullptr);
    const std::filesystem::path file = first->GetPath();
    const auto used =
        std::dynamic_pointer_cast<DayCycleProfile>(Assets.LoadAssetAsync(Assets.ResolveAssetGuid(file)).get());
    ASSERT_NE(used, nullptr);
    std::filesystem::remove(file);
    Assets.UnregisterAssetPath(file);
    FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&Assets, file);

    const std::shared_ptr<DayCycleWorkingCopy> second = SaveACopyWith(*shipped, -3.0f, Undo);
    ASSERT_NE(second, nullptr);
    ASSERT_EQ(second->GetPath(), file);
    EXPECT_FLOAT_EQ(SecondKeyOf(second->GetData()), -3.0f) << "the window shows the deleted copy";
    EXPECT_FLOAT_EQ(SecondKeyOf(*used->GetData()), -3.0f) << "the scene has the deleted copy";
    EXPECT_FLOAT_EQ(SecondKeyInTheFileAfterASave(*second, Undo), -3.0f) << "the save lost the edits of the new copy";
}

// The same when another program deleted the file, while the editor still has the first copy open with unsaved edits.
TEST_F(DayCycleEditorTests, ACopyWithTheNameOfOneThatAnotherProgramDeletedIsAnotherProfile)
{
    std::string error;
    const std::shared_ptr<DayCycleWorkingCopy> shipped = DayCycleWorkingCopy::Open(Assets, ShippedDefault(), error);
    ASSERT_NE(shipped, nullptr) << error;
    const std::shared_ptr<DayCycleWorkingCopy> first = SaveACopyWith(*shipped, -2.0f, Undo);
    ASSERT_NE(first, nullptr);
    const std::filesystem::path file = first->GetPath();
    DayCycleProfileData edited = first->GetData();
    edited.Description = "An edit of the first copy";
    first->Commit(edited, "Edit", &Undo);
    std::filesystem::remove(file);
    Assets.UnregisterAssetPath(file); // as the file watcher reports it

    const std::shared_ptr<DayCycleWorkingCopy> second = SaveACopyWith(*shipped, -3.0f, Undo);
    ASSERT_NE(second, nullptr);
    ASSERT_EQ(second->GetPath(), file);
    EXPECT_NE(second, first) << "the window shows the deleted copy";
    EXPECT_FLOAT_EQ(SecondKeyOf(second->GetData()), -3.0f);
    (void)first->Save(error);
    EXPECT_NE(error, "") << "the edits of the deleted copy are in the new file";
    EXPECT_FLOAT_EQ(SecondKeyInTheFileAfterASave(*second, Undo), -3.0f) << "the save lost the edits of the new copy";
}

// A project switch closes the copies: the window then shows the new project's Default, never the old
// project's profile.
TEST_F(DayCycleEditorTests, AProjectSwitchClosesTheWorkingCopies)
{
    DayCycleWorkingCopy::CloseAllOnProjectSwitch(Notifications);
    std::string error;
    ASSERT_NE(DayCycleWorkingCopy::Open(Assets, WriteProjectProfile(kMarshProfile), error), nullptr) << error;
    Notifications.NotifyProjectSwitched();
    EXPECT_EQ(DayCycleWorkingCopy::MostRecent(), nullptr);
}

// The scrub previews the hour: the world renders it in the same frame, the volume the window works
// in is the selected one, and the component, the undo history and the scene's unsaved mark (driven
// by component notifications) see nothing.
TEST_F(DayCycleEditorTests, AScrubPreviewsTheHourAndLeavesTheSceneAlone)
{
    const ECS::EntityHandle global = World.CreateEntity();
    World.AddComponentImmediate(global, Components::PostProcessVolume{});
    World.AddComponentImmediate(global, NameOf("World"));
    const ECS::EntityHandle marsh = World.CreateEntity();
    Components::PostProcessVolume local{};
    local.IsGlobal = false;
    World.AddComponentImmediate(marsh, local);
    World.AddComponentImmediate(marsh, NameOf("Marsh"));

    int notifications = 0;
    Notifications.SubscribeComponentChanged([&notifications](const auto&) { ++notifications; });
    DayCycleWindow window(Services());
    EXPECT_EQ(window.ContextVolume(), global);
    Selected = {marsh};
    window.Refresh();
    EXPECT_EQ(window.ContextVolume(), marsh) << "the window works in the selected volume";

    window.SetScrubHeld(true);
    window.ScrubTo(18.5f);
    window.SetScrubHeld(false);
    ASSERT_EQ(Sky.GetPreviewHour(World.GetWorldId()), std::optional<float>(18.5f));
    Sky.Update(World, 0.0f);
    const float elevation = Render.GetFeature<Engine::Renderer::SkyRenderFeature>()->GetSunState().SunElevation;
    EXPECT_NEAR(elevation * kRadiansToDegrees, ElevationDegreesAtHour(DayCyclePathOf(SkyNow()), 18.5f), 0.01f);

    EXPECT_EQ(SkyNow().TimeOfDayHours, 10.0f);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
    EXPECT_EQ(notifications, 0);
}

TEST_F(DayCycleEditorTests, ClosingTheWindowEndsThePreview)
{
    DayCycleWindow window(Services());
    window.ScrubTo(18.5f);
    ASSERT_TRUE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
    window.OnOwnerManagerChanged(nullptr);
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
    EXPECT_EQ(SkyNow().TimeOfDayHours, 10.0f);
}

// A Time of Day edit made while the window is open ends the preview so the edit shows, and is still
// the scene's hour after the window closes.
TEST_F(DayCycleEditorTests, ATimeOfDayEditMadeWhileTheWindowIsOpenSurvivesTheClose)
{
    auto window = std::make_unique<DayCycleWindow>(Services());
    window->ScrubTo(18.5f);
    Components::SkyEnvironment edited = SkyNow();
    edited.TimeOfDayHours = 7.0f;
    Editor::CommitComponentUpdate(&World, SkyEntity, &Notifications, edited);
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value()) << "the edit did not show";
    window.reset();
    EXPECT_EQ(SkyNow().TimeOfDayHours, 7.0f);
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
}

// Under AnimateTimeOfDay the clock holds while the playhead is held, and the release makes the
// scrubbed hour the scene's as one undoable edit.
TEST_F(DayCycleEditorTests, UnderAnAnimatedClockTheReleaseWritesTheHourAsOneUndoableEdit)
{
    Components::SkyEnvironment sky = SkyNow();
    sky.AnimateTimeOfDay = true;
    SetSky(sky);
    DayCycleWindow window(Services());
    window.SetScrubHeld(true);
    window.ScrubTo(18.5f);
    Sky.Update(World, 5.0f);
    EXPECT_EQ(SkyNow().TimeOfDayHours, 10.0f) << "the clock ran while the playhead was held";

    window.SetScrubHeld(false);
    EXPECT_FLOAT_EQ(SkyNow().TimeOfDayHours, 18.5f);
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    Undo.Undo();
    EXPECT_EQ(SkyNow().TimeOfDayHours, 10.0f);
}

// While the sky follows a light, the sky reads its day at the light's hour, and so does the playhead: the
// sky's stored hour (midnight here) moves nothing and is not where the playhead stands.
TEST_F(DayCycleEditorTests, ThePlayheadStandsAtTheFollowedLightsHour)
{
    const ECS::EntityHandle light = World.CreateEntity();
    Components::Light directional{};
    directional.Type = Components::LightType::Directional;
    World.AddComponentImmediate(light, directional);
    // Shines along +Z turned 62 degrees about +X: the sun stands 62 degrees up toward -Z.
    const Components::Transform pose = Components::Transform::FromTRS(
        Mathematics::WorldPosition{}, Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(1.0f, 0.0f, 0.0f), 1.0821f),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    World.AddComponentImmediate(light, pose);
    Components::WorldTransform posed{};
    posed.Basis = pose.Basis;
    posed.Version = 1u;
    World.AddComponentImmediate(light, posed);
    Components::SkyEnvironment midnight = SkyNow();
    midnight.TimeOfDayHours = 0.0f;
    SetSky(midnight);
    Sky.Update(World, 0.0f);

    const auto* rendered = Render.GetFeature<Engine::Renderer::SkyRenderFeature>();
    ASSERT_TRUE(rendered && rendered->HasActiveSettings());
    const float lightsHour = rendered->GetSettings().timeOfDayHours;
    ASSERT_GT(std::abs(lightsHour), 1.0f) << "the light's hour is not the stored midnight";
    const DayCycleSunNow now = ReadDayCycleSunNow(World, &Render, &Sky);
    EXPECT_FALSE(now.HourPlacesSun);
    EXPECT_FLOAT_EQ(now.Hours, lightsHour);
}

TEST_F(DayCycleEditorTests, TheScrubIsOffWithANoticeUnderAFollowedLightAndASunSetByHand)
{
    const ECS::EntityHandle light = World.CreateEntity();
    Components::Light directional{};
    directional.Type = Components::LightType::Directional;
    World.AddComponentImmediate(light, directional);
    World.AddComponentImmediate(light, Components::Transform{});
    World.AddComponentImmediate(light, NameOf("Sun"));
    Components::SkyEnvironment followed = SkyNow();
    followed.SunLight = light;
    followed.TimeOfDayDrivesSunLight = false;
    SetSky(followed);
    {
        DayCycleScrub scrub(World, Services().Sky, &Undo, &Notifications, {});
        EXPECT_NE(scrub.BlockedNotice().find("The sun follows the light Sun"), std::string::npos)
            << scrub.BlockedNotice();
        DayCycleWindow window(Services());
        window.ScrubTo(18.5f);
        EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
    }

    // With no link the sun follows the scene's directional light, and linking it is the way to scrub.
    Components::SkyEnvironment unlinked = SkyNow();
    unlinked.SunLight = {};
    unlinked.TimeOfDayDrivesSunLight = true;
    SetSky(unlinked);
    {
        DayCycleScrub scrub(World, Services().Sky, &Undo, &Notifications, {});
        EXPECT_NE(scrub.BlockedNotice().find("The sun follows the scene's directional light Sun; rotate the light, "
                                             "or link it as the sky's Sun Light"),
                  std::string::npos)
            << scrub.BlockedNotice();
    }

    World.DestroyEntityImmediate(light);
    Components::SkyEnvironment byHand = SkyNow();
    byHand.AutoSunMoon = false;
    SetSky(byHand);
    DayCycleScrub scrub(World, Services().Sky, &Undo, &Notifications, {});
    EXPECT_NE(scrub.BlockedNotice().find("The sun is set by hand"), std::string::npos) << scrub.BlockedNotice();
    DayCycleWindow window(Services());
    window.ScrubTo(18.5f);
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
}

// A preview belongs to the scene it was set for: once the scene's sky is another entity (a scene
// opened, or the sky deleted and another added), the scene renders its own hour.
TEST_F(DayCycleEditorTests, ASceneChangeEndsThePreview)
{
    DayCycleWindow window(Services());
    window.ScrubTo(18.5f);
    ASSERT_TRUE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
    World.DestroyEntityImmediate(SkyEntity);
    SkyEntity = World.CreateEntity();
    World.AddComponentImmediate(SkyEntity, Components::SkyEnvironment{});
    Editor::NotifyWorldStructure(&Notifications, &World);
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
}

// Play runs in the scene's own world: the preview ends when play starts, and the scrub is off, with
// its notice, while the editor plays.
TEST_F(DayCycleEditorTests, PlayModeEndsThePreviewAndTurnsTheScrubOff)
{
    DayCycleWindow window(Services());
    window.ScrubTo(18.5f);
    ASSERT_TRUE(Sky.GetPreviewHour(World.GetWorldId()).has_value());
    Playing = true;
    window.Refresh();
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value()) << "the preview played";
    window.ScrubTo(12.0f);
    EXPECT_FALSE(Sky.GetPreviewHour(World.GetWorldId()).has_value()) << "the scrub ran in Play mode";
    DayCycleScrub scrub(World, Services().Sky, &Undo, &Notifications, [this]() { return Playing; });
    EXPECT_EQ(scrub.BlockedNotice(), "The scrub is off in Play mode.");
}

TEST_F(DayCycleEditorTests, ClosingTheWindowDoesNotReachAnUnavailableSkySystem)
{
    auto services = Services();
    auto* currentSky = &Sky;
    services.Sky = [&currentSky]() { return currentSky; };
    auto window = std::make_unique<DayCycleWindow>(services);
    window->ScrubTo(18.5f);
    ASSERT_EQ(Sky.GetPreviewHour(World.GetWorldId()), 18.5f);

    // Keep the retired system alive so an access after revocation fails deterministically.
    currentSky = nullptr;
    window.reset();
    EXPECT_EQ(Sky.GetPreviewHour(World.GetWorldId()), 18.5f);
}

TEST_F(DayCycleEditorTests, TheScrubUsesTheCurrentSkySystem)
{
    Engine::Renderer::SkyEnvironmentSystem replacement(&Render);
    auto* currentSky = &Sky;
    auto services = Services();
    services.Sky = [&currentSky]() { return currentSky; };
    auto window = std::make_unique<DayCycleWindow>(services);
    window->ScrubTo(18.5f);
    ASSERT_EQ(Sky.GetPreviewHour(World.GetWorldId()), 18.5f);

    currentSky = &replacement;
    window->Refresh();
    window->ScrubTo(7.0f);
    EXPECT_EQ(replacement.GetPreviewHour(World.GetWorldId()), 7.0f);
    EXPECT_EQ(Sky.GetPreviewHour(World.GetWorldId()), 18.5f);
    window.reset();
    EXPECT_FALSE(replacement.GetPreviewHour(World.GetWorldId()));
    EXPECT_EQ(Sky.GetPreviewHour(World.GetWorldId()), 18.5f);
}

TEST_F(DayCycleEditorTests, TheWindowCanOutliveItsSkySystem)
{
    auto sky = std::make_unique<Engine::Renderer::SkyEnvironmentSystem>(&Render);
    auto services = Services();
    services.Sky = [&sky]() { return sky.get(); };
    auto window = std::make_unique<DayCycleWindow>(services);
    window->SetScrubHeld(true);
    window->ScrubTo(18.5f);
    ASSERT_EQ(sky->GetPreviewHour(World.GetWorldId()), 18.5f);

    sky.reset();
    window->Refresh();
    window->SetScrubHeld(false);
    window->ScrubTo(7.0f);
    EXPECT_EQ(SkyNow().TimeOfDayHours, 10.0f);
    Components::SkyEnvironment edited = SkyNow();
    edited.TimeOfDayHours = 8.0f;
    Editor::CommitComponentUpdate(&World, SkyEntity, &Notifications, edited);
    Editor::NotifyWorldStructure(&Notifications, &World);
    window.reset();
    EXPECT_EQ(SkyNow().TimeOfDayHours, 8.0f);
}
