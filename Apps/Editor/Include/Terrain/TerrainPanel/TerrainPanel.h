#pragma once

#include "ECS/ECS.h"
#include "EditorChangeNotifications.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "Types/FlatMap.h"
#include "UI/AssetBoundDockPanel.h"
#include "UI/Controls/ListView.h"
#include "UI/UIManagerRef.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace GameEngine
{
class Dropdown;
class Label;
namespace ECS
{
class World;
}
namespace UI::Interaction
{
class SelectionModel;
}
} // namespace GameEngine

namespace GameEngine::Editor
{
class TerrainModifierRow;
class UndoRedoService;

/// What the Terrain panel reads and writes through. A getter may return null or an invalid entity (no scene open).
struct TerrainPanelServices
{
    UndoRedoService* Undo = nullptr;
    EditorChangeNotifications* Notifications = nullptr;
    std::function<ECS::World*()> World;
    /// The entity the editor selected last; invalid when nothing is selected.
    std::function<ECS::EntityHandle()> SelectedEntity;
    /// Selects one entity in the editor, so the Inspector shows it, and frames it in the Scene View when `frame`.
    std::function<void(ECS::EntityHandle entity, bool frame)> Select;
    /// Changes when the terrain bake gathered its modifiers again (TerrainECS::TerrainModifierSystem::GetGatherCount):
    /// a modifier, its world transform or an effect changed, also with no editor notification (a scene load, a
    /// script).
    std::function<uint64()> BakeRevision;
    /// Changes when a terrain stored a new measure of its flatten walls (TerrainECS::FlattenWallRevision): the rows in
    /// view bind their wall marks again, and the list is not read again.
    std::function<uint64()> WallRevision;
};

/// The Terrain panel: the modifiers that reach the shown terrain, the last applied on top, in the shared ListView
/// (TerrainECS::CollectTerrainModifierStack). It reads the stack again only after a change notification or a new
/// bake revision. Layout: UI/panels/TerrainPanel/TerrainPanel.uxml.
class TerrainPanel final : public AssetBoundDockPanel
{
  public:
    /// Registers the panel with EditorPanelRegistry. It works in the engine's primary world, follows the editor's
    /// selection (EditorUI::EditorSelectedEntities) and selects through the editor's entity link actions.
    static void Register(UndoRedoService* undo, EditorChangeNotifications& notifications);

    explicit TerrainPanel(TerrainPanelServices services);
    ~TerrainPanel() override;

    /// Follows the selection and reads the list again when a notification or a new bake revision marked it out of
    /// date; binds the rows in view again at a new wall revision. Runs on the UI's periodic refresh.
    void Refresh();

    void OnOwnerManagerChanged(UIManager* owner) override;

  private:
    // What a row switches and selects.
    struct RowKey
    {
        ECS::EntityHandle Entity{};
        ECS::ComponentTypeId Component = 0;
    };
    // The list's view of the shown stack: one line per entry, the last applied on top.
    class RowProvider;

    void OnLayoutBound() override;
    void OnLayoutReconciled() override;
    void BindElements();
    void OnComponentChanged(const EditorChangeNotifications::ComponentChangedEvent& event);
    void OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event);
    // Marks the list out of date and refreshes on the next UI drain.
    void RequestBuild();
    // Refreshes once on the next UI drain, however often it is asked before that.
    void RequestRefresh();
    // The terrains of `world` in entity order; keeps the shown terrain when it is one of them, else the first.
    void CollectTerrains(ECS::World& world);
    // The header, the empty text and the rows of the shown terrain. A null world shows the empty text of no terrain.
    void Build(ECS::World* world);
    void BuildHeader(ECS::World* world);
    // The list's item factory and binder: a row, and the line `index` shown in `row`.
    std::unique_ptr<UIElement> MakeRow();
    void BindRow(UIElement* row, int index);
    // Marks the lines of the entity the editor selected last, and binds the rows in view again.
    void ShowSelection();
    // Binds the rows in view again in place: a new measure of the walls changes only their marks.
    void RebindRows();
    void PickTerrain(int index);
    void SelectRow(ListId id, bool frame);
    void OnRowSwitched(const TerrainModifierRow& row, bool enabled);
    void SwitchModifier(ECS::EntityHandle entity, ECS::ComponentTypeId component, bool enabled);

    TerrainPanelServices m_Services;
    EditorChangeNotifications::SubscriptionToken m_ComponentToken;
    EditorChangeNotifications::SubscriptionToken m_StructureToken;
    EditorChangeNotifications::SubscriptionToken m_ProjectToken;

    ECS::World* m_ShownWorld = nullptr;
    std::vector<ECS::EntityHandle> m_Terrains;
    ECS::EntityHandle m_ShownTerrain{};
    ECS::EntityHandle m_LastSelected{};
    // The shown terrain's stack in bake order: the first entry is the bottom line.
    std::vector<TerrainECS::TerrainModifierStackEntry> m_Stack;
    // The key of each line, top to bottom.
    std::vector<RowKey> m_RowKeys;
    // Set by a change notification and by a new terrain: the next refresh reads the list again.
    bool m_Dirty = true;
    // A refresh is posted to the UI dispatcher and has not run yet.
    bool m_RefreshPosted = false;
    // The bake revision the list was last read at.
    uint64 m_ShownBakeRevision = 0;
    // The wall revision the rows were last bound at.
    uint64 m_ShownWallRevision = 0;

    std::unique_ptr<RowProvider> m_RowProvider;
    std::unique_ptr<UI::Interaction::SelectionModel> m_Selection;
    // The line each pooled row shows now.
    FlatMap<const TerrainModifierRow*, int> m_BoundLines;

    WeakRef<Label> m_Title;
    WeakRef<Dropdown> m_Picker;
    WeakRef<Label> m_OrderHint;
    WeakRef<Label> m_Empty;
    WeakRef<ListView> m_List;

    UIManagerRef m_RefreshManager;
    std::uint64_t m_RefreshToken = 0;
};

} // namespace GameEngine::Editor
