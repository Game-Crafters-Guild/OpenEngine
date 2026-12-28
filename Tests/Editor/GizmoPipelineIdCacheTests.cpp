#include "SceneView/Gizmos/GizmoPipelineIdCache.h"

#include "Rendering/Core/Pipeline/PipelineCache.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

using GameEngine::Editor::SceneTools::GizmoPipelineIdCache;
using namespace GameEngine::Rendering;

namespace
{
GraphicsPipelineId InternLinePipeline(PipelineCache& cache, uint8_t firstVertexByte)
{
    GraphicsPipelineDesc desc;
    desc.Kind = GraphicsPipelineKind::VertexFragment;
    desc.VertexShader = std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{firstVertexByte, 2, 3});
    desc.PixelShader = std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{4, 5});
    desc.Topology = PrimitiveTopology::LineList;
    return cache.InternGraphicsPipeline(std::move(desc));
}

bool InsertConcreteEntry(PipelineCache& cache, GraphicsPipelineId id, uint32_t handle)
{
    PipelineCache::ConcreteInsertInfo info;
    info.Handle = PipelineHandle{handle};
    info.PipelineIdValue = id.Value;
    return cache.InsertConcrete(PipelineCache::CombineGraphicsKey(id, info.FormatKey), info);
}
} // namespace

TEST(GizmoPipelineIdCache, RetainsIdsUntilAnEvictionRetiresAPipeline)
{
    PipelineCache cache;
    cache.SetCapacity(1);
    const GraphicsPipelineId id = InternLinePipeline(cache, 1);
    ASSERT_TRUE(id.IsValid());
    ASSERT_TRUE(InsertConcreteEntry(cache, id, 1));

    GizmoPipelineIdCache kept;
    const GizmoPipelineIdCache::DepthVariants variants{id, id, id};
    kept.For(cache.GetCacheEpoch()) = {variants, variants, variants, variants, variants, id};
    const auto& warm = kept.For(cache.GetCacheEpoch());
    ASSERT_TRUE(warm.HasGeometry());
    ASSERT_EQ(warm.Composite, id);

    // A second pipeline over the capacity evicts the first, the gizmo's only concrete entry: its id retires.
    const GraphicsPipelineId other = InternLinePipeline(cache, 9);
    ASSERT_TRUE(InsertConcreteEntry(cache, other, 2));
    ASSERT_EQ(cache.LookupGraphicsPipeline(id), nullptr);
    const auto& after = kept.For(cache.GetCacheEpoch());
    for (const GizmoPipelineIdCache::DepthVariants& retired :
         {after.Lines, after.Triangles, after.ThickLines, after.Markers, after.LineShapes})
    {
        EXPECT_FALSE(retired.Visible.IsValid());
        EXPECT_FALSE(retired.Occluded.IsValid());
        EXPECT_FALSE(retired.Always.IsValid());
    }
    EXPECT_FALSE(after.Composite.IsValid());
    EXPECT_FALSE(after.HasGeometry());
}
