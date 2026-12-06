#include "Editor/Hierarchy/HierarchyDataProvider.h"

#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/Skybox.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneViewHidden.h"
#include "Components/Terrain/Terrain.h"
#include "Core/CpuProfiler.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Logger/Logger.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "Types/FlatSet.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>

namespace GameEngine
{

bool HierarchyDataProvider::IsListed(const World& world, const EntityHandle& e)
{
    return !world.HasComponent<Components::PhysicsWorldSettingsComponent>(e) &&
           !world.HasComponent<Components::RuntimeOnlyEntity>(e);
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

void HierarchyDataProvider::Rebuild()
{
    GE_CPU_PROFILE_SCOPE("HierarchyDataProvider.Rebuild");
    m_Roots.clear();
    m_Children.clear();
    m_TrackedRows.clear();
    m_PendingResortParents.clear(); // a full rebuild resorts everything; drop stale deferrals
    if (!m_World)
    {
        m_Labels.clear();
        return;
    }
    // m_Labels is intentionally retained across rebuilds: strings are reused in place
    // below (assign keeps each buffer) and stale entries are pruned at the end.

    // Collect alive entities from the World's canonical metadata.
    // This avoids observing transient archetype-move states and eliminates the need for
    // defensive de-duplication when components are added/removed immediately.
    m_World->GetAliveEntitiesSnapshot(m_SnapshotScratch);

    // Keep the listed entities in the snapshot, and track the others with no row. Each write goes
    // to a slot at or before the one read.
    std::size_t listedCount = 0;
    for (const EntityHandle e : m_SnapshotScratch)
    {
        if (IsListed(*m_World, e))
            m_SnapshotScratch[listedCount++] = e;
        else
            TrackUnlisted(e);
    }
    m_SnapshotScratch.resize(listedCount);

    // Stable pre-sort by TreeId (Encode). The decorate-sort below (SortGroup) applies a
    // total order with an id tie-break, so this only fixes the flatten-path order
    // deterministically; final sibling order is fully determined by SortGroup.
    std::sort(m_SnapshotScratch.begin(), m_SnapshotScratch.end(), [](const EntityHandle& a, const EntityHandle& b)
              { return Editor::EncodeHierarchyTreeId(a) < Editor::EncodeHierarchyTreeId(b); });

    // Build membership set (use the same packed representation as TreeId). The snapshot is
    // sorted by key, so each insert appends.
    FlatSet<uint32_t> alive;
    alive.Reserve(m_SnapshotScratch.size());
    for (const EntityHandle& e : m_SnapshotScratch)
        alive.Insert(static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e)));

    // Build adjacency from Parent component
    bool anyParent = false;
    for (auto& e : m_SnapshotScratch)
    {
        ECS::Entity ent(m_World, e);
        if (auto* p = ent.Get<Parent>())
        {
            anyParent = true;

            // Key children by the same packed representation we expose via TreeId
            TreeId parentKey = Editor::EncodeHierarchyTreeId(p->Entity);
            if (p->Entity.IsValid() && alive.Contains(static_cast<uint32_t>(parentKey)))
            {
                m_Children[static_cast<uint32_t>(parentKey)].push_back(e);
            }
            else
            {
                m_Roots.push_back(e);
            }
        }
        else
        {
            m_Roots.push_back(e);
        }
    }

    // No Parent anywhere: show every entity as a root (still ordered by HierarchyOrder below).
    if (!anyParent)
    {
        m_Children.clear();
        m_Roots = m_SnapshotScratch;
    }

    // Sibling order: either scene-authored (HierarchyOrder) or overridden by the
    // view-only sort mode configured on the panel. The decorate-sort keys and comparator
    // (KeyOf / KeyLess, via SortGroup) are the SAME ones the incremental sorted-inserts
    // use — comparator parity is the correctness crux, so both paths share one helper.
    SortGroup(m_Roots);
    for (auto& kv : m_Children)
        SortGroup(kv.second);

    // Labels: prefer Name component if present, fall back to entity id. Reuse the existing
    // label strings across rebuilds (assign into the slot keeps its buffer) and prune
    // entries whose entity is no longer alive, so a rebuild does not free and reallocate one
    // string per entity every time.
    for (const EntityHandle& e : m_SnapshotScratch)
        BuildLabel(e);
    for (auto it = m_Labels.begin(); it != m_Labels.end();)
    {
        if (!alive.Contains(static_cast<uint32_t>(it->first)))
            it = m_Labels.erase(it);
        else
            ++it;
    }

    // Seed the incremental position index from the freshly-built adjacency so the per-entity
    // ops and the identity diff have correct bookkeeping to mutate.
    SeedTrackedRows();

    MarkAllChanged();
}

std::uint64_t HierarchyDataProvider::RowComponentsOf(const EntityHandle& e)
{
    const ECS::Archetype* archetype = m_World ? m_World->GetEntityArchetype(e) : nullptr;
    if (!archetype)
        return 0;
    const ECS::ComponentSignature& signature = archetype->GetSignature();
    if (const auto known = m_RowComponentsBySignature.find(signature); known != m_RowComponentsBySignature.end())
        return known->second;

    const ECS::ComponentTypeId eyeHidden = ECS::GetComponentTypeId<Components::SceneViewHidden>();
    const ECS::ComponentTypeId eyeHiddenByParent = ECS::GetComponentTypeId<Components::SceneViewHiddenInHierarchy>();
    std::uint64_t sum = 0;
    for (const ECS::ComponentTypeId typeId : signature.GetComponents())
    {
        if (typeId == eyeHidden || typeId == eyeHiddenByParent || ECS::ComponentRegistry::IsEnableStateTag(typeId))
            continue;
        sum += Hashing::SplitMix64(typeId);
    }
    m_RowComponentsBySignature.emplace(signature, sum);
    return sum;
}

HierarchyDataProvider::DiffOutcome HierarchyDataProvider::ApplyIdentityDiff()
{
    GE_CPU_PROFILE_SCOPE("HierarchyDataProvider.ApplyIdentityDiff");
    DiffOutcome out;
    if (!m_World)
        return out;

    m_World->GetAliveEntitiesSnapshot(m_SnapshotScratch);

    // created = live listed entities not yet tracked; a new entity that IsListed refuses is tracked
    // here with no row. Each tracked entity that is alive gets this diff's number and its
    // RowComponentsOf compared. An unlisted entity whose components changed is read again.
    ++m_DiffNumber;
    m_DiffCreated.clear();
    for (const EntityHandle& e : m_SnapshotScratch)
    {
        const auto tracked = m_TrackedRows.find(static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e)));
        if (tracked == m_TrackedRows.end())
        {
            if (IsListed(*m_World, e))
                m_DiffCreated.push_back(e);
            else
                TrackUnlisted(e);
            continue;
        }
        TrackedRow& row = tracked->second;
        row.SeenAtDiff = m_DiffNumber;
        const std::uint64_t now = RowComponentsOf(e);
        if (row.Components == now)
            continue;
        row.Components = now;
        if (row.Listed)
            out.AnyRowComponentsChange = true;
        else if (IsListed(*m_World, e))
        {
            m_TrackedRows.erase(tracked);
            m_DiffCreated.push_back(e);
        }
    }

    // destroyed = tracked rows this diff did not find alive; an unlisted one is only erased.
    // Removed handles are IDs only — never dereferenced (ApplyDestroyed works purely on provider state).
    m_DiffDestroyed.clear();
    for (auto it = m_TrackedRows.begin(); it != m_TrackedRows.end();)
    {
        if (it->second.SeenAtDiff == m_DiffNumber)
            ++it;
        else if (!it->second.Listed)
            it = m_TrackedRows.erase(it);
        else
        {
            m_DiffDestroyed.push_back(Editor::DecodeHierarchyTreeId(static_cast<TreeId>(it->first)));
            ++it;
        }
    }

    out.AnyMembershipChange = !m_DiffCreated.empty() || !m_DiffDestroyed.empty();
    out.AnyDestroyed = !m_DiffDestroyed.empty();

    // F1: bail to a full Rebuild for large deltas (mass spawn/despawn). The tree's rows are unchanged
    // up to here, and Rebuild clears m_TrackedRows, so nothing to unwind.
    if (m_DiffCreated.size() + m_DiffDestroyed.size() > kIncrementalDeltaMax)
    {
        out.Escalate = true;
        return out;
    }

    for (const EntityHandle& e : m_DiffDestroyed)
        ApplyDestroyed(e);
    for (const EntityHandle& e : m_DiffCreated)
        ApplyCreated(e);
    // Intra-batch parent adoption: a child created before its (also-new) parent was
    // rooted during ApplyCreated because the parent wasn't tracked yet. Now that the
    // whole created set is present, re-home any such child. ApplyReparented no-ops when
    // placement is already correct, so pre-existing correctly-placed creates cost nothing.
    for (const EntityHandle& e : m_DiffCreated)
        ApplyReparented(e);

    return out;
}

void HierarchyDataProvider::ApplyCreated(const EntityHandle& e)
{
    if (!m_World || !e.IsValid())
        return;
    const uint32_t childKey = static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e));
    if (m_TrackedRows.contains(childKey))
        return; // already tracked (C6 / re-delivered)

    if (!IsListed(*m_World, e))
    {
        TrackUnlisted(e);
        return;
    }

    const TreeId parentKey = DesiredParentKey(e);
    if (parentKey == kRootId)
        SortedInsert(m_Roots, e);
    else
        SortedInsert(m_Children[static_cast<uint32_t>(parentKey)], e);
    m_TrackedRows[childKey] = TrackedRow{parentKey, RowComponentsOf(e), OrderOf(e), m_DiffNumber};
    BuildLabel(e);
    MarkStructureChanged();
}

void HierarchyDataProvider::TrackUnlisted(const EntityHandle& e)
{
    TrackedRow row{kRootId, RowComponentsOf(e), 0, m_DiffNumber};
    row.Listed = false;
    m_TrackedRows[static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e))] = row;
}

void HierarchyDataProvider::ApplyDestroyed(const EntityHandle& e)
{
    const uint32_t childKey = static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e));
    auto itPos = m_TrackedRows.find(childKey);
    if (itPos == m_TrackedRows.end())
        return; // not tracked — idempotent
    if (!itPos->second.Listed)
    {
        m_TrackedRows.erase(itPos);
        return;
    }
    const TreeId storedParent = itPos->second.ParentKey; // copy: the map may rehash below

    // Remove from its own sibling list.
    RemoveFromSiblingList(storedParent, e);

    // Re-root its children: dangling Parent ⇒ root (matches Rebuild's alive-check). Their
    // Parent components still point at the dead handle — identical to today's post-rebuild
    // state.
    auto childrenIt = m_Children.find(childKey);
    if (childrenIt != m_Children.end())
    {
        std::vector<EntityHandle> orphans = std::move(childrenIt->second);
        m_Children.erase(childrenIt);
        for (const EntityHandle& c : orphans)
        {
            SortedInsert(m_Roots, c);
            m_TrackedRows[static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(c))].ParentKey = kRootId;
        }
    }

    m_TrackedRows.erase(childKey);
    m_Labels.erase(Editor::EncodeHierarchyTreeId(e));
    MarkStructureChanged();
}

bool HierarchyDataProvider::ApplyReparented(const EntityHandle& e)
{
    if (!m_World)
        return false;
    const uint32_t childKey = static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e));
    auto itPos = m_TrackedRows.find(childKey);
    if (itPos == m_TrackedRows.end() || !itPos->second.Listed)
        return false; // destroyed / hidden / never tracked — idempotent no-op
    const TreeId storedParent = itPos->second.ParentKey;
    const TreeId desiredParent = DesiredParentKey(e); // absent Parent ⇒ root (Removed<Parent>)
    if (desiredParent == storedParent)
        return false;

    RemoveFromSiblingList(storedParent, e);
    if (desiredParent == kRootId)
        SortedInsert(m_Roots, e);
    else
        SortedInsert(m_Children[static_cast<uint32_t>(desiredParent)], e);
    itPos->second.ParentKey = desiredParent;
    MarkStructureChanged();
    return true;
}

void HierarchyDataProvider::ApplyRenamed(const EntityHandle& e)
{
    if (!m_World)
        return;
    const uint32_t childKey = static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e));
    auto itPos = m_TrackedRows.find(childKey);
    if (itPos == m_TrackedRows.end() || !itPos->second.Listed)
        return; // no row — idempotent

    const TreeId tid = Editor::EncodeHierarchyTreeId(e);
    ComputeLabel(e, m_LabelScratch);
    auto lit = m_Labels.find(tid);
    const bool changed = (lit == m_Labels.end()) || (lit->second != m_LabelScratch);
    if (!changed)
        return; // F2: no actual label change (filters the chunk-stamp over-report)
    if (lit != m_Labels.end())
        lit->second = m_LabelScratch;
    else
        m_Labels.emplace(tid, m_LabelScratch);

    if (m_SortMode == HierarchySortMode::Custom)
    {
        MarkChanged(tid); // name-independent order: paint-only rebind
        return;
    }
    // Name-sensitive sort: defer the resort of the touched sibling list (coalesced across all
    // renames this Update by FlushPendingResorts — many renames into one list resort once).
    m_PendingResortParents.insert(itPos->second.ParentKey);
    MarkStructureChanged();
}

void HierarchyDataProvider::FlushPendingResorts()
{
    if (m_PendingResortParents.empty())
        return;
    for (TreeId parentKey : m_PendingResortParents)
    {
        if (parentKey == kRootId)
            SortGroup(m_Roots);
        else if (auto cit = m_Children.find(static_cast<uint32_t>(parentKey)); cit != m_Children.end())
            SortGroup(cit->second);
    }
    m_PendingResortParents.clear();
}

#if !defined(NDEBUG) && !defined(GE_DEBUGFAST)
void HierarchyDataProvider::DebugVerifyAgainstRebuild()
{
    std::vector<EntityHandle> incRoots = m_Roots;
    FastHashMap<uint32_t, std::vector<EntityHandle>> incChildren = m_Children;
    FastHashMap<TreeId, std::string> incLabels = m_Labels;
    FastHashMap<uint32_t, TrackedRow> incTrackedRows = m_TrackedRows;

    Rebuild(); // authoritative; overwrites members

    const bool ok = (incRoots == m_Roots) && (incChildren == m_Children) && (incLabels == m_Labels);
    if (!ok)
    {
        Logger::Log::Error("[Hierarchy] incremental sync diverged from a fresh Rebuild");
        assert(false && "HierarchyDataProvider incremental sync diverged from Rebuild");
    }

    m_Roots = std::move(incRoots);
    m_Children = std::move(incChildren);
    m_Labels = std::move(incLabels);
    m_TrackedRows = std::move(incTrackedRows);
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
    const auto it = m_Children.find(static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(entity)));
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
    const auto pid = static_cast<uint32_t>(parent);
    auto it = m_Children.find(pid);
    const int entityCount = it == m_Children.end() ? 0 : static_cast<int>(it->second.size());
    return entityCount + GhostChildCount(parent);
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
    const auto pid = static_cast<uint32_t>(parent);
    auto it = m_Children.find(pid);
    const int entityCount = it == m_Children.end() ? 0 : static_cast<int>(it->second.size());
    if (index >= 0 && index < entityCount)
        return Editor::EncodeHierarchyTreeId(it->second[static_cast<size_t>(index)]);
    return ghostAt(index - entityCount);
}

const char* HierarchyDataProvider::GetLabel(TreeId id) const
{
    if (Editor::IsGhostTreeId(id))
    {
        const auto ghost = m_GhostLabels.find(id);
        return ghost != m_GhostLabels.end() ? ghost->second.c_str() : "";
    }
    auto it = m_Labels.find(id);
    if (it != m_Labels.end())
        return it->second.c_str();
    return "";
}

bool HierarchyDataProvider::IsExpandable(TreeId id) const
{
    if (id == kRootId)
        return true;
    if (Editor::IsGhostTreeId(id))
        return GhostChildCount(id) > 0;
    const auto pid = static_cast<uint32_t>(id);
    auto it = m_Children.find(pid);
    if (it != m_Children.end() && !it->second.empty())
        return true;
    return GhostChildCount(id) > 0;
}

std::int32_t HierarchyDataProvider::OrderOf(const EntityHandle& h) const
{
    if (auto* o = m_World->GetComponent<Components::HierarchyOrder>(h))
        return o->order;
    return 0;
}

bool HierarchyDataProvider::OrderMoved(const EntityHandle& e) const
{
    if (!m_World)
        return false;
    const auto tracked = m_TrackedRows.find(static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(e)));
    return tracked != m_TrackedRows.end() && tracked->second.Listed && tracked->second.Order != OrderOf(e);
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
        key.Order = OrderOf(entity);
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

void HierarchyDataProvider::SortedInsert(std::vector<EntityHandle>& list, const EntityHandle& e)
{
    const SortKey key = KeyOf(e);
    auto pos = std::lower_bound(list.begin(), list.end(), key,
                                [this](const EntityHandle& a, const SortKey& k)
                                { return KeyLess(KeyOf(a), k); });
    list.insert(pos, e);
}

void HierarchyDataProvider::RemoveFromSiblingList(TreeId storedParent, const EntityHandle& e)
{
    if (storedParent == kRootId)
    {
        auto it = std::find(m_Roots.begin(), m_Roots.end(), e);
        if (it != m_Roots.end())
            m_Roots.erase(it);
        return;
    }
    auto cit = m_Children.find(static_cast<uint32_t>(storedParent));
    if (cit == m_Children.end())
        return;
    auto& list = cit->second;
    auto it = std::find(list.begin(), list.end(), e);
    if (it != list.end())
        list.erase(it);
    if (list.empty())
        m_Children.erase(cit);
}

TreeId HierarchyDataProvider::DesiredParentKey(const EntityHandle& e) const
{
    if (auto* p = m_World->GetComponent<Components::Parent>(e); p && p->Entity.IsValid())
    {
        const uint32_t pk = static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(p->Entity));
        if (const auto parent = m_TrackedRows.find(pk); parent != m_TrackedRows.end() && parent->second.Listed)
            return static_cast<TreeId>(pk);
    }
    return kRootId;
}

void HierarchyDataProvider::ComputeLabel(const EntityHandle& e, std::string& out) const
{
    if (auto* name = m_World->GetComponent<Components::Name>(e); name && name->value[0])
        out.assign(name->View());
    else
        out = Editor::EntityIdLabel(e);
}

void HierarchyDataProvider::SeedTrackedRows()
{
    // Reserve for the total tracked entity count (roots + all children == the hide-filtered
    // snapshot), not m_Children.size() which is the parent-bucket count.
    m_TrackedRows.reserve(m_TrackedRows.size() + m_SnapshotScratch.size());
    for (const EntityHandle& r : m_Roots)
        m_TrackedRows[static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(r))] = TrackedRow{kRootId, RowComponentsOf(r), OrderOf(r), m_DiffNumber};
    for (const auto& [parentKey, children] : m_Children)
        for (const EntityHandle& c : children)
            m_TrackedRows[static_cast<uint32_t>(Editor::EncodeHierarchyTreeId(c))] =
                TrackedRow{static_cast<TreeId>(parentKey), RowComponentsOf(c), OrderOf(c), m_DiffNumber};
}

} // namespace GameEngine
