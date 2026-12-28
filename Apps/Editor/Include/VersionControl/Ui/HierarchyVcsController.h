#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"
#include "UI/Controls/TreeView.h"
#include "UI/Interaction/Types.h"
#include "UI/UiCoalescedPost.h"
#include "VersionControl/EditorVersionControlService.h"
#include "VersionControl/SceneDiff/SceneDiff.h"
#include "VersionControl/Ui/SceneIdScan.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
struct EditorContext;
class HierarchyPanel;
class INativeContextMenu;
class UIElement;

namespace Editor
{

// Owns provider-neutral scene diff and VCS lock presentation for HierarchyPanel.
// The panel delegates row decoration and lock interactions here so its core
// hierarchy/selection implementation does not depend on VCS provider state.
// It shows what SceneVersionControl has, and refreshes when that has a new answer.
class HierarchyVcsController final
{
  public:
    explicit HierarchyVcsController(HierarchyPanel& panel);
    ~HierarchyVcsController();

    // Subscribes to the answers of the version control service in `context`.
    void SetContext(const EditorContext* context);
    // Brings the markers and the ghost rows up to date with the world and the loaded diff. Loads nothing.
    void Refresh();
    // Once per frame while the panel shows.
    void Update();

    void DecorateRow(ECS::EntityHandle entity, UIElement& row);
    // Renders a baseline-only entity: dimmed label, Removed marker, no entity
    // affordances (it has no entity to act on until it is restored).
    void DecorateGhostRow(TreeId id, UIElement& row);
    // Opens the menu of a right click at the point when version control owns it: on a ghost row, on a row's lock
    // control or on its scene-diff marker. Everything else keeps the hierarchy's own menu, and this returns false.
    bool ShowContextMenu(TreeId id, float x, float y);
    bool IsSceneLocked() const;
    std::string LockTooltip(bool locallyLocked) const;
    // The menu of an unchanged entity opens when a job has read its base values. A newer menu or another selection
    // meanwhile drops it.
    void ShowLockContextMenu(TreeId id, float x, float y);

    // Flips the shared Hierarchy/Inspector scene-diff indicator preference.
    // The host supplies the action because the preference reaches further than
    // this panel: the Inspector paints from the same flag and has to repaint
    // with it. Without a host, the Hierarchy does not offer the toggle.
    void SetIndicatorVisibilityToggle(std::function<void()> toggle);
    bool CanToggleIndicatorVisibility() const { return static_cast<bool>(m_IndicatorVisibilityToggle); }
    void ToggleIndicatorVisibility();

  private:
    struct AwaitedLockMenu
    {
        TreeId Id = 0;
        float X = 0.0f;
        float Y = 0.0f;
        UI::Interaction::ItemId SelectionAnchor = 0;
    };

    void DetachService();
    // Binds every row that the tree holds again, with its markers.
    void RefreshLiveState();
    void ShowNewAnswers();
    bool IsEditMode() const;
    // Null without a version control service, and in a UI replay.
    SceneVersionControl* SceneState() const;
    // Empty while no active provider has the scene.
    std::string_view ProviderName() const;
    const SceneObjectDiff* FindChange(std::string_view stableKey) const;
    const SceneObjectDiff* FindEntityDiff(ECS::EntityHandle entity) const;
    // The changed entities below `entity`: in the saved file by its parent links, and unsaved new ones in the world.
    SceneChangeCounts DescendantCounts(ECS::EntityHandle entity) const;
    void CountUnsavedDescendants();
    bool IsLiveAddedEntity(ECS::EntityHandle entity) const;
    SceneObjectDiff MakeLiveAddedDiff(ECS::EntityHandle entity) const;
    void OpenAwaitedLockMenu();
    void ShowGhostContextMenu(TreeId id, float x, float y);
    // True when the point lands on a row's lock control or scene-diff marker.
    bool IsVcsRowControlPoint(float x, float y) const;
    void RevertEntityToBaseline(ECS::EntityHandle entity,
                                const SceneObjectDiff& object);
    // Creates the removed entity `stableKey` again from its base values. Does nothing when it is no longer removed.
    void RestoreGhostEntity(const std::string& stableKey);
    // Starts the scan that RebuildGhostRows needs; Update carries it on.
    void FindGhostRows();
    void RebuildGhostRows();

    HierarchyPanel& m_Panel;
    std::function<void()> m_IndicatorVisibilityToggle;
    // How many entities without a scene id are below each entity.
    FastHashMap<ECS::EntityHandle, uint32_t, ECS::EntityHandleHash> m_UnsavedDescendants;
    // Stable keys of baseline-only entities, indexed by ghost row id.
    std::vector<std::string> m_GhostStableKeys;
    SceneIdScan m_GhostScan;
    // A lock menu whose base values a job still reads.
    std::optional<AwaitedLockMenu> m_AwaitedLockMenu;
    // The SceneVersionControl::SceneRevision that the rows show.
    uint64_t m_ShownSceneRevision = 0;
    EventSubscription m_AnswersSubscription;
    // Cancelled before this controller dies, so an already-queued refresh cannot reach it.
    UI::UiCoalescedPost m_AnswersRefresh;
    std::unique_ptr<INativeContextMenu> m_LockContextMenu;
};

} // namespace Editor
} // namespace GameEngine
