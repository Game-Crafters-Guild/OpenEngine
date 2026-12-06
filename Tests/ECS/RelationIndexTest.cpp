#include <gtest/gtest.h>

#include "Components/Hierarchy.h"
#include "ECS/ClonePlan.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/EntityRemap.h"
#include "ECS/RelationIndex.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "TestComponents.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <utility>

namespace GameEngine::ECS {
struct RelationIndexTestAccess {
    template <class Index>
    static std::size_t RebuildCount(const Index& index) { return index.m_RebuildCount; }
    template <class Index>
    static std::size_t ListCount(const Index& index) { return index.m_ChildrenByTarget.size(); }
};
} // namespace GameEngine::ECS

using namespace GameEngine::ECS;
using GameEngine::Components::Parent;
using GameEngine::ECS::test::Position;
using GameEngine::ECS::test::Velocity;
using GameEngine::Memory::AllocationCountScope;
using GameEngine::Memory::CountWindow;

namespace {

struct ParentOf {}; // relation tag
using ParentIndex = RelationIndex<ParentOf, Parent, &Parent::Entity>;

static EntityHandle MakeNode(World& w, EntityHandle parent = {}) {
    auto e = w.Create();
    e.Set(Position{0, 0, 0});
    if (parent.IsValid()) e.Set(Parent{parent});
    return e.GetHandle();
}

static bool Contains(const std::vector<EntityHandle>& v, EntityHandle e) {
    return std::find(v.begin(), v.end(), e) != v.end();
}

} // namespace

TEST(RelationIndex, ReturnsNullForUnparentedTarget) {
    World w;
    auto root = MakeNode(w);
    w.ProcessCommands();

    ParentIndex idx;
    EXPECT_EQ(idx.GetSources(w, root), nullptr);
}

TEST(RelationIndex, FindsDirectChildren) {
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    auto b = MakeNode(w, root);
    auto grand = MakeNode(w, a); // not a direct child of root
    w.ProcessCommands();

    ParentIndex idx;
    const auto* children = idx.GetSources(w, root);
    ASSERT_NE(children, nullptr);
    EXPECT_EQ(children->size(), 2u);
    EXPECT_TRUE(Contains(*children, a));
    EXPECT_TRUE(Contains(*children, b));
    EXPECT_FALSE(Contains(*children, grand));
}

TEST(RelationIndex, RebuildsAfterStructuralChange) {
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    w.ProcessCommands();

    ParentIndex idx;
    EXPECT_EQ(idx.CountSources(w, root), 1u);

    // Add another child — structural change invalidates the cache.
    auto b = MakeNode(w, root);
    w.ProcessCommands();

    EXPECT_EQ(idx.CountSources(w, root), 2u);
    const auto* children = idx.GetSources(w, root);
    ASSERT_NE(children, nullptr);
    EXPECT_TRUE(Contains(*children, a));
    EXPECT_TRUE(Contains(*children, b));
}

TEST(RelationIndex, RebuildsAfterRemove) {
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    auto b = MakeNode(w, root);
    w.ProcessCommands();

    ParentIndex idx;
    EXPECT_EQ(idx.CountSources(w, root), 2u);

    w.DestroyEntityImmediate(a);

    EXPECT_EQ(idx.CountSources(w, root), 1u);
    const auto* children = idx.GetSources(w, root);
    ASSERT_NE(children, nullptr);
    EXPECT_TRUE(Contains(*children, b));
    EXPECT_FALSE(Contains(*children, a));
}

TEST(RelationIndex, HandlesManyRoots) {
    World w;
    std::vector<EntityHandle> roots;
    for (int i = 0; i < 50; ++i) roots.push_back(MakeNode(w));
    // 10 children per root, round-robin.
    for (int i = 0; i < 500; ++i) MakeNode(w, roots[i % 50]);
    w.ProcessCommands();

    ParentIndex idx;
    for (auto r : roots) {
        EXPECT_EQ(idx.CountSources(w, r), 10u);
    }
}

TEST(RelationIndex, IgnoresEntitiesWithInvalidParent) {
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    // Explicitly set an invalid Parent on a fresh entity — should not appear
    // under any target's child list.
    auto orphan = w.Create();
    orphan.Set(Parent{EntityHandle{}}); // default-constructed == invalid
    w.ProcessCommands();

    ParentIndex idx;
    const auto* children = idx.GetSources(w, root);
    ASSERT_NE(children, nullptr);
    EXPECT_EQ(children->size(), 1u);
    EXPECT_TRUE(Contains(*children, a));
    EXPECT_FALSE(Contains(*children, orphan.GetHandle()));
}

TEST(RelationIndex, InvalidateForcesRebuild) {
    World w;
    auto root = MakeNode(w);
    MakeNode(w, root);
    w.ProcessCommands();

    ParentIndex idx;
    EXPECT_EQ(idx.CountSources(w, root), 1u);
    idx.Invalidate();
    // Must still get the correct count — rebuild happens transparently.
    EXPECT_EQ(idx.CountSources(w, root), 1u);
}

// ---------------------------------------------------------------------------
// Entity-aware hook smoke test — Phase 2 primitive. Proves the plumbing
// threads the source entity through to the callback. Full RelationIndex
// wiring via hooks is deferred.
// ---------------------------------------------------------------------------
namespace {
struct CapturedHook {
    std::vector<EntityHandle> SeenEntities;
    std::vector<EntityHandle> SeenTargets;
};
static CapturedHook g_Hook; // per-test scratch; tests below are sequential

static void OnParentSet(EntityHandle e, Parent& p) {
    g_Hook.SeenEntities.push_back(e);
    g_Hook.SeenTargets.push_back(p.Entity);
}
static void OnParentRemoved(EntityHandle e, Parent& p) {
    g_Hook.SeenEntities.push_back(e);
    g_Hook.SeenTargets.push_back(p.Entity);
}
} // namespace

TEST(RelationIndex, EntityAwareHookReceivesSourceHandle) {
    g_Hook = {};
    World w;
    w.RegisterComponents<Parent>();
    w.RegisterOnSet<Parent>(&OnParentSet);

    auto root = MakeNode(w);
    auto child = MakeNode(w, root);
    w.ProcessCommands();

    ASSERT_EQ(g_Hook.SeenEntities.size(), 1u);
    EXPECT_EQ(g_Hook.SeenEntities[0], child);
    EXPECT_EQ(g_Hook.SeenTargets[0], root);
}

TEST(RelationIndex, EntityAwareOnRemoveReceivesSourceHandle) {
    g_Hook = {};
    World w;
    w.RegisterComponents<Parent>();
    w.RegisterOnRemove<Parent>(&OnParentRemoved);

    auto root = MakeNode(w);
    auto child = MakeNode(w, root);
    w.ProcessCommands();

    w.DestroyEntityImmediate(child);

    ASSERT_EQ(g_Hook.SeenEntities.size(), 1u);
    EXPECT_EQ(g_Hook.SeenEntities[0], child);
    EXPECT_EQ(g_Hook.SeenTargets[0], root);
}

TEST(RelationIndex, MatchesScanAcrossRandomMutations) {
    // Fuzz: random add/remove sequences must leave the index consistent with
    // a naive ground-truth scan over Parent components.
    std::mt19937 rng(1337);
    World w;
    std::vector<EntityHandle> roots;
    for (int i = 0; i < 10; ++i) roots.push_back(MakeNode(w));

    ParentIndex idx;
    std::vector<EntityHandle> alive;
    for (int step = 0; step < 200; ++step) {
        // 70% add, 30% remove (when there's something to remove)
        const bool add = alive.empty() || (std::uniform_int_distribution<int>(0, 9)(rng) < 7);
        if (add) {
            auto parent = roots[std::uniform_int_distribution<size_t>(0, roots.size() - 1)(rng)];
            alive.push_back(MakeNode(w, parent));
        } else {
            size_t i = std::uniform_int_distribution<size_t>(0, alive.size() - 1)(rng);
            w.DestroyEntityImmediate(alive[i]);
            alive.erase(alive.begin() + i);
        }
        w.ProcessCommands();

        // Verify every root's index matches a ground-truth scan.
        for (auto r : roots) {
            std::vector<EntityHandle> expected;
            w.Query<Read<Parent>>().Each([&](EntityHandle e, const Parent& p) {
                if (p.Entity == r) expected.push_back(e);
            });
            const auto* got = idx.GetSources(w, r);
            const size_t gotSize = got ? got->size() : 0;
            ASSERT_EQ(gotSize, expected.size()) << "step=" << step << " root=" << r.Index;
            for (auto e : expected) {
                ASSERT_TRUE(got && Contains(*got, e))
                    << "step=" << step << " missing entity=" << e.Index;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// A structural change that touches no relation leaves the index as it is: the
// next read asks for no memory. The twins below check that relation changes are
// still seen at the next read.
// ---------------------------------------------------------------------------
namespace {
struct WarmTree {
    World w;
    ParentIndex idx;
    EntityHandle root, a, b, bystander;

    WarmTree() {
        root = MakeNode(w);
        a = MakeNode(w, root);
        b = MakeNode(w, a);
        bystander = MakeNode(w);
        w.ProcessCommands();
        Read();
        Read();
    }

    void Read() {
        idx.GetSources(w, root);
        idx.GetSources(w, a);
    }

    std::uint64_t CountRead() {
        AllocationCountScope scope(CountWindow::ThisThread);
        Read();
        return scope.Count();
    }

    std::size_t Rebuilds() const { return RelationIndexTestAccess::RebuildCount(idx); }
};
} // namespace

TEST(RelationIndex, CreateAndDestroyOfUnparentedEntityAsksNoMemoryAtNextRead) {
    WarmTree t;
    auto loose = MakeNode(t.w);
    t.w.ProcessCommands();
    t.w.DestroyEntityImmediate(loose);
    const std::size_t rebuilds = t.Rebuilds();

    EXPECT_EQ(t.CountRead(), 0u);
    EXPECT_EQ(t.Rebuilds(), rebuilds);
    EXPECT_EQ(t.idx.CountSources(t.w, t.root), 1u);
}

TEST(RelationIndex, ComponentAddedToUnparentedEntityAsksNoMemoryAtNextRead) {
    WarmTree t;
    t.w.AddComponentImmediate(t.bystander, Velocity{});
    const std::size_t rebuilds = t.Rebuilds();

    EXPECT_EQ(t.CountRead(), 0u);
    EXPECT_EQ(t.Rebuilds(), rebuilds);
    EXPECT_EQ(t.idx.CountSources(t.w, t.root), 1u);
}

TEST(RelationIndex, ParentAddedToUnparentedEntityIsSeenAtNextRead) {
    WarmTree t;
    t.w.AddComponentImmediate(t.bystander, Parent{t.root});

    const auto* children = t.idx.GetSources(t.w, t.root);
    ASSERT_NE(children, nullptr);
    EXPECT_EQ(children->size(), 2u);
    EXPECT_TRUE(Contains(*children, t.bystander));
}

TEST(RelationIndex, ParentSetOnParentedEntityIsSeenAtNextRead) {
    // The same write ReparentKeepingWorldPose makes: the entity keeps its
    // archetype, only the Parent value changes.
    WarmTree t;
    t.w.AddComponentImmediate(t.b, Parent{t.root});

    const auto* rootChildren = t.idx.GetSources(t.w, t.root);
    ASSERT_NE(rootChildren, nullptr);
    EXPECT_TRUE(Contains(*rootChildren, t.b));
    EXPECT_EQ(t.idx.GetSources(t.w, t.a), nullptr);
}

TEST(RelationIndex, DestroyedChildLeavesItsParentsSources) {
    WarmTree t;
    t.w.DestroyEntityImmediate(t.b);

    EXPECT_EQ(t.idx.GetSources(t.w, t.a), nullptr);
    EXPECT_EQ(t.idx.CountSources(t.w, t.root), 1u);
}

TEST(RelationIndex, ChildReplacedBetweenReadsIsSeen) {
    // The count of Parent rows stays the same: only the column stamp shows it.
    WarmTree t;
    t.w.DestroyEntityImmediate(t.b);
    t.w.AddComponentImmediate(t.bystander, Parent{t.a});

    const auto* children = t.idx.GetSources(t.w, t.a);
    ASSERT_NE(children, nullptr);
    EXPECT_EQ(children->size(), 1u);
    EXPECT_TRUE(Contains(*children, t.bystander));
}

TEST(RelationIndex, DestroyedParentsChildrenStayListedUnderItsHandle) {
    // The ECS does not cascade: a child of a destroyed parent keeps its
    // Parent value, so the index still lists it under the dead handle.
    WarmTree t;
    t.w.DestroyEntityImmediate(t.a);

    const auto* orphans = t.idx.GetSources(t.w, t.a);
    ASSERT_NE(orphans, nullptr);
    EXPECT_EQ(orphans->size(), 1u);
    EXPECT_TRUE(Contains(*orphans, t.b));
    EXPECT_EQ(t.idx.GetSources(t.w, t.root), nullptr);
}

// ---------------------------------------------------------------------------
// Each create path below replaces a child that sits alone in its archetype. Its
// destroy empties its chunk, which stamps nothing, and the row count stays the
// same: only the stamp of the chunk the new row enters shows the change.
// ---------------------------------------------------------------------------
namespace {
struct LoneChildTree : WarmTree {
    EntityHandle lone;

    LoneChildTree() {
        lone = MakeNode(w, a);
        w.AddComponentImmediate(lone, Velocity{});
        w.ProcessCommands();
        Read();
    }

    // The children of `a` are `b` and `made`.
    void ExpectReplacedBy(EntityHandle made) {
        const auto* children = idx.GetSources(w, a);
        ASSERT_NE(children, nullptr);
        EXPECT_EQ(children->size(), 2u);
        EXPECT_TRUE(Contains(*children, b));
        EXPECT_TRUE(Contains(*children, made));
    }
};
} // namespace

TEST(RelationIndex, LoneChildDestroyedIsSeenByTheRowCountAlone) {
    LoneChildTree t;
    t.w.DestroyEntityImmediate(t.lone);

    const auto* children = t.idx.GetSources(t.w, t.a);
    ASSERT_NE(children, nullptr);
    EXPECT_EQ(children->size(), 1u);
    EXPECT_FALSE(Contains(*children, t.lone));
}

TEST(RelationIndex, ChildMadeByBatchCreateIsSeen) {
    LoneChildTree t;
    t.w.DestroyEntityImmediate(t.lone);
    const auto made = t.w.CreateBatchHandle(1, Position{}, Parent{t.a});

    t.ExpectReplacedBy(made[0]);
}

TEST(RelationIndex, ChildMadeFromBundleIsSeen) {
    LoneChildTree t;
    t.w.DestroyEntityImmediate(t.lone);
    ComponentBundle bundle;
    bundle.Add(Position{}).Add(Parent{t.a});
    const auto made = t.w.CreateFromBundleHandle(bundle);

    t.ExpectReplacedBy(made);
}

TEST(RelationIndex, ChildMadeByBatchFromBundleIsSeen) {
    LoneChildTree t;
    t.w.DestroyEntityImmediate(t.lone);
    ComponentBundle bundle;
    bundle.Add(Position{}).Add(Parent{t.a});
    const auto made = t.w.CreateBatchFromBundle(1, bundle);

    t.ExpectReplacedBy(made[0]);
}

TEST(RelationIndex, ChildMadeByCloneIsSeen) {
    LoneChildTree t;
    t.w.DestroyEntityImmediate(t.lone);
    const auto made = t.w.CloneEntity(t.b);

    t.ExpectReplacedBy(made);
}

TEST(RelationIndex, RevivedChildIsSeen) {
    // A revived entity holds no row; its Parent comes back through an add. It keeps
    // its handle, so it comes back under another target to show a stale list.
    LoneChildTree t;
    t.w.DestroyEntityImmediatePreserveHandle(t.lone);
    ASSERT_TRUE(t.w.ReviveEntityImmediatePreserveHandle(t.lone));
    t.w.AddComponentImmediate(t.lone, Position{});
    t.w.AddComponentImmediate(t.lone, Parent{t.root});

    const auto* rootChildren = t.idx.GetSources(t.w, t.root);
    ASSERT_NE(rootChildren, nullptr);
    EXPECT_EQ(rootChildren->size(), 2u);
    EXPECT_TRUE(Contains(*rootChildren, t.lone));
    EXPECT_EQ(t.idx.CountSources(t.w, t.a), 1u);
}

TEST(RelationIndex, ChildMadeFromAnotherWorldIsSeen) {
    LoneChildTree t;
    t.w.DestroyEntityImmediate(t.lone);
    World source;
    source.RegisterComponents<Parent>();
    source.SetParentRelation(GetComponentTypeId<Parent>(), static_cast<std::uint32_t>(offsetof(Parent, Entity)));
    const EntityHandle sourceParent = MakeNode(source);
    const EntityHandle sourceChild = MakeNode(source, sourceParent);
    source.ProcessCommands();
    const std::vector<EntityHandle> sources = {sourceParent, sourceChild};
    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(sources, plan));
    EntityRemap remap;
    ASSERT_EQ(t.w.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);
    const auto targets = remap.GetTargets();
    ASSERT_EQ(targets.size(), 2u);

    const auto* children = t.idx.GetSources(t.w, targets[0]);
    ASSERT_NE(children, nullptr);
    ASSERT_EQ(children->size(), 1u);
    EXPECT_EQ((*children)[0], targets[1]);
    EXPECT_EQ(t.idx.CountSources(t.w, t.a), 1u);
}

TEST(RelationIndex, ParentWrittenThroughWriteGrantIsSeenAtNextRead) {
    WarmTree t;
    t.w.GetComponentForWrite<Parent>(t.b)->Entity = t.root;

    const auto* rootChildren = t.idx.GetSources(t.w, t.root);
    ASSERT_NE(rootChildren, nullptr);
    EXPECT_TRUE(Contains(*rootChildren, t.b));
    EXPECT_EQ(t.idx.GetSources(t.w, t.a), nullptr);
}

// ---------------------------------------------------------------------------
// A rebuild that is needed reuses the lists of the last one. A list that must
// grow, or a new target, asks memory; these cases keep the same targets.
// ---------------------------------------------------------------------------
TEST(RelationIndex, CreateAndDestroyOfParentedEntityAsksNoMemoryAtNextRead) {
    WarmTree t;
    auto passing = MakeNode(t.w, t.root);
    t.w.ProcessCommands();
    t.w.DestroyEntityImmediate(passing);
    const std::size_t rebuilds = t.Rebuilds();

    EXPECT_EQ(t.CountRead(), 0u);
    EXPECT_EQ(t.Rebuilds(), rebuilds + 1);
    EXPECT_EQ(t.idx.CountSources(t.w, t.root), 1u);
}

TEST(RelationIndex, ReadAfterInvalidateAsksNoMemory) {
    WarmTree t;
    t.idx.Invalidate();
    const std::size_t rebuilds = t.Rebuilds();

    EXPECT_EQ(t.CountRead(), 0u);
    EXPECT_EQ(t.Rebuilds(), rebuilds + 1);
    EXPECT_EQ(t.idx.CountSources(t.w, t.a), 1u);
}

TEST(RelationIndex, InvalidateShowsAWriteThroughAnEarlierGrant) {
    // The stamp of a grant made before a read does not show a later write: Invalidate must.
    WarmTree t;
    Parent* held = t.w.GetComponentForWrite<Parent>(t.b);
    t.Read();
    held->Entity = t.root;
    t.idx.Invalidate();

    EXPECT_EQ(t.idx.CountSources(t.w, t.root), 2u);
    EXPECT_EQ(t.idx.GetSources(t.w, t.a), nullptr);
}

TEST(RelationIndex, IndexGivenAnotherWorldAnswersFromIt) {
    World first, second;
    const EntityHandle firstRoot = MakeNode(first);
    MakeNode(first, firstRoot);
    first.ProcessCommands();
    const EntityHandle secondRoot = MakeNode(second);
    MakeNode(second, secondRoot);
    MakeNode(second, secondRoot);
    second.ProcessCommands();

    ParentIndex idx;
    ASSERT_EQ(idx.CountSources(first, firstRoot), 1u);
    idx.Invalidate();
    EXPECT_EQ(idx.CountSources(second, secondRoot), 2u);
}

namespace {
// Two nodes; `reversed` makes the first node the child of the second.
std::pair<EntityHandle, EntityHandle> MakePair(World& w, bool reversed) {
    const EntityHandle x = MakeNode(w);
    const EntityHandle y = MakeNode(w);
    w.ProcessCommands();
    w.AddComponentImmediate(reversed ? x : y, Parent{reversed ? y : x});
    return {x, y};
}
} // namespace

TEST(RelationIndex, NewWorldAtTheSameAddressIsNotAnsweredFromTheOldLists) {
    std::optional<World> w;
    w.emplace();
    const auto [x1, y1] = MakePair(*w, false);
    const std::size_t structure = w->GetStructuralChangeVersion();
    const std::uint64_t grants = w->GetGlobalSystemVersion();
    ParentIndex idx;
    ASSERT_EQ(idx.CountSources(*w, x1), 1u);

    w.reset();
    w.emplace();
    const auto [x2, y2] = MakePair(*w, true);
    // Equal versions: an index keyed on the address takes the World as checked and answers from its own lists.
    ASSERT_EQ(w->GetStructuralChangeVersion(), structure);
    ASSERT_EQ(w->GetGlobalSystemVersion(), grants);
    EXPECT_EQ(idx.CountSources(*w, x2), 0u);
    EXPECT_EQ(idx.CountSources(*w, y2), 1u);
}

TEST(RelationIndex, EmptyListsAreFreedOnlyWhenTheyOutnumberTheListsInUse) {
    World w;
    ParentIndex idx;
    std::vector<EntityHandle> roots;
    std::vector<EntityHandle> children;
    for (std::size_t i = 0; i < 8; ++i) {
        roots.push_back(MakeNode(w));
        children.push_back(MakeNode(w, roots.back()));
    }
    w.ProcessCommands();
    idx.GetSources(w, roots[0]);
    ASSERT_EQ(RelationIndexTestAccess::ListCount(idx), 8u);

    // One empty list of eight stays for reuse.
    w.AddComponentImmediate(children[0], Parent{roots[7]});
    EXPECT_EQ(idx.GetSources(w, roots[0]), nullptr);
    EXPECT_EQ(RelationIndexTestAccess::ListCount(idx), 8u);

    // Five empty lists of eight are freed.
    for (std::size_t i = 1; i < 5; ++i) w.AddComponentImmediate(children[i], Parent{roots[7]});
    EXPECT_EQ(idx.CountSources(w, roots[7]), 6u);
    EXPECT_EQ(RelationIndexTestAccess::ListCount(idx), 3u);
}

// ---------------------------------------------------------------------------
// A component hook runs under the World's lock, so a read in a hook must not wait
// on that lock. Each test makes its write on a worker and fails on a timeout.
// ---------------------------------------------------------------------------
namespace {
// A hook gets no user data: it reaches the index through this state.
struct HookRead {
    ParentIndex* Index = nullptr;
    World* Owner = nullptr;
    EntityHandle Target;
    std::size_t Count = ~std::size_t{0};
};
HookRead g_HookRead;

void CountSourcesInHook(EntityHandle, Parent&) {
    g_HookRead.Count = g_HookRead.Index->CountSources(*g_HookRead.Owner, g_HookRead.Target);
}

// False when `write` did not end in time. The worker then holds the World's lock
// for good, so the caller must not destroy that World.
template <class Write>
bool EndsInTime(Write write) {
    std::packaged_task<void()> task(std::move(write));
    std::future<void> done = task.get_future();
    std::thread worker(std::move(task));
    if (done.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
        worker.detach();
        return false;
    }
    worker.join();
    return true;
}
} // namespace

TEST(RelationIndex, SetHookReadSeesTheValueTheHookIsFor) {
    auto t = std::make_unique<WarmTree>();
    t->w.RegisterOnSet<Parent>(CountSourcesInHook);
    t->Read();
    g_HookRead = {&t->idx, &t->w, t->root};

    WarmTree& tree = *t;
    if (!EndsInTime([&tree] { tree.w.AddComponentImmediate(tree.b, Parent{tree.root}); })) {
        (void)t.release();
        FAIL() << "GetSources in a Set hook waits on the World's lock";
    }
    EXPECT_EQ(g_HookRead.Count, 2u);
}

TEST(RelationIndex, AddHookReadSeesARowAddedToAnArchetypeThatExists) {
    auto t = std::make_unique<WarmTree>();
    t->w.RegisterOnAdd<Parent>(CountSourcesInHook);
    t->Read();
    g_HookRead = {&t->idx, &t->w, t->root};

    // The bystander holds Position only: it moves into the archetype of `a`.
    WarmTree& tree = *t;
    if (!EndsInTime([&tree] { tree.w.AddComponentImmediate(tree.bystander, Parent{tree.root}); })) {
        (void)t.release();
        FAIL() << "GetSources in an Add hook waits on the World's lock";
    }
    EXPECT_EQ(g_HookRead.Count, 2u);
    EXPECT_EQ(tree.idx.CountSources(tree.w, tree.root), 2u);
}

TEST(RelationIndex, AddHookReadMissesARowInANewArchetypeUntilTheAddEnds) {
    auto t = std::make_unique<LoneChildTree>();
    auto loose = t->w.Create();
    loose.Set(Velocity{});
    t->w.ProcessCommands();
    t->w.RegisterOnAdd<Parent>(CountSourcesInHook);
    t->Read();
    g_HookRead = {&t->idx, &t->w, t->a};

    // No archetype holds Velocity and Parent without Position: the add makes one.
    LoneChildTree& tree = *t;
    const EntityHandle made = loose.GetHandle();
    if (!EndsInTime([&tree, made] { tree.w.AddComponentImmediate(made, Parent{tree.a}); })) {
        (void)t.release();
        FAIL() << "GetSources in an Add hook waits on the World's lock";
    }
    EXPECT_EQ(g_HookRead.Count, 2u);

    // The destroy evens out the row count: only the stamp of the add shows it.
    tree.w.DestroyEntityImmediate(tree.lone);
    tree.ExpectReplacedBy(made);
}

TEST(RelationIndex, AddHookReadAfterInvalidateMissesARowInANewArchetypeUntilTheAddEnds) {
    auto t = std::make_unique<LoneChildTree>();
    auto loose = t->w.Create();
    loose.Set(Velocity{});
    t->w.ProcessCommands();
    t->w.RegisterOnAdd<Parent>(CountSourcesInHook);
    t->Read();
    t->idx.Invalidate();
    g_HookRead = {&t->idx, &t->w, t->a};

    // The hook's check rebuilds with no lock: it must not move the row gate past the new archetype's stamp.
    LoneChildTree& tree = *t;
    const EntityHandle made = loose.GetHandle();
    if (!EndsInTime([&tree, made] { tree.w.AddComponentImmediate(made, Parent{tree.a}); })) {
        (void)t.release();
        FAIL() << "GetSources in an Add hook after Invalidate waits on the World's lock";
    }
    EXPECT_EQ(g_HookRead.Count, 2u);

    tree.w.DestroyEntityImmediate(tree.lone);
    tree.ExpectReplacedBy(made);
}
