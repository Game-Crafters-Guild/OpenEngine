// Tab in each dialog of the editor that this program can open: it goes round the controls of the dialog, never to what
// is behind it, and never to a background, which takes the focus only so that the keys of the dialog work.

#include "Core/Application.h"
#include "Core/Engine.h"
#include "FakeScriptBuild.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/AddTagModal.h"
#include "Panels/CameraCustomAspectModal.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/PlayModeChangeReviewModal.h"
#include "Panels/RenameLayoutModal.h"
#include "Panels/RestoreSceneBackupModal.h"
#include "Panels/SaveSceneAsModal.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Panels/SettingsDialogs/SettingsImportModal.h"
#include "Panels/SettingsDialogs/ShortcutConflictModal.h"
#include "PlayMode/PlayModeEntryGate.h"
#include "PlayMode/PlayModeEntryModal.h"
#include "Prefabs/CreatePrefab/CreatePrefabDialog.h"
#include "TestTempDir.h"
#include "UI/Controls/Button.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

bool IsWithin(const UIElement* element, const UIElement* ancestor)
{
    for (; element; element = element->GetParent())
        if (element == ancestor)
            return true;
    return false;
}

class DialogTabStopsTest : public testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }

    // Puts `dialog` into a window that has a button behind it.
    template <typename Dialog>
    Dialog& Add(std::unique_ptr<Dialog> dialog)
    {
        auto root = std::make_unique<UIElement>();
        auto behind = std::make_unique<Button>();
        behind->SetId("behind");
        root->AddChild(std::move(behind));
        Dialog& added = *dialog;
        root->AddChild(std::move(dialog));
        m_Ui.SetRoot(std::move(root));
        return added;
    }

    // `count` is the number of the controls with an ID in the layout. The others get one in a window that updates.
    void ExpectTabGoesRound(const UIElement& dialog, std::size_t count)
    {
        constexpr std::size_t kMostStops = 40;
        m_Ui.DrainDeferredActionsOnce();
        const std::string focusId = m_Ui.GetFocusedElementId();
        EXPECT_TRUE(IsWithin(m_Ui.GetRootElement()->FindById(HashStringId(focusId)), &dialog))
            << "the dialog opened without the focus, which is on '" << focusId << "'";
        std::vector<const UIElement*> stops;
        do
        {
            (void)m_Ui.OnKey(Input::kKeyCode_Tab, Input::kKeyActionPress, 0);
            const std::string id = m_Ui.GetFocusedElementId();
            stops.push_back(m_Ui.GetRootElement()->FindById(HashStringId(id)));
            ASSERT_TRUE(IsWithin(stops.back(), &dialog)) << "Tab left the dialog and went to '" << id << "'";
        } while ((stops.size() == 1 || stops.back() != stops.front()) && stops.size() < kMostStops);
        ASSERT_EQ(stops.back(), stops.front()) << "Tab did not come back to its first stop";
        stops.pop_back();
        EXPECT_EQ(stops.size(), count);

        for (const UIElement* const stop : stops)
            EXPECT_FALSE(std::ranges::any_of(stops, [stop](const UIElement* other)
                                             { return other != stop && IsWithin(other, stop); }))
                << "'" << stop->GetId() << "' is a stop, and it has other stops in it: it is a background";
    }

    UIManager m_Ui{nullptr};
};

TEST_F(DialogTabStopsTest, AddTag)
{
    AddTagModal& dialog = Add(std::make_unique<AddTagModal>());
    dialog.Show({"Rock.png"});
    ExpectTabGoesRound(dialog, 2);
}

TEST_F(DialogTabStopsTest, CameraCustomAspect)
{
    CameraCustomAspectModal& dialog = Add(std::make_unique<CameraCustomAspectModal>());
    dialog.Show(16.0f, 9.0f);
    ExpectTabGoesRound(dialog, 4);
}

TEST_F(DialogTabStopsTest, ConfirmAction)
{
    ConfirmActionModal& dialog = Add(std::make_unique<ConfirmActionModal>());
    dialog.Show("Delete Item?", "This cannot be undone.", "Delete");
    ExpectTabGoesRound(dialog, 2);
}

TEST_F(DialogTabStopsTest, CreatePrefab)
{
    Editor::CreatePrefabDialog& dialog = Add(std::make_unique<Editor::CreatePrefabDialog>());
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("dialog_tab_stops")};
    dialog.Open({.Names = {"House"}, .EntityCount = 1, .Folder = folder.Path(), .AssetsRoot = folder.Path()},
                [](const std::vector<std::filesystem::path>&, bool, std::string&) { return true; },
                [](const std::filesystem::path&) { return std::string(); });
    ExpectTabGoesRound(dialog, 4);
}

TEST_F(DialogTabStopsTest, PlayModeChangeReview)
{
    PlayModeChangeReviewModal& dialog = Add(std::make_unique<PlayModeChangeReviewModal>());
    dialog.Show({"Lamp", "Rock"});
    ExpectTabGoesRound(dialog, 2);
}

TEST_F(DialogTabStopsTest, PlayModeEntry)
{
    GameEngine::EditorTesting::FakeScriptBuild build{{.Building = true}};
    Editor::PlayModeEntryGate gate(build.Probe());
    PlayModeEntryModal& dialog = Add(std::make_unique<PlayModeEntryModal>(gate));
    ASSERT_TRUE(gate.Hold([] {}));
    dialog.Poll();
    ExpectTabGoesRound(dialog, 1);
}

TEST_F(DialogTabStopsTest, RenameLayout)
{
    RenameLayoutModal& dialog = Add(std::make_unique<RenameLayoutModal>());
    dialog.Show("Rename Layout", "Default");
    ExpectTabGoesRound(dialog, 3);
}

TEST_F(DialogTabStopsTest, RestoreSceneBackup)
{
    RestoreSceneBackupModal& dialog = Add(std::make_unique<RestoreSceneBackupModal>());
    ASSERT_TRUE(dialog.Show("Restore the backup?", "The scene has a newer backup.", true));
    ExpectTabGoesRound(dialog, 2);
}

TEST_F(DialogTabStopsTest, SaveSceneAs)
{
    SaveSceneAsModal& dialog = Add(std::make_unique<SaveSceneAsModal>());
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("dialog_tab_stops")};
    dialog.Show(folder.Path());
    ExpectTabGoesRound(dialog, 4);
}

TEST_F(DialogTabStopsTest, SettingsImport)
{
    ExpectTabGoesRound(Add(std::make_unique<SettingsImportModal>(std::vector<std::string>{"Scene View"},
                                                                 [](const std::vector<bool>&) {})),
                       2);
}

TEST_F(DialogTabStopsTest, ShortcutConflict)
{
    ExpectTabGoesRound(Add(std::make_unique<ShortcutConflictModal>(ShortcutConflictModal::Question{
                           .Title = "Shortcut already in use",
                           .Message = "K is already used.",
                           .ReassignLabel = "Reassign",
                           .Reassign = [] {},
                           .Swap = [] {},
                           .AddAlternate = [] {},
                           .Cancel = [] {}})),
                       4);
}

TEST_F(DialogTabStopsTest, SaveSceneChanges)
{
    SaveSceneChangesModal& dialog = Add(std::make_unique<SaveSceneChangesModal>("test"));
    dialog.Show("Save changes?", "The scene has changes.");
    ExpectTabGoesRound(dialog, 3);
}

} // namespace
