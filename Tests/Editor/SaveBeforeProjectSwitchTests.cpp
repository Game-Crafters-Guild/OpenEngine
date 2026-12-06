// Opening another project from the picker asks to save a dirty scene first: Cancel keeps the
// current project, and Don't Save switches without asking again when the project's startup scene
// replaces the discarded one.

#include "EditorChangeNotifications.h"
#include "Panels/SaveSceneAsModal.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "SceneViewNoticeRecorder.h"
#include "TestTempDir.h"

#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;

class SaveBeforeProjectSwitchTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, nullptr);
        m_World.CreateEntity();
        m_Controller.MarkSceneDirty();
        ASSERT_TRUE(m_Controller.IsSceneDirty());
    }

    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
};
} // namespace

TEST_F(SaveBeforeProjectSwitchTests, CancelKeepsTheCurrentProject)
{
    int switches = 0;
    int cancels = 0;
    m_Controller.PromptSaveBefore("opening another project", [&switches](bool) { ++switches; },
                                  [&cancels]() { ++cancels; });
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", &error)) << error;
    m_Controller.Update(nullptr);
    EXPECT_EQ(switches, 0) << "Cancel switched the project";
    EXPECT_EQ(cancels, 1);
    EXPECT_TRUE(m_Controller.IsSceneDirty());
}

TEST_F(SaveBeforeProjectSwitchTests, DontSaveSwitchesAndTheStartupSceneDoesNotAskAgain)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path project = fs::temp_directory_path() / ("ge_switch_dontsave_" + std::to_string(stamp));
    fs::create_directories(project / "Assets");

    int switches = 0;
    bool changesDiscarded = false;
    m_Controller.PromptSaveBefore(
        "opening another project",
        [&switches, &changesDiscarded](bool discarded)
        {
            ++switches;
            changesDiscarded = discarded;
        },
        {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", &error)) << error;
    EXPECT_EQ(switches, 1);
    EXPECT_TRUE(changesDiscarded);

    // The project names no scene, so its open is a new default scene in place of the discarded one.
    m_Controller.OpenProjectStartupScene(project, changesDiscarded);
    m_Controller.Update(nullptr);
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "the discarded scene was asked about twice";
    EXPECT_FALSE(m_Controller.IsSceneDirty());

    std::error_code ec;
    fs::remove_all(project, ec);
}

// Don't Save answers the action it was asked for. When that action ends without changing the scene
// (a quit that a later prompt cancels, a switch that is refused), the next scene change still asks.
TEST_F(SaveBeforeProjectSwitchTests, DontSaveForAnActionThatEndsEarlyStillAsksAtTheNextSceneChange)
{
    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", &error)) << error;

    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges") << "the dirty scene was replaced without asking";
    EXPECT_TRUE(m_Controller.IsSceneDirty());
}

namespace
{

fs::path UniqueAssetTempDirPath(std::string_view prefix)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return EngineCore::GetInstance().GetAssetManager().GetAssetRoot() /
           (std::string(prefix) + std::to_string(stamp));
}

ECS::EntityHandle AddBakingMeshSurface(ECS::World& world, std::string_view name, uint32_t done, uint32_t total)
{
    Components::NavigationSurface meshSurface{};
    meshSurface.Mode = Components::NavigationSurfaceMode::Mesh;
    meshSurface.BakePhase = Components::NavigationBakePhase::Baking;
    meshSurface.BakeDone = done;
    meshSurface.BakeTotal = total;
    const ECS::EntityHandle meshEntity = world.Create(meshSurface).GetHandle();
    world.AddComponentImmediate(meshEntity, Components::MakeName(name));
    world.ProcessCommands();
    return meshEntity;
}

void AddBakingMeshAndGridSurfaces(ECS::World& world)
{
    (void)AddBakingMeshSurface(world, "Plaza Nav", 1u, 4u);

    Components::NavigationSurface gridSurface{};
    gridSurface.Mode = Components::NavigationSurfaceMode::Grid;
    gridSurface.BakePhase = Components::NavigationBakePhase::Baking;
    gridSurface.BakeTotal = 64;
    const ECS::EntityHandle gridEntity = world.Create(gridSurface).GetHandle();
    world.AddComponentImmediate(gridEntity, Components::Name("Grid Nav"));
    world.ProcessCommands();
}

SaveSceneAsModal* FindSaveAsModal(UIElement& root)
{
    for (const auto& child : root.GetChildren())
    {
        if (auto* saveAs = dynamic_cast<SaveSceneAsModal*>(child.get()))
            return saveAs;
    }
    return nullptr;
}

void AppendDialogWords(const UIElement& element, std::string& out)
{
    if (const auto* label = dynamic_cast<const Label*>(&element))
    {
        if (label->HasClass("markdown-word"))
            out += label->GetText();
        return;
    }
    for (const auto& child : element.GetChildren())
    {
        if (child)
            AppendDialogWords(*child, out);
    }
}

std::string VisibleSaveChangesPromptText(UIElement& root)
{
    const auto* markdown = dynamic_cast<const MarkdownText*>(root.FindById("scene-save-changes-markdown"_sid));
    if (markdown && !markdown->HasClass("hidden"))
    {
        std::string text;
        for (size_t index = 0; index < markdown->GetChildren().size(); ++index)
        {
            const UIElement* block = markdown->GetChildren()[index].get();
            if (!block)
                continue;
            if (index > 0)
                text += block->HasClass("markdown-list-continued") ? "\n" : "\n\n";
            if (block->HasClass("markdown-list-item"))
                text += "- ";
            AppendDialogWords(*block, text);
        }
        return text;
    }
    const auto* plain = dynamic_cast<const Label*>(root.FindById("scene-save-changes-message"_sid));
    return (plain && !plain->HasClass("hidden")) ? plain->GetText() : std::string();
}

size_t CountSaveChangesListItems(UIElement& root)
{
    const auto* markdown = dynamic_cast<const MarkdownText*>(root.FindById("scene-save-changes-markdown"_sid));
    if (!markdown || markdown->HasClass("hidden"))
        return 0;
    size_t count = 0;
    for (const auto& child : markdown->GetChildren())
    {
        if (child && child->HasClass("markdown-list-item"))
            ++count;
    }
    return count;
}

std::string NoBreakStatus(std::string_view text)
{
    return ReplaceAll(std::string(text), " ", kNoBreakSpace);
}

std::string TwoDigitSurfaceNumber(size_t number)
{
    return number < 10u ? ("0" + std::to_string(number)) : std::to_string(number);
}

void ClearRecordedSceneViewNotices()
{
    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::TestStubs::LastSceneViewNoticeAction() = {};
    Editor::TestStubs::SceneViewNoticeCount() = 0;
}

class ScopedNavigationService
{
  public:
    ScopedNavigationService() : m_InitializedHere(PathfindingECS::NavigationService::TryGet() == nullptr)
    {
        if (m_InitializedHere)
            PathfindingECS::NavigationService::Initialize();
    }

    ~ScopedNavigationService()
    {
        if (m_InitializedHere)
            PathfindingECS::NavigationService::Shutdown();
    }

  private:
    bool m_InitializedHere = false;
};

} // namespace

// Quitting while a mesh navigation surface is baking warns in the save-before-action dialog so the
// user can cancel and wait for the bake before the editor exits; grid surfaces stay quiet.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeWarnsAboutBakingNavigationSurfaceAndCancelStaysInScene)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeCancel_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    int canceled = 0;
    m_Controller.PromptSaveBefore("quitting", [&proceeded](bool) { ++proceeded; }, [&canceled]() { ++canceled; });

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    const auto* title = dynamic_cast<const Label*>(m_Root.FindById("scene-save-changes-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Save scene?");
    const std::string promptText = VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(promptText,
              "Save changes to the scene before quitting?\n\n"
              "Navigation surface \"Plaza Nav\" has not finished its bake (" +
                  NoBreakStatus("1 of 4 tiles") +
                  ").\n\n"
                  "Saving now skips its baked navigation data. The scene will bake any missing or outdated tiles the "
                  "next time it opens. Cancel to stay in the scene until the bake finishes.");
    EXPECT_EQ(promptText.find("Baking:"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("is still baking"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("Save again after the bake finishes"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("Grid Nav"), std::string::npos) << promptText;

    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    const auto* dontSaveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-dont-save"_sid));
    ASSERT_NE(dontSaveButton, nullptr);
    EXPECT_EQ(dontSaveButton->GetText(), "Don't Save");
    const auto* cancelButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-cancel"_sid));
    ASSERT_NE(cancelButton, nullptr);
    EXPECT_EQ(cancelButton->GetText(), "Cancel");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", &error)) << error;
    EXPECT_EQ(proceeded, 0);
    EXPECT_EQ(canceled, 1);
    EXPECT_TRUE(m_Controller.IsSceneDirty());
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
}

// Choosing Save Without Baked Navigation Data on quit saves the scene and runs the quit callback
// without opening an unactionable post-save notice modal.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeSaveProceedsWithoutPostSaveNoticeWhenNavigationBakeIsInProgress)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeProceed_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    bool discarded = true;
    m_Controller.PromptSaveBefore(
        "quitting",
        [&proceeded, &discarded](bool changesDiscarded)
        {
            ++proceeded;
            discarded = changesDiscarded;
        },
        {});

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ClearRecordedSceneViewNotices();
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;

    EXPECT_EQ(proceeded, 1);
    EXPECT_FALSE(discarded);
    EXPECT_FALSE(m_Controller.IsSceneDirty());
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "expected no post-save notice on quit";
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u) << "expected no passive Scene View notice on quit";
}

// Switching scenes while a mesh navigation surface is baking warns before the switch; Save proceeds
// into the next scene without an unactionable post-save notice.
TEST_F(SaveBeforeProjectSwitchTests, SceneSwitchPromptWarnsBeforeSwitchingAndProceedsWithoutPostSaveNotice)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SceneSwitchNavBake_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    const std::string promptText = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptText.find("Save before changing scenes?"), std::string::npos) << promptText;
    EXPECT_NE(promptText.find("Navigation surface \"Plaza Nav\" has not finished its bake (" +
                              NoBreakStatus("1 of 4 tiles") + ")."),
              std::string::npos)
        << promptText;
    EXPECT_EQ(promptText.find("Baking:"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("Save again after the bake finishes"), std::string::npos) << promptText;
    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", &error)) << error;
    m_Controller.Update(nullptr);
    EXPECT_TRUE(m_Controller.GetActiveScenePath().has_value());
    EXPECT_TRUE(m_Controller.IsSceneDirty());

    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ClearRecordedSceneViewNotices();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "expected no post-save notice before switching scenes";
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);

    m_Controller.Update(nullptr);
    EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value());
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
}

// An untitled dirty scene with a baking navigation surface warns in PromptSaveBefore, then finishes
// Save As and runs the pending action without opening a post-save notice modal.
TEST_F(SaveBeforeProjectSwitchTests, SaveBeforeActionUntitledSaveAsProceedsWithoutPostSaveNotice)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeUntitledNavBake_"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    bool discarded = true;
    m_Controller.PromptSaveBefore(
        "opening another project",
        [&proceeded, &discarded](bool changesDiscarded)
        {
            ++proceeded;
            discarded = changesDiscarded;
        },
        {});

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveAs");

    SaveSceneAsModal* saveAs = FindSaveAsModal(m_Root);
    ASSERT_NE(saveAs, nullptr);
    saveAs->Show(tempDir.Path());
    auto* nameField = dynamic_cast<TextField*>(saveAs->FindById("save-scene-as-name"_sid));
    ASSERT_NE(nameField, nullptr);
    nameField->SetValue("SavedBeforeSwitch");
    auto* commitButton = dynamic_cast<Button*>(saveAs->FindById("save-scene-as-save"_sid));
    ASSERT_NE(commitButton, nullptr);
    ClearRecordedSceneViewNotices();
    commitButton->TriggerClick();

    EXPECT_EQ(proceeded, 1);
    EXPECT_FALSE(discarded);
    EXPECT_TRUE(fs::exists(tempDir.Path() / "SavedBeforeSwitch.scene"));
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "expected no post-save notice after Save As before switch";
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
}

// Multiple baking mesh surfaces are listed together in a hanging-indent bullet list in the
// save-before-action dialog.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeListsMultipleBakingNavigationSurfaces)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeMultiNavBake_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    (void)AddBakingMeshSurface(m_World, "Courtyard Nav", 2u, 8u);
    m_Controller.MarkSceneDirty();

    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 2u);
    const std::string promptText = VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(promptText,
              "Save changes to the scene before quitting?\n\n"
              "These navigation surfaces have not finished their bakes:\n\n"
              "- \"Plaza Nav\" (" +
                  NoBreakStatus("1 of 4 tiles") + ")\n- \"Courtyard Nav\" (" + NoBreakStatus("2 of 8 tiles") +
                  ")\n\n"
                  "Saving now skips their baked navigation data. The scene will bake any missing or outdated tiles "
                  "the next time it opens. Cancel to stay in the scene until the bakes finish.");
    EXPECT_EQ(promptText.find("Baking:"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("are still baking"), std::string::npos) << promptText;
}

// Finishing a navigation bake while the save-before-action dialog is open refreshes the dialog back
// to the normal Save button only when the NavigationSurface column and bake state change, skipping
// unchanged frames.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeRefreshesWhenNavigationBakeProgressesAndFinishes)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeRefresh_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    m_Controller.PromptSaveBefore("quitting", [&proceeded](bool) { ++proceeded; }, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("1 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root).find("Baking:"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    ECS::EntityHandle meshEntity{};
    m_World.Query<ECS::Read<Components::NavigationSurface>>().Each(
        [&meshEntity](ECS::EntityHandle entity, const Components::NavigationSurface& surface)
        {
            if (surface.Mode == Components::NavigationSurfaceMode::Mesh)
                meshEntity = entity;
        });
    ASSERT_TRUE(meshEntity.IsValid());

    auto* meshSurface = m_World.GetComponentForWrite<Components::NavigationSurface>(meshEntity);
    ASSERT_NE(meshSurface, nullptr);
    meshSurface->BakeDone = 3;
    m_Controller.Update(nullptr);

    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("3 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    // Mutate via the existing pointer without a new write grant: the ChangeGate skips the rebuild
    // on an unchanged frame.
    meshSurface->BakeDone = 2;
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("3 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    auto* finishedSurface = m_World.GetComponentForWrite<Components::NavigationSurface>(meshEntity);
    ASSERT_NE(finishedSurface, nullptr);
    finishedSurface->BakePhase = Components::NavigationBakePhase::Baked;
    finishedSurface->BakeDone = 4;
    m_Controller.Update(nullptr);

    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(saveButton->GetText(), "Save");
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root), "Save changes to the scene before quitting?");
    const UIElement* markdown = m_Root.FindById("scene-save-changes-markdown"_sid);
    ASSERT_NE(markdown, nullptr);
    EXPECT_TRUE(markdown->HasClass("hidden"));

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;
    EXPECT_EQ(proceeded, 1);
    EXPECT_FALSE(m_Controller.IsSceneDirty());
}

// NavigationSurfaceSystem visits every surface with Write<NavigationSurface> every frame even when
// no bake field changes; the bake-state digest still skips rebuilding the open dialog until a mesh
// surface's phase, completed count, or total count actually changes.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeSkipsRebuildWhenNavigationSystemStampsUnchangedBakeState)
{
    const ScopedNavigationService navigationService;
    PathfindingECS::RegisterNavigationWorldHooks(m_World);

    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavSystemDigest_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));

    // Transform without WorldTransform keeps the surface unplaced so NavigationSurfaceSystem::Update
    // visits it through Write<NavigationSurface> without launching background bake jobs.
    const ECS::EntityHandle meshEntity = AddBakingMeshSurface(m_World, "Plaza Nav", 1u, 4u);
    m_World.AddComponentImmediate(meshEntity, Components::Transform{});
    m_World.ProcessCommands();

    PathfindingECS::NavigationSurfaceSystem navigationSystem;
    navigationSystem.Update(m_World, 1.0f / 60.0f);
    m_World.ProcessCommands();
    m_Controller.MarkSceneDirty();

    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    // Rename the entity without changing any NavigationSurface field, then run NavigationSurfaceSystem
    // and a no-op Write<NavigationSurface> query to stamp the column version: the digest skips the rebuild.
    auto* entityName = m_World.GetComponentForWrite<Components::Name>(meshEntity);
    ASSERT_NE(entityName, nullptr);
    *entityName = Components::Name("Renamed While Idle");

    navigationSystem.Update(m_World, 1.0f / 60.0f);
    m_World.ProcessCommands();
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root).find("Renamed While Idle"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    m_World.Query<ECS::Write<Components::NavigationSurface>>().Each(
        [](ECS::EntityHandle, Components::NavigationSurface&) {});
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root).find("Renamed While Idle"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    // Advancing a mesh bake field changes the digest and rebuilds the dialog immediately.
    auto* surface = m_World.GetComponentForWrite<Components::NavigationSurface>(meshEntity);
    ASSERT_NE(surface, nullptr);
    surface->BakeDone = 2;
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Renamed While Idle"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("2 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
}

// Removing the last baking navigation surface while the save-before-action dialog is open refreshes
// once back to the plain Save button even though zero navigation surfaces remain in the world.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeRevertsToPlainSaveWhenBakingSurfaceIsRemovedWhileOpen)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeRemove_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    const ECS::EntityHandle meshEntity = AddBakingMeshSurface(m_World, "Plaza Nav", 1u, 4u);
    m_Controller.MarkSceneDirty();

    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    m_World.DestroyEntity(meshEntity);
    m_World.ProcessCommands();
    m_Controller.Update(nullptr);

    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(saveButton->GetText(), "Save");
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root), "Save changes to the scene before quitting?");

    // A second idle frame with zero navigation surfaces stays clean on the early-out path.
    m_Controller.Update(nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save");
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root), "Save changes to the scene before quitting?");
}

// The save-before-action dialog shows six or seven baking surfaces whole and cuts a longer list to
// six followed by "and N more surfaces.", so the closing action sentence stays in view without
// scrolling; only the scene dialog uses 560 px.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeCapsDisplayedSurfacesAtSixAndSizesSceneModalOnly)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeCapSix_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));

    for (size_t index = 1; index <= 6; ++index)
        (void)AddBakingMeshSurface(m_World, "District " + TwoDigitSurfaceNumber(index) + " Nav",
                                   static_cast<uint32_t>(index), 64u);
    m_Controller.MarkSceneDirty();

    // 6 surfaces: all 6 listed with no overflow line.
    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 6u);
    const std::string promptSix = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptSix.find("\"District 06 Nav\""), std::string::npos) << promptSix;
    EXPECT_EQ(promptSix.find(" more "), std::string::npos) << promptSix;

    // 7 surfaces: a cut would hide one entry, so all 7 are listed.
    (void)AddBakingMeshSurface(m_World, "District 07 Nav", 7u, 64u);
    m_Controller.Update(nullptr);
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 7u);
    const std::string promptSeven = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptSeven.find("\"District 07 Nav\""), std::string::npos) << promptSeven;
    EXPECT_EQ(promptSeven.find(" more "), std::string::npos) << promptSeven;

    // 22 surfaces: first 6 listed + "and 16 more surfaces." with the result sentence intact.
    for (size_t index = 8; index <= 22; ++index)
        (void)AddBakingMeshSurface(m_World, "District " + TwoDigitSurfaceNumber(index) + " Nav",
                                   static_cast<uint32_t>(index), 64u);
    m_Controller.Update(nullptr);
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 6u);
    const std::string promptTwentyTwo = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptTwentyTwo.find("\"District 01 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_NE(promptTwentyTwo.find("\"District 06 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_EQ(promptTwentyTwo.find("\"District 07 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_EQ(promptTwentyTwo.find("\"District 22 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_NE(promptTwentyTwo.find("\n\nand 16 more surfaces.\n\n"), std::string::npos) << promptTwentyTwo;
    EXPECT_NE(promptTwentyTwo.find("Saving now skips their baked navigation data. The scene will bake any missing or "
                                   "outdated tiles the next time it opens. Cancel to stay in the scene until the bakes "
                                   "finish."),
              std::string::npos)
        << promptTwentyTwo;

    // Scene dialog takes modal-window-560; default SaveSceneChangesModal instances keep modal-window-520.
    const UIElement* sceneWindow = m_Root.FindById("scene-save-changes-window"_sid);
    ASSERT_NE(sceneWindow, nullptr);
    EXPECT_TRUE(sceneWindow->HasClass("modal-window-560"));
    EXPECT_FALSE(sceneWindow->HasClass("modal-window-520"));

    SaveSceneChangesModal defaultModal("other");
    const UIElement* defaultWindow = defaultModal.FindById("other-save-changes-window"_sid);
    ASSERT_NE(defaultWindow, nullptr);
    EXPECT_TRUE(defaultWindow->HasClass("modal-window-520"));
    EXPECT_FALSE(defaultWindow->HasClass("modal-window-560"));
}
