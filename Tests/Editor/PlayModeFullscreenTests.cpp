// Play fullscreen entry: a refused Play start keeps the dock layout, root CSS class, and window
// fullscreen state unchanged; an accepted start enters fullscreen and Stop restores them.

#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/DeferredActionQueue.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "EditorChangeNotifications.h"
#include "EditorPanelIds.h"
#include "Engine/Rendering/RenderServices.h"
#include "FakeScriptBuild.h"
#include "PlayMode/PlayModeEntryGate.h"
#include "PlayMode/PlayModeFullscreen.h"
#include "PlayMode/PlayModeGameViewFocus.h"
#include "PlayMode/PlayModeManager.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "ScopedRenderingLoop.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"
#include "UI/Controls/DockPanel.h"
#include "UI/Controls/DockspaceElement.h"
#include "UI/Layout/Docking.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include <gtest/gtest.h>

namespace
{

using GameEngine::DeferredActionQueue;
using GameEngine::DockingManager;
using GameEngine::DockNode;
using GameEngine::DockPanel;
using GameEngine::DockPosition;
using GameEngine::DockspaceElement;
using GameEngine::EngineCore;
using GameEngine::GUID;
using GameEngine::UIElement;
using GameEngine::UIManager;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::PlayModeEntryGate;
using GameEngine::Editor::PlayModeFullscreen;
using GameEngine::Editor::PlayModeGameViewFocus;
using GameEngine::Editor::PlayModeManager;
using GameEngine::Editor::PlayModeState;
using GameEngine::Editor::SceneEditorController;
using GameEngine::EditorTesting::FakeScriptBuild;
using GameEngine::EditorTesting::ScopedRenderingLoop;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;

namespace EditorPanelIds = GameEngine::EditorPanelIds;

constexpr const char* kPlayFullscreenClass = "play-fullscreen-gameview";
constexpr const char* kHierarchyTreeId = "HierarchyTree";
constexpr const char* kInspectorFieldId = "InspectorField";
constexpr const char* kSceneViewportId = "SceneViewport";
constexpr std::uint8_t kUnresolvableModelGuidBytes[16] = {0xAA, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE,
                                                          0xF0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};

class PlayModeFullscreenTests : public GameEngine::EditorTesting::SharedEditorEngineTest
{
  protected:
    void SetUp() override
    {
        GameEngine::UIRegistration::RegisterBuiltInControls();
        AddPanelContent(m_SceneView, kSceneViewportId);
        AddPanelContent(m_GameView, EditorPanelIds::GameViewViewport);
        AddPanelContent(m_Hierarchy, kHierarchyTreeId);
        AddPanelContent(m_Inspector, kInspectorFieldId);
        m_Docking.RegisterPanel(EditorPanelIds::SceneView, &m_SceneView);
        m_Docking.RegisterPanel(EditorPanelIds::GameView, &m_GameView);
        m_Docking.RegisterPanel(EditorPanelIds::Hierarchy, &m_Hierarchy);
        m_Docking.RegisterPanel(EditorPanelIds::Inspector, &m_Inspector);

        auto root = std::make_unique<UIElement>();
        auto dockspace = std::make_unique<DockspaceElement>();
        dockspace->SetId("dock");
        dockspace->BindModel(&m_Docking);
        m_Dockspace = dockspace.get();
        root->AddChild(std::move(dockspace));
        m_Ui.SetRoot(std::move(root));

        BuildDefaultSplitLayout();
        m_Dockspace->RebuildFromModel();
        m_InitialFullRebuilds = m_Dockspace->GetInstrumentation().fullRebuilds;

        PlayModeFullscreen::Host host;
        host.HasWindow = [this]() { return m_HasWindow; };
        host.GetDocking = [this]() { return &m_Docking; };
        host.GetUi = [this]() { return &m_Ui; };
        host.SetWindowFullscreen = [this](bool fullscreen)
        {
            m_WindowFullscreen = fullscreen;
            ++m_SetFullscreenCalls;
        };
        host.FocusWindowIfAllowed = [this]() { ++m_FocusWindowCalls; };
        m_Fullscreen = std::make_unique<PlayModeFullscreen>(std::move(host));
        m_Fullscreen->SetEnabledOnEnter(true);
    }

    void BuildDefaultSplitLayout()
    {
        auto left = DockNode::MakeLeaf();
        left->AddTab(EditorPanelIds::SceneView);
        left->AddTab(EditorPanelIds::GameView);
        (void)left->ActivateTab(EditorPanelIds::SceneView);

        auto right = DockNode::MakeLeaf();
        right->AddTab(EditorPanelIds::Hierarchy);
        right->AddTab(EditorPanelIds::Inspector);
        (void)right->ActivateTab(EditorPanelIds::Hierarchy);

        auto split = DockNode::MakeSplit(DockPosition::Left);
        split->SetSplit(DockPosition::Left, 0.7f, std::move(left), std::move(right));
        m_Docking.SetRoot(std::move(split));
    }

    static void AddPanelContent(DockPanel& panel, const char* elementId)
    {
        auto content = std::make_unique<UIElement>();
        content->SetId(elementId);
        panel.AddChild(std::move(content));
    }

    static void AttachPopulatedWorld(PlayModeManager& playMode)
    {
        GameEngine::ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(world, nullptr);
        world->Clear();
        (void)world->CreateEntity();
        world->ProcessCommands();
        playMode.SetWorld(world);
    }

    void ExpectUnchangedEditLayoutAndWindow(bool expectedEnabledOnEnter = true)
    {
        EXPECT_FALSE(m_Fullscreen->IsActive());
        EXPECT_EQ(m_Fullscreen->IsEnabledOnEnter(), expectedEnabledOnEnter);
        EXPECT_EQ(m_Fullscreen->GetSavedDockLayout(), nullptr);
        EXPECT_FALSE(m_WindowFullscreen);
        EXPECT_EQ(m_SetFullscreenCalls, 0);
        EXPECT_EQ(m_FocusWindowCalls, 0);
        ASSERT_NE(m_Ui.GetRootElement(), nullptr);
        EXPECT_FALSE(m_Ui.GetRootElement()->HasClass(kPlayFullscreenClass));
        EXPECT_EQ(m_Dockspace->GetInstrumentation().fullRebuilds, m_InitialFullRebuilds);

        const DockNode* root = m_Docking.GetRoot();
        ASSERT_NE(root, nullptr);
        EXPECT_TRUE(root->IsSplit());
        EXPECT_TRUE(m_Docking.IsPanelActiveTab(EditorPanelIds::SceneView));
        EXPECT_FALSE(m_Docking.IsPanelActiveTab(EditorPanelIds::GameView));
        std::string inspectorPath;
        EXPECT_NE(m_Docking.FindLeafContaining(EditorPanelIds::Inspector, inspectorPath), nullptr);
    }

    void ExpectCollapsedFullscreenLayoutAndWindow() const
    {
        EXPECT_TRUE(m_Fullscreen->IsActive());
        EXPECT_NE(m_Fullscreen->GetSavedDockLayout(), nullptr);
        EXPECT_TRUE(m_WindowFullscreen);
        ASSERT_NE(m_Ui.GetRootElement(), nullptr);
        EXPECT_TRUE(m_Ui.GetRootElement()->HasClass(kPlayFullscreenClass));

        const DockNode* root = m_Docking.GetRoot();
        ASSERT_NE(root, nullptr);
        EXPECT_TRUE(root->IsLeaf());
        ASSERT_EQ(root->GetTabs().size(), 1u);
        EXPECT_EQ(root->GetTabs().front(), EditorPanelIds::GameView);
        EXPECT_TRUE(m_Docking.IsPanelActiveTab(EditorPanelIds::GameView));
    }

    bool ActivateOpenPanel(const std::string& panelId)
    {
        if (!m_Docking.ActivateTab(panelId))
            return false;
        (void)m_Dockspace->RequestActivationPatch(panelId);
        return true;
    }

    bool m_HasWindow = true;
    bool m_WindowFullscreen = false;
    int m_SetFullscreenCalls = 0;
    int m_FocusWindowCalls = 0;
    std::uint32_t m_InitialFullRebuilds = 0;

    DockPanel m_SceneView{"Scene"};
    DockPanel m_GameView{"Game"};
    DockPanel m_Hierarchy{"Hierarchy"};
    DockPanel m_Inspector{"Inspector"};
    DockingManager m_Docking;
    UIManager m_Ui{nullptr};
    DockspaceElement* m_Dockspace = nullptr;
    DeferredActionQueue m_PreUiActions;
    DeferredActionQueue m_PostUiActions;
    std::unique_ptr<PlayModeFullscreen> m_Fullscreen;
};

} // namespace

TEST_F(PlayModeFullscreenTests, RefusedEntryWithoutWorldLeavesLayoutAndWindowUnchanged)
{
    FakeScriptBuild scriptBuild;
    PlayModeManager playMode(scriptBuild.Probe());
    playMode.SetOnStateChanged([this](PlayModeState state)
    {
        if (state == PlayModeState::Edit || state == PlayModeState::ChangeReview)
            m_Fullscreen->Exit();
    });

    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.DescribeEntryNotStarted(), "No world is open. Open a scene, then enter Play Mode.");
    ExpectUnchangedEditLayoutAndWindow();
}

TEST_F(PlayModeFullscreenTests, RefusedEntryWhileSceneBuildIsInProgressLeavesLayoutAndWindowUnchanged)
{
    ScopedTempDir tempDir(MakeUniqueTempDirectory("ge_play_fullscreen"));
    const std::filesystem::path scenePath = tempDir.Path() / "Loading.scene";

    GameEngine::ECS::World world;
    EditorChangeNotifications notifications;
    UIElement sceneRoot("SceneTestRoot");
    SceneEditorController sceneEditor;
    sceneEditor.AttachToRoot(sceneRoot, world, notifications, nullptr);

    GameEngine::Components::MeshRenderer meshRenderer{};
    meshRenderer.modelAssetGuid.Set(GUID::FromBytes(kUnresolvableModelGuidBytes));
    world.Create<GameEngine::Components::MeshRenderer>(meshRenderer);
    world.ProcessCommands();
    ASSERT_TRUE(sceneEditor.SaveActiveSceneAs(scenePath, nullptr));

    ASSERT_EQ(EngineCore::GetInstance().GetRenderServices(), nullptr);
    GameEngine::Engine::Renderer::RenderServices renderServices;
    ScopedRenderingLoop renderingLoop(renderServices);
    ASSERT_TRUE(renderingLoop.IsEnabled());
    ASSERT_TRUE(sceneEditor.GetDocument()->OpenSceneReplace(scenePath));
    ASSERT_TRUE(sceneEditor.IsSceneBuildInProgress());

    FakeScriptBuild scriptBuild;
    PlayModeManager playMode(scriptBuild.Probe());
    playMode.SetWorld(&world);
    playMode.SetSceneEditor(&sceneEditor);
    playMode.SetOnStateChanged([this](PlayModeState state)
    {
        if (state == PlayModeState::Edit || state == PlayModeState::ChangeReview)
            m_Fullscreen->Exit();
    });

    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.DescribeEntryNotStarted(), "The scene is still loading. Enter Play Mode when the load ends.");
    ExpectUnchangedEditLayoutAndWindow();

    sceneEditor.ShutdownForQuit(/*unsavedChangesDiscarded=*/false);
    renderingLoop.Disable();
    world.Clear();
}

TEST_F(PlayModeFullscreenTests, ScriptBuildStartingBeforeFlushHoldsAndEntersFullscreenWhenDone)
{
    FakeScriptBuild scriptBuild;
    PlayModeManager playMode(scriptBuild.Probe());
    AttachPopulatedWorld(playMode);
    playMode.SetOnStateChanged([this](PlayModeState state)
    {
        if (state == PlayModeState::Edit || state == PlayModeState::ChangeReview)
            m_Fullscreen->Exit();
    });

    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    scriptBuild.Snapshot.Building = true;
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Waiting);
    ExpectUnchangedEditLayoutAndWindow();

    scriptBuild.Snapshot.Building = false;
    playMode.Tick(0.0f);
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_EQ(m_SetFullscreenCalls, 1);
    ExpectCollapsedFullscreenLayoutAndWindow();

    playMode.ExitPlayMode();
    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(m_Fullscreen->IsActive());
    EXPECT_FALSE(m_WindowFullscreen);
    EXPECT_EQ(m_SetFullscreenCalls, 2);
}

TEST_F(PlayModeFullscreenTests, ScriptBuildFailingBeforeFlushLeavesLayoutAndWindowUnchanged)
{
    FakeScriptBuild scriptBuild;
    PlayModeManager playMode(scriptBuild.Probe());
    AttachPopulatedWorld(playMode);
    playMode.SetOnStateChanged([this](PlayModeState state)
    {
        if (state == PlayModeState::Edit || state == PlayModeState::ChangeReview)
            m_Fullscreen->Exit();
    });

    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    scriptBuild.Snapshot.FailedModules = {"C# scripts"};
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Failed);
    ExpectUnchangedEditLayoutAndWindow();
}

TEST_F(PlayModeFullscreenTests, HeldEntryEndingWithoutWorldLeavesLayoutAndWindowUnchanged)
{
    FakeScriptBuild scriptBuild;
    scriptBuild.Snapshot.Building = true;
    PlayModeManager playMode(scriptBuild.Probe());

    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Waiting);

    scriptBuild.Snapshot.Building = false;
    playMode.Tick(0.0f);
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    ExpectUnchangedEditLayoutAndWindow();
}

TEST_F(PlayModeFullscreenTests, DisablingFullscreenBeforeFlushEntersWindowedPlay)
{
    FakeScriptBuild scriptBuild;
    PlayModeManager playMode(scriptBuild.Probe());
    AttachPopulatedWorld(playMode);

    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    m_Fullscreen->SetEnabledOnEnter(false);
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_FALSE(m_Fullscreen->IsActive());
    EXPECT_FALSE(m_WindowFullscreen);
    EXPECT_EQ(m_SetFullscreenCalls, 0);
    EXPECT_FALSE(m_Ui.GetRootElement()->HasClass(kPlayFullscreenClass));

    playMode.ExitPlayMode();
}

TEST_F(PlayModeFullscreenTests, DisablingFullscreenAndStartingBuildBeforeFlushHoldsAndEntersWindowedPlay)
{
    FakeScriptBuild scriptBuild;
    PlayModeManager playMode(scriptBuild.Probe());
    AttachPopulatedWorld(playMode);

    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    m_Fullscreen->SetEnabledOnEnter(false);
    scriptBuild.Snapshot.Building = true;
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Waiting);
    ExpectUnchangedEditLayoutAndWindow(/*expectedEnabledOnEnter=*/false);

    scriptBuild.Snapshot.Building = false;
    playMode.Tick(0.0f);
    m_PreUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_FALSE(m_Fullscreen->IsActive());
    EXPECT_FALSE(m_WindowFullscreen);
    EXPECT_EQ(m_SetFullscreenCalls, 0);
    EXPECT_FALSE(m_Ui.GetRootElement()->HasClass(kPlayFullscreenClass));

    playMode.ExitPlayMode();
}

TEST_F(PlayModeFullscreenTests, AcceptedEntryCollapsesLayoutAndStopRestoresTabAndFocus)
{
    FakeScriptBuild scriptBuild;
    PlayModeManager playMode(scriptBuild.Probe());
    AttachPopulatedWorld(playMode);

    PlayModeGameViewFocus gameViewFocus(
        [this](const PlayModeGameViewFocus::WindowVisitor& visit)
        {
            visit(m_Ui, m_Docking, [this](const std::string& panelId) { return ActivateOpenPanel(panelId); });
        },
        m_PostUiActions);

    playMode.SetOnStateChanged([this, &gameViewFocus](PlayModeState state)
    {
        gameViewFocus.OnPlayModeStateChanged(state);
        if (state == PlayModeState::Edit || state == PlayModeState::ChangeReview)
            m_Fullscreen->Exit();
    });

    m_Ui.SetFocusById(kHierarchyTreeId);
    m_Fullscreen->RequestEnterAndPlay(playMode, m_PreUiActions);
    m_PreUiActions.FlushOnce();
    m_Dockspace->RebuildFromModel();

    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_EQ(m_SetFullscreenCalls, 1);
    EXPECT_EQ(m_Ui.GetFocusedElementId(), EditorPanelIds::GameViewViewport);
    ExpectCollapsedFullscreenLayoutAndWindow();

    playMode.ExitPlayMode();
    m_Dockspace->RebuildFromModel();
    m_PostUiActions.FlushOnce();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(m_Fullscreen->IsActive());
    EXPECT_TRUE(m_Fullscreen->IsEnabledOnEnter());
    EXPECT_EQ(m_Fullscreen->GetSavedDockLayout(), nullptr);
    EXPECT_FALSE(m_WindowFullscreen);
    EXPECT_EQ(m_SetFullscreenCalls, 2);
    EXPECT_FALSE(m_Ui.GetRootElement()->HasClass(kPlayFullscreenClass));
    EXPECT_TRUE(m_Docking.IsPanelActiveTab(EditorPanelIds::SceneView));
    EXPECT_EQ(m_Ui.GetFocusedElementId(), kHierarchyTreeId);
}
