#pragma once

#include "Components/Hierarchy.h"
#include "ECS/Entity.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Editor/Hierarchy/HierarchyRowReader.h"
#include "Panels/HierarchyPanel.h"
#include "Types/Types.h"
#include "UI/Controls/TreeView.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{

// The Hierarchy's row model: one root row, the scene's entities under it by their Parent, sibling order
// by the panel's sort mode. Rebuild builds it whole; Sync applies only what changed in the world since.
class HierarchyDataProvider final : public TreeChangeTrackingProvider
{
  public:
    using EntityHandle = ECS::EntityHandle;
    using World = ECS::World;
    using Parent = Components::Parent;

    // The tree id of the single root row; every top-level entity is its child.
    static constexpr TreeId kRootId = Editor::kHierarchyRootTreeId;

    // Whether the Hierarchy lists `e` (Editor::HierarchyLists).
    static bool IsListed(const World& world, const EntityHandle& e);

    // `e` when the Hierarchy lists it, else its nearest listed ancestor; invalid when no row stands for it.
    static EntityHandle ListedSelfOrAncestor(const World& world, EntityHandle e);

    // Writes to `ids` one row per picked entity, and the owner's row once for its generated picks.
    // Returns the row of the first pick that has a row, or 0 when no pick has one.
    static TreeId ListedRowIds(const World& world, std::span<const EntityHandle> picks, std::vector<TreeId>& ids);

    explicit HierarchyDataProvider(World* world)
        : m_World(world) {}

    void SetWorld(World* world);

    // A new sort mode or direction builds the rows again at the next Sync.
    void SetSortMode(HierarchySortMode mode);
    void SetSortDirection(HierarchySortDirection direction);

    // What a Sync found.
    struct SyncResult
    {
        bool Rebuilt = false; // every row was built: the first Sync, another world, World::Clear, a new sort mode
        std::size_t RowsAdded = 0;
        std::size_t RowsLost = 0;    // the entity died, or the Hierarchy does not list it any more
        std::size_t RowsChanged = 0; // the row's name, place or components differ
        // Rows that were there before and that were compared field by field. The row of an entity that got or
        // lost any component is one of them, also when the row does not differ.
        std::size_t RowsCompared = 0;
        std::size_t RowsTested = 0; // the rows of the stamped chunks, tested to find the ones to compare

        bool AnyRowDiffers() const { return Rebuilt || RowsAdded + RowsLost + RowsChanged > 0; }
    };

    // Brings the rows up to date with the world, at a cost by the rows that changed. The result equals Rebuild's.
    // Marks the rows that changed and that `tree` holds, and a structural change only when `tree` shows a list
    // that changed: rows that nobody sees cost no repaint and no walk of the tree's open rows.
    SyncResult Sync(const TreeView& tree);

    // Builds every row again.
    void Rebuild();

// Debug-config-only parity check. `!defined(NDEBUG)` catches unoptimized debug builds on every
// compiler (incl. macOS/clang Debug where the MSVC-ism `_DEBUG` is unset); `!defined(GE_DEBUGFAST)`
// then excludes this engine's DebugFast config, which seeds Debug flags (so NDEBUG is unset there
// too) but is the daily-driver perf config that must NOT pay a per-frame Rebuild. Release defines
// NDEBUG and is excluded by the first clause.
#if !defined(NDEBUG) && !defined(GE_DEBUGFAST)
    // Asserts that the rows equal those of a new provider's Rebuild.
    void DebugVerifyAgainstRebuild() const;
#endif

    // Baseline-only rows, injected by the VCS controller. The provider stores
    // and orders them but knows nothing about version control.
    struct GhostRow
    {
        TreeId Id = 0;
        TreeId ParentId = kRootId;
        std::string Label;
    };

    void SetGhostRows(std::vector<GhostRow> rows);

    int GhostChildCount(TreeId parent) const;

    // Whether `entity` has a row.
    bool HasRow(const EntityHandle& entity) const { return m_Rows.contains(entity); }

    // The entity's children in the order the tree lists them; empty when it has none.
    std::span<const EntityHandle> ChildrenOf(const EntityHandle& entity) const;

    // ITreeDataProvider
    int GetRootCount() const override { return 1; }
    TreeId GetRootId(int) const override { return kRootId; }
    int GetChildCount(TreeId parent) const override;
    TreeId GetChildId(TreeId parent, int index) const override;
    const char* GetLabel(TreeId id) const override;
    bool IsExpandable(TreeId id) const override;

  private:
    // A tracked entity's row: what it shows and what placed it.
    struct TrackedRow
    {
        std::string Label;
        EntityHandle Parent{};        // the parent the entity names; its children list is m_Children[Parent]
        std::uint64_t Components = 0; // HierarchyRowReader::Row::Components
        std::int64_t Order = 0;       // Components::PlaceAmongSiblings
        std::uint32_t FlaggedAt = 0; // the last sync that changed the row or one below it
        std::uint32_t ChangedAt = 0; // the last sync that changed the row or took it to or from the root
        bool Named = false;
        bool AtRoot = false; // listed under the root row: it names no parent, or one that has no row
    };

    // Decorated sort key for one entity under the active sort mode. Only the field(s) the mode
    // needs are filled; KeyLess reads only those. Rebuild's sort and Sync's inserts share it, so the
    // two cannot order a list differently.
    struct SortKey
    {
        EntityHandle Entity{};   // unique tie-break: makes KeyLess a total order
        std::int64_t Order = 0;  // Custom mode: Components::PlaceAmongSiblings
        int TypeRank = 0;        // Type mode
        std::string NameKey;     // lowercased; Alphabetical / Type modes
        bool Unnamed = false;    // no name: these rows sort by index as a number
    };
    struct SortScratchEntry
    {
        EntityHandle Handle{};
        SortKey Key;
    };

    // An entity to take out of a sibling list or to put in one. `List` is the parent whose children the list
    // holds, or the invalid handle for the root's list.
    struct ListEdit
    {
        EntityHandle List{};
        EntityHandle Entity{};

        friend auto operator<=>(const ListEdit&, const ListEdit&) = default;
    };

    // Reads what changed in the world into m_Rows, and notes the rows that need a new place.
    SyncResult ReadChangedRows();
    void ApplyRow(const Editor::HierarchyRowReader::Row& row, SyncResult& result);
    void LoseRow(const EntityHandle& entity, SyncResult& result);
    // Gives `tracked` the text of the entity's row: its name, or the id label when it has none. Returns false
    // when it has that text.
    static bool SetLabel(TrackedRow& tracked, const Editor::HierarchyRowReader::Row& row);
    // Puts every row in its sibling list, all lists being empty.
    void PlaceEveryRow();
    // Moves the noted rows to their sibling lists, and marks for `tree` what differs.
    void PlaceChangedRows(const TreeView& tree);
    void TakeFromLists(const EntityHandle& entity, const EntityHandle& parent, bool atRoot);
    void PutInLists(const EntityHandle& entity);
    // A parent's row came or went: its children move from the root's list to the parent's, or back.
    void SetChildrenAtRoot(const EntityHandle& parent, bool atRoot);
    // Takes the edits of `parent`'s list off the front of `edits`, which is sorted.
    static std::span<const ListEdit> TakeEditsOf(const EntityHandle& parent, std::span<const ListEdit>& edits);
    // Takes `removed` out of `list` and puts `added` in by the sort key. Both are sorted by entity.
    void EditSiblings(std::vector<EntityHandle>& list, std::span<const ListEdit> removed, std::span<const ListEdit> added);
    // Notes that `entity`'s row, and each row above it, can show something else: an icon comes from the rows below.
    void FlagRowAndAncestors(EntityHandle entity);
    // Whether this sync changed the row of `entity`, one below it, or one above it. A row shows its ancestors
    // too: the prefab that it is a part of, and the name of the one that switches it off.
    bool ShowsAChange(EntityHandle entity) const;

    // The name fields of `key`: the lowercased name, or the lowercased kEntityIdLabelPrefix and
    // Unnamed for no name.
    void SetNameKey(const EntityHandle& entity, SortKey& key) const;
    int TypeRankOf(const EntityHandle& h) const;

    // Read one entity's sort key (per active mode) from the ECS. One read per key field.
    SortKey KeyOf(const EntityHandle& entity) const;

    // Strict total order of the sort keys, with direction applied.
    bool KeyLess(const SortKey& a, const SortKey& b) const;
    bool KeyLessAsc(const SortKey& a, const SortKey& b) const;

    // Decorate-sort one sibling list in place.
    void SortGroup(std::vector<EntityHandle>& group);

    World* m_World = nullptr; // not owned
    Editor::HierarchyRowReader m_Reader;
    FastHashMap<EntityHandle, TrackedRow, ECS::EntityHandleHash> m_Rows;
    std::vector<EntityHandle> m_Roots;
    // The rows that name each parent, also when the parent has no row: they are then in m_Roots too.
    FastHashMap<EntityHandle, std::vector<EntityHandle>, ECS::EntityHandleHash> m_Children;
    FastHashMap<TreeId, std::vector<TreeId>> m_GhostChildren;
    FastHashMap<TreeId, std::string> m_GhostLabels;

    // Reused by each sync.
    std::uint32_t m_SyncNumber = 0;
    std::vector<EntityHandle> m_NewRows;
    std::vector<EntityHandle> m_LostRows;
    std::vector<EntityHandle> m_MovedRows;
    std::vector<EntityHandle> m_ChangedRows;
    std::vector<ListEdit> m_Removals;
    std::vector<ListEdit> m_Additions;
    std::vector<EntityHandle> m_AddedScratch;
    std::vector<TreeId> m_HeldIds;
    std::vector<SortScratchEntry> m_SortScratch;
    HierarchySortMode m_SortMode = HierarchySortMode::Custom;
    HierarchySortDirection m_SortDirection = HierarchySortDirection::Ascending;
};

} // namespace GameEngine
