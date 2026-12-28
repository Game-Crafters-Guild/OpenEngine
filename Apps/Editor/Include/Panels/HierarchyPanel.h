#pragma once

#include "UI/Controls/DockPanel.h"
#include "UI/Controls/TreeView.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/Interaction/Selection.h"
#include "UI/Interaction/Types.h"
#include "ECS/ECS.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityRename.h"
#include "Editor/Hierarchy/HierarchyRowActivity.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/EditWindows/EntityEditWindows.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneIO.h"
#include "Types/Types.h"

#include <filesystem>
#include <functional>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace GameEngine {

struct Bookmark;
struct EditorContext;
class HierarchyDataProvider;
class INativeContextMenu;
class TextField;
class UIElement;
namespace Platform { class Window; }
namespace Editor { class HierarchyNavigationBar; class HierarchyRowEye; class HierarchyVcsController; class UndoRedoService; }

enum class HierarchySortMode : uint8_t {
    Custom = 0,       // HierarchyOrder component (scene-authored order)
    Alphabetical = 1, // by Name, case-insensitive
    Type = 2,         // by primary component category, name as tie-break
};

enum class HierarchySortDirection : uint8_t {
    Ascending = 0,
    Descending = 1,
};

class HierarchyPanel : public DockPanel, public UI::Interaction::IDropTarget {
public:
    std::string_view DeclaredTabIconClass() const override { return "dock-hierarchy-icon"; }

    HierarchyPanel();
    ~HierarchyPanel() override;

    void SetContext(const EditorContext* ctx);

    // Optional: target world (defaults to EngineCore::GetInstance().EnsurePrimaryWorld())
    void SetWorld(ECS::World* world);

    /// One baseline-only row to show alongside the live entities. Declared here
    /// because the data provider is an implementation detail of this panel.
    struct GhostRow
    {
        TreeId Id = 0;
        TreeId ParentId = 0;
        std::string Label;
    };
    void SetGhostRows(std::vector<GhostRow> rows);
    // Lets Hierarchy Options offer the scene-diff indicator toggle. The action
    // is the host's because the preference also drives the Inspector.
    void SetSceneDiffIndicatorToggle(std::function<void()> toggle);
    void RefreshSceneDiffDecorations();

    /// Supplies embedded [hierarchy_ui] snapshot from the last scene load (consumed once per refresh).
    void SetPendingHierarchyUiProvider(std::function<std::optional<Editor::SceneHierarchyUiFromFile>()> fn)
    {
        m_PendingHierarchyUiProvider = std::move(fn);
    }

    Scene::SceneHierarchyUi CaptureHierarchyUiForSceneSave();

    void Refresh(bool restoreHierarchyUiFromSceneAfterCommit = false);

    /// Runs each frame while the panel is on screen (EditorPanelManager::RegisterUpdateCallback). Shows the
    /// changes that come with no EditorChangeNotifications event, for example a debug-server spawn, a script or a
    /// gameplay system, at a cost by the rows that changed. A panel that was hidden shows them when it is back.
    void Update();

    // Deterministic command invocation (used by UI replay automation).
    // Handles built-in Hierarchy commands (e.g. create entity primitives).
    // Returns true if the command was handled.
    bool HandleCommand(std::uint32_t cmd);

    // UI tweak: control the TreeView row height (pixels).
    void SetTreeRowHeight(float px);
    float GetTreeRowHeight() const;
    // UI tweak: control the TreeView child indentation (pixels).
    void SetTreeChildIndent(float px);
    // UI tweak: control the TreeView icon size (pixels).
    void SetTreeIconSize(float px);

    /** A tree icon size to commit, from the item resize gesture over the tree or from the size slider; editor wires to Settings + prefs. */
    void SetOnTreeIconSizeWheelCommit(std::function<void(float)> cb) { m_OnTreeIconSizeWheelCommit = std::move(cb); }

    // Selection callback (Editor wires this to Inspector later)
    void SetOnSelectEntity(std::function<void(ECS::EntityHandle)> cb) { m_OnSelectEntity = std::move(cb); }
    void SetOnSelectEntities(std::function<void(const std::vector<ECS::EntityHandle>&)> cb) { m_OnSelectEntities = std::move(cb); }

    // Hover callback (Editor wires this to scene view hover preview)
    void SetOnHoverEntity(std::function<void(ECS::EntityHandle)> cb) { m_OnHoverEntity = std::move(cb); }
    
    // Select an entity by handle
    void SelectEntity(ECS::EntityHandle entity);

    /// Shows a Scene View selection of entities in the rows. Anchor is the first handle in the list.
    /// Tells no selection listener: the Scene View is the source.
    void SelectEntities(const std::vector<ECS::EntityHandle>& entities);

    /// Selects `ids` with `anchor` as a click in the tree does: the selection listeners (the Scene View and the
    /// Inspector) get the selection, and the anchor row is revealed. Records no "Hierarchy Selection" undo step:
    /// the caller's undo step holds the selection.
    void ApplySelection(const std::vector<UI::Interaction::ItemId>& ids, UI::Interaction::ItemId anchor);

    /// Scene View picking updates the inspector via SceneViewController; mirror that selection into the
    /// hierarchy SelectionModel so "Hierarchy Selection" undo entries are created (tree clicks alone do not
    /// run when the viewport initiates selection).
    void SyncSelectionWithSceneViewPick(ECS::EntityHandle entity);

    /// Remember hierarchy selection before play mode mutates/restores the world; restored after refresh.
    void StashSelectionForPlayModeTransition();
    void RestoreStashedSelectionAfterPlayModeTransition();

    std::vector<UI::Interaction::ItemId> GetSelectionItemIds() const;
    UI::Interaction::ItemId GetSelectionAnchor() const;

    // When a bookmark is dropped on the hierarchy, call this to navigate (e.g. open scene, select entity).
    void SetOnNavigateToBookmark(std::function<void(const Bookmark&)> cb) { m_OnNavigateToBookmark = std::move(cb); }

    // Called when user adds selected entities to bookmarks (e.g. via context menu).
    void SetOnAddEntitiesToBookmarks(std::function<void(const std::vector<ECS::EntityHandle>&)> cb) { m_OnAddEntitiesToBookmarks = std::move(cb); }

    // Entity created callback (Editor wires this to frame the new entity)
    void SetOnEntityCreated(std::function<void(ECS::EntityHandle)> cb) { m_OnEntityCreated = std::move(cb); }

    // Activation callback: fired when user double-clicks a hierarchy item (e.g. frame in scene view)
    void SetOnHierarchyItemActivated(std::function<void(ECS::EntityHandle)> cb) { m_OnHierarchyItemActivated = std::move(cb); }

    // New Scene callback: fired from context menu "New Scene" action.
    void SetOnNewScene(std::function<void()> cb) { m_OnNewScene = std::move(cb); }
    void SetRecentScenesProvider(std::function<std::vector<std::filesystem::path>()> cb) { m_GetRecentScenes = std::move(cb); }
    void SetOnOpenRecentScene(std::function<void(const std::filesystem::path&)> cb) { m_OnOpenRecentScene = std::move(cb); }

    // Ping asset callback: asks the Assets panel to navigate to and select
    // the given asset (asset-relative path). Used by the hierarchy context
    // menu's "Show Mesh Location" action.
    void SetPingAsset(std::function<void(const std::filesystem::path&)> cb) { m_PingAsset = std::move(cb); }

    // Optional editor undo service (not owned).
    void SetUndoRedoService(Editor::UndoRedoService* undo) { m_Undo = undo; }

    // Optional editor notifications (not owned). Used to refresh the hierarchy on structural changes.
    void SetChangeNotifications(Editor::EditorChangeNotifications* notifications);

    void ApplySearchFilter(const std::string& searchText);
    void ClearSearchHighlights();

    // IDropTarget: accept bookmark drops anywhere on the panel (fallback when not over tree).
    bool AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const override;
    bool HitTestDropTarget(float x, float y, UI::Interaction::DropHit& out) const override;
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest& request) const override;
    void PerformDrop(const UI::Interaction::DropRequest& request) override;
    void SetDropPreview(const UI::Interaction::DropPreviewState& state) override;

private:
    // Applies a selection without a separate "Hierarchy Selection" undo step (the caller owns undo).
    // Tells no selection listener.
    void ApplySelectionProgrammatic(const std::vector<UI::Interaction::ItemId>& ids, UI::Interaction::ItemId anchor);
    // Records the entities a drop made at once as one undo step named for the user; the step's
    // undo removes them and restores the selection from before the drop.
    void CommitDropStep(const std::vector<ECS::EntityHandle>& droppedRoots,
                        const std::vector<UI::Interaction::ItemId>& selectionBefore,
                        UI::Interaction::ItemId anchorBefore);
    // Creates the entity for a dropped asset file once the asset is loaded (a lens flare
    // needs only its GUID): a model named `entityName`, a texture's sprite or a lens flare,
    // placed last in the hierarchy and selected.
    void FinishFileDrop(const std::filesystem::path& assetPath, const GUID& assetGuid,
                        const std::string& entityName);
    // FinishFileDrop once the asset's load lands, never waiting for it; the Scene View says
    // what is loading meanwhile. Dropped when the panel goes, or when a scene opened meanwhile
    // cleared the panel's world (RunWhenAssetLoaded's world check).
    void DeferFileDrop(const std::filesystem::path& assetPath, const GUID& assetGuid,
                       const std::string& entityName);
    // Creates the sprite for a texture dropped on the tree, under `parent` when it is still
    // an entity, and selects it. Returns false when no sprite was made.
    bool FinishTreeTextureDrop(const std::filesystem::path& texturePath, ECS::EntityHandle parent);
    // FinishTreeTextureDrop once the texture's load lands, never waiting for it; dropped when
    // the panel goes or a scene opened meanwhile cleared the panel's world. A failed load makes
    // no sprite (the sprite factory reads only a loaded texture).
    void DeferTreeTextureDrop(const std::filesystem::path& texturePath, const GUID& textureGuid,
                              ECS::EntityHandle parent);
    friend class Editor::HierarchyVcsController;

    // Expand every ancestor of `entity` so its row exists in the flattened
    // tree (callers must RefreshFromProvider afterwards).
    void ExpandAncestors(ECS::EntityHandle entity);

    void ApplyTreeIconSizeFromScroll(float scrollY);

    // Drop onto the tree: bookmarks, asset paths, online assets and entity
    // reparenting, parented or ordered by where the drop landed.
    void HandleTreeDrop(const UI::Interaction::DropRequest& req);

    std::unique_ptr<HierarchyDataProvider> m_Provider; // owns provider
    std::unique_ptr<UI::Interaction::SelectionModel> m_Selection; // owns selection model
    TreeView* m_Tree = nullptr; // not owned
    float m_LastTreeIconSizePx = 20.0f;
    std::function<void(float)> m_OnTreeIconSizeWheelCommit;
    Editor::HierarchyNavigationBar* m_NavigationBar = nullptr; // not owned
    UIElement* m_SearchBar = nullptr; // not owned
    TextField* m_SearchField = nullptr; // not owned
    std::string m_SearchFieldScope{"all"};
    ECS::World* m_World = nullptr; // not owned
    std::function<void(ECS::EntityHandle)> m_OnSelectEntity;
    std::function<void(const std::vector<ECS::EntityHandle>&)> m_OnSelectEntities;
    std::function<void(ECS::EntityHandle)> m_OnHoverEntity;
    std::function<void(const Bookmark&)> m_OnNavigateToBookmark;
    std::function<void(const std::vector<ECS::EntityHandle>&)> m_OnAddEntitiesToBookmarks;
    std::function<void(ECS::EntityHandle)> m_OnEntityCreated;
    std::function<void(ECS::EntityHandle)> m_OnHierarchyItemActivated;
    std::function<void()> m_OnNewScene;
    std::function<std::vector<std::filesystem::path>()> m_GetRecentScenes;
    std::function<void(const std::filesystem::path&)> m_OnOpenRecentScene;
    std::function<void(const std::filesystem::path&)> m_PingAsset;

    const EditorContext* m_Context = nullptr; // not owned
    Platform::Window* m_Window = nullptr; // not owned
    std::unique_ptr<INativeContextMenu> m_ContextMenu;
    std::unique_ptr<Editor::HierarchyVcsController> m_VcsController;

    Editor::UndoRedoService* m_Undo = nullptr; // not owned
    Editor::EditorChangeNotifications* m_ChangeNotifications = nullptr; // not owned
    Editor::EditorChangeNotifications::SubscriptionToken m_StructureSub{};
    Editor::EditorChangeNotifications::SubscriptionToken m_LightChangedSub{};
    Editor::EditorChangeNotifications::SubscriptionToken m_MeshRendererChangedSub{};
    Editor::EditorChangeNotifications::SubscriptionToken m_NameChangedSub{};
    Editor::EditorChangeNotifications::SubscriptionToken m_DecorationChangedSub{};
    bool m_RefreshQueued = false;

    // The world's reset generation (World::Clear, a scene swap) that the rows were last refreshed for.
    uint64 m_LastLifecycleResetGen = 0;
    // World lifecycle reset generation in which an explicit selection ran, so deferred scene UI
    // restore keeps that selection instead of clearing or replacing it.
    std::optional<uint64> m_SelectionClaimedResetGen;

    /** Look up the pooled row bound to `handle` and refresh its light tint (no-op if the row isn't currently bound). */
    void RefreshLightTintForEntity(ECS::EntityHandle handle);
    /** Apply `hierarchy-icons-colored` class to this instance's UIManager root and refresh every bound row's tint. */
    void ApplyColoredIconsMode(bool colored);
    /** Apply `hierarchy-model-thumbs-colored` class to this instance's UIManager root and refresh every bound model-thumb row. */
    void ApplyModelThumbsAlwaysColoredMode(bool colored);
    /** If titleEl is a model thumbnail row and the current UIManager root indicates model thumbs should be colored, force saturation=1 and tint=white. */
    static void ApplyModelThumbColorOverride(UIElement* titleEl);
    /** Rebinds, through the tree's provider, every row the tree holds now. */
    void RePresentHeldRows();

public:
    /** Push the "Colored Hierarchy Icons" state to every live HierarchyPanel so all open hierarchies update without needing focus. */
    static void NotifyColoredIconsChanged(bool colored);
    /** Push the "3D Model Thumbnails Always Colored" state to every live HierarchyPanel. */
    static void NotifyModelThumbsAlwaysColoredChanged(bool colored);

    bool IsEntityLocked(ECS::EntityHandle handle) const
    {
        return handle.IsValid() && m_LockedEntities.count(handle) != 0;
    }

private:

    // A selection an undo step restores.
    struct SelectionStep
    {
        std::vector<UI::Interaction::ItemId> Items;
        UI::Interaction::ItemId Anchor = 0;
    };
    static void ApplySelectionStep(HierarchyPanel& panel, const SelectionStep& step);

    // Track selection state for undo/redo of hierarchy selection.
    std::vector<UI::Interaction::ItemId> m_LastSelectionIds;
    UI::Interaction::ItemId m_LastSelectionAnchor = 0;
    bool m_SuppressSelectionUndo = false;
    // While syncing hierarchy from SceneViewController; avoids OnEntityPicked → inspector → sync → loop.
    bool m_SkipOnSelectEntity = false;
    // Set during hierarchy-initiated selection to prevent SceneView round-trip from resetting multi-select.
    bool m_SkipSyncFromSceneView = false;

    // The rows' enable state: shown at bind, re-shown through the provider when it moves.
    Editor::HierarchyRowActivity m_RowActivity;
    // The rows' Scene View eye.
    std::unique_ptr<Editor::HierarchyRowEye> m_RowEye;
    // The inline rename on a row, while one is open.
    Editor::HierarchyEntityRename m_EntityRename;
    Editor::EntityEditWindows m_EditWindows; // the dialogs that the menu's commands opened

    std::string m_CurrentSearchText;
    std::unordered_set<TreeId> m_SearchMatchIds;
    std::unordered_set<TreeId> m_SearchVisibleIds;
    std::vector<UIElement*> m_SearchHighlightedElements;

    // Current context-menu target (captured at Show-time; used by the native menu command handler).
    ECS::EntityHandle m_ContextTargetEntity{};
    std::vector<std::filesystem::path> m_ContextMenuRecentScenes;

    // The entities a command on the context target acts on: the whole selection when it holds the
    // target, the target alone otherwise.
    std::vector<ECS::EntityHandle> ContextTargetEntities() const;
    // The first selected entity that is alive, or the invalid handle.
    ECS::EntityHandle FirstSelectedEntity() const;
    // Duplicate the currently selected entities (with subtrees) and select the copies.
    void DuplicateSelectedEntities();
    // Delete the selected entities with their subtrees as one undo step; the Delete key and the
    // context menu's Delete both run it.
    void DeleteSelectedEntities();
    // Inline rename of the single selected entity on its row; F2 and the context menu's Rename.
    void BeginRenameOfSelectedEntity();

    /** Entities currently locked in the hierarchy (editor-only, not serialized). */
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> m_LockedEntities;

    std::function<std::optional<Editor::SceneHierarchyUiFromFile>()> m_PendingHierarchyUiProvider;

    // Shared flag so detached background threads can detect panel destruction.
    std::shared_ptr<std::atomic<bool>> m_Alive = std::make_shared<std::atomic<bool>>(true);

    void RestoreHierarchyUiFromSceneAfterSceneCommit();

    struct PlayModeSelectionStash
    {
        std::vector<std::string> SceneTagsOrdered;
        std::vector<ECS::EntityHandle> EntitiesOrdered;
    };

    std::optional<PlayModeSelectionStash> CaptureSelectionForPlayModeTransition() const;
    void ApplySelectionFromPlayModeStash(const PlayModeSelectionStash& stash);
    // Brings the rows up to date with the world, and the selection and the search with the rows that differ.
    void SyncRows();
    bool SelectionHoldsDeadEntity() const;
    void RevalidateAndSyncSelection();

    std::optional<PlayModeSelectionStash> m_PlayModeSelectionStash;

    std::vector<ECS::EntityHandle> ResolveRowActionTargets(ECS::EntityHandle clicked) const;
    // The entity a bound row shows now, or an invalid handle.
    ECS::EntityHandle EntityShownBy(const UIElement& row) const;

    HierarchySortMode m_SortMode = HierarchySortMode::Custom;
    HierarchySortDirection m_SortDirection = HierarchySortDirection::Ascending;
    bool m_ShowRenderLayer = false;

    void ApplySortSettings();
    void ApplyRenderLayerVisibility();
    void SetHorizontalBarPresent(bool present);

    std::function<void(TreeId, float, float)> m_ShowContextMenu;
};

} // namespace GameEngine
