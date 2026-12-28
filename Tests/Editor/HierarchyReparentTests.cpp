#include <gtest/gtest.h>

#include <vector>

#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Hierarchy/HierarchyReparent.h"
#include "UndoRedo/ReparentReorderEntitiesCommand.h"

#include "Components/Hierarchy.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"

using GameEngine::Components::HierarchyOrder;
using GameEngine::Components::Parent;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Editor::ChildrenInHierarchyOrder;
using GameEngine::Editor::InsertIndexBesideSibling;
using GameEngine::Editor::MoveEntitiesKeepingWorldPose;

namespace
{

// An open row O with the children C, D and E, in that order.
class HierarchyReparentTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Open = Spawn({}, 0);
        m_First = Spawn(m_Open, 0);
        m_Second = Spawn(m_Open, 10);
        m_Third = Spawn(m_Open, 20);
    }

    EntityHandle Spawn(EntityHandle parent, int order)
    {
        const EntityHandle e = m_World.CreateEntity();
        m_World.AddComponentImmediate(e, HierarchyOrder{order});
        if (parent.IsValid())
            m_World.AddComponentImmediate(e, Parent{parent});
        return e;
    }

    // Drops `moved` before `target` (after it when `afterTarget`), as the Hierarchy does, and gives back the
    // children of O in their new order.
    std::vector<EntityHandle> DropBeside(EntityHandle target, bool afterTarget, std::vector<EntityHandle> moved)
    {
        const std::size_t index = InsertIndexBesideSibling(m_World, m_Open, target, afterTarget, moved);
        MoveEntitiesKeepingWorldPose(m_World, moved, m_Open, index);
        return ChildrenInHierarchyOrder(m_World, m_Open);
    }

    World m_World;
    EntityHandle m_Open{};
    EntityHandle m_First{};
    EntityHandle m_Second{};
    EntityHandle m_Third{};
};

} // namespace

// The bottom edge of O is the gap before its first child C. A drag of C itself released there leaves C
// first: the target moves, so its place is the count of the children before it that stay.
TEST_F(HierarchyReparentTest, ADropBeforeTheMovedFirstChildKeepsItFirst)
{
    EXPECT_EQ(DropBeside(m_First, /*afterTarget=*/false, {m_First}),
              (std::vector<EntityHandle>{m_First, m_Second, m_Third}))
        << "the dragged first child went to the end of its parent's children";
}

TEST_F(HierarchyReparentTest, ADropAfterAMovedChildKeepsItInItsPlace)
{
    EXPECT_EQ(DropBeside(m_Second, /*afterTarget=*/true, {m_Second}),
              (std::vector<EntityHandle>{m_First, m_Second, m_Third}));
}

// A target that stays: before it takes its index among the children that stay, after it the next one.
TEST_F(HierarchyReparentTest, ADropBesideAChildThatStaysLandsNextToIt)
{
    EXPECT_EQ(DropBeside(m_Third, /*afterTarget=*/false, {m_First}),
              (std::vector<EntityHandle>{m_Second, m_First, m_Third}));
    EXPECT_EQ(DropBeside(m_Second, /*afterTarget=*/true, {m_Third}),
              (std::vector<EntityHandle>{m_Second, m_Third, m_First}));
}

// The new row is moved before the editor gave it its place, and another object comes after it.
TEST_F(HierarchyReparentTest, TheUndoOfAMoveOfANewRowPutsItBackIntoItsRow)
{
    const EntityHandle added = m_World.CreateEntity();
    m_World.AddComponentImmediate(added, Parent{m_Open});
    const std::vector<EntityHandle> moved{added};
    GameEngine::Editor::ReparentReorderEntitiesCommand step(
        "Reorder", &m_World, nullptr, moved, MoveEntitiesKeepingWorldPose(m_World, moved, m_Open, 0));
    const EntityHandle later = m_World.CreateEntity();
    m_World.AddComponentImmediate(later, Parent{m_Open});
    GameEngine::Editor::GivePlacesToNewRows(m_World);
    ASSERT_EQ(ChildrenInHierarchyOrder(m_World, m_Open),
              (std::vector<EntityHandle>{added, m_First, m_Second, m_Third, later}));

    step.Undo();
    GameEngine::Editor::GivePlacesToNewRows(m_World);
    EXPECT_EQ(ChildrenInHierarchyOrder(m_World, m_Open),
              (std::vector<EntityHandle>{m_First, m_Second, m_Third, added, later}));
}
