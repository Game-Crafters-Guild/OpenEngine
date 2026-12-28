// Leaf-dep stubs for EditorTests.
//
// Stubs for the SceneViewController members that SelectionTool, the toolbar and the Terrain Brush
// call, and a constructor that builds the controller on a world. The pick rule reads the predicate
// that a test sets. The real definitions live in SceneViewController.cpp, which has UI-panel deps.
// The picking entry points are NOT stubbed: the engine's SceneRaycast answers them.

#include "EditorPanelManager.h"
#include "Engine/GameUI/GameUIHost.h"
#include "Scene/SceneRaycast.h"
#include "SceneView/SceneViewGizmos.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "SceneViewNoticeRecorder.h"
#include "SceneView/SceneViewController.h"
#include "Thumbnails/ModelThumbnail/ModelThumbnailHandler.h"
#include "UI/Controls/ScenePostFxMenu.h"
#include "Mathematics/Vector3.h"

#include <array>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine
{
    void SceneViewController::OnEntityPicked(ECS::EntityHandle, bool, bool, bool) {}
    void SceneViewController::FrameOrigin() {}
    void SceneViewController::SetHoverEntity(ECS::EntityHandle, bool, HoverEntitySource) {}

    // EditorTopToolbar::WireControls binds the Help button to ShowOrActivateHelpPanel; EditorTests never invokes Help.
    void EditorPanelManager::ShowOrActivateHelpPanel(std::string_view) {}
}

namespace GameEngine
{
    // The controller built empty on a world: a tool under test reads the world, the selection and the pick rule.
    SceneViewController::SceneViewController(Engine::Renderer::RenderServices* renderServices, ECS::World& world)
        : m_RenderServices(renderServices), m_MeasureSceneGizmo(world), m_SplineSceneGizmo(world), m_World(&world)
    {
    }
    SceneViewController::~SceneViewController() = default;
    // The controller's own gizmos, which no EditorTests test draws.
    void Editor::SceneTools::CameraFrameGizmo::Render(GizmoRenderContext&) {}
    void Editor::SceneTools::ComponentGizmos::Render(GizmoRenderContext&) {}
    void Editor::SceneTools::DDGIVolumeGizmo::Render(GizmoRenderContext&) {}
    void Editor::SceneTools::LightGizmo::Render(GizmoRenderContext&) {}
    void Editor::SceneTools::ReflectionProbeGizmo::Render(GizmoRenderContext&) {}
    void Editor::SceneTools::TerrainModifierGizmo::Render(GizmoRenderContext&) {}

    // The lock-icon scene-pick blocker: the predicate a test sets, else every entity is pickable.
    bool SceneViewController::IsEntityPickable(GameEngine::ECS::EntityHandle entity) const
    {
        return !m_IsEntityPickable || m_IsEntityPickable(entity);
    }

    // Stub for the click-through pick (real impl in SceneViewController.cpp
    // with live-picking deps). Tests don't exercise scene-view clicks.
    Editor::SceneTools::ScenePickOutcome SceneViewController::PickViaClickThrough(
        const Editor::SceneTools::ScenePointerEvent&, bool)
    {
        return {};
    }

    // The out-of-line members SceneViewToolbar's click handlers and menu-item
    // actions reference. SceneViewToolbarWiringTests exercises which handler is
    // bound, never a live controller and never an open menu, so the toolbar's
    // controller stays null and these are unreachable.
    void SceneViewController::TogglePostProcessing() {}
    void SceneViewController::Toggle2DMode() {}
    void SceneViewController::SetCameraFrameGuide(bool) {}
    void SceneViewController::RefreshPixelPerfect2D() {}

    // The Mark-up tool returns its view to the transform tool after a placement; the
    // mark-up tests drive PlaceMarkup, never a live view.
    void SceneViewController::SetActiveTool(ToolKind) {}
    // ...and hands a new or edited region to the spline tool; the tests drive PlaceRegion and
    // the inspector's rows, never a live view.
    bool SceneViewController::SetActiveRegisteredTool(std::string_view) { return false; }

    // SetCameraPose's out-of-line steps, behind the Mark-ups panel's frame: the mark-up
    // tests check the pose the frame computes, never a live view.
    void SceneViewController::Sync2DModeToTransformTool() {}
    void SceneViewController::UpdateOrbit(bool) {}
    // The mark-up labels read the camera through it; their tests hand Collect a camera.
    void SceneViewController::PopulatePointerCameraState(Editor::SceneTools::ScenePointerEvent&) const {}

    // ModelInspector's Preview LOD slider notifies the model thumbnail renderer; EditorTests lays
    // out the inspector without standing up ModelThumbnailHandler.
    void ModelThumbnailHandler::SetPreviewForcedLOD(uint32_t) {}
}

namespace GameEngine::Editor
{
    // The real notice is a view overlay (SceneViewNoticeOverlay.cpp); the tests read the last text.
    std::string& TestStubs::LastSceneViewNotice()
    {
        static std::string s_Text;
        return s_Text;
    }

    TestStubs::RecordedNoticeAction& TestStubs::LastSceneViewNoticeAction()
    {
        static RecordedNoticeAction s_Action;
        return s_Action;
    }

    std::size_t& TestStubs::SceneViewNoticeCount()
    {
        static std::size_t s_Count = 0;
        return s_Count;
    }

    bool& TestStubs::SceneViewOnScreen()
    {
        static bool s_OnScreen = true;
        return s_OnScreen;
    }

    namespace
    {
    ShowNoticeDialog& NoticeDialogCallback()
    {
        static ShowNoticeDialog s_Dialog;
        return s_Dialog;
    }
    } // namespace

    void ShowSceneViewNotice(std::string text)
    {
        TestStubs::LastSceneViewNotice() = std::move(text);
        TestStubs::LastSceneViewNoticeAction() = {};
        ++TestStubs::SceneViewNoticeCount();
    }

    void ShowSceneViewNoticeWithAction(std::string text, std::string actionLabel, std::string actionTooltip,
                                       std::function<void()> onAction)
    {
        TestStubs::LastSceneViewNotice() = std::move(text);
        TestStubs::LastSceneViewNoticeAction() = {std::move(actionLabel), std::move(actionTooltip), std::move(onAction)};
        ++TestStubs::SceneViewNoticeCount();
    }

    void ShowSceneViewNoticeOrDialog(std::string title, std::string text, SceneViewNoticeAction action)
    {
        if (!TestStubs::SceneViewOnScreen() && NoticeDialogCallback())
        {
            NoticeDialogCallback()(title, text, action, {});
            return;
        }
        if (action.OnAction)
            ShowSceneViewNoticeWithAction(std::move(text), std::move(action.Label), std::move(action.Tooltip),
                                          std::move(action.OnAction));
        else
            ShowSceneViewNotice(std::move(text));
    }

    void SetSceneViewNoticeDialog(ShowNoticeDialog show)
    {
        NoticeDialogCallback() = std::move(show);
    }

    namespace
    {
    TestStubs::RecordedStandingNotice& StandingNoticeOf(SceneViewStandingNoticeKind kind)
    {
        static std::array<TestStubs::RecordedStandingNotice, static_cast<size_t>(SceneViewStandingNoticeKind::Count)> s_Standing;
        return s_Standing[static_cast<size_t>(kind)];
    }
    } // namespace

    TestStubs::RecordedStandingNotice& TestStubs::SceneViewStandingNotice()
    {
        return StandingNoticeOf(SceneViewStandingNoticeKind::KeptBackup);
    }

    TestStubs::RecordedStandingNotice& TestStubs::ChangedSceneFileNotice()
    {
        return StandingNoticeOf(SceneViewStandingNoticeKind::ChangedSceneFile);
    }

    TestStubs::RecordedStandingNotice& TestStubs::ReloadedSceneNotice()
    {
        return StandingNoticeOf(SceneViewStandingNoticeKind::ReloadedScene);
    }

    TestStubs::RecordedStandingNotice& TestStubs::StandingNotInTrashNotice()
    {
        return StandingNoticeOf(SceneViewStandingNoticeKind::NotInTrash);
    }

    TestStubs::RecordedStandingNotice& TestStubs::StandingBrokenSettingsNotice()
    {
        return StandingNoticeOf(SceneViewStandingNoticeKind::BrokenSettings);
    }

    void ShowSceneViewStandingNotice(SceneViewStandingNoticeKind kind, std::string text, SceneViewNoticeAction first,
                                     SceneViewNoticeAction second, std::string dialogTitle)
    {
        if (!dialogTitle.empty() && !TestStubs::SceneViewOnScreen() && NoticeDialogCallback())
            NoticeDialogCallback()(dialogTitle, text, first, second);
        StandingNoticeOf(kind) = {std::move(text),
                                  {std::move(first.Label), std::move(first.Tooltip), std::move(first.OnAction),
                                   std::move(first.IsShown)},
                                  {std::move(second.Label), std::move(second.Tooltip), std::move(second.OnAction)}};
    }

    void ClearSceneViewStandingNotice(SceneViewStandingNoticeKind kind) { StandingNoticeOf(kind) = {}; }
}

namespace GameEngine::Editor
{
    // Stub for the post-process menu's item builder (real impl in
    // ScenePostFxMenu.cpp, which walks the ECS world). The wiring tests never
    // open the menu the toolbar declares with it.
    std::vector<ContextMenuManipulator::Item> BuildScenePostFxMenuItems(
        SceneViewController*, SceneViewToolbar*, std::function<void()>)
    {
        return {};
    }
}
