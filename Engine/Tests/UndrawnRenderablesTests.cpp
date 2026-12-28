#include <gtest/gtest.h>

#include "ECSModules/Rendering/Systems/UndrawnRenderables.h"

#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using ECS::EntityHandle;

namespace
{
UndrawnRenderables::Entry EntryOf(uint32 index, RenderableState state, uint64 digest,
                                  uint32 slot = Rendering::GPUScene::kInvalidInstanceIndex)
{
    return {EntityHandle{index, 1u}, {}, {}, digest, slot, state};
}
} // namespace

// The states and the entries without a row are counted, whatever the order of the edits.
TEST(UndrawnRenderablesTest, CountsEachStateAndTheEntriesWithoutARow)
{
    UndrawnRenderables undrawn;
    const std::vector<UndrawnRenderables::Entry> first{EntryOf(9, RenderableState::WaitsForMesh, 1u),
                                                       EntryOf(2, RenderableState::PendingPipeline, 2u, 5u)};
    const std::vector<UndrawnRenderables::Entry> second{EntryOf(4, RenderableState::PendingPose, 0u),
                                                        EntryOf(1, RenderableState::HeldByHlod, 0u),
                                                        EntryOf(7, RenderableState::Refused, 4u)};
    undrawn.Add(first);
    undrawn.Add(second);

    EXPECT_EQ(undrawn.PendingCount(), 2u);
    EXPECT_EQ(undrawn.RowlessCount(), 4u);
    EXPECT_EQ(undrawn.Count(RenderableState::WaitsForMesh), 1u);
    EXPECT_EQ(undrawn.Count(RenderableState::Refused), 1u);
    ASSERT_EQ(undrawn.Entries().size(), 5u);
    for (std::size_t i = 1; i < undrawn.Entries().size(); ++i)
        EXPECT_LT(undrawn.Entries()[i - 1].Entity, undrawn.Entries()[i].Entity);
    EXPECT_TRUE(undrawn.OwnsRow(EntityHandle{2, 1u}));
    EXPECT_FALSE(undrawn.OwnsRow(EntityHandle{2, 2u})) << "another version of an entity is another entity";
    EXPECT_FALSE(undrawn.OwnsRow(EntityHandle{4, 1u})) << "it has an entry and no row";
    EXPECT_FALSE(undrawn.OwnsRow(EntityHandle{10, 1u}));

    undrawn.Clear();
    EXPECT_EQ(undrawn.PendingCount(), 0u);
    EXPECT_EQ(undrawn.RowlessCount(), 0u);
    EXPECT_TRUE(undrawn.Entries().empty());
}

// The digest term of an entry with a row belongs to the row, so a removal returns the terms of the others alone.
TEST(UndrawnRenderablesTest, ARemovalReturnsTheDigestTermsOfTheEntriesWithoutARow)
{
    UndrawnRenderables undrawn;
    const std::vector<UndrawnRenderables::Entry> entries{
        EntryOf(1, RenderableState::WaitsForMesh, 10u), EntryOf(2, RenderableState::WaitsForMaterial, 20u),
        EntryOf(3, RenderableState::PendingMaterial, 40u, 8u), EntryOf(4, RenderableState::Refused, 80u)};
    undrawn.Add(entries);

    const std::vector<EntityHandle> leaving{EntityHandle{1, 1u}, EntityHandle{3, 1u}, EntityHandle{4, 2u}};
    EXPECT_EQ(undrawn.Remove(leaving), 10u) << "another version of an entity is another entity";
    EXPECT_EQ(undrawn.RowlessCount(), 2u);
    EXPECT_EQ(undrawn.PendingCount(), 0u);

    EXPECT_EQ(undrawn.RemoveIf([](const UndrawnRenderables::Entry& entry)
                               { return entry.State == RenderableState::Refused; }),
              80u);
    ASSERT_EQ(undrawn.Entries().size(), 1u);
    EXPECT_EQ(undrawn.Entries()[0].Entity, (EntityHandle{2, 1u}));
}
