#pragma once

#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Types/Types.h"

#include <algorithm>
#include <optional>
#include <shared_mutex>
#include <vector>

namespace GameEngine::ECS {

struct RelationIndexTestAccess;

// ----------------------------------------------------------------------------
// RelationIndex
//
// Caches `target -> [sources...]` for a component that points from a source
// entity to a target entity. Lookup is O(children-of-target) instead of
// O(entities-with-component) as in the naive scan.
//
// Freshness: a GetSources() sees every row of `Component` added or removed and every write to it granted before
// the read. A rebuild asks memory only for a new target or a list that grows. A write through a pointer granted
// before the last read shows at the next rebuild; Invalidate() forces one.
//
// Usage:
//   struct ParentOf {};                  // relation tag (empty struct)
//   using ParentIndex = RelationIndex<ParentOf, Components::Parent, &Components::Parent::Entity>;
//
//   ParentIndex idx;
//   const auto* children = idx.GetSources(world, targetEntity);
//   if (children) for (auto c : *children) { ... }
//
// Thread safety:
// - Multiple readers may call GetSources concurrently.
// - Rebuild acquires an internal unique mutex; only one thread rebuilds at a
//   time. The caller of GetSources must have a coherent view of `world`
//   (i.e. no structural mutation and no write to `Component` in parallel, and with
//   GE_ECS_CHANGE_FILTER=0 no write grant to any component: each can rebuild or move
//   the lists another reader holds) — same contract as iterating a Query manually.
// - The index keeps a Query on the World it read last and tells Worlds apart by
//   GetWorldId(), so one index can read one World after another with no Invalidate().
//
// Component hooks (they run under the World's lock):
// - A read in a hook never returns (the hook's thread holds that lock) when the last
//   read of the index was not of this World, or the structure changed after that read.
// - Else a Set hook gets the current lists. A hook that an add fires (Add, or the Set
//   after it) gets them too, also after Invalidate(), but a row that the add put into
//   a new archetype is missing until the add ends.
// ----------------------------------------------------------------------------

template <class RelationTag, class Component, EntityHandle Component::*TargetMember>
class RelationIndex {
  public:
    // Returns the list of source entities (children) for `target`, rebuilding
    // the index first if the rows that hold `Component` changed (see Freshness).
    // Returns nullptr if `target` has no sources. The list holds until the next read that rebuilds.
    const std::vector<EntityHandle>* GetSources(World& world, EntityHandle target) {
        EnsureFresh(world);
        std::shared_lock read(m_Mutex);
        auto it = m_ChildrenByTarget.find(target);
        // A rebuild keeps an empty list for reuse: it is not a source list.
        return it != m_ChildrenByTarget.end() && !it->second.empty() ? &it->second : nullptr;
    }

    // Count entities that point at `target`. Cheaper than fetching the vector
    // when the caller only needs the size.
    std::size_t CountSources(World& world, EntityHandle target) {
        const auto* v = GetSources(world, target);
        return v ? v->size() : 0u;
    }

    // The rows that held `Component` at the last check. The lists hold at most this many sources in all.
    std::size_t RowCount() const {
        std::shared_lock read(m_Mutex);
        return m_RowCount;
    }

    // Force a rebuild at the next GetSources. The lists and the kept query stay for that rebuild.
    void Invalidate() {
        std::unique_lock write(m_Mutex);
        m_CachedVersion = kUninitialized;
    }

  private:
    using RowQuery = Query<Read<Component>>;

    static constexpr std::size_t kUninitialized = ~std::size_t{0};

    // True when no structural change and no write grant happened in this World since the last check.
    bool IsChecked(const World& world) const {
        return m_WorldId == world.GetWorldId() && m_CachedVersion == world.GetStructuralChangeVersion() &&
               m_ValueGate.LastRunVersion == world.GetGlobalSystemVersion();
    }

    void EnsureFresh(World& world) {
        {
            std::shared_lock read(m_Mutex);
            if (IsChecked(world)) return; // hot path
        }
        // Slow path — check, and rebuild if needed, under the unique lock.
        std::unique_lock write(m_Mutex);
        // Re-check: another thread may have checked while we waited.
        if (IsChecked(world)) return;
        const std::size_t worldVersion = world.GetStructuralChangeVersion();
        const uint64_t entrySample = world.GetGlobalSystemVersion();
        RowQuery& rows = RowsOf(world);
        if (worldVersion == m_CachedVersion) {
            CheckValueWrites(rows);
        } else {
            CheckRows(rows, worldVersion);
            // Only a structural change since the query's last check makes it read the match list under the World's lock.
            if (worldVersion != m_RowsVersion) m_RowGate.LastRunVersion = entrySample;
        }
        m_RowsVersion = worldVersion;
        m_ValueGate.LastRunVersion = entrySample;
    }

    // The kept query reuses its archetype list while the structural version stands, so it takes no World lock then.
    // A World with another id gets a new query: a World made at the address of a destroyed one does not read its list.
    RowQuery& RowsOf(World& world) {
        if (m_WorldId != world.GetWorldId()) {
            m_Rows.emplace(&world);
            m_Rows->IncludeDisabled();
            m_WorldId = world.GetWorldId();
            m_CachedVersion = kUninitialized;
            m_RowsVersion = kUninitialized;
        }
        return *m_Rows;
    }

    // No structural change since the last check: no row came or went, so only a stamp of `Component` shows a write.
    void CheckValueWrites(RowQuery& rows) {
        if (!ChangeFilter::Enabled() || rows.template ColumnChangedSince<Component>(m_ValueGate)) Rebuild(rows);
    }

    // A source row is added or moved only into a chunk that is stamped in full, and a removal lowers the row count.
    // The stamps are read from the last check that read the match list under the lock: a check in a hook cannot.
    void CheckRows(RowQuery& rows, std::size_t worldVersion) {
        const std::size_t rowCount = rows.Count();
        if (m_CachedVersion == kUninitialized || !ChangeFilter::Enabled() || rowCount != m_RowCount ||
            rows.template ColumnChangedSince<Component>(m_RowGate))
            Rebuild(rows);
        m_CachedVersion = worldVersion;
        m_RowCount = rowCount;
    }

    void Rebuild(RowQuery& rows) {
        ++m_RebuildCount;
        // Clear the lists in place: a target that keeps its sources asks no memory.
        for (auto& [target, sources] : m_ChildrenByTarget) sources.clear();
        // A relation is a fact about the world, not a fact about what is
        // running: a disabled entity still has the parent it was authored with.
        rows.Each([this](EntityHandle e, const Component& c) {
            EntityHandle target = c.*TargetMember;
            if (target.IsValid()) {
                m_ChildrenByTarget[target].push_back(e);
            }
        });
        PruneEmptyLists();
    }

    // Free the empty lists when they outnumber the lists in use, so dead targets do not hold memory.
    void PruneEmptyLists() {
        const std::size_t emptyCount = static_cast<std::size_t>(std::count_if(
            m_ChildrenByTarget.begin(), m_ChildrenByTarget.end(),
            [](const auto& entry) { return entry.second.empty(); }));
        if (emptyCount * 2 <= m_ChildrenByTarget.size()) return;
        std::erase_if(m_ChildrenByTarget, [](const auto& entry) { return entry.second.empty(); });
    }

    mutable std::shared_mutex m_Mutex;
    // A list's address holds only until the next rebuild, as GetSources says, so the flat map may move it.
    FastHashMap<EntityHandle, std::vector<EntityHandle>, EntityHandleHash> m_ChildrenByTarget;
    // World ids start at 1.
    std::uint64_t m_WorldId = 0;
    std::optional<RowQuery> m_Rows;
    std::size_t m_CachedVersion = kUninitialized;
    // The structural version at the kept query's last check.
    std::size_t m_RowsVersion = kUninitialized;
    // Rows that hold `Component`; the entry sample at the last check that read the match list under the lock.
    std::size_t m_RowCount = 0;
    ChangeGate m_RowGate;
    // The entry sample of the last check.
    ChangeGate m_ValueGate;
    // The tests read it through RelationIndexTestAccess.
    std::size_t m_RebuildCount = 0;
    friend struct RelationIndexTestAccess;
};

} // namespace GameEngine::ECS
