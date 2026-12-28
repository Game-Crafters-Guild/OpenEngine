#include "Terrain/TerrainPanel/TerrainPanel.h"

#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Entities/ComponentEnabledToggle.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Registries/EditorPanelRegistry.h"
#include "EditorPanelIds.h"
#include "Terrain/TerrainPanel/TerrainModifierRow.h"
#include "TerrainECS/FlattenWall/FlattenWall.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "Types/StringId.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/EntityLink.h"
#include "UI/Controls/Label.h"
#include "UI/Interaction/Selection.h"
#include "UI/StyleUtil.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// The dock id of the panel.
constexpr const char* kTerrainPanelId = "Terrain";
constexpr const char* kNoTerrainText =
    "This scene has no terrain. To add one, right-click in the Hierarchy and choose "
    "Create > Terrain > Terrain (512\xC2\xA0m).";
constexpr const char* kNoModifierText =
    "No modifier reaches this terrain. To add one, select an entity and choose Add Component > Terrain: Flatten Area.";

// The height of a row in pixels, as TerrainModifierRow.css sets it.
constexpr float kRowHeight = 22.0f;

bool IsTerrain(ECS::World& world, ECS::EntityHandle entity)
{
    return entity.IsValid() && world.IsValid(entity) && world.GetComponent<Components::Terrain>(entity) != nullptr;
}

// The entity the editor selected last; invalid when nothing is selected.
ECS::EntityHandle LastSelectedEntity()
{
    const std::vector<ECS::EntityHandle> selection = EditorUI::EditorSelectedEntities();
    return selection.empty() ? ECS::EntityHandle{} : selection.back();
}

TerrainPanelServices EditorTerrainPanelServices(UndoRedoService* undo, EditorChangeNotifications* notifications)
{
    TerrainPanelServices services;
    services.Undo = undo;
    services.Notifications = notifications;
    services.World = []() { return EngineCore::GetInstance().GetPrimaryWorld(); };
    services.SelectedEntity = &LastSelectedEntity;
    services.BakeRevision = &TerrainECS::TerrainModifierSystem::GetGatherCount;
    services.WallRevision = &TerrainECS::FlattenWallRevision;
    services.Select = [](ECS::EntityHandle entity, bool frame) {
        if (const EditorUI::EntityLinkActions& actions = EditorUI::EditorEntityLinkActions(); actions.Select)
            actions.Select(entity, frame);
    };
    return services;
}
} // namespace

// A line's id is its index plus one: the list reserves id 0 for "no line".
class TerrainPanel::RowProvider final : public ListChangeTrackingProvider
{
  public:
    explicit RowProvider(const std::vector<RowKey>& keys) : m_Keys(keys) {}

    int GetItemCount() const override { return static_cast<int>(m_Keys.size()); }
    ListId GetItemId(int index) const override
    {
        return index >= 0 && index < GetItemCount() ? static_cast<ListId>(index) + 1 : 0;
    }
    float GetItemHeight(int) const override { return kRowHeight; }

  private:
    const std::vector<RowKey>& m_Keys;
};

void TerrainPanel::Register(UndoRedoService* undo, EditorChangeNotifications& notifications)
{
    EditorPanelDescriptor descriptor;
    descriptor.PanelId = kTerrainPanelId;
    descriptor.Title = "Terrain";
    // The terrain icon of the Hierarchy's terrain rows, on the tab and in the Window menu.
    descriptor.TabIconClass = "dock-terrain-icon";
    // The list of modifiers is tall and narrow, so the panel docks in the Hierarchy's column.
    descriptor.DefaultDockAnchorPanelId = EditorPanelIds::Hierarchy;
    descriptor.Factory = [undo, notifications = &notifications]() -> std::unique_ptr<UIElement> {
        return std::make_unique<TerrainPanel>(EditorTerrainPanelServices(undo, notifications));
    };
    EditorPanelRegistry::Get().RegisterPanel(std::move(descriptor));
}

TerrainPanel::TerrainPanel(TerrainPanelServices services)
    : AssetBoundDockPanel("Terrain", std::string(kAssetSourceAliasEditor), "UI/panels/TerrainPanel/TerrainPanel.uxml",
                          {}),
      m_Services(std::move(services)),
      m_RowProvider(std::make_unique<RowProvider>(m_RowKeys)),
      m_Selection(std::make_unique<UI::Interaction::SelectionModel>())
{
    AddClass("terrain-panel");
    RequestSubtreeStyleAssetPath("UI/panels/TerrainPanel/TerrainPanel.css");
    if (EditorChangeNotifications* notifications = m_Services.Notifications)
    {
        m_ComponentToken = notifications->SubscribeComponentChanged(
            [this](const EditorChangeNotifications::ComponentChangedEvent& event) { OnComponentChanged(event); });
        m_StructureToken = notifications->SubscribeWorldStructureChanged(
            [this](const EditorChangeNotifications::WorldStructureChangedEvent& event) {
                OnWorldStructureChanged(event);
            });
        m_ProjectToken = notifications->SubscribeProjectSwitched([this]() { RequestBuild(); });
    }
}

TerrainPanel::~TerrainPanel()
{
    if (EditorChangeNotifications* notifications = m_Services.Notifications)
    {
        notifications->Unsubscribe(m_ComponentToken);
        notifications->Unsubscribe(m_StructureToken);
        notifications->Unsubscribe(m_ProjectToken);
    }
    if (UIManager* manager = m_RefreshManager.Get(); manager && m_RefreshToken != 0)
        manager->UnregisterPeriodicRefresh(m_RefreshToken);
}

void TerrainPanel::OnOwnerManagerChanged(UIManager* owner)
{
    AssetBoundDockPanel::OnOwnerManagerChanged(owner);
    if (UIManager* previous = m_RefreshManager.Get(); previous && m_RefreshToken != 0)
        previous->UnregisterPeriodicRefresh(m_RefreshToken);
    m_RefreshToken = 0;
    m_RefreshManager = UIManagerRef(owner);
    if (owner)
        m_RefreshToken = owner->RegisterPeriodicRefresh([this]() { Refresh(); });
}

void TerrainPanel::OnLayoutBound()
{
    BindElements();
}

void TerrainPanel::OnLayoutReconciled()
{
    BindElements();
}

void TerrainPanel::BindElements()
{
    m_Title = FindById<Label>("TerrainPanelTitle"_sid);
    m_Picker = FindById<Dropdown>("TerrainPanelPicker"_sid);
    m_OrderHint = FindById<Label>("TerrainPanelOrderHint"_sid);
    m_Empty = FindById<Label>("TerrainPanelEmpty"_sid);
    m_List = FindById<ListView>("TerrainPanelList"_sid);
    if (ListView* list = m_List.Get())
    {
        list->SetDataProvider(m_RowProvider.get());
        list->SetSelectionModel(m_Selection.get());
        list->SetItemFactory([this](ListId, IListDataProvider*) { return MakeRow(); });
        list->SetItemBinder([this](UIElement* row, ListId, int index, IListDataProvider*) { BindRow(row, index); });
        list->SetOnSelectionChanged([this](ListId id) { SelectRow(id, false); });
        // A double-click, as in the Hierarchy, also frames the modifier.
        list->SetOnItemActivated([this](ListId id) { SelectRow(id, true); });
    }
    if (Dropdown* picker = m_Picker.Get())
    {
        picker->SetTooltip("The terrain whose modifiers the list shows.");
        picker->SetOnValueChanged([this](const std::string&) {
            if (Dropdown* changed = m_Picker.Get())
                PickTerrain(changed->GetSelectedIndex());
        });
    }
    m_Dirty = true;
    Refresh();
}

void TerrainPanel::OnComponentChanged(const EditorChangeNotifications::ComponentChangedEvent& event)
{
    // A drag sends a preview on every step. The list follows the commit, and the bake revision during the drag.
    if (event.kind == EditorChangeNotifications::ChangeKind::Commit ||
        event.kind == EditorChangeNotifications::ChangeKind::UndoRedo)
        RequestBuild();
}

void TerrainPanel::OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event)
{
    if (event.kind != EditorChangeNotifications::ChangeKind::Preview)
        RequestBuild();
}

void TerrainPanel::RequestBuild()
{
    m_Dirty = true;
    RequestRefresh();
}

void TerrainPanel::RequestRefresh()
{
    if (m_RefreshPosted)
        return;
    m_RefreshPosted = PostSafeAction([this]() {
        m_RefreshPosted = false;
        Refresh();
    });
}

void TerrainPanel::Refresh()
{
    ECS::World* world = m_Services.World ? m_Services.World() : nullptr;
    if (!IsLayoutBound())
        return;
    if (world != m_ShownWorld)
    {
        m_ShownWorld = world;
        m_ShownTerrain = {};
        m_LastSelected = {};
        m_Dirty = true;
    }
    // A modifier's world transform is written after the notification of a scene load, and a script moves one with
    // none: the bake's gather sees both.
    if (const uint64 revision = m_Services.BakeRevision ? m_Services.BakeRevision() : 0; revision != m_ShownBakeRevision)
    {
        m_ShownBakeRevision = revision;
        m_Dirty = true;
    }
    const uint64 wallRevision = m_Services.WallRevision ? m_Services.WallRevision() : 0;
    const bool wallsChanged = wallRevision != m_ShownWallRevision;
    m_ShownWallRevision = wallRevision;
    const ECS::EntityHandle selected = m_Services.SelectedEntity ? m_Services.SelectedEntity() : ECS::EntityHandle{};
    const bool selectionChanged = selected != m_LastSelected;
    m_LastSelected = selected;
    if (selectionChanged && world && selected != m_ShownTerrain && IsTerrain(*world, selected))
    {
        m_ShownTerrain = selected;
        m_Dirty = true;
    }
    if (m_Dirty)
    {
        m_Dirty = false;
        Build(world);
        return;
    }
    if (selectionChanged)
        ShowSelection();
    else if (wallsChanged)
        RebindRows();
}

void TerrainPanel::PickTerrain(int index)
{
    if (index < 0 || static_cast<size_t>(index) >= m_Terrains.size() || m_Terrains[index] == m_ShownTerrain)
        return;
    m_ShownTerrain = m_Terrains[index];
    RequestBuild();
}

void TerrainPanel::CollectTerrains(ECS::World& world)
{
    m_Terrains.clear();
    world.Query<ECS::Read<Components::Terrain>>().IncludeDisabled().Each(
        [this](ECS::EntityHandle entity, const Components::Terrain&) { m_Terrains.push_back(entity); });
    std::sort(m_Terrains.begin(), m_Terrains.end(),
              [](ECS::EntityHandle a, ECS::EntityHandle b) { return a.Index < b.Index; });
    if (!IsTerrain(world, m_ShownTerrain))
        m_ShownTerrain = m_Terrains.empty() ? ECS::EntityHandle{} : m_Terrains.front();
}

void TerrainPanel::Build(ECS::World* world)
{
    GE_CPU_PROFILE_SCOPE("TerrainPanel.Build");
    m_Terrains.clear();
    m_Stack.clear();
    if (world)
    {
        CollectTerrains(*world);
        if (m_ShownTerrain.IsValid())
            TerrainECS::CollectTerrainModifierStack(*world, m_ShownTerrain, m_Stack);
    }
    else
    {
        m_ShownTerrain = {};
    }
    // The last entry applies last, so it is the top line.
    m_RowKeys.clear();
    m_RowKeys.reserve(m_Stack.size());
    for (auto entry = m_Stack.rbegin(); entry != m_Stack.rend(); ++entry)
        m_RowKeys.push_back({entry->Entity, entry->Component});
    BuildHeader(world);
    ShowSelection();
}

void TerrainPanel::BuildHeader(ECS::World* world)
{
    const bool hasTerrain = world && m_ShownTerrain.IsValid();
    const bool hasRows = !m_Stack.empty();
    if (Label* title = m_Title.Get())
    {
        std::string text = "No terrain";
        if (hasTerrain)
            text = m_Terrains.size() > 1 ? "Modifiers of" : "Modifiers of " + EntityDisplayName(*world, m_ShownTerrain);
        title->SetText(std::move(text));
    }
    if (Dropdown* picker = m_Picker.Get())
    {
        const bool shown = hasTerrain && m_Terrains.size() > 1;
        UIUtil::SetShown(*picker, shown);
        if (shown)
        {
            std::vector<Dropdown::Option> options;
            options.reserve(m_Terrains.size());
            int selectedIndex = 0;
            for (size_t index = 0; index < m_Terrains.size(); ++index)
            {
                options.push_back({m_Terrains[index].ToString(), EntityDisplayName(*world, m_Terrains[index])});
                if (m_Terrains[index] == m_ShownTerrain)
                    selectedIndex = static_cast<int>(index);
            }
            if (!picker->IsMenuOpen())
            {
                picker->SetOptions(options, selectedIndex);
                picker->SetSelectedIndexWithoutNotify(selectedIndex);
            }
        }
    }
    if (Label* hint = m_OrderHint.Get())
        UIUtil::SetShown(*hint, hasRows);
    if (Label* empty = m_Empty.Get())
    {
        UIUtil::SetShown(*empty, !hasRows);
        empty->SetText(hasTerrain ? kNoModifierText : kNoTerrainText);
    }
    if (ListView* list = m_List.Get())
        UIUtil::SetShown(*list, hasRows);
}

std::unique_ptr<UIElement> TerrainPanel::MakeRow()
{
    return std::make_unique<TerrainModifierRow>(
        [this](const TerrainModifierRow& row, bool enabled) { OnRowSwitched(row, enabled); });
}

void TerrainPanel::BindRow(UIElement* row, int index)
{
    // Every row comes from MakeRow.
    auto* modifierRow = static_cast<TerrainModifierRow*>(row);
    if (!modifierRow || !m_ShownWorld || index < 0 || static_cast<size_t>(index) >= m_Stack.size())
        return;
    m_BoundLines.InsertOrAssign(modifierRow, index);
    modifierRow->Show(TerrainModifierRow::Describe(*m_ShownWorld, m_Stack[m_Stack.size() - 1 - index]));
}

void TerrainPanel::ShowSelection()
{
    std::vector<UI::Interaction::ItemId> lines;
    for (size_t index = 0; index < m_RowKeys.size(); ++index)
        if (m_RowKeys[index].Entity == m_LastSelected)
            lines.push_back(m_RowProvider->GetItemId(static_cast<int>(index)));
    m_Selection->SetSelection(lines, lines.empty() ? 0 : lines.front());
    if (ListView* list = m_List.Get())
        list->RefreshFromProvider();
}

void TerrainPanel::RebindRows()
{
    GE_CPU_PROFILE_SCOPE("TerrainPanel.RebindRows");
    ListView* list = m_List.Get();
    if (!list)
        return;
    // The list keeps its scroll, its hover and its selection: each bound row shows its own line again.
    list->ForEachVisibleCell([this](UIElement* row) {
        if (const int* index = m_BoundLines.Find(static_cast<const TerrainModifierRow*>(row)))
            BindRow(row, *index);
    });
}

void TerrainPanel::SelectRow(ListId id, bool frame)
{
    const int index = static_cast<int>(id) - 1;
    if (index < 0 || static_cast<size_t>(index) >= m_RowKeys.size())
        return;
    if (m_Services.Select)
        m_Services.Select(m_RowKeys[index].Entity, frame);
    RequestRefresh();
}

void TerrainPanel::OnRowSwitched(const TerrainModifierRow& row, bool enabled)
{
    const int* index = m_BoundLines.Find(&row);
    if (!index || static_cast<size_t>(*index) >= m_RowKeys.size())
        return;
    SwitchModifier(m_RowKeys[*index].Entity, m_RowKeys[*index].Component, enabled);
}

void TerrainPanel::SwitchModifier(ECS::EntityHandle entity, ECS::ComponentTypeId component, bool enabled)
{
    ECS::World* world = m_Services.World ? m_Services.World() : nullptr;
    if (!world || !world->IsValid(entity))
        return;
    // The undo step is named after the entity as it is named at the click.
    CommitComponentEnabledToggle(*world, m_Services.Undo, m_Services.Notifications, entity, {}, component,
                                 EntityDisplayName(*world, entity), enabled);
    RequestBuild();
}

} // namespace GameEngine::Editor
