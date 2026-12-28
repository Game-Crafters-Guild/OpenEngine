// HierarchyDataProvider::Sync brings the Hierarchy's rows up to date at a cost by the rows that changed, and the
// result equals a rebuild after any mix of creates, destroys, renames, re-parents and undo.

#include <gtest/gtest.h>

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/Light.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyDataProvider.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Memory/AllocationCountScope.h"
#include "UI/Controls/TreeView.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace HierarchyRowSyncTesting
{
using GameEngine::HierarchyDataProvider;
using GameEngine::HierarchySortDirection;
using GameEngine::HierarchySortMode;
using GameEngine::TreeId;
using GameEngine::TreeView;
using GameEngine::Components::Camera;
using GameEngine::Components::HierarchyOrder;
using GameEngine::Components::Light;
using GameEngine::Components::MakeName;
using GameEngine::Components::Name;
using GameEngine::Components::Parent;
using GameEngine::Components::PrecedesAmongSiblings;
using GameEngine::Components::RuntimeOnlyEntity;
using GameEngine::Components::Transform;
using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Editor::EncodeHierarchyTreeId;
using SyncResult = HierarchyDataProvider::SyncResult;

constexpr TreeId kRoot = HierarchyDataProvider::kRootId;
// The most rows one chunk holds (ECS.h, kIndexInChunkBits), so the most a sync tests for one stamped chunk.
constexpr std::size_t kMostRowsInAChunk = std::size_t{1} << GameEngine::ECS::kIndexInChunkBits;

EntityHandle MakeRow(World& world, const std::string& name, EntityHandle parent = {}, std::int32_t order = 0)
{
    const EntityHandle entity = world.CreateHandle(Transform{}, MakeName(name), HierarchyOrder{order});
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Parent{parent});
    return entity;
}

std::vector<TreeId> ChildrenOf(const HierarchyDataProvider& rows, TreeId parent)
{
    std::vector<TreeId> children;
    for (int child = 0; child < rows.GetChildCount(parent); ++child)
        children.push_back(rows.GetChildId(parent, child));
    return children;
}

// 1,000 closed groups of 99 named parts each: 100,000 rows, built once.
struct LargeScene
{
    static constexpr int kGroups = 1000;
    static constexpr int kPartsInAGroup = 99;

    World World;
    TreeView Tree;
    HierarchyDataProvider Rows{&World};
    std::vector<EntityHandle> Groups;
    std::vector<EntityHandle> Parts;

    LargeScene()
    {
        Groups = World.CreateBatchWithInit<Transform, Name, HierarchyOrder>(
            kGroups, [](std::size_t index, Transform& transform, Name& name, HierarchyOrder& order)
            {
                transform = {};
                name = MakeName("Group" + std::to_string(index));
                order.order = static_cast<std::int32_t>(index); });
        Parts = World.CreateBatchWithInit<Transform, Name, HierarchyOrder, Parent>(
            kGroups * kPartsInAGroup, [this](std::size_t index, Transform& transform, Name& name, HierarchyOrder& order, Parent& parent)
            {
                transform = {};
                name = MakeName("Part" + std::to_string(index));
                order.order = static_cast<std::int32_t>(index);
                parent.Entity = Groups[index / kPartsInAGroup]; });
        Rows.Rebuild();
    }

    SyncResult Sync() { return Rows.Sync(Tree); }
};

// The rows as the world alone gives them, in the Custom sort mode: each listed entity's label, and the children of
// each listed parent and of the root row in order.
struct ExpectedRows
{
    std::map<TreeId, std::string> Labels;
    std::map<TreeId, std::vector<EntityHandle>> Children;

    explicit ExpectedRows(World& world)
    {
        const std::vector<EntityHandle> alive = world.GetAliveEntitiesSnapshot();
        const auto isListed = [&world](EntityHandle entity)
        { return world.IsValid(entity) && !world.HasComponent<RuntimeOnlyEntity>(entity); };
        for (const EntityHandle entity : alive)
        {
            if (!isListed(entity))
                continue;
            const Name* name = world.GetComponent<Name>(entity);
            Labels[EncodeHierarchyTreeId(entity)] =
                name && !name->View().empty() ? std::string(name->View()) : "Entity " + entity.ToString();
            const Parent* parent = world.GetComponent<Parent>(entity);
            const bool underParent = parent && isListed(parent->Entity);
            Children[underParent ? EncodeHierarchyTreeId(parent->Entity) : kRoot].push_back(entity);
        }
        for (auto& [parent, children] : Children)
            std::sort(children.begin(), children.end(), [&world](EntityHandle a, EntityHandle b)
                      { return PrecedesAmongSiblings(world, a, b); });
    }
};

void ExpectRowsOf(const HierarchyDataProvider& rows, const ExpectedRows& expected)
{
    std::vector<TreeId> parents{kRoot};
    for (const auto& [id, label] : expected.Labels)
    {
        ASSERT_EQ(rows.GetLabel(id), label);
        parents.push_back(id);
    }
    for (const TreeId parent : parents)
    {
        std::vector<TreeId> children;
        if (const auto found = expected.Children.find(parent); found != expected.Children.end())
            for (const EntityHandle child : found->second)
                children.push_back(EncodeHierarchyTreeId(child));
        ASSERT_EQ(ChildrenOf(rows, parent), children) << "under " << rows.GetLabel(parent);
    }
}

// Every row of `rows` equals the row that a rebuild of a new provider makes.
void ExpectRowsOfARebuild(const HierarchyDataProvider& rows, World& world, HierarchySortMode mode,
                          HierarchySortDirection direction)
{
    HierarchyDataProvider rebuilt{&world};
    rebuilt.SetSortMode(mode);
    rebuilt.SetSortDirection(direction);
    rebuilt.Rebuild();
    std::vector<TreeId> ids{kRoot};
    for (const EntityHandle entity : world.GetAliveEntitiesSnapshot())
    {
        ASSERT_EQ(rows.HasRow(entity), rebuilt.HasRow(entity)) << entity.ToString();
        ids.push_back(EncodeHierarchyTreeId(entity));
    }
    for (const TreeId id : ids)
    {
        ASSERT_STREQ(rows.GetLabel(id), rebuilt.GetLabel(id));
        ASSERT_EQ(rows.IsExpandable(id), rebuilt.IsExpandable(id)) << rebuilt.GetLabel(id);
        ASSERT_EQ(ChildrenOf(rows, id), ChildrenOf(rebuilt, id)) << "under " << rebuilt.GetLabel(id);
    }
}

// The rows a tree shows: each open parent's children, depth first.
std::vector<TreeId> OpenRows(const HierarchyDataProvider& rows, const TreeView& tree)
{
    std::vector<TreeId> open;
    std::vector<TreeId> pending = ChildrenOf(rows, kRoot);
    std::reverse(pending.begin(), pending.end());
    while (!pending.empty())
    {
        const TreeId id = pending.back();
        pending.pop_back();
        open.push_back(id);
        if (!tree.IsExpanded(id))
            continue;
        const std::vector<TreeId> children = ChildrenOf(rows, id);
        pending.insert(pending.end(), children.rbegin(), children.rend());
    }
    return open;
}

std::uint64_t StructureVersionOf(const HierarchyDataProvider& rows)
{
    GameEngine::TreeChangeSet changes;
    rows.ConsumeChanges(rows.GetChangeVersion(), changes);
    return changes.StructureVersion;
}

// Random edits of a world, as the editor, scripts and gameplay make them. An undo gives a destroyed entity its handle
// back (World::ReviveEntityImmediatePreserveHandle), as the undo of a delete does.
class RandomEdits
{
  public:
    RandomEdits(World& world, std::uint32_t seed) : m_World(world), m_Random(seed) {}

    void Step()
    {
        switch (Draw(17))
        {
        case 0: case 1: case 2: Create(); break;
        case 3: case 4: Destroy(); break;
        case 5: Delete(); break;
        case 6: Undo(); break;
        case 7: case 8: Rename(); break;
        case 9: case 10: SetParent(); break;
        case 11: Remove<Parent>(); break;
        case 12: SetOrder(); break;
        case 13: Toggle<Light>(); break;
        case 14: Toggle<Camera>(); break;
        case 15: Toggle<RuntimeOnlyEntity>(); break;
        case 16: EditRarely(); break;
        }
    }

    std::uint32_t Draw(std::uint32_t count) { return std::uniform_int_distribution<std::uint32_t>(0, count - 1)(m_Random); }

    // A live entity, or the invalid handle in an empty world.
    EntityHandle Pick()
    {
        const std::vector<EntityHandle> alive = m_World.GetAliveEntitiesSnapshot();
        return alive.empty() ? EntityHandle{} : alive[Draw(static_cast<std::uint32_t>(alive.size()))];
    }

  private:
    // A destroyed entity whose handle an undo gives back, with the values its row was built from.
    struct Deleted
    {
        EntityHandle Entity{};
        std::optional<Name> EntityName;
        std::optional<Parent> EntityParent;
        std::optional<HierarchyOrder> Order;
    };

    Name RandomName() { return MakeName(std::string(1, static_cast<char>((Draw(2) ? 'a' : 'A') + Draw(26))) + std::to_string(Draw(4))); }

    void Create()
    {
        const EntityHandle entity = m_World.CreateEntity();
        // One in eight keeps no component at all.
        if (Draw(8) == 0)
            return;
        m_World.AddComponentImmediate(entity, Transform{});
        if (Draw(4) != 0)
            m_World.AddComponentImmediate(entity, RandomName());
        if (Draw(3) != 0)
            m_World.AddComponentImmediate(entity, HierarchyOrder{static_cast<std::int32_t>(Draw(6))});
        if (Draw(2) != 0)
            m_World.AddComponentImmediate(entity, Parent{Pick()});
    }

    void Destroy() { m_World.DestroyEntityImmediate(Pick()); }

    void Delete()
    {
        const EntityHandle entity = Pick();
        if (!entity.IsValid())
            return;
        Deleted deleted{entity, {}, {}, {}};
        if (const auto* name = m_World.GetComponent<Name>(entity))
            deleted.EntityName = *name;
        if (const auto* parent = m_World.GetComponent<Parent>(entity))
            deleted.EntityParent = *parent;
        if (const auto* order = m_World.GetComponent<HierarchyOrder>(entity))
            deleted.Order = *order;
        m_World.DestroyEntityImmediatePreserveHandle(entity);
        m_Deleted.push_back(deleted);
    }

    void Undo()
    {
        if (m_Deleted.empty())
            return;
        const Deleted deleted = m_Deleted.back();
        m_Deleted.pop_back();
        ASSERT_TRUE(m_World.ReviveEntityImmediatePreserveHandle(deleted.Entity));
        if (deleted.EntityName)
            m_World.AddComponentImmediate(deleted.Entity, *deleted.EntityName);
        if (deleted.EntityParent)
            m_World.AddComponentImmediate(deleted.Entity, *deleted.EntityParent);
        if (deleted.Order)
            m_World.AddComponentImmediate(deleted.Entity, *deleted.Order);
    }

    void Rename()
    {
        const EntityHandle entity = Pick();
        if (Name* name = m_World.GetComponentForWrite<Name>(entity))
            *name = Draw(8) == 0 ? MakeName("") : RandomName();
        else if (entity.IsValid())
            m_World.AddComponentImmediate(entity, RandomName());
    }

    void SetParent()
    {
        const EntityHandle entity = Pick();
        const EntityHandle parent = Pick();
        if (entity == parent)
            return;
        if (Parent* link = m_World.GetComponentForWrite<Parent>(entity))
            link->Entity = parent;
        else
            m_World.AddComponentImmediate(entity, Parent{parent});
    }

    void SetOrder()
    {
        if (HierarchyOrder* order = m_World.GetComponentForWrite<HierarchyOrder>(Pick()))
            order->order = static_cast<std::int32_t>(Draw(6));
    }

    template <typename T>
    void Remove()
    {
        const EntityHandle entity = Pick();
        if (m_World.HasComponent<T>(entity))
            m_World.RemoveComponentImmediate<T>(entity);
    }

    template <typename T>
    void Toggle()
    {
        const EntityHandle entity = Pick();
        if (m_World.HasComponent<T>(entity))
            m_World.RemoveComponentImmediate<T>(entity);
        else if (entity.IsValid())
            m_World.AddComponentImmediate(entity, T{});
    }

    void EditRarely()
    {
        switch (Draw(4))
        {
        case 0: Remove<Name>(); break;
        case 1: Entity(&m_World, Pick()).SetEnabled(Draw(2) == 0); break;
        case 2: m_World.PruneEmptyArchetypes(); break;
        case 3: m_World.CreateBatchHandle(20, Transform{}, MakeName("Crowd"), Parent{Pick()}); break;
        }
    }

    World& m_World;
    std::mt19937 m_Random;
    std::vector<Deleted> m_Deleted;
};
} // namespace HierarchyRowSyncTesting

using namespace HierarchyRowSyncTesting;

// 100,000 rows: a new entity compares no row that was there, and an edit of one entity compares that row, and at most
// one more: a destroy and a component move the last row of a chunk into the free place.
TEST(HierarchyRowSyncTests, AnEditComparesTheRowsItChangedAndNoOther)
{
    LargeScene scene;
    ASSERT_EQ(scene.World.GetEntityCount(), 100'000u);
    EXPECT_FALSE(scene.Sync().AnyRowDiffers()) << "nothing changed since the rebuild";

    // An unparented entity with no name, as gameplay spawns one.
    const EntityHandle spawned = scene.World.CreateHandle(Transform{});
    const SyncResult spawn = scene.Sync();
    EXPECT_FALSE(spawn.Rebuilt);
    EXPECT_EQ(spawn.RowsAdded, 1u);
    EXPECT_EQ(spawn.RowsCompared, 0u);
    EXPECT_LE(spawn.RowsTested, kMostRowsInAChunk);
    EXPECT_TRUE(scene.Rows.HasRow(spawned));

    const EntityHandle renamed = scene.Parts[54'321];
    *scene.World.GetComponentForWrite<Name>(renamed) = MakeName("Renamed");
    const SyncResult rename = scene.Sync();
    EXPECT_EQ(rename.RowsCompared, 1u);
    EXPECT_EQ(rename.RowsChanged, 1u);
    EXPECT_LE(rename.RowsTested, kMostRowsInAChunk);
    EXPECT_STREQ(scene.Rows.GetLabel(EncodeHierarchyTreeId(renamed)), "Renamed");

    scene.World.GetComponentForWrite<Parent>(scene.Parts[70'000])->Entity = scene.Groups[3];
    EXPECT_EQ(scene.Sync().RowsCompared, 1u);
    EXPECT_EQ(scene.Rows.GetChildCount(EncodeHierarchyTreeId(scene.Groups[3])), LargeScene::kPartsInAGroup + 1);

    scene.World.AddComponentImmediate(scene.Parts[10], Light{});
    const SyncResult component = scene.Sync();
    EXPECT_FALSE(component.Rebuilt);
    EXPECT_EQ(component.RowsChanged, 1u);
    EXPECT_LE(component.RowsCompared, 2u);

    scene.World.DestroyEntityImmediate(scene.Parts[20]);
    const SyncResult destroy = scene.Sync();
    EXPECT_EQ(destroy.RowsLost, 1u);
    EXPECT_LE(destroy.RowsCompared, 1u);

}

// A frame of Play: systems move every entity, which stamps every Transform, and one entity is spawned. No row reads a
// Transform, so only the chunk of the new entity is tested, also among entities that have no name, parent or order.
TEST(HierarchyRowSyncTests, MovedEntitiesAreNotTested)
{
    LargeScene scene;
    constexpr std::size_t kUnnamed = 5000;
    std::vector<EntityHandle> moving = scene.World.CreateBatchHandle(kUnnamed, Transform{}, Light{});
    moving.insert(moving.end(), scene.Parts.begin(), scene.Parts.end());
    scene.Sync();

    for (const EntityHandle entity : moving)
        scene.World.GetComponentForWrite<Transform>(entity)->Position.X += 1.0f;
    EXPECT_EQ(scene.Sync().RowsTested, 0u);

    for (const EntityHandle entity : moving)
        scene.World.GetComponentForWrite<Transform>(entity)->Position.X += 1.0f;
    scene.World.CreateHandle(Transform{});
    const SyncResult spawn = scene.Sync();
    EXPECT_EQ(spawn.RowsAdded, 1u);
    EXPECT_LE(spawn.RowsTested, kMostRowsInAChunk);
}

// Play spawns, destroys, renames and re-parents in each frame: once the storage has grown, a sync asks for no memory.
TEST(HierarchyRowSyncTests, AWarmSyncAsksForNoMemory)
{
    LargeScene scene;
    constexpr int kWarmFrames = 8;
    std::uint64_t allocations = 0;
    EntityHandle spawned = MakeRow(scene.World, "Shot");
    for (int frame = 0; frame <= kWarmFrames; ++frame)
    {
        scene.World.DestroyEntityImmediate(spawned);
        spawned = MakeRow(scene.World, "Shot", scene.Groups[1], frame);
        const EntityHandle part = scene.Parts[frame % 2];
        *scene.World.GetComponentForWrite<Name>(part) = MakeName("Frame" + std::to_string(frame));
        scene.World.GetComponentForWrite<Parent>(part)->Entity = scene.Groups[frame % 3];
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        const SyncResult result = scene.Sync();
        allocations = scope.Count();
        ASSERT_EQ(result.RowsAdded, 1u);
        ASSERT_GE(result.RowsChanged, 1u);
    }
    EXPECT_EQ(allocations, 0u) << "in the last frame";
}

// A panel that was hidden syncs when it is back: many edits in one sync cost their own rows, not a rebuild.
TEST(HierarchyRowSyncTests, ManyEditsInOneSyncBuildNoOtherRow)
{
    LargeScene scene;
    constexpr std::size_t kSpawned = 2000;
    scene.World.CreateBatchHandle(kSpawned, Transform{}, MakeName("Spawned"), Parent{scene.Groups[5]});
    const SyncResult result = scene.Sync();

    EXPECT_FALSE(result.Rebuilt);
    EXPECT_EQ(result.RowsAdded, kSpawned);
    EXPECT_EQ(result.RowsCompared, 0u);
    EXPECT_EQ(scene.Rows.GetChildCount(EncodeHierarchyTreeId(scene.Groups[5])),
              LargeScene::kPartsInAGroup + static_cast<int>(kSpawned));
}

// The tree holds none of the parts of a closed group, so an edit below one marks nothing: no repaint, and no walk of
// the open rows. The same edit below an open group marks a structural change.
TEST(HierarchyRowSyncTests, AnEditInAClosedGroupMarksNothing)
{
    LargeScene scene;
    const std::uint64_t marked = scene.Rows.GetChangeVersion();
    *scene.World.GetComponentForWrite<Name>(scene.Parts[0]) = MakeName("Renamed");
    scene.World.AddComponentImmediate(scene.Parts[1], Light{});
    scene.World.DestroyEntityImmediate(scene.Parts[2]);
    MakeRow(scene.World, "Added", scene.Groups[0]);
    ASSERT_TRUE(scene.Sync().AnyRowDiffers());
    EXPECT_EQ(scene.Rows.GetChangeVersion(), marked);

    scene.Tree.SetExpanded(EncodeHierarchyTreeId(scene.Groups[0]), true);
    const std::uint64_t structure = StructureVersionOf(scene.Rows);
    MakeRow(scene.World, "Added again", scene.Groups[0]);
    scene.Sync();
    EXPECT_GT(StructureVersionOf(scene.Rows), structure);
}

// A child of a dead parent shows at the root, and under the parent again when an undo brings the parent back.
TEST(HierarchyRowSyncTests, AChildShowsAtTheRootWhileItsParentIsDead)
{
    World world;
    TreeView tree;
    HierarchyDataProvider rows{&world};
    const EntityHandle parent = MakeRow(world, "Parent");
    const EntityHandle child = MakeRow(world, "Child", parent);
    rows.Rebuild();

    world.DestroyEntityImmediatePreserveHandle(parent);
    rows.Sync(tree);
    EXPECT_EQ(ChildrenOf(rows, kRoot), (std::vector<TreeId>{EncodeHierarchyTreeId(child)}));

    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(parent));
    world.AddComponentImmediate(parent, MakeName("Parent"));
    rows.Sync(tree);
    EXPECT_EQ(ChildrenOf(rows, kRoot), (std::vector<TreeId>{EncodeHierarchyTreeId(parent)}));
    EXPECT_EQ(ChildrenOf(rows, EncodeHierarchyTreeId(parent)), (std::vector<TreeId>{EncodeHierarchyTreeId(child)}));
}

// A new entity can take the slot of one that died in the same frame. It is another entity: it gets a row of its own,
// and a child that names the dead one does not move under it.
TEST(HierarchyRowSyncTests, AnEntityInAReusedSlotGetsItsOwnRow)
{
    World world;
    TreeView tree;
    HierarchyDataProvider rows{&world};
    const EntityHandle dead = MakeRow(world, "Dead");
    const EntityHandle orphan = MakeRow(world, "Orphan", dead, 1);
    rows.Rebuild();

    world.DestroyEntityImmediate(dead);
    const EntityHandle reused = MakeRow(world, "New");
    ASSERT_EQ(reused.Index, dead.Index) << "the world did not reuse the slot, so this test is vacuous";
    rows.Sync(tree);

    EXPECT_EQ(ChildrenOf(rows, kRoot), (std::vector<TreeId>{EncodeHierarchyTreeId(reused), EncodeHierarchyTreeId(orphan)}));
    EXPECT_STREQ(rows.GetLabel(EncodeHierarchyTreeId(reused)), "New");
    EXPECT_FALSE(rows.HasRow(dead));
}

// An entity with no component is in no chunk that a stamp could name: it still gets its row, keeps it when it loses its
// last component, and loses it when it dies.
TEST(HierarchyRowSyncTests, AnEntityWithNoComponentHasARow)
{
    World world;
    TreeView tree;
    HierarchyDataProvider rows{&world};
    rows.Rebuild();

    const EntityHandle created = world.CreateEntity();
    EXPECT_EQ(rows.Sync(tree).RowsAdded, 1u);
    EXPECT_TRUE(rows.HasRow(created));

    world.AddComponentImmediate(created, MakeName("Named"));
    rows.Sync(tree);
    EXPECT_STREQ(rows.GetLabel(EncodeHierarchyTreeId(created)), "Named");
    world.RemoveComponentImmediate<Name>(created);
    rows.Sync(tree);
    EXPECT_STREQ(rows.GetLabel(EncodeHierarchyTreeId(created)), ("Entity " + created.ToString()).c_str());

    world.DestroyEntityImmediate(created);
    const EntityHandle next = world.CreateEntity();
    rows.Sync(tree);
    EXPECT_EQ(ChildrenOf(rows, kRoot), (std::vector<TreeId>{EncodeHierarchyTreeId(next)}));
}

// World::Clear restarts the handles, so a row of the world before it can carry the handle of a new entity.
TEST(HierarchyRowSyncTests, AClearedWorldBuildsEveryRow)
{
    World world;
    TreeView tree;
    HierarchyDataProvider rows{&world};
    MakeRow(world, "Before");
    rows.Rebuild();

    world.Clear();
    const EntityHandle after = MakeRow(world, "After");
    EXPECT_TRUE(rows.Sync(tree).Rebuilt);
    EXPECT_EQ(ChildrenOf(rows, kRoot), (std::vector<TreeId>{EncodeHierarchyTreeId(after)}));
    EXPECT_STREQ(rows.GetLabel(EncodeHierarchyTreeId(after)), "After");
}

// After each of many random batches the synced rows equal the world's own hierarchy and a rebuild, in every sort mode,
// and a change among the open rows marks a structural change.
TEST(HierarchyRowSyncTests, RandomEditsGiveTheRowsOfARebuild)
{
    constexpr int kBatches = 250;
    constexpr std::uint32_t kMostEditsInABatch = 12;
    std::uint32_t seed = 1;
    for (const HierarchySortMode mode : {HierarchySortMode::Custom, HierarchySortMode::Alphabetical, HierarchySortMode::Type})
    {
        for (const HierarchySortDirection direction : {HierarchySortDirection::Ascending, HierarchySortDirection::Descending})
        {
            SCOPED_TRACE("sort mode " + std::to_string(static_cast<int>(mode)) + ", direction " +
                         std::to_string(static_cast<int>(direction)) + ", seed " + std::to_string(seed));
            World world;
            TreeView tree;
            HierarchyDataProvider rows{&world};
            rows.SetSortMode(mode);
            rows.SetSortDirection(direction);
            rows.Rebuild();
            RandomEdits edits(world, seed++);
            for (int batch = 0; batch < kBatches; ++batch)
            {
                SCOPED_TRACE("batch " + std::to_string(batch));
                for (std::uint32_t edit = edits.Draw(kMostEditsInABatch) + 1; edit > 0; --edit)
                    edits.Step();
                tree.SetExpanded(EncodeHierarchyTreeId(edits.Pick()), edits.Draw(4) != 0);
                const std::vector<TreeId> openBefore = OpenRows(rows, tree);
                const std::uint64_t structureBefore = StructureVersionOf(rows);

                ASSERT_FALSE(rows.Sync(tree).Rebuilt);
                if (OpenRows(rows, tree) != openBefore)
                    ASSERT_GT(StructureVersionOf(rows), structureBefore) << "the tree is not told that its rows changed";
                ExpectRowsOfARebuild(rows, world, mode, direction);
                if (mode == HierarchySortMode::Custom && direction == HierarchySortDirection::Ascending)
                    ExpectRowsOf(rows, ExpectedRows(world));
                if (HasFatalFailure())
                    return;
            }
            EXPECT_GT(world.GetEntityCount(), 50u) << "too few entities for this test to mean anything";
        }
    }
}
