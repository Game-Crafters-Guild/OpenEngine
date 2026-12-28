#include <gtest/gtest.h>

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/ECSTemplates.h"
#include "TestComponents.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/ScopedAllocationFault.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <new>
#include <optional>

using namespace GameEngine::ECS;
using GameEngine::Components::HierarchyOrder;
using GameEngine::Components::Parent;
using GameEngine::Components::ParentRelationIndex;
using GameEngine::Components::ChildrenOf;
using GameEngine::Components::DescendantsOf;
using GameEngine::Components::DestroySubtreeImmediate;
using GameEngine::Components::IsDescendantOf;
using GameEngine::Components::PrecedesInHierarchy;
using GameEngine::ECS::test::Position;
using GameEngine::ECS::test::Velocity;
using GameEngine::Memory::AllocationCountScope;
using GameEngine::Memory::CountWindow;
using GameEngine::Memory::Testing::FaultRepeat;
using GameEngine::Memory::Testing::ScopedAllocationFault;

namespace {

static EntityHandle MakeNode(World& w, EntityHandle parent = {}) {
    auto e = w.Create();
    e.Set(Position{0, 0, 0});
    if (parent.IsValid()) e.Set(Parent{parent});
    return e.GetHandle();
}

static bool Contains(const std::vector<EntityHandle>& v, EntityHandle e) {
    return std::find(v.begin(), v.end(), e) != v.end();
}

// As DisabledInHierarchySystem names it in a running world.
static void SetParentRelation(World& w) {
    AutoComponentRegistrar<Parent>::EnsureRegistered();
    w.SetParentRelation(GetComponentTypeId<Parent>(), static_cast<std::uint32_t>(offsetof(Parent, Entity)));
}

// A chain that is deeper than the passes of a stateless walk, with twigs of one and two entities on its links, and
// single entities between them. The chain changes its archetype on the way.
static std::vector<EntityHandle> MakeDeepForest(World& w) {
    constexpr int kChain = static_cast<int>(GameEngine::Components::kMaxWalkPasses) + 20;
    std::vector<EntityHandle> nodes{MakeNode(w)};
    for (int depth = 1; depth < kChain; ++depth) {
        const EntityHandle above = nodes.back();
        MakeNode(w);
        if (depth % 3 == 0) MakeNode(w, MakeNode(w, above));
        if (depth % 5 == 0) MakeNode(w, above);
        nodes.push_back(MakeNode(w, above));
    }
    w.ProcessCommands();
    for (std::size_t depth = 1; depth < nodes.size(); depth += 4) w.AddComponentImmediate(nodes[depth], Velocity{});
    return nodes;
}

std::vector<EntityHandle> removedOrder;
EntityHandle denyAllocationsAfter;
std::optional<ScopedAllocationFault> deniedAllocations;

// Records the removal order. After `denyAllocationsAfter` is removed, every allocation fails.
static void RecordRemoval(EntityHandle entity, Position&) {
    removedOrder.push_back(entity);
    if (entity == denyAllocationsAfter) deniedAllocations.emplace(0, 1, FaultRepeat::Every);
}

} // namespace

TEST(HierarchyQueries, ChildrenOf_ReturnsDirectChildrenOnly) {
    World w;
    auto root = MakeNode(w);
    auto childA = MakeNode(w, root);
    auto childB = MakeNode(w, root);
    auto grandchild = MakeNode(w, childA);
    auto unrelated = MakeNode(w);
    w.ProcessCommands();

    auto kids = ChildrenOf(w, root);

    EXPECT_EQ(kids.size(), 2u);
    EXPECT_TRUE(Contains(kids, childA));
    EXPECT_TRUE(Contains(kids, childB));
    EXPECT_FALSE(Contains(kids, grandchild));
    EXPECT_FALSE(Contains(kids, unrelated));
}

TEST(HierarchyQueries, ChildrenOf_OutParamReusesBuffer) {
    World w;
    auto root = MakeNode(w);
    MakeNode(w, root);
    MakeNode(w, root);
    w.ProcessCommands();

    std::vector<EntityHandle> buf;
    buf.reserve(64);
    const auto capacityBefore = buf.capacity();
    ChildrenOf(w, root, buf);
    EXPECT_EQ(buf.size(), 2u);
    EXPECT_GE(buf.capacity(), capacityBefore);
}

TEST(HierarchyQueries, ChildrenOf_InvalidParentReturnsEmpty) {
    World w;
    MakeNode(w);
    w.ProcessCommands();

    auto kids = ChildrenOf(w, EntityHandle{});
    EXPECT_TRUE(kids.empty());
}

TEST(HierarchyQueries, DescendantsOf_WalksEntireSubtree) {
    World w;
    auto root = MakeNode(w);
    auto childA = MakeNode(w, root);
    auto childB = MakeNode(w, root);
    auto grandA = MakeNode(w, childA);
    auto grandB = MakeNode(w, childA);
    auto greatGrand = MakeNode(w, grandA);
    auto unrelated = MakeNode(w);
    w.ProcessCommands();

    auto desc = DescendantsOf(w, root);

    EXPECT_EQ(desc.size(), 5u);
    EXPECT_TRUE(Contains(desc, childA));
    EXPECT_TRUE(Contains(desc, childB));
    EXPECT_TRUE(Contains(desc, grandA));
    EXPECT_TRUE(Contains(desc, grandB));
    EXPECT_TRUE(Contains(desc, greatGrand));
    EXPECT_FALSE(Contains(desc, root));
    EXPECT_FALSE(Contains(desc, unrelated));
}

TEST(HierarchyQueries, DescendantsOf_EmptyForLeaf) {
    World w;
    auto root = MakeNode(w);
    auto leaf = MakeNode(w, root);
    w.ProcessCommands();

    auto desc = DescendantsOf(w, leaf);
    EXPECT_TRUE(desc.empty());
}

TEST(HierarchyQueries, IsDescendantOf_DirectAndIndirect) {
    World w;
    auto root = MakeNode(w);
    auto mid = MakeNode(w, root);
    auto leaf = MakeNode(w, mid);
    auto sibling = MakeNode(w, root);
    w.ProcessCommands();

    EXPECT_TRUE(IsDescendantOf(w, mid, root));
    EXPECT_TRUE(IsDescendantOf(w, leaf, root));
    EXPECT_TRUE(IsDescendantOf(w, leaf, mid));
    EXPECT_TRUE(IsDescendantOf(w, sibling, root));

    EXPECT_FALSE(IsDescendantOf(w, root, leaf));
    EXPECT_FALSE(IsDescendantOf(w, mid, leaf));
    EXPECT_FALSE(IsDescendantOf(w, sibling, mid));
    EXPECT_FALSE(IsDescendantOf(w, root, root));
}

TEST(HierarchyQueries, IsDescendantOf_UnrelatedHandleReturnsFalse) {
    World w;
    auto root = MakeNode(w);
    auto mid = MakeNode(w, root);
    auto child = MakeNode(w, mid);
    w.ProcessCommands();

    // A handle that does not appear anywhere in child's ancestry must not match.
    EXPECT_FALSE(IsDescendantOf(w, child, EntityHandle(999u, 0)));
}

TEST(HierarchyQueries, DescendantsOf_TerminatesOnCycle) {
    World w;
    auto a = MakeNode(w);
    auto b = MakeNode(w);
    w.ProcessCommands();

    // Close the cycle a -> b -> a so DescendantsOf would infinite-loop without a visited set.
    w.AddComponentImmediate(a, Parent{b});
    w.AddComponentImmediate(b, Parent{a});
    w.ProcessCommands();

    auto desc = DescendantsOf(w, a);
    // With the cycle, reachable-from-a is just {b}: b is a child of a (has Parent{a}).
    // The back-edge from a to b would push a again, but visited-set skips it.
    EXPECT_EQ(desc.size(), 1u);
    EXPECT_TRUE(Contains(desc, b));
}

TEST(HierarchyQueries, IsDescendantOf_BoundedByDepthOnCycle) {
    // Manufacture a cycle by swapping Parent pointers. The depth cap must
    // return false rather than spinning forever.
    World w;
    auto a = MakeNode(w);
    auto b = MakeNode(w);
    w.ProcessCommands();

    // Close the cycle: a -> b -> a
    w.AddComponentImmediate(a, Parent{b});
    w.AddComponentImmediate(b, Parent{a});

    auto unrelated = MakeNode(w);
    w.ProcessCommands();

    EXPECT_FALSE(IsDescendantOf(w, a, unrelated));
    EXPECT_FALSE(IsDescendantOf(w, b, unrelated));
}

TEST(HierarchyQueries, IsDescendantOf_DepthCapReturnsFalseBeyondLimit) {
    // Build a chain deeper than kMaxHierarchyDepth. The farthest ancestor is
    // genuinely reachable, but the cap should give up before finding it.
    using GameEngine::Components::kMaxHierarchyDepth;
    World w;
    auto root = MakeNode(w);
    EntityHandle cur = root;
    for (std::size_t i = 1; i < kMaxHierarchyDepth + 10; ++i) {
        cur = MakeNode(w, cur);
    }
    w.ProcessCommands();

    // Walk 100 up from leaf — far inside the cap — and check that ancestor is found.
    EntityHandle probe = cur;
    for (int i = 0; i < 100; ++i) {
        auto* p = w.GetComponent<Parent>(probe);
        if (!p || !p->Entity.IsValid()) break;
        probe = p->Entity;
    }
    EXPECT_TRUE(IsDescendantOf(w, cur, probe));

    // The true root is beyond the cap, so the helper gives up.
    EXPECT_FALSE(IsDescendantOf(w, cur, root));
}

// ---------------------------------------------------------------------------
// Indexed overloads — must produce identical output to the stateless ones.
// ---------------------------------------------------------------------------

TEST(HierarchyQueries, ChildrenOf_Indexed_MatchesStateless) {
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    auto b = MakeNode(w, root);
    MakeNode(w, a); // grandchild, excluded
    MakeNode(w);    // unrelated
    w.ProcessCommands();

    std::vector<EntityHandle> stateless, indexed;
    ChildrenOf(w, root, stateless);

    ParentRelationIndex idx;
    ChildrenOf(w, root, idx, indexed);

    EXPECT_EQ(stateless.size(), indexed.size());
    for (auto e : stateless) EXPECT_TRUE(Contains(indexed, e));
    EXPECT_TRUE(Contains(indexed, a));
    EXPECT_TRUE(Contains(indexed, b));
}

TEST(HierarchyQueries, DescendantsOf_Indexed_MatchesStateless) {
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    auto b = MakeNode(w, root);
    auto gA = MakeNode(w, a);
    MakeNode(w, gA); // great-grandchild
    MakeNode(w);     // unrelated
    w.ProcessCommands();

    auto c = MakeNode(w, root);
    w.AddComponentImmediate(b, Velocity{}); // b and its siblings are in two archetypes
    MakeNode(w, b);
    MakeNode(w, c);
    w.ProcessCommands();

    std::vector<EntityHandle> stateless, indexed;
    DescendantsOf(w, root, stateless);

    ParentRelationIndex idx;
    DescendantsOf(w, root, idx, indexed);
    EXPECT_EQ(indexed, stateless) << "the same entities in the same order";

    w.AddComponentImmediate(gA, Parent{c});
    DescendantsOf(w, root, stateless);
    DescendantsOf(w, root, idx, indexed);
    EXPECT_EQ(indexed, stateless) << "the same order after a move to another parent";
}

TEST(HierarchyQueries, DescendantsOf_GivesTheSameWalkInADeepTree) {
    for (const bool hasRelation : {false, true}) {
        World w;
        if (hasRelation) SetParentRelation(w);
        const std::vector<EntityHandle> chain = MakeDeepForest(w);
        ParentRelationIndex idx;
        std::vector<EntityHandle> stateless, indexed;
        for (const EntityHandle node : chain) {
            DescendantsOf(w, node, stateless);
            DescendantsOf(w, node, idx, indexed);
            ASSERT_EQ(stateless, indexed) << "relation " << hasRelation << ", entity " << node.Index;
        }
    }
}

TEST(HierarchyQueries, DescendantsOf_SeveralAncestors_LeavesOutABranch) {
    World w;
    SetParentRelation(w);
    const EntityHandle a = MakeNode(w);
    const EntityHandle b = MakeNode(w);
    const EntityHandle lone = MakeNode(w);
    const EntityHandle b1 = MakeNode(w, b);
    const EntityHandle a1 = MakeNode(w, a);
    const EntityHandle a2 = MakeNode(w, a);
    const EntityHandle underA1 = MakeNode(w, a1);
    MakeNode(w, a2);
    w.ProcessCommands();

    std::vector<EntityHandle> below;
    DescendantsOf(w, std::vector{a, lone, b}, [a2](EntityHandle child) { return child != a2; }, below);

    EXPECT_EQ(below, (std::vector<EntityHandle>{a1, b1, underA1}));
}

// The despawn of a bullet and the copy of a crate ask this in a world of any size.
TEST(HierarchyQueries, DescendantsOf_AnEntityWithoutAChildAsksNoMemory) {
    World w;
    SetParentRelation(w);
    MakeNode(w, MakeNode(w));
    const EntityHandle bullet = MakeNode(w);
    w.ProcessCommands();
    std::vector<EntityHandle> out;
    DescendantsOf(w, bullet, out); // The first question reads the links.

    std::uint64_t requests = 0;
    {
        AllocationCountScope scope(CountWindow::ThisThread);
        DescendantsOf(w, bullet, out);
        requests = scope.Count();
    }

    EXPECT_EQ(requests, 0u);
    EXPECT_TRUE(out.empty());
}

TEST(HierarchyQueries, DescendantsOf_Indexed_AsksNoMemoryOnceTheOutputHasGrown) {
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    auto b = MakeNode(w, root);
    MakeNode(w, a);
    MakeNode(w, b);
    MakeNode(w, MakeNode(w)); // an unrelated pair
    w.ProcessCommands();

    ParentRelationIndex idx;
    std::vector<EntityHandle> out;
    DescendantsOf(w, root, idx, out); // builds the index and grows `out`
    std::uint64_t requests = 0;
    {
        AllocationCountScope scope(CountWindow::ThisThread);
        DescendantsOf(w, root, idx, out);
        requests = scope.Count();
    }
    EXPECT_EQ(requests, 0u);
    EXPECT_EQ(out.size(), 4u);
}

TEST(HierarchyQueries, DescendantsOf_Indexed_HandlesCycle) {
    World w;
    auto a = MakeNode(w);
    auto b = MakeNode(w);
    w.ProcessCommands();
    w.AddComponentImmediate(a, Parent{b});
    w.AddComponentImmediate(b, Parent{a});
    w.ProcessCommands();

    std::vector<EntityHandle> indexed;
    ParentRelationIndex idx;
    DescendantsOf(w, a, idx, indexed);
    // From a the walk reaches b once; the walk skips a when b's children lead back to it.
    EXPECT_EQ(indexed.size(), 1u);
    EXPECT_TRUE(Contains(indexed, b));
}

TEST(HierarchyQueries, DescendantsOf_Indexed_ReusesAcrossCalls) {
    // Same index instance across multiple queries — cache must not leak or
    // miss updates after a structural change.
    World w;
    auto root = MakeNode(w);
    auto a = MakeNode(w, root);
    w.ProcessCommands();

    ParentRelationIndex idx;
    std::vector<EntityHandle> r1;
    DescendantsOf(w, root, idx, r1);
    EXPECT_EQ(r1.size(), 1u);

    auto b = MakeNode(w, root);
    w.ProcessCommands();
    std::vector<EntityHandle> r2;
    DescendantsOf(w, root, idx, r2);
    EXPECT_EQ(r2.size(), 2u);
    EXPECT_TRUE(Contains(r2, a));
    EXPECT_TRUE(Contains(r2, b));
}

TEST(HierarchyQueries, DestroySubtreeImmediate_PreparesTheWholeTreeBeforeAnyOnRemove) {
    World w;
    w.RegisterOnRemove<Position>(RecordRemoval);
    w.EnableLifecycleEvents<Velocity>();
    auto root = MakeNode(w);
    auto child = MakeNode(w, root);
    auto grandchild = MakeNode(w, child);
    w.ProcessCommands();
    // Only the grandchild needs Removed-event capacity, so only its preparation allocates.
    w.AddComponentImmediate(grandchild, Velocity{});
    removedOrder.clear();
    removedOrder.reserve(3);
    denyAllocationsAfter = child;

    bool rejected = false;
    try {
        DestroySubtreeImmediate(w, root);
    } catch (const std::bad_alloc&) {
        rejected = true;
    }
    deniedAllocations.reset();

    EXPECT_FALSE(rejected);
    EXPECT_FALSE(w.IsValid(root));
    EXPECT_FALSE(w.IsValid(child));
    EXPECT_FALSE(w.IsValid(grandchild));
    EXPECT_EQ(removedOrder, (std::vector<EntityHandle>{child, grandchild, root}));
}

// At 300 km a float step is 31 mm; the offset rounds to float only after the subtraction in double.
TEST(HierarchyQueries, ReparentKeepingWorldPose_FarParentGivesTheOffsetInFloatPrecision) {
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::WorldPosition;
    World w;
    WorldTransform parentPose{};
    parentPose.Position = WorldPosition{300000.1234567, 1200.0, -299000.0};
    WorldTransform childPose{};
    childPose.Position = WorldPosition{300000.1234567 + 1.3, 1200.0 - 0.7, -299000.0 + 2.2};
    auto parentEntity = w.Create();
    parentEntity.Set(parentPose);
    auto childEntity = w.Create();
    childEntity.Set(childPose);
    w.ProcessCommands();

    GameEngine::Components::ReparentKeepingWorldPose(w, childEntity.GetHandle(), parentEntity.GetHandle());

    const Transform* local = w.GetComponent<Transform>(childEntity.GetHandle());
    ASSERT_NE(local, nullptr);
    EXPECT_NEAR(local->Position.X, 1.3, 1e-6);
    EXPECT_NEAR(local->Position.Y, -0.7, 1e-6);
    EXPECT_NEAR(local->Position.Z, 2.2, 1e-6);
}

TEST(HierarchyQueries, ComputeWorldPose_ChildOfAFarParentIsExactInDouble) {
    using GameEngine::Components::Transform;
    using GameEngine::Mathematics::WorldPosition;
    World w;
    Transform rootLocal{};
    rootLocal.Position = WorldPosition{300000.0001, 2.5, -299000.0003};
    Transform childLocal{};
    childLocal.Position = WorldPosition{0.5, 0.0, 0.0};
    auto root = w.Create();
    root.Set(rootLocal);
    auto child = w.Create();
    child.Set(childLocal);
    child.Set(Parent{root.GetHandle()});
    w.ProcessCommands();

    const auto parentPose = GameEngine::Components::ComputeWorldPose(w, root.GetHandle());
    const auto childPose = GameEngine::Components::ComputeWorldPose(w, child.GetHandle());

    EXPECT_EQ(childPose.GetPosition().X, 300000.5001);
    EXPECT_EQ(childPose.GetPosition().Y, 2.5);
    EXPECT_EQ(childPose.GetPosition().Z, -299000.0003);
    EXPECT_EQ(GameEngine::Components::LocalPositionUnder(parentPose, childPose.GetPosition()).X, 0.5);
}

TEST(HierarchyQueries, ComputeWorldPose_ComposesAtMostTheDepthCap) {
    using GameEngine::Components::kMaxHierarchyDepth;
    using GameEngine::Components::Transform;
    World w;
    Transform step{};
    step.Position = GameEngine::Mathematics::WorldPosition{1.0, 0.0, 0.0};
    EntityHandle current{};
    for (std::size_t i = 0; i < kMaxHierarchyDepth + 10; ++i) {
        auto node = w.Create();
        node.Set(step);
        if (current.IsValid()) node.Set(Parent{current});
        current = node.GetHandle();
    }
    w.ProcessCommands();

    EXPECT_EQ(GameEngine::Components::ComputeWorldPose(w, current).GetPosition().X, static_cast<double>(kMaxHierarchyDepth));
}

// LocalPositionUnder inverts the whole parent basis: under a rotated, scaled far parent, a world position goes
// back to itself within the double's rounding. A float path misses it by millimeters.
TEST(HierarchyQueries, LocalPositionUnder_RotatedScaledFarParentRoundTrips) {
    using GameEngine::Components::Transform;
    using GameEngine::Mathematics::WorldPosition;
    World w;
    auto root = w.Create();
    root.Set(Transform::FromTRS(WorldPosition{300000.0001, 2.5, -299000.0003},
                                GameEngine::Components::QuaternionFromEulerXYZDegrees(0.0f, 37.0f, 0.0f),
                                GameEngine::Mathematics::Vector3(2.0f, 1.0f, 0.5f)));
    w.ProcessCommands();
    const WorldPosition typed{300123.4567, 10.25, -298876.5433};
    const auto parentPose = GameEngine::Components::ComputeWorldPose(w, root.GetHandle());
    ASSERT_EQ(parentPose.GetPosition().X, 300000.0001);
    auto child = w.Create();
    child.Set(Transform::FromTRS(GameEngine::Components::LocalPositionUnder(parentPose, typed),
                                 GameEngine::Mathematics::Quaternion(), GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    child.Set(Parent{root.GetHandle()});
    w.ProcessCommands();

    const WorldPosition composed = GameEngine::Components::ComputeWorldPose(w, child.GetHandle()).GetPosition();
    EXPECT_NEAR(composed.X, typed.X, 1e-9);
    EXPECT_NEAR(composed.Y, typed.Y, 1e-9);
    EXPECT_NEAR(composed.Z, typed.Z, 1e-9);
}

// A move to the scene root makes the local Transform the exact world pose and keeps Padding at zero.
TEST(HierarchyQueries, ReparentKeepingWorldPose_ToTheRootCopiesTheWorldPoseExactly) {
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Quaternion;
    using GameEngine::Mathematics::Vector3;
    using GameEngine::Mathematics::WorldPosition;
    World w;
    auto parentEntity = w.Create();
    parentEntity.Set(WorldTransform{});
    const Transform rotatedAndScaled = Transform::FromTRS(WorldPosition{300000.1234567, -12.5, 7.25},
                                                          Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.7f),
                                                          Vector3(2.0f, 0.5f, 3.0f));
    WorldTransform childPose{};
    childPose.Position = rotatedAndScaled.Position;
    childPose.Basis = rotatedAndScaled.Basis;
    childPose.Version = 9u;
    auto childEntity = w.Create();
    childEntity.Set(childPose);
    childEntity.Set(Parent{parentEntity.GetHandle()});
    w.ProcessCommands();

    GameEngine::Components::ReparentKeepingWorldPose(w, childEntity.GetHandle(), EntityHandle{});

    EXPECT_EQ(w.GetComponent<Parent>(childEntity.GetHandle()), nullptr);
    const Transform* local = w.GetComponent<Transform>(childEntity.GetHandle());
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(0, std::memcmp(local, &childPose, GameEngine::Components::kTransformPoseBytes));
    EXPECT_EQ(local->Padding, 0u);
}

TEST(HierarchyQueries, LocalTransformUnder_RotatedScaledFarOffsetRoundTripsInDouble) {
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Quaternion;
    using GameEngine::Mathematics::Vector3;
    using GameEngine::Mathematics::WorldPosition;

    const Transform parentLocal = Transform::FromTRS(
        WorldPosition{10.0, 2.5, -5.0},
        GameEngine::Components::QuaternionFromEulerXYZDegrees(0.0f, 37.0f, 0.0f),
        Vector3(2.0f, 1.0f, 0.5f));
    WorldTransform parentWorld{};
    parentWorld.Position = parentLocal.Position;
    parentWorld.Basis = parentLocal.Basis;
    parentWorld.Version = 1u;

    const Transform placedLocal = Transform::FromTRS(
        WorldPosition{300123.456789, 10.25, -298876.543211},
        Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), 0.5f),
        Vector3(1.5f, 0.75f, 2.0f));
    WorldTransform placed{};
    placed.Position = placedLocal.Position;
    placed.Basis = placedLocal.Basis;
    placed.Version = 1u;

    const Transform local = GameEngine::Components::LocalTransformUnder(placed, &parentWorld);
    EXPECT_EQ(local.Padding, 0u);

    WorldTransform recomposed{};
    GameEngine::Components::ComposeWorldPose(parentWorld, local, recomposed);
    EXPECT_NEAR(recomposed.Position.X, placed.Position.X, 1e-8);
    EXPECT_NEAR(recomposed.Position.Y, placed.Position.Y, 1e-8);
    EXPECT_NEAR(recomposed.Position.Z, placed.Position.Z, 1e-8);
    const glm::mat3& actualBasis = recomposed.Basis.GetGLM();
    const glm::mat3& expectedBasis = placed.Basis.GetGLM();
    for (int column = 0; column < 3; ++column) {
        for (int row = 0; row < 3; ++row)
            EXPECT_NEAR(actualBasis[column][row], expectedBasis[column][row], 1e-5f);
    }
}

TEST(HierarchyQueries, LocalTransformAndPositionUnder_SmallUniformParentRoundTrip) {
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Matrix3x3;
    using GameEngine::Mathematics::WorldPosition;

    // Two nested 0.01 parents yield uniform scale 1e-4 (|det| ~ 1e-12), which is well-conditioned.
    WorldTransform parentWorld{};
    parentWorld.Position = WorldPosition{10.0, -5.0, 2.5};
    parentWorld.Basis = Matrix3x3(glm::mat3(1.0e-4f));

    WorldTransform placed{};
    placed.Position = WorldPosition{10.0003, -4.9998, 2.4996};
    placed.Basis = Matrix3x3(glm::mat3(2.0e-4f));

    const WorldPosition localPos = GameEngine::Components::LocalPositionUnder(parentWorld, placed.Position);
    const Transform local = GameEngine::Components::LocalTransformUnder(placed, &parentWorld);
    EXPECT_DOUBLE_EQ(local.Position.X, localPos.X);
    EXPECT_DOUBLE_EQ(local.Position.Y, localPos.Y);
    EXPECT_DOUBLE_EQ(local.Position.Z, localPos.Z);
    EXPECT_EQ(local.Padding, 0u);

    WorldTransform recomposed{};
    GameEngine::Components::ComposeWorldPose(parentWorld, local, recomposed);
    EXPECT_NEAR(recomposed.Position.X, placed.Position.X, 1e-12);
    EXPECT_NEAR(recomposed.Position.Y, placed.Position.Y, 1e-12);
    EXPECT_NEAR(recomposed.Position.Z, placed.Position.Z, 1e-12);
    EXPECT_NEAR(local.Basis.GetGLM()[0][0], 2.0f, 1e-4f);
    EXPECT_NEAR(local.Basis.GetGLM()[1][1], 2.0f, 1e-4f);
    EXPECT_NEAR(local.Basis.GetGLM()[2][2], 2.0f, 1e-4f);
}

TEST(HierarchyQueries, LocalTransformUnder_NearSingularParentReturnsOffsetWithPlacedBasis) {
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Matrix3x3;
    using GameEngine::Mathematics::WorldPosition;

    const glm::mat3 shearedSingular(glm::vec3(1.0f, 0.0f, 0.0f),
                                    glm::vec3(1.0f, 1.0e-7f, 0.0f),
                                    glm::vec3(0.0f, 0.0f, 1.0f));
    WorldTransform parentWorld{};
    parentWorld.Position = WorldPosition{1.0, 2.0, 3.0};
    parentWorld.Basis = Matrix3x3(shearedSingular);

    WorldTransform placed{};
    placed.Position = WorldPosition{15.0, 6.0, -4.0};
    placed.Basis = Matrix3x3::Identity();

    const Transform local = GameEngine::Components::LocalTransformUnder(placed, &parentWorld);
    EXPECT_DOUBLE_EQ(local.Position.X, 14.0);
    EXPECT_DOUBLE_EQ(local.Position.Y, 4.0);
    EXPECT_DOUBLE_EQ(local.Position.Z, -7.0);
    EXPECT_EQ(local.Padding, 0u);
    for (int column = 0; column < 3; ++column) {
        for (int row = 0; row < 3; ++row) {
            EXPECT_FLOAT_EQ(local.Basis.GetGLM()[column][row], placed.Basis.GetGLM()[column][row]);
        }
    }

    // Zero-column basis uses the same fallback rule.
    parentWorld.Basis = Matrix3x3(glm::mat3(glm::vec3(1.0f, 0.0f, 0.0f),
                                            glm::vec3(0.0f, 1.0f, 0.0f),
                                            glm::vec3(0.0f, 0.0f, 0.0f)));
    const Transform zeroColLocal = GameEngine::Components::LocalTransformUnder(placed, &parentWorld);
    EXPECT_DOUBLE_EQ(zeroColLocal.Position.X, 14.0);
    EXPECT_DOUBLE_EQ(zeroColLocal.Position.Y, 4.0);
    EXPECT_DOUBLE_EQ(zeroColLocal.Position.Z, -7.0);
}

TEST(HierarchyQueries, LocalPositionUnder_NearSingularParentReturnsOffset) {
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Matrix3x3;
    using GameEngine::Mathematics::WorldPosition;

    WorldTransform parentWorld{};
    parentWorld.Position = WorldPosition{1.0, 2.0, 3.0};
    parentWorld.Basis = Matrix3x3(glm::mat3(glm::vec3(1.0f, 0.0f, 0.0f),
                                            glm::vec3(1.0f, 1.0e-7f, 0.0f),
                                            glm::vec3(0.0f, 0.0f, 1.0f)));

    const WorldPosition worldPos{15.0, 6.0, -4.0};
    const WorldPosition localPos = GameEngine::Components::LocalPositionUnder(parentWorld, worldPos);
    EXPECT_DOUBLE_EQ(localPos.X, 14.0);
    EXPECT_DOUBLE_EQ(localPos.Y, 4.0);
    EXPECT_DOUBLE_EQ(localPos.Z, -7.0);
}

// The Hierarchy lists `entities` in this order: each one goes before every later one, and never after it.
static void ExpectListedInOrder(const World& w, std::initializer_list<EntityHandle> entities) {
    for (auto a = entities.begin(); a != entities.end(); ++a) {
        EXPECT_FALSE(PrecedesInHierarchy(w, *a, *a));
        for (auto b = a + 1; b != entities.end(); ++b) {
            EXPECT_TRUE(PrecedesInHierarchy(w, *a, *b)) << a - entities.begin() << " before " << b - entities.begin();
            EXPECT_FALSE(PrecedesInHierarchy(w, *b, *a)) << b - entities.begin() << " after " << a - entities.begin();
        }
    }
}

TEST(HierarchyQueries, PrecedesInHierarchy_OrdersSiblingsThenBranches) {
    World w;
    // Made in the reverse of the listed order, so the handles do not give the answer.
    const EntityHandle lastRoot = MakeNode(w);
    const EntityHandle firstRoot = MakeNode(w);
    const EntityHandle secondChild = MakeNode(w, firstRoot);
    const EntityHandle firstChild = MakeNode(w, firstRoot);
    const EntityHandle grandchild = MakeNode(w, firstChild);
    w.ProcessCommands();
    w.AddComponentImmediate(lastRoot, HierarchyOrder{10});
    w.AddComponentImmediate(firstRoot, HierarchyOrder{0});
    w.AddComponentImmediate(secondChild, HierarchyOrder{10});
    w.AddComponentImmediate(firstChild, HierarchyOrder{0});
    // The place of a child counts among its siblings only.
    w.AddComponentImmediate(grandchild, HierarchyOrder{99});

    ExpectListedInOrder(w, {firstRoot, firstChild, grandchild, secondChild, lastRoot});
}

TEST(HierarchyQueries, PrecedesInHierarchy_AnEntityWithNoOrderGoesAfterItsSiblingsAndTheHandleBreaksATie) {
    World w;
    const EntityHandle noOrder = MakeNode(w);
    const EntityHandle laterNoOrder = MakeNode(w);
    const EntityHandle last = MakeNode(w);
    const EntityHandle zero = MakeNode(w);
    const EntityHandle alsoZero = MakeNode(w);
    w.AddComponentImmediate(last, HierarchyOrder{std::numeric_limits<std::int32_t>::max()});
    w.AddComponentImmediate(zero, HierarchyOrder{0});
    w.AddComponentImmediate(alsoZero, HierarchyOrder{0});
    ExpectListedInOrder(w, {zero, alsoZero, last, noOrder, laterNoOrder});
}

TEST(HierarchyQueries, PrecedesInHierarchy_AChildOfADestroyedParentIsARoot) {
    World w;
    const EntityHandle parent = MakeNode(w);
    const EntityHandle orphan = MakeNode(w, parent);
    const EntityHandle root = MakeNode(w);
    w.ProcessCommands();
    w.AddComponentImmediate(parent, HierarchyOrder{20});
    w.AddComponentImmediate(orphan, HierarchyOrder{0});
    w.AddComponentImmediate(root, HierarchyOrder{10});
    ExpectListedInOrder(w, {root, parent, orphan});
    w.DestroyEntityImmediate(parent);
    ExpectListedInOrder(w, {orphan, root});
}

TEST(HierarchyQueries, PrecedesInHierarchy_TerminatesOnCycle) {
    World w;
    const EntityHandle a = MakeNode(w);
    const EntityHandle b = MakeNode(w, a);
    const EntityHandle root = MakeNode(w);
    w.ProcessCommands();
    w.AddComponentImmediate(a, Parent{b});
    EXPECT_NE(PrecedesInHierarchy(w, a, b), PrecedesInHierarchy(w, b, a));
    EXPECT_NE(PrecedesInHierarchy(w, a, root), PrecedesInHierarchy(w, root, a));
}
