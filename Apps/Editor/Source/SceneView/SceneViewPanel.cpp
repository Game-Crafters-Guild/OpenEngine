#include "SceneView/SceneViewPanel.h"
#include "Panels/SceneCameraSettingsPopup.h"
#include "SceneView/SceneViewController.h"
#include "SceneView/SceneViewDropPlacement.h"
#include "SceneView/SceneViewEvents.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/Assets/UILayoutAsset.h"
#include "UI/Assets/UIStyleAsset.h"
#include "UI/Controls/Label.h"
#include "UI/Interaction/ContextMenuManipulator.h"
#include "UI/EditorIcons.h"
#include "UI/StyleProperties.h"
#include "Core/Engine.h"
#include "Core/Application.h"
#include "Core/CpuProfiler.h"
#include "Assets/AssetManager.h"
#include "AssetCore/AssetTypes.h"

#include "EditorContext.h"
#include "Editor/Entities/EntityDuplicate.h"
#include "Editor/Settings/SceneViewSettings.h"
#include "Editor/Settings/SettingsStore.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "EditorContextMenu/UIContextMenu.h"
#include "Platform/ContextMenu.h"
#include "Platform/KeyStroke.h"
#include "Platform/Window.h"
#include "Scripting/EditorScriptMenuRegistry.h"
#include "UI/Controls/SceneViewToolbar.h"
#include "SceneView/TransformTool.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Widgets/CameraBookmarksWidget.h"
#include "UI/Controls/Widgets/SceneView/SceneViewMeasureOverlay.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "Thumbnails/IThumbnailProvider.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"

#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/DeleteEntitiesSelectionCommand.h"
#include "UndoRedo/DuplicateEntitiesCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "SceneView/SceneViewport/SceneViewport.h"
#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "EditorChangeNotifications.h"

#include "Components/Rendering/PostProcessVolume.h"
#include "SceneView/SceneViewToolStrip.h"
#include "SceneView/SceneViewToolStripRegistry.h"
#include "Assets/DownloadPillOverlay.h"
#include "UI/ViewOverlay/ViewOverlayHost.h"
#include "Assets/Polyhaven/PolyhavenDownloadManager.h"
#include "AssetCore/AssetTypes.h"
#include "Components/Hierarchy.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Rendering/Core/Device.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Types.h"
#include "Types/FormatNumber.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include "Logger/Logger.h"

#include <cctype>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{
// The built-in buttons' icons; the registered entries' icons join them in the reveal gate.
constexpr std::array<std::string_view, 5> kSceneToolOverlayIconPaths = {
    "Icons/arrowmouse.svg",
    "Icons/GiszmoTranslate.svg",
    "Icons/GizmoRotate.svg",
    "Icons/Giszmo_scale.svg",
    "Icons/Ruler.svg",
};

// Window-space anchor for a scene tool button's context menu. A vertical row
// (the floating overlay in its default orientation) opens the menu to the
// button's right; a horizontal row — the docked toolbar mirror, or the overlay
// after it has been dragged into its horizontal orientation — drops it below.
Mathematics::Vector2 ToolButtonMenuAnchor(const UIElement& button)
{
    const UIElement* row = button.GetParent();
    const bool horizontal = row && (row->HasClass("inline-tool-buttons") || row->HasClass("horizontal"));
    if (horizontal)
        return Mathematics::Vector2(button.GetLayoutX(),
                                    button.GetLayoutY() + button.GetLayoutHeight());
    return Mathematics::Vector2(button.GetLayoutX() + button.GetLayoutWidth(),
                                button.GetLayoutY());
}

void SetEditorBackgroundPath(UIElement& element, std::string_view path);

// The editor asset path of an icon as EditorIcons names one ("editor:Icons/x.png").
std::string_view EditorIconAssetPath(std::string_view icon)
{
    constexpr std::string_view kEditorAliasPrefix = "editor:";
    if (icon.starts_with(kEditorAliasPrefix))
        icon.remove_prefix(kEditorAliasPrefix.size());
    return icon;
}

// An editor icon as EditorIcons names one as the button's background.
void SetEditorIcon(UIElement& element, std::string_view icon)
{
    SetEditorBackgroundPath(element, EditorIconAssetPath(icon));
}

void SetEditorBackgroundPath(UIElement& element, std::string_view path)
{
    BackgroundImageSource source{};
    source.Kind = BackgroundImageSource::SourceKind::Path;
    source.Value = std::string(path);
    source.SourceAlias = std::string(GameEngine::kAssetSourceAliasEditor);

    element.Style()
        .Set(Style::BackgroundImage, std::move(source))
        .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
        .Set(Style::BackgroundSize, BackgroundSizeValue{BackgroundSizeMode::Explicit, 16.0f, false, 16.0f, false})
        .Set(Style::BackgroundPosition, BackgroundPositionValue::Percent(50.0f, 50.0f))
        .Reset(Style::BackgroundTint);
    element.MarkDirty(UIElement::VisualDirty);
}

// Scene view toolbar icon visibility context-menu toggles.
struct SceneToolbarIconToggle
{
    const char* id;      // element id inside the toolbar
    const char* label;   // user-visible menu label
    const char* prefKey; // editor preferences key
};

static const SceneToolbarIconToggle kSceneToolbarIconToggles[] = {
    {"CameraBookmarks",     "Camera Bookmarks",      "sceneView.toolbar.show.cameraBookmarks"},
    {"GridToggle",          "Grid",                  "sceneView.toolbar.show.grid"},
    {"SnapToggle",          "Snap",                  "sceneView.toolbar.show.snap"},
    {"GizmoToggle",         "Gizmos",                "sceneView.toolbar.show.gizmo"},
    {"PickModeToggle",      "Pick Mode",             "sceneView.toolbar.show.pickMode"},
    {"ToolSpaceToggle",     "Transform Space",       "sceneView.toolbar.show.toolSpace"},
    {"View2DToggle",        "2D / 3D",               "sceneView.toolbar.show.view2d"},
    {"QuadViewToggle",      "Four View Layout",      "sceneView.toolbar.show.quadView"},
    {"RotationGizmoToggle", "Rotation Gizmo",        "sceneView.toolbar.show.rotationGizmo"},
    {"ToolOverlayToggle",   "Tool Overlay Toggle",   "sceneView.toolbar.show.toolOverlay"},
};

constexpr uint32_t kCmdSceneToolbarToggleBase = 0x5301;
constexpr uint32_t kCmdSceneToolbarFpsToggle  = 0x5401;
constexpr uint32_t kCmdSceneFpsToggleVsync    = 0x5402;

} // namespace

void SceneViewPanel::OnDockTabActivationArmed(float /*contentWidth*/, float /*contentHeight*/)
{
    for (SceneViewController* controller : m_SceneControllers)
    {
        if (controller)
            controller->RequestFrame();
    }
}

SceneViewPanel::SceneViewPanel()
    : DockPanel("Scene View")
{
    Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);
    prefs.TryGetBool("sceneView.measure.createEntities", m_MeasureCreateEntitiesMode);
    std::string units;
    if (prefs.TryGetString("sceneView.measure.units", units) &&
        (units == "imperial" || units == "inches"))
    {
        m_MeasureUnitSystem = SceneViewMeasureOverlay::UnitSystem::Imperial;
    }
    std::string twoDMode;
    if (prefs.TryGetString("sceneView.measure.2dMode", twoDMode) &&
        (twoDMode == "points" || twoDMode == "twoPoints" || twoDMode == "2points"))
    {
        m_MeasureTwoDMode = SceneViewMeasureOverlay::TwoDMode::Points;
    }
}

SceneViewPanel::~SceneViewPanel()
{
    // The pending asset callbacks capture this panel; withdraw them before it goes
    // away (destroying an AssetLoadHandle does not).
    if (m_LayoutLoadHandle)
        m_LayoutLoadHandle->Cancel();
    if (m_ThemeStyleLoadHandle)
        m_ThemeStyleLoadHandle->Cancel();
    if (m_PanelStyleLoadHandle)
        m_PanelStyleLoadHandle->Cancel();
    // The panes outlive this body: unbind them while the drop services they read are alive.
    for (SceneViewport* pane : m_Viewports)
    {
        if (pane)
            pane->Bind(SceneViewportBinding{});
    }
}

void SceneViewPanel::SetChangeNotifications(Editor::EditorChangeNotifications* notifications)
{
    m_ChangeNotifications = notifications;
}

void SceneViewPanel::SetSceneController(SceneViewController* controller)
{
    SetSceneControllerForSlot(ViewportSlot::Perspective, controller);
}

bool SceneViewPanel::HandleSceneViewCommandShortcut(SceneViewController* controller, UIEvent& ev)
{
    if (!controller)
        return false;

    // T: toggle pick mode (exact entity vs model-instance root). Pick mode is
    // a global scene-view setting, so it lives in the shared shortcut path and
    // works from perspective and quad viewports alike.
    if (ev.Mods == 0 && ev.Key == Input::kKeyCode_T)
    {
        auto& settings = Editor::SceneViewSettings::Get();
        settings.SetExactPickMode(!settings.GetExactPickMode());
        if (m_Toolbar)
            m_Toolbar->UpdatePickModeButtonState();
        ev.Stop();
        return true;
    }

    // Delete/Backspace while the active tool holds a selection of its own (spline
    // knots): the keys belong to that selection, not the entity that owns it. The tool
    // reports whether it took the key, so a tool with nothing selected still falls
    // through to entity deletion below.
    if (ev.Mods == 0 && (ev.Key == Input::kKeyCode_Delete || ev.Key == Input::kKeyCode_Backspace))
    {
        Editor::SceneTools::ISceneTool* activeTool = controller->GetToolContext().GetActiveTool();
        if (activeTool && activeTool->DeleteSelection())
        {
            ev.Stop();
            return true;
        }
    }

    // Delete key: delete the selected entity as a single undo step.
    if (Editor::MatchesCatalogShortcut("Scene View", "Delete Entity", ev.Key, ev.Mods))
    {
        auto* xfTool = controller->GetTransformTool();
        const ECS::EntityHandle selected = xfTool ? xfTool->GetTargetEntity() : ECS::EntityHandle{};
        SceneViewport* pane = BoundViewportFor(controller);
        ECS::World* world = pane ? pane->GetWorld() : nullptr;
        if (world && selected.IsValid() && world->IsValid(selected))
        {
            auto ents = Editor::DeleteEntitiesCommand::CollectSubtree(*world, selected);
            if (!ents.empty())
            {
                const SceneViewportBinding& binding = pane->GetBinding();
                Editor::UndoRedoService* undo = binding.Undo;
                const std::string undoName = "Delete Entity";
                if (undo)
                {
                    // Delete + deselect + (on undo) re-select the entity as one undo step, so a
                    // single Ctrl+Z brings it back AND restores the scene-view selection (redo
                    // re-deletes + deselects). OnEntityPicked syncs to the Hierarchy via
                    // ApplySelectionProgrammatic, which suppresses its own selection-undo.
                    const ECS::EntityHandle reselect = selected;
                    auto onDeleted = [controller]() { controller->OnEntityPicked({}); };
                    auto onRevived = [controller, reselect]() { controller->OnEntityPicked(reselect); };
                    undo->Execute(std::make_unique<Editor::DeleteEntitiesSelectionCommand>(
                        undoName, world, binding.Notifications, std::move(ents),
                        std::move(onDeleted), std::move(onRevived)));
                }
                else
                {
                    Editor::DeleteEntitiesCommand cmdObj(
                        undoName, world, binding.Notifications, std::move(ents));
                    cmdObj.Redo();
                    controller->OnEntityPicked({});
                }
                ev.Stop();
                return true;
            }
        }
        return false;
    }

    // Cmd/Ctrl+D: duplicate selected entities.
    if (Editor::MatchesCatalogShortcut("Scene View", "Duplicate", ev.Key, ev.Mods))
    {
        SceneViewController* selectionController = controller;
        if (!selectionController || selectionController->GetSelectedEntities().empty())
        {
            if (m_Controller && !m_Controller->GetSelectedEntities().empty())
                selectionController = m_Controller;
        }
        if (!selectionController || selectionController->GetSelectedEntities().empty())
        {
            for (SceneViewController* slotController : m_SceneControllers)
            {
                if (slotController && !slotController->GetSelectedEntities().empty())
                {
                    selectionController = slotController;
                    break;
                }
            }
        }

        const auto& selected = selectionController ? selectionController->GetSelectedEntities()
                                                   : controller->GetSelectedEntities();
        SceneViewport* pane = BoundViewportFor(controller);
        ECS::World* world = pane ? pane->GetWorld() : nullptr;
        if (world && !selected.empty())
        {
            // Copy: `selected` aliases the controller's live selection, which the
            // post-duplicate re-select below replaces.
            const std::vector<ECS::EntityHandle> selectionBefore = selected;
            if (m_Context && m_Context->UndoRedo)
                m_Context->UndoRedo->CommitPendingEdit();
            const Editor::EntityDuplicateResult duplicate = Editor::DuplicateEntitySubtreeRoots(*world, selectionBefore);
            const std::vector<ECS::EntityHandle>& newRoots = duplicate.NewRoots;

            SceneViewController* notifyController = controller ? controller : selectionController;

            const SceneViewportBinding& binding = pane->GetBinding();
            Editor::UndoRedoService* undo = binding.Undo;
            if (undo && !newRoots.empty() && notifyController)
            {
                // NewRoots only lists the duplicated top roots; the command must own
                // the clones' full subtrees so undo removes every cloned entity.
                std::vector<ECS::EntityHandle> clones;
                clones.reserve(newRoots.size() * 4);
                for (const auto& nr : newRoots)
                {
                    auto subtree = Editor::DeleteEntitiesCommand::CollectSubtree(*world, nr);
                    clones.insert(clones.end(), subtree.begin(), subtree.end());
                }

                // Redo re-selects the clones; Undo restores the pre-duplicate
                // selection — both as part of THIS undo entry. Selection routes
                // through the controller like the delete path: it fires the normal
                // callbacks that sync hierarchy and inspector, and the hierarchy
                // side suppresses its own selection-undo.
                auto selectViaController = [notifyController](const std::vector<ECS::EntityHandle>& ents)
                {
                    if (ents.empty())
                        notifyController->OnEntityPicked({});
                    else if (ents.size() == 1)
                        notifyController->OnEntityPicked(ents.front());
                    else
                        notifyController->OnEntitiesMarqueeSelected(ents, false);
                };
                std::vector<ECS::EntityHandle> cloneRoots = newRoots;
                auto onClonesRestored = [selectViaController, cloneRoots]()
                { selectViaController(cloneRoots); };
                auto onClonesRemoved = [selectViaController, selectionBefore]()
                { selectViaController(selectionBefore); };

                const std::string undoName = (newRoots.size() > 1) ? "Duplicate Entities" : "Duplicate Entity";
                undo->CommitAlreadyApplied(std::make_unique<Editor::DuplicateEntitiesCommand>(
                    undoName, Editor::NewEntitiesKind::Duplicated, world, binding.Notifications, std::move(clones),
                    std::move(onClonesRestored), std::move(onClonesRemoved)));
            }

            SceneViewportEdits(*world, binding).MarkStructureChanged();

            // Match HierarchyPanel::DuplicateSelectedEntities: select the new
            // roots through the scene controller that received the shortcut.
            // That controller fires the normal callbacks, which sync hierarchy,
            // inspector, and every split viewport from one authoritative source.
            if (!newRoots.empty() && notifyController)
            {
                if (newRoots.size() == 1)
                    notifyController->OnEntityPicked(newRoots.front());
                else
                    notifyController->OnEntitiesMarqueeSelected(newRoots, false);
            }
        }
        ev.Stop();
        return true;
    }

    return false;
}

void SceneViewPanel::SetContext(const EditorContext* ctx)
{
    m_Context = ctx;
    m_Window = ctx ? ctx->MainWindow : nullptr;
    m_DropServices.Context = ctx;
    m_DropServices.Pills = GetDownloadPillOverlay();
}

const SceneViewCameraGesture* SceneViewPanel::ActiveCameraGesture() const
{
    const SceneViewport* pane = m_Viewports[static_cast<size_t>(m_ActiveViewportSlot)];
    return pane ? &pane->GetCameraGesture() : nullptr;
}

float SceneViewPanel::GetYawDeg() const
{
    const SceneViewCameraGesture* gesture = ActiveCameraGesture();
    return gesture ? gesture->YawDeg : 0.0f;
}

float SceneViewPanel::GetPitchDeg() const
{
    const SceneViewCameraGesture* gesture = ActiveCameraGesture();
    return gesture ? gesture->PitchDeg : 0.0f;
}

void SceneViewPanel::SetYawPitch(float yawDeg, float pitchDeg)
{
    SceneViewport* pane = m_Viewports[static_cast<size_t>(m_ActiveViewportSlot)];
    if (!pane)
        return;
    pane->GetCameraGesture().YawDeg = yawDeg;
    pane->GetCameraGesture().PitchDeg = pitchDeg;
}

bool SceneViewPanel::IsLooking() const
{
    const SceneViewCameraGesture* gesture = ActiveCameraGesture();
    return gesture && gesture->IsLooking();
}

bool SceneViewPanel::IsOrbiting() const
{
    const SceneViewCameraGesture* gesture = ActiveCameraGesture();
    return gesture && gesture->IsOrbiting();
}

bool SceneViewPanel::IsPanning() const
{
    const SceneViewCameraGesture* gesture = ActiveCameraGesture();
    return gesture && gesture->Panning;
}

bool SceneViewPanel::IsDollying() const
{
    const SceneViewCameraGesture* gesture = ActiveCameraGesture();
    return gesture && gesture->Dollying;
}

void SceneViewPanel::OnMountVisibilityChanged(bool isVisible)
{
    // A panel mounted visible with an owner manager starts its bind here. The bind's posted
    // completion then drains before the next layout pass, so that pass sizes the viewport.
    // OnPostLayout is the fallback for a mount that has no owner manager yet.
    if (!isVisible || m_BindApplied || m_BindPending || m_BindFailed || !GetOwnerManager())
        return;

    m_BindPending = true;
    BindFromAssetsDeferred();
}

void SceneViewPanel::OnPostLayout()
{
    // Bind panel-local UXML/CSS once the panel is attached to a UIManager and has
    // entered the layout pipeline. Use a deferred action so we never mutate the
    // UI tree during layout/geometry traversal.
    if (!m_BindApplied && !m_BindPending && !m_BindFailed && GetOwnerManager())
    {
        m_BindPending = true;
        // A dropped action never runs, so it would never release the latch: release it
        // here instead and let the next laid-out frame try again.
        if (!this->PostAction([this]()
                              { this->BindFromAssetsDeferred(); }))
            m_BindPending = false;
    }

    // Dock splitters can relayout the Scene View continuously while the popup
    // remains open. Re-read the toolbar button geometry after layout completes;
    // doing this through PostAction avoids mutating style during the layout walk.
    if (m_CameraSettingsPopup && m_CameraSettingsPopup->IsVisible() &&
        !m_CameraSettingsPopupLayoutScheduled && GetOwnerManager())
    {
        m_CameraSettingsPopupLayoutScheduled = true;
        this->PostAction([this]()
                         {
                             m_CameraSettingsPopupLayoutScheduled = false;
                             RefreshCameraSettingsPopupLayout();
                         });
    }
}

void SceneViewPanel::BindFromAssetsDeferred()
{
    UIManager* ui = GetOwnerManager();
    if (!ui)
    {
        // Detached between scheduling and draining: transient, so release the
        // latch and let the next laid-out frame schedule a fresh attempt.
        m_BindPending = false;
        return;
    }

    // m_BindPending stays set: LoadBindAttachLayoutAndStyle hands it to the async
    // load, whose completion is what resolves it.
    LoadBindAttachLayoutAndStyle(ui);

    RefreshElementPointers();

    RegisterViewportEvents();

    // INVARIANT: the layout subtree exists only after the load completion, which runs through the
    // post handle. So this call finds no toolbar elements and wires no click handler. Do not bind
    // the layout in this call, or each click fires twice.
    BindToolbarWidgets();
    WireToolOverlay();
}

void SceneViewPanel::MarkBindFailed(std::string_view reason)
{
    m_BindPending = false;
    m_BindFailed = true;
    Logger::Log::Error(
        "SceneViewPanel: layout bind failed ({}). The panel stays unbound; "
        "check that UI/panels/SceneViewPanel.uxml is staged under the editor asset mount.",
        reason);
}

void SceneViewPanel::LoadBindAttachLayoutAndStyle(UIManager* ui)
{
    (void)ui;
    auto& am = EngineCore::GetInstance().GetAssetManager();

    const std::filesystem::path layoutAssetPath = std::filesystem::path("UI") / "panels" / "SceneViewPanel.uxml";
    const std::filesystem::path styleAssetPath = std::filesystem::path("UI") / "panels" / "SceneViewPanel.css";
    const std::filesystem::path sceneViewThemeAssetPath = std::filesystem::path("UI") / "theme" / "scene-view.css";

    const GUID layoutGuid = am.ResolveAssetGuid(layoutAssetPath, GameEngine::kAssetSourceAliasEditor);
    const GUID styleGuid = am.ResolveAssetGuid(styleAssetPath, GameEngine::kAssetSourceAliasEditor);
    const GUID sceneViewThemeGuid = am.ResolveAssetGuid(sceneViewThemeAssetPath, GameEngine::kAssetSourceAliasEditor);

    // IMPORTANT: avoid blocking waits (`future.get()`) on the UI thread.
    // Load and apply assets asynchronously; cancel callbacks automatically if the panel is destroyed.

    // Bind layout children. Reached once per attempt: the mount entry and OnPostLayout set
    // m_BindPending for the whole attempt, so there is no second entry to guard against and every exit
    // below resolves the latch.
    if (layoutGuid.IsNull())
    {
        MarkBindFailed("the layout guid did not resolve from the editor asset source");
    }
    else
    {
        m_LayoutLoadHandle = std::make_unique<AssetLoadHandle>(
            am.LoadAsset(layoutGuid,
                         [this, post = GetPostHandle(), layoutGuid](Result<SharedPtr<Asset>, AssetError> r)
                         {
                             // The load completes on a worker; every latch mutation below
                             // runs on the UI thread through PostAction.
                             const bool loaded = r.IsOk() && r.Value() &&
                                                 r.Value()->GetType() == AssetType::UILayout;
                             post.Post([this, layoutGuid, loaded]()
                                              {
                                                  if (!loaded)
                                                      return MarkBindFailed("the layout asset did not load");
                                                  UIManager* ui2 = GetOwnerManager();
                                                  if (!ui2 || m_BindApplied)
                                                  {
                                                      m_BindPending = false;
                                                      return;
                                                  }
                                                  auto& am2 = EngineCore::GetInstance().GetAssetManager();
                                                  auto a2 = am2.GetAsset(layoutGuid);
                                                  if (!a2 || a2->GetType() != AssetType::UILayout)
                                                      return MarkBindFailed("the loaded layout asset is not a UILayout");
                                                  const bool ok = ui2->BindLayoutToSubtreeChildrenFromAsset(this, *static_cast<UILayoutAsset*>(a2.get()));
                                                  if (!ok)
                                                      return MarkBindFailed("binding the layout into the panel subtree was rejected");

                                                  m_BindApplied = true;
                                                  m_BindPending = false;
                                                  // Now that the UXML children exist, resolve pointers and bind event handlers.
                                                  // Without this, optimized builds can race: RegisterViewportEvents() runs before
                                                  // SceneViewViewport exists and never gets retried, leaving SceneView input dead.
                                                  RefreshElementPointers();
                                                  RegisterViewportEvents();
                                                  BindToolbarWidgets();
                                                  WireToolOverlay();
                                              });
                         },
                         AssetLoadPriority::High));
    }

    // Attach scene-view theme stylesheet first (base styles), then panel-specific stylesheet.
    if (!sceneViewThemeGuid.IsNull() && !m_ThemeStyleLoadHandle)
    {
        m_ThemeStyleLoadHandle = std::make_unique<AssetLoadHandle>(
            am.LoadAsset(sceneViewThemeGuid,
                         [this, post = GetPostHandle(), sceneViewThemeGuid, styleGuid](Result<SharedPtr<Asset>, AssetError> r)
                         {
                             if (!r.IsOk() || !r.Value() || r.Value()->GetType() != AssetType::UIStyle)
                                 return;
                             post.Post([this, sceneViewThemeGuid, styleGuid]()
                                              {
                                                  UIManager* ui2 = GetOwnerManager();
                                                  if (!ui2)
                                                      return;
                                                  auto& am2 = EngineCore::GetInstance().GetAssetManager();
                                                  auto a2 = am2.GetAsset(sceneViewThemeGuid);
                                                  if (a2 && a2->GetType() == AssetType::UIStyle)
                                                  {
                                                      (void)ui2->AttachStyleToSubtreeFromAsset(this, *static_cast<UIStyleAsset*>(a2.get()));
                                                  }

                                                  // Now load/apply the panel-specific style (higher precedence).
                                                  if (!styleGuid.IsNull() && !m_PanelStyleLoadHandle)
                                                  {
                                                      m_PanelStyleLoadHandle = std::make_unique<AssetLoadHandle>(
                                                          am2.LoadAsset(styleGuid,
                                                                       [this, styleGuid, post = GetPostHandle()](Result<SharedPtr<Asset>, AssetError> r2)
                                                                       {
                                                                           if (!r2.IsOk() || !r2.Value() || r2.Value()->GetType() != AssetType::UIStyle)
                                                                               return;
                                                                           post.Post([this, styleGuid]()
                                                                                            {
                                                                                                UIManager* ui3 = GetOwnerManager();
                                                                                                if (!ui3)
                                                                                                    return;
                                                                                                auto& am3 = EngineCore::GetInstance().GetAssetManager();
                                                                                                auto a3 = am3.GetAsset(styleGuid);
                                                                                                if (a3 && a3->GetType() == AssetType::UIStyle)
                                                                                                {
                                                                                                    (void)ui3->AttachStyleToSubtreeFromAsset(this, *static_cast<UIStyleAsset*>(a3.get()));
                                                                                                }
                                                                                            });
                                                                       },
                                                                       AssetLoadPriority::High));
                                                  }
                                              });
                         },
                         AssetLoadPriority::High));
    }
}

void SceneViewPanel::RefreshElementPointers()
{
    // Refresh element pointers by id in case hot-reload reconciliation swapped nodes.
    m_ViewportSlots.fill(nullptr);
    m_ViewportLabels.fill(nullptr);
    if (UIElement* vp = FindById("SceneViewViewport"_sid))
    {
        m_Viewport = vp;
        m_ViewportSlots[static_cast<size_t>(ViewportSlot::Perspective)] = vp;
    }
    m_ViewportSlots[static_cast<size_t>(ViewportSlot::Top)] = FindById("SceneViewViewportTop"_sid);
    m_ViewportSlots[static_cast<size_t>(ViewportSlot::Front)] = FindById("SceneViewViewportFront"_sid);
    m_ViewportSlots[static_cast<size_t>(ViewportSlot::Side)] = FindById("SceneViewViewportSide"_sid);
    for (size_t i = 0; i < m_ViewportSlots.size(); ++i)
        m_Viewports[i] = dynamic_cast<SceneViewport*>(m_ViewportSlots[i]);
    // Every pane hosts a world render target sized from its own rect, so the
    // rect has to land on whole device pixels or the `cover` fit resolves to a
    // non-unit scale and the pane is resampled (see SetSnapRectToDevicePixels).
    for (UIElement* slot : m_ViewportSlots)
    {
        if (slot)
            slot->SetSnapRectToDevicePixels(true);
    }
    // Which quadrant each slot occupies in the four-view layout is fixed
    // (QuadrantName below). Naming it lets the theme round only the four corners
    // on the outside of the block, leaving the seams where panes meet square.
    if (UIElement* e = m_ViewportSlots[static_cast<size_t>(ViewportSlot::Top)])
        e->AddClass("quad-top-left");
    if (UIElement* e = m_ViewportSlots[static_cast<size_t>(ViewportSlot::Front)])
        e->AddClass("quad-top-right");
    if (UIElement* e = m_ViewportSlots[static_cast<size_t>(ViewportSlot::Side)])
        e->AddClass("quad-bottom-left");
    if (UIElement* e = m_ViewportSlots[static_cast<size_t>(ViewportSlot::Perspective)])
        e->AddClass("quad-bottom-right");
    m_ViewportLabels[static_cast<size_t>(ViewportSlot::Perspective)] =
        dynamic_cast<Label*>(FindById("SceneViewViewportLabelPerspective"_sid));
    m_ViewportLabels[static_cast<size_t>(ViewportSlot::Top)] =
        dynamic_cast<Label*>(FindById("SceneViewViewportLabelTop"_sid));
    m_ViewportLabels[static_cast<size_t>(ViewportSlot::Front)] =
        dynamic_cast<Label*>(FindById("SceneViewViewportLabelFront"_sid));
    m_ViewportLabels[static_cast<size_t>(ViewportSlot::Side)] =
        dynamic_cast<Label*>(FindById("SceneViewViewportLabelSide"_sid));
    m_QuadSplitVerticalTop = FindById("SceneViewQuadSplitVerticalTop"_sid);
    m_QuadSplitVerticalBottom = FindById("SceneViewQuadSplitVerticalBottom"_sid);
    m_QuadSplitHorizontal = FindById("SceneViewQuadSplitHorizontal"_sid);
    m_Toolbar = dynamic_cast<SceneViewToolbar*>(FindById("SceneViewToolbar"_sid));
    if (m_Toolbar)
    {
        m_Toolbar->SetSceneController(m_Controller);
        if (m_OnToolbarReady)
            m_OnToolbarReady(m_Toolbar);
    }
    m_FpsLabel = nullptr;
    if (m_Viewport)
    {
        m_FpsLabel = dynamic_cast<Label*>(m_Viewport->FindById("SceneViewFpsLabel"_sid));
    }
    if (m_FpsLabel)
    {
        auto& style = m_FpsLabel->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PositionTop, StyleLength::Px(14.0f))
            .Set(Style::PositionRight, StyleLength::Px(14.0f));
        if (m_FpsVisible)
        {
            style.Reset(Style::Opacity);
            style.Reset(Style::PointerEvents);
        }
        else
        {
            style.Set(Style::Opacity, 0.0f);
            style.Set(Style::PointerEvents, false);
        }
    }
    for (size_t i = 0; i < m_ViewportLabels.size(); ++i)
        UpdateQuadViewLabel(static_cast<ViewportSlot>(i));
    for (UIElement* slot : m_ViewportSlots)
    {
        if (slot)
            slot->SetFocusable(true);
    }
    ApplyQuadViewLayout();
    PushMeasureSettings();
    BindViewports();
}

void SceneViewPanel::FocusViewport(UIElement* viewport)
{
    if (!viewport)
        return;
    // Scene View camera movement is driven by the editor input action system.
    // Giving the viewport UI focus makes UIManager consume keys like W/A/S/D
    // before those actions can see them. Use SetFocusById("") instead of
    // ClearFocus() so UIManager treats this as an explicit focus choice during
    // mouse-down dispatch and does not auto-focus the clicked viewport again.
    if (UIManager* ui = GetOwnerManager())
        ui->SetFocusById("");
}

void SceneViewPanel::FocusSceneViewViewport()
{
    FocusViewport(GetActiveViewportElement());
}


void SceneViewPanel::RegisterViewportEvents()
{
    // should only be called after m_Viewport is bound to UI
    RegisterQuadSplitHandleEvents();

    if (m_ViewportEventsBound)
    {
        return;
    }
    if (!m_Viewport)
    {
        return;
    }

    // Prevent duplicate handler registration.
    m_ViewportEventsBound = true;

    UIElement* overlayHost = GetViewportForOverlay();
    if (!m_FpsLabel && overlayHost)
    {
        auto fpsLabel = std::make_unique<Label>();
        fpsLabel->SetId("SceneViewFpsLabel");
        fpsLabel->AddClass("fps-counter");
        fpsLabel->SetText("FPS: --");

        // Try to restore persisted FPS label position and visibility from
        // editor preferences. If present, anchor with left/top instead of
        // the default bottom-left.
        double savedFpsX = 0.0;
        double savedFpsY = 0.0;
        bool hasFpsPos = false;
        {
            Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
            std::string err;
            (void)prefs.Load(&err);
            const bool hasX = prefs.TryGetDouble("sceneView.fpsLabel.x", savedFpsX);
            const bool hasY = prefs.TryGetDouble("sceneView.fpsLabel.y", savedFpsY);
            hasFpsPos = hasX && hasY;
            (void)prefs.TryGetBool("sceneView.fpsLabel.visible", m_FpsVisible);
        }

        {
            auto& style = fpsLabel->Style()
                .Set(Style::Position, PositionType::Absolute);
            if (hasFpsPos)
            {
                style.Set(Style::PositionLeft, StyleLength::Px(static_cast<float>(savedFpsX)))
                     .Set(Style::PositionTop,  StyleLength::Px(static_cast<float>(savedFpsY)));
                m_FpsUsingDefaultPosition = false;
            }
            else
            {
                // Default: bottom-left corner of the viewport. The .fps-counter
                // CSS class sets an explicit width and height so Yoga can
                // resolve bottom-anchoring without stretching the node.
                style.Set(Style::PositionLeft,   StyleLength::Px(14.0f))
                     .Set(Style::PositionBottom, StyleLength::Px(14.0f));
                m_FpsUsingDefaultPosition = true;
            }
            if (m_FpsVisible)
            {
                style.Reset(Style::Opacity);
                style.Reset(Style::PointerEvents);
            }
            else
            {
                style.Set(Style::Opacity, 0.0f);
                style.Set(Style::PointerEvents, false);
            }
        }
        m_FpsLabel = fpsLabel.get();
        // Add FPS label to viewport so absolute positioning works correctly.
        overlayHost->AddChild(std::move(fpsLabel));

        // The view overlays (the "Loading scene" and "Compiling shaders" banners, notices)
        // stack on the layer the overlay host adds to this viewport.
        PublishOverlayLayer(*overlayHost);

        // Drag-to-reposition with LMB. Label lives inside the active viewport, so the
        // final Left/Top values are viewport-local.
        m_FpsLabel->RegisterEventHandler(kEventMouseDown, [this](UIEvent& e) {
            if (e.Button == 1)
            {
                m_FpsContextMenuArmed = true;
                if (m_FpsLabel)
                    e.Capture(m_FpsLabel);
                e.Stop();
                return;
            }
            if (e.Button != 0) return;
            if (!m_FpsLabel) return;
            m_FpsLabelDrag.pressed     = true;
            m_FpsLabelDrag.active      = false;
            m_FpsLabelDrag.startMouseX = e.X;
            m_FpsLabelDrag.startMouseY = e.Y;
            m_FpsLabelDrag.startLabelX = m_FpsLabel->GetLayoutX();
            m_FpsLabelDrag.startLabelY = m_FpsLabel->GetLayoutY();
            e.Capture(m_FpsLabel);
            e.Stop();
        });

        m_FpsLabel->RegisterEventHandler(kEventMouseMove, [this](UIEvent& e) {
            if (m_FpsContextMenuArmed)
            {
                e.Stop();
                return;
            }
            if (!m_FpsLabelDrag.pressed) return;
            if (!m_FpsLabel) return;
            UIElement* fpsViewport = m_FpsLabel->GetParent();
            if (!fpsViewport) return;

            const float dx = e.X - m_FpsLabelDrag.startMouseX;
            const float dy = e.Y - m_FpsLabelDrag.startMouseY;

            if (!m_FpsLabelDrag.active)
            {
                constexpr float kDragThresholdPx = 5.0f;
                if ((dx * dx + dy * dy) < (kDragThresholdPx * kDragThresholdPx))
                    return;
                m_FpsLabelDrag.active = true;
            }

            // Convert absolute drag delta into viewport-local absolute
            // position. The label anchors via Left/Top once dragging starts,
            // so clear the default Right anchor.
            float newX = (m_FpsLabelDrag.startLabelX + dx) - fpsViewport->GetLayoutX();
            float newY = (m_FpsLabelDrag.startLabelY + dy) - fpsViewport->GetLayoutY();

            const float vw  = fpsViewport->GetLayoutWidth();
            const float vh  = fpsViewport->GetLayoutHeight();
            const float lw  = m_FpsLabel->GetLayoutWidth();
            const float lh  = m_FpsLabel->GetLayoutHeight();
            const float maxX = std::max(0.0f, vw - lw);
            const float maxY = std::max(0.0f, vh - lh);
            newX = std::clamp(newX, 0.0f, maxX);
            newY = std::clamp(newY, 0.0f, maxY);

            {
                auto& ov = m_FpsLabel->Style();
                ov.Reset(Style::PositionRight);
                ov.Reset(Style::PositionBottom);
                ov.Reset(Style::MarginLeft);
                ov.Set(Style::Position,     PositionType::Absolute)
                  .Set(Style::PositionLeft, StyleLength::Px(newX))
                  .Set(Style::PositionTop,  StyleLength::Px(newY));
            }
            /* Same as SceneToolOverlay drag: captured-move fast path can skip Yoga without this. */
            m_FpsLabel->RequestRelayout();
            e.Stop();
        });

        m_FpsLabel->RegisterEventHandler(kEventMouseUp, [this](UIEvent& e) {
            if (e.Button == 1)
            {
                const bool shouldOpen = m_FpsContextMenuArmed &&
                                        m_FpsLabel &&
                                        m_FpsLabel->ContainsPoint(e.X, e.Y);
                m_FpsContextMenuArmed = false;
                if (shouldOpen)
                    ShowFpsContextMenu(e.X, e.Y);
                e.Stop();
                return;
            }
            if (e.Button != 0) return;
            const bool wasDragActive = m_FpsLabelDrag.active;
            m_FpsLabelDrag.pressed = false;
            m_FpsLabelDrag.active  = false;

            if (!wasDragActive || !m_FpsLabel)
                return;
            UIElement* fpsViewport = m_FpsLabel->GetParent();
            if (!fpsViewport)
                return;

            e.Stop();

            const float localX = m_FpsLabel->GetLayoutX() - fpsViewport->GetLayoutX();
            const float localY = m_FpsLabel->GetLayoutY() - fpsViewport->GetLayoutY();

            // User has now manually positioned the label — stop auto-shifting
            // it to avoid the rotation gizmo on subsequent frames.
            m_FpsUsingDefaultPosition = false;

            Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
            std::string err;
            (void)prefs.Load(&err);
            prefs.SetDouble("sceneView.fpsLabel.x", static_cast<double>(localX));
            prefs.SetDouble("sceneView.fpsLabel.y", static_cast<double>(localY));
            (void)prefs.Save(&err);
        });
    }

    SyncViewportOverlays();
}


void SceneViewPanel::BindToolbarWidgets()
{
    if (m_Toolbar)
    {
        m_Toolbar->SetOnToggleView2D([this]() {
            return ToggleActiveViewport2DMode();
        });
    }

    auto* bookmarks = dynamic_cast<CameraBookmarksWidget*>(FindById("CameraBookmarks"_sid));
    if (bookmarks)
    {
        bookmarks->SetSceneController(m_Controller);
        bookmarks->SetPanel(this);
        m_Controller->SetBookmarksWidget(bookmarks);
        m_CameraBookmarksBoundInstanceId = bookmarks->GetInstanceId();
    }

    BindViewports();

    // Add preview popup
    {
        // popup wrapper
        auto preview = std::make_unique<UIElement>();
        preview->AddClass("camera-bookmarks-preview");

        // image child
        auto img = std::make_unique<UIElement>();
        img->AddClass("camera-bookmarks-preview-image");

        preview->AddChild(std::move(img));

        m_BookmarkPreviewPopup = preview.get();
        preview->SetOverlayLayer(OverlayLayer::Tooltip);
        AddChild(std::move(preview));
    }

    // Asset preview overlay (full viewport, hidden by default)
    if (UIElement* previewViewport = GetViewportForOverlay())
    {
        auto overlay = std::make_unique<UIElement>();
        overlay->AddClass("scene-asset-preview");
        overlay->SetId("SceneAssetPreview");
        {
            overlay->Style().Set(Style::Display, DisplayMode::None);
        }

        auto image = std::make_unique<UIElement>();
        image->AddClass("scene-asset-preview-image");
        image->SetId("SceneAssetPreviewImage");

        m_AssetPreviewOverlay = overlay.get();
        m_AssetPreviewImage = image.get();

        overlay->AddChild(std::move(image));
        previewViewport->AddChild(std::move(overlay));
        SyncViewportOverlays();
    }
}

void SceneViewPanel::SetMeasureToolEnabled(bool enabled)
{
    if (m_MeasureToolEnabled == enabled)
        return;

    m_MeasureToolEnabled = enabled;
    ApplyMeasureSoloMode(enabled);
    PushMeasureSettings();
    UpdateMeasureToolButtons();
    UpdateToolOverlayModeButtons();
}

void SceneViewPanel::ToggleMeasureTool()
{
    SetMeasureToolEnabled(!m_MeasureToolEnabled);
}

void SceneViewPanel::UpdateMeasureToolButtons()
{
    static const char* kIds[] = {
        "MeasureToolBtn",
        "InlineMeasureBtn"
    };

    for (const char* id : kIds)
    {
        if (auto* btn = dynamic_cast<Button*>(FindById(HashStringId(id))))
        {
            if (m_MeasureToolEnabled)
                btn->AddClass("icon-active");
            else
                btn->RemoveClass("icon-active");
        }
    }
}

void SceneViewPanel::ApplyMeasureSoloMode(bool enabled)
{
    for (size_t i = 0; i < m_MeasureSavedControllerState.size(); ++i)
    {
        SceneViewController* controller = GetSceneControllerForSlot(static_cast<ViewportSlot>(i));
        if (!controller)
            continue;

        if (enabled)
        {
            if (!m_MeasureSavedControllerState[i])
            {
                m_MeasureSavedToolKinds[i] = static_cast<std::uint8_t>(controller->GetActiveToolKind());
                m_MeasureSavedTransformGizmosVisible[i] = controller->AreTransformGizmosVisible();
                m_MeasureSavedControllerState[i] = true;
            }
            controller->SetActiveTool(SceneViewController::ToolKind::Selection);
            controller->SetTransformGizmosVisible(false);
        }
        else if (m_MeasureSavedControllerState[i])
        {
            controller->SetTransformGizmosVisible(m_MeasureSavedTransformGizmosVisible[i]);
            controller->SetActiveTool(static_cast<SceneViewController::ToolKind>(m_MeasureSavedToolKinds[i]));
            m_MeasureSavedControllerState[i] = false;
        }
    }
}

void SceneViewPanel::SetMeasureUnitSystem(SceneViewMeasureOverlay::UnitSystem unitSystem)
{
    if (m_MeasureUnitSystem == unitSystem)
        return;

    m_MeasureUnitSystem = unitSystem;
    PushMeasureSettings();

    Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);
    prefs.SetString("sceneView.measure.units",
                    unitSystem == SceneViewMeasureOverlay::UnitSystem::Imperial ? "imperial" : "metric");
    (void)prefs.Save(&err);
}

void SceneViewPanel::SetMeasureTwoDMode(SceneViewMeasureOverlay::TwoDMode mode)
{
    if (m_MeasureTwoDMode == mode)
        return;

    m_MeasureTwoDMode = mode;
    PushMeasureSettings();

    Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);
    prefs.SetString("sceneView.measure.2dMode",
                    mode == SceneViewMeasureOverlay::TwoDMode::Points ? "points" : "triangle");
    (void)prefs.Save(&err);
}

SceneViewportBinding SceneViewPanel::MakeViewportBinding(SceneViewController* controller)
{
    SceneViewportBinding binding{};
    binding.Controller = controller;
    binding.Undo = m_Context ? m_Context->UndoRedo : nullptr;
    binding.Notifications = m_ChangeNotifications;
    // The panel owns its panes, so it outlives every copy of the binding they hand out.
    binding.OnDirty = [this]()
    {
        if (m_Context && m_Context->OnSceneDirty)
            m_Context->OnSceneDirty();
    };
    binding.Host = this;
    binding.Drop = &m_DropServices;
    return binding;
}

void SceneViewPanel::BindViewport(ViewportSlot slot)
{
    const size_t index = static_cast<size_t>(slot);
    SceneViewport* viewport = index < m_Viewports.size() ? m_Viewports[index] : nullptr;
    if (!viewport)
        return;
    SceneViewController* controller = GetSceneControllerForSlot(slot);
    const SceneViewportBinding& bound = viewport->GetBinding();
    Editor::UndoRedoService* undo = controller && m_Context ? m_Context->UndoRedo : nullptr;
    Editor::EditorChangeNotifications* notifications = controller ? m_ChangeNotifications : nullptr;
    SceneViewportHost* host = controller ? this : nullptr;
    const SceneViewportDropServices* drop = controller ? &m_DropServices : nullptr;
    if (bound.Controller != controller || bound.Undo != undo || bound.Notifications != notifications ||
        bound.Host != host || bound.Drop != drop)
        viewport->Bind(controller ? MakeViewportBinding(controller) : SceneViewportBinding{});
}

SceneViewport* SceneViewPanel::BoundViewport(ViewportSlot slot) const
{
    const size_t index = static_cast<size_t>(slot);
    SceneViewport* viewport = index < m_Viewports.size() ? m_Viewports[index] : nullptr;
    SceneViewController* controller = GetSceneControllerForSlot(slot);
    if (!viewport || !controller || viewport->GetBinding().Controller != controller)
        return nullptr;
    return viewport;
}

void SceneViewPanel::BindViewports()
{
    for (size_t index = 0; index < m_Viewports.size(); ++index)
    {
        const ViewportSlot slot = static_cast<ViewportSlot>(index);
        BindViewport(slot);
        if (SceneViewport* viewport = BoundViewport(slot))
            viewport->SetDrivesCamera(slot == m_ActiveViewportSlot);
    }
}

SceneViewport* SceneViewPanel::BoundViewportFor(const SceneViewController* controller) const
{
    for (size_t i = 0; controller && i < m_Viewports.size(); ++i)
    {
        const auto slot = static_cast<ViewportSlot>(i);
        if (GetSceneControllerForSlot(slot) == controller)
            return BoundViewport(slot);
    }
    return BoundViewport(m_ActiveViewportSlot);
}

std::optional<SceneViewPanel::ViewportSlot> SceneViewPanel::FindViewportSlot(const SceneViewport& pane) const
{
    for (size_t i = 0; i < m_Viewports.size(); ++i)
    {
        if (m_Viewports[i] == &pane)
            return static_cast<ViewportSlot>(i);
    }
    return std::nullopt;
}

void SceneViewPanel::ActivateViewport(SceneViewport& pane)
{
    const std::optional<ViewportSlot> slot = FindViewportSlot(pane);
    if (!slot)
        return;
    SetHoveredViewportSlot(*slot);
    SetActiveViewportSlot(*slot);
}

void SceneViewPanel::HoverViewport(SceneViewport& pane, bool inside)
{
    const std::optional<ViewportSlot> slot = FindViewportSlot(pane);
    if (!slot)
        return;
    if (inside)
        SetHoveredViewportSlot(*slot);
    else if (m_HasHoveredViewportSlot && m_HoveredViewportSlot == *slot)
        m_HasHoveredViewportSlot = false;
}

bool SceneViewPanel::HandleViewportKey(SceneViewport& pane, UIEvent& ev, bool pressed)
{
    const std::optional<ViewportSlot> slot = FindViewportSlot(pane);
    if (!slot)
        return false;
    if (!pressed)
    {
        if (!Editor::MatchesCatalogShortcutKeyOnly("Scene View", "Pan Hold (2D)", ev.Key))
            return false;
        EndViewportSpaceToggle();
        return true;
    }
    if (Editor::MatchesCatalogShortcut("Scene View", "Pan Hold (2D)", ev.Key, ev.Mods))
    {
        BeginViewportSpaceToggle(*slot);
        return true;
    }

    SceneViewController* controller = pane.GetBinding().Controller;
    if (!controller)
        return false;
    if (HandleSceneViewCommandShortcut(controller, ev))
        return true;
    // A camera gesture holds WASD and Shift: the tool keys wait for its end.
    if (pane.GetCameraGesture().IsInteracting())
        return false;
    if (HandleTransformToolKey(*controller, ev))
        return true;
    if (ev.Mods == 0 && ev.Key == Input::kKeyCode_M)
    {
        ToggleMeasureTool();
        return true;
    }
    if (ev.Mods == 0 && ev.Key == Input::kKeyCode_P)
    {
        ToggleFpsLabel();
        return true;
    }
    return false;
}

bool SceneViewPanel::HandleTransformToolKey(SceneViewController& controller, const UIEvent& ev)
{
    using Editor::SceneTools::TransformMode;
    struct ToolKey
    {
        const char* Name;
        TransformMode Mode;
    };
    static constexpr std::array<ToolKey, 4> kToolKeys = {{
        {"Select Mode", TransformMode::Select},
        {"Translate Mode", TransformMode::Translate},
        {"Rotate Mode", TransformMode::Rotate},
        {"Scale Mode", TransformMode::Scale},
    }};
    for (const ToolKey& toolKey : kToolKeys)
    {
        if (!Editor::MatchesCatalogShortcut("Transform Tool", toolKey.Name, ev.Key, ev.Mods))
            continue;
        // A transform tool replaces the measure tool in every pane.
        SetMeasureToolEnabled(false);
        controller.SetTransformMode(toolKey.Mode);
        UpdateToolOverlayModeButtons();
        return true;
    }
    return false;
}

void SceneViewPanel::ToggleFpsLabel()
{
    m_FpsVisible = !m_FpsVisible;
    if (m_FpsLabel)
    {
        auto& style = m_FpsLabel->Style();
        if (m_FpsVisible)
        {
            style.Reset(Style::Opacity);
            style.Reset(Style::PointerEvents);
        }
        else
        {
            style.Set(Style::Opacity, 0.0f);
            style.Set(Style::PointerEvents, false);
        }
    }
    Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);
    prefs.SetBool("sceneView.fpsLabel.visible", m_FpsVisible);
    (void)prefs.Save(&err);
}

void SceneViewPanel::ExitMeasureTool(SceneViewController& keep)
{
    m_MeasureToolEnabled = false;
    for (size_t i = 0; i < m_MeasureSavedControllerState.size(); ++i)
    {
        SceneViewController* savedController = GetSceneControllerForSlot(static_cast<ViewportSlot>(i));
        if (!savedController || !m_MeasureSavedControllerState[i])
            continue;
        if (savedController != &keep)
        {
            savedController->SetTransformGizmosVisible(m_MeasureSavedTransformGizmosVisible[i]);
            savedController->SetActiveTool(static_cast<SceneViewController::ToolKind>(m_MeasureSavedToolKinds[i]));
        }
        m_MeasureSavedControllerState[i] = false;
    }
    keep.SetTransformGizmosVisible(true);
    keep.SetTransformMode(Editor::SceneTools::TransformMode::Translate);
    PushMeasureSettings();
    UpdateMeasureToolButtons();
    UpdateToolOverlayModeButtons();
}

bool SceneViewPanel::IsSplitView() const
{
    return m_QuadViewEnabled;
}

const UIElement* SceneViewPanel::GetHostLabel() const
{
    // The FPS label follows the active pane. Its opacity hides it but keeps its layout box, so the flag decides.
    return m_FpsVisible ? m_FpsLabel : nullptr;
}

SceneViewportMeasureSettings SceneViewPanel::MeasureSettings() const
{
    SceneViewportMeasureSettings settings;
    settings.Enabled = m_MeasureToolEnabled;
    settings.Units = m_MeasureUnitSystem;
    settings.TwoDMode = m_MeasureTwoDMode;
    settings.CreateEntities = m_MeasureCreateEntitiesMode;
    return settings;
}

void SceneViewPanel::PushMeasureSettings()
{
    const SceneViewportMeasureSettings settings = MeasureSettings();
    for (SceneViewport* pane : m_Viewports)
    {
        if (pane)
            pane->SetMeasureSettings(settings);
    }
}

namespace
{
constexpr const char* kMeasureButtons[] = {"MeasureToolBtn", "InlineMeasureBtn"};

// Runs the managed method a script registered for a Scene View context menu command.
void InvokeScriptMenuCommand(uint32_t command)
{
    uint64_t domain = 0;
    std::string method;
    if (!Editor::ScriptMenuRegistry::Get().TryResolveCommand(command, domain, method) || method.empty())
        return;
    try
    {
        auto& clr = EngineCore::GetInstance().GetScriptManager().GetCLRHost();
        int32_t result = 0;
        (void)clr.InvokeInDomain(domain, method.c_str(), static_cast<uint32_t>(method.size()), &result);
    }
    catch (...)
    {
    }
}
} // namespace

bool SceneViewPanel::ShowViewportContextMenu(const Mathematics::Vector2& position)
{
    // The menu holds the script hooks only; the post-process toggles live on the toolbar sun control.
    const uint32_t mask = static_cast<uint32_t>(Editor::EditorContextMenuTarget::SceneView);
    const auto scriptItems = Editor::ScriptMenuRegistry::Get().GetContextItems(mask);
    const bool hasEntries = std::any_of(scriptItems.begin(), scriptItems.end(), [](const auto& item) {
        return item.commandId != 0 && !item.path.empty();
    });
    if (!m_Window || !hasEntries)
        return false;
    if (!m_ContextMenu)
        m_ContextMenu = CreateContextMenu();
    if (!m_ContextMenu)
        return false;

    // The toolbar's icon menu shares m_ContextMenu and replaces its handler, so the handler is set on every show.
    m_ContextMenu->SetCommandHandler(&InvokeScriptMenuCommand);
    m_ContextMenu->Clear();
    ContextMenuBuilder builder;
    for (const auto& item : scriptItems)
    {
        if (item.commandId == 0 || item.path.empty())
            continue;
        builder.AddItem(item.path, item.commandId, MenuItemFlag_None, item.priority, EditorIcons::kScript);
    }
    builder.Build(m_ContextMenu.get());
    m_ContextMenu->Show(m_Window, static_cast<int>(position.x), static_cast<int>(position.y));
    return true;
}

// ─── Scene Tool Overlay (floating over viewport) ────────────────────────────

void SceneViewPanel::UpdateToolTooltips()
{
    static constexpr struct { const char* Button; const char* Text; const char* Shortcut; const char* Hint; } kTooltips[] = {
        {"SelectionToolBtn",   "Select",                 "Select Mode",        ""},
        {"SelectModeBtn",      "Select",                 "Select Mode",        " — drag to move toolbar. Right-click for options."},
        {"InlineSelectBtn",    "Select",                 "Select Mode",        " — right-click for options."},
        {"TranslateModeBtn",   "Translate",              "Translate Mode",     ""},
        {"InlineTranslateBtn", "Translate",              "Translate Mode",     ""},
        {"RotateModeBtn",      "Rotate",                 "Rotate Mode",        ""},
        {"InlineRotateBtn",    "Rotate",                 "Rotate Mode",        ""},
        {"ScaleModeBtn",       "Scale",                  "Scale Mode",         ""},
        {"InlineScaleBtn",     "Scale",                  "Scale Mode",         ""},
        {"ToolSpaceToggle",    "Toggle Transform Space", "Toggle World/Local", ""},
    };
    for (const auto& tooltip : kTooltips)
        if (UIElement* button = FindById(HashStringId(tooltip.Button)))
            button->SetTooltip(tooltip.Text + Editor::CatalogShortcutInParentheses("Transform Tool", tooltip.Shortcut) + tooltip.Hint);

    const std::string ruler = "Ruler Mode (" + Editor::FormatShortcutBinding(Input::kKeyCode_M, 0) +
                              "): drag to measure. Right-click for options.";
    for (const char* id : kMeasureButtons)
        if (UIElement* button = FindById(HashStringId(id)))
            button->SetTooltip(ruler);
}

void SceneViewPanel::WireToolOverlay()
{
    if (!GetActiveViewportElement() || !m_Controller)
        return;

    UpdateToolTooltips();
    m_ShortcutBindingsSaved = Editor::ShortcutBindingsSaved().Subscribe(
        [this](const Editor::ShortcutCatalogEntry&, const std::vector<Editor::ShortcutBinding>&) { UpdateToolTooltips(); });
    m_KeyboardLayoutChanged = Platform::KeyboardLayoutChanged().Subscribe([this] { UpdateToolTooltips(); });
    ApplySceneToolIconBackgrounds();
    PopulateRegisteredToolStripEntries();
    PrepareToolOverlayReveal();

    m_Controller->SetOnActiveToolChangedCallback([this](SceneViewController::ToolKind) {
        UpdateToolOverlayModeButtons();
    });

    // Wire selection tool button (Q)
    if (auto* btn = dynamic_cast<Button*>(FindById("SelectionToolBtn"_sid)))
    {
        btn->SetTooltipPlacement(UIElement::TooltipPlacement::Right);
        btn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) {
            if (m_Controller)
            {
                if (m_MeasureToolEnabled)
                    SetMeasureToolEnabled(false);
                m_Controller->SetActiveTool(SceneViewController::ToolKind::Selection);
                UpdateToolOverlayModeButtons();
            }
        });
    }

    using Mode = Editor::SceneTools::TransformMode;

    // Wire mode buttons (translate / rotate / scale)
    static const struct { const char* id; Mode mode; } kModeButtons[] = {
        {"SelectModeBtn",    Mode::Select},
        {"TranslateModeBtn", Mode::Translate},
        {"RotateModeBtn",    Mode::Rotate},
        {"ScaleModeBtn",     Mode::Scale},
    };

    for (const auto& entry : kModeButtons)
    {
        if (auto* btn = dynamic_cast<Button*>(FindById(HashStringId(entry.id))))
        {
            btn->SetTooltipPlacement(UIElement::TooltipPlacement::Right);
            btn->RegisterEventHandler(kEventButtonClick, [this, mode = entry.mode](UIEvent&) {
                // Swallow the click that would otherwise fire at the end of a
                // drag-to-reposition gesture on the Select button.
                if (m_ToolOverlayDrag.active)
                    return;
                if (m_Controller)
                {
                    if (m_MeasureToolEnabled)
                        SetMeasureToolEnabled(false);
                    m_Controller->SetTransformMode(mode);
                    UpdateToolOverlayModeButtons();
                }
            });
        }
    }

    // Right-click on the Select (arrow) button opens a marquee options menu
    // (shape, outline color, outline thickness) — overlay and docked mirror alike.
    static const char* kSelectButtons[] = {
        "SelectModeBtn",
        "InlineSelectBtn"
    };
    for (const char* id : kSelectButtons)
    {
        if (auto* btn = dynamic_cast<Button*>(FindById(HashStringId(id))))
        {
            auto menu = ContextMenuManipulator::Create(BuildSelectToolMenuItems());
            menu->SetAnchor(ToolButtonMenuAnchor);
            btn->AddManipulator(std::move(menu));
        }
    }

    // Drag-to-reposition the floating tool overlay by pressing and dragging the
    // Select (arrow) button past a small pixel threshold.
    if (auto* selectBtn = dynamic_cast<Button*>(FindById("SelectModeBtn"_sid)))
    {
        UIElement* overlay = FindById("SceneToolOverlay"_sid);
        if (overlay)
        {
            // Apply user preference for borderless overlay (Editor preferences).
            {
                const bool borderless = Editor::SceneViewSettings::Get().GetToolOverlayBorderless();
                if (borderless && !overlay->HasClass("borderless"))
                    overlay->AddClass("borderless");
                else if (!borderless && overlay->HasClass("borderless"))
                    overlay->RemoveClass("borderless");
            }

            // Restore persisted overlay position/orientation from editor
            // preferences (global across projects).
            {
                Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
                std::string err;
                (void)prefs.Load(&err);

                double savedX = 0.0;
                double savedY = 0.0;
                bool   savedHorizontal = false;
                const bool hasX = prefs.TryGetDouble("sceneView.toolOverlay.x", savedX);
                const bool hasY = prefs.TryGetDouble("sceneView.toolOverlay.y", savedY);
                (void)prefs.TryGetBool("sceneView.toolOverlay.horizontal", savedHorizontal);

                if (savedHorizontal && !overlay->HasClass("horizontal"))
                    overlay->AddClass("horizontal");
                else if (!savedHorizontal && overlay->HasClass("horizontal"))
                    overlay->RemoveClass("horizontal");

                if (hasX && hasY)
                {
                    overlay->Style()
                        .Set(Style::Position,     PositionType::Absolute)
                        .Set(Style::PositionLeft, StyleLength::Px(static_cast<float>(savedX)))
                        .Set(Style::PositionTop,  StyleLength::Px(static_cast<float>(savedY)));
                }
            }

            selectBtn->RegisterEventHandler(kEventMouseDown, [this, overlay](UIEvent& e) {
                if (e.Button != 0) return;
                m_ToolOverlayDrag.pressed       = true;
                m_ToolOverlayDrag.active        = false;
                m_ToolOverlayDrag.startMouseX   = e.X;
                m_ToolOverlayDrag.startMouseY   = e.Y;
                m_ToolOverlayDrag.startOverlayX = overlay->GetLayoutX();
                m_ToolOverlayDrag.startOverlayY = overlay->GetLayoutY();
                // Button::OnEvent already Capture(this)+Stop() for LMB — no extra handling needed.
            });

            selectBtn->RegisterEventHandler(kEventMouseMove, [this, overlay](UIEvent& e) {
                if (!m_ToolOverlayDrag.pressed) return;

                const float dx = e.X - m_ToolOverlayDrag.startMouseX;
                const float dy = e.Y - m_ToolOverlayDrag.startMouseY;

                if (!m_ToolOverlayDrag.active)
                {
                    constexpr float kDragThresholdPx = 5.0f;
                    if ((dx * dx + dy * dy) < (kDragThresholdPx * kDragThresholdPx))
                        return;
                    m_ToolOverlayDrag.active = true;
                }

                // Convert absolute drag delta into viewport-local absolute
                // position (the overlay lives inside the current overlay viewport).
                float newX = m_ToolOverlayDrag.startOverlayX + dx;
                float newY = m_ToolOverlayDrag.startOverlayY + dy;
                if (UIElement* overlayViewport = overlay ? overlay->GetParent() : nullptr)
                {
                    newX -= overlayViewport->GetLayoutX();
                    newY -= overlayViewport->GetLayoutY();

                    // Toggle horizontal orientation based on the cursor's Y in
                    // viewport-local space. Use a hysteresis band so the flip
                    // doesn't oscillate when the orientation change resizes the
                    // overlay across the threshold:
                    //   • enter horizontal once the cursor is below 80% of vh
                    //   • leave horizontal only after it rises above 75% of vh
                    // Driven by the cursor (not the overlay center) so it is
                    // independent of the post-flip overlay dimensions.
                    const float vh = overlayViewport->GetLayoutHeight();
                    if (vh > 0.0f)
                    {
                        const float cursorYLocal = e.Y - overlayViewport->GetLayoutY();
                        const bool isHorizontal  = overlay->HasClass("horizontal");
                        const float enterY = vh * 0.80f;
                        const float exitY  = vh * 0.75f;
                        bool wantHorizontal = isHorizontal;
                        if (!isHorizontal && cursorYLocal > enterY)
                            wantHorizontal = true;
                        else if (isHorizontal && cursorYLocal < exitY)
                            wantHorizontal = false;

                        if (wantHorizontal != isHorizontal)
                        {
                            if (wantHorizontal)
                                overlay->AddClass("horizontal");
                            else
                                overlay->RemoveClass("horizontal");
                        }
                    }

                    // Clamp so the overlay stays inside the viewport. Re-read
                    // dimensions after the orientation toggle.
                    const float vw   = overlayViewport->GetLayoutWidth();
                    const float ovw2 = overlay->GetLayoutWidth();
                    const float ovh2 = overlay->GetLayoutHeight();
                    const float maxX = std::max(0.0f, vw - ovw2);
                    const float maxY = std::max(0.0f, vh - ovh2);
                    newX = std::clamp(newX, 0.0f, maxX);
                    newY = std::clamp(newY, 0.0f, maxY);
                }

                overlay->Style()
                    .Set(Style::Position,     PositionType::Absolute)
                    .Set(Style::PositionLeft, StyleLength::Px(newX))
                    .Set(Style::PositionTop,  StyleLength::Px(newY));
                /* RequestRelayout forces the heavy pass in the same frame so absolute Left/Top
                   overrides apply visually while dragging, even if UIManager would otherwise
                   defer the solve for a pointer-only frame. */
                overlay->RequestRelayout();
                e.Stop();
            });

            selectBtn->RegisterEventHandler(kEventMouseUp, [this, overlay](UIEvent& e) {
                if (e.Button != 0) return;
                const bool wasDragActive = m_ToolOverlayDrag.active;

                // Reset after Button::OnEvent has already decided whether to
                // fire its click callback; the click lambda gates on .active.
                m_ToolOverlayDrag.pressed = false;
                m_ToolOverlayDrag.active  = false;

                if (!wasDragActive || !overlay)
                    return;
                UIElement* overlayViewport = overlay->GetParent();
                if (!overlayViewport)
                    return;

                // Persist final position and orientation to editor preferences
                // (global, not per project).
                const float localX = overlay->GetLayoutX() - overlayViewport->GetLayoutX();
                const float localY = overlay->GetLayoutY() - overlayViewport->GetLayoutY();

                Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
                std::string err;
                (void)prefs.Load(&err);
                prefs.SetDouble("sceneView.toolOverlay.x", static_cast<double>(localX));
                prefs.SetDouble("sceneView.toolOverlay.y", static_cast<double>(localY));
                prefs.SetBool("sceneView.toolOverlay.horizontal", overlay->HasClass("horizontal"));
                (void)prefs.Save(&err);
            });
        }
    }

    // Wire inline toolbar mode buttons (mirrors of overlay buttons)
    static const struct { const char* id; Mode mode; } kInlineButtons[] = {
        {"InlineSelectBtn",    Mode::Select},
        {"InlineTranslateBtn", Mode::Translate},
        {"InlineRotateBtn",    Mode::Rotate},
        {"InlineScaleBtn",     Mode::Scale},
    };

    for (const auto& entry : kInlineButtons)
    {
        if (auto* btn = dynamic_cast<Button*>(FindById(HashStringId(entry.id))))
        {
            btn->RegisterEventHandler(kEventButtonClick, [this, mode = entry.mode](UIEvent&) {
                if (m_Controller)
                {
                    if (m_MeasureToolEnabled)
                        SetMeasureToolEnabled(false);
                    m_Controller->SetTransformMode(mode);
                    UpdateToolOverlayModeButtons();
                }
            });
        }
    }

    for (const char* id : kMeasureButtons)
    {
        if (auto* btn = dynamic_cast<Button*>(FindById(HashStringId(id))))
        {
            if (std::string_view(id) == "MeasureToolBtn")
                btn->SetTooltipPlacement(UIElement::TooltipPlacement::Right);
            btn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) {
                ToggleMeasureTool();
            });
            auto menu = ContextMenuManipulator::Create(BuildMeasureMenuItems());
            menu->SetAnchor(ToolButtonMenuAnchor);
            btn->AddManipulator(std::move(menu));
        }
    }

    // Ensure the scene view always starts with a real transform mode active so
    // the overlay reflects an actually-active tool/mode from frame 1. Default
    // is the Translate mode of the Transform tool.
    if (m_Controller->GetActiveToolKind() != SceneViewController::ToolKind::Transform)
        m_Controller->SetActiveTool(SceneViewController::ToolKind::Transform);
    m_Controller->SetTransformMode(Mode::Translate);

    UpdateToolOverlayModeButtons();
    UpdateMeasureToolButtons();

    // Wire space toggle button (in horizontal toolbar)
    if (auto* btn = dynamic_cast<Button*>(FindById("ToolSpaceToggle"_sid)))
    {
        UpdateToolOverlaySpaceButton();
        btn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) {
            if (m_Controller)
            {
                m_Controller->ToggleTransformSpace();
                UpdateToolOverlaySpaceButton();
            }
        });
    }

    // Wire the four-view layout toggle. Space also toggles the four-view layout.
    if (auto* btn = dynamic_cast<Button*>(FindById("QuadViewToggle"_sid)))
    {
        btn->SetTooltip("Toggle Four View Layout (Space). Right-click for options.");
        UpdateQuadViewButtonState();
        btn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) {
            ToggleQuadView();
        });
        btn->AddManipulator(
            ContextMenuManipulator::Create([this] { return BuildQuadViewMenuItems(); }));
    }

    // Subscribe to keyboard-driven changes so the overlay stays in sync.
    if (auto* tool = m_Controller->GetTransformTool())
    {
        tool->SetOnModeChangedCallback([this](Mode) {
            UpdateToolOverlayModeButtons();
        });
        tool->SetOnAxisSpaceChangedCallback(
            [this](Editor::SceneTools::TransformAxisSpace) {
                UpdateToolOverlaySpaceButton();
            });
    }

    // Apply persisted toolbar icon visibility and wire right-click menu for toggling.
    ApplyToolbarIconVisibility();
    if (m_Toolbar)
    {
        m_Toolbar->RegisterEventHandler(kEventMouseUp, [this](UIEvent& e) {
            if (e.Button != Input::kMouseButton_Right)
                return;
            // Only the toolbar background itself opens the icon-visibility menu.
            // Right-clicks that started on a child element (a Button) must either
            // be consumed by that button's own right-click handler or ignored
            // entirely — they should not fall through to this menu.
            if (e.Target != m_Toolbar)
                return;
            ShowToolbarIconContextMenu(e.X, e.Y);
            e.Stop();
        });
    }
}

void SceneViewPanel::ApplySceneToolIconBackgrounds()
{
    static constexpr struct
    {
        const char* id;
        std::string_view path;
    } kButtons[] = {
        {"SelectModeBtn",     "Icons/arrowmouse.svg"},
        {"InlineSelectBtn",   "Icons/arrowmouse.svg"},
        {"TranslateModeBtn",  "Icons/GiszmoTranslate.svg"},
        {"InlineTranslateBtn", "Icons/GiszmoTranslate.svg"},
        {"RotateModeBtn",     "Icons/GizmoRotate.svg"},
        {"InlineRotateBtn",   "Icons/GizmoRotate.svg"},
        {"ScaleModeBtn",      "Icons/Giszmo_scale.svg"},
        {"InlineScaleBtn",    "Icons/Giszmo_scale.svg"},
        {"MeasureToolBtn",    "Icons/Ruler.svg"},
        {"InlineMeasureBtn",  "Icons/Ruler.svg"},
    };

    for (const auto& entry : kButtons)
    {
        if (UIElement* button = FindById(HashStringId(entry.id)))
            SetEditorBackgroundPath(*button, entry.path);
    }
}

void SceneViewPanel::PrepareToolOverlayReveal()
{
    UIElement* overlay = FindById("SceneToolOverlay"_sid);
    UIManager* ui = GetOwnerManager();
    if (!overlay || !ui)
        return;

    const uint32_t generation = ++m_ToolOverlayRevealGeneration;

    // Keep the floating shell and its image-backed buttons hidden together
    // until the tool icons are ready. Otherwise startup can show an empty
    // overlay for a frame while image loads complete.
    overlay->AddClass("hidden");

    auto* toggle = FindById("ToolOverlayToggle"_sid);
    const bool overlayEnabled = !toggle || toggle->HasClass("icon-active");
    if (!overlayEnabled)
        return;

    struct RevealGate
    {
        size_t remaining = 0;
        bool revealed = false;
    };

    std::vector<std::string_view> iconPaths(kSceneToolOverlayIconPaths.begin(), kSceneToolOverlayIconPaths.end());
    for (const Editor::SceneViewToolStripEntry& entry : Editor::SceneViewToolStripRegistry::Get().Entries())
        iconPaths.push_back(EditorIconAssetPath(entry.Icon));

    auto gate = std::make_shared<RevealGate>();
    gate->remaining = iconPaths.size();

    auto completeOne = [this, gate, generation]() {
        if (gate->revealed || gate->remaining == 0)
            return;
        --gate->remaining;
        if (gate->remaining != 0)
            return;

        gate->revealed = true;
        PostSafeAction([this, generation]() {
            RevealToolOverlayIfEnabled(generation);
        });
    };

    for (std::string_view path : iconPaths)
    {
        const GUID guid = ui->BackgroundImages().ResolvePath(
            std::string(path), std::string(GameEngine::kAssetSourceAliasEditor));
        if (guid.IsNull())
        {
            completeOne();
            continue;
        }

        ui->BackgroundImages().Request(
            guid,
            [completeOne](Rendering::TextureHandle, uint32_t, uint32_t) mutable {
                completeOne();
            });
    }

    // Safety fallback: some texture paths can already be in a state where no
    // readiness callback is delivered to this gate. Give the UI a couple of
    // deferred turns for the warm-up above, then reveal anyway so the overlay
    // never gets stuck hidden.
    PostSafeAction([this, generation]() {
        PostSafeAction([this, generation]() {
            RevealToolOverlayIfEnabled(generation);
        });
    });
}

void SceneViewPanel::RevealToolOverlayIfEnabled(uint32_t generation)
{
    if (generation != m_ToolOverlayRevealGeneration)
        return;

    UIElement* overlay = FindById("SceneToolOverlay"_sid);
    if (!overlay)
        return;

    auto* toggle = FindById("ToolOverlayToggle"_sid);
    const bool overlayEnabled = !toggle || toggle->HasClass("icon-active");
    if (overlayEnabled)
        overlay->RemoveClass("hidden");
}

void SceneViewPanel::ApplyToolbarIconVisibility()
{
    if (!m_Toolbar)
        return;
    auto prefs = Editor::OpenEditorPreferences();
    std::string err;
    prefs.Load(&err);
    for (const auto& entry : kSceneToolbarIconToggles)
    {
        UIElement* el = m_Toolbar->FindById(HashStringId(entry.id));
        if (!el)
            continue;
        bool visible = true;
        prefs.TryGetBool(entry.prefKey, visible);
        if (visible)
            el->RemoveClass("hidden");
        else
            el->AddClass("hidden");
    }
}

void SceneViewPanel::ShowToolbarIconContextMenu(float windowX, float windowY)
{
    if (!m_Window || !m_Toolbar)
        return;

    if (!m_ContextMenu)
    {
        m_ContextMenu = CreateContextMenu();
        if (!m_ContextMenu)
            return;
    }

    m_ContextMenu->SetCommandHandler([this](uint32_t cmd) {
        if (cmd == kCmdSceneToolbarFpsToggle)
        {
            ToggleFpsLabel();
            return;
        }

        const uint32_t index = cmd - kCmdSceneToolbarToggleBase;
        constexpr uint32_t kCount = static_cast<uint32_t>(std::size(kSceneToolbarIconToggles));
        if (index >= kCount)
            return;
        const auto& entry = kSceneToolbarIconToggles[index];

        auto prefs = Editor::OpenEditorPreferences();
        std::string err;
        prefs.Load(&err);
        bool visible = true;
        prefs.TryGetBool(entry.prefKey, visible);
        visible = !visible;
        prefs.SetBool(entry.prefKey, visible);
        prefs.Save(&err);

        if (UIElement* el = m_Toolbar ? m_Toolbar->FindById(HashStringId(entry.id)) : nullptr)
        {
            if (visible)
                el->RemoveClass("hidden");
            else
                el->AddClass("hidden");
        }
    });

    m_ContextMenu->Clear();

    auto prefs = Editor::OpenEditorPreferences();
    std::string err;
    prefs.Load(&err);

    // Add items directly at the root so labels containing '/' (e.g. "2D / 3D")
    // aren't split into submenus by ContextMenuBuilder's path parser.
    uint32_t index = 0;
    for (const auto& entry : kSceneToolbarIconToggles)
    {
        bool visible = true;
        prefs.TryGetBool(entry.prefKey, visible);
        const uint32_t flags = visible ? MenuItemFlag_Checked : MenuItemFlag_None;
        m_ContextMenu->AddItem(0, entry.label, kCmdSceneToolbarToggleBase + index, flags);
        m_ContextMenu->SetItemIcon(kCmdSceneToolbarToggleBase + index, EditorIcons::kEye);
        ++index;
    }

    // FPS overlay — panel-local state, not a persisted toolbar-icon preference,
    // so it lives below the toolbar toggles with a visual separator.
    m_ContextMenu->AddSeparator(0);
    const uint32_t fpsFlags = m_FpsVisible ? MenuItemFlag_Checked : MenuItemFlag_None;
    m_ContextMenu->AddItem(0, "FPS Overlay", kCmdSceneToolbarFpsToggle, fpsFlags);
    m_ContextMenu->SetItemIcon(kCmdSceneToolbarFpsToggle, EditorIcons::kStats);

    m_ContextMenu->Show(m_Window, static_cast<int>(windowX), static_cast<int>(windowY));
}

void SceneViewPanel::ShowFpsContextMenu(float windowX, float windowY)
{
    if (!m_Window)
        return;

    if (!m_ContextMenu)
    {
        m_ContextMenu = CreateContextMenu();
        if (!m_ContextMenu)
            return;
    }

    auto* renderServices = Editor::ResolveSceneViewRenderServices(m_Controller, m_Context);
    auto* device = renderServices ? renderServices->GetDevice() : nullptr;
    if (!device)
        return;

    m_ContextMenu->SetCommandHandler([this](uint32_t cmd) {
        if (cmd != kCmdSceneFpsToggleVsync)
            return;

        auto* rs = Editor::ResolveSceneViewRenderServices(m_Controller, m_Context);
        auto* dev = rs ? rs->GetDevice() : nullptr;
        if (!dev)
            return;

        const bool enabled = !dev->IsVsyncEnabled();
        dev->SetVsync(enabled);

        Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
        std::string err;
        (void)prefs.Load(&err);
        prefs.SetBool("performance.vsync", enabled);
        (void)prefs.Save(&err);
    });

    m_ContextMenu->Clear();
    m_ContextMenu->AddItem(0,
                           "VSync",
                           kCmdSceneFpsToggleVsync,
                           device->IsVsyncEnabled() ? MenuItemFlag_Checked : MenuItemFlag_None);
    m_ContextMenu->SetItemIcon(kCmdSceneFpsToggleVsync, EditorIcons::kAlarm);
    m_ContextMenu->Show(m_Window, static_cast<int>(windowX), static_cast<int>(windowY));
}

void SceneViewPanel::ShowCameraSettingsPopup(float windowX, float windowY)
{
    if (!m_CameraSettingsPopup)
    {
        auto popup = std::make_unique<SceneCameraSettingsPopup>();
        m_CameraSettingsPopup = popup.get();
        AddChild(std::move(popup));
    }
    if (m_CameraSettingsPopup->IsVisible())
    {
        m_CameraSettingsPopup->Hide();
        return;
    }
    // The anchor arrives in window coordinates; the popup positions its panel
    // in this panel's local space (layout rects are window-absolute). Dismissal
    // is window-wide regardless — UIManager's dismissable-popup registry owns
    // it, so nothing here needs the window rect.
    const float localX = windowX - GetLayoutX();
    const float localY = windowY - GetLayoutY();
    m_CameraSettingsPopup->ShowAt(localX, localY, GetLayoutWidth(), GetLayoutHeight());
}

void SceneViewPanel::RefreshCameraSettingsPopupLayout()
{
    if (!m_CameraSettingsPopup || !m_CameraSettingsPopup->IsVisible() || !m_Toolbar)
        return;

    UIElement* anchor = m_Toolbar->FindById("CameraSettingsBtn"_sid);
    if (!anchor)
        return;

    const float localX = anchor->GetLayoutX() + anchor->GetLayoutWidth() * 0.5f - GetLayoutX();
    const float localY = anchor->GetLayoutY() + anchor->GetLayoutHeight() - GetLayoutY();
    m_CameraSettingsPopup->UpdatePlacement(localX, localY,
                                           GetLayoutWidth(), GetLayoutHeight());
}

void SceneViewPanel::SyncCameraSettingsPopupFromSettings()
{
    if (m_CameraSettingsPopup && m_CameraSettingsPopup->IsVisible())
        m_CameraSettingsPopup->SyncFromSettings();
}

void SceneViewPanel::PopulateRegisteredToolStripEntries()
{
    Editor::RegisteredToolStripActions actions;
    actions.ToggleTool = [this](const std::string& id) { ToggleRegisteredTool(id); };
    actions.SetIcon = &SetEditorIcon;
    actions.ColorPicker = [this]() { return m_OpenColorPickerWindow; };
    actions.MenuAnchor = &ToolButtonMenuAnchor;
    const Editor::SceneViewToolStripRegistry& registry = Editor::SceneViewToolStripRegistry::Get();
    if (UIElement* overlay = FindById("SceneToolOverlay"_sid))
        m_FloatingToolStrip.Populate(*overlay, Editor::ToolStripPlacement::Floating, registry, actions);
    if (UIElement* inlineButtons = FindById("InlineToolButtons"_sid))
        m_InlineToolStrip.Populate(*inlineButtons, Editor::ToolStripPlacement::Inline, registry, actions);
    UpdateRegisteredToolStripEntries();
}

void SceneViewPanel::ToggleRegisteredTool(const std::string& id)
{
    if (!m_Controller || !Editor::RegisteredToolRefusal(Editor::SceneViewToolStripRegistry::Get(), id, &m_Controller->GetWorld()).empty())
        return;
    if (m_MeasureToolEnabled)
        SetMeasureToolEnabled(false);
    if (m_Controller->GetActiveRegisteredToolId() == id)
        m_Controller->SetActiveTool(SceneViewController::ToolKind::Transform);
    else
        m_Controller->SetActiveRegisteredTool(id);
    UpdateToolOverlayModeButtons();
}

void SceneViewPanel::UpdateRegisteredToolStripEntries()
{
    if (!m_Controller)
        return;
    const std::string_view activeId = m_MeasureToolEnabled ? std::string_view() : m_Controller->GetActiveRegisteredToolId();
    m_FloatingToolStrip.SetActiveEntry(activeId);
    m_InlineToolStrip.SetActiveEntry(activeId);
    RefreshRegisteredToolStrips();
}

void SceneViewPanel::RefreshRegisteredToolStrips()
{
    if (!m_Controller)
        return;
    // An entry that stops being available (the last terrain deleted) takes its tool with it;
    // the tool change refreshes the strips again.
    if (const std::string_view activeId = m_Controller->GetActiveRegisteredToolId(); !activeId.empty())
    {
        const Editor::SceneViewToolStripEntry* active = Editor::SceneViewToolStripRegistry::Get().Find(activeId);
        if (active && active->IsAvailable && !active->IsAvailable(&m_Controller->GetWorld()))
        {
            m_Controller->SetActiveTool(SceneViewController::ToolKind::Transform);
            return;
        }
    }
    // Each strip refreshes only while it shows.
    m_FloatingToolStrip.Refresh(&m_Controller->GetWorld());
    m_InlineToolStrip.Refresh(&m_Controller->GetWorld());
}

void SceneViewPanel::UpdateToolOverlayModeButtons()
{
    if (!GetActiveViewportElement() || !m_Controller)
        return;

    UpdateRegisteredToolStripEntries();

    const bool allowSceneTools = !m_MeasureToolEnabled;
    const bool isSelectionTool =
        allowSceneTools && m_Controller->GetActiveToolKind() == SceneViewController::ToolKind::Selection;

    // Selection tool button
    if (auto* btn = dynamic_cast<Button*>(FindById("SelectionToolBtn"_sid)))
    {
        if (isSelectionTool)
            btn->AddClass("icon-active");
        else
            btn->RemoveClass("icon-active");
    }

    // Transform mode buttons — active only when the transform tool is active
    using Mode = Editor::SceneTools::TransformMode;
    const Mode current = m_Controller->GetTransformMode();
    const bool isTransformTool =
        allowSceneTools && m_Controller->GetActiveToolKind() == SceneViewController::ToolKind::Transform;

    static const struct { const char* id; Mode mode; } kButtons[] = {
        {"SelectModeBtn",    Mode::Select},
        {"TranslateModeBtn", Mode::Translate},
        {"RotateModeBtn",    Mode::Rotate},
        {"ScaleModeBtn",     Mode::Scale},
    };

    for (const auto& entry : kButtons)
    {
        if (auto* btn = dynamic_cast<Button*>(FindById(HashStringId(entry.id))))
        {
            if (isTransformTool && entry.mode == current)
                btn->AddClass("icon-active");
            else
                btn->RemoveClass("icon-active");
        }
    }

    // Sync inline toolbar buttons
    static const struct { const char* id; Mode mode; } kInlineButtons[] = {
        {"InlineSelectBtn",    Mode::Select},
        {"InlineTranslateBtn", Mode::Translate},
        {"InlineRotateBtn",    Mode::Rotate},
        {"InlineScaleBtn",     Mode::Scale},
    };

    for (const auto& entry : kInlineButtons)
    {
        if (auto* btn = dynamic_cast<Button*>(FindById(HashStringId(entry.id))))
        {
            if (isTransformTool && entry.mode == current)
                btn->AddClass("icon-active");
            else
                btn->RemoveClass("icon-active");
        }
    }

    UpdateMeasureToolButtons();
}

void SceneViewPanel::UpdateToolOverlaySpaceButton()
{
    if (!m_Controller)
        return;

    if (auto* btn = dynamic_cast<Button*>(FindById("ToolSpaceToggle"_sid)))
    {
        if (m_Controller->IsTransformSpaceLocal())
            btn->AddClass("icon-active");
        else
            btn->RemoveClass("icon-active");
    }
}


void SceneViewPanel::UpdatePerformanceOverlay(double deltaSeconds, const PerfBreakdown& perf)
{
    // Performance overlay removed - method kept for API compatibility
    (void)deltaSeconds;
    (void)perf;
}

void SceneViewPanel::UpdateFPS(float deltaTime)
{
    // The camera popover shows this view's own exposure readings.
    if (m_CameraSettingsPopup && m_CameraSettingsPopup->IsVisible() && m_Controller)
        m_CameraSettingsPopup->RefreshReading(m_Controller->GetMeteredExposureEv(), m_Controller->GetLightsReadingEv());

    // The registered entries' availability and badges follow state outside the strips.
    RefreshRegisteredToolStrips();

    // A layout reload recreates the viewport; its overlay layer goes with it.
    if (UIElement* viewport = GetViewportForOverlay(); viewport && viewport != m_PublishedOverlayViewport.Get())
        PublishOverlayLayer(*viewport);

    // Update camera bookmarks widget (poll readback requests, etc.)
    // UXML hot reload can destroy and recreate the widget. Hold it weakly, find it
    // again by id once it is destroyed, and rebind when the instance changes.
    if (m_Controller)
    {
        auto* bookmarks = m_HeldCameraBookmarks.Get();
        if (!bookmarks)
        {
            bookmarks = dynamic_cast<CameraBookmarksWidget*>(FindById("CameraBookmarks"_sid));
            m_HeldCameraBookmarks = UIElement::MakeWeakRef(bookmarks);
        }
        if (bookmarks)
        {
            const uint64_t inst = bookmarks->GetInstanceId();
            if (inst != m_CameraBookmarksBoundInstanceId)
            {
                bookmarks->SetSceneController(m_Controller);
                bookmarks->SetPanel(this);
                m_Controller->SetBookmarksWidget(bookmarks);
                m_CameraBookmarksBoundInstanceId = inst;
            }
            bookmarks->Update();
        }
        else
        {
            if (m_CameraBookmarksBoundInstanceId != 0)
            {
                m_Controller->SetBookmarksWidget(nullptr);
                m_CameraBookmarksBoundInstanceId = 0;
            }
        }

        // Each visible pane has its own orientation gizmo driven by that pane's camera.
        if (ViewportOverlaysNeedSync())
            SyncViewportOverlays();

        for (SceneViewport* pane : m_Viewports)
        {
            if (!pane)
                continue;
            pane->FinishMeasureDragIfReleased();
            if (!pane->HasClass("hidden"))
                pane->TickOverlays();
        }

        // The tool overlay takes the "rulers-visible" class while the active pane
        // shows its 2D rulers, so CSS moves it inward off the ruler ticks.
        if (UIElement* overlay = HeldSharedViewportOverlay("SceneToolOverlay"_sid))
        {
            const bool rulersOn = m_Controller && m_Controller->Is2DMode() &&
                                  Editor::SceneViewSettings::Get().GetShowRulers();
            const bool has = overlay->HasClass("rulers-visible");
            if (rulersOn && !has)
                overlay->AddClass("rulers-visible");
            else if (!rulersOn && has)
                overlay->RemoveClass("rulers-visible");
        }

        // Honor the SceneView "Borderless Tool Overlay" preference. Polled
        // here so toggling the setting takes effect live across all open
        // scene views without bespoke broadcast plumbing.
        if (m_Viewport)
        {
            if (UIElement* overlay = HeldSharedViewportOverlay("SceneToolOverlay"_sid))
            {
                const bool borderless = Editor::SceneViewSettings::Get().GetToolOverlayBorderless();
                if (borderless && !overlay->HasClass("borderless"))
                    overlay->AddClass("borderless");
                else if (!borderless && overlay->HasClass("borderless"))
                    overlay->RemoveClass("borderless");
            }
        }

        // When the FPS label is at its default placement (bottom-left),
        // auto-shift it horizontally to clear the rotation gizmo if they
        // overlap. Only runs for the default position so we never fight a
        // user drag.
        const SceneViewport* activePane = m_Viewports[static_cast<size_t>(m_ActiveViewportSlot)];
        const UIElement* activeGizmo = activePane ? activePane->GetRotationGizmo() : nullptr;
        if (m_FpsLabel && m_FpsUsingDefaultPosition && m_FpsVisible && activeGizmo)
        {
            UIElement* fpsViewport = m_FpsLabel->GetParent();
            const float fw = m_FpsLabel->GetLayoutWidth();
            const float fh = m_FpsLabel->GetLayoutHeight();
            const float gx = activeGizmo->GetLayoutX();
            const float gy = activeGizmo->GetLayoutY();
            const float gw = activeGizmo->GetLayoutWidth();
            const float gh = activeGizmo->GetLayoutHeight();
            const float vx = fpsViewport ? fpsViewport->GetLayoutX() : 0.0f;
            const float vy = fpsViewport ? fpsViewport->GetLayoutY() : 0.0f;
            const float vh = fpsViewport ? fpsViewport->GetLayoutHeight() : 0.0f;

            if (fw > 0.0f && fh > 0.0f && gw > 0.0f && gh > 0.0f && vh > 0.0f)
            {
                // Shift the default left-inset inward when the 2D ruler
                // occupies the left band, so the FPS label clears the ticks.
                const bool rulersOn =
                    m_Controller && m_Controller->Is2DMode() &&
                    Editor::SceneViewSettings::Get().GetShowRulers();
                const float defaultLeftInset = rulersOn ? 32.0f : 14.0f;

                // Test overlap at the *default* position to avoid oscillation
                // (push right → no overlap → reset → overlap).
                const float defaultFx = vx + defaultLeftInset;
                const float defaultFy = vy + vh - 14.0f - fh;
                const bool overlapAtDefault = !(defaultFx + fw <= gx || gx + gw <= defaultFx
                                              || defaultFy + fh <= gy || gy + gh <= defaultFy);
                auto& ov = m_FpsLabel->Style();
                if (overlapAtDefault)
                {
                    const float gizmoRightLocal = (gx + gw) - vx;
                    const float newLeft = gizmoRightLocal + 10.0f;
                    ov.Set(Style::PositionLeft, StyleLength::Px(newLeft));
                }
                else
                {
                    ov.Set(Style::PositionLeft, StyleLength::Px(defaultLeftInset));
                }
            }
        }
    }

    for (SceneViewport* pane : m_Viewports)
    {
        if (pane)
            pane->UpdateHoverPill();
    }

    // Robustness: re-acquire on demand if the tree was reconciled.
    if (!m_FpsLabel || m_FpsLabel->GetOwnerManager() == nullptr)
    {
        m_FpsLabel = dynamic_cast<Label*>(FindById("SceneViewFpsLabel"_sid));
    }
    if (!m_FpsLabel || !m_FpsVisible)
        return;
    if (deltaTime <= 0.0f)
        return;

    // Live per-frame refresh. The label is fixed-size, so SetText infers a
    // content-only change: the Update side idle-gates the frame while the
    // render-side drain re-emits the label's slots and range-uploads a few
    // hundred bytes — a per-frame text change costs ~idle. (The sliding-
    // window FPS below is already smoothed, so the value reads fine live.)

    // Read the spike-resistant sliding-window FPS from Application (a single
    // canonical source so this overlay agrees with the MonitorsPanel
    // Time/FPS metric and any get_render_stats consumer). Fall back to
    // 1/dt only if Application isn't constructed (unit tests, smoke harness).
    if (auto* app = Application::Get())
    {
        m_CurrentFPS = app->GetFps();
    }
    else if (m_CurrentFPS <= 0.0f && deltaTime > 1e-6f)
    {
        m_CurrentFPS = 1.0f / deltaTime;
    }

    // A rate between 59.5 and 60.5 reads "60.0". The fixed-size, centered container keeps the layout stable,
    // so the text has no padding.
    constexpr float kSixtyHzLow = 59.5f;
    constexpr float kSixtyHzHigh = 60.5f;
    constexpr float kSixtyHz = 60.0f;
    const bool nearSixty = m_CurrentFPS >= kSixtyHzLow && m_CurrentFPS <= kSixtyHzHigh;
    m_FpsLabel->SetText("FPS: " + FormatFixedPlaces(nearSixty ? kSixtyHz : m_CurrentFPS, 1));
}

void SceneViewPanel::SetAssetPreview(const std::filesystem::path& path, bool enabled)
{
    m_AssetPreviewEnabled = enabled;
    m_AssetPreviewPath = path;
    UpdateAssetPreviewVisual();
}

void SceneViewPanel::EnsureAssetPreviewElements()
{
    if (!GetActiveViewportElement())
        return;

    if (!m_AssetPreviewOverlay || m_AssetPreviewOverlay->GetOwnerManager() == nullptr)
    {
        m_AssetPreviewOverlay = FindById("SceneAssetPreview"_sid);
    }

    if (!m_AssetPreviewImage || m_AssetPreviewImage->GetOwnerManager() == nullptr)
    {
        if (auto* img = FindById("SceneAssetPreviewImage"_sid))
        {
            m_AssetPreviewImage = img;
        }
    }
}

void SceneViewPanel::UpdateAssetPreviewVisual()
{
    EnsureAssetPreviewElements();
    if (!m_AssetPreviewOverlay)
        return;

    const bool shouldShow = m_AssetPreviewEnabled && !m_AssetPreviewPath.empty();
    {
        m_AssetPreviewOverlay->Style().Set(Style::Display, shouldShow ? DisplayMode::Flex : DisplayMode::None);
    }

    if (!shouldShow)
    {
        if (m_AssetPreviewImage)
            UI::Layout::ClearBackgroundOverride(*m_AssetPreviewImage);
        return;
    }

    if (!m_Context || !m_Context->Thumbnails)
        return;

    int desiredSize = 1024;
    if (UIElement* viewport = GetActiveViewportElement())
    {
        const float w = viewport->GetLayoutWidth();
        const float h = viewport->GetLayoutHeight();
        const float maxDim = std::max(w, h);
        if (maxDim > 0.0f)
            desiredSize = static_cast<int>(std::max(256.0f, std::min(maxDim, 4096.0f)));
    }

    const std::filesystem::path path = m_AssetPreviewPath;
    auto immediate = m_Context->Thumbnails->GetOrRequest(
        path, desiredSize,
        [this, path, post = GetPostHandle()](const std::string& rel)
        {
            if (rel.empty())
                return;
            post.Post([this, path, rel]()
                             {
                if (!m_AssetPreviewEnabled || path != m_AssetPreviewPath)
                    return;
                ApplyAssetPreviewBackground(rel);
            });
        });

    if (!immediate.empty())
    {
        ApplyAssetPreviewBackground(immediate);
    }
}

void SceneViewPanel::ApplyAssetPreviewBackground(const std::string& relOrEngine)
{
    if (!m_AssetPreviewOverlay || !m_AssetPreviewImage)
        return;
    if (relOrEngine.empty())
    {
        // Hide any previous image background when the preview is cleared.
        // Reset only the visual overrides set by the texture-preview path;
        // do not Clear() everything — that would also wipe the Display
        // override owned by UpdateAssetPreviewVisual.
        UI::Layout::ClearBackgroundOverride(*m_AssetPreviewImage);
        m_AssetPreviewOverlay->Style()
            .Reset(Style::BackgroundColor)
            .Reset(Style::BorderRadius);
        return;
    }

    constexpr const char* kEnginePrefix = "engine:";
    constexpr size_t kEnginePrefixLen = 7;
    if (relOrEngine.rfind(kEnginePrefix, 0) == 0)
    {
        // Engine-backed previews (e.g., 3D model thumbnails rendered by the engine)
        // should keep the scene background, not a solid fill. Reset just the
        // texture-path visual overrides so the preview shows the scene through
        // the overlay while leaving Display intact.
        m_AssetPreviewOverlay->Style()
            .Reset(Style::BackgroundColor)
            .Reset(Style::BorderRadius);
        UI::Layout::SetBackgroundResourceName(*m_AssetPreviewImage, relOrEngine.substr(kEnginePrefixLen));
        return;
    }

    // Texture/image previews: use a neutral background behind the image so transparent
    // regions don't show the scene content. Keep this scoped to the Scene View's big
    // preview overlay so AssetViewPanel behavior remains unchanged.
    // Force square corners for the overlay and image so the large preview background
    // is not clipped by any rounded-corner theme styles.
    m_AssetPreviewOverlay->Style()
        .Set(Style::BackgroundColor, 0xFF202020u)
        .Set(Style::BorderRadius, CornerRadiiTLTRBRBL{0.0f, 0.0f, 0.0f, 0.0f});
    m_AssetPreviewImage->Style()
        .Set(Style::BorderRadius, CornerRadiiTLTRBRBL{0.0f, 0.0f, 0.0f, 0.0f});
    UI::Layout::SetBackgroundPath(*m_AssetPreviewImage, relOrEngine);
}

void SceneViewPanel::PublishOverlayLayer(UIElement& viewport)
{
    // The overlays project with the camera of the pane this viewport is, read when they ask:
    // a quad view pane can switch which view it shows.
    UIElement* layer = Editor::ViewOverlayHost::Get().PublishViewport(
        Editor::ViewOverlayView::Scene, viewport,
        [this, pane = MakeWeakRef(&viewport)]() -> SceneViewController* {
            const UIElement* element = pane.Get();
            return element ? GetSceneControllerForViewport(*element) : nullptr;
        });
    if (auto* pane = dynamic_cast<SceneViewport*>(&viewport); pane && layer)
        pane->WatchOverlayLayer(*layer);
    m_PublishedOverlayViewport = MakeWeakRef(&viewport);
    // The pills follow the drag across the panes, so their host is the element that holds every pane: a pane clips
    // its children to its own box. The post-drop pills stack under the overlay layer's column.
    UIElement* paneHolder = FindById("SceneViewViewportHost"_sid);
    UIElement* pillHost = paneHolder ? paneHolder : &viewport;
    m_DropServices.PillHost = MakeWeakRef(pillHost);
    if (DownloadPillOverlay* pills = GetDownloadPillOverlay())
        pills->SetHost(pillHost, layer);
}

DownloadPillOverlay* SceneViewPanel::GetDownloadPillOverlay() const
{
    if (!m_Context || !m_Context->DownloadManager)
        return nullptr;
    return &m_Context->DownloadManager->PillOverlay();
}

} // namespace GameEngine
