// A Hierarchy row's tree id names an entity, the root row or a ghost row. An entity's tree id decodes to
// the same entity. A ghost row's tree id stands in for an entity that is only in the version control
// baseline; its version half is zero, so every decoder of a tree id reads it as no entity.

#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"

#include <gtest/gtest.h>

#include <cstdint>

using GameEngine::Editor::DecodeHierarchyTreeId;
using GameEngine::Editor::EncodeHierarchyTreeId;
using GameEngine::Editor::GhostTreeIdIndex;
using GameEngine::Editor::IsGhostTreeId;
using GameEngine::Editor::kHierarchyRootTreeId;
using GameEngine::Editor::MakeGhostTreeId;
namespace ECS = GameEngine::ECS;

TEST(HierarchyTreeIdTest, AnEntityTreeIdDecodesToTheSameEntity)
{
    const ECS::EntityIndex lastIndex = static_cast<ECS::EntityIndex>(ECS::kMaxEntities - 1);
    // A version of 2^30 or more sets bit 62 of the tree id, which no flag of a ghost row may use.
    for (const ECS::EntityHandle entity : {ECS::EntityHandle(0, 1), ECS::EntityHandle(5123, 7),
                                           ECS::EntityHandle(7, 1u << 30), ECS::EntityHandle(lastIndex, ECS::kMaxEntityVersion)})
    {
        const GameEngine::TreeId treeId = EncodeHierarchyTreeId(entity);
        EXPECT_EQ(DecodeHierarchyTreeId(treeId), entity) << entity.ToString();
        EXPECT_NE(treeId, kHierarchyRootTreeId);
        EXPECT_FALSE(IsGhostTreeId(treeId)) << entity.ToString();
    }
    EXPECT_FALSE(IsGhostTreeId(kHierarchyRootTreeId));
}

TEST(HierarchyTreeIdTest, AGhostRowDecodesToNoEntity)
{
    // 0xFFFFFFFE is the largest ghost index: the low 32 bits hold the index plus 1.
    for (const std::uint32_t ghostIndex : {0u, 41u, 0xFFFFFFFEu})
    {
        const GameEngine::TreeId ghost = MakeGhostTreeId(ghostIndex);
        EXPECT_TRUE(IsGhostTreeId(ghost));
        EXPECT_NE(ghost, 0u);
        EXPECT_EQ(GhostTreeIdIndex(ghost), ghostIndex);
        EXPECT_FALSE(DecodeHierarchyTreeId(ghost).IsValid()) << "ghost row " << ghostIndex;
    }
}
