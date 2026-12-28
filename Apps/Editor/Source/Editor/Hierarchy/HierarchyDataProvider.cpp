#include "Editor/Hierarchy/HierarchyDataProvider.h"

#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Terrain/Terrain.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <bit>
#include <cassert>

namespace GameEngine
{

bool HierarchyDataProvider::IsListed(const World& world, const EntityHandle& e)
{
    const ECS::Archetype* archetype = world.GetEntityArchetype(e);
    return !archetype || Editor::HierarchyLists(archetype->GetSignature());
}

HierarchyDataProvider::EntityHandle HierarchyDataProvider::ListedSelfOrAncestor(const World& world, EntityHandle e)
{
    while (e.IsValid() && world.IsValid(e) && !IsListed(world, e))
    {
        const auto* parent = world.GetComponent<Parent>(e);
        e = parent ? parent->Entity : EntityHandle{};
    }
    return e.IsValid() && world.IsValid(e) ? e : EntityHandle{};
}

TreeId HierarchyDataProvider::ListedRowIds(const World& world, std::span<const EntityHandle> picks, std::vector<TreeId>& ids)
{
    ids.clear();
    ids.reserve(picks.size());
    bool anyMapped = false;
    for (const EntityHandle& pick : picks)
    {
        const EntityHandle shown = ListedSelfOrAncestor(world, pick);
        if (!shown.IsValid())
            continue;

        const TreeId tid = Editor::EncodeHierarchyTreeId(shown);
        if (tid == 0 || tid == kRootId)
            continue;

        anyMapped = anyMapped || shown != pick;
        ids.push_back(tid);
    }
    if (ids.empty())
        return 0;

    // Only a pick mapped to an ancestor can repeat a row, so only then sort once to remove repeats.
    const TreeId anchor = ids.front();
    if (anyMapped)
    {
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }
    return anchor;
}

void HierarchyDataProvider::SetWorld(World* world)
{
    m_World = world;
    Rebuild();
}

void HierarchyDataProvider::SetSortMode(HierarchySortMode mode)
{
    if (m_SortMode == mode)
        return;
    m_SortMode = mode;
    m_Reader.Forget();
}

void HierarchyDataProvider::SetSortDirection(HierarchySortDirection direction)
{
    if (m_SortDirection == direction)
        return;
    m_SortDirection = direction;
    m_Reader.Forget();
}

void HierarchyDataProvider::Rebuild()
{
    GE_CPU_PROFILE_SCOPE("HierarchyDataProvider.Rebuild");
    m_Rows.clear();
    m_Roots.clear();
    m_Children.clear();
    m_Reader.Forget();
    if (m_World)
    {
        m_Rows.reserve(m_World->GetEntityCount());
        ReadChangedRows();
        PlaceEveryRow();
    }
    MarkAllChanged();
}

HierarchyDataProvider::SyncResult HierarchyDataProvider::Sync(const TreeView& tree)
{
    if (!m_World)
        return {};
    if (!m_Reader.Follows(*m_World))
    {
        Rebuild();
        return {.Rebuilt = true};
    }
    GE_CPU_PROFILE_SCOPE("HierarchyDataProvider.Sync");
    const SyncResult result = ReadChangedRows();
    if (result.AnyRowDiffers())
        PlaceChangedRows(tree);
    return result;
}

HierarchyDataProvider::SyncResult HierarchyDataProvider::ReadChangedRows()
{
    ++m_SyncNumber;
    m_NewRows.clear();
    m_LostRows.clear();
    m_MovedRows.clear();
    m_ChangedRows.clear();
    m_Removals.clear();
    m_Additions.clear();

    SyncResult result;
    m_Reader.Read(
        *m_World, [this, &result](const Editor::HierarchyRowReader::Row& row) { ApplyRow(row, result); },
        [this, &result](EntityHandle dead) { LoseRow(dead, result); });
    result.RowsTested = m_Reader.GetRowsTested();
    return result;
}

void HierarchyDataProvider::ApplyRow(const Editor::HierarchyRowReader::Row& row, SyncResult& result)
{
    if (!row.Listed)
    {
        LoseRow(row.Entity, result);
        return;
    }

    const auto [entry, added] = m_Rows.try_emplace(row.Entity);
    TrackedRow& tracked = entry->second;
    const EntityHandle parent = row.Parent && row.Parent->Entity.IsValid() ? row.Parent->Entity : EntityHandle{};
    const std::int64_t order = Components::PlaceAmongSiblings(row.Order);
    const bool relabeled = SetLabel(tracked, row);
    const bool regrouped = tracked.Components != row.Components;
    const bool sortsByName = m_SortMode != HierarchySortMode::Custom;
    const bool moved = tracked.Parent != parent || (sortsByName ? relabeled : tracked.Order != order) ||
                       (m_SortMode == HierarchySortMode::Type && regrouped);
    if (added)
    {
        ++result.RowsAdded;
        m_NewRows.push_back(row.Entity);
    }
    else
    {
        ++result.RowsCompared;
        if (moved)
        {
            TakeFromLists(row.Entity, tracked.Parent, tracked.AtRoot);
            m_MovedRows.push_back(row.Entity);
        }
        if (moved || relabeled || regrouped)
        {
            ++result.RowsChanged;
            m_ChangedRows.push_back(row.Entity);
            tracked.ChangedAt = m_SyncNumber;
        }
    }
    tracked.Parent = parent;
    tracked.Order = order;
    tracked.Components = row.Components;
}

void HierarchyDataProvider::LoseRow(const EntityHandle& entity, SyncResult& result)
{
    const auto entry = m_Rows.find(entity);
    if (entry == m_Rows.end())
        return;
    ++result.RowsLost;
    TakeFromLists(entity, entry->second.Parent, entry->second.AtRoot);
    m_Rows.erase(entry);
    m_LostRows.push_back(entity);
}

bool HierarchyDataProvider::SetLabel(TrackedRow& tracked, const Editor::HierarchyRowReader::Row& row)
{
    const std::string_view name = row.Name ? row.Name->View() : std::string_view{};
    if (name.empty() ? !tracked.Named && !tracked.Label.empty() : tracked.Named && tracked.Label == name)
        return false;
    tracked.Named = !name.empty();
    if (tracked.Named)
        tracked.Label.assign(name);
    else
        tracked.Label = Editor::EntityIdLabel(row.Entity);
    return true;
}

void HierarchyDataProvider::PlaceEveryRow()
{
    for (const EntityHandle& entity : m_NewRows)
    {
        TrackedRow& row = m_Rows.find(entity)->second;
        row.AtRoot = !HasRow(row.Parent);
        if (row.AtRoot)
            m_Roots.push_back(entity);
        if (row.Parent.IsValid())
            m_Children[row.Parent].push_back(entity);
    }
    SortGroup(m_Roots);
    for (auto& [parent, children] : m_Children)
        SortGroup(children);
}

void HierarchyDataProvider::PlaceChangedRows(const TreeView& tree)
{
    // Every row that came or went is in m_Rows or out of it now, so a row's list is certain.
    for (const EntityHandle& moved : m_MovedRows)
        PutInLists(moved);
    for (const EntityHandle& added : m_NewRows)
        PutInLists(added);
    for (const EntityHandle& lost : m_LostRows)
        SetChildrenAtRoot(lost, true);
    for (const EntityHandle& added : m_NewRows)
        SetChildrenAtRoot(added, false);
    std::sort(m_Removals.begin(), m_Removals.end());
    std::sort(m_Additions.begin(), m_Additions.end());

    bool openListChanged = false;
    std::span<const ListEdit> removals = m_Removals;
    std::span<const ListEdit> additions = m_Additions;
    while (!removals.empty() || !additions.empty())
    {
        const EntityHandle parent = additions.empty() || (!removals.empty() && removals.front().List < additions.front().List)
                                        ? removals.front().List
                                        : additions.front().List;
        const std::span<const ListEdit> removed = TakeEditsOf(parent, removals);
        const std::span<const ListEdit> added = TakeEditsOf(parent, additions);
        std::vector<EntityHandle>& siblings = parent.IsValid() ? m_Children[parent] : m_Roots;
        EditSiblings(siblings, removed, added);
        if (parent.IsValid() && siblings.empty())
            m_Children.erase(parent);

        // The root's list is always open. A closed list shows only whether its parent has children.
        openListChanged = openListChanged || !parent.IsValid() ||
                          (HasRow(parent) && tree.IsExpanded(Editor::EncodeHierarchyTreeId(parent)));
        FlagRowAndAncestors(parent);
    }
    for (const EntityHandle& changed : m_ChangedRows)
        FlagRowAndAncestors(changed);

    // The tree reads a row when it binds it, so only the rows it holds now can be out of date.
    tree.CollectBoundIds(m_HeldIds);
    std::erase_if(m_HeldIds, [this](TreeId id) { return !ShowsAChange(Editor::DecodeHierarchyTreeId(id)); });
    MarkChangedBatch(m_HeldIds);
    if (openListChanged)
        MarkStructureChanged();
}

void HierarchyDataProvider::TakeFromLists(const EntityHandle& entity, const EntityHandle& parent, bool atRoot)
{
    if (atRoot)
        m_Removals.push_back({{}, entity});
    if (parent.IsValid())
        m_Removals.push_back({parent, entity});
}

void HierarchyDataProvider::PutInLists(const EntityHandle& entity)
{
    TrackedRow& row = m_Rows.find(entity)->second;
    row.AtRoot = !HasRow(row.Parent);
    if (row.AtRoot)
        m_Additions.push_back({{}, entity});
    if (row.Parent.IsValid())
        m_Additions.push_back({row.Parent, entity});
}

void HierarchyDataProvider::SetChildrenAtRoot(const EntityHandle& parent, bool atRoot)
{
    // The list does not hold this sync's edits yet: a child can be gone, or be placed under another parent by now.
    for (const EntityHandle& child : ChildrenOf(parent))
    {
        const auto row = m_Rows.find(child);
        if (row == m_Rows.end() || row->second.Parent != parent || row->second.AtRoot == atRoot)
            continue;
        row->second.AtRoot = atRoot;
        row->second.ChangedAt = m_SyncNumber;
        (atRoot ? m_Additions : m_Removals).push_back({{}, child});
    }
}

std::span<const HierarchyDataProvider::ListEdit> HierarchyDataProvider::TakeEditsOf(const EntityHandle& parent,
                                                                                    std::span<const ListEdit>& edits)
{
    const auto end = std::find_if(edits.begin(), edits.end(), [&parent](const ListEdit& edit) { return edit.List != parent; });
    const std::span<const ListEdit> taken = edits.first(static_cast<std::size_t>(end - edits.begin()));
    edits = edits.subspan(taken.size());
    return taken;
}

void HierarchyDataProvider::EditSiblings(std::vector<EntityHandle>& list, std::span<const ListEdit> removed,
                                         std::span<const ListEdit> added)
{
    if (!removed.empty())
        std::erase_if(list, [removed](const EntityHandle& sibling)
                      { return std::ranges::binary_search(removed, sibling, {}, &ListEdit::Entity); });
    if (added.empty())
        return;

    // An insert reads one key for each halving of the list, and a sort reads each key once.
    if (added.size() * std::bit_width(list.size()) >= list.size())
    {
        for (const ListEdit& edit : added)
            list.push_back(edit.Entity);
        SortGroup(list);
        return;
    }

    m_AddedScratch.clear();
    for (const ListEdit& edit : added)
        m_AddedScratch.push_back(edit.Entity);
    SortGroup(m_AddedScratch);
    // Merge from the back, so each sibling moves once.
    auto siblingsEnd = static_cast<std::ptrdiff_t>(list.size());
    list.resize(list.size() + m_AddedScratch.size());
    auto writeEnd = list.end();
    for (std::size_t left = m_AddedScratch.size(); left-- > 0;)
    {
        const auto place = std::lower_bound(list.begin(), list.begin() + siblingsEnd, KeyOf(m_AddedScratch[left]),
                                            [this](const EntityHandle& sibling, const SortKey& key)
                                            { return KeyLess(KeyOf(sibling), key); });
        writeEnd = std::move_backward(place, list.begin() + siblingsEnd, writeEnd);
        *--writeEnd = m_AddedScratch[left];
        siblingsEnd = place - list.begin();
    }
}

void HierarchyDataProvider::FlagRowAndAncestors(EntityHandle entity)
{
    for (auto row = m_Rows.find(entity); row != m_Rows.end() && row->second.FlaggedAt != m_SyncNumber;
         row = m_Rows.find(row->second.Parent))
        row->second.FlaggedAt = m_SyncNumber;
}

bool HierarchyDataProvider::ShowsAChange(EntityHandle entity) const
{
    const auto held = m_Rows.find(entity);
    if (held == m_Rows.end())
        return false;
    if (held->second.FlaggedAt == m_SyncNumber)
        return true;
    // A write of Parent can close a loop, so the walk has a bound.
    auto row = held;
    for (std::size_t depth = 0; depth < Components::kMaxHierarchyDepth && row != m_Rows.end(); ++depth)
    {
        if (row->second.ChangedAt == m_SyncNumber)
            return true;
        row = m_Rows.find(row->second.Parent);
    }
    return false;
}

#if !defined(NDEBUG) && !defined(GE_DEBUGFAST)
void HierarchyDataProvider::DebugVerifyAgainstRebuild() const
{
    HierarchyDataProvider rebuilt(m_World);
    rebuilt.m_SortMode = m_SortMode;
    rebuilt.m_SortDirection = m_SortDirection;
    rebuilt.Rebuild();
    const bool sameLabels = std::all_of(rebuilt.m_Rows.begin(), rebuilt.m_Rows.end(), [this](const auto& row)
                                        { return GetLabel(Editor::EncodeHierarchyTreeId(row.first)) == row.second.Label; });
    const bool same = m_Rows.size() == rebuilt.m_Rows.size() && m_Roots == rebuilt.m_Roots &&
                      m_Children == rebuilt.m_Children && sameLabels;
    if (!same)
        Logger::Log::Error("[Hierarchy] the synced rows differ from a rebuild");
    assert(same && "HierarchyDataProvider::Sync diverged from Rebuild");
}
#endif

void HierarchyDataProvider::SetGhostRows(std::vector<GhostRow> rows)
{
    if (rows.empty() && m_GhostChildren.empty())
        return;
    m_GhostChildren.clear();
    m_GhostLabels.clear();
    for (GhostRow& row : rows)
    {
        m_GhostChildren[row.ParentId].push_back(row.Id);
        m_GhostLabels.emplace(row.Id, std::move(row.Label));
    }
    MarkStructureChanged();
    MarkAllChanged();
}

int HierarchyDataProvider::GhostChildCount(TreeId parent) const
{
    const auto it = m_GhostChildren.find(parent);
    return it == m_GhostChildren.end() ? 0 : static_cast<int>(it->second.size());
}

std::span<const HierarchyDataProvider::EntityHandle> HierarchyDataProvider::ChildrenOf(const EntityHandle& entity) const
{
    const auto it = m_Children.find(entity);
    if (it == m_Children.end())
        return {};
    return it->second;
}

int HierarchyDataProvider::GetChildCount(TreeId parent) const
{
    if (parent == kRootId)
        return static_cast<int>(m_Roots.size()) + GhostChildCount(parent);
    if (Editor::IsGhostTreeId(parent))
        return GhostChildCount(parent);
    return static_cast<int>(ChildrenOf(Editor::DecodeHierarchyTreeId(parent)).size()) + GhostChildCount(parent);
}

TreeId HierarchyDataProvider::GetChildId(TreeId parent, int index) const
{
    // Ghost rows sort after the live children of the same parent: a deleted
    // sibling should not displace the entities that are still there.
    const auto ghostAt = [this, parent](int ghostIndex) -> TreeId
    {
        const auto it = m_GhostChildren.find(parent);
        if (it == m_GhostChildren.end() || ghostIndex < 0 ||
            ghostIndex >= static_cast<int>(it->second.size()))
            return 0;
        return it->second[static_cast<size_t>(ghostIndex)];
    };

    if (parent == kRootId)
    {
        const int rootCount = static_cast<int>(m_Roots.size());
        if (index >= 0 && index < rootCount)
            return Editor::EncodeHierarchyTreeId(m_Roots[static_cast<size_t>(index)]);
        return ghostAt(index - rootCount);
    }
    if (Editor::IsGhostTreeId(parent))
        return ghostAt(index);
    const std::span<const EntityHandle> children = ChildrenOf(Editor::DecodeHierarchyTreeId(parent));
    const int entityCount = static_cast<int>(children.size());
    if (index >= 0 && index < entityCount)
        return Editor::EncodeHierarchyTreeId(children[static_cast<size_t>(index)]);
    return ghostAt(index - entityCount);
}

const char* HierarchyDataProvider::GetLabel(TreeId id) const
{
    if (Editor::IsGhostTreeId(id))
    {
        const auto ghost = m_GhostLabels.find(id);
        return ghost != m_GhostLabels.end() ? ghost->second.c_str() : "";
    }
    const auto row = m_Rows.find(Editor::DecodeHierarchyTreeId(id));
    return row != m_Rows.end() ? row->second.Label.c_str() : "";
}

bool HierarchyDataProvider::IsExpandable(TreeId id) const
{
    if (id == kRootId)
        return true;
    if (Editor::IsGhostTreeId(id))
        return GhostChildCount(id) > 0;
    return !ChildrenOf(Editor::DecodeHierarchyTreeId(id)).empty() || GhostChildCount(id) > 0;
}

void HierarchyDataProvider::SetNameKey(const EntityHandle& entity, SortKey& key) const
{
    if (const auto* name = m_World->GetComponent<Components::Name>(entity); name && name->value[0])
    {
        key.NameKey = ToLowerAscii(name->View());
        return;
    }
    key.NameKey = ToLowerAscii(Editor::kEntityIdLabelPrefix);
    key.Unnamed = true;
}

int HierarchyDataProvider::TypeRankOf(const EntityHandle& h) const
{
    // Lower rank sorts first in ascending order. Groups roughly by how "structural" the
    // entity is in the scene.
    if (m_World->GetComponent<Components::Camera>(h))
        return 0;
    if (m_World->GetComponent<Components::Light>(h))
        return 1;
    if (m_World->GetComponent<Components::Skybox>(h))
        return 2;
    if (m_World->GetComponent<Components::Terrain>(h))
        return 3;
    if (m_World->GetComponent<Components::ParticleEmitter3D>(h))
        return 4;
    if (m_World->GetComponent<Components::MeshRenderer>(h))
        return 5;
    return 6; // Empty / other
}

HierarchyDataProvider::SortKey HierarchyDataProvider::KeyOf(const EntityHandle& entity) const
{
    SortKey key;
    key.Entity = entity;
    switch (m_SortMode)
    {
    case HierarchySortMode::Alphabetical:
        SetNameKey(entity, key);
        break;
    case HierarchySortMode::Type:
        key.TypeRank = TypeRankOf(entity);
        SetNameKey(entity, key);
        break;
    case HierarchySortMode::Custom:
    default:
        key.Order = Components::PlaceAmongSiblings(m_World->GetComponent<Components::HierarchyOrder>(entity));
        break;
    }
    return key;
}

bool HierarchyDataProvider::KeyLess(const SortKey& a, const SortKey& b) const
{
    return (m_SortDirection == HierarchySortDirection::Descending) ? KeyLessAsc(b, a) : KeyLessAsc(a, b);
}

bool HierarchyDataProvider::KeyLessAsc(const SortKey& a, const SortKey& b) const
{
    switch (m_SortMode)
    {
    case HierarchySortMode::Type:
        if (a.TypeRank != b.TypeRank)
            return a.TypeRank < b.TypeRank;
        [[fallthrough]];
    case HierarchySortMode::Alphabetical:
        if (a.NameKey != b.NameKey)
            return a.NameKey < b.NameKey;
        if (a.Unnamed != b.Unnamed)
            return a.Unnamed;
        // Rows with no name sort by index as a number; two live entities never share an index.
        if (a.Unnamed && a.Entity.Index != b.Entity.Index)
            return a.Entity.Index < b.Entity.Index;
        return a.Entity < b.Entity;
    case HierarchySortMode::Custom:
    default:
        if (a.Order != b.Order)
            return a.Order < b.Order;
        return a.Entity < b.Entity;
    }
}

void HierarchyDataProvider::SortGroup(std::vector<EntityHandle>& group)
{
    if (group.size() < 2)
        return;
    m_SortScratch.clear();
    m_SortScratch.reserve(group.size());
    for (const EntityHandle& e : group)
        m_SortScratch.push_back(SortScratchEntry{e, KeyOf(e)});
    std::sort(m_SortScratch.begin(), m_SortScratch.end(),
              [this](const SortScratchEntry& a, const SortScratchEntry& b)
              { return KeyLess(a.Key, b.Key); });
    for (size_t i = 0; i < group.size(); ++i)
        group[i] = m_SortScratch[i].Handle;
}

} // namespace GameEngine
